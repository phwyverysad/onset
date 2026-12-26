#include "ombra/panel_watch.h"

#include <doctest/doctest.h>

#include <atomic>
#include <string>
#include <vector>

using namespace ombra;

namespace {

struct Rig {
    std::mutex               mutex;
    std::vector<PanelScreen> looks;  // one each, the last one from then on
    size_t                   at = 0;
    std::vector<std::string> told;
    std::atomic<int>         looked{0};
    PanelWatch               watch{[this](uint32_t) {
                             std::lock_guard<std::mutex> lock(mutex);
                             ++looked;
                             return at + 1 < looks.size() ? looks[at++] : looks[at];
                         },
                         [this] {
                             const auto now = watch.Now();
                             std::lock_guard<std::mutex> lock(mutex);
                             told.push_back(now ? PanelsShownName(now->game) : "");
                         },
                         5};
    explicit Rig(std::vector<PanelScreen> l) : looks(std::move(l)) {}
    void WaitLooks(int n) {
        for (int i = 0; i < 1000 && looked < n; ++i) Sleep(5);
        REQUIRE(looked >= n);
    }
};

}  // namespace

TEST_CASE("panel watch: hidden at once, back only when it lasts") {
    using enum PanelsShown;
    Rig rig({kShown, kShown, kBehind, kShown, kBehind, kShown, kShown, kFullscreen, kNoGame});
    CHECK_FALSE(rig.watch.Now());
    rig.watch.Watch(7);
    rig.WaitLooks(10);
    rig.watch.Stop();
    CHECK(rig.told == std::vector<std::string>{"shown", "behind", "shown", "fullscreen", "no_game"});
}

TEST_CASE("panel watch: rests without a game, and tells anew about another") {
    Rig rig({PanelsShown::kShown});
    Sleep(20);
    CHECK(rig.looked == 0);
    rig.watch.Watch(7);
    rig.WaitLooks(2);
    CHECK(rig.watch.Now() == PanelsShown::kShown);
    rig.watch.Watch(std::nullopt);
    CHECK_FALSE(rig.watch.Now());
    Sleep(20);  // a look under way ends
    const int after = rig.looked;
    Sleep(40);
    CHECK(rig.looked == after);
    rig.watch.Watch(8);
    rig.WaitLooks(after + 2);
    rig.watch.Stop();
    CHECK(rig.told == std::vector<std::string>{"shown", "shown"});
}

TEST_CASE("panel watch: a display that comes or goes is told at once, also while the game's return waits") {
    PanelScreen alone = PanelsShown::kBehind, both = PanelsShown::kShown;
    both.displays = {ActiveDisplay{"#B#1", "", "two", false, {}}};
    Rig rig({alone, both, both});
    rig.watch.Watch(7);
    rig.WaitLooks(5);
    rig.watch.Stop();
    CHECK(rig.told == std::vector<std::string>{"behind", "behind", "shown"});
}

TEST_CASE("panel watch: a display is off once two looks miss it, and a look without any says nothing") {
    PanelScreen both = PanelsShown::kShown, one = PanelsShown::kShown;
    both.displays = {ActiveDisplay{"#A#1", "", "one", false, {}}, ActiveDisplay{"#B#1", "", "two", false, {}}};
    one.displays  = {both.displays[0]};
    {
        Rig rig({both, one, both, PanelsShown::kShown});
        rig.watch.Watch(7);
        rig.WaitLooks(8);
        const std::optional<PanelScreen> now = rig.watch.Now();
        rig.watch.Stop();
        REQUIRE(now);
        CHECK(now->displays.size() == 2);
        CHECK(rig.told.size() == 1);
    }
    Rig rig({both, one});
    rig.watch.Watch(7);
    rig.WaitLooks(5);
    const std::optional<PanelScreen> now = rig.watch.Now();
    rig.watch.Stop();
    REQUIRE(now);
    CHECK(now->displays.size() == 1);
}

TEST_CASE("panel watch: a display is covered at once, and free once two looks find it so") {
    PanelScreen free = PanelsShown::kNoGame, film = PanelsShown::kNoGame;
    film.covered = {"two"};
    Rig rig({free, film, free, film, free});
    rig.watch.Watch(0);  // the desktop, without a game
    rig.WaitLooks(8);
    const std::optional<PanelScreen> now = rig.watch.Now();
    rig.watch.Stop();
    REQUIRE(now);
    CHECK(now->covered.empty());
    CHECK(rig.told.size() == 3);
}

TEST_CASE("panel watch: a game without a window keeps the display of its last one") {
    PanelScreen up = PanelsShown::kShown;
    up.game_device = "one";
    Rig rig({up, PanelsShown::kNoGame});
    rig.watch.Watch(7);
    rig.WaitLooks(4);
    const std::optional<PanelScreen> now = rig.watch.Now();
    rig.watch.Stop();
    REQUIRE(now);
    CHECK(now->game == PanelsShown::kNoGame);
    CHECK(now->game_device == "one");
}
