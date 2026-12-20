#include "config/Settings.h"

#include <windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "util/Log.h"
#include "util/Strings.h"

using nlohmann::json;

namespace pv {
namespace {

constexpr int kVersion = 1;

template <class T> void Read(const json& j, const char* key, T& out)
{
    try {
        if (auto it = j.find(key); it != j.end() && !it->is_null()) out = it->get<T>();
    } catch (const std::exception& e) {
        log::Warn("Réglage « {} » ignoré ({})", key, e.what());
    }
}

void ReadW(const json& j, const char* key, std::wstring& out)
{
    std::string s;
    Read(j, key, s);
    if (!s.empty()) out = Wide(s);
}

const char* RangeName(ColorRangeOverride r)
{
    switch (r) {
    case ColorRangeOverride::Limited: return "limited";
    case ColorRangeOverride::Full: return "full";
    default: return "auto";
    }
}

} // namespace

std::filesystem::path SettingsPath() { return log::AppDataDir() / L"settings.json"; }

Settings LoadSettings()
{
    Settings s;
    const auto path = SettingsPath();
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        log::Info("Pas de réglages enregistrés: premier lancement");
        return s;
    }
    std::stringstream buf;
    buf << in.rdbuf();
    const json j = json::parse(buf.str(), nullptr, /*allow_exceptions=*/false, /*ignore_comments=*/true);
    if (j.is_discarded() || !j.is_object()) {
        log::Warn("settings.json illisible: réglages par défaut (l'ancien fichier est gardé en .bak)");
        std::error_code ec;
        auto bak = path;
        bak += L".bak";
        std::filesystem::copy_file(path, bak, std::filesystem::copy_options::overwrite_existing, ec);
        return s;
    }

    Read(j, "firstRunDone", s.firstRunDone);
    if (j.contains("video") && j["video"].is_object()) {
        const json& v = j["video"];
        ReadW(v, "deviceName", s.deviceName);
        ReadW(v, "deviceLink", s.deviceLink);
        Read(v, "autoMode", s.autoMode);
        Read(v, "width", s.modeWidth);
        Read(v, "height", s.modeHeight);
        Read(v, "fps", s.modeFps);
        Read(v, "format", s.modeFormat);
        Read(v, "mjpegWithMediaFoundation", s.mjpegWithMediaFoundation);
        Read(v, "mjpegGpuDecode", s.mjpegGpuDecode);
    }
    if (j.contains("display") && j["display"].is_object()) {
        const json& d = j["display"];
        Read(d, "vsync", s.vsync);
        Read(d, "stretch", s.stretch);
        Read(d, "sharpness", s.sharpness);
        if (!(s.sharpness >= 0.0f && s.sharpness <= 1.0f)) s.sharpness = 0.0f; // NaN or out of range: off
        Read(d, "showStats", s.showStats);
        Read(d, "jpegCleanupOn", s.jpegCleanup); // "jpegCleanupOptIn" (1.3.11-1.3.13, off by default): ignored
        Read(d, "frameGeneration", s.frameGen); // "frameGenerationMethod" (Rapide/Qualité IA) is gone: ignored
        std::string precision;
        Read(d, "frameGenerationPrecision", precision);
        s.frameGenHighPrecision = precision == "high";
        Read(d, "frameGenerationSmooth", s.frameGenSmooth);
        Read(d, "frameGenerationPredict", s.frameGenPredict);
        Read(d, "frameGenerationDouble30", s.frameGenDouble);
        std::string range;
        Read(d, "colorRange", range);
        s.colorRange = range == "limited" ? ColorRangeOverride::Limited
                     : range == "full"    ? ColorRangeOverride::Full
                                          : ColorRangeOverride::Auto;
    }
    if (j.contains("audio") && j["audio"].is_object()) {
        const json& a = j["audio"];
        Read(a, "enabled", s.audioEnabled);
        ReadW(a, "inputId", s.audioInputId);
        ReadW(a, "inputName", s.audioInputName);
        ReadW(a, "outputId", s.audioOutputId);
        ReadW(a, "outputName", s.audioOutputName);
        Read(a, "volume", s.volume);
        Read(a, "muted", s.muted);
        s.volume = std::clamp(s.volume, 0.0f, 1.0f);
    }
    if (j.contains("virtualCamera") && j["virtualCamera"].is_object()) {
        Read(j["virtualCamera"], "enabled", s.virtualCamEnabled);
        Read(j["virtualCamera"], "name", s.virtualCamName);
        Read(j["virtualCamera"], "generatedFrames", s.virtualCamFrameGen);
        if (s.virtualCamName.empty()) s.virtualCamName = "PassView Camera";
    }
    if (j.contains("updates") && j["updates"].is_object()) Read(j["updates"], "check", s.checkUpdates);
    if (j.contains("window") && j["window"].is_object()) {
        const json& w = j["window"];
        Read(w, "x", s.windowX);
        Read(w, "y", s.windowY);
        Read(w, "width", s.windowW);
        Read(w, "height", s.windowH);
        Read(w, "maximized", s.windowMaximized);
        Read(w, "fullscreen", s.fullscreen);
    }
    log::Info("Réglages chargés depuis {}", Utf8(path.wstring()));
    return s;
}

