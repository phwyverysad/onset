// Onset engine.
//
// Build: powershell -ExecutionPolicy Bypass -File build.ps1
// Run:   build\Release\onset.exe                                    (the real default: resident
//          forever, no argv. Creates a hidden window the tray routes to, starts PipeServer on
//          \\.\pipe\OmbraEngine, and runs the capture/encode/pace/hotkey machinery. Ring length is
//          config's buffer.seconds (60s). Exit via the window's close (the tray's Exit). No
//          auto-save on exit — that behavior is timedtest's, not the resident engine's.)
//        build\Release\onset.exe timedtest [total_seconds] [buffer_seconds] [output.mp4]
//          (an explicit scriptable test harness. default: 15s captured; buffer_seconds defaults to
//          config's buffer.seconds unless overridden here; Alt+F10 (or config's
//          hotkeys.save_replay) saves; a final auto-save also fires at total_seconds if the hotkey
//          was never pressed)
//        build\Release\onset.exe gputest [--pid <n>]                 (GPU topology)
//        build\Release\onset.exe capturebench                        (draws a small window on
//          screen for a few seconds to measure capture latency; run this yourself, it is never
//          launched automatically, see capturebench.cpp's safety contract)
//        build\Release\onset.exe amfprobe                            (the out-of-process AMF
//          probe the engine spawns, amf_probe.h)
//        build\Release\onset.exe qsvprobe                            (the same for Intel Quick
//          Sync, qsv_probe.h)
//        build\Release\onset.exe encprobe backend=1 luid=... size=...  (the test encode that
//          lets a GPU encode again after a hang, encoder_health.h)
//        build\Release\onset.exe --help                              (every config key)
// Tests live in ombra-tests.exe (tests/).

#include "ombra/engine.h"
#include "ombra-ui/ui_entry.h"

#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <string>
#include <vector>

// onset.exe is WIN32-subsystem so the resident engine (Run-key autostart, onset-ui's
// CREATE_NO_WINDOW spawn) never flashes or holds open a console window — the thing this change
// exists to fix. Mirrors ombra-ui/main.cpp's RunUi(): only rebind to the console screen buffer
// when stdout/stderr aren't already pointing somewhere (freopen to CONOUT$ unconditionally would
// silently discard output redirected to a file by a test script), so `timedtest`/`gputest`/etc.
// invoked from an interactive terminal still print into it.
//
// The resident engine (no arguments) never attaches: one started from a terminal (`ombra start`)
// would otherwise share it, and that terminal's Ctrl+C or closing would end the engine.
int APIENTRY wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    wchar_t*  cmdline = GetCommandLineW();
    int       argc    = 0;
    wchar_t** argv    = CommandLineToArgvW(cmdline, &argc);
    if (argc > 1 && GetStdHandle(STD_OUTPUT_HANDLE) == nullptr && AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        freopen_s(&fp, "CONOUT$", "w", stderr);
    }
    // The merged UI: `onset --ui ...` is the old onset-ui.exe's entry (overlay, --toast,
    // --selftest, --snapshots, --drive). The resident engine itself never takes this path --
    // its overlay/toasts run on in-process threads.
    if (argc > 1 && std::wstring(argv[1]) == L"--ui") {
        std::vector<std::wstring> args;
        for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
        const int rc = ombra_ui::RunUiEntry(args, /*in_engine_thread=*/false);
        if (argv) LocalFree(argv);
        return rc;
    }
    const int rc = RunEngine(argc, argv);
    if (argv) LocalFree(argv);
    return rc;
}
