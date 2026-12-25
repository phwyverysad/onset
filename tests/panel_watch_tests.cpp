#include "ombra/panel_watch.h"

#include <doctest/doctest.h>

#include <atomic>
#include <string>
#include <vector>

using namespace ombra;

namespace {

struct Rig {
    std::mutex               mutex;
    std::vector<PanelsShown> looks;  // one each, the last one from then on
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
                             told.push_back(now ? PanelsShownName(*now) : "");
                         },
                         5};
    explicit Rig(std::vector<PanelsShown> l) : looks(std::move(l)) {}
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
    rig.watch.Watch(0);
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
