#include "ombra-ui/panel_window.h"

#include "ombra-ui/popup_window.h"
#include "ombra/addon_path.h"
#include "ombra/brand.h"
#include "ombra/config.h"
#include "ombra/log.h"
#include "ombra/panel_visibility.h"
#include "ombra/util.h"

#include <shellscalingapi.h>

#include <algorithm>
#include <mutex>
#include <thread>

namespace ombra_ui {

namespace {

constexpr UINT  kPicturePx   = 256;   // the long side a picture is kept at
constexpr DWORD kFollowMs    = 1000;  // how often the game's window is looked at
constexpr wchar_t kPanelWindowClass[] = L"OmbraPanelWindow";

bool PictureAllowed(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    std::string error = "it can't be opened";
    bool        ok    = false;
    if (file != INVALID_HANDLE_VALUE) {
        std::string   head(ombra::kAddonIconHeadBytes, '\0');
        LARGE_INTEGER size{};
        DWORD         got = 0;
        if (GetFileSizeEx(file, &size) && ReadFile(file, head.data(), static_cast<DWORD>(head.size()), &got, nullptr)) {
            head.resize(got);
            ok = ombra::CheckAddonIcon(head, static_cast<uint64_t>(size.QuadPart), error);
        }
        CloseHandle(file);
    }
    if (!ok) ombra::Log::Warn("panels: %ls isn't shown: %s", path.c_str(), error.c_str());
    return ok;
}

}  // namespace

std::shared_ptr<const FileIcon> PanelBoard::Picture(const std::wstring& path) {
    const auto [it, added] = pictures_.try_emplace(path);
    if (added && PictureAllowed(path)) it->second = std::make_shared<const FileIcon>(LoadFileIcon(path, kPicturePx));
    return it->second;
}

void PanelBoard::Set(const ombra::PanelFeed& feed) {
    std::vector<Panel> next;
    for (const ombra::PanelFeed::Item& item : feed.panels) {
        const auto old = std::find_if(panels_.begin(), panels_.end(), [&](const Panel& p) {
            return p.view && p.item.addon == item.addon && p.item.id == item.id;
        });
        Panel panel;
        if (old != panels_.end() && old->item.dir == item.dir && ombra::JsonEquals(old->item.panel, item.panel)) {
            panel = std::move(*old);
        } else {
            std::string error;
            auto        layout = ombra::ParsePanelLayout(item.panel, error);
            if (!layout) {  // the engine checked it already
                ombra::Log::Warn("panels: %s/%s isn't shown: %s", item.addon.c_str(), item.id.c_str(), error.c_str());
                continue;
            }
            panel.view = std::make_unique<PanelView>();
            panel.view->Set(std::move(*layout), [&](const std::string& path) {
                return Picture(item.dir + L"\\" + ombra::WideFromUtf8(path));
            });
            panel.revision = ++revisions_;
        }
        panel.item = item;
        next.push_back(std::move(panel));
    }
    panels_ = std::move(next);
    windows_.clear();  // they index the panels before
}

void PanelBoard::Place(const Theme& t, const RECT& area, float s) {
    std::vector<StackPanel> stack;
    for (const Panel& p : panels_) {
        const D2D1_SIZE_F size = p.view->Measure(t, s);
        stack.push_back({ParseToastSpot(p.item.spot), p.item.attached, p.item.in_clips, static_cast<int>(size.width),
                         static_cast<int>(size.height)});
    }
    windows_ = StackPanels(stack, area, ToastCard::EdgeRadius(t, s), s).windows;
}

void PanelBoard::Draw(ID2D1DeviceContext* dc, const Theme& t, float s, const StackWindow& w) {
    const auto rect = [](const RECT& r) {
        return D2D1::RectF(static_cast<float>(r.left), static_cast<float>(r.top), static_cast<float>(r.right),
                           static_cast<float>(r.bottom));
    };
    ComPtr<ID2D1PathGeometry> shape;
    if (w.attached) {
        std::vector<AttachedBand> bands;
        for (const StackWindow::Item& i : w.items)
            bands.push_back({static_cast<float>(i.rect.top), static_cast<float>(i.rect.bottom), panels_[i.panel].view->Surface(t, true)});
        shape = DrawAttachedShape(dc, w.spot, rect(w.shape), ToastCard::EdgeRadius(t, s), bands);
        if (!shape) return;
    }
    for (const StackWindow::Item& i : w.items) panels_[i.panel].view->Draw(dc, t, s, rect(i.rect), shape.Get());
}

std::vector<int64_t> PanelBoard::Look(const StackWindow& w) const {
    std::vector<int64_t> look{w.bounds.right - w.bounds.left, w.bounds.bottom - w.bounds.top};
    const auto           add = [&](const RECT& r) { look.insert(look.end(), {r.left, r.top, r.right, r.bottom}); };
    add(w.shape);
    for (const StackWindow::Item& i : w.items) {
        look.push_back(panels_[i.panel].revision);
        add(i.rect);
    }
    return look;
}

namespace {

// The last line that came over the feed. Read on a thread of its own, so the engine never waits on
// a drawing, and lines that came meanwhile are skipped.
struct FeedReader {
    HANDLE      feed = nullptr;
    HANDLE      news = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::mutex  mutex;
    std::string line;
    bool        fresh = false, ended = false;

