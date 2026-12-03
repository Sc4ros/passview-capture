#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace pv {

enum class ColorRangeOverride { Auto, Limited, Full };

// Everything the user can change, persisted in %APPDATA%\PassView\settings.json.
// Unknown or invalid values fall back to defaults: a broken file never prevents startup.
struct Settings {
    bool firstRunDone = false;

    // Video source. Empty link = automatic choice.
    std::wstring deviceName;
    std::wstring deviceLink;
    bool autoMode = true;
    uint32_t modeWidth = 0;
    uint32_t modeHeight = 0;
    double modeFps = 0.0;
    std::string modeFormat; // "NV12", "YUY2", "MJPEG" or empty

    // Display
    bool vsync = false;
    bool stretch = false; // false = keep aspect ratio
    ColorRangeOverride colorRange = ColorRangeOverride::Auto;
    bool showStats = false;

    // Advanced
    bool mjpegWithMediaFoundation = false;

    // Audio (step 4)
    float volume = 1.0f;
    bool muted = false;

    // Virtual camera (step 3)
    bool virtualCamEnabled = false;
    std::string virtualCamName = "PassView Camera";

    // Window
    int windowX = INT32_MIN, windowY = INT32_MIN, windowW = 0, windowH = 0;
    bool windowMaximized = false;
    bool fullscreen = false;
};

std::filesystem::path SettingsPath();

// Never throws. Returns defaults if the file is missing or unreadable.
Settings LoadSettings();

// Atomic: writes settings.json.tmp then replaces settings.json.
bool SaveSettings(const Settings& s);

} // namespace pv
