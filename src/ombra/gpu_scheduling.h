// Whether Windows runs a GPU with hardware-accelerated GPU scheduling.
#pragma once

#include <windows.h>
#include <d3d11.h>

namespace ombra {

// On right now for `device`'s GPU, whatever Settings says about the next restart. False when Windows
// doesn't say.
bool HardwareSchedulingOn(ID3D11Device* device);

}  // namespace ombra
