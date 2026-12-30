// Screenshot PNG encoding.
//
// WIC (Windows Imaging Component), not a vendored PNG library — same posture as WASAPI/Media
// Foundation elsewhere in this codebase: an OS API, not a third-party dependency, for a part that
// isn't the project's hard part (the hard parts — NVENC setup, MP4 box math — are hand-rolled;
// PNG encoding is neither novel nor worth reinventing).
#pragma once

#include <d3d11.h>  // ID3D11Texture2D (ReadStagingTextureBgra)

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

// Encodes a BGRA8 buffer (DXGI_FORMAT_B8G8R8A8_UNORM byte order — same as WIC's
// GUID_WICPixelFormat32bppBGRA, confirmed against Capture::ReadSlotRegionBGRA's own comment, no
// swizzle needed) as a PNG at `path`. `row_pitch` is the buffer's actual stride in bytes — a
// mapped D3D11 staging texture is not guaranteed tightly packed, and `bgra` must be at least
// `row_pitch * height` bytes.
//
// Alpha is forced to 0xFF in a local copy before encoding: WGC surfaces are not guaranteed
// opaque, and a straight 32bpp encode of non-opaque alpha produces a PNG that looks correct in
// some viewers and transparent-over-black in others.
//
// Must be called with COM already initialized on the caller's thread (CoInitializeEx) — WIC is a
// COM API, same requirement mux.cpp's AacEncoder already has for Media Foundation.
bool WriteBgraPng(const std::wstring& path, uint32_t width, uint32_t height, uint32_t row_pitch,
                   const std::vector<uint8_t>& bgra);

// Decodes `path` back to tightly-packed BGRA8, converting to GUID_WICPixelFormat32bppBGRA
// regardless of the file's stored format. Plays two roles: capture_gpu_tests (fill a known
// colour, screenshot it, decode and compare) and the Clips screen's poster reader in onset-ui
// (which links this file -- see CMakeLists.txt's onset-ui sources).
bool ReadPngAsBgra(const std::wstring& path, uint32_t& out_width, uint32_t& out_height,
                    std::vector<uint8_t>& out_bgra);

// Scales BGRA8 down to `target_w` pixels wide (never up; aspect preserved, height at least 1),
// tightly packed on output. An already-small-enough frame is copied with its row padding
// stripped. False on inconsistent dimensions or any WIC failure. The poster's one scale:
// the engine writes it at save time and the Clips screen's decoder fallback reuses the same
// width, so a clip's preview is the same size however it was made.
bool ScaleBgraDownToWidth(uint32_t width, uint32_t height, uint32_t row_pitch,
                          const std::vector<uint8_t>& bgra, uint32_t target_w, uint32_t& out_width,
                          uint32_t& out_height, std::vector<uint8_t>& out_bgra);

// A clip's poster PNG at `path`: `bgra` scaled to at most 480 px wide (ScaleBgraDownToWidth),
// then WriteBgraPng. Written by the engine at save time from the live frame (engine.cpp's
// poster worker), so the Clips grid can preview a clip without decoding it -- on a machine
// whose Windows has no decoder for the clip's codec (no AV1/HEVC Video Extension), the shell
// thumbnail and the in-app player both fail, and the poster is the only preview there is.
bool WritePosterPng(const std::wstring& path, uint32_t width, uint32_t height, uint32_t row_pitch,
                    const std::vector<uint8_t>& bgra);

// Maps a staging texture (Capture::CopySlotToStagingTexture's output) on its own device's
// immediate context and copies it out row-pitch-preserved BGRA8. This is the slow half of a
// screenshot/poster grab (Map waits for the GPU copy) -- it belongs on a worker thread, never
// the pacer's (engine.cpp's callback only submits the copy; see CopySlotToStagingTexture).
// Null or non-staging textures fail cleanly.
bool ReadStagingTextureBgra(ID3D11Texture2D* staging, uint32_t& out_width, uint32_t& out_height,
                            uint32_t& out_pitch, std::vector<uint8_t>& out_bgra);

}  // namespace ombra
