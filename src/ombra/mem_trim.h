// Working-set trim for the resident engine.
//
// SetProcessWorkingSetSize(-1, -1) is the documented "empty working set" call: every page the
// process is not actively touching leaves its working set (dirty private pages go through the
// paged pool's writeback first, clean ones are simply dropped). Commit charge and the data stay
// exactly as they were, and the next touch faults the page back in. It only helps when the pages
// are dead weight for the moment -- after a disarm released the capture ring, after a save or its
// poster let go of their multi-megabyte staging buffers -- so the callers are those idle points,
// not the capture/encode path.
#pragma once

#include <windows.h>

namespace ombra {

// Cheap (~10 ms for a process holding a few hundred MB); never call it from the pacer thread.
inline void TrimWorkingSet() {
    ::SetProcessWorkingSetSize(::GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

}  // namespace ombra