    void Run() {
        std::string rest;
        char        buf[16 * 1024];
        DWORD       got = 0;
        while (ReadFile(feed, buf, sizeof(buf), &got, nullptr) && got) {
            rest.append(buf, got);
            const size_t end = rest.rfind('\n');
            if (end == std::string::npos) continue;
            const size_t before = end ? rest.rfind('\n', end - 1) : std::string::npos;
            const size_t start  = before == std::string::npos ? 0 : before + 1;
            {
                std::lock_guard<std::mutex> lock(mutex);
                line  = rest.substr(start, end - start);
                fresh = true;
            }
            rest.erase(0, end + 1);
            SetEvent(news);
        }
        std::lock_guard<std::mutex> lock(mutex);
        ended = true;
        SetEvent(news);
    }
};

struct Where {
    RECT  area{};
    float scale = 1;
    bool operator==(const Where& o) const { return EqualRect(&area, &o.area) && scale == o.scale; }
};

class PanelWindows {
public:
    bool Init() {
        // WARP: small, mostly still pictures take it a sixth of the memory a graphics driver brings, and
        // less CPU; the game keeps its GPU.
        if (!gfx_.Init(/*warp=*/true, nullptr)) return false;
        if (!theme_.InitFonts(gfx_.dwrite.Get())) return false;
        ApplyPopupTheme(theme_, ombra::LoadConfig());
        return true;
    }
    ~PanelWindows() {
        while (!live_.empty()) Drop(live_.size() - 1);
    }

    void Set(const ombra::PanelFeed& feed) {
        if (pid_ != feed.game_pid) game_ = nullptr;
        pid_ = feed.game_pid;
        board_.Set(feed);
        placed_ = false;
    }

    // Brings the screen up to date. False: drawing failed.
    bool Update() {
        const std::optional<Where> where = FindGame();
        if (placed_ && where == where_) return true;
        if (where) {
            if (!where_ || where->scale != where_->scale) {
                theme_.SetFontScale(where->scale);
                for (Live& l : live_) l.look.clear();
            }
            board_.Place(theme_, where->area, where->scale);
        }
        where_  = where;
        placed_ = true;

        // Each window goes on as the one of its kind and spot, so a change never blinks.
        std::vector<Live> before = std::move(live_);
        live_.clear();
        bool ok = true;
        if (where)
            for (const StackWindow& w : board_.Windows()) {
                const auto old = std::find_if(before.begin(), before.end(), [&](const Live& l) {
                    return l.hwnd && l.spot == w.spot && l.attached == w.attached && l.in_clips == w.in_clips;
                });
                Live live{nullptr, w.spot, w.attached, w.in_clips};
                if (old != before.end()) std::swap(live, *old);
                live_.push_back(std::move(live));
                if (!(ok = Show(live_.back(), w))) break;
            }
        for (Live& l : before) live_.push_back(std::move(l));
        const size_t keep = live_.size() - before.size();
        while (live_.size() > keep) Drop(live_.size() - 1);
        return ok;
    }

private:
    struct Live {
        HWND                 hwnd     = nullptr;
        ToastSpot            spot     = ToastSpot::TopLeft;
        bool                 attached = false, in_clips = false;
        RECT                 bounds{};
        std::vector<int64_t> look{};
        PopupSurface         surface{};
    };

    void Drop(size_t i) {
        if (gfx_.dc) gfx_.dc->SetTarget(nullptr);
        live_[i].surface.Reset();
        if (live_[i].hwnd) DestroyWindow(live_[i].hwnd);
        live_.erase(live_.begin() + static_cast<std::ptrdiff_t>(i));
    }

