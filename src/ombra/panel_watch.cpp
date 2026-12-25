#include "ombra/panel_watch.h"

#include "ombra/fullscreen.h"
#include "ombra/log.h"

#include <utility>

namespace ombra {

PanelsShown LookForPanels(uint32_t pid) {
    const std::vector<WindowCandidate> windows = SnapshotTargetWindows();
    const int                          game    = GameWindowOf(windows, pid);
    return DecidePanels(true, windows, game, game >= 0 && GameOwnsDisplay(windows[static_cast<size_t>(game)].id));
}

void PanelWatch::Watch(uint32_t pid) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || pid == pid_) return;
    pid_  = pid;
    told_ = std::nullopt;
    back_ = false;
    if (!pid) {
        if (timer_) SetThreadpoolTimer(timer_, nullptr, 0, 0);
        return;
    }
    if (!timer_) timer_ = CreateThreadpoolTimer(&PanelWatch::OnTimer, this, nullptr);
    if (!timer_) {
        Log::Warn("panels: no thread pool: none are shown");
        return;
    }
    if (!looking_) ArmLocked(0);
}

std::optional<PanelsShown> PanelWatch::Now() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return told_;
}

void PanelWatch::Stop() {
    PTP_TIMER timer = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        pid_     = 0;
        told_    = std::nullopt;
        timer    = std::exchange(timer_, nullptr);
    }
    if (!timer) return;
    SetThreadpoolTimer(timer, nullptr, 0, 0);
    WaitForThreadpoolTimerCallbacks(timer, TRUE);
    CloseThreadpoolTimer(timer);
}

void PanelWatch::ArmLocked(DWORD ms) {
    ULARGE_INTEGER due{};
    due.QuadPart = static_cast<ULONGLONG>(-static_cast<LONGLONG>(ms) * 10000);
    FILETIME at{due.LowPart, due.HighPart};
    SetThreadpoolTimer(timer_, &at, 0, 0);
}

void CALLBACK PanelWatch::OnTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
    static_cast<PanelWatch*>(context)->Tick();
}

void PanelWatch::Tick() {
    uint32_t pid = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || !pid_ || looking_) return;
        looking_ = true;
        pid      = pid_;
    }
    const PanelsShown now  = look_(pid);
    bool              tell = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        looking_ = false;
        if (stopped_ || !pid_) return;
        if (pid_ != pid) {  // another game meanwhile
            ArmLocked(0);
            return;
        }
        // Gone at once, back only when it lasts: each return may cost the game a few seconds of its
        // direct path to the screen.
        const bool again = now == PanelsShown::kShown && told_ && *told_ != now;
        tell             = told_ != now && (!again || back_);
        back_            = again && !back_;
        if (tell) told_ = now;
        ArmLocked(period_ms_);
    }
    if (tell) changed_();
}

}  // namespace ombra
