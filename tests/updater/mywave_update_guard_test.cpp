// MyWave production update policy: no network or replacement until a trusted release channel exists.
#include "app/Updater.h"
#include <windows.h>
#include <cstdio>
#include <string_view>

namespace up = st::app::updater;

template<class F> bool blocked(F action) {
    try {
        action();
    } catch (const std::runtime_error& e) {
        return std::string_view(e.what()).find("MyWave:") != std::string_view::npos;
    }
    return false;
}

int main() {
    // A test-only URL override must not enable the production updater.
    SetEnvironmentVariableW(L"SHADETUBE_UPDATE_URL", L"http://127.0.0.1:1/releases/latest");
    SetEnvironmentVariableW(L"SHADETUBE_MYWAVE_UPDATE_TEST", nullptr);
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", nullptr);
    const bool disabled = !up::selfUpdateEnabled() && up::updateUrl().empty();
    const bool checkBlocked = blocked([] { (void)up::check("0.12.0"); });
    YoutubeExplode::CancellationTokenSource cancel;
    const bool installBlocked = blocked([&] {
        // Empty release/path deliberately: policy must reject before selecting an asset or touching disk.
        up::downloadAndInstall({}, {}, {}, cancel.token());
    });
    std::printf("production policy: %s; check: %s; install: %s\n",
                disabled ? "PASS" : "FAIL", checkBlocked ? "PASS" : "FAIL", installBlocked ? "PASS" : "FAIL");
    SetEnvironmentVariableW(L"SHADETUBE_MYWAVE_UPDATE_TEST", L"1");
    const bool flagOnlyBlocked = !up::selfUpdateEnabled();
    // No IO or HTTP: only exercise the opt-in and rejection paths.
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", L"mywave-test-profile");
    const bool sandboxEnabled = up::selfUpdateEnabled() && up::updateUrl() == up::myWaveChannelUrl();
    const bool wrongTargetBlocked = blocked([&] { up::downloadAndInstall({}, {}, {}, cancel.token()); });
    SetEnvironmentVariableW(L"SHADETUBE_MYWAVE_UPDATE_TEST", L"0");
    const bool optOutBlocked = !up::selfUpdateEnabled();
    SetEnvironmentVariableW(L"SHADETUBE_MYWAVE_UPDATE_TEST", nullptr);
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", nullptr);
    const bool optIn = flagOnlyBlocked && sandboxEnabled && wrongTargetBlocked && optOutBlocked;
    std::printf("sandbox opt-in and target guard: %s\n", optIn ? "PASS" : "FAIL");
    const bool tags = up::myWaveReleaseVersion("mywave-v0.3.1") == "0.3.1" &&
        up::myWaveReleaseVersion("v0.12.0").empty() && up::myWaveReleaseVersion("mywave-v0.03.1").empty() &&
        up::myWaveReleaseVersion("mywave-v0.3.1-beta").empty() && up::myWaveReleaseVersion("mywave-v../1").empty();
    up::Release r;
    r.tag = "mywave-v0.3.1"; r.version = "0.3.1";
    r.assets.push_back({"ShadeTube-MyWave-0.3.1-win64.zip",
        "https://github.com/knlb-mopok/ShadeTube/releases/download/mywave-v0.3.1/ShadeTube-MyWave-0.3.1-win64.zip",
        123, std::string(64, 'a')});
    bool channel = up::myWaveChannelUrl() == "https://api.github.com/repos/knlb-mopok/ShadeTube/releases/latest" &&
        up::pickAsset(r) == &r.assets.front();
    const auto valid = r.assets.front();
    r.assets.front().sha256.clear(); channel = channel && !up::pickAsset(r);
    r.assets.front() = valid; r.assets.front().url = "https://example.org/other.zip"; channel = channel && !up::pickAsset(r);
    r.assets.front() = valid; r.assets.front().name = "ShadeTube-0.3.1-win64.zip"; channel = channel && !up::pickAsset(r);
    r.assets.front() = valid; r.tag = "v0.3.1"; channel = channel && !up::pickAsset(r);
    const std::filesystem::path exe(ST_MYWAVE_EXE);
    bool marker = up::fileMyWaveVersion(exe) == "0.3.5";
    try { up::verifyMyWaveExe(exe, "0.3.5"); } catch (...) { marker = false; }
    marker = marker && blocked([&] { up::verifyMyWaveExe(exe, "0.3.4"); });
    std::printf("fork tags: %s; asset policy: %s; executable marker: %s\n",
                tags ? "PASS" : "FAIL", channel ? "PASS" : "FAIL", marker ? "PASS" : "FAIL");
    return disabled && checkBlocked && installBlocked && tags && channel && marker && optIn ? 0 : 1;
}
