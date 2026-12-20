#pragma once

#include <string>

#include "pipeline/VideoPipeline.h"

namespace pv {

struct AppOptions {
    PipelineConfig pipeline;
    bool listModes = false;
    bool showHelp = false;
    bool vsync = false;
    bool fullscreen = false;
    bool showStats = false;
    double runSeconds = 0.0; // > 0: measure for N seconds, export CSV, quit (benchmark)
    // --frame-gen: 0 = saved setting, 1 = off, 2 = on (this run only)
    int frameGen = 0;
    // --precision: 0 = saved setting, 1 = Normale, 2 = Haute (this run only)
    int precision = 0;
    // --fluidite: 0 = saved setting, 1 = Normale, 2 = Max (this run only)
    int smooth = 0;
    int double30 = 0; // --double30 on|off (0 = the saved setting)
    int settingsTab = -1; // --reglages <onglet>: the settings open on that tab (ui::UiLayer::SettingsTab)
    // --nettoyage: 0 = saved setting, 1 = off, 2 = on (this run only)
    int jpegCleanup = 0;

    // Virtual camera registration, run in a separate (possibly elevated) PassView process.
    enum class CameraCommand { None, Install, Uninstall } cameraCommand = CameraCommand::None;
    bool cameraMachine = false; // false = current user only (no administrator rights)
    std::wstring cameraName;
    std::string error;       // non-empty if the command line was invalid
};

AppOptions ParseCommandLine();

const wchar_t* HelpText();

// Prints to the parent console when launched from a terminal; returns false if none.
bool WriteToParentConsole(const std::wstring& text);

} // namespace pv
