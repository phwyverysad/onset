#include "ombra-ui/panel_buttons.h"

#include "ombra-ui/pipe_client.h"
#include "ombra/json.h"
#include "ombra/log.h"

#include <windowsx.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace ombra_ui {

namespace {

constexpr wchar_t kButtonWindowClass[] = L"OmbraPanelButton";  // not the panels' class: toasts go around those
constexpr size_t  kMaxUnsent           = 8;                    // the engine doesn't answer: later presses are lost
constexpr DWORD   kEngineMs            = 1500;

bool Inside(HWND hwnd, LPARAM at) {
    RECT client{};
    GetClientRect(hwnd, &client);
    return PtInRect(&client, POINT{GET_X_LPARAM(at), GET_Y_LPARAM(at)}) != FALSE;
}

HWND MakeWindow(WNDPROC proc, const RECT& at) {
    static const ATOM cls = [proc] {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc   = proc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kButtonWindowClass;
        return RegisterClassExW(&wc);
    }();
    if (!cls) return nullptr;
    const HWND hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kButtonWindowClass, L"",
                                      WS_POPUP, at.left, at.top, at.right - at.left, at.bottom - at.top, nullptr, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return nullptr;
    SetLayeredWindowAttributes(hwnd, 0, 1, LWA_ALPHA);  // can't be seen; at 0 clicks would go through
    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    return hwnd;
}

}  // namespace

LRESULT CALLBACK PanelButtons::Proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_CLOSE) {  // from outside, as a panel's own window
        PostQuitMessage(0);
        return 0;
    }
    const Hit* hit = reinterpret_cast<const Hit*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!hit) return DefWindowProcW(hwnd, msg, wparam, lparam);
    PanelButtons&       self = *hit->owner;
    const PanelButtonId id   = hit->id;
    switch (msg) {
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT leave{sizeof(leave), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&leave);
            // Without the button down, its release was missed.
            self.Point(Inside(hwnd, lparam) ? id : PanelButtonId{}, wparam & MK_LBUTTON ? self.held_ : PanelButtonId{});
            return 0;
        }
        case WM_MOUSELEAVE:
            if (self.pointed_ == id) self.Point({}, self.held_);
            return 0;
        case WM_LBUTTONDOWN:
            SetCapture(hwnd);
            self.Point(id, id);
            return 0;
        case WM_LBUTTONUP: {
            const bool inside = Inside(hwnd, lparam), pressed = inside && self.held_ == id;
            self.Point(inside ? id : PanelButtonId{}, {});
            if (GetCapture() == hwnd) ReleaseCapture();
            if (pressed) self.press_(id);
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (self.held_ == id) self.Point(self.pointed_, {});
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void PanelButtons::Point(PanelButtonId pointed, PanelButtonId held) {
    pointed_ = std::move(pointed);
    held_    = std::move(held);
}

HWND PanelButtons::WindowOf(const PanelButtonId& id) const {
    for (const auto& hit : hits_)
        if (hit->id == id) return hit->hwnd;
    return nullptr;
}

// Higher up, it would take the clicks meant for what lies over the panel.
void PanelButtons::PlaceOver(const Hit& hit, HWND panel) const {
    HWND above = GetWindow(panel, GW_HWNDPREV);
    for (; above; above = GetWindow(above, GW_HWNDPREV)) {
        if (above == hit.hwnd) return;
        if (std::none_of(hits_.begin(), hits_.end(), [&](const auto& h) { return h->hwnd == above; })) break;
    }
    SetWindowPos(hit.hwnd, above ? above : HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void PanelButtons::Set(const std::vector<PanelButtonAt>& buttons) {
    std::erase_if(hits_, [&](const auto& hit) {
        if (std::any_of(buttons.begin(), buttons.end(), [&](const PanelButtonAt& b) { return b.id == hit->id; })) return false;
        if (pointed_ == hit->id) Point({}, held_);
        if (held_ == hit->id) Point(pointed_, {});
        SetWindowLongPtrW(hit->hwnd, GWLP_USERDATA, 0);  // the messages of its end aren't the user's
        DestroyWindow(hit->hwnd);
        return true;
    });
    for (const PanelButtonAt& b : buttons) {
        auto it = std::find_if(hits_.begin(), hits_.end(), [&](const auto& hit) { return hit->id == b.id; });
        const bool added = it == hits_.end();
        if (added) {
            const HWND hwnd = MakeWindow(Proc, b.at);
            if (!hwnd) {
                if (!std::exchange(warned_, true)) ombra::Log::Warn("panels: no window for a button (%lu): it can't be pressed", GetLastError());
                continue;
            }
            it = hits_.insert(hits_.end(), std::make_unique<Hit>(Hit{b.id, hwnd, b.at, this}));
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(it->get()));
        }
        Hit& hit = **it;
        if (!EqualRect(&hit.at, &b.at)) {
            hit.at = b.at;
            SetWindowPos(hit.hwnd, nullptr, b.at.left, b.at.top, b.at.right - b.at.left, b.at.bottom - b.at.top,
                         SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
        }
        if (b.over) PlaceOver(hit, b.over);
        if (added) ShowWindow(hit.hwnd, SW_SHOWNOACTIVATE);
    }
}

void SendPanelPress(const PanelButtonId& id) {
    struct Sender {
        std::mutex                mutex;
        std::deque<PanelButtonId> unsent;
        bool                      running = false;

        void Run() {
            PipeClient engine;
            for (;;) {
                PanelButtonId next;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (unsent.empty()) {
                        running = false;
                        return;
                    }
                    next = std::move(unsent.front());
                    unsent.pop_front();
                }
                ombra::JsonValue req = ombra::JsonValue::MakeObject();
                req.Set("type", ombra::JsonValue::MakeStr("panel_press"));
                req.Set("addon", ombra::JsonValue::MakeStr(next.addon));
                req.Set("panel", ombra::JsonValue::MakeStr(next.panel));
                req.Set("button", ombra::JsonValue::MakeStr(next.button));
                const std::optional<ombra::JsonValue> reply = engine.Request(std::move(req), kEngineMs);
                const ombra::JsonValue *ok = reply ? reply->Find("ok") : nullptr, *error = reply ? reply->Find("error") : nullptr;
                if (!ok || !ok->b)
                    ombra::Log::Warn("panels: %s/%s: %s wasn't pressed: %s", next.addon.c_str(), next.panel.c_str(), next.button.c_str(),
                                     error ? error->str.c_str() : "no answer from the engine");
            }
        }
    };
    static Sender& sender = *new Sender;  // its thread may outlive main
    std::lock_guard<std::mutex> lock(sender.mutex);
    if (sender.unsent.size() >= kMaxUnsent) return;
    sender.unsent.push_back(id);
    if (!std::exchange(sender.running, true)) std::thread([] { sender.Run(); }).detach();
}

}  // namespace ombra_ui
