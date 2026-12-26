#include "ombra/panel_watch.h"

#include "ombra/fullscreen.h"
#include "ombra/log.h"
#include "ombra/util.h"

#include <algorithm>
#include <utility>

namespace ombra {

PanelScreen LookForPanels(uint32_t pid) {
    const std::vector<WindowCandidate> windows = SnapshotTargetWindows();
    const int                          game    = GameWindowOf(windows, pid);
    PanelScreen                        out = DecidePanels(windows, game, game >= 0 && GameOwnsDisplay(windows[static_cast<size_t>(game)].id));
    out.displays = ActiveDisplays();
    out.covered  = CoveredDisplays(windows, out.displays, pid);
    if (game >= 0) {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(windows[static_cast<size_t>(game)].id));
        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) out.game_device = NarrowUtf8(info.szDevice);
    }
    return out;
}

void PanelWatch::Watch(std::optional<uint32_t> pid) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || pid == pid_) return;
    pid_  = pid;
    told_ = std::nullopt;
    back_ = lost_ = bare_ = false;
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

std::optional<PanelScreen> PanelWatch::Now() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return told_;
}

void PanelWatch::Stop() {
    PTP_TIMER timer = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        pid_     = std::nullopt;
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
        pid      = *pid_;
    }
    PanelScreen now  = look_(pid);
    bool        tell = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        looking_ = false;
        if (stopped_ || !pid_) return;
        if (pid_ != pid) {  // another game meanwhile
            ArmLocked(0);
            return;
        }
        if (now.game_device.empty() && told_) now.game_device = told_->game_device;  // where its next window is likely
        // While the displays are being switched Windows may leave one out, or say nothing at all: a panel
        // there would jump over the game and back.
        const bool lost = told_ && std::any_of(told_->displays.begin(), told_->displays.end(), [&](const ActiveDisplay& was) {
            return std::none_of(now.displays.begin(), now.displays.end(), [&](const ActiveDisplay& d) { return d.id == was.id; });
        });
        if (lost && (!lost_ || now.displays.empty())) now.displays = told_->displays;
        lost_ = lost;
        // The same for what hides them: a program changing its window, or a switch from one to another.
        const bool bare = told_ && std::any_of(told_->covered.begin(), told_->covered.end(), [&](const std::string& was) {
            return std::find(now.covered.begin(), now.covered.end(), was) == now.covered.end();
        });
        if (bare && !bare_)
            for (const std::string& was : told_->covered)
                if (std::find(now.covered.begin(), now.covered.end(), was) == now.covered.end()) now.covered.push_back(was);
        std::sort(now.covered.begin(), now.covered.end());
        bare_ = bare && !bare_;
        // Gone at once, back only when it lasts: each return may cost the game a few seconds of its
        // direct path to the screen.
        const bool again = now.game == PanelsShown::kShown && told_ && told_->game != now.game;
        if (again && !back_) now.game = told_->game;
        back_ = again && !back_;
        tell  = told_ != now;
        if (tell) told_ = std::move(now);
        ArmLocked(period_ms_);
    }
    if (tell) changed_();
}

}  // namespace ombra
