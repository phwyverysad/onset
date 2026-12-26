// The settings an add-on's manifest declares, as addon_list reports them (protocol.h): reading them
// and what a stored value counts as. Shared by Settings > Add-ons and the panel layout screen.

#pragma once

#include "ombra-ui/screens.h"

#include <optional>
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
// A template's field: its variables, and as much text as the engine takes.
void FillTemplateField(const AddonView::Setting& s, TemplateFieldControl& field);

// A number setting's nearest value to `x` the engine takes: the last whole step may be short of
// `max`, and a slider rounds to the decimals it shows.
double NearestFit(const AddonView::Setting& s, double x);

// What a declared setting holds: the stored value when it fits, else the default the add-on gets.
const ombra::JsonValue* ValueOf(const ombra::JsonValue& values, const AddonView::Setting& s);

const AddonView::Setting* FindSetting(const AddonView& a, const std::string& id);

// Leaves out of `values` what `a` doesn't declare or take: the engine would refuse the rest with it.
void DropUnfit(const AddonView& a, ombra::JsonValue& values);

// `text` in UTF-8, or nothing when it is over `max` bytes (0: no limit), as the engine counts them. An
// emoji is typed in two halves: the first counts as all of it, the second alone is refused.
std::optional<std::string> TextWithin(const std::wstring& text, size_t max);

// Whether a game's own switch is on, as the staged values stand.
bool GameOn(const AddonView& a, const AddonView::Game& g, const ombra::JsonValue& values);

// Edits to the add-ons' settings over what is saved ("addons" in the config), until they are saved.
// Values are compared as the add-on would get them, so one put back by hand is no edit.
class AddonEdits {
public:
    AddonEdits() = default;
    AddonEdits(std::vector<AddonView> addons, ombra::JsonValue saved);

    const AddonView* Find(const std::string& addon) const;
    ombra::JsonValue Values(const std::string& addon) const;  // as edited
    void Set(const std::string& addon, const std::string& setting, ombra::JsonValue value);
    bool Dirty() const { return !edits_.obj.empty(); }
    void Discard() { edits_ = ombra::JsonValue::MakeObject(); }

    // What set_config takes: each changed add-on's whole object.
    const ombra::JsonValue& Patch() const { return edits_; }
    // All add-ons' values once `patch` is saved.
    ombra::JsonValue With(const ombra::JsonValue& patch) const;
    // `patch` was saved; what changed since it was sent stays an edit.
    void Saved(const ombra::JsonValue& patch);
    // The edits of an earlier one, over what is saved now; an add-on that went away takes its own along.
    void Resume(const AddonEdits& was);

private:
    void Put(const std::string& addon, ombra::JsonValue values);

    std::vector<AddonView> addons_;
    ombra::JsonValue saved_ = ombra::JsonValue::MakeObject(), edits_ = ombra::JsonValue::MakeObject();
};

// `edited`, made over `was`, moved onto `now`: only what was edited replaces what `now` holds. All three
// are the whole "addons" object.
ombra::JsonValue MoveEdits(const ombra::JsonValue& edited, const ombra::JsonValue& was, const ombra::JsonValue& now);

}  // namespace ombra_ui
