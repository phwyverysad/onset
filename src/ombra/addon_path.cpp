#include "ombra/addon_path.h"

#include <algorithm>
#include <cctype>

namespace ombra {

namespace {
constexpr size_t kEntryMaxChars = 200;
}

std::optional<std::string> AddonFilePath(std::string entry, std::string_view type) {
    if (entry.empty() || entry.size() > kEntryMaxChars) return std::nullopt;
    for (char& c : entry) {
        if (c == '/') c = '\\';
        if (c < 0x20 || c > 0x7e) return std::nullopt;
        if (std::string_view(":*?\"<>|").find(c) != std::string_view::npos) return std::nullopt;
    }
    size_t start = 0;
    for (;;) {
        const size_t end  = entry.find('\\', start);
        const std::string part = entry.substr(start, end == std::string::npos ? std::string::npos : end - start);
        // Windows drops trailing dots and spaces from names, so "x." would reach another file.
        if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ' ||
            part.front() == ' ')
            return std::nullopt;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (entry.size() <= type.size()) return std::nullopt;
    std::string ext = entry.substr(entry.size() - type.size());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext != type) return std::nullopt;
    return entry;
}

}  // namespace ombra
