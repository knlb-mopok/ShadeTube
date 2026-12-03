// Spotify / YouTube Music radio, endless playback and the kara liste's player wiring (see Radio.h).
#include "app/Radio.h"

#include "app/Accounts.h"
#include "app/AppContext.h"
#include "app/Blacklist.h"
#include "app/Snooze.h"
#include "app/ContentFilter.h"
#include "app/Source.h"
#include "app/ListenStats.h"
#include "app/SmartLists.h"
#include "app/Together.h"
#include "app/Stations.h"
#include "catalog/TrackKind.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "ui/Window.h"
#include "ytmusic/YtMusic.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <random>
#include <unordered_map>
#include <string_view>
#include <unordered_set>

namespace st::app {

using catalog::Track;

namespace {

constexpr int kRadioTracks = 100;           // first page of the radio playlist (Spotify builds ~50)
constexpr size_t kEndlessSeedsPerQueue = 8; // radio fetches per queue before endless playback gives up
constexpr size_t kPlaylistSeeds = 2;        // tracks of a playlist tried as the seed of its radio

struct RadioFetch {
    std::string uri;                // the radio playlist ("" = Spotify has no radio for the seeds)
    std::vector<Track> tracks;
    std::vector<Track> candidates;  // a playlist without a radio: its first tracks (the UI thread picks seeds)
    bool failed = false;
    bool cancelled = false;         // the guard expired between two requests (a newer request / app exit)
    int status = 0;                 // ApiError status (0 = network / other)
    bool ytm = false;               // the failure came from YouTube Music
    std::string error;
};

// Worker thread. The radio playlist of `seed`, "" when Spotify has none (empty answer or 404).
std::string radioOf(spotify::Api* api, const std::string& seed) {
    try {
        return api->radioPlaylist(seed);
    } catch (const spotify::ApiError& e) {
        if (e.status == 404) return {};
        throw;
    }
}

bool isYtmSeed(const std::string& seed) { return ytm::isTrackId(seed) || ytm::isYtmId(seed); }

// Worker thread: the first of `seeds` that has a radio -> that radio's first page. Spotify serves no radio for
// playlists (verified: user and generated playlists answer with nothing), so a lone playlist seed without one returns
// its first tracks as `candidates` instead: the UI thread picks unblocked ones and asks again. `guard` is checked
// before every request, so a superseded fetch or one outliving the app (and its Api) stops at the next call.
// YouTube Music seeds ("yt:<video>", "ytm:*") get YouTube Music's own radio (its automix queue; ytm::radio falls back
// to the radio of a collection's first song itself); `uri` is then "ytmradio:<seed>".
RadioFetch fetchRadio(spotify::Api* api, const std::vector<std::string>& seeds, const Lifetime::Ref& guard) {
    RadioFetch f;
    try {
        for (const auto& seed : seeds) {
            if (guard.expired()) {
                f.cancelled = true;
                return f;
            }
            if (isYtmSeed(seed)) {
                f.tracks = ytm::radio(seed, kRadioTracks);
                if (!f.tracks.empty()) {
                    f.uri = "ytmradio:" + seed;
                    return f;
                }
                continue;
            }
            if (!api) continue;   // a Spotify seed while logged out
            f.uri = radioOf(api, seed);
            if (!f.uri.empty()) break;
            if (seeds.size() == 1 && seed.rfind("spotify:playlist:", 0) == 0) {
                if (guard.expired()) {
                    f.cancelled = true;
                    return f;
                }
                f.candidates = api->playlistTracks(seed, 0, 20).items;
                return f;
            }
        }
        if (!f.uri.empty()) {
            if (guard.expired()) {
                f.cancelled = true;
                return f;
            }
            f.tracks = api->playlistTracks(f.uri, 0, kRadioTracks).items;
        }
    } catch (const spotify::ApiError& e) {
        f.failed = true;
        f.status = e.status;
        f.error = e.what();
    } catch (const ytm::ApiError& e) {
        f.failed = true;
        f.ytm = true;
        f.status = e.status;
        f.error = e.what();
    } catch (const std::exception& e) {
        f.failed = true;
        f.error = e.what();
    }
    return f;
}

std::wstring failureText(const RadioFetch& f) {
    if (f.ytm) return tr(L"Radyo yüklenemedi. Bağlantını kontrol edip tekrar dene.");
    if (f.status == 429) return tr(L"Spotify şu an çok fazla istek alıyor. Biraz sonra tekrar dene.");
    if (f.status == 401 || f.status == 403) return tr(L"Spotify oturumu doğrulanamadı. Biraz sonra tekrar dene.");
    return tr(L"Radyo yüklenemedi. Bağlantını kontrol edip tekrar dene.");
}

// What the player may use from a radio: playable, not blocked, not in `seen` (track ids; updated).
std::vector<Track> usableTracks(std::vector<Track> tracks, std::unordered_set<std::string>& seen) {
    std::vector<Track> out;
    for (auto& t : tracks) {
        if (!t.playable || t.name.empty() || (filters::keepOutOfPicks(t) || snooze::isSnoozed(t))) continue;
        if (!t.id.empty() && !seen.insert(t.id).second) continue;
        out.push_back(std::move(t));
    }
    return out;
}

bool isTrackSeed(const Track& t) {
    return t.playable && (t.id.rfind("spotify:track:", 0) == 0 || ytm::isTrackId(t.id)) && !radioSeed(t.id).empty();
}

Lifetime g_radioLife;   // startRadio: a newer request supersedes the one in flight

// One "Şarkı radyosu" / "Radyo başlat" request, checked again when its result arrives.
struct RadioRequest {
    std::string seed;
    std::wstring name;
    uint64_t generation = 0;   // Player::queueGeneration() when asked: another queue started meanwhile wins
    bool seedPlaying = false;  // the seed is the song that was playing: the radio follows it instead of restarting
};

void runRadio(RadioRequest req, std::vector<std::string> seeds, bool firstStep);

void onRadio(const RadioRequest& req, Result<RadioFetch> r, bool firstStep) {
    auto* p = ctx().player;
    if (!p || !r || r->cancelled) return;
    if (p->queueGeneration() != req.generation || !radioAvailable()) {
        ST_LOG_INFO("radio", "{}: result dropped (another queue started / logged out)", req.seed);
        return;
    }
    if (r->failed) {
        ST_LOG_WARN("radio", "{} failed: {}", req.seed, r->error);
        toast(failureText(*r), true);
        return;
    }
    if (r->uri.empty()) {
        // A playlist without its own radio: the radio of its first unblocked tracks.
        std::vector<std::string> seeds;
        if (firstStep)
            for (const auto& t : r->candidates)
                if (seeds.size() < kPlaylistSeeds && isTrackSeed(t) && !(filters::keepOutOfPicks(t) || snooze::isSnoozed(t))) seeds.push_back(t.id);
        if (!seeds.empty()) {
            runRadio(req, std::move(seeds), false);
            return;
        }
        toast(isYtmSeed(req.seed) ? tr(L"YouTube Music bunun için radyo sunmuyor") : tr(L"Spotify bunun için radyo sunmuyor"), true);
        return;
    }
    std::unordered_set<std::string> seen;
    auto tracks = usableTracks(std::move(r->tracks), seen);
    if (tracks.empty()) {
        toast(tr(L"Radyoda çalınabilecek şarkı yok"), true);
        return;
    }
    ST_LOG_INFO("radio", "{} -> {} ({} tracks)", req.seed, r->uri, tracks.size());
    // A Spotify radio is a playlist (its page can be opened); YouTube Music's is a queue of its own.
    const std::string uri = r->uri.rfind("ytmradio:", 0) == 0 ? r->uri : "playlist:" + r->uri;
    const player::PlayContext context{uri, i18n::format(tr(L"{} radyosu"), {req.name})};
    // The radio of the song that was playing: whatever plays now (that song, or the one after it if it ended
    // meanwhile) keeps playing and the radio becomes what comes next.
    if (req.seedPlaying && p->current() && p->status() != player::Status::Idle && p->status() != player::Status::Error) {
        std::erase_if(tracks, [&](const Track& t) { return t.id == req.seed; });
        p->replaceUpcoming(std::move(tracks), context);
        toast(i18n::format(tr(L"Radyo hazır: sıradaki şarkılar {} radyosundan"), {req.name}));
        return;
    }
    p->playContext(std::move(tracks), 0, context);
}

void runRadio(RadioRequest req, std::vector<std::string> seeds, bool firstStep) {
    spotify::Api* api = source::activeApi();
    if (!api && !isYtmSeed(req.seed)) return;
    async(Priority::High, g_radioLife.ref(),
          [api, seeds = std::move(seeds), guard = g_radioLife.ref()] { return fetchRadio(api, seeds, guard); },
          [req = std::move(req), firstStep](Result<RadioFetch> r) { onRadio(req, std::move(r), firstStep); });
}

// Endless playback, per queue (Player::queueGeneration).
struct Endless {
    Lifetime life;                         // renewed with the queue: a fetch for an old queue is dropped
    uint64_t generation = 0;
    bool inFlight = false;
    std::unordered_set<std::string> tried; // seeds already fetched for this queue
};
Endless& endless() {
    static Endless e;
    return e;
}

// Personal radio uses its own queue context and lifetime; ordinary radio and endless playback are unchanged.
constexpr char kWaveContext[] = "mywave";
struct WaveState {
    Lifetime life;
    uint64_t generation = 0;
    bool starting = false;
    bool pending = false;
    bool enabled = false;
    std::vector<Track> liked;
    std::vector<Track> recentlyOffered; // bounded, survives restarting the wave in this account
    std::unordered_set<std::string> tried;
};
WaveState& wave() { static WaveState state; return state; }

void cancelWave() {
    auto& w = wave();
    w.life.renew();
    w.starting = w.pending = w.enabled = false;
    w.liked.clear();
    w.tried.clear();
}

bool waveTrack(const Track& t) {
    return isTrackSeed(t) && !t.name.empty() && !filters::keepOutOfPicks(t) && !snooze::isSnoozed(t);
}

// Called on the UI thread: history and blacklist are not accessed by the worker.
// Prefer completion over a 30-second stream; a very short play is only weak implicit feedback.
double wavePlayScore(int64_t listened, int64_t duration, bool imported) {
    if (duration > 0 && listened >= duration * 0.8) return 2.5;
    if (listen::counts(listened, duration)) return 1.0;
    if (!imported && listened < 15000) return -1.5;
    return 0.0;
}

std::wstring waveArtist(const Track& t) {
    return t.artists.empty() ? std::wstring{} : foldForSearch(toWide(t.artists[0].name));
}

// All credited artists count, including collaborations.
std::vector<std::wstring> waveArtists(const Track& t) {
    std::vector<std::wstring> out;
    for (const auto& a : t.artists) {
        auto key = foldForSearch(toWide(a.name));
        if (!key.empty() && std::find(out.begin(), out.end(), key) == out.end()) out.push_back(std::move(key));
    }
    return out;
}

// Treat explicit speed/nightcore variants and punctuation-only differences as the same recording
// for repetition prevention only. The original song key still drives taste and feedback.
std::wstring waveVariant(const Track& t) {
    auto title = foldForSearch(toWide(t.name));
    for (const auto* suffix : {L"nightcore", L"speed up", L"sped up", L"slowed", L"slowed + reverb", L"slowed & reverb"}) {
        for (const auto& tail : {std::wstring(L" (") + suffix + L")", std::wstring(L" - ") + suffix,
                                std::wstring(L" [") + suffix + L"]"}) {
            if (title.ends_with(tail) && title.size() > tail.size()) title.resize(title.size() - tail.size());
        }
    }
    std::erase_if(title, [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'-' || c == L'_' ||
                                              c == L'(' || c == L')' || c == L'[' || c == L']' || c == L'.' ||
                                              c == L',' || c == L'\'' || c == L'’'; });
    const auto artist = waveArtist(t);
    return artist.empty() || title.empty() ? smart::songKey(t) : title + L'\x1f' + artist;
}

// Recent real listening, including after an app restart. Keep at most 20 distinct songs in the last two hours.
std::vector<Track> waveRecentHistory() {
    const auto& stats = listenStats();
    const auto& tracks = stats.tracks();
    const auto& plays = stats.plays();
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::unordered_set<std::wstring> seen;
    std::vector<Track> recent;
    for (auto it = plays.rbegin(); it != plays.rend() && recent.size() < 20; ++it) {
        if (it->startedAt < now - 7200) break;
        if (it->imported || it->track >= tracks.size()) continue;
        auto t = ListenStats::toCatalog(tracks[it->track]);
        if (seen.insert(waveVariant(t)).second) recent.push_back(std::move(t));
    }
    std::reverse(recent.begin(), recent.end());
    return recent;
}

struct WaveTaste {
    std::vector<Track> familiar;
    std::vector<Track> seeds;
    std::unordered_set<std::wstring> known;
    std::unordered_set<std::wstring> avoided;
    std::unordered_map<std::wstring, double> artistAffinity;
};
WaveTaste waveTaste() {
    struct Rated { Track track; double score = 0; int streams = 0; int skips = 0; bool liked = false; };
    std::unordered_map<std::wstring, Rated> ratings;
    const auto& stats = listenStats();
    const auto& plays = stats.plays();
    const auto& tracks = stats.tracks();
    const size_t begin = plays.size() > 10000 ? plays.size() - 10000 : 0;
    // Aggregate first, convert each distinct track only once.
    struct Counts { double score = 0; int streams = 0; int skips = 0; };
    std::unordered_map<uint32_t, Counts> counts;
    for (size_t i = begin; i < plays.size(); ++i) {
        const auto& play = plays[i];
        if (play.track >= tracks.size()) continue;
        auto& c = counts[play.track];
        const double recent = 0.5 + 0.5 * static_cast<double>(i - begin + 1) / std::max<size_t>(1, plays.size() - begin);
        const double signal = wavePlayScore(play.listenedMs, tracks[play.track].durationMs, play.imported);
        if (signal > 0) ++c.streams;
        else if (signal < 0) ++c.skips;
        c.score += recent * signal;
    }
    WaveTaste taste;
    for (const auto& [index, c] : counts) {
        auto t = ListenStats::toCatalog(tracks[index]);
        const auto key = smart::songKey(t);
        if (key.empty()) continue;
        taste.known.insert(key);
        if (!waveTrack(t)) continue;
        auto& r = ratings[key];
        r.track = std::move(t);
        r.score += c.score;
        r.streams += c.streams;
        r.skips += c.skips;
        r.liked = r.liked || ctx().library.isLiked(r.track.id);
    }
    const auto& liked = source::loggedIn() ? wave().liked : ctx().library.liked();
    for (const auto& t : liked) {
        if (!waveTrack(t)) continue;
        const auto key = smart::songKey(t);
        if (key.empty()) continue;
        taste.known.insert(key);
        auto& r = ratings[key];
        r.track = t;
        r.liked = true;
    }
    // The playing song is a fallback for a new profile, not a positive listening event.
    std::vector<Rated> ranked;
    for (auto& [key, r] : ratings) {
        // A single short listen is not an explicit dislike. Repeated skips outweigh weak positive signals.
        if (!r.liked && r.skips >= 2 && r.skips > r.streams && r.score < 0) {
            taste.avoided.insert(key);
            continue;
        }
        if (!r.liked && (r.streams == 0 || r.score <= 0)) continue;
        r.score = std::clamp(r.score, -8.0, 12.0) + (r.liked ? 8.0 : 0.0);
        const auto artist = waveArtist(r.track);
        if (!artist.empty()) {
            auto& affinity = taste.artistAffinity[artist];
            affinity = std::min(12.0, affinity + std::max(0.0, r.score));
        }
        ranked.push_back(std::move(r));
    }
    // Random tie-breaking gives equally liked songs a chance on each refill.
    std::mt19937 rng(std::random_device{}());
    std::shuffle(ranked.begin(), ranked.end(), rng);
    std::stable_sort(ranked.begin(), ranked.end(), [](const Rated& a, const Rated& b) { return a.score > b.score; });
    for (const auto& r : ranked) {
        if (taste.familiar.size() < 150) taste.familiar.push_back(r.track);
        taste.seeds.push_back(r.track);
    }
    return taste;
}

struct WaveFetch { std::vector<Track> similar, explore; bool throttled = false; };

// Worker: use the same radio providers as the built-in radio, with a small request budget.
WaveFetch fetchWave(spotify::Api* api, const std::vector<std::string>& seeds, const Lifetime::Ref& guard) {
    WaveFetch result;
    for (size_t i = 0; i < seeds.size() && !guard.expired(); ++i) {
        auto fetched = fetchRadio(api, {seeds[i]}, guard);
        if (fetched.failed) {
            ST_LOG_WARN("mywave", "seed failed: {}", fetched.error);
            if (fetched.status == 429) { result.throttled = true; break; }
            continue;
        }
        auto& dest = (seeds.size() >= 3 && i + 1 == seeds.size()) ? result.explore : result.similar;
        for (auto& t : fetched.tracks) dest.push_back(std::move(t));
    }
    return result;
}

std::vector<Track> waveMix(WaveTaste taste, WaveFetch fetched, const std::vector<Track>& exclude,
                           const std::vector<Track>& tail) {
    std::unordered_set<std::wstring> used, variants;
    std::unordered_set<std::string> ids;
    for (const auto& t : exclude) { used.insert(smart::songKey(t)); variants.insert(waveVariant(t)); ids.insert(t.id); }
    std::vector<Track> familiar, similar, explore;
    auto add = [&](std::vector<Track>& pool, Track t) {
        if (!waveTrack(t)) return;
        const auto key = smart::songKey(t);
        const auto variant = waveVariant(t);
        if (key.empty() || taste.avoided.contains(key) || used.contains(key) || variants.contains(variant) || ids.contains(t.id)) return;
        used.insert(key); variants.insert(variant); ids.insert(t.id);
        pool.push_back(std::move(t));
    };
    for (auto& t : taste.familiar) add(familiar, std::move(t));
    for (auto& t : fetched.explore) if (!taste.known.contains(smart::songKey(t))) add(explore, std::move(t));
    for (auto& t : fetched.similar) if (!taste.known.contains(smart::songKey(t))) add(similar, std::move(t));
    std::mt19937 rng(std::random_device{}());
    std::shuffle(similar.begin(), similar.end(), rng);
    std::shuffle(explore.begin(), explore.end(), rng);
    std::vector<Track> out;
    int familiarCount = 0, similarCount = 0, exploreCount = 0;
    std::unordered_map<std::wstring, int> artistCount;
    std::vector<std::vector<std::wstring>> recentArtists;
    const auto rememberArtist = [&](const Track& t) {
        recentArtists.push_back(waveArtists(t));
        if (recentArtists.size() > 4) recentArtists.erase(recentArtists.begin());
    };
    for (size_t i = tail.size() > 4 ? tail.size() - 4 : 0; i < tail.size(); ++i) rememberArtist(tail[i]);
    const auto eligible = [&](const Track& t) {
        for (const auto& artist : waveArtists(t)) {
            const auto found = artistCount.find(artist);
            if (found != artistCount.end() && found->second >= 2) return false;
            for (const auto& recent : recentArtists)
                if (std::find(recent.begin(), recent.end(), artist) != recent.end()) return false;
        }
        return true;
    };
    // Target 5 familiar / 14 similar / 1 exploratory. Try other pools before accepting a shorter batch.
    // Never silently relax the artist cap or the four-track spacing rule.
    for (int i = 0; i < 20; ++i) {
        auto* preferred = i == 19 ? &explore : (i % 4 == 0 ? &familiar : &similar);
        auto* pool = preferred;
        auto at = std::find_if(pool->begin(), pool->end(), eligible);
        if (at == pool->end()) {
            for (auto* candidate : {&similar, &explore, &familiar}) {
                if (candidate == preferred) continue;
                auto found = std::find_if(candidate->begin(), candidate->end(), eligible);
                if (found != candidate->end()) { pool = candidate; at = found; break; }
            }
        }
        if (at == pool->end()) break;
        const char* category;
        if (pool == &familiar) { ++familiarCount; category = "familiar"; }
        else if (pool == &similar) { ++similarCount; category = "similar"; }
        else { ++exploreCount; category = "explore"; }
        ST_LOG_INFO("mywave", "selected {}: {} / {}", category, at->artistLine(), at->name);
        for (const auto& artist : waveArtists(*at)) ++artistCount[artist];
        rememberArtist(*at);
        out.push_back(std::move(*at));
        pool->erase(at);
    }
    ST_LOG_INFO("mywave", "batch: familiar={} similar={} explore={} avoided={} excluded={} diversity=2/4",
                familiarCount, similarCount, exploreCount, taste.avoided.size(), exclude.size());
    return out;
}

void requestWave(bool initial, int attempt = 0) {
    auto& w = wave();
    auto* p = ctx().player;
    if (!p || w.pending || p->queueGeneration() != w.generation || !radioAvailable()) return;
    if (p->repeat() != RepeatMode::Off || p->shuffle() || together::active()) {
        w.starting = false;
        return;
    }
    auto taste = waveTaste();
    std::vector<std::string> seeds;
    std::unordered_set<std::wstring> artists;
    auto consider = [&](const Track& t, bool diverse) {
        if (seeds.size() >= 4 || !waveTrack(t) || w.tried.contains(t.id) || taste.avoided.contains(smart::songKey(t))) return;
        if (!source::activeApi() && !isYtmSeed(t.id)) return;
        const auto credits = waveArtists(t);
        if (diverse && std::any_of(credits.begin(), credits.end(), [&](const auto& a) { return artists.contains(a); })) return;
        artists.insert(credits.begin(), credits.end());
        w.tried.insert(t.id);
        seeds.push_back(t.id);
        ST_LOG_INFO("mywave", "seed: {} / {}", t.artistLine(), t.name);
    };
    // One strongest seed, two rotating positive seeds and one less dominant seed when possible.
    for (const auto& t : taste.seeds) { if (!seeds.empty()) break; consider(t, true); }
    auto rotating = taste.seeds;
    if (rotating.size() > 30) rotating.resize(30);
    std::mt19937 rng(std::random_device{}());
    std::shuffle(rotating.begin(), rotating.end(), rng);
    for (const auto& t : rotating) { if (seeds.size() >= 3) break; consider(t, true); }
    for (auto it = taste.seeds.rbegin(); it != taste.seeds.rend() && seeds.size() < 4; ++it) consider(*it, true);
    if (seeds.empty() && p->current()) consider(*p->current(), false);
    for (const auto& t : p->items()) { if (seeds.size() >= 4) break; consider(t, true); }
    // A narrow library can still use another seed from the same artist if necessary.
    for (const auto& t : rotating) { if (seeds.size() >= 4) break; consider(t, false); }
    if (seeds.empty() && !initial) {
        w.enabled = false;
        toast(tr(L"Dalga için yeni şarkı bulunamadı."));
        return;
    }
    if (seeds.empty() && taste.familiar.empty()) {
        w.starting = false;
        toast(tr(L"Dalga için önce bir şarkı dinle veya beğen."), true);
        return;
    }
    ST_LOG_INFO("mywave", "request: initial={} seeds={} known={} familiar={} avoided={} artists={}",
                initial, seeds.size(), taste.known.size(), taste.familiar.size(), taste.avoided.size(), taste.artistAffinity.size());
    w.pending = true;
    const auto gen = w.generation;
    auto* api = source::activeApi();
    async(Priority::Normal, w.life.ref(),
          [api, seeds = std::move(seeds), guard = w.life.ref()] { return fetchWave(api, seeds, guard); },
          [initial, gen, attempt, taste = std::move(taste)](Result<WaveFetch> r) mutable {
              auto& state = wave();
              state.pending = false;
              auto* pl = ctx().player;
              if (!pl || pl->queueGeneration() != gen || !radioAvailable() || pl->repeat() != RepeatMode::Off || pl->shuffle() || together::active()) {
                  state.starting = false;
                  return;
              }
              // Recheck the blocklist on the UI thread and exclude every song already in this wave.
              const bool throttled = r && r->throttled;
              auto tail = waveRecentHistory();
              if (pl->current()) tail.push_back(*pl->current());
              auto exclude = tail;
              exclude.insert(exclude.end(), state.recentlyOffered.begin(), state.recentlyOffered.end());
              if (!initial) {
                  exclude.insert(exclude.end(), pl->items().begin(), pl->items().end());
                  tail.clear();
                  const auto& order = pl->order();
                  const auto& items = pl->items();
                  for (size_t i = order.size() > 4 ? order.size() - 4 : 0; i < order.size(); ++i)
                      if (order[i] >= 0 && static_cast<size_t>(order[i]) < items.size()) tail.push_back(items[order[i]]);
              }
              auto batch = waveMix(std::move(taste), r ? std::move(*r) : WaveFetch{}, exclude, tail);
              if (batch.empty()) {
                  if (!throttled && attempt < 2) { requestWave(initial, attempt + 1); return; }
                  state.starting = state.enabled = false;
                  toast(tr(L"Dalga için yeni şarkı bulunamadı."), true);
                  return;
              }
              state.recentlyOffered.insert(state.recentlyOffered.end(), batch.begin(), batch.end());
              if (state.recentlyOffered.size() > 40)
                  state.recentlyOffered.erase(state.recentlyOffered.begin(), state.recentlyOffered.end() - 40);
              if (initial) {
                  state.starting = false;
                  pl->playContext(std::move(batch), 0, {kWaveContext, tr(L"Benim dalgam")});
                  state.generation = pl->queueGeneration();
                  state.enabled = pl->context().uri == kWaveContext;
                  if (state.enabled) toast(tr(L"Dalga hazır"));
                  if (throttled) state.enabled = false;
              } else if (state.enabled && pl->context().uri == kWaveContext) {
                  pl->extend(batch);
                  if (throttled) state.enabled = false;
              }
          });
}

void waveCheck(bool fromPlayer) {
    auto* p = ctx().player;
    auto& w = wave();
    if (!p || !w.enabled || w.pending || p->queueGeneration() != w.generation || p->remainingPlayable(5) > 4) return;
    if (!fromPlayer && p->status() == player::Status::Idle) return;
    requestWave(false);
}

} // namespace

std::string radioSeed(const std::string& id) {
    if (ytm::isTrackId(id)) return id;   // any YouTube video: YouTube Music's song radio
    if (!ytm::rawAlbum(id).empty() || !ytm::rawArtist(id).empty() || !ytm::rawPlaylist(id).empty()) return id;
    for (const char* kind : {"spotify:track:", "spotify:album:", "spotify:artist:", "spotify:playlist:"}) {
        const size_t n = std::strlen(kind);
        if (id.size() <= n || id.compare(0, n, kind) != 0) continue;
        const std::string_view rest(id.data() + n, id.size() - n);
        const bool base62 = rest.size() <= 64 && std::all_of(rest.begin(), rest.end(), [](char c) {
                                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
                            });
        return base62 ? id : std::string{};
    }
    return {};
}

bool radioAvailable() { return (ctx().session && source::loggedIn()) || source::ytmMode(); }

void startRadio(const std::string& seedUri, const std::wstring& seedName) {
    const std::string seed = radioSeed(seedUri);
    if (seed.empty()) {
        toast(source::ytmMode() ? tr(L"Bunun için radyo yok") : tr(L"Bunun için Spotify radyosu yok"), true);
        return;
    }
    auto* p = ctx().player;
    if (!radioAvailable() || !p) {
        toast(tr(L"Radyo için Spotify bağlantısı gerekir"), true);
        return;
    }
    if (wave().starting) cancelWave();
    RadioRequest req;
    req.seed = seed;
    req.name = seedName.empty() ? std::wstring(isYtmSeed(seed) ? L"YouTube Music" : L"Spotify") : seedName;
    req.generation = p->queueGeneration();
    const Track* cur = p->current();
    req.seedPlaying = cur && cur->id == seed && p->status() != player::Status::Idle && p->status() != player::Status::Error;
    toast(tr(L"Radyo hazırlanıyor…"));
    ST_LOG_INFO("radio", "start: {}", seed);
    g_radioLife.renew();
    runRadio(std::move(req), {seed}, true);
}

void startMyWave() {
    auto* p = ctx().player;
    if (!p || !radioAvailable()) { toast(tr(L"Radyo için Spotify bağlantısı gerekir"), true); return; }
    if (together::active()) { toast(tr(L"Dalga için ortak oturumu kapat."), true); return; }
    if (p->repeat() != RepeatMode::Off || p->shuffle()) { toast(tr(L"Dalga için karıştırmayı ve tekrarı kapat."), true); return; }
    cancelWave();
    g_radioLife.renew();
    auto& w = wave();
    w.starting = true;
    w.generation = p->queueGeneration();
    toast(tr(L"Dalga hazırlanıyor…"));
    auto* api = source::activeApi();
    if (!api) {
        w.liked = ctx().library.liked();
        requestWave(true);
        return;
    }
    w.pending = true;
    const auto gen = w.generation;
    async(Priority::High, w.life.ref(), [api] {
        return api->playlistTracks(spotify::Api::kLikedSongsUri, 0, 100).items;
    }, [gen](Result<std::vector<Track>> r) {
        auto& state = wave();
        state.pending = false;
        auto* pl = ctx().player;
        if (!pl || pl->queueGeneration() != gen || !radioAvailable()) { state.starting = false; return; }
        if (r) state.liked = std::move(*r);
        else ST_LOG_WARN("mywave", "liked songs: {}", r.errorMessage());
        requestWave(true);
    });
}

void endlessCheck(bool fromPlayer) {
    auto* p = ctx().player;
    if (p && p->context().uri == kWaveContext) { waveCheck(fromPlayer); return; }
    // A built station (app/Stations) is endless by itself, whatever the setting and the login.
    if (p && stations::isStationContext(p->context().uri)) {
        stations::queueLow(fromPlayer);
        return;
    }
    if (!p || !Settings::get().endlessPlayback || !radioAvailable()) return;
    if (p->repeat() != RepeatMode::Off || !p->current()) return;
    if (p->isLive()) return;   // internet radio: songs are never appended to a list of stations
    if (catalog::isPodcastId(p->current()->id)) return;   // nor after a podcast episode
    // A queue that already ended only resumes through the player itself (its queue-low hook), never because a
    // setting or the kara liste changed later.
    if (!fromPlayer && p->status() == player::Status::Idle) return;
    auto& e = endless();
    if (p->queueGeneration() != e.generation) {
        e.life.renew();
        e.generation = p->queueGeneration();
        e.inFlight = false;
        e.tried.clear();
    }
    if (e.inFlight || p->remainingPlayable(2) > 1 || e.tried.size() >= kEndlessSeedsPerQueue) return;
    // Seed: the current track, else the most recent Spotify / YouTube Music track of the queue. Blocked tracks never
    // seed.
    std::string seed;
    auto consider = [&](const Track& t) {
        const std::string s = t.id.rfind("spotify:track:", 0) == 0 || ytm::isTrackId(t.id) ? radioSeed(t.id) : std::string{};
        if (s.empty() || e.tried.contains(s) || (filters::keepOutOfPicks(t) || snooze::isSnoozed(t))) return false;
        seed = s;
        return true;
    };
    if (!consider(*p->current())) {
        const auto& items = p->items();
        const auto& order = p->order();
        for (int i = static_cast<int>(order.size()) - 1; i >= 0; --i)
            if (consider(items[order[i]])) break;
    }
    if (seed.empty()) return;   // not a Spotify / YouTube Music queue, or every seed was tried
    spotify::Api* api = source::activeApi();
    if (!api && !isYtmSeed(seed)) return;
    e.tried.insert(seed);
    e.inFlight = true;
    const uint64_t gen = e.generation;
    ST_LOG_INFO("radio", "endless: queue low, fetching the radio of {}", seed);
    async(Priority::Low, e.life.ref(),
          [api, seed, guard = e.life.ref()] { return fetchRadio(api, {seed}, guard); },
          [seed, gen, fromPlayer](Result<RadioFetch> r) {
              auto& en = endless();
              en.inFlight = false;
              auto* pl = ctx().player;
              if (!pl || !r || r->cancelled || pl->queueGeneration() != gen) return;
              if (r->failed) {   // no retry here: the next track start may try another seed
                  ST_LOG_WARN("radio", "endless: {} failed: {}", seed, r->error);
                  return;
              }
              std::unordered_set<std::string> seen;
              for (const auto& t : pl->items())
                  if (!t.id.empty()) seen.insert(t.id);
              auto tracks = usableTracks(std::move(r->tracks), seen);
              if (tracks.empty()) {
                  ST_LOG_INFO("radio", "endless: nothing new from {}", seed);
                  endlessCheck(fromPlayer);   // another seed, bounded by `tried`
                  return;
              }
              // The setting, repeat or the login may have changed while the radio loaded.
              if (!Settings::get().endlessPlayback || pl->repeat() != RepeatMode::Off || !radioAvailable()) {
                  ST_LOG_INFO("radio", "endless: dropped the radio of {} (setting / repeat / login changed)", seed);
                  en.tried.erase(seed);   // turning it back on may fetch it again
                  return;
              }
              const int n = pl->extend(tracks);
              ST_LOG_INFO("radio", "endless: appended {} tracks (radio of {})", n, seed);
              if (n > 0) toast(i18n::plural(L"Sonsuz çalma: {} benzer şarkı sıraya eklendi", n));
          });
}

void initPlaybackFeatures() {
    // The active Spotify account's own list (app/Accounts); the profile's without an account.
    blacklist::setStoreFile(accounts::file(L"blacklist.json"));
    ctx().accountEnterHooks.push_back([] { blacklist::switchStoreFile(accounts::file(L"blacklist.json")); });
    // "30 gün ertele" (app/Snooze): skipped by the same rules until the time is up; per account too.
    snooze::setStoreFile(accounts::file(L"snoozed.json"));
    ctx().accountEnterHooks.push_back([] { snooze::switchStoreFile(accounts::file(L"snoozed.json")); });
    ctx().housekeepingHooks.push_back([] { snooze::prune(); });   // an ended snooze: the lists drop its badge
    if (auto* p = ctx().player) {
        p->shouldSkip = [](const Track& t) { return filters::skipsInPlayback(t) || snooze::isSnoozed(t); };   // kara liste, skipped explicit, snoozed
        p->onQueueLow = [] { endlessCheck(true); };
    }
    // A block / unblock: the player re-picks its prepared next track, lists repaint their badges, and blocking the
    // rest of the queue may leave it low.
    blacklist::onChanged([] {
        if (auto* p = ctx().player) p->skipRulesChanged();
        if (auto* w = ctx().window) w->invalidate();
        endlessCheck();
    });
    ctx().accountLeaveHooks.push_back([] { cancelWave(); wave().recentlyOffered.clear(); });
    // Prefetch earlier than the ordinary radio hook to avoid a gap while fetching three seeds.
    ctx().trackChangedHooks.push_back([](const Track&) {
        if (ctx().player && ctx().player->context().uri == kWaveContext) waveCheck(false);
    });
    snooze::onChanged([] {
        if (auto* p = ctx().player) p->skipRulesChanged();
        if (auto* w = ctx().window) w->invalidate();
        endlessCheck();
    });
    // App exit (App::persist runs before the player and the Spotify session are destroyed): radio / endless work that
    // is still queued is skipped and a fetch between two requests stops before touching the Api again.
    ctx().persistHooks.push_back([] {
        g_radioLife.renew();
        cancelWave();
        endless().life.renew();
        endless().inFlight = false;
    });
}

} // namespace st::app
