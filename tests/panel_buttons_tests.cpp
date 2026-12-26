// The windows that take the clicks for on-screen panels' buttons (ombra-ui/panel_buttons.h). They lie off
// every display and get their messages from here, so the real pointer has no part in it.

#include <doctest/doctest.h>

#include "ombra-ui/panel_buttons.h"
#include "ombra-ui/panel_window.h"

#include <vector>

using namespace ombra_ui;

namespace {

constexpr LONG kFar = -20000;

PanelButtonAt At(const char* button, LONG x, HWND over = nullptr) {
    return {{"player", "bar", button}, RECT{kFar + x, kFar, kFar + x + 28, kFar + 28}, over};
}

struct Rig {
    std::vector<std::string> pressed;
    PanelButtons             buttons{[this](const PanelButtonId& id) { pressed.push_back(id.button); }};
    HWND                     next = nullptr;

    Rig() {
        buttons.Set({At("play", 0), At("next", 40)});
        next = Window("next");
    }
    HWND Window(const char* button) {
        const HWND hwnd = buttons.WindowOf({"player", "bar", button});
        REQUIRE(hwnd);
        return hwnd;
    }
    static void Mouse(HWND hwnd, UINT msg, int x = 5, WPARAM held = MK_LBUTTON) {
        SendMessageW(hwnd, msg, held, MAKELPARAM(x, 5));
    }
};

}  // namespace

TEST_CASE("panel buttons: a press counts when it is let go where it began") {
    Rig r;
    Rig::Mouse(r.next, WM_MOUSEMOVE);
    CHECK(r.buttons.Pointed().button == "next");
    CHECK_FALSE(r.buttons.Down());
    Rig::Mouse(r.next, WM_LBUTTONDOWN);
    CHECK(r.buttons.Down());
    Rig::Mouse(r.next, WM_LBUTTONUP);
    CHECK(r.pressed == std::vector<std::string>{"next"});
    CHECK_FALSE(r.buttons.Down());
    CHECK(r.buttons.Pointed().button == "next");

    // Dragged off it, and let go there: nothing. Back on it before that: a press.
    Rig::Mouse(r.next, WM_LBUTTONDOWN);
    Rig::Mouse(r.next, WM_MOUSEMOVE, 50);
    CHECK(r.buttons.Pointed().None());
    CHECK_FALSE(r.buttons.Down());
    Rig::Mouse(r.next, WM_LBUTTONUP, 50);
    CHECK(r.pressed.size() == 1);
    Rig::Mouse(r.next, WM_LBUTTONDOWN);
    Rig::Mouse(r.next, WM_MOUSEMOVE, 50);
    Rig::Mouse(r.next, WM_MOUSEMOVE);
    CHECK(r.buttons.Down());
    Rig::Mouse(r.next, WM_LBUTTONUP);
    CHECK(r.pressed.size() == 2);
    // Its release missed: moving there again doesn't hold it down.
    Rig::Mouse(r.next, WM_LBUTTONDOWN);
    Rig::Mouse(r.next, WM_MOUSEMOVE, 5, 0);
    CHECK_FALSE(r.buttons.Down());
    // Let go over it without having begun there.
    Rig::Mouse(r.next, WM_LBUTTONUP);
    CHECK(r.pressed.size() == 2);
}

TEST_CASE("panel buttons: one that stays keeps its window and its press, one that goes loses both") {
    Rig r;
    Rig::Mouse(r.next, WM_LBUTTONDOWN);
    r.buttons.Set({At("next", 80)});
    CHECK(r.Window("next") == r.next);
    CHECK(r.buttons.WindowOf({"player", "bar", "play"}) == nullptr);
    RECT at{};
    GetWindowRect(r.next, &at);
    CHECK(at.left == kFar + 80);
    CHECK(r.buttons.Down());
    Rig::Mouse(r.next, WM_LBUTTONUP);
    CHECK(r.pressed.size() == 1);

    Rig::Mouse(r.next, WM_LBUTTONDOWN);
    r.buttons.Set({});
    CHECK(r.buttons.Empty());
    CHECK(r.buttons.Pointed().None());
    CHECK_FALSE(r.buttons.Down());
    CHECK_FALSE(IsWindow(r.next));
    CHECK(r.pressed.size() == 1);
}

TEST_CASE("panel buttons: the overlay hands on what is meant for one") {
    Rig                r;
    PanelButtonPointer pointer;
    const auto         pump = [] {
        for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&m);
    };
    const POINT next{kFar + 45, kFar + 5}, play{kFar + 5, kFar + 5}, between{kFar + 34, kFar + 5};
    pointer.Move(next, true);
    pump();
    CHECK(r.buttons.Pointed().button == "next");
    pointer.Move(play, true);
    pump();
    CHECK(r.buttons.Pointed().button == "play");
    pointer.Move(play, false);  // something of the overlay's lies there
    pump();
    CHECK(r.buttons.Pointed().None());
    CHECK_FALSE(pointer.Down(play, false));
    CHECK_FALSE(pointer.Down(between, true));
    CHECK_FALSE(pointer.Up(between));

    CHECK(pointer.Down(next, true));
    pump();
    CHECK(r.buttons.Down());
    pointer.Move(between, false);
    pump();
    CHECK_FALSE(r.buttons.Down());
    pointer.Move(next, false);
    CHECK(pointer.Up(next));
    pump();
    CHECK(r.pressed == std::vector<std::string>{"next"});
    CHECK(pointer.Down(next, true));
    CHECK(pointer.Up(between));
    pump();
    CHECK(r.pressed.size() == 1);

    // The overlay closes mid-press.
    CHECK(pointer.Down(next, true));
    pointer.Leave();
    pump();
    CHECK(r.buttons.Pointed().None());
    CHECK_FALSE(r.buttons.Down());
    CHECK_FALSE(pointer.Up(next));
}

