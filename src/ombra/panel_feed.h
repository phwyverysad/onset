// What the engine tells the process that draws the on-screen panels (ombra-ui --panels): everything
// that is up, whole, one JSON line each time something changes. The pipe's end means take it all down.
#pragma once

#include "ombra/json.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

struct PanelFeed {
    struct Item {
        std::string  addon, id;         // together they name the panel from one line to the next
        std::wstring dir;               // the add-on's folder, for its pictures
        std::string  spot;              // as ui.toast_position
        bool         attached = false;
        bool         in_clips = false;  // screen capture sees it
        JsonValue    panel;             // what ParsePanelLayout takes
        double       scale    = 1;      // the user's size for it
        std::optional<double> opacity;  // of its card: the user's, over the panel's own
        std::optional<double> content_opacity;  // of all it holds: the user's, over the layout's own
        std::string  device;            // the display it is on ("\\.\DISPLAY1"); empty: over the game
    };
    uint32_t          game_pid = 0;  // those without a `device` go over this process's window
    std::vector<Item> panels;        // sharing a spot, the first is nearest the edge
};

std::string              WritePanelFeed(const PanelFeed& feed);  // ends in '\n'
std::optional<PanelFeed> ReadPanelFeed(const std::string& line);

}  // namespace ombra
