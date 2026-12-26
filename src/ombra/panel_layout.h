// What an add-on puts in an on-screen panel, as JSON: rows and columns of text, icons, pictures, bars,
// graphs and buttons. Parsed and checked here, by the engine before anything is shown and again by what draws
// it, so both know the same limits. Sizes are in DIPs. Nothing here draws.
//
//   {"panel":"stats","layout":{"row":[{"icon":"gauge"},{"text":"143","weight":"bold"},{"text":"fps","color":"muted"}]}}
//
// Around the layout, all optional: "background" and "radius" and "pad" (its card's, in place of
// Ombra's look), "opacity" (of the card, 0..1; Ombra's own is see-through, a colour of its own as given), "font" (a family every text uses unless it names its own).
#pragma once

#include "ombra/json.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ombra {

inline constexpr size_t kPanelMaxNodes       = 64;
inline constexpr int    kPanelMaxDepth       = 6;     // rows and columns inside each other
inline constexpr size_t kPanelMaxTextBytes   = 256;   // one text
inline constexpr size_t kPanelMaxPictures    = 8;
inline constexpr size_t kPanelMaxButtons     = 8;
inline constexpr size_t kPanelMaxGraphPoints = 120;
inline constexpr double kPanelMaxWidth       = 480;
inline constexpr double kPanelMaxHeight      = 480;
inline constexpr double kPanelCardOpacity    = 0.72;  // Ombra's own card, unless the panel says

// A colour of its own, or one of Ombra's, which follows the user's theme.
struct PanelColor {
    enum class Kind : uint8_t { kText, kMuted, kAccent, kSuccess, kWarning, kDanger, kOwn };
    Kind     kind = Kind::kText;
    uint32_t rgba = 0;  // kOwn: 0xRRGGBBAA
    bool operator==(const PanelColor&) const = default;
};

struct PanelNode {
    enum class Type : uint8_t { kRow, kColumn, kText, kIcon, kPicture, kBar, kGraph, kButton };
    enum class Align : uint8_t { kStart, kCenter, kEnd, kStretch };
    Type  type = Type::kRow;

    // Every node: its share of the space its row or column has left over (0: its own size only).
    double grow = 0;
    double opacity = 1;  // 0..1, of all it draws; a row's or column's children fade with it, as one

    // Rows and columns
    std::vector<PanelNode> children;
    double                 gap   = 6;
    double                 pad   = 0;
    Align                  align = Align::kCenter;  // across: a row's children up and down. A column's default is kStart
    std::optional<PanelColor> background;
    double                 radius = 0;  // the background's corners; a picture's too
    bool                   theme_radius = false;  // the user's own, as their thumbnails have, not `radius`

    // Text
    std::string text;
    std::string font;          // empty: the panel's
    double      size   = 14;   // also an icon's, and that of what is on a button
    int         weight = 400;
    double      min_width = 0; // so a changing number doesn't move what is beside it
    double      max_width = 0; // a longer text ends in "..."; 0: as wide as it is
    Align       text_align = Align::kStart;
    PanelColor  color;         // text, icon, a bar's fill, a graph's line, what is on a button

    std::string icon;          // one of kPanelIcons; a button has this, `text` or both
    std::string picture;       // a .png in the add-on's folder, '\' separated, or "@" and one it handed over (addon_pictures.h)

    // Pictures, bars and graphs. 0: as wide as its place, for a bar or graph
    double width = 0, height = 0;
    double value = 0;                   // a bar's, 0..1
    std::optional<PanelColor> track;    // behind a bar's fill
    std::vector<double> points;         // a graph's, oldest first
    std::optional<double> low, high;    // the graph's bottom and top; absent: its points' own

    // Buttons
    std::string button;          // the add-on's name for it (ValidPanelId), once per panel: a panel sent again keeps it pressed by this
    bool        enabled = true;  // false: drawn faint, can't be pressed
    bool        primary = false; // filled with the accent
};

struct PanelLayout {
    std::string id;  // "panel": the add-on's own name for it
    PanelNode   root;
    std::optional<PanelColor> background;  // absent: Ombra's card
    std::optional<double>     radius, pad;
    double                    opacity = kPanelCardOpacity;  // 1 with a background of its own
    std::string               font;        // empty: Ombra's
};

// The icons a panel can name.
inline constexpr std::string_view kPanelIcons[] = {
    "alert", "assist", "bell",  "bookmark", "bug",    "camera", "check",  "death",  "eye",  "film",
    "gamepad", "gauge", "globe", "highlight", "kill", "loss",   "mic",    "monitor", "music", "next", "objective", "pause",
    "play",  "power", "previous", "record", "replay",   "stop",   "switch", "volume", "volume_off", "win", "zap",
};

// 1-32 of a-z, 0-9, '-' and '_'.
bool ValidPanelId(std::string_view id);

// The pictures in it that the add-on handed over ("@..."), each once.
std::vector<std::string> GivenPictures(const PanelLayout& layout);

// Null with `error`, a sentence that names the place ("layout.row[1].size must be ..."): a mistake is
// told, never guessed around, unknown fields included.
std::optional<PanelLayout> ParsePanelLayout(const JsonValue& panel, std::string& error);
// Gives the card this opacity in place of all the add-on chose, its background colour's own too.
void SetCardOpacity(PanelLayout& layout, double opacity);
// The button of that name, if it can be pressed: enabled, and neither it nor what holds it is invisible.
const PanelNode* FindPanelButton(const PanelLayout& layout, std::string_view id);

}  // namespace ombra
