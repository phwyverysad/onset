#pragma once
// The picture of a marker, the same on a clip's timeline and on an add-on's page.

#include "ombra-ui/ui/widget.h"
#include "ombra/marker.h"

namespace ombra_ui {

inline IconType MarkerIcon(ombra::MarkerType t) {
    using T = ombra::MarkerType;
    switch (t) {
        case T::kKill:       return IconType::Kill;
        case T::kDeath:      return IconType::Death;
        case T::kAssist:     return IconType::Assist;
        case T::kWin:        return IconType::Win;
        case T::kLoss:       return IconType::Loss;
        case T::kObjective:  return IconType::Objective;
        case T::kHighlight:  return IconType::Highlight;
        case T::kRoundStart: return IconType::RoundStart;
        case T::kRoundEnd:   return IconType::Stop;
        case T::kClipSaved:  return IconType::Film;
        case T::kGameStart:  return IconType::GameStart;
        case T::kGameEnd:    return IconType::GameEnd;
        default:             return IconType::MarkerGeneric;
    }
}

// One read back from a file. The user's bookmark (save.h PlaceBookmark) is the generic marker no
// app owns: the ribbon its notification has, so it stands apart from an app's plain ones.
inline IconType MarkerIcon(const ombra::FileMarker& m) {
    return m.type == ombra::MarkerType::kGeneric && m.app.empty() ? IconType::Bookmark : MarkerIcon(m.type);
}

}  // namespace ombra_ui
