// How the tray, Home, the bell and the toasts name the displays that aren't recording while others
// still are (conditions.h DisplaysDown), and that set as JSON (get_status, notices.json).
// Header-only: ombra_core and ombra_ui_core both use it.
#pragma once

#include "ombra/conditions.h"
#include "ombra/i18n.h"
#include "ombra/json.h"

#include <string>

namespace ombra {

// "Your main display isn't recording", "Display 2 isn't recording", "2 of 3 displays aren't recording".
inline std::wstring DisplaysNotRecordingText(const DisplaysDown& d) {
    if (d.primary) return Tr(L"Your main display isn't recording");
    if (d.number) return TrF(L"Display {0} isn't recording", {std::to_wstring(d.number)});
    return TrNF(d.down, L"{0} of {1} displays isn't recording", L"{0} of {1} displays aren't recording",
                {std::to_wstring(d.down), std::to_wstring(d.total)});
}

// The same on Home's Instant Replay tile, whose line holds about 21 letters at 150%.
inline std::wstring DisplaysStoppedText(const DisplaysDown& d) {
    if (d.primary) return Tr(L"Main display stopped");
    if (d.number) return TrF(L"Display {0} stopped", {std::to_wstring(d.number)});
    return TrNF(d.down, L"{0} of {1} stopped", L"{0} of {1} stopped", {std::to_wstring(d.down), std::to_wstring(d.total)});
}

// Under a saved clip.
inline std::wstring DisplaysWerentRecordingText(const DisplaysDown& d) {
    if (d.primary) return Tr(L"Your main display wasn't recording");
    if (d.number) return TrF(L"Display {0} wasn't recording", {std::to_wstring(d.number)});
    return TrNF(d.down, L"{0} of {1} displays wasn't recording", L"{0} of {1} displays weren't recording",
                {std::to_wstring(d.down), std::to_wstring(d.total)});
}

// On the Record tile while a recording runs.
inline std::wstring DisplaysNoPictureText(const DisplaysDown& d) {
    if (d.primary) return Tr(L"No picture from your main display");
    if (d.number) return TrF(L"No picture from Display {0}", {std::to_wstring(d.number)});
    return TrNF(d.down, L"No picture from {0} of {1} displays", L"No picture from {0} of {1} displays",
                {std::to_wstring(d.down), std::to_wstring(d.total)});
}

// The tray menu's first line.
inline std::wstring RecordingExceptText(const DisplaysDown& d) {
    if (d.primary) return Tr(L"Recording, except your main display");
    if (d.number) return TrF(L"Recording, except Display {0}", {std::to_wstring(d.number)});
    return TrNF(d.down, L"Recording, except {0} of {1} displays", L"Recording, except {0} of {1} displays",
                {std::to_wstring(d.down), std::to_wstring(d.total)});
}

inline JsonValue DisplaysDownToJson(const DisplaysDown& d) {
    JsonValue v = JsonValue::MakeObject();
    v.Set("down", JsonValue::MakeNum(d.down));
    v.Set("total", JsonValue::MakeNum(d.total));
    if (d.number) v.Set("number", JsonValue::MakeNum(d.number));
    if (d.primary) v.Set("primary", JsonValue::MakeBool(true));
    return v;
}

// None for a missing or malformed one (notices.json is a file anyone can edit).
inline DisplaysDown DisplaysDownFromJson(const JsonValue* v) {
    if (!v || v->type != JsonValue::Type::Object) return {};
    const auto num = [v](const char* key) -> uint32_t {
        const JsonValue* n = v->Find(key);
        return n && n->type == JsonValue::Type::Number && n->num >= 0 && n->num <= 1000 ? static_cast<uint32_t>(n->num) : 0;
    };
    DisplaysDown d{num("down"), num("total"), num("number")};
    const JsonValue* primary = v->Find("primary");
    d.primary = primary && primary->type == JsonValue::Type::Bool && primary->b;
    return d;
}

}  // namespace ombra
