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
    const bool disabled = !up::selfUpdateEnabled() && up::updateUrl().empty();
    const bool checkBlocked = blocked([] { (void)up::check("0.12.0"); });
    YoutubeExplode::CancellationTokenSource cancel;
    const bool installBlocked = blocked([&] {
        // Empty release/path deliberately: policy must reject before selecting an asset or touching disk.
        up::downloadAndInstall({}, {}, {}, cancel.token());
    });
    std::printf("production policy: %s; check: %s; install: %s\n",
                disabled ? "PASS" : "FAIL", checkBlocked ? "PASS" : "FAIL", installBlocked ? "PASS" : "FAIL");
    return disabled && checkBlocked && installBlocked ? 0 : 1;
}
