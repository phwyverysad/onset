#include "ombra/display_id.h"

#include "ombra/util.h"

#include <algorithm>
#include <tuple>

namespace ombra {

namespace {

// "\\?\DISPLAY#AOCB403#5&3935d9ea&0&UID4352#{...}": the maker and model stand second. Empty: not such a path.
std::string ModelOf(const std::string& id) {
    const size_t from = id.find('#');
    const size_t to   = from == std::string::npos ? from : id.find('#', from + 1);
    return to == std::string::npos ? std::string() : id.substr(from + 1, to - from - 1);
}

bool IsInternal(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY t) {
    return t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL || t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS ||
           t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED || t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED;
}

}  // namespace

std::vector<ActiveDisplay> ActiveDisplays() {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG                                 got = ERROR_INSUFFICIENT_BUFFER;
    for (int i = 0; i < 3 && got == ERROR_INSUFFICIENT_BUFFER; ++i) {  // one may be plugged in between the calls
        UINT32 path_count = 0, mode_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) return {};
        paths.resize(path_count);
        modes.resize(mode_count);
        got = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
        if (got == ERROR_SUCCESS) paths.resize(path_count);
    }
    if (got != ERROR_SUCCESS) return {};

    std::vector<ActiveDisplay> out;
    for (const DISPLAYCONFIG_PATH_INFO& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), path.sourceInfo.adapterId, path.sourceInfo.id};
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target), path.targetInfo.adapterId, path.targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS ||
            !target.monitorDevicePath[0])
            continue;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsExW(source.viewGdiDeviceName, ENUM_CURRENT_SETTINGS, &mode, 0)) continue;
        const LONG x = mode.dmPosition.x, y = mode.dmPosition.y;
        out.push_back({NarrowUtf8(target.monitorDevicePath), NarrowUtf8(target.monitorFriendlyDeviceName),
                       NarrowUtf8(source.viewGdiDeviceName), IsInternal(target.outputTechnology),
                       {x, y, x + static_cast<LONG>(mode.dmPelsWidth), y + static_cast<LONG>(mode.dmPelsHeight)}});
    }
    std::sort(out.begin(), out.end(), [](const ActiveDisplay& a, const ActiveDisplay& b) {
        return std::tie(a.bounds.left, a.bounds.top, a.id) < std::tie(b.bounds.left, b.bounds.top, b.id);
    });
    return out;
}

int FindDisplay(const std::vector<ActiveDisplay>& displays, const std::string& id, bool alike) {
    if (id.empty()) return -1;
    const std::string model = ModelOf(id);
    int               twin = -1, count = 0;
    for (size_t i = 0; i < displays.size(); ++i) {
        if (displays[i].id == id) return static_cast<int>(i);
        if (!model.empty() && ModelOf(displays[i].id) == model) {
            twin = static_cast<int>(i);
            ++count;
        }
    }
    return count == 1 && !alike ? twin : -1;
}

bool HasTwin(const std::vector<ActiveDisplay>& displays, const std::string& id) {
    const std::string model = ModelOf(id);
    return !model.empty() && std::any_of(displays.begin(), displays.end(),
                                         [&](const ActiveDisplay& d) { return d.id != id && ModelOf(d.id) == model; });
}

}  // namespace ombra
