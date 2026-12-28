#include "ombra-ui/frame_clock.h"

#include "ombra/log.h"

#include <dwmapi.h>  // DwmFlush: the Windows 10 fallback pacing below

#include <atomic>
#include <chrono>
#include <thread>

namespace ombra_ui {

namespace {

// DCompositionWaitForCompositorClock is a Windows 11 dcomp export. dcomp.lib binds it by
// ordinal (1104), and that ordinal's slot is empty on Windows 10 -- an exe importing it the
// ordinary way refuses to load there at all (STATUS_ENTRYPOINT_NOT_FOUND, before main). So
// the function is resolved at runtime, never linked: by name where the export carries one,
// by its Windows 11 ordinal where it doesn't. Both miss on Windows 10.
using CompositorWaitFn = DWORD(WINAPI*)(UINT count, const HANDLE* handles, DWORD timeout_ms);

CompositorWaitFn ResolveCompositorWait() {
    static const CompositorWaitFn fn = [] {
        const HMODULE dcomp = LoadLibraryW(L"dcomp.dll");
        if (!dcomp) return CompositorWaitFn{nullptr};
        if (auto by_name = reinterpret_cast<CompositorWaitFn>(GetProcAddress(dcomp, "DCompositionWaitForCompositorClock")))
            return by_name;
        return reinterpret_cast<CompositorWaitFn>(GetProcAddress(dcomp, MAKEINTRESOURCEA(1104)));
    }();
    return fn;
}

// The Windows 10 stand-in, same contract: handles[i] signalled within timeout_ms ->
// WAIT_OBJECT_0 + i, expiry -> WAIT_TIMEOUT, error -> WAIT_FAILED. DwmFlush blocks until the
// next compositor frame, the pacing the compositor clock gives a generation earlier; when
// DWM isn't presenting it fails at once, so the wait sleeps a slice and lets the deadline
// end it instead of spinning. Like the real wait it may not return while the display is off
// (Modern Standby) -- FrameClock's worker is detached and never joined, so that is fine.
DWORD DwmFlushWait(UINT count, const HANDLE* handles, DWORD timeout_ms) {
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        if (const DWORD r = WaitForMultipleObjects(count, handles, FALSE, 0); r != WAIT_TIMEOUT) return r;
        if (FAILED(DwmFlush())) Sleep(5);
        if (GetTickCount64() >= deadline) return WAIT_TIMEOUT;
    }
}

}  // namespace

struct FrameClock::State {
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);    // set once: the owner is gone
    HANDLE demand = CreateEventW(nullptr, TRUE, FALSE, nullptr);  // set while ticks are wanted
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<bool> pending{false};  // a tick is queued and not yet handled
    UINT msg = 0;
    WaitFn wait = nullptr;

    ~State() {
        if (stop) CloseHandle(stop);
        if (demand) CloseHandle(demand);
    }
};

FrameClock::FrameClock(UINT msg, WaitFn wait) : state_(std::make_shared<State>()) {
    state_->msg = msg;
    state_->wait = wait ? wait : ResolveCompositorWait();
    if (!state_->wait) state_->wait = &DwmFlushWait;  // Windows 10: no compositor-clock wait exists
}

FrameClock::~FrameClock() {
    if (state_->demand) ResetEvent(state_->demand);
    if (state_->stop) SetEvent(state_->stop);
}

void FrameClock::Start(HWND hwnd) {
    if (!state_->stop || !state_->demand) return;
    if (running_ && hwnd == hwnd_) return;
    hwnd_ = hwnd;
    state_->hwnd = hwnd;
    state_->pending = false;  // a tick queued before a Stop may have gone to a window since closed
    running_ = true;
    SetEvent(state_->demand);
    if (!started_) {
        started_ = true;
        std::thread([s = state_] { Run(s); }).detach();
    }
}

void FrameClock::Stop() {
    if (!running_) return;
    running_ = false;
    ResetEvent(state_->demand);
}

void FrameClock::TickHandled() {
    state_->pending = false;
}

void FrameClock::RunOtherMessages() {
    const UINT tick = state_->msg;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kOthersMs);
    MSG m;
    // Everything but the tick, posted messages before input as Windows does, so a key's WM_CHAR and a
    // click's posted work still come before the input after them. Above the tick all are posted.
    while (PeekMessageW(&m, nullptr, tick + 1, 0xFFFF, PM_REMOVE) ||
           PeekMessageW(&m, nullptr, WM_NULL + 1, tick - 1, PM_REMOVE)) {
        if (m.message == WM_QUIT) {  // for the loop that owns this thread
            PostQuitMessage(static_cast<int>(m.wParam));
            return;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
        if (std::chrono::steady_clock::now() >= end) return;
    }
}

void FrameClock::Run(std::shared_ptr<State> s) {
    ombra::Log::SetThreadName("frame-clock");
    const HANDLE parked[2] = {s->stop, s->demand};
    for (;;) {
        if (WaitForMultipleObjects(2, parked, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) return;
        // The timeout keeps frames coming if the clock idles (nothing else on screen changing).
        const DWORD r = s->wait(1, &s->stop, 20);
        // The owner may have gone while the wait ignored the stop handle (the display was off).
        if (r == WAIT_OBJECT_0 || WaitForSingleObject(s->stop, 0) == WAIT_OBJECT_0) return;
        if (r == WAIT_FAILED) Sleep(15);
        if (WaitForSingleObject(s->demand, 0) != WAIT_OBJECT_0) continue;  // stopped meanwhile
        // A post that fails (a full queue) must not leave every later tick suppressed.
        if (!s->pending.exchange(true) && !PostMessageW(s->hwnd.load(), s->msg, 0, 0)) s->pending = false;
    }
}

}  // namespace ombra_ui
