// The settings an add-on's manifest declares, as addon_list reports them (protocol.h): reading them
// and what a stored value counts as. Shared by Settings > Add-ons and the panel layout screen.

#pragma once

#include "ombra-ui/screens.h"

#include <string>
#include <vector>

namespace ombra_ui {

// A reply's field, or the empty value when it is missing or of another type.
std::wstring Wide(const ombra::JsonValue& o, const char* key);
std::string Narrow(const ombra::JsonValue& o, const char* key);
double Num(const ombra::JsonValue& o, const char* key, double fallback = 0);
bool Flag(const ombra::JsonValue& o, const char* key);
std::vector<std::wstring> Strings(const ombra::JsonValue& o, const char* key);

// Fills `a.settings` and `a.game_settings` from one entry of the reply.
void ReadAddonSettings(const ombra::JsonValue& entry, AddonView& a);

// Whether the engine takes `v` for `s`: addon_manifest.cpp's FitsSetting, over the reply's declarations.
bool Fits(const AddonView::Setting& s, const ombra::JsonValue& v);

// A number setting's nearest value to `x` the engine takes: the last whole step may be short of
// `max`, and a slider rounds to the decimals it shows.
double NearestFit(const AddonView::Setting& s, double x);

// What a declared setting holds: the stored value when it fits, else the default the add-on gets.
const ombra::JsonValue* ValueOf(const ombra::JsonValue& values, const AddonView::Setting& s);

const AddonView::Setting* FindSetting(const AddonView& a, const std::string& id);

// Whether a game's own switch is on, as the staged values stand.
bool GameOn(const AddonView& a, const AddonView::Game& g, const ombra::JsonValue& values);

}  // namespace ombra_ui
