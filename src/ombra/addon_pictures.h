// Pictures a running add-on hands over for its panels, such as the cover of the song that plays: a
// confined one can't write into its own folder, and the process that draws panels can't read
// anywhere else of its.
//
// Each is a file of ours, `<dir>\<name>.png`, where no add-on can write: what was checked is what gets
// drawn. A layout names it "@<name>". The name holds its content's hash, so another picture is
// another layout, which is what makes the panel load it. Where they are: addon_path.h.
//
// Not locked: the caller's to do (AddonHost, under its mutex).
#pragma once

#include "ombra/json.h"

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ombra {

// In base64 it fits a message (kMaxApiMessageBytes); 120 x 120 pixels at 24 bits always do.
inline constexpr size_t kGivenPictureMaxBytes = 45 * 1024;
inline constexpr size_t kGivenPicturesMax     = 40;  // of one run; more than its panels can show at once

struct GivenPicture {
    std::string png;
    std::string hash;
};
// A PNG in base64, checked; null with `error`. Slow enough to do outside a lock.
std::optional<GivenPicture> ReadGivenPicture(std::string_view base64, std::string& error);

class AddonPictures {
public:
    // `dir` is this class's alone. Empty: nothing can be handed over.
    explicit AddonPictures(std::wstring dir) : dir_(std::move(dir)) {}

    // Keeps a run's picture and gives its name for "picture", "@" included. Past
    // kGivenPicturesMax of that run its oldest that isn't `in_use` goes. Null with `error`: it couldn't be written.
    std::optional<std::string> Add(uint64_t run_id, const GivenPicture& picture, const std::vector<std::string>& in_use, std::string& error);
    // Whether that run handed it over and it is still there.
    bool Has(uint64_t run_id, const std::string& name) const;
    void Drop(uint64_t run_id);  // the run ended: all of its go
    void Clear();                // and those an earlier engine left

private:
    struct Given {
        uint64_t    run_id = 0;
        std::string name;
    };
    std::wstring      dir_;
    std::deque<Given> given_;  // oldest first
};

// Null unless `text` is whole base64, padded, without spaces.
std::optional<std::string> FromBase64(std::string_view text);

}  // namespace ombra
