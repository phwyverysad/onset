// What makes the buttons of the on-screen panels clickable. A panel's window lets every click through
// (popup_window.h), so each button gets an invisible window of its own over it, for as long as it can be pressed.
#pragma once

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ombra_ui {

struct PanelButtonId {
    std::string addon, panel, button;
    bool operator==(const PanelButtonId&) const = default;
    bool None() const { return button.empty(); }
};

struct PanelButtonAt {
    PanelButtonId id;
    RECT          at{};            // on the desktop
    HWND          over = nullptr;  // the window it is drawn in: its own goes right above that one, never higher
};

class PanelButtons {
public:
    using Press = std::function<void(const PanelButtonId&)>;
    explicit PanelButtons(Press press) : press_(std::move(press)) {}
    ~PanelButtons() { Set({}); }
    PanelButtons(const PanelButtons&) = delete;
    PanelButtons& operator=(const PanelButtons&) = delete;

    // Those that can be pressed now. One that was there before keeps its window, and a press under way.
    void Set(const std::vector<PanelButtonAt>& buttons);
    bool Empty() const { return hits_.empty(); }

    // The one the pointer is over, and whether it is held down there. A press counts when it is let go
    // over the button it began on. Nothing here takes the focus.
    const PanelButtonId& Pointed() const { return pointed_; }
    bool                 Down() const { return !held_.None() && held_ == pointed_; }

    HWND WindowOf(const PanelButtonId& id) const;

private:
    struct Hit {
        PanelButtonId id;
        HWND          hwnd = nullptr;
        RECT          at{};
        PanelButtons* owner = nullptr;
    };
    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    void Point(PanelButtonId pointed, PanelButtonId held);
    void PlaceOver(const Hit& hit, HWND panel) const;

    const Press                       press_;
    std::vector<std::unique_ptr<Hit>> hits_;  // their windows point at them
    PanelButtonId                     pointed_, held_;
    bool                              warned_ = false;
};

// Tells the engine a button was pressed. Doesn't wait; presses arrive in order.
void SendPanelPress(const PanelButtonId& id);

}  // namespace ombra_ui