bool SaveSettings(const Settings& s)
{
    json j;
    j["version"] = kVersion;
    j["firstRunDone"] = s.firstRunDone;
    j["video"] = {
        {"deviceName", Utf8(s.deviceName)},
        {"deviceLink", Utf8(s.deviceLink)},
        {"autoMode", s.autoMode},
        {"width", s.modeWidth},
        {"height", s.modeHeight},
        {"fps", s.modeFps},
        {"format", s.modeFormat},
        {"mjpegWithMediaFoundation", s.mjpegWithMediaFoundation},
        {"mjpegGpuDecode", s.mjpegGpuDecode},
    };
    j["display"] = {
        {"vsync", s.vsync},
        {"stretch", s.stretch},
        {"sharpness", s.sharpness},
        {"showStats", s.showStats},
        {"jpegCleanupOn", s.jpegCleanup},
        {"frameGeneration", s.frameGen},
        {"frameGenerationPrecision", s.frameGenHighPrecision ? "high" : "normal"},
        {"frameGenerationSmooth", s.frameGenSmooth},
        {"frameGenerationPredict", s.frameGenPredict},
        {"frameGenerationDouble30", s.frameGenDouble},
        {"colorRange", RangeName(s.colorRange)},
    };
    j["audio"] = {
        {"enabled", s.audioEnabled},
        {"inputId", Utf8(s.audioInputId)},
        {"inputName", Utf8(s.audioInputName)},
        {"outputId", Utf8(s.audioOutputId)},
        {"outputName", Utf8(s.audioOutputName)},
        {"volume", s.volume},
        {"muted", s.muted},
    };
    j["virtualCamera"] = {
        {"enabled", s.virtualCamEnabled}, {"name", s.virtualCamName}, {"generatedFrames", s.virtualCamFrameGen}};
    j["updates"] = {{"check", s.checkUpdates}};
    j["window"] = {
        {"x", s.windowX},
        {"y", s.windowY},
        {"width", s.windowW},
        {"height", s.windowH},
        {"maximized", s.windowMaximized},
        {"fullscreen", s.fullscreen},
    };

    const auto path = SettingsPath();
    auto tmp = path;
    tmp += L".tmp";
    {
        // Written and flushed to the disk before it replaces settings.json: a PC that loses power or
        // freezes right after a save used to leave a settings.json full of zeros (the rename reached the
        // disk, the bytes had not), and every setting was lost.
        const std::string text = j.dump(2);
        HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            log::Error("Impossible d'écrire {}", Utf8(tmp.wstring()));
            return false;
        }
        DWORD written = 0;
        const bool ok = WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
                        written == text.size() && FlushFileBuffers(f);
        CloseHandle(f);
        if (!ok) {
            log::Error("Impossible d'écrire {} (erreur {})", Utf8(tmp.wstring()), GetLastError());
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        log::Error("Impossible de remplacer settings.json (erreur {})", GetLastError());
        return false;
    }
    return true;
}

} // namespace pv
