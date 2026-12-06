#include "../../src/app/MyWaveWatchdog.h"

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR args, int) {
    if (args &&
        st::app::watchdog::signalStartupReady(args)) {
        Sleep(15000);
        return 0;
    }

    return 99;
}