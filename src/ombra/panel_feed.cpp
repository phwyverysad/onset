#include "ombra/panel_feed.h"

#include "ombra/util.h"

namespace ombra {

std::string WritePanelFeed(const PanelFeed& feed) {
    JsonValue panels = JsonValue::MakeArray();
    for (const PanelFeed::Item& p : feed.panels) {
        JsonValue v = JsonValue::MakeObject();
        v.Set("addon", JsonValue::MakeStr(p.addon));
        v.Set("id", JsonValue::MakeStr(p.id));
        v.Set("dir", JsonValue::MakeStr(NarrowUtf8(p.dir)));
        v.Set("spot", JsonValue::MakeStr(p.spot));
        v.Set("attached", JsonValue::MakeBool(p.attached));
        v.Set("in_clips", JsonValue::MakeBool(p.in_clips));
        v.Set("panel", p.panel);
        v.Set("scale", JsonValue::MakeNum(p.scale));
        if (p.opacity) v.Set("opacity", JsonValue::MakeNum(*p.opacity));
        if (p.content_opacity) v.Set("content_opacity", JsonValue::MakeNum(*p.content_opacity));
        if (!p.device.empty()) v.Set("device", JsonValue::MakeStr(p.device));
        panels.arr.push_back(std::move(v));
    }
    JsonValue line = JsonValue::MakeObject();
    line.Set("game_pid", JsonValue::MakeNum(feed.game_pid));
    line.Set("panels", std::move(panels));
    return WriteJsonCompactExact(line) + "\n";
}

std::optional<PanelFeed> ReadPanelFeed(const std::string& line) {
    using Type = JsonValue::Type;
    JsonValue v;
    try {
        v = ParseJson(line);
    } catch (const std::string&) {
        return std::nullopt;
    }
    const auto field = [](const JsonValue& in, const char* key, Type type) {
        const JsonValue* f = in.Find(key);
        return f && f->type == type ? f : nullptr;
    };
    const JsonValue* pid    = field(v, "game_pid", Type::Number);
    const JsonValue* panels = field(v, "panels", Type::Array);
    if (!pid || !panels) return std::nullopt;
    PanelFeed feed;
    feed.game_pid = static_cast<uint32_t>(pid->num);
    for (const JsonValue& p : panels->arr) {
        const JsonValue *addon = field(p, "addon", Type::String), *id = field(p, "id", Type::String),
                        *dir = field(p, "dir", Type::String), *spot = field(p, "spot", Type::String),
                        *attached = field(p, "attached", Type::Bool), *in_clips = field(p, "in_clips", Type::Bool),
                        *panel = field(p, "panel", Type::Object);
        if (!addon || !id || !dir || !spot || !attached || !in_clips || !panel) return std::nullopt;
        PanelFeed::Item& item = feed.panels.emplace_back(
            PanelFeed::Item{addon->str, id->str, WideFromUtf8(dir->str), spot->str, attached->b, in_clips->b, *panel});
        if (const JsonValue* scale = field(p, "scale", Type::Number)) item.scale = scale->num;
        if (const JsonValue* opacity = field(p, "opacity", Type::Number)) item.opacity = opacity->num;
        if (const JsonValue* content = field(p, "content_opacity", Type::Number)) item.content_opacity = content->num;
        if (const JsonValue* device = field(p, "device", Type::String)) item.device = device->str;
    }
    return feed;
}

}  // namespace ombra
