// The on-screen panels the running add-ons have up (protocol.h "panel"), as they last sent them.
// Only keeps them: what is shown, where and when is decided by whoever reads All().
#pragma once

#include "ombra/json.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ombra {

inline constexpr size_t kPanelsPerAddon = 4;

// One `panel` request, checked.
struct PanelRequest {
    std::string              id;     // the add-on's name for the panel
    std::optional<JsonValue> panel;  // what ParsePanelLayout takes; absent: the panel goes
};
// Null with `error`, a sentence for the add-on's developer.
std::optional<PanelRequest> ReadPanelRequest(const JsonValue& req, std::string& error);

class PanelRegistry {
public:
    struct Panel {
        std::string addon, id;
        JsonValue   panel;
        uint64_t    run_id = 0;  // whose it is
    };

    // `changed`: All() differs from before. On the caller's thread, perhaps under its locks, so it
    // must only signal.
    explicit PanelRegistry(std::function<void()> changed = {}) : changed_(std::move(changed)) {}

    // Puts up, replaces whole or takes down a panel of `addon`, by its run `run_id`. False with `error`:
    // it has kPanelsPerAddon others.
    bool Set(uint64_t run_id, const std::string& addon, PanelRequest request, std::string& error);
    // The run ended: what it has up goes, not what a newer run of the same add-on put in its place.
    void Drop(uint64_t run_id);

    bool Any() const;
    bool Has(uint64_t run_id) const;
    // By add-on and panel name, so the order never depends on who came first.
    std::vector<Panel> All() const;

private:
    struct Entry {
        uint64_t  run_id = 0;
        JsonValue panel;
    };
    const std::function<void()> changed_;
    mutable std::mutex          mutex_;
    std::map<std::pair<std::string, std::string>, Entry> panels_;  // by add-on and panel
};

}  // namespace ombra
