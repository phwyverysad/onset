#include "ombra/display_id.h"

#include "ombra/util.h"

#include <doctest/doctest.h>

#include <algorithm>

using namespace ombra;

namespace {

ActiveDisplay Display(const char* id) { return {id, "", "", false, {}}; }

}  // namespace

TEST_CASE("display id: a display is found by its id, or as the only one of its model") {
    const std::string one = R"(\\?\DISPLAY#AAA1111#5&1&0&UID1#{x})", other_port = R"(\\?\DISPLAY#AAA1111#5&1&0&UID2#{x})",
                      third_port = R"(\\?\DISPLAY#AAA1111#5&1&0&UID3#{x})", laptop = R"(\\?\DISPLAY#BBB2222#5&1&0&UID1#{x})";
    CHECK(FindDisplay({Display(laptop.c_str()), Display(one.c_str())}, one) == 1);
    CHECK(FindDisplay({Display(laptop.c_str()), Display(other_port.c_str())}, one) == 1);
    CHECK(FindDisplay({Display(other_port.c_str()), Display(one.c_str())}, one) == 1);          // itself before a twin
    CHECK(FindDisplay({Display(other_port.c_str()), Display(third_port.c_str())}, one) == -1);  // which one, nobody knows
    CHECK(FindDisplay({Display(laptop.c_str())}, one) == -1);
    CHECK(FindDisplay({Display(laptop.c_str())}, "") == -1);
    CHECK(FindDisplay({Display("odd")}, "strange") == -1);
    // One that had a twin: what is left may be that twin.
    CHECK(FindDisplay({Display(laptop.c_str()), Display(other_port.c_str())}, one, true) == -1);
    CHECK(FindDisplay({Display(other_port.c_str()), Display(one.c_str())}, one, true) == 1);
    CHECK(HasTwin({Display(other_port.c_str()), Display(one.c_str())}, one));
    CHECK_FALSE(HasTwin({Display(laptop.c_str()), Display(one.c_str())}, one));
}

TEST_CASE("display id: the displays that are on, where Windows has them") {
    const std::vector<ActiveDisplay> displays = ActiveDisplays();
    if (displays.empty()) return;  // no display at all, as on a build server
    for (const ActiveDisplay& d : displays) {
        CHECK_FALSE(d.id.empty());
        CHECK(FindDisplay(displays, d.id) >= 0);
    }
    struct Found {
        const std::vector<ActiveDisplay>& displays;
        int                               missing = 0;
    } found{displays};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM at) -> BOOL {
        Found&         f = *reinterpret_cast<Found*>(at);
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoW(monitor, &info) &&
            std::none_of(f.displays.begin(), f.displays.end(),
                         [&](const ActiveDisplay& d) { return d.device == NarrowUtf8(info.szDevice); }))
            ++f.missing;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    CHECK(found.missing == 0);
}
