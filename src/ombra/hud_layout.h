// Where the user put the add-ons' on-screen panels, and how each one looks (config key ui.hud_layout).
// One layout for all games, and one for a game that needs its own. Nothing here draws.
//
//   [{"game":"","panels":[{"addon":"some-addon","id":"stats","spot":"top_right","attached":true,"in_clips":true,
//                          "size":"medium","hidden":false,"opacity":0.5,"content_opacity":0.8,
//                          "display":"\\\\?\\DISPLAY#...","display_alike":true,"display_name":"Q27G4"}]},
//    {"game":"cs2.exe","panels":[...]}]
#pragma once

#include "ombra/json.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ombra {

enum class HudSize { kSmall, kMedium, kLarge };
double HudScale(HudSize size);  // 1 is the size the add-on gave it

inline constexpr double kHudContentOpacityMin = 0.1;  // a panel stays findable; `hidden` is what takes it away

struct HudPanel {
    std::string           addon, id;
    std::string           spot;             // as ui.toast_position; empty: the corner notifications don't use
    bool                  attached = true;
    bool                  in_clips = true;  // screen capture sees it
    bool                  hidden   = false;
    bool                  always   = false;  // also outside games. Only the layout for all games decides it
    HudSize               size     = HudSize::kMedium;
    std::optional<double> opacity;          // of its card, 0..1; absent: the add-on's choice, or Ombra's
    std::optional<double> content_opacity;  // of what it holds, kHudContentOpacityMin..1; absent: the add-on's choice
    std::string           display;          // ActiveDisplay::id of the one it was put on; empty: the game's
    bool                  display_alike = false;  // another of its model was on then: only the very one will do
    std::string           display_name;     // what to call that one while it is off; may be empty
};

struct HudGame {
    std::string           game;    // "cs2.exe"; empty: every game
    std::vector<HudPanel> panels;  // sharing a spot, the first is nearest the edge
};
using HudLayout = std::vector<HudGame>;

// Validate says what's wrong, naming no game or add-on (it is logged); Parse of an invalid value returns nothing.
bool      ValidateHudLayout(const JsonValue& v, std::string& err);
HudLayout ParseHudLayout(const JsonValue& v);
JsonValue SerializeHudLayout(const HudLayout& layout);

// Whether two exe names are one game, as a layout tells them apart.
bool SameHudGame(std::string_view a, std::string_view b);

struct HudPlace {
    size_t   panel = 0;  // index into the panels given
    HudPanel how;
};
// The panels `up` (add-on and panel name) as the user wants them in `game` ("cs2.exe"), in stacking
// order, hidden ones included. One the game's own layout doesn't name is as in the one for all games,
// after those it does; one no layout names comes last, with HudPanel's defaults. `always` is as in the one for all games.
std::vector<HudPlace> ArrangeHud(const HudLayout& layout, std::string_view game,
                                 const std::vector<std::pair<std::string, std::string>>& up);

// Whether the user wants panel `id` of `addon` up outside games too: set to it, and not hidden there.
bool HudAlways(const HudLayout& layout, std::string_view addon, std::string_view id);

}  // namespace ombra
