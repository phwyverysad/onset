// Running the overlay/toast UI inside the engine's own process (onset.exe --ui, or a thread
// the engine starts for the overlay/toasts). The UI used to be a separate onset-ui.exe process;
// it now lives in the engine binary, so there is one Onset process to see, update and stop.
#pragma once

#include <string>
#include <vector>

namespace ombra_ui {

// `args` excludes argv[0]. With `in_engine_thread` the UI runs on a thread this process's
// engine already owns: process-wide init the engine did (log, crash handler, process tag, DPI
// awareness) is left alone, and the engine's own pipe is the one the overlay connects to.
// Without it (onset.exe --ui as the main entry) the full onset-ui.exe startup runs.
int RunUiEntry(const std::vector<std::wstring>& args, bool in_engine_thread);

}  // namespace ombra_ui
