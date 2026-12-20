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
    float sharpness = 0.0f; // "Netteté" on screen: 0 = off, up to 1 (AMD CAS)
    ColorRangeOverride colorRange = ColorRangeOverride::Auto;
    // "Nettoyer la compression": a USB 2.0 card sends JPEG (MJPEG). PassView then takes that JPEG instead of
    // Windows' decode of it, and removes its 8x8 squares and ringing on the GPU (Deblock.hlsl), without
    // moving away from what the card sent. Nothing changes for cards that send uncompressed pictures.
    // On by default again: it was off in 1.3.11-1.3.13 after a frozen PC with 1.3.10 (CPU decode then, cards
    // reopened at once); since then the GPU decode, the 1.5 s pause before reopening the card and hours of
    // real play with it on went without a problem. Stored under a new name, so that 1.3.11-1.3.13's default
    // "off" does not carry over.
    bool jpegCleanup = true;
    bool showStats = false;
    // "Images générées": in-between pictures for 30 images/s games, computed by RIFE (+2 capture
    // frames of latency while a 30 images/s game is detected).
    bool frameGen = false;
    // "Précision du mouvement": Haute = RIFE sees the picture 1088 pixels wide instead of 960 (finer
    // motion, about 25 % more GPU work, same latency). Back to Normale for the session if the GPU
    // does not keep up.
    bool frameGenHighPrecision = false;
    // "Fluidité" Max: one more capture frame of delay (+3 frames instead of 2, about 50 ms): a game picture
    // that stays 3 frames gets two in-betweens instead of being shown twice (see FrameGen::SetSmooth).
    bool frameGenSmooth = false;
    // "Fluidité" Prédiction (experimental, wins over frameGenSmooth): no delay; the frame after each new picture
    // shows it pushed half a step along its motion, where that motion goes on (see FrameGen::SetPredict).
    bool frameGenPredict = false;
    // "Carte à 30 images/s : 60 à l'écran": a card that sends only 30 images/s gives no copy to replace.
    // PassView then makes one itself, halfway to the next picture, and RIFE's in-between takes its place
    // (App::HalfTickDue). Only with generated frames on, and only for such a card.
    bool frameGenDouble = true;

    // Advanced
    bool mjpegWithMediaFoundation = false;
    // MJPEG decoded on the GPU (byte for byte libjpeg-turbo's picture, about 1 ms earlier); off = CPU.
    bool mjpegGpuDecode = true;

    // Audio: the card's sound played on an output device. Empty ids = automatic
    // (input: the card's own audio interface, output: Windows default device).
    bool audioEnabled = true;
    std::wstring audioInputId, audioInputName;
    std::wstring audioOutputId, audioOutputName;
    float volume = 1.0f;
    bool muted = false;

    // Virtual camera. Costs nothing while no application reads it.
    bool virtualCamEnabled = true;
    // Send the generated pictures to the camera too (smooth 60 i/s in OBS, +1 frame of delay).
    // Only used while frameGen is on; off = the camera gets the real frames, undelayed.
    bool virtualCamFrameGen = false;
    std::string virtualCamName = "PassView Camera";

    // Ask GitHub at startup whether a newer PassView exists (nothing else is sent).
    bool checkUpdates = true;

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
