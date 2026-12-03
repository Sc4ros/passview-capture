#include "util/Log.h"

#include <windows.h>
#include <shlobj.h>

#include <cstdio>
#include <mutex>

namespace pv::log {
namespace {

std::mutex g_mutex;
FILE* g_file = nullptr;

constexpr uintmax_t kMaxLogBytes = 4 * 1024 * 1024;

const char* LevelName(Level l)
{
    switch (l) {
    case Level::Debug: return "DEBUG";
    case Level::Info: return "INFO ";
    case Level::Warn: return "WARN ";
    case Level::Error: return "ERROR";
    }
    return "?";
}

std::filesystem::path ExeDir()
{
    wchar_t buf[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return std::filesystem::path(buf).parent_path();
}

} // namespace

std::filesystem::path AppDataDir()
{
    static const std::filesystem::path dir = [] {
        std::filesystem::path base;
        PWSTR roaming = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, KF_FLAG_CREATE, nullptr, &roaming)) && roaming) {
            base = std::filesystem::path(roaming) / L"PassView";
        }
        CoTaskMemFree(roaming);
        std::error_code ec;
        if (base.empty() || (!std::filesystem::create_directories(base, ec) && ec)) base = ExeDir();
        return base;
    }();
    return dir;
}

std::filesystem::path LogFilePath() { return AppDataDir() / L"logs" / L"passview.log"; }

void Init()
{
    std::lock_guard lock(g_mutex);
    if (g_file) return;
    const auto path = LogFilePath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    // Simple rotation: keep the previous session's log as passview.1.log when it grows too big.
    if (std::filesystem::exists(path, ec) && std::filesystem::file_size(path, ec) > kMaxLogBytes) {
        auto old = path;
        old.replace_filename(L"passview.1.log");
        std::filesystem::remove(old, ec);
        std::filesystem::rename(path, old, ec);
    }
    g_file = _wfsopen(path.c_str(), L"ab", _SH_DENYNO); // a second instance must still be able to log
}

void Shutdown()
{
    std::lock_guard lock(g_mutex);
    if (g_file) {
        fclose(g_file);
        g_file = nullptr;
    }
}

void Write(Level level, std::string_view message)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    const std::string line = std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} [{}] [{:5}] {}\r\n", st.wYear,
        st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, LevelName(level),
        GetCurrentThreadId(), message);

    OutputDebugStringA(line.c_str());
    std::lock_guard lock(g_mutex);
    if (g_file) {
        fwrite(line.data(), 1, line.size(), g_file);
        fflush(g_file);
    }
}

} // namespace pv::log
