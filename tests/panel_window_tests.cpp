// The on-screen panels' feed (ombra/panel_feed.h) and what the drawing process makes of it
// (ombra-ui/panel_window.h), without a window.

#include <doctest/doctest.h>

#include "ombra-ui/panel_window.h"
#include "ombra/json.h"
#include "ombra/panel_feed.h"

#include <dwrite.h>
#include <wrl/client.h>

#include <string>

using namespace ombra;
using namespace ombra_ui;

namespace {

PanelFeed::Item Item(const char* id, const char* text, const char* spot = "top_left", bool in_clips = false) {
    const std::string json = std::string(R"({"panel":")") + id + R"(","layout":{"row":[{"text":")" + text + R"("}]}})";
    return {"an-addon", id, L"C:\\Add ons\\\u00e9", spot, false, in_clips, ParseJson(json)};
}

struct Fonts {
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite;
    Theme                                  theme;
    Fonts() {
        REQUIRE(SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                              reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()))));
        REQUIRE(theme.InitFonts(dwrite.Get()));
    }
};

PanelFeed Feed(std::vector<PanelFeed::Item> panels) { return {1, std::move(panels)}; }

constexpr RECT kArea{0, 0, 1920, 1080};

}  // namespace

TEST_CASE("the panels' feed reads back as it was written, one line each") {
    PanelFeed feed;
    feed.game_pid = 4242;
    feed.panels   = {Item("fps", R"(a \"line\"\n)"), Item("hp", "100", "bottom_right", true)};
    const std::string line = WritePanelFeed(feed);
    CHECK(line.find('\n') == line.size() - 1);
    const auto back = ReadPanelFeed(line);
    REQUIRE(back);
    CHECK(back->game_pid == 4242);
    REQUIRE(back->panels.size() == 2);
    CHECK(back->panels[0].addon == "an-addon");
    CHECK(back->panels[0].dir == feed.panels[0].dir);
    CHECK(JsonEquals(back->panels[0].panel, feed.panels[0].panel));
    CHECK(back->panels[1].id == "hp");
    CHECK(back->panels[1].spot == "bottom_right");
    CHECK(back->panels[1].in_clips);
    CHECK_FALSE(ReadPanelFeed(R"({"game_pid":1)"));
    CHECK_FALSE(ReadPanelFeed(R"({"game_pid":1,"panels":[{}]})"));
}

TEST_CASE("only the window whose panel changed looks different") {
    Fonts      fonts;
    PanelBoard board;
    board.Set(Feed({Item("fps", "60"), Item("hp", "100", "bottom_right")}));
    board.Place(fonts.theme, kArea, 1.0f);
    REQUIRE(board.Windows().size() == 2);
    const auto fps = board.Look(board.Windows()[0]), hp = board.Look(board.Windows()[1]);

    board.Set(Feed({Item("fps", "61"), Item("hp", "100", "bottom_right")}));
    board.Place(fonts.theme, kArea, 1.0f);
    REQUIRE(board.Windows().size() == 2);
    CHECK(board.Look(board.Windows()[0]) != fps);
    CHECK(board.Look(board.Windows()[1]) == hp);
}

TEST_CASE("panels in one spot share a window unless clips treat them differently") {
    Fonts      fonts;
    PanelBoard board;
    board.Set(Feed({Item("a", "1"), Item("b", "2")}));
    board.Place(fonts.theme, kArea, 1.0f);
    REQUIRE(board.Windows().size() == 1);
    CHECK(board.Windows()[0].items.size() == 2);

    board.Set(Feed({Item("a", "1"), Item("b", "2", "top_left", true)}));
    board.Place(fonts.theme, kArea, 1.0f);
    CHECK(board.Windows().size() == 2);
}

TEST_CASE("a panel the drawing process can't read is left out") {
    Fonts           fonts;
    PanelBoard      board;
    PanelFeed::Item bad = Item("bad", "x");
    bad.panel           = ParseJson(R"({"panel":"bad"})");
    board.Set(Feed({bad, Item("good", "x")}));
    board.Place(fonts.theme, kArea, 1.0f);
    REQUIRE(board.Windows().size() == 1);
    CHECK(board.Windows()[0].items.size() == 1);
}
