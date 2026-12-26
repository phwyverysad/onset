#include "ombra/hud_layout.h"

#include <doctest/doctest.h>

using namespace ombra;

namespace {

std::vector<std::string> Order(const std::vector<HudPlace>& places) {
    std::vector<std::string> out;
    for (const HudPlace& p : places) out.push_back(p.how.id + "@" + p.how.spot);
    return out;
}

}  // namespace

TEST_CASE("hud layout: what is stored reads back the same") {
    const char* text =
        R"([{"game":"","panels":[{"addon":"a.b","id":"stats","spot":"top_center","attached":false,"in_clips":false,"hidden":true,"size":"large","opacity":0.5,"content_opacity":0.8,"display":"\\\\?\\DISPLAY#AAA1111#5","display_alike":true,"display_name":"Desk"}]},{"game":"cs2.exe","panels":[{"addon":"a.b","id":"hp"}]}])";
    const HudLayout layout = ParseHudLayout(ParseJson(text));
    REQUIRE(layout.size() == 2);
    const HudPanel& p = layout[0].panels.at(0);
    CHECK(p.addon == "a.b");
    CHECK(p.id == "stats");
    CHECK(p.spot == "top_center");
    CHECK_FALSE(p.attached);
    CHECK_FALSE(p.in_clips);
    CHECK(p.hidden);
    CHECK(p.size == HudSize::kLarge);
    CHECK(p.opacity == 0.5);
    CHECK(p.content_opacity == 0.8);
    CHECK(p.display == R"(\\?\DISPLAY#AAA1111#5)");
    CHECK(p.display_name == "Desk");
    CHECK(p.display_alike);
    const HudPanel& plain = layout[1].panels.at(0);
    CHECK(plain.spot.empty());
    CHECK(plain.attached);
    CHECK(plain.in_clips);
    CHECK_FALSE(plain.hidden);
    CHECK(plain.size == HudSize::kMedium);
    CHECK_FALSE(plain.opacity);
    CHECK_FALSE(plain.content_opacity);
    CHECK(plain.display.empty());

    const JsonValue stored = SerializeHudLayout(layout);
    std::string     err;
    CHECK(ValidateHudLayout(stored, err));
    CHECK(JsonEquals(SerializeHudLayout(ParseHudLayout(stored)), stored));
}

TEST_CASE("hud layout: a value it can't use is refused whole") {
    std::string err;
    CHECK(ValidateHudLayout(ParseJson("[]"), err));
    for (const char* bad : {
             "{}", "[1]", R"([{"panels":[]}])", R"([{"game":""}])", R"([{"game":"C:\\g\\cs2.exe","panels":[]}])",
             R"([{"game":"cs2.exe","panels":[]},{"game":"CS2.exe","panels":[]}])",
             R"([{"game":"","panels":[{"id":"x"}]}])", R"([{"game":"","panels":[{"addon":"a"}]}])",
             R"([{"game":"","panels":[{"addon":"a","id":"x"},{"addon":"a","id":"x"}]}])",
             R"([{"game":"","panels":[{"addon":"a","id":"x","spot":"middle"}]}])",
             R"([{"game":"","panels":[{"addon":"a","id":"x","size":"huge"}]}])",
             R"([{"game":"","panels":[{"addon":"a","id":"x","hidden":1}]}])",
             R"([{"game":"","panels":[{"addon":"a","id":"x","opacity":1.5}]}])",
             R"([{"game":"","panels":[{"addon":"a","id":"x","content_opacity":0.05}]}])",
             R"([{"game":"","panels":[{"addon":"a","id":"x","content_opacity":1.5}]}])",
             R"([{"game":"","panels":[{"addon":"a","id":"x","display":""}]}])",
             R"([{"game":"","panels":[{"addon":"a","id":"x","display":1}]}])"}) {
        err.clear();
        CHECK_FALSE_MESSAGE(ValidateHudLayout(ParseJson(bad), err), bad);
        CHECK_FALSE(err.empty());
        CHECK(ParseHudLayout(ParseJson(bad)).empty());
    }
}

TEST_CASE("hud layout: a game's own layout goes first, then the one for all games, then the rest") {
    const HudLayout layout = ParseHudLayout(ParseJson(
        R"([{"game":"","panels":[{"addon":"a","id":"two","spot":"top_left"},{"addon":"a","id":"one","spot":"top_left"}]},
            {"game":"cs2.exe","panels":[{"addon":"a","id":"one","spot":"bottom_right"},{"addon":"gone","id":"x"}]}])"));
    REQUIRE(layout.size() == 2);
    const std::vector<std::pair<std::string, std::string>> up = {{"a", "new"}, {"a", "one"}, {"a", "two"}, {"b", "one"}};
    using Names = std::vector<std::string>;
    CHECK(Order(ArrangeHud(layout, "CS2.EXE", up)) == Names{"one@bottom_right", "two@top_left", "new@", "one@"});
    CHECK(Order(ArrangeHud(layout, "other.exe", up)) == Names{"two@top_left", "one@top_left", "new@", "one@"});
    CHECK(Order(ArrangeHud(layout, "", up)) == Names{"two@top_left", "one@top_left", "new@", "one@"});
    const std::vector<HudPlace> none = ArrangeHud({}, "cs2.exe", up);
    REQUIRE(none.size() == 4);
    for (size_t i = 0; i < up.size(); ++i) {
        CHECK(none[i].panel == i);
        CHECK(none[i].how.addon == up[i].first);
        CHECK(none[i].how.id == up[i].second);
    }
}
