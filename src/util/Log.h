#pragma once

#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <utility>

// Small thread-safe file logger: %APPDATA%\PassView\logs\passview.log (UTF-8).
// Never called per frame: only for state changes and errors.
namespace pv::log {

enum class Level { Debug, Info, Warn, Error };

void Init();
void Shutdown();
void Write(Level level, std::string_view message);

// %APPDATA%\PassView (created on demand). Falls back to the exe folder.
std::filesystem::path AppDataDir();
std::filesystem::path LogFilePath();

template <class... Args> void Debug(std::format_string<Args...> fmt, Args&&... args)
{
    Write(Level::Debug, std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args> void Info(std::format_string<Args...> fmt, Args&&... args)
{
    Write(Level::Info, std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args> void Warn(std::format_string<Args...> fmt, Args&&... args)
{
    Write(Level::Warn, std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args> void Error(std::format_string<Args...> fmt, Args&&... args)
{
    Write(Level::Error, std::format(fmt, std::forward<Args>(args)...));
}

} // namespace pv::log
