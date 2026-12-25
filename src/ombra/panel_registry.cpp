#include "ombra/panel_registry.h"

#include "ombra/panel_layout.h"

#include <algorithm>

namespace ombra {

std::optional<PanelRequest> ReadPanelRequest(const JsonValue& req, std::string& error) {
    if (req.Find("layout")) {
        std::optional<PanelLayout> layout = ParsePanelLayout(req, error);
        if (!layout) return std::nullopt;
        PanelRequest out{std::move(layout->id), JsonValue::MakeObject()};
        for (const auto& [name, value] : req.obj)
            if (name != "type" && name != "id") out.panel->Set(name, value);
        return out;
    }
    const JsonValue* id = req.Find("panel");
    if (!id || id->type != JsonValue::Type::String || !ValidPanelId(id->str)) {
        error = "\"panel\" must be the panel's name: 1-32 of a-z, 0-9, '-' and '_'";
        return std::nullopt;
    }
    // Only a name takes the panel down, so a forgotten layout isn't taken for that.
    for (const auto& [name, value] : req.obj)
        if (name != "type" && name != "id" && name != "panel") {
            error = "\"layout\" is missing (without it, \"panel\" alone takes the panel down)";
            return std::nullopt;
        }
    return PanelRequest{id->str, std::nullopt};
}

bool PanelRegistry::Set(uint64_t run_id, const std::string& addon, PanelRequest request, std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto key = std::make_pair(addon, std::move(request.id));
        const auto it  = panels_.find(key);
        if (!request.panel) {
            if (it == panels_.end()) return true;
            panels_.erase(it);
        } else if (it != panels_.end()) {
            it->second.run_id = run_id;
            if (JsonEquals(it->second.panel, *request.panel)) return true;
            it->second.panel = std::move(*request.panel);
        } else {
            const auto up = std::count_if(panels_.begin(), panels_.end(), [&](const auto& p) { return p.first.first == addon; });
            if (static_cast<size_t>(up) >= kPanelsPerAddon) {
                error = "an add-on can have " + std::to_string(kPanelsPerAddon) + " panels up at once";
                return false;
            }
            panels_.emplace(key, Entry{run_id, std::move(*request.panel)});
        }
    }
    if (changed_) changed_();
    return true;
}

void PanelRegistry::Drop(uint64_t run_id) {
    size_t gone = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        gone = std::erase_if(panels_, [&](const auto& p) { return p.second.run_id == run_id; });
    }
    if (gone && changed_) changed_();
}

bool PanelRegistry::Any() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !panels_.empty();
}

bool PanelRegistry::Has(uint64_t run_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(panels_.begin(), panels_.end(), [&](const auto& p) { return p.second.run_id == run_id; });
}

std::vector<PanelRegistry::Panel> PanelRegistry::All() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Panel>          out;
    for (const auto& [key, entry] : panels_) out.push_back({key.first, key.second, entry.panel, entry.run_id});
    return out;
}

}  // namespace ombra
