// Small helpers shared by the engine and the test harness.
#pragma once

#include <windows.h>
#include <objbase.h>  // CoInitializeEx; WIN32_LEAN_AND_MEAN leaves it out

#include <cstdint>
#include <string>

namespace ombra {

std::string  NarrowUtf8(const std::wstring& w);
std::wstring WideFromUtf8(const std::string& s);

int64_t QpcNow();
int64_t QpcFrequency();

// Asks Windows to treat this process as background work (power throttling / EcoQoS execution
// speed) while `enabled`, or clears that request when off: the scheduler may run it at lower
// speed/power when it is not on the critical path, which is exactly the resident recorder between
// key presses. Windows lifts the throttle on its own when the work demands it, so capture pacing
// is unaffected. Logged once per state change; a refusal (an old API on some SKU) never stops the
// caller.
void ApplyPowerSaving(bool enabled);

// The exe a process was started from, of any length; empty when it can't be asked. By id it opens
// the process with PROCESS_QUERY_LIMITED_INFORMATION, which Windows also grants for a game under
// anti-cheat protection.
std::wstring ProcessImagePath(HANDLE process);
std::wstring ProcessImagePath(DWORD pid);

// Creates every missing directory in `path`'s parent chain. Returns false (and logs) instead of
// dying: a save target that can't be created is a failed save, never a dead engine.
// `error` (nullable) gets the GetLastError of the directory that failed, 0 on success;
// `failed_dir` (nullable) that directory, empty on success.
bool EnsureParentDir(const std::wstring& path, DWORD* error = nullptr, std::wstring* failed_dir = nullptr);
// Where EnsureParentDir's walk starts: past C: or \\server\share, npos when `dir` is a share's root.
size_t FirstCreatableDirOffset(const std::wstring& dir);

// Whether a file of about `bytes` can go at `path`: creates its folder, checks the disk's room and
// that the folder takes a new file. False is a removed drive, a full disk or a read-only folder.
bool FolderTakesFile(const std::wstring& path, uint64_t bytes);
// Why it doesn't, for an error report.
struct FolderCheck {
    std::string refusal;                  // "" when it takes the file, else "no_folder", "no_volume", "full", "not_writable"
    uint64_t    free_bytes = UINT64_MAX;  // the volume's room; UINT64_MAX when it couldn't be read
    DWORD       error      = 0;           // GetLastError of the call that refused; 0 for "full"
    std::wstring failed_dir;              // "no_folder": the folder that couldn't be created;
                                          // "not_writable": the folder that refused the file
    // Whether the refusing folder's volume says it is read-only (FILE_READ_ONLY_VOLUME): 1 yes,
    // 0 no, -1 unreadable or not asked (asked only for ERROR_WRITE_PROTECT, which alone doesn't
    // say it: a filter driver can return it for a folder on a writable volume).
    int8_t      volume_read_only = -1;
};
FolderCheck CheckFolder(const std::wstring& path, uint64_t bytes);

// `path` if it can take the file, else `fallback` if that can (empty: no fallback), else empty.
std::wstring PickWritablePath(const std::wstring& path, const std::wstring& fallback, uint64_t bytes);

// Current refresh rate of `device` ("primary", or a `\\.\DISPLAYn` name as MonitorSpec carries
// it), rounded to the nearest Hz from the exact rate the display path runs at (143.98 -> 144,
// 59.94 -> 60). Falls back to DEVMODE's whole-Hz figure, which rounds down. 0 if neither reads.
int DisplayRefreshHz(const std::string& device);

// Windows' "Choose your app mode" (Settings > Personalisation > Colours): true for Light, and when
// the value can't be read (Windows' own default).
bool WindowsAppsUseLightTheme();

// The oldest Windows Onset runs on: Windows 10, version 2004 (build 19041) -- the first release
// with the cursor-capture toggle (GraphicsCaptureSession.IsCursorCaptureEnabled) and
// WDA_EXCLUDEFROMCAPTURE, past the 1903 floor of the capture interop's monitor target and the
// high-resolution waitable timer. The installer enforces the same floor (ombra.iss MinVersion,
// install.ps1). Windows 11-only extras (borderless capture, per-app audio, the compositor-clock
// wait) are detected at runtime and degrade; they never gate the build.
inline constexpr int kMinWindowsBuild = 19041;

// HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\CurrentBuildNumber (19045 = Windows 10 22H2,
// 22000 = Windows 11 21H2, 26100 = 24H2): read from the registry, not the version APIs, which
// compatibility shims cap at Windows 8 for apps without a supportedOS manifest entry. 0 when the
// value can't be read.
int OsBuildNumber();

// "Windows 11" from build 22000, "Windows 10" from build 10240, plain "Windows" below or unknown.
const char* WindowsProductName(int build);

struct ComInit {
    ComInit() { CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
    ~ComInit() { CoUninitialize(); }
};

}  // namespace ombra
