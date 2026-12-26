#include "ombra/panel_visibility.h"

#include <doctest/doctest.h>

using namespace ombra;

namespace {

constexpr uint32_t kGamePid = 7;

WindowCandidate At(uint32_t pid, int left, int top, int right, int bottom) {
    WindowCandidate w;
    w.pid = pid;
    w.left = left, w.top = top, w.right = right, w.bottom = bottom;
    w.area = static_cast<int64_t>(right - left) * (bottom - top);
    return w;
}
WindowCandidate Game() { return At(kGamePid, 0, 0, 1920, 1080); }
WindowCandidate Front(WindowCandidate w) { w.foreground = true; return w; }
WindowCandidate Minimized(WindowCandidate w) { w.minimized = true; w.area = 0; return w; }

PanelsShown Decide(const std::vector<WindowCandidate>& windows, bool owns = false) {
    return DecidePanels(windows, GameWindowOf(windows, kGamePid), owns);
}

}  // namespace

TEST_CASE("panel visibility: up while the game is what its display shows") {
    CHECK(Decide({Front(Game())}) == PanelsShown::kShown);
    // A click on the other display.
    CHECK(Decide({Front(At(9, 1920, 0, 3840, 1080)), Game()}) == PanelsShown::kShown);
    // Alt-tab to a browser over the game, then a click on the other display: still behind it.
    CHECK(Decide({Front(At(9, 100, 50, 1700, 1000)), Game()}) == PanelsShown::kBehind);
    CHECK(Decide({Front(At(8, 1920, 0, 3840, 1080)), At(9, 100, 50, 1700, 1000), Game()}) == PanelsShown::kBehind);
    // A small window over it, and one kept on top while the game is played.
    CHECK(Decide({Front(At(9, 0, 0, 400, 300)), Game()}) == PanelsShown::kShown);
    CHECK(Decide({At(9, 0, 0, 1500, 1000), Front(Game())}) == PanelsShown::kShown);
    // Another program's click-through overlay.
    WindowCandidate overlay = At(9, 0, 0, 1920, 1080);
    overlay.click_through   = true;
    CHECK(Decide({Front(At(8, 1920, 0, 3840, 1080)), overlay, Game()}) == PanelsShown::kShown);
    // Below it in the order, or minimized: not over it.
    CHECK(Decide({Front(At(8, 1920, 0, 3840, 1080)), Game(), At(9, 0, 0, 1920, 1080)}) == PanelsShown::kShown);
    CHECK(Decide({Minimized(At(9, 0, 0, 1920, 1080)), Game()}) == PanelsShown::kShown);
}

TEST_CASE("panel visibility: why they aren't up") {
    CHECK(Decide({Front(At(9, 0, 0, 1920, 1080))}) == PanelsShown::kNoGame);
    CHECK(Decide({}) == PanelsShown::kNoGame);
    CHECK(Decide({Front(Game())}, true) == PanelsShown::kFullscreen);
    CHECK(Decide({Minimized(Game())}) == PanelsShown::kBehind);
}

TEST_CASE("panel visibility: a game with several windows goes by the one in front, then its largest") {
    const WindowCandidate small = At(kGamePid, 0, 0, 300, 200);
    CHECK(GameWindowOf({small, Game()}, kGamePid) == 1);
    CHECK(GameWindowOf({Front(small), Game()}, kGamePid) == 0);
    CHECK(GameWindowOf({Minimized(Game()), small}, kGamePid) == 1);
    CHECK(GameWindowOf({At(9, 0, 0, 5, 5), Minimized(Game())}, kGamePid) == 1);
    CHECK(GameWindowOf({Game()}, 0) == -1);  // no game
    // Its own small window over it hides nothing.
    CHECK(Decide({At(kGamePid, 0, 0, 1900, 1000), Game(), Front(At(9, 1920, 0, 3840, 1080))}) == PanelsShown::kShown);
}

TEST_CASE("panel visibility: on another display a panel stays up while the game runs") {
    const auto display = [](const char* id, const char* device) { return ActiveDisplay{id, "", device, false, {}}; };
    PanelScreen screen = PanelsShown::kShown;
    screen.game_device = "one";
    screen.displays    = {display("#A#1", "one"), display("#B#1", "two")};
    const auto place = [&](PanelsShown game, const std::string& on) {
        screen.game = game;
        return PlacePanel(screen, on);
    };
    for (const PanelsShown game : {PanelsShown::kShown, PanelsShown::kBehind, PanelsShown::kFullscreen, PanelsShown::kNoGame}) {
        const PanelPlace other = place(game, "#B#1");
        CHECK(other.shown);
        CHECK(other.device == "two");
        CHECK_FALSE(other.missing);
        // Over the game: the game's rule, named or not.
        for (const char* on : {"", "#A#1", "#C#1"}) {
            const PanelPlace over = place(game, on);
            CHECK(over.shown == (game == PanelsShown::kShown));
            CHECK(over.device.empty());
            CHECK(over.missing == (std::string(on) == "#C#1"));
        }
    }
    // The displays aren't known: not over the game by mistake.
    PanelScreen blind = PanelsShown::kShown;
    CHECK_FALSE(PlacePanel(blind, "#B#1").shown);
    CHECK(PlacePanel(blind, "").shown);
    // Not known to be another one yet: the game has had no window.
    screen.game_device.clear();
    CHECK_FALSE(place(PanelsShown::kNoGame, "#A#1").shown);
}
