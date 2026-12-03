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
    std::string error;       // non-empty if the command line was invalid
};

AppOptions ParseCommandLine();

const wchar_t* HelpText();

// Prints to the parent console when launched from a terminal; returns false if none.
bool WriteToParentConsole(const std::wstring& text);

} // namespace pv
