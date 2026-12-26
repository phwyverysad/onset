#include "ombra-ui/addon_settings.h"

#include "ombra-ui/marker_icon.h"

#include "ombra/util.h"

#include <algorithm>
#include <cmath>

namespace ombra_ui {

using ombra::JsonValue;

std::wstring Wide(const JsonValue& o, const char* key) {
    const auto* v = o.Find(key);
    return v && v->type == JsonValue::Type::String ? ombra::WideFromUtf8(v->str) : std::wstring();
}
std::string Narrow(const JsonValue& o, const char* key) {
    const auto* v = o.Find(key);
    return v && v->type == JsonValue::Type::String ? v->str : std::string();
}
double Num(const JsonValue& o, const char* key, double fallback) {
    const auto* v = o.Find(key);
    return v && v->type == JsonValue::Type::Number ? v->num : fallback;
}
bool Flag(const JsonValue& o, const char* key) {
    const auto* v = o.Find(key);
    return v && v->type == JsonValue::Type::Bool && v->b;
}
std::vector<std::wstring> Strings(const JsonValue& o, const char* key) {
    std::vector<std::wstring> out;
    if (const auto* a = o.Find(key); a && a->type == JsonValue::Type::Array)
        for (const auto& s : a->arr)
            if (s.type == JsonValue::Type::String) out.push_back(ombra::WideFromUtf8(s.str));
    return out;
}

void ReadAddonSettings(const JsonValue& o, AddonView& a) {
    if (const auto* sets = o.Find("settings"); sets && sets->type == JsonValue::Type::Array) {
        for (const auto& d : sets->arr) {
            AddonView::Setting s;
            s.id = Narrow(d, "id");
            s.type = Narrow(d, "type");
            if (s.id.empty() && s.type != "info") continue;
            s.title = Wide(d, "title");
            s.description = Wide(d, "description");
            if (const auto* def = d.Find("default")) s.def = *def;
            s.min = Num(d, "min");
            s.max = (std::max)(s.min, Num(d, "max", s.min));  // a slider needs min <= max
            s.step = Num(d, "step");
            s.max_length = static_cast<size_t>((std::max)(0.0, Num(d, "max_length")));
            s.required = Flag(d, "required");
            if (s.type == "event")
                s.marker = MarkerIcon(ombra::ParseMarkerType(Narrow(d, "kind")).value_or(ombra::MarkerType::kGeneric));
            s.important = Flag(d, "important");
            if (const auto* opts = d.Find("options"); opts && opts->type == JsonValue::Type::Array)
                for (const auto& op : opts->arr) s.options.emplace_back(Narrow(op, "value"), Wide(op, "title"));
            a.settings.push_back(std::move(s));
        }
    }
    if (const auto* own = o.Find("game_settings"); own && own->type == JsonValue::Type::Array) {
        for (const auto& d : own->arr) {
            AddonView::Game g;
            g.exe = Narrow(d, "game");
            g.switch_id = Narrow(d, "switch");
            if (g.exe.empty() || !FindSetting(a, g.switch_id)) continue;
            g.title = Wide(d, "title");
            g.description = Wide(d, "description");
            g.icon = Wide(d, "icon");
            for (const std::wstring& s : Strings(d, "settings")) g.settings.push_back(ombra::NarrowUtf8(s));
            a.game_settings.push_back(std::move(g));
        }
    }
}

bool Fits(const AddonView::Setting& s, const JsonValue& v) {
    if (s.type == "checkbox") return v.type == JsonValue::Type::Bool;
    if (s.type == "number") {
        if (v.type != JsonValue::Type::Number || v.num < s.min || v.num > s.max) return false;
        const double steps = s.step > 0 ? (v.num - s.min) / s.step : 0.0;
        return std::abs(steps - std::round(steps)) < 1e-6;
    }
    if (v.type != JsonValue::Type::String) return false;
    if (s.type == "event") return v.str == "off" || v.str == "marker" || v.str == "clip";
    if (s.type == "dropdown")
        return std::any_of(s.options.begin(), s.options.end(), [&](const auto& o) { return o.first == v.str; });
    if (s.type == "text")
        return (!s.max_length || v.str.size() <= s.max_length) &&
               std::none_of(v.str.begin(), v.str.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
    return false;
}

double NearestFit(const AddonView::Setting& s, double x) {
    x = std::clamp(x, s.min, (std::max)(s.min, s.max));
    if (s.step <= 0) return x;
    const double last = std::floor((s.max - s.min) / s.step + 1e-6);
    const double fit  = (std::min)(s.max, s.min + (std::min)(std::round((x - s.min) / s.step), last) * s.step);
    return std::abs(x - fit) < 1e-6 * s.step ? x : fit;  // as shown (0.25), not with a sum's float noise
}

const JsonValue* ValueOf(const JsonValue& values, const AddonView::Setting& s) {
    const JsonValue* v = values.Find(s.id);
    return v && Fits(s, *v) ? v : &s.def;
}

const AddonView::Setting* FindSetting(const AddonView& a, const std::string& id) {
    const auto it = std::find_if(a.settings.begin(), a.settings.end(), [&](const AddonView::Setting& s) { return s.id == id; });
    return it == a.settings.end() ? nullptr : &*it;
}

bool GameOn(const AddonView& a, const AddonView::Game& g, const JsonValue& values) {
    const AddonView::Setting* s = FindSetting(a, g.switch_id);
    const JsonValue*          v = s ? ValueOf(values, *s) : nullptr;
    return !v || v->type != JsonValue::Type::Bool || v->b;
}

}  // namespace ombra_ui
