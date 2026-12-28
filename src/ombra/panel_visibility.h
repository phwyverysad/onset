// Whether on-screen panels may be up over a game, or on the desktop, now. One pure decision, so what keeps the drawing
// process alive, what add-ons are told and the tests all agree.
#pragma once

#include "ombra/display_id.h"
#include "ombra/window_target.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

enum class PanelsShown : uint8_t {
    kShown,
    kNoGame,      // no game, or it has no window
    kFullscreen,  // it owns its display: no window of ours can be seen over it
    kBehind,      // its display shows something else
};
const char* PanelsShownName(PanelsShown s);  // "shown", "no_game", "fullscreen", "behind"

// The game's window in `windows` (in z-order, as SnapshotTargetWindows gives them), or -1: the one in
// front, else its largest one that isn't minimized, else a minimized one.
int GameWindowOf(const std::vector<WindowCandidate>& windows, uint32_t game_pid);

// Whether the game is what its display shows. It needn't be in front: a click on another display, or a
// small window over it, leaves it so. A window over a good part of it doesn't, until the game is in
// front again.
bool GameIsShown(const std::vector<WindowCandidate>& windows, int game);

// The displays (ActiveDisplay::device) that show a program in fullscreen, other than the game with this process id.
std::vector<std::string> CoveredDisplays(const std::vector<WindowCandidate>& windows, const std::vector<ActiveDisplay>& displays,
                                         uint32_t game_pid);

// `owns_display`: the game's window is in any kind of
// fullscreen that hides other windows (GameOwnsDisplay).
PanelsShown DecidePanels(const std::vector<WindowCandidate>& windows, int game, bool owns_display);

// One look at everything that decides where a game's panels show.
struct PanelScreen {
    PanelsShown                game = PanelsShown::kNoGame;  // whether they may be over the game
    std::string                game_device;                  // its display, as ActiveDisplay::device; empty: it has had no window
    std::vector<ActiveDisplay> displays;                     // empty: not known
    std::vector<std::string>   covered;                      // CoveredDisplays

    PanelScreen() = default;
    PanelScreen(PanelsShown shown) : game(shown) {}  // where only the game counts
    bool operator==(const PanelScreen&) const = default;
};

struct PanelPlace {
    bool        shown = false;
    std::string device;           // the display it is on instead of the game's; empty: the game's
    bool        missing = false;  // it is over the game because its own display is off
};
struct PanelWhen {
    bool game   = true;   // while the game runs
    bool always = false;  // whether one runs or not
};
// Where a panel put on `display` (HudPanel::display and display_alike) is. On another display than the game's it stays
// up as long as the game runs, once the game has shown which display is its own. One that is
// always up is on its own display, else the game's, else the main one. No panel is over another program in fullscreen.
PanelPlace PlacePanel(const PanelScreen& screen, const std::string& display, bool alike = false, PanelWhen when = {});

}  // namespace ombra
