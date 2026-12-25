#include "ombra-ui/panel_stack.h"

#include <doctest/doctest.h>

using namespace ombra_ui;

namespace {

constexpr RECT kArea{100, 50, 2020, 1130};  // 1920x1080, not at 0,0

StackPanel Panel(ToastSpot spot, int w, int h, bool attached = false, bool in_clips = false) {
    return {spot, attached, in_clips, w, h};
}

bool Same(const RECT& r, LONG left, LONG top, LONG right, LONG bottom) {
    INFO(r.left, " ", r.top, " ", r.right, " ", r.bottom);
    CHECK(r.left == left);
    CHECK(r.top == top);
    CHECK(r.right == right);
    CHECK(r.bottom == bottom);
    return r.left == left && r.top == top && r.right == right && r.bottom == bottom;
}

}  // namespace

TEST_CASE("panel stack: floating panels stack away from the edge on their spot's side") {
    const StackResult r = StackPanels({Panel(ToastSpot::BottomRight, 200, 40), Panel(ToastSpot::BottomRight, 100, 30)}, kArea, 12, 1);
    REQUIRE(r.windows.size() == 1);
    CHECK(r.hidden.empty());
    const StackWindow& w = r.windows[0];
    CHECK_FALSE(w.attached);
    CHECK(Same(w.bounds, 1804, 1036, 2004, 1114));  // 16 from both edges; 40 + 8 + 30 high
    REQUIRE(w.items.size() == 2);
    CHECK(Same(w.items[0].rect, 0, 38, 200, 78));   // the first stands nearest the edge
    CHECK(Same(w.items[1].rect, 100, 0, 200, 30));  // flush right
}

TEST_CASE("panel stack: attached panels join into one shape on the edge") {
    const StackResult r = StackPanels({Panel(ToastSpot::TopLeft, 200, 40, true), Panel(ToastSpot::TopLeft, 100, 30, true)}, kArea, 12, 1);
    REQUIRE(r.windows.size() == 1);
    const StackWindow& w = r.windows[0];
    CHECK(w.attached);
    CHECK(Same(w.bounds, 100, 50, 312, 132));  // 200x70 and its 12 px fillets along both edges
    CHECK(Same(w.shape, 0, 0, 200, 70));
    REQUIRE(w.items.size() == 2);
    CHECK(Same(w.items[0].rect, 0, 0, 200, 40));
    CHECK(Same(w.items[1].rect, 0, 40, 200, 70));  // as wide as the shape
}

TEST_CASE("panel stack: a centred stack is centred, at any scale") {
    const StackResult r = StackPanels({Panel(ToastSpot::TopCenter, 300, 40), Panel(ToastSpot::TopCenter, 100, 40)}, kArea, 24, 2);
    REQUIRE(r.windows.size() == 1);
    CHECK(Same(r.windows[0].bounds, 910, 82, 1210, 178));
    CHECK(Same(r.windows[0].items[1].rect, 100, 56, 200, 96));
}

TEST_CASE("panel stack: what can't share a window gets its own behind the first") {
    // Another capture choice, then an attached one that no longer touches the edge.
    const StackResult r = StackPanels({Panel(ToastSpot::TopLeft, 100, 40, true), Panel(ToastSpot::TopLeft, 100, 40, true, true),
                                       Panel(ToastSpot::TopLeft, 100, 40, false, true)}, kArea, 12, 1);
    REQUIRE(r.windows.size() == 2);
    CHECK(r.windows[0].attached);
    CHECK_FALSE(r.windows[0].in_clips);
    CHECK_FALSE(r.windows[1].attached);
    CHECK(r.windows[1].in_clips);
    CHECK(r.windows[1].items.size() == 2);
    CHECK(r.windows[1].bounds.top == 50 + 40 + 12);  // past the fillet, longer than the gap
    RECT both{};
    CHECK_FALSE(IntersectRect(&both, &r.windows[0].bounds, &r.windows[1].bounds));
}

TEST_CASE("panel stack: no room hides the last, and nothing jumps the queue") {
    const StackResult r = StackPanels({Panel(ToastSpot::TopLeft, 100, 600), Panel(ToastSpot::TopLeft, 100, 600),
                                       Panel(ToastSpot::TopLeft, 100, 20), Panel(ToastSpot::TopRight, 100, 20)}, kArea, 12, 1);
    CHECK(r.hidden == std::vector<size_t>{1, 2});
    REQUIRE(r.windows.size() == 2);
    CHECK(r.windows[0].items.size() == 1);
}

TEST_CASE("panel stack: an empty panel is in nobody's way") {
    const StackResult r = StackPanels({Panel(ToastSpot::TopLeft, 0, 0), Panel(ToastSpot::TopLeft, 100, 20)}, kArea, 12, 1);
    CHECK(r.hidden.empty());
    REQUIRE(r.windows.size() == 1);
    CHECK(r.windows[0].items[0].panel == 1);
}

TEST_CASE("panel stack: an attached panel behind a floating one shares its window") {
    const StackResult r = StackPanels({Panel(ToastSpot::TopLeft, 100, 20), Panel(ToastSpot::TopLeft, 100, 20, true)}, kArea, 12, 1);
    REQUIRE(r.windows.size() == 1);
    CHECK_FALSE(r.windows[0].attached);
    CHECK(r.windows[0].items.size() == 2);
}

TEST_CASE("panel stack: a floating panel keeps the margin on every side") {
    CHECK(StackPanels({Panel(ToastSpot::TopLeft, 1920 - 32, 20)}, kArea, 12, 1).hidden.empty());
    CHECK(StackPanels({Panel(ToastSpot::TopLeft, 1920 - 31, 20)}, kArea, 12, 1).hidden.size() == 1);
    CHECK(StackPanels({Panel(ToastSpot::TopLeft, 100, 1080 - 32)}, kArea, 12, 1).hidden.empty());
    CHECK(StackPanels({Panel(ToastSpot::TopLeft, 100, 1080 - 31)}, kArea, 12, 1).hidden.size() == 1);
}

TEST_CASE("panel stack: spots never overlap each other") {
    // Top left and bottom left share a height, a wide centre one shares the width.
    const StackResult r = StackPanels({Panel(ToastSpot::TopLeft, 100, 600), Panel(ToastSpot::BottomLeft, 100, 500),
                                       Panel(ToastSpot::BottomLeft, 100, 20), Panel(ToastSpot::TopCenter, 1700, 40)}, kArea, 12, 1);
    CHECK(r.hidden == std::vector<size_t>{1, 2, 3});
    CHECK(StackPanels({}, kArea, 12, 1).windows.empty());
    CHECK(StackPanels({Panel(ToastSpot::TopLeft, 3000, 40)}, kArea, 12, 1).hidden.size() == 1);
}
