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

TEST_CASE("panel visibility: a display is covered by another program in fullscreen, not by a maximized window") {
    const std::vector<ActiveDisplay> displays = {{"#A#1", "", "one", false, {0, 0, 1920, 1080}},
                                                 {"#B#1", "", "two", false, {1920, 0, 3840, 1080}}};
    using Devices = std::vector<std::string>;
    const auto covered = [&](const std::vector<WindowCandidate>& windows, uint32_t game = kGamePid) {
        return CoveredDisplays(windows, displays, game);
    };
    CHECK(covered({}).empty());
    CHECK(covered({Front(Game())}).empty());
    CHECK(covered({Front(Game())}, 0) == Devices{"one"});  // a game Ombra doesn't know
    CHECK(covered({Front(Game()), At(9, 1920, 0, 3840, 1080)}) == Devices{"two"});  // a film beside the game
    CHECK(covered({Front(At(9, 0, 0, 3840, 1080))}) == Devices{"one", "two"});
    CHECK(covered({Front(At(9, 0, 0, 1920, 1040))}).empty());  // the taskbar shows
    WindowCandidate w = Front(At(9, 0, 0, 1920, 1080));
    w.maximized = true;
    CHECK(covered({w}).empty());
    w.maximized     = false;
    w.click_through = true;
    CHECK(covered({w}).empty());
    CHECK(covered({Minimized(At(9, 0, 0, 1920, 1080))}).empty());
    // Behind another window: not what the display shows.
    CHECK(covered({Front(At(8, 100, 50, 1700, 1000)), At(9, 0, 0, 1920, 1080)}).empty());
}

TEST_CASE("panel visibility: one that is always up is on its display, the game's or the main one") {
    PanelScreen screen = PanelsShown::kNoGame;
    screen.displays    = {{"#B#1", "", "two", false, {-1920, 0, 0, 1080}}, {"#A#1", "", "one", false, {0, 0, 1920, 1080}}};
    const auto place = [&](const std::string& on, bool game = false) { return PlacePanel(screen, on, false, {game, true}); };
    const auto at    = [](const PanelPlace& p, const char* device) { return p.shown && p.device == device; };
    // No game.
    CHECK(at(place(""), "one"));
    CHECK(at(place("#B#1"), "two"));
    CHECK(at(place("#C#1"), "one"));
    CHECK(place("#C#1").missing);
    CHECK_FALSE(PlacePanel(screen, "#B#1", false, {false, false}).shown);
    screen.covered = {"one"};
    CHECK_FALSE(place("").shown);
    CHECK(at(place("#B#1"), "two"));
    screen.covered.clear();
    // Its game: over it, and on that display while something else is over the game.
    screen.game        = PanelsShown::kShown;
    screen.game_device = "two";
    CHECK(at(place("", true), ""));
    CHECK(at(place("#A#1", true), "one"));
    screen.game = PanelsShown::kBehind;
    CHECK(at(place("", true), "two"));
    screen.game = PanelsShown::kFullscreen;
    CHECK_FALSE(place("", true).shown);
    CHECK(at(place("#A#1", true), "one"));
    // A game it isn't for.
    screen.game = PanelsShown::kShown;
    CHECK_FALSE(place("").shown);
    CHECK_FALSE(place("#B#1").shown);
    CHECK(at(place("#A#1"), "one"));
    // A film beside the game hides both kinds there.
    screen.covered = {"one"};
    CHECK_FALSE(place("#A#1", true).shown);
    CHECK_FALSE(PlacePanel(screen, "#A#1").shown);
    // The displays aren't known.
    CHECK_FALSE(PlacePanel(PanelsShown::kNoGame, "", false, {false, true}).shown);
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