TEST_CASE("panel buttons: the overlay learns which cards have some") {
    const auto ours = [] {  // others may be on the desktop
        std::vector<PanelCard> cards = PanelCardsWithButtons();
        std::erase_if(cards, [](const PanelCard& c) { return c.at.left > kFar / 2; });
        return cards;
    };
    Rig             r;
    const PanelCard floating{{kFar - 10, kFar - 10, kFar + 80, kFar + 40}, 12.5f}, attached{{kFar + 200, kFar, kFar + 300, kFar + 40}, 14, 2};
    PanelButtonAt   play = At("play", 0), next = At("next", 40), last = At("last", 210);
    play.card = next.card = floating;
    last.card = attached;
    r.buttons.Set({play, next, last});
    CHECK(ours() == std::vector<PanelCard>{floating, attached});
    last.card.at.right += 20;
    r.buttons.Set({last});
    CHECK(ours() == std::vector<PanelCard>{last.card});
    last.card.from     = {-16, -80};
    last.card.since_ms = 1234567;
    r.buttons.Set({last});
    CHECK(ours() == std::vector<PanelCard>{last.card});  // on its way, too
    r.buttons.Set({});
    CHECK(ours().empty());
}

TEST_CASE("panel buttons: a card on its way is where its panel is") {
    PanelCard card{{100, 200, 300, 260}, 12};
    CHECK_FALSE(card.Moving(0));
    CHECK(card.Now(0).top == 200);
    card.from     = {16, -80};
    card.since_ms = 1000;
    CHECK(card.Moving(1000));
    CHECK(card.Now(1000).left == 116);
    CHECK(card.Now(1000).top == 120);
    CHECK(card.Now(1120).top == 190);  // 7/8 of the way at half the time
    CHECK_FALSE(card.Moving(1240));
    CHECK(card.Now(1240).top == 200);
    CHECK(card.Now(1240).bottom == 260);
}

TEST_CASE("the open overlay's header is read from its window") {
    const HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP, kFar, kFar, 3000, 50, nullptr, nullptr, nullptr, nullptr);
    REQUIRE(window);
    CHECK(HeaderParts(window).empty());
    SetHeaderParts(window, {{32, 32, 180, 72}, {2700, 32, 2968, 72}});
    const std::vector<RECT> parts = HeaderParts(window);
    REQUIRE(parts.size() == 2);
    const RECT right{kFar + 2700, kFar + 32, kFar + 2968, kFar + 72};
    CHECK(EqualRect(&parts[1], &right));
    SetHeaderParts(window, {{32, 32, 180, 72}});
    CHECK(HeaderParts(window).size() == 1);
    SetHeaderParts(window, {});
    CHECK(HeaderParts(window).empty());
    DestroyWindow(window);
}

TEST_CASE("panel buttons: they take clicks but never the focus, right above their panel") {
    const auto window = [] {
        return CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP, kFar, kFar, 100, 50, nullptr,
                               nullptr, nullptr, nullptr);
    };
    const HWND panel = window(), over = window();  // the later one lies above
    REQUIRE(panel);
    REQUIRE(over);
    PanelButtons buttons([](const PanelButtonId&) {});
    const auto   above = [](HWND a, HWND b) {
        for (HWND h = GetWindow(b, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV))
            if (h == a) return true;
        return false;
    };
    const std::vector<PanelButtonAt> both{At("play", 0, panel), At("next", 40, panel)};
    buttons.Set(both);
    const HWND play = buttons.WindowOf(both[0].id), next = buttons.WindowOf(both[1].id);
    REQUIRE(play);
    REQUIRE(next);
    for (const HWND h : {play, next}) {
        CHECK(above(h, panel));
        CHECK(above(over, h));
        CHECK(SendMessageW(h, WM_MOUSEACTIVATE, 0, 0) == MA_NOACTIVATE);
        const LONG_PTR style = GetWindowLongPtrW(h, GWL_EXSTYLE);
        CHECK((style & WS_EX_NOACTIVATE) != 0);
        CHECK((style & WS_EX_TRANSPARENT) == 0);
    }
    // The panel raised, they follow.
    SetWindowPos(panel, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    CHECK(above(panel, play));
    buttons.Set(both);
    CHECK(above(play, panel));
    CHECK(above(next, panel));
    DestroyWindow(panel);
    DestroyWindow(over);
}
