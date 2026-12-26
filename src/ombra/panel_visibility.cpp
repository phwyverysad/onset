#include "ombra/panel_visibility.h"

#include <algorithm>

namespace ombra {

namespace {

// This much of the game hidden by one window, and it is no longer what the user looks at.
constexpr double kCoveredShare = 0.25;

int64_t Overlap(const WindowCandidate& a, const WindowCandidate& b) {
    const int64_t w = std::min(a.right, b.right) - std::max(a.left, b.left);
    const int64_t h = std::min(a.bottom, b.bottom) - std::max(a.top, b.top);
    return w > 0 && h > 0 ? w * h : 0;
}

}  // namespace

const char* PanelsShownName(PanelsShown s) {
    switch (s) {
        case PanelsShown::kShown:      return "shown";
        case PanelsShown::kNoGame:     return "no_game";
        case PanelsShown::kFullscreen: return "fullscreen";
        case PanelsShown::kBehind:     return "behind";
    }
    return "";
}

int GameWindowOf(const std::vector<WindowCandidate>& windows, uint32_t game_pid) {
    int best = -1;
    if (!game_pid) return best;
    for (size_t i = 0; i < windows.size(); ++i) {
        const WindowCandidate& w = windows[i];
        if (w.pid != game_pid) continue;
        if (w.foreground) return static_cast<int>(i);
        if (best < 0) {
            best = static_cast<int>(i);
            continue;
        }
        const WindowCandidate& b = windows[static_cast<size_t>(best)];
        if (b.minimized != w.minimized ? b.minimized : w.area > b.area) best = static_cast<int>(i);
    }
    return best;
}

bool GameIsShown(const std::vector<WindowCandidate>& windows, int game) {
    if (game < 0 || static_cast<size_t>(game) >= windows.size()) return false;
    const WindowCandidate& g = windows[static_cast<size_t>(game)];
    if (g.minimized || g.area <= 0) return false;
    if (g.foreground) return true;  // whatever the user keeps on top of it
    for (int i = 0; i < game; ++i) {
        const WindowCandidate& over = windows[static_cast<size_t>(i)];
        if (over.minimized || over.click_through || over.pid == g.pid) continue;
        if (static_cast<double>(Overlap(over, g)) >= kCoveredShare * static_cast<double>(g.area)) return false;
    }
    return true;
}

std::vector<std::string> CoveredDisplays(const std::vector<WindowCandidate>& windows, const std::vector<ActiveDisplay>& displays,
                                         uint32_t game_pid) {
    std::vector<std::string> out;
    for (const ActiveDisplay& d : displays) {
        for (size_t i = 0; i < windows.size(); ++i) {
            const WindowCandidate& w = windows[i];
            if (w.minimized || w.click_through || w.maximized || (game_pid && w.pid == game_pid)) continue;
            if (w.left > d.bounds.left || w.top > d.bounds.top || w.right < d.bounds.right || w.bottom < d.bounds.bottom) continue;
            if (!GameIsShown(windows, static_cast<int>(i))) continue;
            out.push_back(d.device);
            break;
        }
    }
    return out;
}

PanelsShown DecidePanels(const std::vector<WindowCandidate>& windows, int game, bool owns_display) {
    if (game < 0) return PanelsShown::kNoGame;
    if (!GameIsShown(windows, game)) return PanelsShown::kBehind;
    return owns_display ? PanelsShown::kFullscreen : PanelsShown::kShown;
}

PanelPlace PlacePanel(const PanelScreen& screen, const std::string& display, bool alike, PanelWhen when) {
    if (!display.empty() && screen.displays.empty()) return {};
    const int   at      = FindDisplay(screen.displays, display, alike);
    const bool  missing = at < 0 && !display.empty();
    std::string device  = at >= 0 ? screen.displays[static_cast<size_t>(at)].device : screen.game_device;
    const bool  with_game = at < 0 || device == screen.game_device;
    if (with_game && when.game && screen.game == PanelsShown::kShown) return {true, {}, missing};
    if (!when.always && (with_game || !when.game || screen.game_device.empty())) return {false, {}, missing};
    if (device.empty())
        for (const ActiveDisplay& d : screen.displays)
            if (!d.bounds.left && !d.bounds.top) device = d.device;  // the main one: the desktop's origin is its corner
    // A game it isn't for hides it as any program in fullscreen does.
    const bool game_there = device == screen.game_device && (screen.game == PanelsShown::kShown || screen.game == PanelsShown::kFullscreen);
    if (device.empty() || game_there || std::find(screen.covered.begin(), screen.covered.end(), device) != screen.covered.end())
        return {false, {}, missing};
    return {true, device, missing};
}

}  // namespace ombra
