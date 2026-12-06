#pragma once

#ifdef _WIN32

#include <windows.h>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace st::app::watchdog {

enum class StartupResult {
    Ready,
    Exited,
    TimedOut,
    Failed
};

inline StartupResult waitForStartup(
    HANDLE process,
    HANDLE ready,
    DWORD timeoutMs) noexcept {

    if (!process || !ready ||
        process == INVALID_HANDLE_VALUE ||
        ready == INVALID_HANDLE_VALUE ||
        process == ready)
        return StartupResult::Failed;

    const HANDLE handles[] = {process, ready};

    const DWORD result = WaitForMultipleObjects(
        2, handles, FALSE, timeoutMs);

    switch (result) {
        case WAIT_OBJECT_0:
            return StartupResult::Exited;

        case WAIT_OBJECT_0 + 1:
            return StartupResult::Ready;

        case WAIT_TIMEOUT:
            return StartupResult::TimedOut;

        default:
            return StartupResult::Failed;
    }
}

struct ScopedHandle {
    HANDLE value = nullptr;

    explicit ScopedHandle(HANDLE h = nullptr) noexcept : value(h) {}

    ~ScopedHandle() {
        if (value && value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
    }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    HANDLE release() noexcept {
        const HANDLE h = value;
        value = nullptr;
        return h;
    }
};

struct MonitoredChild {
    HANDLE process = nullptr;
    HANDLE ready = nullptr;

    MonitoredChild() = default;

    MonitoredChild(const MonitoredChild&) = delete;
    MonitoredChild& operator=(const MonitoredChild&) = delete;

    ~MonitoredChild() {
        if (process) CloseHandle(process);
        if (ready) CloseHandle(ready);
    }
};

inline bool launchMonitored(
    const std::filesystem::path& exe,
    MonitoredChild& out) {

    if (!exe.is_absolute() || out.process || out.ready)
        return false;

    ScopedHandle ready(CreateEventW(
        nullptr, TRUE, FALSE, nullptr));

    if (!ready.value)
        return false;

    ScopedHandle inherited;

    if (!DuplicateHandle(
            GetCurrentProcess(), ready.value,
            GetCurrentProcess(), &inherited.value,
            EVENT_MODIFY_STATE, TRUE, 0))
        return false;

    std::wstring command =
        L"\"" + exe.wstring() +
        L"\" --mywave-ready-handle=" +
        std::to_wstring(
            reinterpret_cast<std::uintptr_t>(inherited.value));

    SIZE_T size = 0;

    InitializeProcThreadAttributeList(
        nullptr, 1, 0, &size);

    if (!size)
        return false;

    std::vector<unsigned char> storage(size);

    auto attributes =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
            storage.data());

    if (!InitializeProcThreadAttributeList(
            attributes, 1, 0, &size))
        return false;

    if (!UpdateProcThreadAttribute(
            attributes, 0,
            PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            &inherited.value, sizeof(HANDLE),
            nullptr, nullptr)) {

        DeleteProcThreadAttributeList(attributes);
        return false;
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attributes;

    PROCESS_INFORMATION pi{};

    const BOOL started = CreateProcessW(
        exe.c_str(), command.data(),
        nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT,
        nullptr, nullptr,
        &si.StartupInfo, &pi);

    DeleteProcThreadAttributeList(attributes);

    if (!started)
        return false;

    CloseHandle(pi.hThread);

    out.process = pi.hProcess;
    out.ready = ready.release();

    return true;
}

inline bool signalStartupReady(
    std::wstring_view argument) noexcept {

    constexpr std::wstring_view prefix =
        L"--mywave-ready-handle=";

    if (!argument.starts_with(prefix))
        return false;

    argument.remove_prefix(prefix.size());

    if (argument.empty())
        return false;

    std::uintptr_t value = 0;

    constexpr auto maxValue =
        (std::numeric_limits<std::uintptr_t>::max)();

    for (const wchar_t c : argument) {
        if (c < L'0' || c > L'9')
            return false;

        const auto digit =
            static_cast<std::uintptr_t>(c - L'0');

        if (value > (maxValue - digit) / 10)
            return false;

        value = value * 10 + digit;
    }

    if (!value || value == maxValue)
        return false;

    return SetEvent(
        reinterpret_cast<HANDLE>(value)) != FALSE;
}

} // namespace st::app::watchdog

#endif