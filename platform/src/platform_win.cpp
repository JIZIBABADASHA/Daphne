// platform.h on Windows.
#include "daphne/platform/platform.h"

#include <windows.h>
#include <avrt.h>
#include <timeapi.h>

#include <vector>

namespace daphne::platform {

namespace {

std::string utf8(const wchar_t* w, int n) {
    if (n <= 0) return {};
    const int m = WideCharToMultiByte(CP_UTF8, 0, w, n, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(m), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, n, s.data(), m, nullptr, nullptr);
    return s;
}

thread_local bool t_realtime = false;   // in_realtime_scope

}  // namespace

bool in_realtime_scope() { return t_realtime; }

RealtimeScope::RealtimeScope() {
    outer_ = t_realtime;
    t_realtime = true;
    timeBeginPeriod(1);
    PROCESS_POWER_THROTTLING_STATE pt{};
    pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    pt.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
    DWORD task = 0;
    handle_ = AvSetMmThreadCharacteristicsW(L"Audio", &task);
    realtime_ = handle_ != nullptr;
    fp_ = fp_control();
    set_fp_control(with_flush_to_zero(fp_));
}

RealtimeScope::~RealtimeScope() {
    set_fp_control(fp_);
    if (handle_) AvRevertMmThreadCharacteristics(handle_);
    timeEndPeriod(1);
    t_realtime = outer_;
}

RealtimeHelperScope::RealtimeHelperScope() {
    DWORD task = 0;
    handle_ = AvSetMmThreadCharacteristicsW(L"Audio", &task);
}

RealtimeHelperScope::~RealtimeHelperScope() {
    if (handle_) AvRevertMmThreadCharacteristics(handle_);
}

bool set_thread_priority(Priority p) {
    int v = THREAD_PRIORITY_NORMAL;
    switch (p) {
        case Priority::Background: v = THREAD_MODE_BACKGROUND_BEGIN; break;
        case Priority::BelowNormal: v = THREAD_PRIORITY_BELOW_NORMAL; break;
        case Priority::Normal: v = THREAD_PRIORITY_NORMAL; break;
        case Priority::AboveNormal: v = THREAD_PRIORITY_ABOVE_NORMAL; break;
    }
    return SetThreadPriority(GetCurrentThread(), v) != 0;
}

Priority thread_priority() {
    const int v = GetThreadPriority(GetCurrentThread());
    if (v == THREAD_PRIORITY_ERROR_RETURN || v == THREAD_PRIORITY_NORMAL) return Priority::Normal;
    return v < THREAD_PRIORITY_NORMAL ? Priority::BelowNormal : Priority::AboveNormal;
}

std::optional<std::string> get_env(const char* name) {
    const std::string n = name;
    const std::wstring wn(n.begin(), n.end());   // variable names are ASCII
    const DWORD len = GetEnvironmentVariableW(wn.c_str(), nullptr, 0);
    if (len == 0) return std::nullopt;
    std::vector<wchar_t> buf(len);
    const DWORD got = GetEnvironmentVariableW(wn.c_str(), buf.data(), len);
    if (got == 0 || got >= len) return std::string{};
    return utf8(buf.data(), static_cast<int>(got));
}

std::filesystem::path user_cache_dir() {
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (len == 0) return {};
    std::wstring buf(len, L'\0');
    const DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", buf.data(), len);
    if (got == 0 || got >= len) return {};
    buf.resize(got);
    return std::filesystem::path(buf);
}

FILE* open_file(const std::filesystem::path& p, const char* mode) {
    std::wstring m;
    for (const char* c = mode; *c; ++c) m += static_cast<wchar_t>(*c);
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), m.c_str()) != 0) return nullptr;
    return f;
}

bool seek_file(FILE* f, int64_t offset) { return _fseeki64(f, offset, SEEK_SET) == 0; }

uint64_t thread_tag() { return GetCurrentThreadId(); }

// Through the Win32 conversions, which replace invalid sequences with U+FFFD: std::filesystem's own
// (u8string, the char8_t constructor) throw on them, and NTFS allows names with unpaired surrogates.
std::filesystem::path path_from_utf8(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return std::filesystem::path(std::move(w));
}

std::string path_to_utf8(const std::filesystem::path& p) {
    const std::wstring& w = p.native();
    return utf8(w.data(), static_cast<int>(w.size()));
}

void* load_library(const std::filesystem::path& p, std::string* error) {
    HMODULE h = LoadLibraryExW(p.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!h && error) *error = "cannot load " + path_to_utf8(p) + " (error " + std::to_string(GetLastError()) + ")";
    return reinterpret_cast<void*>(h);
}

void* library_symbol(void* lib, const char* name) {
    return lib ? reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name)) : nullptr;
}

}  // namespace daphne::platform
