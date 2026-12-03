#pragma once

#include "pipeline/VideoPipeline.h"

namespace pv::ui {

// Centered message shown when there is no image (searching, no signal, busy...).
// Step 1: functional. Step 2 turns it into the polished screen with the logo.
void DrawStatusScreen(const PipelineStatus& status);

} // namespace pv::ui
