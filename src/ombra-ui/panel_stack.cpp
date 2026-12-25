#include "panel_stack.h"

#include "toast_window.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace ombra_ui {

namespace {

int Width(const RECT& r) { return r.right - r.left; }

bool Touches(const RECT& a, const RECT& b, int gap) {
    return a.left < b.right + gap && b.left < a.right + gap && a.top < b.bottom + gap && b.top < a.bottom + gap;
}

// The windows of one spot, holding `order` (indices into `panels`).
std::vector<StackWindow> BuildSpot(const std::vector<StackPanel>& panels, const std::vector<size_t>& order, const RECT& area,
                                   float radius, float scale) {
    std::vector<StackWindow> out;
    if (order.empty()) return out;
    const ToastSpot spot   = panels[order.front()].spot;
    const bool      top    = ToastSpotTop(spot);
    const int       margin = static_cast<int>(std::lround(kPanelMarginDip * scale));
    const int       gap    = static_cast<int>(std::lround(kPanelGapDip * scale));
    int             used   = margin;  // from the edge to where the next window starts

    for (size_t i = 0; i < order.size();) {
        const StackPanel& first    = panels[order[i]];
        const bool        attached = first.attached && i == 0;
        size_t            end      = i;
        int               w = 0, h = 0;
        for (; end < order.size(); ++end) {
            const StackPanel& p = panels[order[end]];
            if (p.in_clips != first.in_clips || (attached && !p.attached)) break;
            w = (std::max)(w, p.w);
            h += p.h + (attached || end == i ? 0 : gap);
        }
        StackWindow win;
        win.spot     = spot;
        win.attached = attached;
        win.in_clips = first.in_clips;
        if (attached) {
            const ToastPlacement at = PlaceToast(spot, true, area, w, h, radius, scale);
            win.bounds = {at.x, at.y, at.x + at.w, at.y + at.h};
            win.shape  = {std::lround(at.card.left), std::lround(at.card.top), std::lround(at.card.right), std::lround(at.card.bottom)};
            // Past the fillet too, which reaches along the edge below the card.
            const int card_end   = top ? win.bounds.top + win.shape.bottom - area.top : area.bottom - win.bounds.top - win.shape.top;
            const int window_end = top ? win.bounds.bottom - area.top : area.bottom - win.bounds.top;
            used                 = (std::max)(card_end + gap, window_end);
        } else {
            const LONG x = ToastSpotCenter(spot)  ? area.left + (Width(area) - w) / 2
                           : ToastSpotRight(spot) ? area.right - margin - w
                                                  : area.left + margin;
            const LONG y = top ? area.top + used : area.bottom - used - h;
            win.bounds   = {x, y, x + w, y + h};
            win.shape    = {0, 0, w, h};
            used += h + gap;
        }
        int along = 0;
        for (; i < end; ++i) {
            const StackPanel& p    = panels[order[i]];
            const int         item = attached ? w : p.w;
            const LONG        x    = win.shape.left + (ToastSpotCenter(spot) ? (w - item) / 2 : ToastSpotRight(spot) ? w - item : 0);
            const LONG        y    = top ? win.shape.top + along : win.shape.bottom - along - p.h;
            win.items.push_back({order[i], {x, y, x + item, y + p.h}});
            along += p.h + (attached ? 0 : gap);
        }
        out.push_back(std::move(win));
    }
    return out;
}

}  // namespace

StackResult StackPanels(const std::vector<StackPanel>& panels, const RECT& area, float radius, float scale) {
    struct Spot {
        std::vector<size_t>      order;
        std::vector<StackWindow> windows;
        bool                     full = false;
    };
    std::array<Spot, kToastSpots> spots;
    StackResult                   out;
    const int gap    = static_cast<int>(std::lround(kPanelGapDip * scale));
    const int margin = static_cast<int>(std::lround(kPanelMarginDip * scale));

    for (size_t i = 0; i < panels.size(); ++i) {
        if (panels[i].w <= 0 || panels[i].h <= 0) continue;  // empty: nothing to show, nothing in the way
        Spot& spot = spots[static_cast<size_t>(panels[i].spot)];
        bool  fits = !spot.full;
        if (fits) {
            std::vector<size_t> order = spot.order;
            order.push_back(i);
            std::vector<StackWindow> windows = BuildSpot(panels, order, area, radius, scale);
            for (const StackWindow& w : windows) {
                const int edge = w.attached ? 0 : margin;
                fits = fits && w.bounds.left >= area.left + edge && w.bounds.right <= area.right - edge &&
                       w.bounds.top >= area.top + edge && w.bounds.bottom <= area.bottom - edge;
                for (const Spot& other : spots)
                    if (&other != &spot)
                        for (const StackWindow& o : other.windows) fits = fits && !Touches(w.bounds, o.bounds, gap);
            }
            if (fits) {
                spot.order   = std::move(order);
                spot.windows = std::move(windows);
            }
        }
        if (!fits) {
            spot.full = true;
            out.hidden.push_back(i);
        }
    }
    for (Spot& spot : spots)
        for (StackWindow& w : spot.windows) out.windows.push_back(std::move(w));
    return out;
}

}  // namespace ombra_ui
