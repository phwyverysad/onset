// A file an add-on names, kept inside its folder: its exe, its icon, a panel's pictures.
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace ombra {

// `path` as a relative path inside the add-on's folder to a file of type `type` (".exe"): printable
// ASCII, no drive, no "." or ".." parts, no empty parts. '/' becomes '\'. Null when it isn't one.
std::optional<std::string> AddonFilePath(std::string path, std::string_view type);

}  // namespace ombra