    // The part of the game's display panels may use: all of it under a game that fills it, else
    // what the taskbar leaves.
    std::optional<Where> FindGame() {
        if (!game_ || !IsWindow(game_) || !IsWindowVisible(game_) || IsIconic(game_)) {
            const std::vector<ombra::WindowCandidate> windows = ombra::SnapshotTargetWindows();
            const int                                 i       = ombra::GameWindowOf(windows, pid_);
            game_ = i < 0 ? nullptr : reinterpret_cast<HWND>(static_cast<uintptr_t>(windows[static_cast<size_t>(i)].id));
            if (!game_ || IsIconic(game_)) return std::nullopt;
        }
        const HMONITOR mon = MonitorFromWindow(game_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO    mi{sizeof(mi)};
        UINT           dpi = 96, dpi_y = 96;
        if (!GetMonitorInfoW(mon, &mi)) return std::nullopt;
        GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpi, &dpi_y);
        return Where{CoversMonitor(game_, mi.rcMonitor) ? mi.rcMonitor : mi.rcWork, static_cast<float>(dpi) / 96.0f};
    }

    bool Show(Live& l, const StackWindow& w) {
        std::vector<int64_t> look  = board_.Look(w);
        const bool           moved = !EqualRect(&l.bounds, &w.bounds);
        if (l.hwnd && !moved && look == l.look) return true;
        const int  width = w.bounds.right - w.bounds.left, height = w.bounds.bottom - w.bounds.top;
        const bool first = !l.hwnd;
        const bool resized = width != l.bounds.right - l.bounds.left || height != l.bounds.bottom - l.bounds.top;
        if (first) {
            l.hwnd = CreatePopupWindow(kPanelWindowClass, L"" OMBRA_PRODUCT_NAME " Panel", DefWindowProcW, w.bounds, w.in_clips, nullptr);
            if (!l.hwnd || !l.surface.Create(gfx_, l.hwnd, width, height)) return false;
        } else if (resized && !l.surface.Resize(gfx_, width, height)) {
            return false;
        }
        if (!first && moved)
            SetWindowPos(l.hwnd, HWND_TOPMOST, w.bounds.left, w.bounds.top, width, height, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (first || resized || look != l.look) {
            gfx_.dc->SetTarget(l.surface.bitmap.Get());
            gfx_.dc->SetTextRenderingParams(theme_.TextRendering());
            gfx_.dc->BeginDraw();
            gfx_.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
            board_.Draw(gfx_.dc.Get(), theme_, where_->scale, w);
            HRESULT hr = gfx_.dc->EndDraw();
            if (SUCCEEDED(hr)) hr = l.surface.swapchain->Present(0, 0);
            if (FAILED(hr)) {
                ombra::Log::Warn("panels: drawing failed (0x%08X)", hr);
                return false;
            }
        }
        if (first) {
            if (FAILED(gfx_.dcomp->Commit())) return false;
            ShowWindow(l.hwnd, SW_SHOWNOACTIVATE);
        }
        l.bounds = w.bounds;
        l.look   = std::move(look);
        return true;
    }

    PopupGraphics        gfx_;
    Theme                theme_;
    PanelBoard           board_;
    std::vector<Live>    live_;
    uint32_t             pid_  = 0;
    HWND                 game_ = nullptr;
    std::optional<Where> where_;
    bool                 placed_ = false;  // the board's windows are of where_ and the last feed
};

int Pump(FeedReader& reader) {
    PanelWindows windows;
    if (!windows.Init()) return 1;
    for (;;) {
        const DWORD woke = MsgWaitForMultipleObjects(1, &reader.news, FALSE, kFollowMs, QS_ALLINPUT);
        if (woke == WAIT_FAILED) return 1;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            DispatchMessageW(&msg);
        }
        if (woke == WAIT_OBJECT_0 + 1) continue;
        std::string line;
        {
            std::lock_guard<std::mutex> lock(reader.mutex);
            if (reader.ended) return 0;
            if (std::exchange(reader.fresh, false)) line.swap(reader.line);
        }
        if (!line.empty()) {
            const std::optional<ombra::PanelFeed> feed = ombra::ReadPanelFeed(line);
            if (!feed) {
                ombra::Log::Error("panels: the engine sent a line that can't be read");
                return 1;
            }
            windows.Set(*feed);
        }
        if (!windows.Update()) return 1;
    }
}

}  // namespace

int RunPanels(HANDLE feed) {
    // The thread may still wait on the pipe when this returns; the process's end is its end.
    auto* reader = new FeedReader;
    reader->feed = feed;
    std::thread([reader] { reader->Run(); }).detach();
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);  // the pictures' decoder
    const int     rc  = Pump(*reader);
    if (SUCCEEDED(com)) CoUninitialize();
    return rc;
}

}  // namespace ombra_ui
