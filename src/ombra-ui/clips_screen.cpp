#include "ombra-ui/clips_screen.h"

#include "ombra-ui/marker_icon.h"
#include "ombra-ui/ui/draw_probe.h"
#include "ombra-ui/ui/motion.h"
#include "ombra-ui/ui/paint.h"
#include "ombra/brand.h"
#include "ombra/clip_file.h"
#include "ombra/clip_ops.h"
#include "ombra/i18n.h"
#include "ombra/last_resort.h"
#include "ombra/log.h"
#include "ombra/paths.h"
#include "ombra/screenshot.h"  // poster read/write/scale (linked into onset-ui and ombra-tests)
#include "ombra/util.h"

#include <mfapi.h>
#include <mfreadwrite.h>  // IMFSourceReader (DecodeFirstFrameBgra)
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cmath>
#include <cstring>   // std::memcpy (DecodeFirstFrameBgra)
#include <cwctype>
#include <filesystem>

namespace ombra_ui {

using ombra::Tr;
using ombra::TrF;

namespace {

ComPtr<ID2D1SolidColorBrush> Solid(ID2D1DeviceContext* dc, const D2D1_COLOR_F& c) {
    ComPtr<ID2D1SolidColorBrush> b;
    dc->CreateSolidColorBrush(c, &b);
    return b;
}

void Text(ID2D1DeviceContext* dc, const std::wstring& s, IDWriteTextFormat* fmt, const D2D1_RECT_F& r,
          const D2D1_COLOR_F& c) {
    if (!fmt || s.empty()) return;
    DrawString(dc, s.c_str(), static_cast<UINT32>(s.size()), fmt, r, Solid(dc, c).Get());
}

std::wstring FormatDuration(double seconds) {
    const long total = static_cast<long>(std::floor((std::max)(0.0, seconds)));
    wchar_t buf[32];
    if (total >= 3600) swprintf_s(buf, L"%ld:%02ld:%02ld", total / 3600, (total / 60) % 60, total % 60);
    else swprintf_s(buf, L"%ld:%02ld", total / 60, total % 60);
    return buf;
}

// "0:07.40": to the hundredth, so a frame step visibly moves it.
std::wstring FormatPrecise(double seconds) {
    const double t = (std::max)(0.0, seconds);
    const long cs = static_cast<long>(std::floor(t * 100.0 + 1e-6));
    wchar_t buf[16];
    swprintf_s(buf, L".%02ld", cs % 100);
    return FormatDuration(t) + buf;
}

std::wstring FormatBytes(uint64_t bytes) {
    if (bytes >= (uint64_t{1} << 30))
        return TrF(L"{0} GB", {ombra::FormatDecimal(double(bytes) / double(uint64_t{1} << 30), 1)});
    return TrF(L"{0} MB", {ombra::FormatDecimal((std::max)(1.0, double(bytes) / double(1 << 20)), 0)});
}

// Whether a file name still holds the date and time a save put in it ("YYYY-MM-DD HH-MM-SS", or
// with `_` between them: every output.filename choice); one without it was renamed by the user.
bool HasSaveDate(const std::wstring& stem) {
    const auto digits = [&](size_t at, size_t n) {
        for (size_t k = at; k < at + n; ++k)
            if (!std::iswdigit(stem[k])) return false;
        return true;
    };
    for (size_t i = 0; i + 19 <= stem.size(); ++i)
        if (digits(i, 4) && stem[i + 4] == L'-' && digits(i + 5, 2) && stem[i + 7] == L'-' && digits(i + 8, 2) &&
            (stem[i + 10] == L' ' || stem[i + 10] == L'_') && digits(i + 11, 2) && stem[i + 13] == L'-' &&
            digits(i + 14, 2) && stem[i + 16] == L'-' && digits(i + 17, 2))
            return true;
    return false;
}

// The per-game folder a save went into, else the file name up to its date ("Desktop 2026-10-15
// 17-49-42" -> "Desktop"). A renamed clip at the top keeps no game: one chip per name would fill
// the filter row.
std::wstring GameOf(const std::filesystem::path& file, const std::filesystem::path& root) {
    std::error_code ec;
    const auto rel = std::filesystem::relative(file.parent_path(), root, ec);
    if (!ec && !rel.empty() && rel != L".") return rel.begin()->wstring();
    std::wstring stem = file.stem().wstring();
    if (!HasSaveDate(stem)) return std::wstring(Tr(L"Clips"));
    for (size_t i = 0; i + 1 < stem.size(); ++i) {
        if (stem[i] == L' ' && std::iswdigit(stem[i + 1])) {
            stem.resize(i);
            break;
        }
    }
    return stem.empty() ? std::wstring(Tr(L"Library")) : stem;
}

// A tile's title: the name the user gave it, else its game. The game then leads the caption
// unless it's only the "Clips" group.
std::wstring TitleOf(const ClipEntry& clip) {
    std::wstring stem = std::filesystem::path(clip.path).stem().wstring();
    return HasSaveDate(stem) ? clip.game : stem;
}
std::wstring CaptionOf(const ClipEntry& clip, const std::wstring& tail) {
    if (TitleOf(clip) == clip.game || clip.game == Tr(L"Clips")) return tail;
    return clip.game + L"  ·  " + tail;
}

// Explorer's own thumbnail (its cache answers in a few ms per clip, measured 2026-10-19), as
// top-down BGRA.
bool ShellThumbnail(const std::wstring& path, UINT px_w, UINT px_h, std::vector<uint8_t>& bgra, UINT& w, UINT& h) {
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory)))) return false;
    HBITMAP bmp = nullptr;
    if (FAILED(factory->GetImage(SIZE{static_cast<LONG>(px_w), static_cast<LONG>(px_h)},
                                 SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &bmp)) || !bmp) {
        return false;
    }
    BITMAP bm{};
    GetObjectW(bmp, sizeof(bm), &bm);
    bool ok = false;
    if (bm.bmWidth > 0 && bm.bmHeight > 0) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = bm.bmWidth;
        bi.bmiHeader.biHeight = -bm.bmHeight;  // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        bgra.resize(size_t(bm.bmWidth) * bm.bmHeight * 4);
        HDC dc = GetDC(nullptr);
        ok = GetDIBits(dc, bmp, 0, bm.bmHeight, bgra.data(), &bi, DIB_RGB_COLORS) == bm.bmHeight;
        ReleaseDC(nullptr, dc);
        w = static_cast<UINT>(bm.bmWidth);
        h = static_cast<UINT>(bm.bmHeight);
    }
    DeleteObject(bmp);
    return ok;
}

// First-frame decode through Media Foundation for clips the shell has no thumbnail for
// (LoadDetails' last resort before the placeholder): the source reader asks for RGB32, so the
// decoder (DXVA or software, whichever Windows registered for the codec) hands back a plain
// frame to copy out. Scaled to poster width (480) on success. False where Windows has no
// decoder for the clip's codec at all -- no AV1/HEVC Video Extension -- which is also where
// the in-app player refuses the clip with its Store prompt. Runs on LoadDetails' worker
// thread (COM MTA from its ComInit); MFStartup/MFShutdown here are refcounted process-wide.
bool DecodeFirstFrameBgra(const std::wstring& path, std::vector<uint8_t>& bgra, UINT& w, UINT& h) {
    if (FAILED(MFStartup(MF_VERSION))) return false;
    struct MfGuard {
        ~MfGuard() { MFShutdown(); }
    } mf_guard;
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader))) return false;
    const DWORD kVideo = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    if (FAILED(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE)) ||
        FAILED(reader->SetStreamSelection(kVideo, TRUE)))
        return false;
    ComPtr<IMFMediaType> type;
    if (FAILED(MFCreateMediaType(&type))) return false;
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (FAILED(reader->SetCurrentMediaType(kVideo, nullptr, type.Get()))) return false;
    ComPtr<IMFMediaType> actual;
    if (FAILED(reader->GetCurrentMediaType(kVideo, &actual))) return false;
    UINT64 frame_size = 0;
    if (FAILED(actual->GetUINT64(MF_MT_FRAME_SIZE, &frame_size))) return false;
    const uint32_t width  = static_cast<uint32_t>(frame_size >> 32);
    const uint32_t height = static_cast<uint32_t>(frame_size & 0xFFFFFFFFu);
    if (width == 0 || height == 0) return false;
    UINT32 stride_attr = 0;
    actual->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride_attr);
    const uint32_t stride = stride_attr != 0 ? static_cast<uint32_t>(std::abs(static_cast<int32_t>(stride_attr)))
                                             : width * 4;
    if (stride < width * 4) return false;
    // A clip starts on a keyframe, so the first delivered sample is a full frame; the bounded
    // loop only skips reader housekeeping flags (a type change the reader announces once).
    for (int attempt = 0; attempt < 600; ++attempt) {
        DWORD    flags = 0;
        LONGLONG stamp = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(kVideo, 0, nullptr, &flags, &stamp, &sample))) return false;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return false;
        if (!sample) continue;
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
        BYTE* data = nullptr;
        DWORD  length = 0;
        HRESULT hr = buffer->Lock(&data, nullptr, &length);
        if (FAILED(hr) || !data) return false;
        std::vector<uint8_t> full(static_cast<size_t>(stride) * height);
        bool copied = length >= stride * (height - 1) + width * 4;
        if (copied)
            for (uint32_t y = 0; y < height; ++y)
                std::memcpy(full.data() + static_cast<size_t>(y) * stride, data + static_cast<size_t>(y) * stride,
                            width * 4);
        buffer->Unlock();
        if (!copied) return false;
        uint32_t out_w = 0, out_h = 0;
        std::vector<uint8_t> scaled;
        if (!ombra::ScaleBgraDownToWidth(width, height, stride, full, 480, out_w, out_h, scaled))
            return false;
        bgra = std::move(scaled);
        w = out_w;
        h = out_h;
        return true;
    }
    return false;
}

// A new file beside the original, never over it: "<name> (trim).mp4", "<name> (edit 2).mp4".
std::wstring EditedPath(const std::wstring& src, const std::wstring& word) {
    const std::filesystem::path p(src);
    for (int n = 1; n < 1000; ++n) {
        const std::wstring suffix = n == 1 ? L" (" + word + L")" : L" (" + word + L" " + std::to_wstring(n) + L")";
        const auto candidate = p.parent_path() / (p.stem().wstring() + suffix + p.extension().wstring());
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate.wstring();
    }
    return {};
}

// Annotation colours (the options popup's grid, 2 rows of 3 like the reference: black, cyan,
// red / green, yellow, white; index 2 is the default pen).
constexpr D2D1_COLOR_F kAnnotColors[] = {
    {0.08f, 0.08f, 0.08f, 1.0f},  // black
    {0.00f, 0.80f, 0.90f, 1.0f},  // cyan
    {0.92f, 0.15f, 0.15f, 1.0f},  // red
    {0.15f, 0.75f, 0.25f, 1.0f},  // green
    {1.00f, 0.85f, 0.10f, 1.0f},  // yellow
    {1.00f, 1.00f, 1.00f, 1.0f},  // white
};
constexpr size_t kAnnotColorCount = std::size(kAnnotColors);

// Per-tool Size slider ranges in DIP (Rect, Ellipse, Arrow, Pen, Highlight, Text).
struct AnnotToolRange {
    float lo, hi;
};
constexpr AnnotToolRange kAnnotToolRanges[] = {{1.0f, 10.0f}, {1.0f, 10.0f}, {1.0f, 10.0f},
                                               {1.0f, 14.0f}, {6.0f, 40.0f}, {12.0f, 48.0f}};


constexpr float kTileMinWidthDip = 250.0f;  // the grid's column count, not a size token

// Heights in DIPs, from the theme so density reaches them.
float TitleBlockDip(const Sizes& z) { return LineHeight(TypeRole::Label) + LineHeight(TypeRole::Caption) + z.space_sm(); }
float HeaderDip(const Sizes& z) {
    return (std::max)(LineHeight(TypeRole::Title) + LineHeight(TypeRole::Caption), z.control()) + z.space_md();
}
float TileMetaDip(const Sizes& z) { return z.space_sm() + LineHeight(TypeRole::Label) + LineHeight(TypeRole::Caption) + z.space_sm(); }
float TimelineDip(const Sizes& z) { return z.control(); }

// Which marker of a crowded spot is drawn: important first, then an app's, then Onset's own.
int MarkerRank(const ombra::FileMarker& m) { return m.important ? 2 : ombra::IsOmbraMarkerType(m.type) ? 0 : 1; }
float ControlsDip(const Sizes& z) { return z.control() + z.space_sm(); }
float StatusDip(const Sizes& z) { return LineHeight(TypeRole::Caption) + z.space_xs(); }
float PlayerBelowDip(const Sizes& z) { return TimelineDip(z) + ControlsDip(z) + StatusDip(z) + z.space_sm(); }

const Theme& DefaultTheme() {
    static const Theme t;
    return t;
}

}  // namespace

// Space, the arrows (5 s, as YouTube and Medal), I/O and comma/period for frames (YouTube,
// LosslessCut).
const ClipShortcut kClipShortcuts[] = {
    {VK_SPACE,      L"Space",  ClipAction::PlayPause, L"Play / pause"},
    {VK_LEFT,       L"\u2190", ClipAction::Back5,     L"Back 5 s"},
    {VK_RIGHT,      L"\u2192", ClipAction::Forward5,  L"Forward 5 s"},
    {VK_OEM_COMMA,  L",",      ClipAction::PrevFrame, L"Previous frame"},
    {VK_OEM_PERIOD, L".",      ClipAction::NextFrame, L"Next frame"},
    // Up/down: free here and the same key on every layout (DaVinci Resolve: Shift+Up/Down).
    {VK_UP,         L"\u2191", ClipAction::PrevMarker, L"Previous marker"},
    {VK_DOWN,       L"\u2193", ClipAction::NextMarker, L"Next marker"},
    {'Q',           L"Q",      ClipAction::StartHere, L"Start here"},
    {'W',           L"W",      ClipAction::EndHere,   L"End here"},
    {'Z',           L"Ctrl+Z", ClipAction::UndoTrim,  L"Undo trim", true},
    {VK_ESCAPE,     L"Esc",    ClipAction::Close,     L"Back to library"},
};
const size_t kClipShortcutCount = sizeof(kClipShortcuts) / sizeof(kClipShortcuts[0]);

// speed_select_'s options, in order.
static constexpr double kPreviewRates[] = {0.5, 1.0, 1.5, 2.0};

struct ClipsScreen::Hit {
    enum Kind { None, Tile, Timeline, InHandle, OutHandle, Marker, Video } kind = None;
    int index = -1;
};

ClipsScreen::ClipsScreen(ScreenHost* host) : host_(host) {
    open_folder_btn_.label = Tr(L"Open folder");
    open_folder_btn_.icon = IconType::Folder;
    open_folder_btn_.on_click = [this] {
        if (root_.empty()) return;
        CreateDirectoryW(root_.c_str(), nullptr);
        if (!NativeWindowBlocked(L"Explorer at " + root_))
            ShellExecuteW(nullptr, L"open", root_.c_str(), nullptr, nullptr, SW_SHOWDEFAULT);
        if (host_) host_->CloseOverlay();
    };
    for (IconButtonControl* b : {&close_btn_, &play_btn_}) b->glyph = IconButtonControl::Glyph::Icon;
    close_btn_.icon = IconType::Close;
    close_btn_.tooltip = Tr(L"Back to library");
    close_btn_.on_click = [this] { CloseClip(); };
    play_btn_.icon = IconType::Play;
    play_btn_.on_click = [this] { TogglePlay(); };
    // Screenshot annotation toolbar (the image view's markup row; Layout places the buttons).
    {
        struct ToolDef {
            AnnotTool tool;
            IconType icon;
            const wchar_t* tip;
        };
        const ToolDef defs[] = {
            {AnnotTool::Rect, IconType::Square, L"Rectangle"},
            {AnnotTool::Ellipse, IconType::CircleShape, L"Ellipse"},
            {AnnotTool::Arrow, IconType::ArrowUpRight, L"Arrow"},
            {AnnotTool::Pen, IconType::Pencil, L"Pen"},
            {AnnotTool::Highlight, IconType::Highlighter, L"Highlighter"},
            {AnnotTool::Text, IconType::Type, L"Text"},
        };
        for (size_t ti = 0; ti < std::size(defs); ++ti) {
            const ToolDef& def = defs[ti];
            auto b = std::make_unique<IconButtonControl>();
            b->glyph = IconButtonControl::Glyph::Icon;
            b->icon = def.icon;
            b->icon_size = 20.0f;  // the theme's 14 DIP glyphs were specks in a 32 DIP button
            b->tooltip = Tr(def.tip);
            b->on_click = [this, tool = def.tool] {
                tool_ = (tool_ == tool ? AnnotTool::None : tool);
                if (host_) host_->RequestRepaint();
            };
            tool_btns_.push_back(std::move(b));
        }
        annot_undo_btn_.glyph = IconButtonControl::Glyph::Icon;
        annot_undo_btn_.icon = IconType::Undo2;
        annot_undo_btn_.icon_size = 20.0f;
        annot_undo_btn_.tooltip = Tr(L"Undo");
        annot_undo_btn_.on_click = [this] { UndoAnnotation(); };
        annot_save_btn_.glyph = IconButtonControl::Glyph::Icon;
        annot_save_btn_.icon = IconType::Save;
        annot_save_btn_.icon_size = 20.0f;
        annot_save_btn_.tooltip = Tr(L"Save annotated copy");
        annot_save_btn_.on_click = [this] {
            if (selected_ >= 0 && clips_[selected_].image)
                SaveAnnotatedImage();
            else
                SaveAnnotatedFrame();  // video: current frame + its marks, as a PNG copy
        };
        // Zoom cluster (right of the toolbar, before undo/save): out, percentage, in, fit.
        annot_zoom_out_btn_.glyph = IconButtonControl::Glyph::Icon;
        annot_zoom_out_btn_.icon = IconType::Minus;
        annot_zoom_out_btn_.icon_size = 20.0f;
        annot_zoom_out_btn_.tooltip = Tr(L"Zoom out");
        annot_zoom_out_btn_.on_click = [this] {
            SetAnnotZoom(annot_zoom_ / 1.25f,
                         D2D1::Point2F((video_rect_.left + video_rect_.right) * 0.5f,
                                       (video_rect_.top + video_rect_.bottom) * 0.5f));
        };
        annot_zoom_in_btn_.glyph = IconButtonControl::Glyph::Icon;
        annot_zoom_in_btn_.icon = IconType::Plus;
        annot_zoom_in_btn_.icon_size = 20.0f;
        annot_zoom_in_btn_.tooltip = Tr(L"Zoom in");
        annot_zoom_in_btn_.on_click = [this] {
            SetAnnotZoom(annot_zoom_ * 1.25f,
                         D2D1::Point2F((video_rect_.left + video_rect_.right) * 0.5f,
                                       (video_rect_.top + video_rect_.bottom) * 0.5f));
        };
        annot_zoom_fit_btn_.glyph = IconButtonControl::Glyph::Icon;
        annot_zoom_fit_btn_.icon = IconType::Frame;
        annot_zoom_fit_btn_.icon_size = 20.0f;
        annot_zoom_fit_btn_.tooltip = Tr(L"Fit image");
        annot_zoom_fit_btn_.on_click = [this] {
            annot_zoom_ = 1.0f;
            annot_pan_ = {};
            if (host_) host_->RequestRepaint();
        };
    }
    volume_.on_mute = [this] {
        if (!player_) return;
        player_->SetMuted(!player_->Muted());
        if (host_) host_->RequestRepaint();
    };
    save_split_.label = Tr(L"Save trimmed");
    save_split_.icon = IconType::Scissors;
    save_split_.on_click = [this] { SaveTrimmed(SaveMode::Copy); };
    save_split_.on_menu = [this] {
        if (!host_) return;
        save_split_.open = true;
        // A pick runs that action once; the main area stays Save trimmed.
        host_->ShowDropdown(save_split_.bounds, {save_split_.label, Tr(L"Replace original")}, 0,
                            [this](int i) {
                                if (i == 0) SaveTrimmed(SaveMode::Copy);
                                else ReplaceOriginal();
                            },
                            [this] {
                                save_split_.open = false;
                                if (host_) host_->RequestRepaint();
                            });
    };
    sort_select_.options = {Tr(L"Newest"), Tr(L"Oldest"), Tr(L"Largest"), Tr(L"Longest"), Tr(L"Game")};
    sort_select_.width_dip = 130.0f;
    sort_select_.on_change = [this](int i) {
        sort_select_.selected = i;
        sort_ = static_cast<Sort>(i);
        scroll_y_ = 0.0f;
        if (host_) host_->RequestRepaint();
    };
    speed_select_.options = {L"0.5×", L"1×", L"1.5×", L"2×"};
    speed_select_.width_dip = 64.0f;
    speed_select_.fit_options = true;
    speed_select_.selected = 1;
    speed_select_.on_change = [this](int i) {
        speed_select_.selected = i;
        if (player_) player_->SetRate(kPreviewRates[i]);
        if (host_) host_->RequestRepaint();
    };
    for (SelectControl* sel : {&sort_select_, &speed_select_}) {
        sel->on_open = [this](SelectControl& s) {
            if (!host_) {
                s.open = false;
                return;
            }
            host_->ShowDropdown(s.bounds, s.options, s.selected, s.on_change, [this, &s] {
                s.open = false;
                if (host_) host_->RequestRepaint();
            });
        };
    }
    cancel_export_btn_.label = Tr(L"Cancel");
    cancel_export_btn_.visible = false;
    cancel_export_btn_.on_click = [this] { CancelExport(); };
    copy_btn_.label = Tr(L"Copy");
    copy_btn_.icon = IconType::Copy;
    copy_btn_.on_click = [this] {
        if (selected_ < 0) return;
        // The range just saved needn't be written again.
        const bool edited = Trimmed() || TracksOff();
        if (edited && last_trim_.src == clips_[selected_].path && last_trim_.in == trim_in_ && last_trim_.out == trim_out_ &&
            last_trim_.tracks == track_on_ && GetFileAttributesW(last_trim_.dst.c_str()) != INVALID_FILE_ATTRIBUTES)
            CopyToClipboard(last_trim_.dst);
        else if (edited) SaveTrimmed(SaveMode::CopyThenClipboard);
        else CopyToClipboard(clips_[selected_].path);
    };
    show_btn_.label = Tr(L"Show in folder");
    show_btn_.icon = IconType::Folder;
    show_btn_.on_click = [this] { if (selected_ >= 0) ShowInFolder(clips_[selected_].path); };
    delete_btn_.tooltip = Tr(L"Delete clip");
    delete_btn_.icon = IconType::Trash;
    delete_btn_.kind = ButtonControl::Kind::Danger;
    delete_btn_.on_click = [this] { if (selected_ >= 0) DeleteClip(clips_[selected_].path); };
    filter_chips_.on_change = [this](int i) {
        filter_ = i - 1;
        scroll_y_ = 0.0f;
        if (host_) host_->RequestRepaint();
    };
    volume_.on_change = [this](double v) {
        if (!player_) return;
        player_->SetVolume(v);
        if (player_->Muted()) player_->SetMuted(false);
        if (host_) host_->RequestRepaint();
    };
    store_btn_.label = Tr(L"Get the AV1 Video Extension");  // OpenClip relabels it for HEVC
    store_btn_.kind = ButtonControl::Kind::Primary;
    store_btn_.on_click = [this] {
        const bool hevc = needs_extension_ == ombra::VideoCodec::HEVC;
        const wchar_t* url = hevc ? L"ms-windows-store://pdp/?ProductId=9NMZLZ57R3T7"
                                  : L"ms-windows-store://pdp/?ProductId=9MVZQVXJBQ9V";
        if (!NativeWindowBlocked(hevc ? L"Microsoft Store (HEVC Video Extensions)"
                                      : L"Microsoft Store (AV1 Video Extension)"))
            ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
        if (host_) host_->CloseOverlay();
    };
}

ClipsScreen::~ClipsScreen() = default;

const std::vector<ClipsScreen::KeyRow>& ClipsScreen::KeyRows() {
    auto key = [](ClipAction a) {
        for (size_t i = 0; i < kClipShortcutCount; ++i)
            if (kClipShortcuts[i].action == a) return std::wstring(kClipShortcuts[i].key);
        return std::wstring();
    };
    // Playback + trim, then the markup rows (minus their duplicate Close): one card teaches
    // the whole player, drawing included.
    static const std::vector<KeyRow> rows = [&key] {
        std::vector<KeyRow> merged = {
            {{key(ClipAction::PlayPause)}, Tr(L"Play / pause"), ClipAction::PlayPause, true, Tr(L"Playback")},
            {{key(ClipAction::Back5), key(ClipAction::Forward5)}, Tr(L"Skip 5 s"), ClipAction::Forward5, false, L""},
            {{key(ClipAction::PrevFrame), key(ClipAction::NextFrame)}, Tr(L"Step a frame"), ClipAction::NextFrame, false, L""},
            {{key(ClipAction::PrevMarker), key(ClipAction::NextMarker)}, Tr(L"Jump to a marker"), ClipAction::NextMarker, false, L""},
            {{key(ClipAction::StartHere)}, Tr(L"Start here"), ClipAction::StartHere, true, Tr(L"Trim")},
            {{key(ClipAction::EndHere)}, Tr(L"End here"), ClipAction::EndHere, false, L""},
            {{key(ClipAction::UndoTrim)}, Tr(L"Undo trim"), ClipAction::UndoTrim, false, L""},
        };
        const auto& annot = AnnotKeyRows();
        merged.insert(merged.end(), annot.begin(), annot.end() - 1);  // drop the duplicate Close row
        merged.push_back({{key(ClipAction::Close)}, Tr(L"Back to library"), ClipAction::Close, true, L""});
        return merged;
    }();
    return rows;
}

const std::vector<ClipsScreen::KeyRow>& ClipsScreen::AnnotKeyRows() {
    static const std::vector<KeyRow> rows = {
        {{L"R"}, Tr(L"Rectangle"), ClipAction::AnnotRect, true, Tr(L"Tools")},
        {{L"E"}, Tr(L"Ellipse"), ClipAction::AnnotEllipse, false, L""},
        {{L"A"}, Tr(L"Arrow"), ClipAction::AnnotArrow, false, L""},
        {{L"P"}, Tr(L"Pen"), ClipAction::AnnotPen, false, L""},
        {{L"H"}, Tr(L"Highlighter"), ClipAction::AnnotHighlight, false, L""},
        {{L"T"}, Tr(L"Text"), ClipAction::AnnotText, false, L""},
        {{L"Ctrl+Z"}, Tr(L"Undo"), ClipAction::AnnotUndo, true, Tr(L"Edit")},
        {{L"Del"}, Tr(L"Delete selected"), ClipAction::AnnotDelete, false, L""},
        {{L"Ctrl+S"}, Tr(L"Save annotated copy"), ClipAction::AnnotSave, false, L""},
        {{L"+"}, Tr(L"Zoom in"), ClipAction::ZoomIn, true, Tr(L"View")},
        {{L"–"}, Tr(L"Zoom out"), ClipAction::ZoomOut, false, L""},
        {{L"Ctrl+wheel"}, Tr(L"Zoom at pointer"), ClipAction::ZoomIn, false, L""},
        {{L"Alt+drag"}, Tr(L"Pan zoomed picture"), ClipAction::AnnotFit, false, L""},
        {{L"F"}, Tr(L"Fit image"), ClipAction::AnnotFit, false, L""},
        {{L"Esc"}, Tr(L"Back to library"), ClipAction::Close, true, L""},
    };
    return rows;
}

const std::vector<ClipsScreen::KeyRow>& ClipsScreen::GridKeyRows() {
    static const std::vector<KeyRow> rows = {
        {{L"Ctrl+A"}, Tr(L"Select all"), ClipAction::GridSelectAll, true, Tr(L"Library")},
        {{L"Ctrl+click"}, Tr(L"Toggle selection"), ClipAction::GridSelectAll, false, L""},
        {{L"Del"}, Tr(L"Delete selected"), ClipAction::GridDelete, false, L""},
        {{L"Esc"}, Tr(L"Back to library"), ClipAction::Close, true, L""},
    };
    return rows;
}

// One flow measures and draws, as MemoryCard's.
float ClipsScreen::KeysCardFlow(ID2D1DeviceContext* dc, const Theme& t, float s, bool draw) {
    const paint::Paint p{dc, t, s};
    const ColorRoles& c = t.color;
    const Sizes& z = t.size;
    const float pad = z.card_padding() * s;
    const float x0 = keys_card_.left + pad, x1 = keys_card_.right - pad;
    const float label = LineHeight(TypeRole::Label) * s, cap = LineHeight(TypeRole::Caption) * s;
    const float row_h = z.control_sm() * s;
    const float key_h = row_h - z.space_xs() * s;
    float y = keys_card_.top + pad;
    if (draw) p.Text(Tr(L"Shortcuts"), TypeRole::Label, D2D1::RectF(x0, y, x1, y + label), c.text);
    y += label;
    if (draw) p.Text(Tr(L"Click or press"), TypeRole::Caption,
                     D2D1::RectF(x0, y, x1, y + cap), c.text3);
    y += cap + z.space_sm() * s;
    key_row_rects_.clear();
    const auto& rows = ActiveKeyRows();
    for (size_t i = 0; i < rows.size(); ++i) {
        const KeyRow& r = rows[i];
        if (r.group_start && i > 0) {
            y += z.space_sm() * s;
            if (draw) p.Fill(D2D1::RectF(x0, y, x1, y + 1 * s), 0, c.line);
            y += 1 * s + z.space_sm() * s;
        }
        if (r.group_start && !r.group.empty()) {
            if (draw) p.Text(r.group, TypeRole::Caption, D2D1::RectF(x0, y, x1, y + cap), c.text3);
            y += cap + z.space_xxs() * s;
        }
        const D2D1_RECT_F row = D2D1::RectF(x0 - z.space_sm() * s, y, x1 + z.space_sm() * s, y + row_h);
        key_row_rects_.push_back(row);
        if (draw) {
            if (key_hover_ == static_cast<int>(i)) p.Fill(row, z.radius_control() * s, c.HoverLayer());
            const float kw = p.Keys(r.keys, 0, 0, key_h, false, true);
            p.Keys(r.keys, x1 - kw, (row.top + row.bottom) * 0.5f, key_h, true, true);
            p.Text(r.label, TypeRole::Body, D2D1::RectF(x0, row.top, x1 - kw - z.space_sm() * s, row.bottom), c.text,
                   {TextAlign::Leading, true, true});
        }
        y += row_h;
    }
    return y + pad;
}

std::vector<Control*> ClipsScreen::Buttons() {
    if (selected_ < 0) {
        std::vector<Control*> out{&open_folder_btn_, &sort_select_, &filter_chips_};
        for (const auto& b : run_cancel_btns_) out.push_back(b.get());
        return out;
    }
    std::vector<Control*> out{&close_btn_, &play_btn_, &volume_, &speed_select_, &save_split_, &copy_btn_, &show_btn_,
                              &delete_btn_, &store_btn_, &cancel_export_btn_};
    for (const auto& c : track_chips_) out.push_back(c.get());
    if (clips_[selected_].image || player_) {
        for (const auto& b : tool_btns_) out.push_back(b.get());
        out.push_back(&annot_undo_btn_);
        out.push_back(&annot_save_btn_);
        out.push_back(&annot_zoom_out_btn_);
        out.push_back(&annot_zoom_in_btn_);
        out.push_back(&annot_zoom_fit_btn_);
    }
    return out;
}

// ---- list ----------------------------------------------------------------------------------

void ClipsScreen::Open(const std::wstring& root) {
    const ombra::InstancePaths& inst = ombra::Instance();
    root_ = inst.isolated ? inst.data_dir + L"\\clips" : root;
    selected_ = -1;
    scroll_y_ = 0.0f;
    grid_selected_paths_.clear();
    marquee_drag_ = false;
    ApplyRuns({}, std::nullopt);  // nothing from an earlier visit; the answer below fills it
    runs_ended_.reset();
    runs_missed_ = 0;
    LoadList();
    RequestRuns();
    RequestAddonActions();
}

// ---- add-on runs ---------------------------------------------------------------------------

std::wstring ClipsScreen::ClipsFolderSig() const {
    // Directory mtimes + per-folder file counts: a replay save or a screenshot landing in the
    // folder (or a game subfolder) changes one of these within the second; a file merely
    // growing does not, so a save in flight reloads once, not per poll.
    std::wstring sig;
    std::vector<std::wstring> roots{root_};
    const std::wstring fallback = ombra::FallbackClipsDir();
    if (!fallback.empty() && _wcsicmp(fallback.c_str(), root_.c_str()) != 0) roots.push_back(fallback);
    const auto time_of = [](const FILETIME& ft) {
        return (static_cast<int64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    };
    const auto count_files = [](const std::wstring& pattern) {
        long n = 0;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoStandard, &fd, FindExSearchNameMatch, nullptr, 0);
        if (h == INVALID_HANDLE_VALUE) return n;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ++n;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        return n;
    };
    for (const std::wstring& root : roots) {
        sig += root;
        WIN32_FILE_ATTRIBUTE_DATA a{};
        sig += L'|' + std::to_wstring(GetFileAttributesExW(root.c_str(), GetFileExInfoStandard, &a)
                                          ? time_of(a.ftLastWriteTime)
                                          : int64_t{0});
        std::vector<std::wstring> parts;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW((root + L"\\*").c_str(), FindExInfoStandard, &fd, FindExSearchNameMatch, nullptr, 0);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                parts.push_back(std::wstring(fd.cFileName) + L':' +
                                std::to_wstring(time_of(fd.ftLastWriteTime)) + L':' +
                                std::to_wstring(count_files(root + L"\\" + fd.cFileName + L"\\*")));
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        sig += L':' + std::to_wstring(count_files(root + L"\\*"));
        std::sort(parts.begin(), parts.end());
        for (const std::wstring& p : parts) sig += L'|' + p;
        sig += L';';
    }
    return sig;
}

void ClipsScreen::OnStatusTick() {
    // The grid shows them; an open clip isn't one a run holds (OpenClip refuses those).
    if (selected_ < 0) RequestRuns();
    // A replay saved or a screenshot taken while this page sits open lands in the folder:
    // pick it up here within the second instead of making the user leave and re-enter.
    // (ApplyList follows an open clip by path, so this is safe with one open, too.)
    if (!root_.empty()) {
        std::wstring sig = ClipsFolderSig();
        if (sig != clips_sig_) {
            const bool baseline = clips_sig_.empty();
            clips_sig_ = std::move(sig);
            if (!baseline) LoadList();
        }
    }
    // The grid's status (a tile menu's Copy) ends here; the player's ends on its frame timer.
    if (selected_ < 0 && !status_.empty() && motion::NowMs() >= status_until_) {
        status_.clear();
        if (host_) host_->RequestRepaint();
    }
}

void ClipsScreen::RequestRuns() {
    if (runs_pending_ || !host_) return;
    runs_pending_ = true;
    ombra::JsonValue req = ombra::JsonValue::MakeObject();
    req.Set("type", ombra::JsonValue::MakeStr("addon_runs"));
    host_->RequestAsync(std::move(req), 1000, [this](std::optional<ombra::JsonValue> resp) {
        runs_pending_ = false;
        const ombra::JsonValue* arr = resp ? resp->Find("runs") : nullptr;
        if (!arr || arr->type != ombra::JsonValue::Type::Array) {
            // A missed answer keeps the tiles; an engine gone for good (closed, restarting) ran
            // its add-ons down with it, so a few in a row drop them.
            if (++runs_missed_ >= 3 && !runs_.empty()) {
                ApplyRuns({}, std::nullopt);
                if (host_) host_->RequestRepaint();
            }
            return;
        }
        runs_missed_ = 0;
        std::vector<ClipAddonRun> runs;
        for (const ombra::JsonValue& r : arr->arr) {
            const ombra::JsonValue* addon = r.Find("addon");
            const ombra::JsonValue* path  = r.Find("path");
            if (!addon || addon->type != ombra::JsonValue::Type::String || !path || path->type != ombra::JsonValue::Type::String)
                continue;
            ClipAddonRun run;
            run.addon = addon->str;
            run.path  = ombra::WideFromUtf8(path->str);
            if (const ombra::JsonValue* v = r.Find("name"); v && v->type == ombra::JsonValue::Type::String)
                run.name = ombra::WideFromUtf8(v->str);
            if (const ombra::JsonValue* v = r.Find("action"); v && v->type == ombra::JsonValue::Type::String)
                run.action = v->str;
            if (const ombra::JsonValue* v = r.Find("text"); v && v->type == ombra::JsonValue::Type::String)
                run.text = ombra::WideFromUtf8(v->str);
            if (const ombra::JsonValue* v = r.Find("fraction"); v && v->type == ombra::JsonValue::Type::Number)
                run.fraction = std::clamp(v->num, 0.0, 1.0);
            if (const ombra::JsonValue* v = r.Find("waiting"); v && v->type == ombra::JsonValue::Type::Number)
                run.more_wait = v->num > 0;
            runs.push_back(std::move(run));
        }
        std::optional<uint64_t> ended;
        if (const ombra::JsonValue* v = resp->Find("ended"); v && v->type == ombra::JsonValue::Type::Number)
            ended = static_cast<uint64_t>(v->num);
        ApplyRuns(std::move(runs), ended);
        if (host_) host_->RequestRepaint();
    });
}

void ClipsScreen::ApplyRuns(std::vector<ClipAddonRun> runs, std::optional<uint64_t> ended) {
    // A run ended since the last answer, however short: what it made is a new clip beside its
    // source. The first answer after entering only sets the mark (Open listed already).
    const bool relist = ended && runs_ended_ && *ended != *runs_ended_;
    if (ended) runs_ended_ = ended;
    runs_ = std::move(runs);
    std::erase_if(cancelling_, [&](const RunKey& k) {
        return std::none_of(runs_.begin(), runs_.end(), [&](const ClipAddonRun& r) { return KeyOf(r) == k; });
    });
    while (run_cancel_btns_.size() < runs_.size()) {
        auto b = std::make_unique<IconButtonControl>();
        b->glyph = IconButtonControl::Glyph::Icon;
        b->icon = IconType::Close;
        b->tooltip = Tr(L"Cancel");
        run_cancel_btns_.push_back(std::move(b));
    }
    run_cancel_btns_.resize(runs_.size());
    for (size_t i = 0; i < runs_.size(); ++i) {
        IconButtonControl& b = *run_cancel_btns_[i];
        b.visible = false;  // until Draw places it on a tile
        // Off while its cancel is on the way: an add-on can take a moment to go.
        b.enabled = !Cancelling(runs_[i]);
        b.on_click = [this, run = runs_[i]] { AskCancelRun(run); };
    }
    if (relist && !root_.empty()) LoadList();
    if (relist) RequestAddonActions();  // three crashes turn an add-on off
}

const ClipAddonRun* ClipsScreen::RunOn(const ClipEntry& clip) const {
    for (const ClipAddonRun& r : runs_)
        if (_wcsicmp(r.path.c_str(), clip.path.c_str()) == 0) return &r;
    return nullptr;
}

bool ClipsScreen::Cancelling(const ClipAddonRun& run) const {
    return std::find(cancelling_.begin(), cancelling_.end(), KeyOf(run)) != cancelling_.end();
}

void ClipsScreen::AskCancelRun(const ClipAddonRun& asked) {
    const ClipAddonRun run = asked;
    if (!host_ || Cancelling(run)) return;
    const std::wstring text = Tr(L"You can open the clip when it's done. Stopping it now throws away what it was making, not your clip.");
    std::wstring note;
    if (run.more_wait) note = Tr(L"It also skips the other saved clips waiting for it.");
    host_->ShowModal(TrF(L"{0} is working on this clip", {run.name}), text, false, [this, run] {
        // It may have finished while the question was open. If it went on to a clip that waited for
        // it, that one stops: the question said those are skipped.
        const auto it = std::find_if(runs_.begin(), runs_.end(), [&](const ClipAddonRun& r) {
            return r.addon == run.addon && (run.more_wait || r.path == run.path);
        });
        if (it == runs_.end()) return;
        const ClipAddonRun now = *it;
        run_cancel_btns_[static_cast<size_t>(it - runs_.begin())]->enabled = false;
        cancelling_.push_back(KeyOf(now));
        // A clip saved while the question was open waits unmentioned: it keeps its run, also when
        // the add-on has gone on to it since the last answer.
        CancelRun(now, !run.more_wait);
        host_->RequestRepaint();
    }, nullptr, ModalButtons{N_(L"Stop it"), N_(L"Let it finish")}, note);
}

void ClipsScreen::CancelRun(const ClipAddonRun& run, bool only_this) {
    if (!host_) return;
    ombra::JsonValue req = ombra::JsonValue::MakeObject();
    req.Set("type", ombra::JsonValue::MakeStr("addon_cancel"));
    req.Set("addon", ombra::JsonValue::MakeStr(run.addon));
    if (only_this) req.Set("path", ombra::JsonValue::MakeStr(ombra::NarrowUtf8(run.path)));
    host_->RequestAsync(std::move(req), 3000, [this, key = KeyOf(run)](std::optional<ombra::JsonValue> resp) {
        // Refused or unanswered: its ✕ comes back with the next answer that still lists the run.
        const ombra::JsonValue* ok = resp ? resp->Find("ok") : nullptr;
        if (!ok || ok->type != ombra::JsonValue::Type::Bool || !ok->b) std::erase(cancelling_, key);
        RequestRuns();
    });
}

void ClipsScreen::RequestAddonActions() {
    if (actions_pending_ || !host_) return;
    actions_pending_ = true;
    ombra::JsonValue req = ombra::JsonValue::MakeObject();
    req.Set("type", ombra::JsonValue::MakeStr("addon_clip_actions"));
    host_->RequestAsync(std::move(req), 3000, [this](std::optional<ombra::JsonValue> resp) {
        actions_pending_ = false;
        const ombra::JsonValue* arr = resp ? resp->Find("addons") : nullptr;
        if (!arr || arr->type != ombra::JsonValue::Type::Array) return;  // keeps what it had
        const auto str = [](const ombra::JsonValue& v, const char* key) -> const std::string* {
            const ombra::JsonValue* f = v.Find(key);
            return f && f->type == ombra::JsonValue::Type::String ? &f->str : nullptr;
        };
        std::vector<ClipAddonActions> list;
        std::vector<std::wstring>     load;  // pictures that are new or have changed
        for (const ombra::JsonValue& a : arr->arr) {
            const std::string*      id      = str(a, "addon");
            const std::string*      name    = str(a, "name");
            const ombra::JsonValue* actions = a.Find("actions");
            if (!id || !name || !actions || actions->type != ombra::JsonValue::Type::Array) continue;
            ClipAddonActions entry;
            entry.addon = *id;
            entry.name  = ombra::WideFromUtf8(*name);
            if (const std::string* state = str(a, "state")) entry.state = *state;
            for (const ombra::JsonValue& c : actions->arr) {
                const std::string* aid   = str(c, "id");
                const std::string* title = str(c, "title");
                if (aid && title) entry.actions.emplace_back(*aid, ombra::WideFromUtf8(*title));
            }
            if (entry.actions.empty()) continue;
            if (const std::string* icon = str(a, "icon"); icon && !icon->empty()) {
                entry.icon = ombra::WideFromUtf8(*icon);
                const ombra::JsonValue* t = a.Find("icon_time");
                const double time = t && t->type == ombra::JsonValue::Type::Number ? t->num : 0;
                AddonPicture& have = addon_pictures_[entry.icon];
                if (!have.image || have.time != time) load.push_back(entry.icon);
                have.time = time;
            }
            list.push_back(std::move(entry));
        }
        addon_actions_ = std::move(list);
        if (load.empty()) return;
        std::map<std::wstring, double> times;
        for (const std::wstring& path : load) times[path] = addon_pictures_[path].time;
        // 48 px: the menu's icon size up to 300%, scaled down as it is drawn.
        host_->RequestFileIconsAsync(std::move(load), 48, [this, times](std::vector<FileIcon> icons) {
            for (FileIcon& icon : icons) {
                const auto it = addon_pictures_.find(icon.path);
                const auto asked = times.find(icon.path);
                // Changed again since: the reply that said so asked for the new one.
                if (it == addon_pictures_.end() || asked == times.end() || it->second.time != asked->second) continue;
                it->second.image = std::make_shared<const FileIcon>(std::move(icon));
            }
        });
    });
}

void ClipsScreen::StartAddonAction(const std::string& addon, const std::string& action, const std::wstring& path) {
    if (!host_) return;
    starting_.push_back(addon);
    ombra::JsonValue req = ombra::JsonValue::MakeObject();
    req.Set("type", ombra::JsonValue::MakeStr("addon_run"));
    req.Set("addon", ombra::JsonValue::MakeStr(addon));
    req.Set("action", ombra::JsonValue::MakeStr(action));
    req.Set("path", ombra::JsonValue::MakeStr(ombra::NarrowUtf8(path)));
    // Starting hashes the add-on's entry and reads the clip: a slow drive takes a moment.
    host_->RequestAsync(std::move(req), 15000, [this, addon](std::optional<ombra::JsonValue> resp) {
        std::erase(starting_, addon);
        // No answer in time says nothing about whether it started: the runs poll below tells.
        const ombra::JsonValue* ok = resp ? resp->Find("ok") : nullptr;
        if (resp && (!ok || ok->type != ombra::JsonValue::Type::Bool || !ok->b)) {
            // The menu offered only what would start, so this is a change since it opened (the
            // clip gone, the add-on changed on disk). The engine's reason is English: logged.
            const ombra::JsonValue* why = resp ? resp->Find("error") : nullptr;
            ombra::Log::Warn("clips: %s didn't start: %s", addon.c_str(),
                             why && why->type == ombra::JsonValue::Type::String ? why->str.c_str() : "no reason given");
            SetStatus(Tr(L"Couldn't start the add-on"));
            RequestAddonActions();
        }
        RequestRuns();  // its tile shows the run at once
    });
}

// Over the clip's picture, as the duration badge is: a dark scrim and white text in either theme.
void ClipsScreen::DrawRun(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& thumb, const ClipAddonRun& run,
                          size_t slot) {
    const float s = s_;
    const paint::Paint p{dc, theme, s};
    const Sizes& z = theme.size;
    const float ir = z.radius_control() * s;
    p.Fill(thumb, ir, D2D1::ColorF(0, 0, 0, 0.72f));  // the duration badge's, readable over a busy frame
    std::wstring head = run.name;
    if (run.fraction >= 0) head += L"  " + std::to_wstring(static_cast<int>(run.fraction * 100.0 + 0.5)) + L"%";
    const float lb = LineHeight(TypeRole::Label) * s, cb = LineHeight(TypeRole::Caption) * s;
    const float pad = z.space_sm() * s;
    const float top = paint::Cy(thumb) - (lb + (run.text.empty() ? 0.0f : cb)) * 0.5f;
    p.Text(head, TypeRole::Label, D2D1::RectF(thumb.left + pad, top, thumb.right - pad, top + lb), D2D1::ColorF(1, 1, 1, 1),
           {TextAlign::Center, false, true});
    if (!run.text.empty())
        p.Text(run.text, TypeRole::Caption, D2D1::RectF(thumb.left + pad, top + lb, thumb.right - pad, top + lb + cb),
               D2D1::ColorF(1, 1, 1, 0.75f), {TextAlign::Center, false, true});
    // The strip along the picture's foot: the fraction done, or only its track when the add-on gives none.
    const float sh = z.space_xxs() * s, inset = ir;
    const D2D1_RECT_F track = D2D1::RectF(thumb.left + inset, thumb.bottom - pad - sh, thumb.right - inset, thumb.bottom - pad);
    p.Fill(track, sh * 0.5f, D2D1::ColorF(1, 1, 1, 0.25f));
    if (run.fraction > 0)
        p.Fill(D2D1::RectF(track.left, track.top, track.left + (track.right - track.left) * static_cast<float>(run.fraction), track.bottom),
               sh * 0.5f, theme.color.accent);
    if (slot < run_cancel_btns_.size()) {
        IconButtonControl& b = *run_cancel_btns_[slot];
        const LayoutContext ctx{s, &theme};
        const D2D1_SIZE_F bs = b.Measure(LayoutConstraints{}, ctx);
        const float m = z.space_xs() * s;
        b.bounds = D2D1::RectF(thumb.right - m - bs.width, thumb.top + m, thumb.right - m, thumb.top + m + bs.height);
        // Only where it can be seen: a tile scrolled under the grid's edge keeps no live button.
        b.visible = b.bounds.top >= grid_rect_.top && b.bounds.bottom <= grid_rect_.bottom;
        if (b.visible) b.Draw(dc, theme, s);
    }
}

void ClipsScreen::Leave() {
    pointer_.reset();
    CloseClip();
    if (host_) host_->SetFrameTimer(false);
}

void ClipsScreen::ReleaseDeviceResources() {
    if (player_) player_->Close();
    player_.reset();
    player_failed_init_ = false;
    frame_bitmap_.Reset();
    image_bitmap_.Reset();
    for (auto& c : clips_) c.thumb.Reset();  // bound to the D2D device; rebuilt from bytes below
    clips_.clear();
    selected_ = -1;
}

void ClipsScreen::WaitForWrites(DWORD timeout_ms) {
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    while (writes_->load() > 0 && GetTickCount64() < until) Sleep(20);
}

namespace {
// The folders whose clips are listed: the output folder, then those a save goes to when it can't
// take one (a missing drive, a full disk; save.cpp PickClipPath).
std::vector<std::wstring> ListedRoots(const std::wstring& root) {
    std::vector<std::wstring> roots{root};
    const auto add = [&roots](const std::wstring& dir) {
        if (!dir.empty() && std::none_of(roots.begin(), roots.end(),
                                         [&](const std::wstring& r) { return _wcsicmp(r.c_str(), dir.c_str()) == 0; }))
            roots.push_back(dir);
    };
    add(ombra::FallbackClipsDir());
    for (const std::wstring& dir : ombra::UsedLastResortDirs()) add(dir);
    return roots;
}

// A clip or recording the engine still writes: no player could open it yet. Its writer shares only
// reading, so an open that doesn't share writing is refused.
bool StillWritten(const std::wstring& path) {
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle(h);
    return false;
}
}  // namespace

void ClipsScreen::LoadList() {
    const uint64_t gen = ++generation_;
    loading_ = true;
    const std::vector<std::wstring> roots = ListedRoots(root_);
    host_->RunAsync([this, gen, roots, post = host_->UiPoster()] {
        std::vector<ClipEntry> found;
        namespace fs = std::filesystem;
        for (const std::wstring& root : roots) {
            std::error_code ec;
            for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (it.depth() > 1) { it.disable_recursion_pending(); continue; }
                if (!it->is_regular_file(ec)) continue;
                std::wstring ext = it->path().extension().wstring();
                for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
                const bool image = ext == L".png";
                if (ext != L".mp4" && !image) continue;
                if (image) {
                    // A clip's poster sidecar ("<stem>.poster.png", clip_file.h) is not a
                    // screenshot: it previews its clip and is never listed on its own.
                    std::wstring stem = it->path().stem().wstring();
                    for (auto& ch : stem) ch = static_cast<wchar_t>(std::towlower(ch));
                    if (stem.ends_with(L".poster")) continue;
                }
                // One root inside the other lists a clip once.
                if (std::any_of(found.begin(), found.end(), [&](const ClipEntry& c) {
                        return _wcsicmp(c.path.c_str(), it->path().c_str()) == 0;
                    })) continue;
                WIN32_FILE_ATTRIBUTE_DATA a{};
                if (!GetFileAttributesExW(it->path().c_str(), GetFileExInfoStandard, &a)) continue;
                if (StillWritten(it->path().wstring())) continue;
                ClipEntry e;
                e.path = it->path().wstring();
                e.image = image;
                e.game = GameOf(it->path(), root);
                e.written = a.ftLastWriteTime;
                e.bytes = (uint64_t{a.nFileSizeHigh} << 32) | a.nFileSizeLow;
                found.push_back(std::move(e));
            }
        }
        std::sort(found.begin(), found.end(), [](const ClipEntry& a, const ClipEntry& b) {
            return CompareFileTime(&a.written, &b.written) > 0;
        });
        auto shared = std::make_shared<std::vector<ClipEntry>>(std::move(found));
        post([this, gen, shared] {
            if (gen != generation_) return;
            ApplyList(std::move(*shared));
            loading_ = false;
            RebuildGames();
            std::vector<std::wstring> paths;
            for (const auto& c : clips_) paths.push_back(c.path);
            LoadDetails(gen, std::move(paths));
            host_->RequestRepaint();
        });
    });
}

// Keeps the chosen chip by its game, wherever it lands now; gone, the filter shows all.
void ClipsScreen::RebuildGames() {
    const bool had = filter_ >= 0 && filter_ < static_cast<int>(games_.size());
    const std::wstring chosen = had ? games_[filter_] : std::wstring();
    games_.clear();
    for (const auto& c : clips_) {
        if (std::find(games_.begin(), games_.end(), c.game) == games_.end()) games_.push_back(c.game);
    }
    const auto it = std::find(games_.begin(), games_.end(), chosen);
    filter_ = had && it != games_.end() ? static_cast<int>(it - games_.begin()) : -1;
}

// A tile from before this refresh can be open by now: follow it to its new position (keeping its
// loaded details), or close the player if the file is gone, so selected_ never outlives its entry.
void ClipsScreen::ApplyList(std::vector<ClipEntry> next) {
    int follow = -1;
    if (selected_ >= 0) {
        for (int i = 0; i < static_cast<int>(next.size()); ++i) {
            if (next[i].path == clips_[selected_].path) {
                next[i] = std::move(clips_[selected_]);
                follow = i;
                break;
            }
        }
        if (follow < 0) CloseClip();
    }
    clips_ = std::move(next);
    selected_ = follow;
}

// Duration, keyframes and a thumbnail per clip, posted back in small batches so the grid fills in
// as it goes rather than after the slowest file.
void ClipsScreen::LoadDetails(uint64_t gen, std::vector<std::wstring> paths) {
    const UINT thumb_w = static_cast<UINT>(std::lround(320.0f * s_)), thumb_h = static_cast<UINT>(std::lround(180.0f * s_));
    host_->RunAsync([this, gen, paths = std::move(paths), thumb_w, thumb_h, post = host_->UiPoster()] {
        ombra::ComInit com;
        struct Detail {
            std::wstring path;
            ombra::ClipInfo info;
            bool info_ok = false;
            std::vector<uint8_t> bgra;
            UINT w = 0, h = 0;
            // Images: the full-size decode beside the grid thumbnail (see ClipEntry).
            std::vector<uint8_t> full_bgra;
            UINT full_w = 0, full_h = 0;
        };
        auto batch = std::make_shared<std::vector<Detail>>();
        auto flush = [&] {
            if (batch->empty()) return;
            post([this, gen, batch] {
                if (gen != generation_) return;
                for (auto& d : *batch) {
                    for (auto& c : clips_) {
                        if (c.path != d.path) continue;
                        c.info_loaded = true;
                        if (d.info_ok) {
                            // Opened before its details came: the end it was given was 0.
                            if (selected_ >= 0 && &c == &clips_[selected_] && trim_out_ <= 0.0)
                                trim_out_ = d.info.duration_s;
                            c.duration_s = d.info.duration_s;
                            c.keyframes_s = std::move(d.info.keyframes_s);
                            c.markers = MarkersOf(d.info);
                        }
                        c.thumb_bgra = std::move(d.bgra);
                        c.thumb_w = d.w;
                        c.thumb_h = d.h;
                        c.image_bgra = std::move(d.full_bgra);
                        c.image_w = d.full_w;
                        c.image_h = d.full_h;
                    }
                }
                host_->RequestRepaint();
            });
            batch = std::make_shared<std::vector<Detail>>();
        };
        for (const auto& p : paths) {
            Detail d;
            d.path = p;
            // Screenshots (LoadList's .png entries): decode once, keep the full frame for the
            // open view and a poster-width copy for the grid. No ClipInfo, no player.
            {
                std::wstring ext = std::filesystem::path(p).extension().wstring();
                for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
                if (ext == L".png") {
                    uint32_t fw = 0, fh = 0;
                    std::vector<uint8_t> full;
                    if (ombra::ReadPngAsBgra(p, fw, fh, full)) {
                        d.info_ok = true;  // duration stays 0; the grid badge keys off it
                        uint32_t tw = 0, th = 0;
                        std::vector<uint8_t> scaled;
                        if (ombra::ScaleBgraDownToWidth(fw, fh, fw * 4, full, 480, tw, th, scaled)) {
                            d.bgra = std::move(scaled);
                            d.w = tw;
                            d.h = th;
                        }
                        d.full_bgra = std::move(full);
                        d.full_w = fw;
                        d.full_h = fh;
                    }
                    batch->push_back(std::move(d));
                    if (batch->size() >= 6) flush();
                    continue;
                }
            }
            d.info_ok = ombra::ReadClipInfo(p, d.info);
            // Poster first: the engine wrote one at save time from the live frame, so it is
            // there even where Windows cannot decode the clip (no AV1/HEVC extension). Then
            // the shell's thumbnail, then a first-frame decode of our own -- whose result is
            // written back as the poster, so the next grid load (and Explorer, which ignores
            // it) finds it ready. Every step is best-effort: the placeholder covers a miss.
            const std::wstring poster = ombra::PosterPathForClip(p);
            uint32_t poster_w = 0, poster_h = 0;
            if (GetFileAttributesW(poster.c_str()) != INVALID_FILE_ATTRIBUTES &&
                ombra::ReadPngAsBgra(poster, poster_w, poster_h, d.bgra)) {
                d.w = poster_w;
                d.h = poster_h;
            } else if (!ShellThumbnail(p, thumb_w, thumb_h, d.bgra, d.w, d.h) &&
                       DecodeFirstFrameBgra(p, d.bgra, d.w, d.h)) {
                ombra::WriteBgraPng(poster, d.w, d.h, d.w * 4, d.bgra);
            }
            batch->push_back(std::move(d));
            if (batch->size() >= 6) flush();
        }
        flush();
    });
}

std::vector<int> ClipsScreen::Visible() const {
    std::vector<int> out;
    for (int i = 0; i < static_cast<int>(clips_.size()); ++i) {
        if (filter_ < 0 || clips_[i].game == games_[filter_]) out.push_back(i);
    }
    // clips_ is newest first and stays that way (selected_ indexes it); ties keep newest first.
    const auto by = [&](auto before) {
        std::stable_sort(out.begin(), out.end(), [&](int a, int b) { return before(clips_[a], clips_[b]); });
    };
    switch (sort_) {
        case Sort::Newest: break;
        case Sort::Oldest: std::reverse(out.begin(), out.end()); break;
        case Sort::Largest: by([](const ClipEntry& a, const ClipEntry& b) { return a.bytes > b.bytes; }); break;
        // A duration not read yet is 0: those clips wait at the end.
        case Sort::Longest: by([](const ClipEntry& a, const ClipEntry& b) { return a.duration_s > b.duration_s; }); break;
        case Sort::Game: by([](const ClipEntry& a, const ClipEntry& b) { return _wcsicmp(a.game.c_str(), b.game.c_str()) < 0; }); break;
    }
    return out;
}

std::vector<std::wstring> ClipsScreen::GridNamesForTest(int sort) {
    sort_ = static_cast<Sort>(sort);
    std::vector<std::wstring> names;
    for (int i : Visible()) names.push_back(std::filesystem::path(clips_[i].path).filename().wstring());
    return names;
}

bool ClipsScreen::QueryHoverTooltip(std::wstring* text, D2D1_POINT_2F* anchor) {
    for (Control* b : Buttons())
        if (b->QueryTooltip(text, anchor)) return true;
    if (selected_ >= 0 && drag_ == Drag::None && marker_hover_ >= 0 && marker_hover_ < static_cast<int>(marker_groups_.size())) {
        const MarkerGroup& g = marker_groups_[marker_hover_];
        if (text) *text = MarkerTooltip(g);
        if (anchor) *anchor = D2D1::Point2F(g.x, g.icon.top);
        return true;
    }
    return false;
}

// ---- player --------------------------------------------------------------------------------

void ClipsScreen::OpenClip(int index) {
    if (index < 0 || index >= static_cast<int>(clips_.size())) return;
    // An export started from an earlier overlay is still working on it: opening it would hold the
    // file the export may be about to replace. Or an add-on that started since runs_ was asked for.
    if (ombra::ClipBusy(clips_[index].path) && !(export_.active && export_.src == clips_[index].path)) {
        if (host_) host_->ShowModal(Tr(L"This clip is in use"), Tr(L"A trim or an add-on is working on it. It opens again when that's done."), false,
                                    nullptr, nullptr, ModalButtons{N_(L"OK"), L""});
        return;
    }
    selected_ = index;
    status_.clear();
    drag_ = Drag::None;
    marker_groups_.clear();
    marker_hover_ = -1;
    const ClipEntry& c = clips_[index];
    trim_in_ = 0.0;
    trim_out_ = c.duration_s;
    trim_undo_.clear();
    needs_extension_.reset();
    image_bitmap_.Reset();
    annotations_.clear();
    tool_           = AnnotTool::None;
    annot_dragging_ = false;
    drag_pts_.clear();
    annot_move_idx_ = -1;
    annot_move_done_idx_ = -1;
    annot_move_orig_.clear();
    annot_move_orig_width_ = 0;
    annot_hover_ = -1;
    annot_selected_ = -1;
    annot_resize_idx_ = -1;
    annot_resize_handle_ = -1;
    annot_resize_orig_.clear();
    annot_typing_ = false;
    annot_typing_text_.clear();
    annot_panning_  = false;
    annot_slider_drag_ = false;
    annot_zoom_     = 1.0f;
    annot_pan_      = {};

    if (c.image) {
        // A screenshot: no player, no trim. Draw builds the bitmap from image_bgra.
        if (player_) player_->Close();
        if (host_) {
            host_->SetFrameTimer(false);
            host_->RequestRepaint();
        }
        return;
    }

    if (!player_ && !player_failed_init_) {
        player_ = std::make_unique<ClipPlayer>();
        if (!player_->Init(host_ ? host_->VideoDevice() : nullptr)) {
            player_.reset();
            player_failed_init_ = true;
        } else {
            // --drive and tests never play sound on the user's speakers.
            if (ombra::Instance().isolated) player_->SetMuted(true);
        }
    }
    ombra::ClipInfo info;
    const bool info_ok = ombra::ReadClipInfo(c.path, info);
    fps_ = info_ok ? info.fps : 0.0;
    step_frame_ = -1;
    track_names_.clear();
    for (const auto& n : info.audio_track_names) {  // hdlr names are UTF-8
        std::wstring w(n.size(), L'\0');
        w.resize(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, n.data(), static_cast<int>(n.size()), w.data(), static_cast<int>(w.size()))));
        track_names_.push_back(w.empty() ? N_(L"Audio") : w);
    }
    track_on_.assign(track_names_.size(), true);
    if (player_) {
        const bool av1 = info.codec == ombra::VideoCodec::AV1, hevc = info.codec == ombra::VideoCodec::HEVC;
        // AV1/HEVC play natively when Windows has a decoder for it — that opens the clip at once.
        // The installer's own transcoder (decoder\ffmpeg.exe) stands in when Windows has no
        // decoder, and also takes over automatically if the native decoder fails mid-clip
        // (ClipPlayer::Tick -> StartPreviewFallback). The Store-extension button only appears in
        // builds that carry no transcoder.
        const bool bundled_preview = (av1 || hevc) && ClipPlayer::PreviewFallbackAvailable();
        const bool system_decoder =
            info_ok && (av1 || hevc) && ClipPlayer::HasDecoder(av1 ? MFVideoFormat_AV1 : MFVideoFormat_HEVC);
        if (info_ok && (av1 || hevc) && !bundled_preview && !system_decoder) {
            needs_extension_ = info.codec;
            store_btn_.label = Tr(hevc ? L"Get the HEVC Video Extensions" : L"Get the AV1 Video Extension");
            player_->Close();
        } else {
            player_->Open(c.path, info_ok && bundled_preview && !system_decoder);
            player_->SetLoop(0.0, 0.0);
        }
    }
    if (host_) {
        host_->SetFrameTimer(player_ != nullptr && !needs_extension_);
        host_->RequestRepaint();
    }
}

void ClipsScreen::CloseClip() {
    if (player_) player_->Close();
    frame_bitmap_.Reset();
    image_bitmap_.Reset();
    if (selected_ >= 0 && clips_[selected_].image) {
        clips_[selected_].image_bgra.clear();
        clips_[selected_].image_bgra.shrink_to_fit();
    }
    selected_ = -1;
    drag_ = Drag::None;
    annot_move_idx_ = -1;
    annot_move_done_idx_ = -1;
    annot_panning_ = false;
    annot_dragging_ = false;
    annot_slider_drag_ = false;
    marker_groups_.clear();
    marker_hover_ = -1;
    if (host_) {
        host_->SetFrameTimer(false);
        host_->RequestRepaint();
    }
}

D2D1_SIZE_F ClipsScreen::AnnotMediaSize() const {
    if (selected_ < 0) return {};
    const ClipEntry& c = clips_[selected_];
    if (c.image) {
        if (image_bitmap_) return image_bitmap_->GetSize();
        return D2D1::SizeF(static_cast<float>(c.image_w), static_cast<float>(c.image_h));
    }
    if (frame_bitmap_) return frame_bitmap_->GetSize();
    if (player_ && player_->Frame()) {
        D3D11_TEXTURE2D_DESC td{};
        player_->Frame()->GetDesc(&td);
        return D2D1::SizeF(static_cast<float>(td.Width), static_cast<float>(td.Height));
    }
    return {};
}

D2D1_RECT_F ClipsScreen::AnnotMediaDst() const {
    return ImageCoverDst();  // fit + zoom/pan over AnnotFitDst, for stills and video alike
}

D2D1_RECT_F ClipsScreen::AnnotFitDst() const {
    if (selected_ < 0) return video_rect_;
    const D2D1_SIZE_F bs = AnnotMediaSize();
    if (bs.width <= 0 || bs.height <= 0) return video_rect_;
    const float bw = video_rect_.right - video_rect_.left, bh = video_rect_.bottom - video_rect_.top;
    const float k  = (std::min)(bw / bs.width, bh / bs.height);
    const float dw = bs.width * k, dh = bs.height * k;
    return D2D1::RectF(video_rect_.left + (bw - dw) * 0.5f, video_rect_.top + (bh - dh) * 0.5f,
                       video_rect_.left + (bw + dw) * 0.5f, video_rect_.top + (bh + dh) * 0.5f);
}

D2D1_RECT_F ClipsScreen::ImageCoverDst() const {
    const D2D1_RECT_F fit = AnnotFitDst();
    if (annot_zoom_ == 1.0f && annot_pan_.x == 0.0f && annot_pan_.y == 0.0f) return fit;
    const float fw = fit.right - fit.left, fh = fit.bottom - fit.top;
    const float cx = (fit.left + fit.right) * 0.5f, cy = (fit.top + fit.bottom) * 0.5f;
    const float dw = fw * annot_zoom_, dh = fh * annot_zoom_;
    return D2D1::RectF(cx - dw * 0.5f + annot_pan_.x, cy - dh * 0.5f + annot_pan_.y,
                       cx + dw * 0.5f + annot_pan_.x, cy + dh * 0.5f + annot_pan_.y);
}

void ClipsScreen::ClampAnnotPan() {
    if (annot_zoom_ <= 1.0f) {
        annot_pan_ = {};
        return;
    }
    const D2D1_RECT_F fit = AnnotFitDst();
    const float fw = fit.right - fit.left, fh = fit.bottom - fit.top;
    const float cx = (fit.left + fit.right) * 0.5f, cy = (fit.top + fit.bottom) * 0.5f;
    const float dw = fw * annot_zoom_, dh = fh * annot_zoom_;
    const float keep = 48.0f * s_;  // at least this much picture stays inside the box
    const auto clamp_axis = [&](float& pan, float centre, float half, float box_lo, float box_hi) {
        const float lo = box_lo + keep - (centre + half);
        const float hi = box_hi - keep - (centre - half);
        pan = lo <= hi ? (std::clamp)(pan, lo, hi) : 0.0f;
    };
    clamp_axis(annot_pan_.x, cx, dw * 0.5f, video_rect_.left, video_rect_.right);
    clamp_axis(annot_pan_.y, cy, dh * 0.5f, video_rect_.top, video_rect_.bottom);
}

void ClipsScreen::SetAnnotZoom(float zoom, D2D1_POINT_2F centre_screen) {
    zoom = (std::clamp)(zoom, 0.5f, 8.0f);
    if (zoom == annot_zoom_) return;
    const D2D1_RECT_F fit = AnnotFitDst();
    const D2D1_RECT_F cur  = ImageCoverDst();
    const float fw = fit.right - fit.left, fh = fit.bottom - fit.top;
    const float cx = (fit.left + fit.right) * 0.5f, cy = (fit.top + fit.bottom) * 0.5f;
    const float cw = cur.right - cur.left, ch = cur.bottom - cur.top;
    // The image fraction under the centre stays under it at the new zoom.
    const float fx = cw > 0.0f ? (centre_screen.x - cur.left) / cw : 0.5f;
    const float fy = ch > 0.0f ? (centre_screen.y - cur.top) / ch : 0.5f;
    annot_zoom_ = zoom;
    annot_pan_.x = (centre_screen.x - fx * fw * zoom) - (cx - fw * zoom * 0.5f);
    annot_pan_.y = (centre_screen.y - fy * fh * zoom) - (cy - fh * zoom * 0.5f);
    ClampAnnotPan();
    if (host_) host_->RequestRepaint();
}

D2D1_COLOR_F ClipsScreen::AnnotColor() const {
    if (annot_color_idx_ >= 0 && annot_color_idx_ < static_cast<int>(kAnnotColorCount))
        return kAnnotColors[annot_color_idx_];
    return annot_custom_color_;
}

namespace {
float AnnotSegDist(D2D1_POINT_2F p, D2D1_POINT_2F a, D2D1_POINT_2F b) {
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float len2 = dx * dx + dy * dy;
    float t = 0.0f;
    if (len2 > 0.0f) t = (std::clamp)(((p.x - a.x) * dx + (p.y - a.y) * dy) / len2, 0.0f, 1.0f);
    return std::hypot(p.x - (a.x + dx * t), p.y - (a.y + dy * t));
}
}  // namespace

int ClipsScreen::AnnotHitAt(D2D1_POINT_2F screen_pt) const {
    if (selected_ < 0 || annotations_.empty()) return -1;
    if (!PointIn(video_rect_, screen_pt)) return -1;
    const ClipEntry& c = clips_[selected_];
    const D2D1_SIZE_F ms = AnnotMediaSize();
    const float iw = ms.width, ih = ms.height;
    const D2D1_RECT_F dst = AnnotMediaDst();
    const float dw = dst.right - dst.left, dh = dst.bottom - dst.top;
    if (iw <= 0 || ih <= 0 || dw <= 0 || dh <= 0) return -1;
    const D2D1_POINT_2F p = ToImagePoint(screen_pt);
    const float tol = 13.0f * s_ * (iw / dw);  // ~13 screen px of slack: generous, easy to grab
    for (int i = static_cast<int>(annotations_.size()) - 1; i >= 0; --i) {
        const Annotation& a = annotations_[static_cast<size_t>(i)];
        if (!c.image && a.at_frame >= 0 && a.at_frame != CurrentFrame()) continue;  // other frames' marks
        const float slack = tol + a.width * 0.5f;
        bool hit = false;
        switch (a.kind) {
            case AnnotTool::Pen:
            case AnnotTool::Highlight: {
                for (size_t k = 1; k < a.pts.size() && !hit; ++k)
                    hit = AnnotSegDist(p, a.pts[k - 1], a.pts[k]) <= slack;
                if (a.pts.size() == 1)
                    hit = std::hypot(p.x - a.pts[0].x, p.y - a.pts[0].y) <= slack;
                break;
            }
            case AnnotTool::Arrow:
                hit = a.pts.size() >= 2 && AnnotSegDist(p, a.pts[0], a.pts[1]) <= slack;
                break;
            case AnnotTool::Rect: {
                if (a.pts.size() < 2) break;
                const float x0 = (std::min)(a.pts[0].x, a.pts[1].x), x1 = (std::max)(a.pts[0].x, a.pts[1].x);
                const float y0 = (std::min)(a.pts[0].y, a.pts[1].y), y1 = (std::max)(a.pts[0].y, a.pts[1].y);
                hit = p.x >= x0 - slack && p.x <= x1 + slack && p.y >= y0 - slack && p.y <= y1 + slack;
                break;
            }
            case AnnotTool::Ellipse: {
                if (a.pts.size() < 2) break;
                const float cx = (a.pts[0].x + a.pts[1].x) * 0.5f, cy = (a.pts[0].y + a.pts[1].y) * 0.5f;
                const float rx = std::abs(a.pts[1].x - a.pts[0].x) * 0.5f + slack;
                const float ry = std::abs(a.pts[1].y - a.pts[0].y) * 0.5f + slack;
                hit = rx > 0.0f && ry > 0.0f &&
                      ((p.x - cx) / rx) * ((p.x - cx) / rx) + ((p.y - cy) / ry) * ((p.y - cy) / ry) <= 1.0f;
                break;
            }
            case AnnotTool::Text: {
                if (a.pts.empty()) break;
                const float est_w = static_cast<float>(a.text.size()) * a.width * 0.58f;
                hit = p.x >= a.pts[0].x - slack && p.x <= a.pts[0].x + est_w + slack &&
                      p.y >= a.pts[0].y - a.width * 0.25f - slack && p.y <= a.pts[0].y + a.width * 1.05f + slack;
                break;
            }
            case AnnotTool::None:
                break;
        }
        if (hit) return i;
    }
    return -1;
}

D2D1_RECT_F ClipsScreen::AnnotBBox(const Annotation& a, float pad_img) const {
    if (a.pts.empty()) return {};
    float x0, y0, x1, y1;
    if (a.kind == AnnotTool::Text) {
        const float est_w = static_cast<float>((std::max)(a.text.size(), size_t{1})) * a.width * 0.58f;
        x0 = a.pts[0].x;
        y0 = a.pts[0].y;
        x1 = x0 + est_w;
        y1 = y0 + a.width * 1.1f;
    } else {
        x0 = x1 = a.pts[0].x;
        y0 = y1 = a.pts[0].y;
        for (const D2D1_POINT_2F& p : a.pts) {
            x0 = (std::min)(x0, p.x);
            x1 = (std::max)(x1, p.x);
            y0 = (std::min)(y0, p.y);
            y1 = (std::max)(y1, p.y);
        }
    }
    return D2D1::RectF(x0 - pad_img, y0 - pad_img, x1 + pad_img, y1 + pad_img);
}

namespace {
// Resize handles around a selection box: TL, TM, TR, ML, MR, BL, BM, BR.
struct AnnotHandlePoints {
    D2D1_POINT_2F pts[8];
};
AnnotHandlePoints AnnotHandlesOf(const D2D1_RECT_F& box) {
    const float cx = (box.left + box.right) * 0.5f, cy = (box.top + box.bottom) * 0.5f;
    AnnotHandlePoints out{};
    out.pts[0] = D2D1::Point2F(box.left, box.top);
    out.pts[1] = D2D1::Point2F(cx, box.top);
    out.pts[2] = D2D1::Point2F(box.right, box.top);
    out.pts[3] = D2D1::Point2F(box.left, cy);
    out.pts[4] = D2D1::Point2F(box.right, cy);
    out.pts[5] = D2D1::Point2F(box.left, box.bottom);
    out.pts[6] = D2D1::Point2F(cx, box.bottom);
    out.pts[7] = D2D1::Point2F(box.right, box.bottom);
    return out;
}
}  // namespace

int ClipsScreen::AnnotHandleAt(D2D1_POINT_2F screen_pt, int idx) const {
    if (idx < 0 || idx >= static_cast<int>(annotations_.size()) || selected_ < 0)
        return -1;
    const Annotation& a = annotations_[static_cast<size_t>(idx)];
    const D2D1_SIZE_F ms = AnnotMediaSize();
    const float iw = ms.width, ih = ms.height;
    const D2D1_RECT_F dst = AnnotMediaDst();
    const float dw = dst.right - dst.left, dh = dst.bottom - dst.top;
    if (iw <= 0 || ih <= 0 || dw <= 0 || dh <= 0) return -1;
    const auto M = [&](D2D1_POINT_2F p) {
        return D2D1::Point2F(dst.left + p.x * dw / iw, dst.top + p.y * dh / ih);
    };
    const float rad = 14.0f * s_;  // a fat invisible ring around each dot: easy to catch
    // Nearest handle wins: on a small mark the dots crowd together, and the first one in
    // ring order is rarely the one under the pointer.
    int   best = -1;
    float best_d = rad;
    const auto consider = [&](int i, D2D1_POINT_2F hp) {
        const float d = std::hypot(screen_pt.x - hp.x, screen_pt.y - hp.y);
        if (d <= best_d) {
            best_d = d;
            best   = i;
        }
    };
    if (a.kind == AnnotTool::Arrow && a.pts.size() >= 2) {
        for (int i = 0; i < 2; ++i) consider(i, M(a.pts[static_cast<size_t>(i)]));
        return best;
    }
    const D2D1_RECT_F bb  = AnnotBBox(a, 0.0f);  // flush on the stroke, no offset
    const D2D1_RECT_F sbox = D2D1::RectF(dst.left + bb.left * dw / iw, dst.top + bb.top * dh / ih,
                                       dst.left + bb.right * dw / iw, dst.top + bb.bottom * dh / ih);
    const AnnotHandlePoints hs = AnnotHandlesOf(sbox);
    for (int i = 0; i < 8; ++i) consider(i, hs.pts[i]);
    return best;
}

bool ClipsScreen::AnnotHandleHitAt(D2D1_POINT_2F screen_pt, int& idx_out, int& handle_out) const {
    if (selected_ < 0 || annotations_.empty() || !PointIn(video_rect_, screen_pt)) return false;
    const bool video = !clips_[selected_].image;
    const D2D1_SIZE_F ms = AnnotMediaSize();
    const D2D1_RECT_F dst = AnnotMediaDst();
    const float dw = dst.right - dst.left, dh = dst.bottom - dst.top;
    for (int i = static_cast<int>(annotations_.size()) - 1; i >= 0; --i) {
        const Annotation& a = annotations_[static_cast<size_t>(i)];
        if (ms.width > 0 && ms.height > 0 && dw > 0 && dh > 0) {
            // A tiny mark's handles all pile onto it: grabbing there means move, not resize
            // (resize stays available after zooming in).
            const D2D1_RECT_F bb = AnnotBBox(a, 0.0f);
            const float sw = (bb.right - bb.left) * dw / ms.width;
            const float sh = (bb.bottom - bb.top) * dh / ms.height;
            if ((std::max)(sw, sh) < 36.0f * s_) continue;
        }
        if (video && a.at_frame >= 0 && a.at_frame != CurrentFrame() && i != annot_move_idx_ &&
            i != annot_resize_idx_)
            continue;
        const int h = AnnotHandleAt(screen_pt, i);
        if (h >= 0) {
            idx_out    = i;
            handle_out = h;
            return true;
        }
    }
    return false;
}

void ClipsScreen::DrawAnnotSelection(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& dst,
                                     float img_w, float img_h, const Annotation& a) {
    const float dw = dst.right - dst.left, dh = dst.bottom - dst.top;
    if (dw <= 0 || dh <= 0 || img_w <= 0 || img_h <= 0) return;
    const paint::Paint p{dc, theme, s_};
    const ColorRoles& c = theme.color;
    const auto M = [&](D2D1_POINT_2F q) { return D2D1::Point2F(dst.left + q.x * dw / img_w, dst.top + q.y * dh / img_h); };
    const float hr = 5.0f * s_;  // small dots: the stroke/edges stay readable underneath
    const auto handle = [&](D2D1_POINT_2F hp) {
        dc->FillEllipse(D2D1::Ellipse(hp, hr, hr), p.B(D2D1::ColorF(1, 1, 1, 1)).Get());
        dc->DrawEllipse(D2D1::Ellipse(hp, hr, hr), p.B(c.accent).Get(), 2.0f * s_);
    };
    if (a.kind == AnnotTool::Arrow && a.pts.size() >= 2) {
        handle(M(a.pts[0]));
        handle(M(a.pts[1]));
        return;
    }
    const D2D1_RECT_F bb = AnnotBBox(a, 0.0f);  // the box and handles sit on the stroke itself
    const D2D1_RECT_F sbox = D2D1::RectF(dst.left + bb.left * dw / img_w, dst.top + bb.top * dh / img_h,
                                        dst.left + bb.right * dw / img_w, dst.top + bb.bottom * dh / img_h);
    dc->DrawRectangle(sbox, p.B(c.accent).Get(), 1.5f * s_);
    for (const D2D1_POINT_2F& hp : AnnotHandlesOf(sbox).pts) handle(hp);
}

D2D1_POINT_2F ClipsScreen::ToImagePoint(D2D1_POINT_2F screen_pt) const {
    if (selected_ < 0) return screen_pt;
    const D2D1_SIZE_F  ms  = AnnotMediaSize();
    const float        iw = ms.width, ih = ms.height;
    const D2D1_RECT_F  dst = AnnotMediaDst();
    const float        dw = dst.right - dst.left, dh = dst.bottom - dst.top;
    if (iw <= 0 || ih <= 0 || dw <= 0 || dh <= 0) return screen_pt;
    return D2D1::Point2F((std::clamp)((screen_pt.x - dst.left) / dw * iw, 0.0f, iw),
                         (std::clamp)((screen_pt.y - dst.top) / dh * ih, 0.0f, ih));
}

float ClipsScreen::AnnotWidthFor(AnnotTool tool) const {
    const int   idx       = static_cast<int>(tool) - 1;
    const float screen_px = (idx >= 0 && idx < 6 ? annot_sizes_[idx] : 3.0f) * s_;
    if (selected_ < 0) return screen_px;
    const float        iw = AnnotMediaSize().width;
    const D2D1_RECT_F  dst = AnnotMediaDst();
    const float        dw = dst.right - dst.left;
    return (iw > 0 && dw > 0) ? screen_px * (iw / dw) : screen_px;
}

void ClipsScreen::UndoAnnotation() {
    if (annot_move_done_idx_ >= 0 && annot_move_done_idx_ < static_cast<int>(annotations_.size())) {
        annotations_[static_cast<size_t>(annot_move_done_idx_)].pts   = annot_move_orig_;
        annotations_[static_cast<size_t>(annot_move_done_idx_)].width = annot_move_orig_width_;
        annot_hover_ = -1;
        annot_selected_ = -1;
    } else if (!annotations_.empty()) {
        if (selected_ >= 0 && !clips_[selected_].image) {
            // Video: undo drops the newest mark on this frame, not another frame's.
            for (int i = static_cast<int>(annotations_.size()) - 1; i >= 0; --i) {
                if (annotations_[static_cast<size_t>(i)].at_frame == CurrentFrame()) {
                    annotations_.erase(annotations_.begin() + i);
                    break;
                }
            }
        } else {
            annotations_.pop_back();
        }
        annot_selected_ = -1;
    } else {
        return;
    }
    annot_move_done_idx_ = -1;
    annot_move_orig_.clear();
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::DeleteSelectedAnnotation() {
    int idx = annot_selected_;
    if (idx < 0 || idx >= static_cast<int>(annotations_.size())) idx = annot_hover_;
    if (idx < 0 || idx >= static_cast<int>(annotations_.size())) return;
    annotations_.erase(annotations_.begin() + idx);
    annot_selected_ = -1;
    annot_hover_    = -1;
    annot_move_done_idx_ = -1;
    annot_move_orig_.clear();
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::SetAnnotSizeFromX(float x) {
    const int idx = static_cast<int>(tool_) - 1;
    if (idx < 0 || idx >= 6) return;
    const float w = annot_slider_rect_.right - annot_slider_rect_.left;
    if (w <= 0) return;
    const float frac = (std::clamp)((x - annot_slider_rect_.left) / w, 0.0f, 1.0f);
    const AnnotToolRange& r = kAnnotToolRanges[idx];
    annot_sizes_[idx] = r.lo + frac * (r.hi - r.lo);
}

IDWriteTextFormat* ClipsScreen::TextFormatFor(float size_px) {
    if (!last_theme_ || !last_theme_->dwrite) return nullptr;
    const uint32_t key = static_cast<uint32_t>(size_px * 100.0f + 0.5f);
    if (const auto it = text_fmts_.find(key); it != text_fmts_.end()) return it->second.Get();
    IDWriteTextFormat* base = last_theme_->Font(TypeRole::Body);
    if (!base) return nullptr;
    wchar_t family[64]{};
    base->GetFontFamilyName(family, static_cast<UINT32>(std::size(family)));
    family[std::size(family) - 1] = L'\0';
    wchar_t locale[32]{};
    base->GetLocaleName(locale, static_cast<UINT32>(std::size(locale)));
    locale[std::size(locale) - 1] = L'\0';
    ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(last_theme_->dwrite->CreateTextFormat(family, nullptr, base->GetFontWeight(), base->GetFontStyle(),
                                                     base->GetFontStretch(), size_px, locale, &fmt)))
        return nullptr;
    text_fmts_[key] = fmt;
    return fmt.Get();
}

void ClipsScreen::DrawAnnotationsImpl(ID2D1DeviceContext* dc, const Theme&, const D2D1_RECT_F& dst, float img_w,
                                  float img_h, int64_t show_frame, const std::vector<Annotation>& anns, const Annotation* preview) {
    if (img_w <= 0 || img_h <= 0) return;
    const float dw = dst.right - dst.left, dh = dst.bottom - dst.top;
    if (dw <= 0 || dh <= 0) return;
    // Rasterizing touches shared caches (stroke style, text formats): serialize UI draws
    // against the save worker's composite, which runs on its own thread/context.
    std::lock_guard<std::mutex> lock(annot_draw_mutex_);
    const float sx = dw / img_w, sy = dh / img_h;
    const auto M = [&](D2D1_POINT_2F p) { return D2D1::Point2F(dst.left + p.x * sx, dst.top + p.y * sy); };

    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    // A fresh stroke style from THIS context's factory every batch: one cached from another
    // context (the UI's preview draws vs the save worker's composite) poisons the frame
    // (EndDraw comes back D2DERR_WRONG_STATE) -- styles are factory-bound.
    ComPtr<ID2D1StrokeStyle> stroke;
    if (factory) {
        D2D1_STROKE_STYLE_PROPERTIES sp{};
        sp.startCap = D2D1_CAP_STYLE_ROUND;
        sp.endCap   = D2D1_CAP_STYLE_ROUND;
        sp.lineJoin = D2D1_LINE_JOIN_ROUND;
        factory->CreateStrokeStyle(&sp, nullptr, 0, &stroke);
    }

    const auto draw_one = [&](const Annotation& a) {
        if (a.pts.empty()) return;
        ComPtr<ID2D1SolidColorBrush> brush;
        if (FAILED(dc->CreateSolidColorBrush(a.color, &brush))) return;
        const float w = (std::max)(1.0f, a.width * sx);
        switch (a.kind) {
            case AnnotTool::Rect: {
                if (a.pts.size() < 2) return;
                const D2D1_POINT_2F p0 = M(a.pts[0]), p1 = M(a.pts[1]);
                dc->DrawRectangle(D2D1::RectF((std::min)(p0.x, p1.x), (std::min)(p0.y, p1.y), (std::max)(p0.x, p1.x),
                                              (std::max)(p0.y, p1.y)),
                                  brush.Get(), w);
                break;
            }
            case AnnotTool::Ellipse: {
                if (a.pts.size() < 2) return;
                const D2D1_POINT_2F p0 = M(a.pts[0]), p1 = M(a.pts[1]);
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f),
                                              std::abs(p1.x - p0.x) * 0.5f, std::abs(p1.y - p0.y) * 0.5f),
                                brush.Get(), w);
                break;
            }
            case AnnotTool::Arrow: {
                if (a.pts.size() < 2) return;
                const D2D1_POINT_2F s0 = M(a.pts[0]), e = M(a.pts[1]);
                dc->DrawLine(s0, e, brush.Get(), w, stroke.Get());
                const float ang = std::atan2(e.y - s0.y, e.x - s0.x);
                const float hl  = (std::max)(10.0f * sx, w * 4.0f);
                for (const float head_ang : {ang + 2.70f, ang - 2.70f})
                    dc->DrawLine(e, D2D1::Point2F(e.x + hl * std::cos(head_ang), e.y + hl * std::sin(head_ang)),
                                 brush.Get(), w, stroke.Get());
                break;
            }
            case AnnotTool::Pen:
            case AnnotTool::Highlight: {
                if (a.pts.size() < 2 || !factory) return;
                ComPtr<ID2D1PathGeometry> path;
                if (FAILED(factory->CreatePathGeometry(&path))) return;
                ComPtr<ID2D1GeometrySink> sink;
                if (FAILED(path->Open(&sink))) return;
                sink->BeginFigure(M(a.pts[0]), D2D1_FIGURE_BEGIN_FILLED);
                std::vector<D2D1_POINT_2F> mapped;
                mapped.reserve(a.pts.size() - 1);
                for (size_t i = 1; i < a.pts.size(); ++i) mapped.push_back(M(a.pts[i]));
                sink->AddLines(mapped.data(), static_cast<UINT32>(mapped.size()));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                dc->DrawGeometry(path.Get(), brush.Get(), w, stroke.Get());
                break;
            }
            case AnnotTool::Text: {
                IDWriteTextFormat* fmt = TextFormatFor(a.width * sx);
                if (!fmt || !last_theme_ || !last_theme_->dwrite) return;
                const D2D1_POINT_2F at = M(a.pts[0]);
                ComPtr<IDWriteTextLayout> layout;
                if (SUCCEEDED(last_theme_->dwrite->CreateTextLayout(a.text.c_str(), static_cast<UINT32>(a.text.size()),
                                                                   fmt, (std::max)(10.0f, dst.right - at.x), 4096.0f,
                                                                   &layout)))
                    dc->DrawTextLayout(at, layout.Get(), brush.Get());
                break;
            }
            case AnnotTool::None:
                break;
        }
    };

    for (const Annotation& a : anns) {
        if (show_frame >= 0 && a.at_frame >= 0 && a.at_frame != show_frame) continue;
        draw_one(a);
    }
    if (preview) draw_one(*preview);
}

void ClipsScreen::DrawAnnotations(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& dst,
                                  float img_w, float img_h, int64_t show_frame) {
    Annotation        temp;
    const Annotation* preview = nullptr;
    if (annot_dragging_ && tool_ != AnnotTool::None && tool_ != AnnotTool::Text && !drag_pts_.empty()) {
        temp.kind     = tool_;
        temp.at_frame = show_frame;
        temp.pts      = drag_pts_;
        temp.color    = AnnotColor();
        if (tool_ == AnnotTool::Highlight) temp.color.a = 0.35f;
        temp.width = AnnotWidthFor(tool_);
        preview    = &temp;
    }
    DrawAnnotationsImpl(dc, theme, dst, img_w, img_h, show_frame, annotations_, preview);
}

void ClipsScreen::OpenTextPrompt(D2D1_POINT_2F screen_pt) {
    // No popup: typing happens straight on the picture (the preview box + live text at the
    // anchor; Enter commits, Esc discards, a press away from the box commits).
    if (selected_ < 0) return;
    annot_typing_        = true;
    annot_typing_text_.clear();
    annot_text_anchor_   = ToImagePoint(screen_pt);
    annot_text_font_img_ = AnnotWidthFor(AnnotTool::Text);
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::CommitInlineText() {
    if (!annot_typing_) return;
    annot_typing_ = false;
    if (!annot_typing_text_.empty() && selected_ >= 0) {
        Annotation a;
        a.kind     = AnnotTool::Text;
        a.at_frame = clips_[selected_].image ? -1 : CurrentFrame();
        a.pts.assign(1, annot_text_anchor_);
        a.text   = annot_typing_text_;
        a.color  = AnnotColor();
        a.width  = annot_text_font_img_;
        annotations_.push_back(std::move(a));
        annot_move_done_idx_ = -1;
        annot_move_orig_.clear();
        annot_hover_    = static_cast<int>(annotations_.size()) - 1;
        annot_selected_ = annot_hover_;
    }
    annot_typing_text_.clear();
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::CancelInlineText() {
    if (!annot_typing_) return;
    annot_typing_ = false;
    annot_typing_text_.clear();
    if (host_) host_->RequestRepaint();
}

bool ClipsScreen::OnChar(wchar_t ch) {
    if (!annot_typing_) return false;
    if (ch >= 0x20 && ch != 0x7f) annot_typing_text_ += ch;
    if (host_) host_->RequestRepaint();
    return true;
}

void ClipsScreen::SaveAnnotatedImage() {
    CommitInlineText();  // text still being typed lands in the copy, not lost with the click
    const uint64_t now = motion::NowMs();
    if (now - annot_last_save_ms_ < 700) return;
    if (selected_ < 0 || !clips_[selected_].image || !image_bitmap_) return;
    ComPtr<IDXGISurface> surface;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(image_bitmap_->GetSurface(&surface)) || FAILED(surface->QueryInterface(IID_PPV_ARGS(&tex)))) {
        SetStatus(Tr(L"Couldn't save the copy"));
        return;
    }
    if (!SaveAnnotCopy(tex.Get(), clips_[selected_].image_w, clips_[selected_].image_h, -1,
                       clips_[selected_].path))
        SetStatus(Tr(L"Couldn't save the copy"));
}

void ClipsScreen::SaveAnnotatedFrame() {
    CommitInlineText();
    const uint64_t now = motion::NowMs();
    if (now - annot_last_save_ms_ < 700) return;
    if (selected_ < 0 || clips_[selected_].image || !player_ || !player_->Frame()) return;
    const D2D1_SIZE_F ms = AnnotMediaSize();
    if (ms.width <= 0 || ms.height <= 0) return;
    if (!SaveAnnotCopy(player_->Frame(), static_cast<UINT>(ms.width), static_cast<UINT>(ms.height),
                       CurrentFrame(), clips_[selected_].path))
        SetStatus(Tr(L"Couldn't save the copy"));
}

std::wstring ClipsScreen::AnnotDstPath(const std::wstring& clip_path) const {
    std::wstring dst = EditedPath(clip_path, L"edit");
    if (dst.empty()) return dst;
    // A video frame writes PNG bytes: the name must say .png whatever the clip's suffix was.
    std::filesystem::path p(dst);
    std::wstring ext = p.extension().wstring();
    for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
    if (ext != L".png") {
        const std::wstring stem = p.stem().wstring();
        dst = (p.parent_path() / (stem + L".png")).wstring();
        for (int n = 2; std::filesystem::exists(dst); ++n)
            dst = (p.parent_path() / (stem + L" (" + std::to_wstring(n) + L").png")).wstring();
    }
    return dst;
}

bool ClipsScreen::SaveAnnotCopy(ID3D11Texture2D* src_tex, UINT w, UINT h, int64_t show_frame,
                                const std::wstring& clip_path) {
    if (annot_saving_ || !host_ || !src_tex || !last_theme_ || w == 0 || h == 0) return false;
    const std::wstring dst = AnnotDstPath(clip_path);
    if (dst.empty()) return false;
    // Snapshot everything the worker needs; it never touches live annotation state.
    const std::vector<Annotation> snapshot = annotations_;
    const Theme* theme = last_theme_;
    ComPtr<ID3D11Texture2D> tex = src_tex;  // addref: a recycled frame must survive the queue
    for (const Annotation& a : snapshot)    // prime the text-format cache on this thread
        if (a.kind == AnnotTool::Text && (show_frame < 0 || a.at_frame == show_frame)) TextFormatFor(a.width);
    annot_saving_       = true;
    annot_last_save_ms_ = motion::NowMs();
    SetStatus(Tr(L"Saving…"));
    host_->RunAsync([this, tex, snapshot, theme, w, h, show_frame, dst, post = host_->UiPoster()] {
        ombra::ComInit com;
        bool ok = false;
        ComPtr<ID3D11Device> device;
        tex->GetDevice(&device);
        ComPtr<ID2D1Factory1> factory;
        ComPtr<ID2D1Device> d2d_device;
        ComPtr<ID2D1DeviceContext> dc;
        ComPtr<IDXGIDevice> dxgi_device;
        if (device && SUCCEEDED(device.As(&dxgi_device)) &&
            SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateDevice(dxgi_device.Get(), &d2d_device)) &&
            SUCCEEDED(d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) {
            ComPtr<IDXGISurface> surface;
            ComPtr<ID2D1Bitmap1> src_bmp;
            const D2D1_BITMAP_PROPERTIES1 src_props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            if (SUCCEEDED(tex->QueryInterface(IID_PPV_ARGS(&surface))) &&
                SUCCEEDED(dc->CreateBitmapFromDxgiSurface(surface.Get(), &src_props, &src_bmp))) {
                const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                ComPtr<ID2D1Bitmap1> target;
                if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, &props, &target))) {
                    dc->SetTarget(target.Get());
                    dc->BeginDraw();
                    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
                    dc->DrawBitmap(src_bmp.Get(),
                                   D2D1::RectF(0, 0, static_cast<float>(w), static_cast<float>(h)));
                    DrawAnnotationsImpl(dc.Get(), *theme,
                                        D2D1::RectF(0, 0, static_cast<float>(w), static_cast<float>(h)),
                                        static_cast<float>(w), static_cast<float>(h), show_frame, snapshot,
                                        nullptr);
                    const HRESULT drawn = dc->EndDraw();
                    dc->SetTarget(nullptr);
                    if (SUCCEEDED(drawn)) {
                        ComPtr<IDXGISurface> tsurface;
                        ComPtr<ID3D11Texture2D> ttex;
                        if (SUCCEEDED(target->GetSurface(&tsurface)) &&
                            SUCCEEDED(tsurface->QueryInterface(IID_PPV_ARGS(&ttex)))) {
                            D3D11_TEXTURE2D_DESC td{};
                            ttex->GetDesc(&td);
                            td.Usage          = D3D11_USAGE_STAGING;
                            td.BindFlags      = 0;
                            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                            td.MiscFlags      = 0;
                            ComPtr<ID3D11DeviceContext> ctx;
                            device->GetImmediateContext(&ctx);
                            ComPtr<ID3D11Texture2D> staging;
                            if (ctx && SUCCEEDED(device->CreateTexture2D(&td, nullptr, &staging))) {
                                ctx->CopyResource(staging.Get(), ttex.Get());
                                uint32_t pw = 0, ph = 0, pitch = 0;
                                std::vector<uint8_t> bgra;
                                ok = ombra::ReadStagingTextureBgra(staging.Get(), pw, ph, pitch, bgra) &&
                                     ombra::WriteBgraPng(dst, pw, ph, pitch, bgra);
                            }
                        }
                    }
                }
            }
        }
        post([this, ok, dst] {
            annot_saving_ = false;
            if (ok) {
                SetStatus(TrF(L"Saved as {0}", {std::filesystem::path(dst).filename().wstring()}));
                LoadList();
            } else {
                SetStatus(Tr(L"Couldn't save the copy"));
            }
        });
    });
    return true;
}

void ClipsScreen::SetStatus(const std::wstring& text) {
    status_ = text;
    status_until_ = motion::NowMs() + 5000;
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::TogglePlay() {
    if (!player_ || (selected_ >= 0 && clips_[selected_].image)) return;
    step_frame_ = -1;
    if (player_->Playing()) player_->Pause();
    else {
        // Play from the trim start when the playhead sits outside the kept range.
        const double pos = player_->Position();
        if (Trimmed() && (pos < trim_in_ || pos >= trim_out_ - 0.05)) player_->Seek(trim_in_);
        player_->Play();
    }
    if (host_) host_->RequestRepaint();
}

void ClipsScreen::SeekTo(double seconds) {
    step_frame_ = -1;
    if (player_) player_->Seek(seconds);
}

void ClipsScreen::RunAction(ClipAction a) {
    // Markup actions run on stills and video frames alike (the shortcuts card's rows and the
    // tool hotkeys both land here); transport/trim below is video-only.
    const auto annot_tool = [this](AnnotTool t) {
        tool_ = (tool_ == t ? AnnotTool::None : t);
        if (host_) host_->RequestRepaint();
    };
    const auto view_centre = [this] {
        return D2D1::Point2F((video_rect_.left + video_rect_.right) * 0.5f,
                             (video_rect_.top + video_rect_.bottom) * 0.5f);
    };
    switch (a) {
        case ClipAction::AnnotRect: annot_tool(AnnotTool::Rect); return;
        case ClipAction::AnnotEllipse: annot_tool(AnnotTool::Ellipse); return;
        case ClipAction::AnnotArrow: annot_tool(AnnotTool::Arrow); return;
        case ClipAction::AnnotPen: annot_tool(AnnotTool::Pen); return;
        case ClipAction::AnnotHighlight: annot_tool(AnnotTool::Highlight); return;
        case ClipAction::AnnotText: annot_tool(AnnotTool::Text); return;
        case ClipAction::AnnotUndo: UndoAnnotation(); return;
        case ClipAction::AnnotDelete: DeleteSelectedAnnotation(); return;
        case ClipAction::AnnotSave:
            if (selected_ >= 0 && clips_[selected_].image)
                SaveAnnotatedImage();
            else
                SaveAnnotatedFrame();
            return;
        case ClipAction::AnnotFit:
            annot_zoom_ = 1.0f;
            annot_pan_  = {};
            if (host_) host_->RequestRepaint();
            return;
        case ClipAction::ZoomIn: SetAnnotZoom(annot_zoom_ * 1.25f, view_centre()); return;
        case ClipAction::ZoomOut: SetAnnotZoom(annot_zoom_ / 1.25f, view_centre()); return;
        case ClipAction::GridSelectAll:
            grid_selected_paths_.clear();
            for (int i : Visible()) grid_selected_paths_.push_back(clips_[i].path);
            if (host_) host_->RequestRepaint();
            return;
        case ClipAction::GridDelete: DeleteSelectedClips(); return;
        default: break;
    }
    // A screenshot has no transport or trim: only Close (Esc) does anything.
    if (selected_ >= 0 && clips_[selected_].image && a != ClipAction::Close) return;
    switch (a) {
        case ClipAction::PlayPause: TogglePlay(); break;
        case ClipAction::Back5: if (player_) SeekTo(player_->Position() - 5.0); break;
        case ClipAction::Forward5: if (player_) SeekTo(player_->Position() + 5.0); break;
        case ClipAction::PrevFrame: StepFrame(-1); break;
        case ClipAction::NextFrame: StepFrame(+1); break;
        case ClipAction::PrevMarker: JumpMarker(-1); break;
        case ClipAction::NextMarker: JumpMarker(+1); break;
        case ClipAction::StartHere: SetStartHere(); break;
        case ClipAction::EndHere: SetEndHere(); break;
        case ClipAction::UndoTrim: UndoTrim(); break;
        case ClipAction::Close:
            if (selected_ < 0) {
                if (!grid_selected_paths_.empty()) {
                    grid_selected_paths_.clear();
                    if (host_) host_->RequestRepaint();
                } else if (host_) {
                    host_->CloseOverlay();
                }
                return;
            }
            CloseClip();
            return;
    }
    if (host_) host_->RequestRepaint();
}

int64_t ClipsScreen::CurrentFrame() const {
    if (!player_ || fps_ <= 0.0) return 0;
    // A timeline drag's target, at once: the playhead and the time readout follow the pointer
    // even while the player is still catching up with its last (keyframe) seek.
    if (drag_ == Drag::Scrub) return FrameAt(scrub_target_, fps_);
    if (step_frame_ >= 0) return step_frame_;  // a step's seek may not have shown its frame yet
    // The clock, not the decoded frame's timestamp: after a seek the clock is the target at once,
    // and an exact seek shows the frame under it. (Frame timestamps from OnVideoStreamTick read 0
    // after a paused seek on an H.264 clip, 2026-11-06.)
    return FrameAt(player_->Position(), fps_);
}

// One frame from the frame on screen, counted as an index so repeated keys never round onto the
// same frame or skip one while an earlier seek is still decoding.
void ClipsScreen::StepFrame(int dir) {
    if (!player_ || player_->GetState() != ClipPlayer::State::Ready || fps_ <= 0.0 || selected_ < 0) return;
    player_->Pause();
    const int64_t last = std::max<int64_t>(0, FrameAt(clips_[selected_].duration_s, fps_) - 1);
    const int64_t target = std::clamp<int64_t>(CurrentFrame() + dir, 0, last);
    player_->Seek(FrameSeekTime(target, fps_));
    step_frame_ = target;
}

void ClipsScreen::SeekToMarker(int i) {
    if (!player_ || selected_ < 0 || i < 0 || i >= static_cast<int>(clips_[selected_].markers.size())) return;
    const double at = clips_[selected_].markers[i].at_s;
    if (fps_ <= 0.0) { SeekTo(at); return; }  // a click still works without the grid
    const int64_t target = FrameAt(at, fps_);
    player_->Seek(FrameSeekTime(target, fps_));
    // Paused, the clock may not show the target yet; playing, it moves on (and Play resets this).
    step_frame_ = player_->Playing() ? -1 : target;
}

void ClipsScreen::JumpMarker(int dir) {
    // As a frame step, it needs the frame grid.
    if (!player_ || player_->GetState() != ClipPlayer::State::Ready || fps_ <= 0.0 || selected_ < 0) return;
    SeekToMarker(AdjacentMarker(clips_[selected_].markers, CurrentFrame(), fps_, dir));
}

void ClipsScreen::PushTrimUndo() {
    if (selected_ < 0) return;
    const std::pair<double, double> cur{trim_in_, trim_out_};
    if (!trim_undo_.empty() && trim_undo_.back() == cur) return;
    trim_undo_.push_back(cur);
    if (trim_undo_.size() > 50) trim_undo_.erase(trim_undo_.begin());
}

void ClipsScreen::UndoTrim() {
    if (trim_undo_.empty()) return;
    const auto [in, out] = trim_undo_.back();
    trim_undo_.pop_back();
    trim_in_  = in;
    trim_out_ = out;
    if (player_) {
        player_->SetLoop(Trimmed() ? trim_in_ : 0.0, Trimmed() ? trim_out_ : 0.0);
        const double pos = player_->Position();
        if (pos < trim_in_ || pos >= trim_out_ - 0.05) SeekTo(trim_in_);
    }
}

// Start at the playhead, on the frame on screen (a start between keyframes re-encodes on save).
void ClipsScreen::SetStartHere() {
    if (!player_ || selected_ < 0) return;
    PushTrimUndo();
    trim_in_ = fps_ > 0.0 ? CurrentFrame() / fps_ : player_->Position();
    if (trim_in_ > trim_out_ - 0.5) trim_out_ = clips_[selected_].duration_s;
    player_->SetLoop(Trimmed() ? trim_in_ : 0.0, Trimmed() ? trim_out_ : 0.0);
}

// End at the playhead, keeping the frame on screen: a trim keeps the frames that start before its
// end time (TrimClip), so the end is that frame's end.
void ClipsScreen::SetEndHere() {
    if (!player_ || selected_ < 0) return;
    PushTrimUndo();
    const double dur = clips_[selected_].duration_s;
    const double end = fps_ > 0.0 ? (CurrentFrame() + 1) / fps_ : player_->Position();
    trim_out_ = std::clamp(end, trim_in_ + 0.5, dur);
    player_->SetLoop(Trimmed() ? trim_in_ : 0.0, Trimmed() ? trim_out_ : 0.0);
}

void ClipsScreen::ReplaceOriginal() {
    if (selected_ < 0 || busy_ || !(Trimmed() || TracksOff()) || !host_) return;
    const std::wstring name = std::filesystem::path(clips_[selected_].path).filename().wstring();
    host_->ShowModal(Tr(L"Replace the original?"),
                     TrF(L"The trimmed clip takes the name {0}. The original goes to the Recycle Bin.", {name}), true,
                     [this] { SaveTrimmed(SaveMode::Replace); }, nullptr, ModalButtons{N_(L"Replace"), N_(L"Cancel")});
}

// The kept range can only start on a keyframe: that is where a cut without re-encoding starts.
double ClipsScreen::SnapToKeyframe(double seconds) const {
    if (selected_ < 0) return seconds;
    const auto& keys = clips_[selected_].keyframes_s;
    if (keys.empty()) return 0.0;
    double best = keys.front();
    for (double k : keys) {
        if (std::abs(k - seconds) < std::abs(best - seconds)) best = k;
    }
    return best;
}

bool ClipsScreen::Trimmed() const {
    if (selected_ < 0) return false;
    const double dur = clips_[selected_].duration_s;
    return trim_in_ > 0.01 || trim_out_ < dur - 0.01;
}

bool ClipsScreen::TracksOff() const {
    return std::find(track_on_.begin(), track_on_.end(), false) != track_on_.end();
}

std::wstring ClipsScreen::OffTrackNames() const {
    std::wstring out;
    for (size_t i = 0; i < track_on_.size() && i < track_names_.size(); ++i) {
        if (track_on_[i]) continue;
        if (!out.empty()) out += L", ";
        out += Tr(track_names_[i]);  // "Desktop", "Mic", "Game" are Onset's; an app's own name stays
    }
    return out;
}

// The buttons say what a save or copy will contain, so a switched-off track never reads as a
// preview-only setting.
void ClipsScreen::UpdateActionLabels() {
    size_t off = 0;
    for (bool on : track_on_) off += on ? 0 : 1;
    if (Trimmed()) save_split_.label = Tr(L"Save trimmed");
    else if (off == 1) save_split_.label = TrF(L"Save without {0}", {OffTrackNames()});
    else if (off > 1) save_split_.label = ombra::TrNF(off, L"Save without {0} track", L"Save without {0} tracks", {std::to_wstring(off)});
    else save_split_.label = Tr(L"Save trimmed");
    copy_btn_.label = Tr(Trimmed() || off ? L"Copy edited" : L"Copy");
}

void ClipsScreen::SaveTrimmed(SaveMode mode) {
    if (selected_ < 0 || busy_ || export_.active || !(Trimmed() || TracksOff())) return;
    const bool then_copy = mode == SaveMode::CopyThenClipboard;
    const bool replace = mode == SaveMode::Replace;
    const std::wstring src = clips_[selected_].path;
    // Replace writes beside the original too: the original goes only once the new file is whole.
    const std::wstring dst = EditedPath(src, Trimmed() ? L"trim" : L"edit");
    if (dst.empty()) return;
    const double a = trim_in_, b = Trimmed() ? trim_out_ : 1e9;  // untrimmed: to the end
    // What the timeline shows now, for Copy to compare with later. The timeline stays editable
    // during the write, so the completion below must not read it again.
    SaveDone d;
    d.src = src;
    d.dst = dst;
    d.a = a;
    d.out_saved = trim_out_;
    d.tracks = track_on_;
    d.then_copy = then_copy;
    d.replace = replace;
    d.gen = generation_;
    if (NeedsReencode()) {
        StartExport(d, b);
        return;
    }
    busy_ = true;
    SetStatus(Tr(replace ? L"Replacing the original…" : L"Saving a copy…"));
    writes_->fetch_add(1);
    host_->RunAsync([this, d, b, post = host_->UiPoster(), writes = writes_]() mutable {
        d.r = ombra::TrimClip(d.src, d.dst, d.a, b, &d.tracks);
        if (d.r.ok && d.replace) {
            ombra::ClipInfo check;  // never trade the original for a file that doesn't read back
            std::string err;
            if (!ombra::ReadClipInfo(d.dst, check, &err) || check.duration_s <= 0.0) {
                DeleteFileW(d.dst.c_str());
                d.r.ok = false;
                d.r.error = "the trimmed file doesn't read back: " + err;
            }
        }
        writes->fetch_sub(1);
        post([this, d] { SaveFinished(d); });
    });
}

// A save's result, on the UI thread: the stream copy's (which still has to replace the original)
// or the export child's (which replaced it already, `replaced` >= 0).
void ClipsScreen::SaveFinished(const SaveDone& d) {
    busy_ = false;
    const ombra::TrimResult& r = d.r;
    if (!r.ok) {
        ombra::Log::Warn("clips: trim failed: %s", r.error.c_str());
        if (r.error == "cancelled") SetStatus(Tr(L"Cancelled"));
        else SetStatus(Tr(d.replace ? L"Couldn't replace the original" : L"Couldn't save the copy"));
        if (d.replace && d.gen == generation_ && selected_ >= 0 && clips_[selected_].path == d.src && player_)
            player_->Open(d.src);  // closed for the export
        return;
    }
    const std::wstring name = std::filesystem::path(d.dst).filename().wstring();
    const bool on_src = d.gen == generation_ && selected_ >= 0 && clips_[selected_].path == d.src;
    if (d.replace) {
        const bool replaced = d.replaced >= 0 ? d.replaced == 1 : ReplaceWithTrim(d.src, d.dst);
        if (replaced) {
            last_trim_ = {};
            if (on_src) {
                ClipEntry& c = clips_[selected_];
                WIN32_FILE_ATTRIBUTE_DATA attr{};
                if (GetFileAttributesExW(d.src.c_str(), GetFileExInfoStandard, &attr)) {
                    c.bytes = (uint64_t{attr.nFileSizeHigh} << 32) | attr.nFileSizeLow;
                    c.written = attr.ftLastWriteTime;
                }
                ombra::ClipInfo info;
                if (ombra::ReadClipInfo(d.src, info)) {
                    c.duration_s = info.duration_s;
                    c.keyframes_s = std::move(info.keyframes_s);
                    c.markers = MarkersOf(info);
                } else {
                    c.markers.clear();  // the old ones point into footage the file no longer has
                }
                c.thumb.Reset();
                LoadDetails(d.gen, {d.src});
                OpenClip(selected_);
            }
            SetStatus(TrF(L"Replaced the original ({0}); the old one is in the Recycle Bin", {FormatDuration(r.end_s - r.start_s)}));
            return;
        }
        // Both files stay when the original couldn't go: the trim under its own name.
        if (player_ && on_src) player_->Open(d.src);
        SetStatus(TrF(L"Saved as {0}: the original couldn't go to the Recycle Bin, so it's kept", {name}));
    } else {
        last_trim_ = {d.src, d.a, d.out_saved, d.tracks, d.dst};
        if (d.then_copy) CopyToClipboard(d.dst);
        else SetStatus(TrF(L"Saved {0} ({1})", {name, FormatDuration(r.end_s - r.start_s)}));
    }
    // List it, keeping the player on the clip it was cut from.
    if (d.gen == generation_ && selected_ >= 0) {
        ClipEntry e;
        e.path = d.dst;
        e.game = clips_[selected_].game;
        GetSystemTimeAsFileTime(&e.written);
        WIN32_FILE_ATTRIBUTE_DATA attr{};
        if (GetFileAttributesExW(d.dst.c_str(), GetFileExInfoStandard, &attr))
            e.bytes = (uint64_t{attr.nFileSizeHigh} << 32) | attr.nFileSizeLow;
        clips_.insert(clips_.begin(), std::move(e));
        ++selected_;
        LoadDetails(d.gen, {d.dst});
    }
}

// `onset.exe export` beside this exe, its stdout read on a worker: progress lines while it runs,
// then "done START END OUTCOME" or "error MESSAGE" (engine.cpp RunExport). It is windowless and
// runs in the same OMBRA_HOME, so --drive exercises it for real; it inherits only its stdout pipe
// and the cancel event. When the overlay closes the child carries on: the reader just dies with
// this process, and a reopened overlay finds the source busy (ombra::ClipBusy).
void ClipsScreen::StartExport(const SaveDone& d, double end_s) {
    wchar_t self[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring exe(self, n);
    exe = exe.substr(0, exe.find_last_of(L"\\/") + 1) + L"" OMBRA_ENGINE_EXE;

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    HANDLE cancel = CreateEventW(&sa, TRUE, FALSE, nullptr);
    // This process, so the child can tell the overlay closed and toast the result itself.
    HANDLE self_proc = OpenProcess(SYNCHRONIZE, TRUE, GetCurrentProcessId());
    if (!cancel || !self_proc || !CreatePipe(&rd, &wr, &sa, 0)) {
        if (cancel) CloseHandle(cancel);
        if (self_proc) CloseHandle(self_proc);
        SetStatus(Tr(L"Couldn't start the trim"));
        return;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    std::wstring tracks;
    for (bool on : d.tracks) tracks += on ? L'1' : L'0';
    wchar_t times[96];
    swprintf_s(times, L" %.6f %.6f", d.a, end_s);
    std::wstring cmd = L"\"" + exe + L"\" export \"" + d.src + L"\" \"" + d.dst + L"\"" + times + L" --cancel " +
                       std::to_wstring(reinterpret_cast<uintptr_t>(cancel)) + L" --overlay " +
                       std::to_wstring(reinterpret_cast<uintptr_t>(self_proc));
    if (!tracks.empty()) cmd += L" --tracks " + tracks;
    if (d.replace) cmd += L" --replace";

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    HANDLE inherit[3] = {wr, cancel, self_proc};
    bool ok = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
              UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    // Replace: the player must not hold the original open when the child recycles it.
    if (d.replace && player_) player_->Close();
    ok = ok && CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                              EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                              nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    CloseHandle(self_proc);
    if (!ok) {
        ombra::Log::Warn("clips: could not start %ls (%lu)", exe.c_str(), GetLastError());
        CloseHandle(rd);
        CloseHandle(cancel);
        if (d.replace && player_) player_->Open(d.src);
        SetStatus(Tr(L"Couldn't start the trim"));
        return;
    }
    CloseHandle(pi.hThread);
    ombra::Log::Info("clips: export %ls %.3f-%.3f s%s", d.src.c_str(), d.a, end_s, d.replace ? " (replace)" : "");

    export_ = {};
    export_.active = true;
    export_.replace = d.replace;
    export_.src = d.src;
    export_.dst = d.dst;
    export_.cancel = cancel;
    export_.id = ++export_ids_;
    const uint64_t id = export_.id;
    host_->RunAsync([this, d = SaveDone(d), id, rd, process = pi.hProcess, post = host_->UiPoster()]() mutable {
        std::string pending, line;
        char buf[512];
        DWORD got = 0;
        bool finished = false;
        while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got > 0) {
            pending.append(buf, got);
            size_t nl;
            while ((nl = pending.find('\n')) != std::string::npos) {
                line = pending.substr(0, nl);
                pending.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                unsigned done = 0, total = 0;
                double s0 = 0, s1 = 0;
                char outcome[16] = {};
                if (sscanf_s(line.c_str(), "progress %u %u", &done, &total) == 2) {
                    post([this, id, done, total] {
                        if (export_.id != id) return;
                        export_.done = done;
                        export_.total = total;
                    });
                } else if (line == "phase finish") {
                    post([this, id] { if (export_.id == id) export_.finishing = true; });
                } else if (sscanf_s(line.c_str(), "done %lf %lf %15s", &s0, &s1, outcome, static_cast<unsigned>(sizeof(outcome))) >= 2) {
                    finished = true;
                    d.r.ok = true;
                    d.r.start_s = s0;
                    d.r.end_s = s1;
                    const std::string o = outcome;
                    d.replaced = !d.replace ? -1 : (o == "replaced" ? 1 : 0);
                } else if (line.rfind("error ", 0) == 0) {
                    finished = true;
                    d.r.ok = false;
                    d.r.error = line.substr(6);
                }
            }
        }
        CloseHandle(rd);
        if (!finished) {
            DWORD code = 0;
            WaitForSingleObject(process, 5000);
            GetExitCodeProcess(process, &code);
            d.r.ok = false;
            d.r.error = "the export stopped (exit code " + std::to_string(code) + ")";
        }
        CloseHandle(process);
        post([this, d, id] {
            if (export_.id == id) {
                if (export_.cancel) CloseHandle(export_.cancel);
                export_ = {};
            }
            SaveFinished(d);
        });
    });
    SetStatus(Tr(d.replace ? L"Replacing the original…" : L"Saving a copy…"));
}

void ClipsScreen::CancelExport() {
    if (!export_.active || export_.finishing || !export_.cancel) return;
    SetEvent(export_.cancel);
}

bool ClipsScreen::NeedsReencode() const {
    if (selected_ < 0 || trim_in_ <= 0.0) return false;
    const double eps = fps_ > 0.0 ? 0.5 / fps_ : 0.01;
    for (double k : clips_[selected_].keyframes_s)
        if (std::abs(k - trim_in_) <= eps) return false;
    return true;
}

void ClipsScreen::SetExportForTest(uint32_t done, uint32_t total) {
    if (selected_ < 0) return;
    export_ = {};
    export_.active = true;
    export_.done = done;
    export_.total = total;
    export_.src = clips_[selected_].path;
}

// The original to the Recycle Bin, then the trim under its name with its times (so it keeps its
// place in the grid and in Explorer). False with both files where they were if the original
// couldn't be recycled. The player must not hold `src` open.
bool ClipsScreen::ReplaceWithTrim(const std::wstring& src, const std::wstring& trim) {
    if (player_ && selected_ >= 0 && clips_[selected_].path == src) player_->Close();  // the engine holds it open
    NativeWindowBlocked(L"Recycle Bin: " + src);  // --drive reports it; an isolated instance deletes
    return ombra::ReplaceWithEdited(src, trim);
}

void ClipsScreen::CopyToClipboard(const std::wstring& path) {
    if (NativeWindowBlocked(L"clipboard: " + path)) {
        SetStatus(Tr(L"Copied"));
        return;
    }
    // CF_HDROP: the file itself, which Discord, Explorer and chat apps paste as an attachment.
    const size_t chars = path.size() + 2;  // double-null-terminated list of one
    HGLOBAL drop = GlobalAlloc(GHND, sizeof(DROPFILES) + chars * sizeof(wchar_t));
    HGLOBAL effect = GlobalAlloc(GHND, sizeof(DWORD));
    bool ok = false;
    if (drop && effect) {
        auto* df = static_cast<DROPFILES*>(GlobalLock(drop));
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        memcpy(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES), path.c_str(), path.size() * sizeof(wchar_t));
        GlobalUnlock(drop);
        *static_cast<DWORD*>(GlobalLock(effect)) = DROPEFFECT_COPY;
        GlobalUnlock(effect);
        if (OpenClipboard(host_ ? host_->OwnerWindow() : nullptr)) {
            EmptyClipboard();
            ok = SetClipboardData(CF_HDROP, drop) != nullptr;
            if (ok) drop = nullptr;  // the clipboard owns it now
            if (SetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT), effect)) effect = nullptr;
            CloseClipboard();
        }
    }
    if (drop) GlobalFree(drop);
    if (effect) GlobalFree(effect);
    SetStatus(ok ? TrF(L"Copied {0}: paste it into Discord or a folder", {std::filesystem::path(path).filename().wstring()})
                 : std::wstring(Tr(L"Couldn't copy to the clipboard")));
}

void ClipsScreen::ShowInFolder(const std::wstring& path) {
    ShowFileInExplorer(path);
    if (host_) host_->CloseOverlay();
}

void ClipsScreen::DeleteSelectedClips() {
    if (!host_ || grid_selected_paths_.empty()) return;
    const std::vector<std::wstring> paths = grid_selected_paths_;
    host_->ShowModal(Tr(L"Delete selected clips?"),
                     TrF(L"{0} clips go to the Recycle Bin.", {std::to_wstring(paths.size())}), true,
                     [this, paths] {
                         for (const std::wstring& path : paths) {
                             NativeWindowBlocked(L"Recycle Bin: " + path);
                             ombra::RecycleClip(path, host_->OwnerWindow());
                         }
                         grid_selected_paths_.clear();
                         LoadList();
                     });
}

void ClipsScreen::DeleteClip(const std::wstring& path) {
    if (!host_) return;
    const std::wstring name = std::filesystem::path(path).filename().wstring();
    host_->ShowModal(Tr(L"Delete this clip?"), TrF(L"{0} goes to the Recycle Bin.", {name}), true, [this, path] {
        // From the player or a grid tile's menu: only the player holds the file open.
        const bool open = selected_ >= 0 && clips_[selected_].path == path;
        if (open && player_) player_->Close();
        NativeWindowBlocked(L"Recycle Bin: " + path);  // --drive reports it; an isolated instance deletes
        const bool ok = ombra::RecycleClip(path, host_->OwnerWindow());
        if (!ok) {
            if (open && player_) player_->Open(path);
            SetStatus(Tr(L"Couldn't delete the clip"));
            return;
        }
        if (open) CloseClip();
        for (size_t i = 0; i < clips_.size(); ++i) {
            if (clips_[i].path != path) continue;
            clips_.erase(clips_.begin() + static_cast<ptrdiff_t>(i));
            if (selected_ > static_cast<int>(i)) --selected_;
            break;
        }
        hover_tile_ = -1;
        host_->RequestRepaint();
    }, nullptr, ModalButtons{N_(L"Delete"), N_(L"Cancel")});
}

bool ClipsScreen::ClipHeld(const ClipEntry& clip) const {
    return RunOn(clip) != nullptr || ombra::ClipBusy(clip.path);
}

void ClipsScreen::OpenRenamePrompt(const std::wstring& path, D2D1_POINT_2F at) {
    if (!host_) return;
    auto prompt = std::make_unique<TextPromptPopup>();
    prompt->caption = Tr(L"Rename");
    prompt->grow = true;  // a clip's name is often longer than the prompt's usual width
    prompt->outside_commits = false;  // a rename is on disk at once: only Enter does it
    prompt->Field().max_length = 200;  // ClipRenameTarget has the last word, with the folder's length
    prompt->SetText(std::filesystem::path(path).stem().wstring());
    prompt->validate = [path](const std::wstring& text) -> std::wstring {
        std::wstring why;
        if (ombra::ClipRenameTarget(path, text, &why).empty()) return Tr(why);
        return {};
    };
    prompt->on_commit = [this, path](const std::wstring& text) { RenameClip(path, text); };
    host_->ShowPopup(std::move(prompt), D2D1::RectF(at.x, at.y, at.x, at.y));
}

// In place, keeping its details and thumbnail: only the name and, for a clip named after its game
// at the top of the clips folder, its game change.
void ClipsScreen::RenameClip(const std::wstring& path, const std::wstring& name) {
    int index = -1;
    for (size_t i = 0; i < clips_.size() && index < 0; ++i)
        if (clips_[i].path == path) index = static_cast<int>(i);
    if (index < 0 || selected_ >= 0) return;
    // The prompt may have stayed open while an add-on or an export took the clip.
    if (ClipHeld(clips_[index])) {
        SetStatus(Tr(L"The clip is in use"));
        return;
    }
    std::wstring why;
    const std::wstring target = ombra::ClipRenameTarget(path, name, &why);
    if (target.empty() || !ombra::RenameClip(path, target, &why)) {
        SetStatus(Tr(why));
        return;
    }
    if (target == path) return;
    ClipEntry& c = clips_[index];
    c.path = target;
    // At the top of a listed folder (any spelling of it), the game comes from the name.
    const std::filesystem::path parent = std::filesystem::path(target).parent_path();
    for (const std::wstring& root : ListedRoots(root_)) {
        std::error_code ec;
        if (!root.empty() && std::filesystem::equivalent(parent, root, ec)) {
            c.game = GameOf(target, parent);
            break;
        }
    }
    RebuildGames();
    // Details still on their way under the old name would never land: ask again under the new one.
    if (!c.info_loaded) LoadDetails(generation_, {target});
    if (host_) host_->RequestRepaint();
}

bool ClipsScreen::OnContextMenu(std::optional<D2D1_POINT_2F> pt) {
    if (selected_ >= 0 || !host_) return false;  // the grid's tiles; the player has its own buttons
    // The grid has no selection, so the keyboard's menu is the tile under the pointer, opened at
    // the pointer (the tile under it now: a scroll or a filter may have moved it).
    const bool keyboard = !pt;
    if (keyboard) pt = pointer_;
    if (!pt) return false;
    const Hit h = HitAt(*pt);
    const std::vector<int> vis = Visible();
    if (h.kind != Hit::Tile || h.index < 0 || h.index >= static_cast<int>(vis.size())) return false;
    const D2D1_POINT_2F at = *pt;
    const ClipEntry& clip = clips_[vis[h.index]];
    // A clip an add-on is working on stays shut (as its tile's click); neither it nor one a trim is
    // reading (ClipBusy, maybe from an earlier overlay) is deleted under it. Play on the latter
    // explains itself (OpenClip).
    auto busy = [this](const ClipEntry& c) { return RunOn(c) != nullptr; };
    auto held = [this](const ClipEntry& c) { return ClipHeld(c); };

    enum Act { None, Play, Copy, Show, Rename, AddOns, Delete };
    std::vector<MenuItem> items;
    std::vector<Act> acts;  // per row
    auto add = [&](Act a, const wchar_t* label, IconType icon, bool enabled, bool danger) {
        MenuItem m;
        m.label = Tr(label);
        m.icon = icon;
        m.enabled = enabled;
        m.danger = danger;
        items.push_back(std::move(m));
        acts.push_back(a);
    };
    auto separator = [&] {
        MenuItem m;
        m.kind = MenuItem::Kind::Separator;
        items.push_back(std::move(m));
        acts.push_back(None);
    };
    add(Play, N_(L"Play"), IconType::Play, !busy(clip), false);
    add(Copy, N_(L"Copy"), IconType::Copy, true, false);
    add(Show, N_(L"Show in folder"), IconType::Folder, true, false);
    add(Rename, N_(L"Rename"), IconType::Pencil, !held(clip), false);
    // One row whose submenu groups each add-on's actions under its name. An action that wouldn't
    // start stays listed, off, saying why; a running add-on's shows its progress on its own clip.
    std::vector<std::pair<std::string, std::string>> child_acts;  // per submenu row: add-on, action
    if (!addon_actions_.empty()) {
        add(AddOns, N_(L"Add-ons"), IconType::Puzzle, true, false);
        std::vector<MenuItem>& children = items.back().children;
        const auto picture = [this](const ClipAddonActions& a) -> std::shared_ptr<const FileIcon> {
            const auto it = addon_pictures_.find(a.icon);
            return it != addon_pictures_.end() && it->second.image && !it->second.image->bgra.empty() ? it->second.image : nullptr;
        };
        // Once one add-on has a picture, the others get the puzzle, so the names line up.
        const bool pictures = std::any_of(addon_actions_.begin(), addon_actions_.end(), picture);
        for (const ClipAddonActions& a : addon_actions_) {
            MenuItem heading;
            heading.kind = MenuItem::Kind::Heading;
            heading.label = a.name;
            heading.enabled = a.state == "ready" || a.state == "needs_setting";
            if (pictures) heading.picture.emplace(picture(a), IconType::Puzzle, AddonTint(a.addon));
            children.push_back(std::move(heading));
            child_acts.emplace_back();
            const ClipAddonRun* run = nullptr;
            for (const ClipAddonRun& r : runs_)
                if (r.addon == a.addon) run = &r;
            const bool starting = std::find(starting_.begin(), starting_.end(), a.addon) != starting_.end();
            std::wstring why;
            if (a.state == "off") why = Tr(L"Turned off");
            else if (a.state == "crashed") why = Tr(L"Turned off after crashing");
            else if (a.state == "outdated") why = Tr(L"Needs an update");
            else if (a.state == "not_allowed") why = Tr(L"Not allowed");
            else if (a.state == "needs_setting") why = Tr(L"Needs a setting");
            else if (a.state != "ready") why = Tr(L"Unavailable");
            for (const auto& [id, title] : a.actions) {
                MenuItem m;
                m.label = title;
                m.enabled = why.empty() && !run && !starting && !busy(clip) && !held(clip);
                if (!why.empty()) m.detail = why;
                else if (run && run->action == id && _wcsicmp(run->path.c_str(), clip.path.c_str()) == 0 && run->fraction >= 0)
                    m.detail = std::to_wstring(static_cast<int>(run->fraction * 100.0 + 0.5)) + L"%";
                else if ((run && run->action == id) || starting) m.detail = Tr(L"Running");
                // An off row names nothing to start, should a pick reach it anyway.
                if (m.enabled) child_acts.emplace_back(a.addon, id);
                else child_acts.emplace_back();
                children.push_back(std::move(m));
            }
        }
    }
    separator();
    add(Delete, N_(L"Delete"), IconType::Trash, !held(clip), true);

    // By path, not index: a refresh may reorder or drop clips while the menu is open.
    host_->ShowMenu(D2D1::RectF(at.x, at.y, at.x, at.y), std::move(items),
                    [this, path = clip.path, at, acts, child_acts, busy, held](int row, int child) {
        if (row < 0 || row >= static_cast<int>(acts.size()) || selected_ >= 0) return;
        int index = -1;
        for (size_t i = 0; i < clips_.size() && index < 0; ++i)
            if (clips_[i].path == path) index = static_cast<int>(i);
        if (index < 0) return;
        switch (acts[row]) {
            case Play: if (!busy(clips_[index])) OpenClip(index); break;
            case Copy: CopyToClipboard(path); break;
            case Show: ShowInFolder(path); break;
            case Rename: if (!held(clips_[index])) OpenRenamePrompt(path, at); break;
            case AddOns:
                if (child >= 0 && child < static_cast<int>(child_acts.size()) && !child_acts[child].first.empty() &&
                    !busy(clips_[index]) && !held(clips_[index]))
                    StartAddonAction(child_acts[child].first, child_acts[child].second, path);
                break;
            case Delete: if (!held(clips_[index])) DeleteClip(path); break;
            case None: break;
        }
        if (host_) host_->RequestRepaint();
    });
    return true;
}

// ---- layout and drawing ------------------------------------------------------------------

float ClipsScreen::PanelHeightFor(float width, const Theme& theme, float dpi_scale) {
    const Sizes& z = theme.size;
    const float pad = z.card_padding() * dpi_scale;
    const float chrome = (TitleBlockDip(z) + PlayerBelowDip(z)) * dpi_scale + 2.0f * pad;
    return (width - 2.0f * pad) * 9.0f / 16.0f + chrome;
}

void ClipsScreen::Layout(const D2D1_RECT_F& outer, float dpi_scale) {
    // One panel around everything, as Settings': the screen reads over a game either way,
    // floating or attached.
    const Theme& t = host_ ? host_->GetTheme() : DefaultTheme();
    const Sizes& z = t.size;
    const float s = dpi_scale;
    card_rect_ = outer;
    const float pad = z.card_padding() * s;
    const D2D1_RECT_F bounds = D2D1::RectF(outer.left + pad, outer.top + pad, outer.right - pad, outer.bottom - pad);
    bounds_ = bounds;
    s_ = dpi_scale;
    const float W = bounds.right - bounds.left;
    for (Control* b : Buttons()) b->focused = b->focus_visible = false;
    LayoutContext ctx;
    ctx.dpi_scale = s;
    ctx.theme = &t;

    if (selected_ < 0) {
        // Header: title and count left, Open folder right; chips under it when there's more than one game.
        const D2D1_SIZE_F of = open_folder_btn_.Measure(LayoutConstraints{}, ctx);
        const float text_h = (LineHeight(TypeRole::Title) + LineHeight(TypeRole::Caption)) * s;
        const float oy = bounds.top + (text_h - of.height) * 0.5f;
        open_folder_btn_.bounds = D2D1::RectF(bounds.right - of.width, oy, bounds.right, oy + of.height);
        sort_select_.visible = clips_.size() > 1;
        {
            const D2D1_SIZE_F m = sort_select_.Measure(LayoutConstraints{}, ctx);
            const float sr = open_folder_btn_.bounds.left - z.space_sm() * s;
            sort_select_.bounds = D2D1::RectF(sr - m.width, oy, sr, oy + of.height);
        }
        float y = bounds.top + HeaderDip(z) * s;
        filter_chips_.visible = games_.size() > 1;
        if (filter_chips_.visible) {
            filter_chips_.options = {Tr(L"All")};
            filter_chips_.options.insert(filter_chips_.options.end(), games_.begin(), games_.end());
            filter_chips_.selected = filter_ + 1;
            const D2D1_SIZE_F m = filter_chips_.Measure(LayoutConstraints{}, ctx);
            filter_chips_.bounds = D2D1::RectF(bounds.left, y, (std::min)(bounds.right, bounds.left + m.width), y + m.height);
            y += m.height + z.space_md() * s;
        }
        grid_rect_ = D2D1::RectF(bounds.left, y, bounds.right, bounds.bottom);

        const float gap = z.space_lg() * s;
        const float tpad = z.space_sm() * s;
        const int cols = (std::max)(1, static_cast<int>((W + gap) / (kTileMinWidthDip * s + gap)));
        const float tile_w = (W - gap * (cols - 1)) / cols;
        const float tile_h = tpad + (tile_w - 2.0f * tpad) * 9.0f / 16.0f + TileMetaDip(z) * s;
        const std::vector<int> vis = Visible();
        tile_rects_.clear();
        for (size_t i = 0; i < vis.size(); ++i) {
            const int r = static_cast<int>(i) / cols, c = static_cast<int>(i) % cols;
            const float x = bounds.left + c * (tile_w + gap);
            const float ty = grid_rect_.top + r * (tile_h + gap);
            tile_rects_.push_back(D2D1::RectF(x, ty, x + tile_w, ty + tile_h));
        }
        const int rows = (static_cast<int>(vis.size()) + cols - 1) / cols;
        content_h_ = rows > 0 ? rows * tile_h + (rows - 1) * gap : 0.0f;
        scroll_y_ = std::clamp(scroll_y_, 0.0f, (std::max)(0.0f, content_h_ - (grid_rect_.bottom - grid_rect_.top)));
        // Shortcuts card, right of the grid card: same slot as the player's.
        const float cw = 224.0f * s, kgap = 20.0f * s;
        keys_card_ = D2D1::RectF(card_rect_.right + kgap, card_rect_.top, card_rect_.right + kgap + cw, card_rect_.bottom);
        return;
    }

    // Player: title row, video, timeline, transport + actions, status line.
    const float title_h = TitleBlockDip(z) * s;
    const D2D1_SIZE_F cb = close_btn_.Measure(LayoutConstraints{}, ctx);
    const float text_h = (LineHeight(TypeRole::Label) + LineHeight(TypeRole::Caption)) * s;
    const float close_y = bounds.top + (text_h - cb.height) * 0.5f;
    close_btn_.bounds = D2D1::RectF(bounds.right - cb.width, close_y, bounds.right, close_y + cb.height);
    const bool  image      = selected_ >= 0 && clips_[selected_].image;
    const bool  annotatable = selected_ >= 0;  // stills and video frames share the markup tools
    const float toolbar_h  = annotatable ? (z.control() + z.space_sm()) * s : 0.0f;
    // The active tool's Size+Colors row (inline, under the toolbar: no modal popup to eat the
    // first press -- a press on the picture starts drawing at once).
    const float options_h  = (annotatable && tool_ != AnnotTool::None) ? (z.control() + z.space_sm()) * s : 0.0f;
    const float avail_h    = (bounds.bottom - bounds.top) - title_h - toolbar_h - options_h - PlayerBelowDip(z) * s;
    float vw = W, vh = W * 9.0f / 16.0f;
    if (vh > avail_h) { vh = avail_h; vw = vh * 16.0f / 9.0f; }
    const float vx = bounds.left + (W - vw) * 0.5f;
    video_rect_ = D2D1::RectF(vx, bounds.top + title_h + toolbar_h + options_h, vx + vw,
                              bounds.top + title_h + toolbar_h + options_h + vh);
    if (annotatable && tool_ != AnnotTool::None) {
        annot_options_rect_ = D2D1::RectF(bounds.left, bounds.top + title_h + toolbar_h, bounds.right,
                                          bounds.top + title_h + toolbar_h + options_h);
        const float cy = (annot_options_rect_.top + annot_options_rect_.bottom) * 0.5f;
        float x = annot_options_rect_.left + 56.0f * s;  // past the "Size" label
        annot_slider_rect_ = D2D1::RectF(x, cy - 2.0f * s, x + 170.0f * s, cy + 2.0f * s);
        x += 170.0f * s + z.space_lg() * s + 64.0f * s;  // slider, gap, past the "Colors" label
        annot_dot_rects_.clear();
        const float dot = 24.0f * s;
        for (size_t i = 0; i < kAnnotColorCount; ++i) {
            annot_dot_rects_.push_back(D2D1::RectF(x, cy - dot * 0.5f, x + dot, cy + dot * 0.5f));
            x += dot + z.space_xs() * s;
        }
        annot_custom_rect_ = D2D1::RectF(x, cy - dot * 0.5f, x + dot, cy + dot * 0.5f);
    }
    if (annotatable) {
        annot_toolbar_ = D2D1::RectF(bounds.left, bounds.top + title_h, bounds.right,
                                     bounds.top + title_h + toolbar_h);
        const float bh  = z.control() * s;
        const float gap = z.space_xs() * s;
        float x = bounds.left;
        for (const auto& b : tool_btns_) {
            b->bounds = D2D1::RectF(x, annot_toolbar_.top, x + bh, annot_toolbar_.bottom);
            x += bh + gap;
        }
        annot_save_btn_.bounds = D2D1::RectF(bounds.right - bh, annot_toolbar_.top, bounds.right, annot_toolbar_.bottom);
        annot_undo_btn_.bounds =
            D2D1::RectF(annot_save_btn_.bounds.left - gap - bh, annot_toolbar_.top,
                        annot_save_btn_.bounds.left - gap, annot_toolbar_.bottom);
        // Zoom cluster left of undo: in, percentage, out, fit (right to left).
        annot_zoom_in_btn_.bounds =
            D2D1::RectF(annot_undo_btn_.bounds.left - gap - bh, annot_toolbar_.top,
                        annot_undo_btn_.bounds.left - gap, annot_toolbar_.bottom);
        annot_zoom_label_rect_ =
            D2D1::RectF(annot_zoom_in_btn_.bounds.left - gap - 56.0f * s, annot_toolbar_.top,
                        annot_zoom_in_btn_.bounds.left - gap, annot_toolbar_.bottom);
        annot_zoom_out_btn_.bounds =
            D2D1::RectF(annot_zoom_label_rect_.left - gap - bh, annot_toolbar_.top,
                        annot_zoom_label_rect_.left - gap, annot_toolbar_.bottom);
        annot_zoom_fit_btn_.bounds =
            D2D1::RectF(annot_zoom_out_btn_.bounds.left - gap - bh, annot_toolbar_.top,
                        annot_zoom_out_btn_.bounds.left - gap, annot_toolbar_.bottom);
    }
    float y = video_rect_.bottom + z.space_sm() * s;
    // Inset by the handle's half-width so a handle at either end stays inside the panel.
    const float inset = z.space_sm() * s;
    timeline_rect_ = D2D1::RectF(bounds.left + inset, y, bounds.right - inset, y + z.control() * s);
    y = timeline_rect_.bottom;

    const float bh = z.control() * s;
    const float cy = y + (ControlsDip(z) * s - bh) * 0.5f;
    const float gap_xs = z.space_xs() * s;
    play_btn_.bounds = D2D1::RectF(bounds.left, cy, bounds.left + bh, cy + bh);
    const float vol_w = volume_.Measure(LayoutConstraints{}, ctx).width;
    volume_.bounds = D2D1::RectF(play_btn_.bounds.right + gap_xs, cy, play_btn_.bounds.right + gap_xs + vol_w, cy + bh);
    UpdateActionLabels();

    // Actions right-aligned, measured so a label never clips.
    float x = bounds.right;
    for (Control* b : std::initializer_list<Control*>{&delete_btn_, &show_btn_, &copy_btn_, &save_split_}) {
        const float w = b->Measure(LayoutConstraints{}, ctx).width;
        b->bounds = D2D1::RectF(x - w, cy, x, cy + bh);
        x -= w + z.space_sm() * s;
    }
    {  // A running export: Cancel takes Copy's slot (Copy is disabled then), right-aligned in it.
        const float w = cancel_export_btn_.Measure(LayoutConstraints{}, ctx).width;
        cancel_export_btn_.bounds = D2D1::RectF(copy_btn_.bounds.right - w, cy, copy_btn_.bounds.right, cy + bh);
    }
    // Track chips after the time readout, then the speed, as far as the action buttons leave room.
    // Speed gives way first: a chip changes what gets saved, speed is only the preview.
    {
        while (track_chips_.size() < track_names_.size()) {
            const size_t i = track_chips_.size();
            auto chip = std::make_unique<ToggleChipControl>();
            chip->on_change = [this, i](bool on) {
                if (i >= track_on_.size()) return;
                track_on_[i] = on;
                if (player_) player_->SetAudioTrackEnabled(i, on);
                UpdateActionLabels();
                if (host_) host_->RequestRepaint();
            };
            track_chips_.push_back(std::move(chip));
        }
        track_chips_.resize(track_names_.size());
        // The readout's widest form for this clip, so a short clip doesn't reserve room for an
        // hour-long one. Every digit becomes 0: digit widths differ. Length not known yet: assume long.
        const double known = selected_ >= 0 ? clips_[selected_].duration_s : 0.0;
        const double readout_dur = known > 0 ? known : (player_ ? player_->Duration() : 0.0);
        std::wstring readout = readout_dur > 0 ? FormatPrecise(readout_dur) + L" / " + FormatDuration(readout_dur)
                                               : std::wstring(L"00:00.00 / 00:00");
        for (wchar_t& c : readout)
            if (c >= L'0' && c <= L'9') c = L'0';
        float tx = volume_.bounds.right + z.space_md() * s + t.MeasureText(t.Font(TypeRole::Body), readout).width +
                   z.space_md() * s;
        const float limit = save_split_.bounds.left - z.space_sm() * s;
        const float speed_w = speed_select_.Measure(LayoutConstraints{}, ctx).width;
        bool fits = true;
        for (size_t i = 0; i < track_chips_.size(); ++i) {
            ToggleChipControl& chip = *track_chips_[i];
            chip.label = Tr(track_names_[i]);
            chip.icon = track_names_[i].find(L"Mic") != std::wstring::npos ? IconType::Mic : IconType::Volume;
            chip.on = track_on_[i];
            const float w = chip.Measure(LayoutConstraints{}, ctx).width;
            fits = fits && tx + w <= limit;
            chip.visible = fits;
            chip.bounds = D2D1::RectF(tx, cy, tx + w, cy + bh);
            if (fits) tx += w + z.space_xs() * s;
        }
        speed_select_.visible = tx + speed_w <= limit;
        speed_select_.bounds = D2D1::RectF(tx, cy, tx + speed_w, cy + bh);
        const double rate = player_ ? player_->Rate() : 1.0;
        for (int i = 0; i < static_cast<int>(std::size(kPreviewRates)); ++i)
            if (kPreviewRates[i] == rate) speed_select_.selected = i;
    }
    store_btn_.visible = needs_extension_.has_value();
    const D2D1_SIZE_F sb = store_btn_.Measure(LayoutConstraints{}, ctx);
    const float scx = (video_rect_.left + video_rect_.right) * 0.5f;
    const float scy = (video_rect_.top + video_rect_.bottom) * 0.5f + LineHeight(TypeRole::Body) * s + z.space_md() * s;
    store_btn_.bounds = D2D1::RectF(scx - sb.width * 0.5f, scy, scx + sb.width * 0.5f, scy + sb.height);

    // Shortcuts card, right of the player card: every row is also a button.
    const float cw = 224.0f * s, gap = 20.0f * s;
    keys_card_ = D2D1::RectF(card_rect_.right + gap, card_rect_.top, card_rect_.right + gap + cw, card_rect_.bottom);
}

void ClipsScreen::DrawAnnotOverlays(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& dst,
                                     float img_w, float img_h) {
    {
        const int sel = annot_resize_idx_ >= 0 ? annot_resize_idx_
                          : annot_move_idx_ >= 0 ? annot_move_idx_
                          : (!annot_dragging_ && annot_hover_ >= 0) ? annot_hover_
                          : annot_selected_;
        if (sel >= 0 && sel < static_cast<int>(annotations_.size())) {
            const Annotation& sa = annotations_[static_cast<size_t>(sel)];
            const bool on_this_frame = selected_ < 0 || clips_[selected_].image || sa.at_frame < 0 ||
                                       sa.at_frame == CurrentFrame() || annot_move_idx_ == sel ||
                                       annot_resize_idx_ == sel;
            if (on_this_frame)
                DrawAnnotSelection(dc, theme, dst, static_cast<float>(img_w),
                                   static_cast<float>(img_h), sa);
        }
    }
    if (annot_typing_ && last_theme_) {
        // The text box being typed into: border, live text and corner handles at the
        // anchor, sized by the font the mark will be committed with.
        const float sx = (dst.right - dst.left) / (std::max)(1.0f, static_cast<float>(img_w));
        const float sy = (dst.bottom - dst.top) / (std::max)(1.0f, static_cast<float>(img_h));
        const float font_screen = annot_text_font_img_ * sx;
        const D2D1_POINT_2F at{dst.left + annot_text_anchor_.x * sx, dst.top + annot_text_anchor_.y * sy};
        float text_w = static_cast<float>(annot_typing_text_.size()) * font_screen * 0.58f;
        float text_h = font_screen * 1.1f;
        IDWriteTextFormat* fmt = TextFormatFor(font_screen);
        ComPtr<IDWriteTextLayout> layout;
        if (fmt && SUCCEEDED(last_theme_->dwrite->CreateTextLayout(
                       annot_typing_text_.c_str(), static_cast<UINT32>(annot_typing_text_.size()), fmt,
                       4096.0f, 4096.0f, &layout))) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                text_w = tm.width;
                text_h = tm.height;
            }
        }
        const float pad = 2.0f * s_;
        const D2D1_RECT_F box = D2D1::RectF(at.x - pad, at.y - pad * 0.6f,
                                            at.x + (std::max)(text_w, font_screen * 1.2f) + pad,
                                            at.y + text_h + pad * 0.6f);
        const paint::Paint p{dc, theme, s_};
        dc->DrawRectangle(box, p.B(theme.color.accent).Get(), 1.5f * s_);
        const float hr = 5.0f * s_;  // small dots: the stroke/edges stay readable underneath
        const D2D1_POINT_2F corners[4] = {D2D1::Point2F(box.left, box.top), D2D1::Point2F(box.right, box.top),
                                          D2D1::Point2F(box.left, box.bottom), D2D1::Point2F(box.right, box.bottom)};
        for (const D2D1_POINT_2F& hp : corners) {
            dc->FillEllipse(D2D1::Ellipse(hp, hr, hr), p.B(D2D1::ColorF(1, 1, 1, 1)).Get());
            dc->DrawEllipse(D2D1::Ellipse(hp, hr, hr), p.B(theme.color.accent).Get(), 2.0f * s_);
        }
        if (layout && !annot_typing_text_.empty())
            dc->DrawTextLayout(at, layout.Get(), p.B(AnnotColor()).Get());
        const float caret_x = at.x + text_w + 1.0f * s_;
        dc->DrawLine(D2D1::Point2F(caret_x, at.y), D2D1::Point2F(caret_x, at.y + text_h),
                     p.B(theme.color.accent).Get(), 1.5f * s_);
    }
}

void ClipsScreen::DrawAnnotToolbar(ID2D1DeviceContext* dc, const Theme& theme, float s) {
    const paint::Paint p{dc, theme, s};
    const ColorRoles& c = theme.color;
    const Sizes& z = theme.size;
    // The markup toolbar (Layout placed it above the video): tools, colours, undo, save.
    for (size_t i = 0; i < tool_btns_.size(); ++i) {
        IconButtonControl& b = *tool_btns_[i];
        if (tool_ == static_cast<AnnotTool>(i + 1)) p.Fill(b.bounds, z.radius_inner() * s, c.accent_soft);
        b.Draw(dc, theme, s);
    }
    if (tool_ != AnnotTool::None) {
        const int   idx     = static_cast<int>(tool_) - 1;
        const float cy      = (annot_options_rect_.top + annot_options_rect_.bottom) * 0.5f;
        const float label_h = LineHeight(TypeRole::Caption) * s;
        p.Text(Tr(L"Size"), TypeRole::Caption,
               D2D1::RectF(annot_options_rect_.left, cy - label_h * 0.5f,
                           annot_options_rect_.left + 56.0f * s, cy + label_h * 0.5f),
               c.text2);
        const float frac = (kAnnotToolRanges[idx].hi > kAnnotToolRanges[idx].lo)
                               ? (std::clamp)((annot_sizes_[idx] - kAnnotToolRanges[idx].lo) /
                                                  (kAnnotToolRanges[idx].hi - kAnnotToolRanges[idx].lo),
                                              0.0f, 1.0f)
                               : 0.0f;
        const float hx = annot_slider_rect_.left + frac * (annot_slider_rect_.right - annot_slider_rect_.left);
        p.Fill(annot_slider_rect_, 2.0f * s, c.HoverLayer(2.0f));
        if (hx > annot_slider_rect_.left)
            p.Fill(D2D1::RectF(annot_slider_rect_.left, annot_slider_rect_.top, hx, annot_slider_rect_.bottom),
                   2.0f * s, c.accent);
        p.Circle(hx, cy, 7.0f * s, D2D1::ColorF(1, 1, 1, 1));
        p.Circle(hx, cy, 4.5f * s, c.accent);
        const float colors_x = annot_slider_rect_.right + z.space_lg() * s;
        p.Text(Tr(L"Colors"), TypeRole::Caption,
               D2D1::RectF(colors_x, cy - label_h * 0.5f, colors_x + 64.0f * s, cy + label_h * 0.5f), c.text2);
        for (size_t i = 0; i < annot_dot_rects_.size() && i < kAnnotColorCount; ++i) {
            const D2D1_RECT_F& r = annot_dot_rects_[i];
            const float cx = (r.left + r.right) * 0.5f, cyy = (r.top + r.bottom) * 0.5f, rad = (r.right - r.left) * 0.5f;
            p.Circle(cx, cyy, rad, kAnnotColors[i]);
            if (static_cast<int>(i) == annot_color_idx_)
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cyy), rad + 2.5f * s, rad + 2.5f * s),
                                p.B(c.accent).Get(), 2.0f * s);
        }
        {  // The custom-colour dot: filled with the last pick, a plus on top.
            const D2D1_RECT_F& r = annot_custom_rect_;
            const float cx = (r.left + r.right) * 0.5f, cyy = (r.top + r.bottom) * 0.5f, rad = (r.right - r.left) * 0.5f;
            p.Circle(cx, cyy, rad, annot_custom_color_);
            const D2D1_COLOR_F& cc = annot_custom_color_;
            const float lum = 0.299f * cc.r + 0.587f * cc.g + 0.114f * cc.b;
            const D2D1_COLOR_F ink = lum > 0.55f ? D2D1::ColorF(0, 0, 0, 1) : D2D1::ColorF(1, 1, 1, 1);
            const float arm = rad * 0.45f;
            p.Line(cx - arm, cyy, cx + arm, cyy, ink);
            p.Line(cx, cyy - arm, cx, cyy + arm, ink);
            if (annot_color_idx_ >= static_cast<int>(kAnnotColorCount))
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cyy), rad + 2.5f * s, rad + 2.5f * s),
                                p.B(c.accent).Get(), 2.0f * s);
        }
    }
    annot_undo_btn_.enabled = annot_move_done_idx_ >= 0 ||
        std::any_of(annotations_.begin(), annotations_.end(), [this](const Annotation& a) {
            return selected_ < 0 || clips_[selected_].image || a.at_frame < 0 ||
                   a.at_frame == CurrentFrame();
        });
    annot_undo_btn_.Draw(dc, theme, s);
    annot_save_btn_.enabled = true;  // always saves on the click, marks or no marks
    annot_save_btn_.Draw(dc, theme, s);
    annot_zoom_out_btn_.Draw(dc, theme, s);
    annot_zoom_in_btn_.Draw(dc, theme, s);
    annot_zoom_fit_btn_.Draw(dc, theme, s);
    {
        const int pct = static_cast<int>(annot_zoom_ * 100.0f + 0.5f);
        p.Text(std::to_wstring(pct) + L"%", TypeRole::Caption, annot_zoom_label_rect_, c.text2,
               {TextAlign::Center});
    }
}
void ClipsScreen::Draw(ID2D1DeviceContext* dc, const Theme& theme, float dpi_scale) {

    const float s = dpi_scale;
    last_dc_    = dc;      // for SaveAnnotatedImage's composite (same device/context)
    last_theme_ = &theme;
    const paint::Paint p{dc, theme, s};
    const ColorRoles& c = theme.color;
    const Sizes& z = theme.size;
    {
        const float r = z.radius_panel() * s;
        p.Fill(card_rect_, r, c.panel);
        p.CardEdge(card_rect_, r);
    }

    if (selected_ < 0) {
        const std::vector<int> vis = Visible();
        uint64_t total = 0;
        for (const auto& clip : clips_) total += clip.bytes;
        const float text_r = (sort_select_.visible ? sort_select_.bounds.left : open_folder_btn_.bounds.left) - z.space_sm() * s;
        const float title_b = bounds_.top + LineHeight(TypeRole::Title) * s;
        p.Text(Tr(L"Library"), TypeRole::Title, D2D1::RectF(bounds_.left, bounds_.top, text_r, title_b), c.text);
        // A tile menu's result (Copied, Couldn't delete) stands in for the count while it lasts.
        const bool status = !status_.empty() && motion::NowMs() < status_until_;
        const std::wstring sub = status ? status_
                                 : loading_ && clips_.empty()
                                     ? std::wstring(Tr(L"Looking for clips…"))
                                     : ombra::TrNF(clips_.size(), L"{0} clip · {1}", L"{0} clips · {1}",
                                                   {std::to_wstring(clips_.size()), FormatBytes(total)});
        p.Text(sub, TypeRole::Caption, D2D1::RectF(bounds_.left, title_b, text_r, title_b + LineHeight(TypeRole::Caption) * s),
               status ? c.text2 : c.text3);
        open_folder_btn_.Draw(dc, theme, s);
        sort_select_.Draw(dc, theme, s);

        filter_chips_.Draw(dc, theme, s);

        if (clips_.empty() && !loading_) {
            const float cy = paint::Cy(grid_rect_);
            const float icon = z.space_xxl() * s;
            DrawIcon(dc, theme, IconType::Library, (bounds_.left + bounds_.right) * 0.5f, cy - icon, icon, p.B(c.text3).Get());
            const float lb = LineHeight(TypeRole::Label) * s;
            p.Text(Tr(L"No clips yet"), TypeRole::Label, D2D1::RectF(bounds_.left, cy, bounds_.right, cy + lb), c.text, {TextAlign::Center});
            p.Text(Tr(L"Saved replays show up here."), TypeRole::Caption,
                   D2D1::RectF(bounds_.left, cy + lb, bounds_.right, cy + lb + LineHeight(TypeRole::Caption) * s), c.text3,
                   {TextAlign::Center});
            bar_.Place(0, 0, 0, 0, 0, 0);  // no grid, no bar
            return;
        }

        // Tiles as the Capture page's: raised, a hairline edge, the hover layer; the picture inset.
        const float tpad = z.space_sm() * s;
        for (const auto& b : run_cancel_btns_) b->visible = false;  // DrawRun shows those it places
        dc->PushAxisAlignedClip(grid_rect_, D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t i = 0; i < vis.size() && i < tile_rects_.size(); ++i) {
            D2D1_RECT_F r = tile_rects_[i];
            r.top -= scroll_y_;
            r.bottom -= scroll_y_;
            if (r.bottom < grid_rect_.top || r.top > grid_rect_.bottom) continue;
            ClipEntry& clip = clips_[vis[i]];
            const float rad = z.radius_card() * s;
            p.Fill(r, rad, c.raised);
            if (static_cast<int>(i) == hover_tile_) p.Fill(r, rad, c.HoverLayer());
            p.Stroke(r, rad, c.line_strong);
            if (IsGridSelected(clip.path)) {
                const float inset = 1.5f * s_;
                p.Fill(r, rad, c.accent_soft);
                dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(r.left + inset, r.top + inset, r.right - inset, r.bottom - inset),
                                      rad, rad),
                    p.B(c.accent).Get(), 2.0f * s_);
            }

            const D2D1_RECT_F thumb = D2D1::RectF(r.left + tpad, r.top + tpad, r.right - tpad,
                                                  r.top + tpad + (r.right - r.left - 2.0f * tpad) * 9.0f / 16.0f);
            const float ir = z.radius_control() * s;
            p.Fill(thumb, ir, c.panel);
            if (!clip.thumb && !clip.thumb_bgra.empty()) {
                const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                dc->CreateBitmap(D2D1::SizeU(clip.thumb_w, clip.thumb_h), clip.thumb_bgra.data(), clip.thumb_w * 4, &props, &clip.thumb);
                clip.thumb_bgra.clear();
                clip.thumb_bgra.shrink_to_fit();
            }
            if (clip.thumb) {
                // Cover the 16:9 box (crop, never letterbox): a thumbnail of another shape still fills it.
                const D2D1_SIZE_F bs = clip.thumb->GetSize();
                const float bw = thumb.right - thumb.left, bh = thumb.bottom - thumb.top;
                const float k = (std::max)(bw / bs.width, bh / bs.height);
                const float dw = bs.width * k, dh = bs.height * k;
                const D2D1_RECT_F dst = D2D1::RectF(thumb.left + (bw - dw) * 0.5f, thumb.top + (bh - dh) * 0.5f,
                                                    thumb.left + (bw + dw) * 0.5f, thumb.top + (bh + dh) * 0.5f);
                ComPtr<ID2D1RoundedRectangleGeometry> clip_geo;
                ComPtr<ID2D1Factory> factory;
                dc->GetFactory(&factory);
                factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(thumb, ir, ir), &clip_geo);
                ComPtr<ID2D1Layer> layer;
                dc->CreateLayer(&layer);
                dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip_geo.Get()), layer.Get());
                dc->DrawBitmap(clip.thumb.Get(), dst, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
                dc->PopLayer();
            } else if (!RunOn(clip)) {  // a run's text takes the middle
                DrawIcon(dc, theme, IconType::Film, (thumb.left + thumb.right) * 0.5f, paint::Cy(thumb), z.space_xl() * s, p.B(c.text3).Get());
            }
            if (const ClipAddonRun* run = RunOn(clip)) {
                DrawRun(dc, theme, thumb, *run, static_cast<size_t>(run - runs_.data()));
            } else if (clip.duration_s > 0.0) {
                // Over the picture in either theme: a dark scrim with white text, not a theme colour.
                const std::wstring d = FormatDuration(clip.duration_s);
                const float bw = p.TextW(d, TypeRole::Caption) + 2.0f * z.space_xs() * s;
                const float bh = LineHeight(TypeRole::Caption) * s + z.space_xxs() * s;
                const float m = z.space_xs() * s;
                const D2D1_RECT_F badge = D2D1::RectF(thumb.right - m - bw, thumb.bottom - m - bh, thumb.right - m, thumb.bottom - m);
                p.Fill(badge, z.radius_inner() * s, D2D1::ColorF(0, 0, 0, 0.72f));
                p.Text(d, TypeRole::Caption, badge, D2D1::ColorF(1, 1, 1, 1), {TextAlign::Center});
            }
            {  // Kind badge, top-right over the picture: a clip or a screenshot, at a glance.
                const std::wstring label = clip.image ? Tr(L"Screenshot") : Tr(L"Clip");
                const float bh = LineHeight(TypeRole::Caption) * s + z.space_xxs() * s;
                const float m  = z.space_xs() * s;
                const float ic = LineHeight(TypeRole::Caption) * s * 0.8f;
                const float bw = p.TextW(label, TypeRole::Caption) + 2.0f * z.space_xs() * s + ic + z.space_xxs() * s;
                const D2D1_RECT_F badge =
                    D2D1::RectF(thumb.right - m - bw, thumb.top + m, thumb.right - m, thumb.top + m + bh);
                p.Fill(badge, z.radius_inner() * s, D2D1::ColorF(0, 0, 0, 0.72f));
                DrawIcon(dc, theme, clip.image ? IconType::Camera : IconType::Film,
                         badge.left + z.space_xs() * s + ic * 0.5f, paint::Cy(badge), ic,
                         p.B(D2D1::ColorF(1, 1, 1, 1)).Get());
                p.Text(label, TypeRole::Caption,
                       D2D1::RectF(badge.left + z.space_xs() * s + ic + z.space_xxs() * s, badge.top,
                                   badge.right - z.space_xxs() * s, badge.bottom),
                       D2D1::ColorF(1, 1, 1, 1), {TextAlign::Leading});
            }
            const float tx = r.left + tpad, my = thumb.bottom + z.space_sm() * s;
            const float lb = LineHeight(TypeRole::Label) * s;
            p.Text(TitleOf(clip), TypeRole::Label, D2D1::RectF(tx, my, r.right - tpad, my + lb), c.text, {TextAlign::Leading, false, true});
            p.Text(CaptionOf(clip, FormatWhen(clip.written) + L"  ·  " + FormatBytes(clip.bytes)), TypeRole::Caption,
                   D2D1::RectF(tx, my + lb, r.right - tpad, my + lb + LineHeight(TypeRole::Caption) * s), c.text3,
                   {TextAlign::Leading, false, true});
        }
        if (marquee_drag_) {
            const D2D1_RECT_F mr = D2D1::RectF((std::min)(marquee_start_.x, marquee_cur_.x),
                                               (std::min)(marquee_start_.y, marquee_cur_.y),
                                               (std::max)(marquee_start_.x, marquee_cur_.x),
                                               (std::max)(marquee_start_.y, marquee_cur_.y));
            p.Fill(mr, 0.0f, D2D1::ColorF(c.accent.r, c.accent.g, c.accent.b, 0.20f));
            dc->DrawRectangle(mr, p.B(c.accent).Get(), 1.0f * s_);
        }
        dc->PopAxisAlignedClip();

        // Scrollbar when the grid overflows, centred in the card padding beside it; that strip
        // takes presses.
        const float half = z.card_padding() * s * 0.5f;
        p.ScrollThumb(grid_rect_.right + half, grid_rect_.top, grid_rect_.bottom - grid_rect_.top, content_h_, scroll_y_);
        bar_.Place(grid_rect_.right + half, grid_rect_.top, grid_rect_.bottom - grid_rect_.top, content_h_,
                   z.control_xs() * s, half);
        {  // the shortcuts card, same spot as the player's: library rows while browsing
            keys_card_.bottom = KeysCardFlow(dc, theme, s, false);
            const float r = z.radius_panel() * s;
            p.Fill(keys_card_, r, c.panel);
            p.CardEdge(keys_card_, r);
            KeysCardFlow(dc, theme, s, true);
        }
        return;
    }

    // ---- player
    const ClipEntry& clip = clips_[selected_];
    const float lb = LineHeight(TypeRole::Label) * s;
    const D2D1_RECT_F title_r = D2D1::RectF(bounds_.left, bounds_.top, close_btn_.bounds.left - z.space_sm() * s, bounds_.top + lb);
    p.Text(TitleOf(clip), TypeRole::Label, title_r, c.text, {TextAlign::Leading, false, true});
    p.Text(CaptionOf(clip, FormatWhen(clip.written) + L"  ·  " + FormatBytes(clip.bytes) + L"  ·  " +
                               std::filesystem::path(clip.path).filename().wstring()),
           TypeRole::Caption, D2D1::RectF(title_r.left, title_r.bottom, title_r.right, title_r.bottom + LineHeight(TypeRole::Caption) * s),
           c.text3, {TextAlign::Leading, false, true});
    close_btn_.Draw(dc, theme, s);

    const float rad = z.radius_card() * s;
    p.Fill(video_rect_, rad, D2D1::ColorF(0, 0, 0, 1));
    if (clip.image) {
        // A screenshot: the full-size decode as the picture (built once from image_bgra,
        // which LoadDetails filled), cover-fit like a video frame. No timeline or transport
        // below it -- just the file actions (copy/show/delete) at their usual bounds.
        if (!image_bitmap_ && !clip.image_bgra.empty()) {
            const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            ComPtr<ID2D1Bitmap1> bmp;
            if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(clip.image_w, clip.image_h), clip.image_bgra.data(),
                                           clip.image_w * 4, &props, &bmp)))
                image_bitmap_ = bmp;  // bytes freed in CloseClip (clip is const here)
        }
        const float bw = video_rect_.right - video_rect_.left, bh = video_rect_.bottom - video_rect_.top;
        auto cover_dst = [&](ID2D1Bitmap1* bmp) {
            const D2D1_SIZE_F bs = bmp->GetSize();
            const float k = (std::min)(bw / bs.width, bh / bs.height);
            const float dw = bs.width * k, dh = bs.height * k;
            return D2D1::RectF(video_rect_.left + (bw - dw) * 0.5f, video_rect_.top + (bh - dh) * 0.5f,
                               video_rect_.left + (bw + dw) * 0.5f, video_rect_.top + (bh + dh) * 0.5f);
        };
        if (image_bitmap_) {
            // Zoom/pan live in ImageCoverDst; the picture (and its marks) clip to the box.
            const D2D1_RECT_F dst = ImageCoverDst();
            dc->PushAxisAlignedClip(video_rect_, D2D1_ANTIALIAS_MODE_ALIASED);
            dc->DrawBitmap(image_bitmap_.Get(), dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            DrawAnnotations(dc, theme, dst, static_cast<float>(clip.image_w), static_cast<float>(clip.image_h));
            DrawAnnotOverlays(dc, theme, dst, static_cast<float>(clip.image_w), static_cast<float>(clip.image_h));
            dc->PopAxisAlignedClip();
        } else if (clip.thumb) {
            dc->DrawBitmap(clip.thumb.Get(), cover_dst(clip.thumb.Get()), 1.0f,
                           D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else
            DrawIcon(dc, theme, IconType::Film, (video_rect_.left + video_rect_.right) * 0.5f, paint::Cy(video_rect_),
                     z.space_xl() * s, p.B(c.text3).Get());
        DrawAnnotToolbar(dc, theme, s);
        for (ButtonControl* b : {&copy_btn_, &show_btn_, &delete_btn_}) b->Draw(dc, theme, s);
        if (!status_.empty() && motion::NowMs() < status_until_) {
            const float y = play_btn_.bounds.bottom + z.space_sm() * s;
            p.Text(status_, TypeRole::Caption,
                   D2D1::RectF(bounds_.left, y, bounds_.right, y + LineHeight(TypeRole::Caption) * s), c.text2);
        }
        {  // the shortcuts card, same spot as the player's: image rows while a still is open
            keys_card_.bottom = KeysCardFlow(dc, theme, s, false);
            const float r = z.radius_panel() * s;
            p.Fill(keys_card_, r, c.panel);
            p.CardEdge(keys_card_, r);
            KeysCardFlow(dc, theme, s, true);
        }
        return;
    }
    const ClipPlayer::State st = player_ ? player_->GetState() : ClipPlayer::State::Failed;
    if (player_ && player_->Frame() && st == ClipPlayer::State::Ready) {
        if (!frame_bitmap_ || frame_bitmap_generation_ != player_->FrameGeneration()) {
            frame_bitmap_.Reset();
            ComPtr<IDXGISurface> surface;
            if (SUCCEEDED(player_->Frame()->QueryInterface(IID_PPV_ARGS(&surface)))) {
                const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                dc->CreateBitmapFromDxgiSurface(surface.Get(), &props, &frame_bitmap_);
            }
            frame_bitmap_generation_ = player_->FrameGeneration();
        }
        if (frame_bitmap_) {
            const D2D1_SIZE_F bs = frame_bitmap_->GetSize();
            const D2D1_RECT_F dst = AnnotMediaDst();  // fit + zoom/pan, shared with the markup math
            dc->PushAxisAlignedClip(video_rect_, D2D1_ANTIALIAS_MODE_ALIASED);
            // High-quality cubic for the one remaining scale (native frame texture -> panel):
            // bilinear downscaling of screen text turns mushy; cubic keeps edges crisp.
            dc->DrawBitmap(frame_bitmap_.Get(), dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            DrawAnnotations(dc, theme, dst, bs.width, bs.height, CurrentFrame());
            DrawAnnotOverlays(dc, theme, dst, bs.width, bs.height);
            dc->PopAxisAlignedClip();
        }
        DrawAnnotToolbar(dc, theme, s);  // the same markup row as on a still
    } else {
        // On the black video box in either theme: light text, not a theme colour.
        std::wstring msg;
        if (export_.active && export_.replace) msg = Tr(L"Replacing the original…");
        else if (needs_extension_ == ombra::VideoCodec::HEVC)
            msg = Tr(L"This clip is HEVC. Windows plays it with Microsoft's HEVC Video Extensions.");
        else if (needs_extension_) msg = Tr(L"This clip is AV1. Windows plays it with Microsoft's free AV1 Video Extension.");
        else if (!player_) msg = Tr(L"Preview isn't available on this graphics device.");
        else if (player_->PreparingPreview()) msg = Tr(L"Preparing a preview…");
        else if (st == ClipPlayer::State::Failed) {
            // clip_player.cpp's two: "Playback stopped with an error", "This clip can't be played (error N, 0x...)".
            const std::wstring& e = player_->Error();
            const std::wstring head = N_(L"This clip can't be played");
            msg = e.rfind(head, 0) == 0 ? Tr(head) + e.substr(head.size()) : Tr(e);
        } else msg = Tr(L"Loading…");
        const float cy = paint::Cy(video_rect_), m = z.space_lg() * s;
        p.Text(msg, TypeRole::Body, D2D1::RectF(video_rect_.left + m, cy - LineHeight(TypeRole::Body) * s, video_rect_.right - m, cy),
               D2D1::ColorF(1, 1, 1, 0.75f), {TextAlign::Center});
        if (needs_extension_) store_btn_.Draw(dc, theme, s);
    }

    // Timeline: kept range, keyframe ticks, trim handles, playhead.
    const double dur = clip.duration_s > 0 ? clip.duration_s : (player_ ? player_->Duration() : 0.0);
    const float tcy = paint::Cy(timeline_rect_);
    const float th = 3.0f * s;
    const D2D1_RECT_F track = D2D1::RectF(timeline_rect_.left, tcy - th, timeline_rect_.right, tcy + th);
    p.Fill(track, th, c.HoverLayer(2.0f));
    if (dur > 0.0) {
        const float x_in = TimelineX(trim_in_), x_out = TimelineX(trim_out_);
        p.Fill(D2D1::RectF(x_in, track.top, x_out, track.bottom), 0.0f, c.accent_line);
        float last_x = -1e9f;
        for (double k : clip.keyframes_s) {
            const float x = TimelineX(k);
            if (x - last_x < 6.0f * s) continue;
            p.Line(x, track.bottom + th, x, track.bottom + th + z.space_xs() * s, c.text_off, 1.0f);
            last_x = x;
        }
        DrawMarkers(dc, theme, track);
        const float hw = z.space_xs() * s;
        for (float hx : {x_in, x_out}) {
            const D2D1_RECT_F h = D2D1::RectF(hx - hw, timeline_rect_.top + hw, hx + hw, timeline_rect_.bottom - hw);
            p.Fill(h, z.radius_inner() * s, c.accent);
            p.Line(hx, h.top + 2.0f * hw, hx, h.bottom - 2.0f * hw, c.on_accent, 1.0f);
        }
        const double pos = drag_ == Drag::Scrub ? scrub_target_ : (player_ ? player_->Position() : 0.0);
        p.Circle(TimelineX(pos), tcy, 6.0f * s, c.text);
    }

    // Transport and actions.
    play_btn_.icon = player_ && player_->Playing() ? IconType::Pause : IconType::Play;
    play_btn_.enabled = player_ && st == ClipPlayer::State::Ready;
    play_btn_.Draw(dc, theme, s);

    // Volume: one level for every track (the engine has no per-track volume).
    volume_.value = player_ ? player_->Volume() : 1.0;
    volume_.muted = player_ && player_->Muted();
    volume_.enabled = play_btn_.enabled;
    volume_.Draw(dc, theme, s);

    // Paused, the readout shows hundredths: a frame step has to visibly move it.
    const bool paused = player_ && !player_->Playing() && fps_ > 0.0;
    const double pos = drag_ == Drag::Scrub ? scrub_target_
                       : paused              ? CurrentFrame() / fps_
                                             : (player_ ? player_->Position() : 0.0);
    p.Text((paused ? FormatPrecise(pos) : FormatDuration(pos)) + L" / " + FormatDuration(dur), TypeRole::Body,
           D2D1::RectF(volume_.bounds.right + z.space_md() * s, play_btn_.bounds.top, save_split_.bounds.left, play_btn_.bounds.bottom),
           c.text);

    for (const auto& chip : track_chips_) {
        chip->enabled = play_btn_.enabled;
        chip->Draw(dc, theme, s);
    }
    speed_select_.enabled = play_btn_.enabled;
    speed_select_.Draw(dc, theme, s);

    const bool exporting = export_.active;
    save_split_.enabled = (Trimmed() || TracksOff()) && !busy_ && !exporting;
    copy_btn_.enabled = !busy_ && !exporting;
    delete_btn_.enabled = !exporting;
    save_split_.visible = copy_btn_.visible = !exporting;
    cancel_export_btn_.visible = exporting;
    cancel_export_btn_.enabled = exporting && !export_.finishing;
    const uint32_t pct = export_.total ? export_.done * 100 / export_.total : 0;
    if (exporting) {
        // Save becomes a bar that fills as the frames are encoded; timeline fill read as playback
        // and shrank with the kept range.
        const D2D1_RECT_F bar = D2D1::RectF(save_split_.bounds.left, save_split_.bounds.top,
                                            cancel_export_btn_.bounds.left - z.space_sm() * s, save_split_.bounds.bottom);
        const float r = z.radius_inner() * s;
        p.Fill(bar, r, c.accent_soft);
        const float fill_x = bar.left + (bar.right - bar.left) * (export_.total ? static_cast<float>(export_.done) / export_.total : 0.0f);
        if (export_.total) p.Fill(D2D1::RectF(bar.left, bar.top, fill_x, bar.bottom), r, c.accent);
        const std::wstring what = export_.finishing ? std::wstring(Tr(L"Finishing…"))
                                                    : TrF(export_.replace ? L"Replacing {0}%" : L"Saving {0}%", {std::to_wstring(pct)});
        // The label in on_accent over the fill and in text over the rest, so it reads across the edge.
        dc->PushAxisAlignedClip(D2D1::RectF(bar.left, bar.top, fill_x, bar.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
        p.Text(what, TypeRole::Label, bar, c.on_accent, {TextAlign::Center});
        dc->PopAxisAlignedClip();
        dc->PushAxisAlignedClip(D2D1::RectF(fill_x, bar.top, bar.right, bar.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
        p.Text(what, TypeRole::Label, bar, c.text, {TextAlign::Center});
        dc->PopAxisAlignedClip();
        for (ButtonControl* b : {&show_btn_, &delete_btn_, &cancel_export_btn_}) b->Draw(dc, theme, s);
    } else {
        save_split_.Draw(dc, theme, s);
        for (ButtonControl* b : {&copy_btn_, &show_btn_, &delete_btn_}) b->Draw(dc, theme, s);
    }

    // What a save or copy will contain, then (right) the last action's result.
    const float y = play_btn_.bounds.bottom + z.space_sm() * s;
    const float cb = y + LineHeight(TypeRole::Caption) * s;
    std::wstring range = Trimmed() ? TrF(L"Keeps {0} – {1}  ({2})", {FormatDuration(trim_in_), FormatDuration(trim_out_),
                                                                     FormatDuration(trim_out_ - trim_in_)})
                                   : std::wstring(Tr(L"Drag the ends of the timeline to trim"));
    if (!exporting && NeedsReencode())
        range = TrF(L"{0}  ·  starts between keyframes: saving re-encodes", {range});
    p.Text(range, TypeRole::Caption, D2D1::RectF(bounds_.left, y, bounds_.right, cb), c.text3);
    {  // the card is as tall as its rows
        keys_card_.bottom = KeysCardFlow(dc, theme, s, false);
        const float r = z.radius_panel() * s;
        p.Fill(keys_card_, r, c.panel);
        p.CardEdge(keys_card_, r);
        KeysCardFlow(dc, theme, s, true);
    }
    if (TracksOff()) {
        const float x = bounds_.left + p.TextW(range, TypeRole::Caption) + z.space_lg() * s;
        p.Text(TrF(L"Saves and copies leave out: {0}", {OffTrackNames()}), TypeRole::Caption, D2D1::RectF(x, y, bounds_.right, cb), c.warning);
    }
    if (!status_.empty() && motion::NowMs() < status_until_) {
        const float tw = p.TextW(status_, TypeRole::Caption);
        p.Text(status_, TypeRole::Caption, D2D1::RectF(bounds_.right - tw - 1.0f, y, bounds_.right, cb), c.text2);
    }
}

float ClipsScreen::TimelineX(double seconds) const {
    const double dur = selected_ >= 0 ? clips_[selected_].duration_s : 0.0;
    if (dur <= 0.0) return timeline_rect_.left;
    const double f = std::clamp(seconds / dur, 0.0, 1.0);
    return timeline_rect_.left + static_cast<float>(f) * (timeline_rect_.right - timeline_rect_.left);
}

double ClipsScreen::TimelineTime(float x) const {
    const double dur = selected_ >= 0 ? clips_[selected_].duration_s : 0.0;
    const float w = timeline_rect_.right - timeline_rect_.left;
    if (dur <= 0.0 || w <= 0.0f) return 0.0;
    return std::clamp(static_cast<double>((x - timeline_rect_.left) / w), 0.0, 1.0) * dur;
}

std::vector<ClipsScreen::MarkerGroup> ClipsScreen::GroupMarkers(float min_gap) const {
    std::vector<MarkerGroup> out;
    if (selected_ < 0) return out;
    const auto& ms = clips_[selected_].markers;
    float last_x = 0.0f;
    for (int i = 0; i < static_cast<int>(ms.size()); ++i) {
        const float x = TimelineX(ms[i].at_s);
        // A run of markers each close to the one before is one group, drawn where the run starts.
        if (out.empty() || x - last_x >= min_gap) {
            out.push_back({x, i, {i}});
        } else {
            MarkerGroup& g = out.back();
            g.members.push_back(i);
            if (MarkerRank(ms[i]) > MarkerRank(ms[g.lead])) g.lead = i;
        }
        last_x = x;
    }
    return out;
}

void ClipsScreen::DrawMarkers(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& track) {
    const ClipEntry& clip = clips_[selected_];
    // Rebuilt each draw: the clip's markers can be replaced (a save over it) between draws.
    marker_groups_.clear();
    if (clip.markers.empty()) {
        marker_hover_ = -1;
        return;
    }
    const float s = s_;
    const paint::Paint p{dc, theme, s};
    const Sizes& z = theme.size;
    const auto& c = theme.color;
    const auto color_of = [&](const ombra::FileMarker& m) {
        // Outside the kept range: a save leaves it out.
        if (m.at_s < trim_in_ - 1e-3 || m.at_s >= trim_out_) return c.text_off;
        if (m.important) return c.accent_text;
        return ombra::IsOmbraMarkerType(m.type) ? c.text3 : c.text;
    };

    // Icons sit in the band between the timeline's top and the track, so the bar keeps its height.
    const float icon = (z.icon() - 2.0f) * s;
    const float cy = (timeline_rect_.top + track.top) * 0.5f;
    const float count_w = p.TextW(L"9", TypeRole::Caption);
    const float lh = LineHeight(TypeRole::Caption) * s;
    // The target is the icon (and its count), not the run it stands for: a hover there names
    // every member, a click goes to where it is drawn.
    const float half_h = (std::max)(icon, lh) * 0.5f;
    marker_groups_ = GroupMarkers(icon + count_w + z.space_xs() * s);
    if (marker_hover_ >= static_cast<int>(marker_groups_.size())) marker_hover_ = -1;
    for (size_t gi = 0; gi < marker_groups_.size(); ++gi) {
        MarkerGroup& g = marker_groups_[gi];
        const ombra::FileMarker& m = clip.markers[g.lead];
        const D2D1_COLOR_F col = color_of(m);
        const float size = m.important ? icon + z.space_xxs() * s : icon;  // Steam's "more prominent"
        std::wstring n;
        if (g.members.size() > 1) n = g.members.size() > 9 ? L"9+" : std::to_wstring(g.members.size());
        const float x0 = g.x + icon * 0.5f + 1.0f * s;
        const float right = n.empty() ? g.x + size * 0.5f : x0 + p.TextW(n, TypeRole::Caption) + 1.0f;
        const float pad = z.space_xxs() * s;
        g.icon = D2D1::RectF(g.x - size * 0.5f - pad, cy - half_h - pad, right + pad, cy + half_h + pad);
        if (static_cast<int>(gi) == marker_hover_) p.Fill(g.icon, z.radius_control() * s, c.HoverLayer());
        DrawIcon(dc, theme, MarkerIcon(m), g.x, cy, size, p.B(col).Get());
        if (!n.empty())
            p.Text(n, TypeRole::Caption, D2D1::RectF(x0, cy - lh * 0.5f, x0 + p.TextW(n, TypeRole::Caption) + 1.0f, cy + lh * 0.5f), c.text3);
    }
}

std::wstring ClipsScreen::MarkerTooltip(const MarkerGroup& g) const {
    const auto& ms = clips_[selected_].markers;
    constexpr size_t kMaxLines = 6;  // a crowded spot names the first few, then a count
    std::wstring out;
    for (size_t k = 0; k < g.members.size() && k < kMaxLines; ++k) {
        if (g.members[k] >= static_cast<int>(ms.size())) return {};  // drawn from a list since replaced
        const ombra::FileMarker& m = ms[g.members[k]];
        if (!out.empty()) out += L"\n";
        // A type's title is Onset's ("Clip saved", "Kill"); a label is the app's own and stays as written.
        out += m.label.empty() ? Tr(ombra::WideFromUtf8(ombra::MarkerTypeTitle(m.type))) : ombra::WideFromUtf8(m.label);
        // Who placed it, except Onset and the add-ons that come with it, as in MarkerChapterTitle.
        if (!m.app.empty() && !m.bundled && !ombra::IsOmbraMarkerType(m.type)) out += L"  ·  " + ombra::WideFromUtf8(m.app);
        out += L"  " + FormatPrecise(m.at_s);
    }
    if (g.members.size() > kMaxLines) out += L"\n" + ombra::TrNF(g.members.size() - kMaxLines, L"+{0} more", L"+{0} more",
                                                                          {std::to_wstring(g.members.size() - kMaxLines)});
    return out;
}

// ---- input ---------------------------------------------------------------------------------

ClipsScreen::Hit ClipsScreen::HitAt(D2D1_POINT_2F pt) const {
    Hit h;
    if (selected_ < 0) {
        if (!PointIn(grid_rect_, pt)) return h;
        const D2D1_POINT_2F p = D2D1::Point2F(pt.x, pt.y + scroll_y_);
        for (size_t i = 0; i < tile_rects_.size(); ++i) {
            if (PointIn(tile_rects_[i], p)) return {Hit::Tile, static_cast<int>(i)};
        }
        return h;
    }
    if (selected_ >= 0 && clips_[selected_].image) return h;  // no timeline/video hits on a still
    const float grab = 10.0f * s_;
    if (pt.y >= timeline_rect_.top && pt.y <= timeline_rect_.bottom) {
        if (std::abs(pt.x - TimelineX(trim_in_)) <= grab) return {Hit::InHandle, 0};
        if (std::abs(pt.x - TimelineX(trim_out_)) <= grab) return {Hit::OutHandle, 0};
        for (size_t i = 0; i < marker_groups_.size(); ++i)
            if (PointIn(marker_groups_[i].icon, pt)) return {Hit::Marker, static_cast<int>(i)};
        if (pt.x >= timeline_rect_.left - grab && pt.x <= timeline_rect_.right + grab) return {Hit::Timeline, 0};
    }
    if (PointIn(video_rect_, pt)) return {Hit::Video, 0};
    return h;
}

bool ClipsScreen::OnMouseMove(D2D1_POINT_2F pt) {
    pointer_ = pt;
    bool rep = false;
    for (Control* b : Buttons()) rep |= b->OnMouseMove(pt);
    if (marquee_drag_) {
        marquee_cur_ = pt;
        const D2D1_RECT_F mr = D2D1::RectF((std::min)(marquee_start_.x, marquee_cur_.x),
                                           (std::min)(marquee_start_.y, marquee_cur_.y) + scroll_y_,
                                           (std::max)(marquee_start_.x, marquee_cur_.x),
                                           (std::max)(marquee_start_.y, marquee_cur_.y) + scroll_y_);
        std::vector<std::wstring> next = marquee_base_;
        const std::vector<int> vis = Visible();
        for (size_t i = 0; i < vis.size() && i < tile_rects_.size(); ++i) {
            const D2D1_RECT_F& tr = tile_rects_[i];
            const bool intersects = tr.left < mr.right && tr.right > mr.left && tr.top < mr.bottom &&
                                    tr.bottom > mr.top;
            if (!intersects) continue;
            const std::wstring& path = clips_[vis[i]].path;
            if (std::find(next.begin(), next.end(), path) == next.end()) next.push_back(path);
        }
        if (next != grid_selected_paths_) {
            grid_selected_paths_ = std::move(next);
            if (host_) host_->RequestRepaint();
        }
        return true;
    }
    if (selected_ < 0 && bar_.Drag(pt, scroll_y_)) {
        hover_tile_ = -1;
        return true;
    }
    if (annot_slider_drag_) {
        SetAnnotSizeFromX(pt.x);
        if (host_) host_->RequestRepaint();
        return true;
    }
    if (annot_resize_idx_ >= 0 && annot_resize_idx_ < static_cast<int>(annotations_.size()) &&
        selected_ >= 0) {
        Annotation& a = annotations_[static_cast<size_t>(annot_resize_idx_)];
        const D2D1_POINT_2F ip = ToImagePoint(pt);
        const D2D1_SIZE_F ms = AnnotMediaSize();
        const float iw = ms.width, ih = ms.height;
        const int h    = annot_resize_handle_;
        if (a.kind == AnnotTool::Arrow) {
            if (h == 0 && !a.pts.empty())
                a.pts[0] = ip;
            else if (h == 1 && a.pts.size() >= 2)
                a.pts[1] = ip;
        } else if (a.kind == AnnotTool::Rect || a.kind == AnnotTool::Ellipse) {
            if (annot_resize_orig_.size() >= 2 && a.pts.size() >= 2) {
                float x0 = (std::min)(annot_resize_orig_[0].x, annot_resize_orig_[1].x);
                float x1 = (std::max)(annot_resize_orig_[0].x, annot_resize_orig_[1].x);
                float y0 = (std::min)(annot_resize_orig_[0].y, annot_resize_orig_[1].y);
                float y1 = (std::max)(annot_resize_orig_[0].y, annot_resize_orig_[1].y);
                switch (h) {
                    case 0: x0 = ip.x; y0 = ip.y; break;
                    case 1: y0 = ip.y; break;
                    case 2: x1 = ip.x; y0 = ip.y; break;
                    case 3: x0 = ip.x; break;
                    case 4: x1 = ip.x; break;
                    case 5: x0 = ip.x; y1 = ip.y; break;
                    case 6: y1 = ip.y; break;
                    default: x1 = ip.x; y1 = ip.y; break;
                }
                a.pts[0] = D2D1::Point2F(x0, y0);
                a.pts[1] = D2D1::Point2F(x1, y1);
            }
        } else if (a.kind == AnnotTool::Text) {
            Annotation oa;
            oa.kind  = AnnotTool::Text;
            oa.pts   = annot_resize_orig_;
            oa.text  = a.text;
            oa.width = annot_resize_orig_width_;
            const D2D1_RECT_F ob = AnnotBBox(oa, 0.0f);
            float f = 1.0f;
            const float bw = ob.right - ob.left, bh = ob.bottom - ob.top;
            if (h == 2 || h == 4 || h == 7)
                f = bw > 1.0f ? (ip.x - ob.left) / bw : 1.0f;
            else if (h == 0 || h == 3 || h == 5)
                f = bw > 1.0f ? (ob.right - ip.x) / bw : 1.0f;
            else if (h == 6)
                f = bh > 1.0f ? (ip.y - ob.top) / bh : 1.0f;
            else if (h == 1)
                f = bh > 1.0f ? (ob.bottom - ip.y) / bh : 1.0f;
            a.width = (std::clamp)(annot_resize_orig_width_ * (std::clamp)(f, 0.15f, 8.0f), 6.0f, 500.0f);
            D2D1_POINT_2F anchor = annot_resize_orig_.empty() ? D2D1_POINT_2F{} : annot_resize_orig_[0];
            if (h == 0 || h == 3 || h == 5) {
                const float est_w = static_cast<float>((std::max)(a.text.size(), size_t{1})) * a.width * 0.58f;
                anchor.x = ob.right - est_w;
            }
            a.pts.assign(1, D2D1::Point2F((std::clamp)(anchor.x, 0.0f, iw), (std::clamp)(anchor.y, 0.0f, ih)));
        } else {  // Pen/Highlight: scale the polyline about the opposite edge/corner.
            Annotation oa;
            oa.kind  = a.kind;
            oa.pts   = annot_resize_orig_;
            oa.width = annot_resize_orig_width_;
            const D2D1_RECT_F ob = AnnotBBox(oa, 0.0f);
            const bool L = (h == 0 || h == 3 || h == 5), R = (h == 2 || h == 4 || h == 7);
            const bool T = (h == 0 || h == 1 || h == 2), B = (h == 5 || h == 6 || h == 7);
            float fx = 1.0f, fy = 1.0f, ax = 0.0f, ay = 0.0f;
            if (R) {
                ax = ob.left;
                fx = ob.right - ob.left > 1.0f ? (ip.x - ax) / (ob.right - ax) : 1.0f;
            } else if (L) {
                ax = ob.right;
                fx = ob.right - ob.left > 1.0f ? (ax - ip.x) / (ax - ob.left) : 1.0f;
            }
            if (B) {
                ay = ob.top;
                fy = ob.bottom - ob.top > 1.0f ? (ip.y - ay) / (ob.bottom - ay) : 1.0f;
            } else if (T) {
                ay = ob.bottom;
                fy = ob.bottom - ob.top > 1.0f ? (ay - ip.y) / (ay - ob.top) : 1.0f;
            }
            fx = (std::clamp)(fx, 0.05f, 20.0f);
            fy = (std::clamp)(fy, 0.05f, 20.0f);
            a.pts = annot_resize_orig_;
            for (D2D1_POINT_2F& q : a.pts) {
                if (L || R) q.x = ax + (q.x - ax) * fx;
                if (T || B) q.y = ay + (q.y - ay) * fy;
                q.x = (std::clamp)(q.x, 0.0f, iw);
                q.y = (std::clamp)(q.y, 0.0f, ih);
            }
        }
        if (host_) host_->RequestRepaint();
        return true;
    }
    if (annot_move_idx_ >= 0 && annot_move_idx_ < static_cast<int>(annotations_.size())) {
        const D2D1_POINT_2F ip = ToImagePoint(pt);
        const float dx = ip.x - annot_move_last_.x, dy = ip.y - annot_move_last_.y;
        annot_move_last_ = ip;
        if (dx != 0.0f || dy != 0.0f) {
            Annotation& a = annotations_[static_cast<size_t>(annot_move_idx_)];
            for (D2D1_POINT_2F& q : a.pts) {
                q.x += dx;
                q.y += dy;
            }
            // Keep the whole mark inside the picture by shifting the overshoot back.
            if (selected_ >= 0 && a.kind != AnnotTool::Text) {
                float minx = a.pts[0].x, miny = a.pts[0].y, maxx = a.pts[0].x, maxy = a.pts[0].y;
                for (const D2D1_POINT_2F& q : a.pts) {
                    minx = (std::min)(minx, q.x); maxx = (std::max)(maxx, q.x);
                    miny = (std::min)(miny, q.y); maxy = (std::max)(maxy, q.y);
                }
                const D2D1_SIZE_F ms = AnnotMediaSize();
                const float iw = ms.width, ih = ms.height;
                float sx = 0.0f, sy = 0.0f;
                if (minx < 0.0f) sx = -minx; else if (maxx > iw) sx = iw - maxx;
                if (miny < 0.0f) sy = -miny; else if (maxy > ih) sy = ih - maxy;
                if (sx != 0.0f || sy != 0.0f)
                    for (D2D1_POINT_2F& q : a.pts) {
                        q.x += sx;
                        q.y += sy;
                    }
            } else if (!a.pts.empty()) {  // text: keep just its anchor inside
                const D2D1_SIZE_F ms = AnnotMediaSize();
                a.pts[0].x = (std::clamp)(a.pts[0].x, 0.0f, ms.width);
                a.pts[0].y = (std::clamp)(a.pts[0].y, 0.0f, ms.height);
            }
        }
        if (host_) host_->RequestRepaint();
        return true;
    }
    if (annot_panning_) {
        annot_pan_.x += pt.x - annot_pan_last_.x;
        annot_pan_.y += pt.y - annot_pan_last_.y;
        annot_pan_last_ = pt;
        ClampAnnotPan();
        if (host_) host_->RequestRepaint();
        return true;
    }
    if (annot_dragging_) {
        if (!PointIn(video_rect_, pt)) return true;  // outside the picture: hold the mark, don't extend it
        const D2D1_POINT_2F ip = ToImagePoint(pt);
        if (tool_ == AnnotTool::Pen || tool_ == AnnotTool::Highlight) {
            if (drag_pts_.empty() ||
                std::hypot(ip.x - drag_pts_.back().x, ip.y - drag_pts_.back().y) > 2.0f)
                drag_pts_.push_back(ip);
        } else if (!drag_pts_.empty()) {
            if (drag_pts_.size() == 1)
                drag_pts_.push_back(ip);
            else
                drag_pts_[1] = ip;
        }
        if (host_) host_->RequestRepaint();
        return true;
    }
    if (selected_ >= 0 && drag_ != Drag::None) {
        const double t = TimelineTime(pt.x);
        const double dur = clips_[selected_].duration_s;
        const double min_len = 0.5;
        if (drag_ == Drag::Scrub) {
            scrub_target_ = t;
        } else if (drag_ == Drag::In) {
            // Any frame; a keyframe within a few pixels pulls the handle onto it, since a start
            // there saves as a stream copy instead of re-encoding.
            double k = fps_ > 0.0 ? std::floor(t * fps_ + 0.5) / fps_ : t;
            const double key = SnapToKeyframe(t);
            if (std::abs(TimelineX(key) - pt.x) <= 6.0f * s_) k = key;
            k = std::clamp(k, 0.0, (std::max)(0.0, trim_out_ - min_len));
            trim_in_ = k;
            scrub_target_ = trim_in_;
        } else if (drag_ == Drag::Out) {
            trim_out_ = std::clamp(t, trim_in_ + min_len, dur);
            scrub_target_ = trim_out_;
        }
        // No seek per mouse move: OnFrameTimer coalesces the drag's seeks (keyframe seeks while
        // the pointer moves, one exact seek once it pauses). Returning true repaints the playhead
        // and handles under the pointer at once.
        scrub_last_move_ms_ = motion::NowMs();
        scrub_exact_pending_ = true;
        if (player_) player_->SetLoop(Trimmed() ? trim_in_ : 0.0, Trimmed() ? trim_out_ : 0.0);
        return true;
    }
    {
        int kh = -1;
        for (size_t i = 0; i < key_row_rects_.size(); ++i) if (PointIn(key_row_rects_[i], pt)) kh = static_cast<int>(i);
        rep |= kh != key_hover_;
        key_hover_ = kh;
    }
    if (selected_ >= 0 && (clips_[selected_].image || player_)) {
        const int hv = PointIn(video_rect_, pt) ? AnnotHitAt(pt) : -1;
        rep |= hv != annot_hover_;
        annot_hover_ = hv;
    }
    const Hit h = HitAt(pt);
    const int tile = h.kind == Hit::Tile ? h.index : -1;
    rep |= tile != hover_tile_;
    hover_tile_ = tile;
    const int marker = h.kind == Hit::Marker ? h.index : -1;
    rep |= marker != marker_hover_;
    marker_hover_ = marker;
    return rep;
}

CursorKind ClipsScreen::CursorAt(D2D1_POINT_2F pt) const {
    if (marquee_drag_) return CursorKind::Arrow;
    if (drag_ == Drag::In || drag_ == Drag::Out) return CursorKind::Move;
    const auto handle_cursor = [](int h, AnnotTool kind) {
        if (kind == AnnotTool::Arrow) return CursorKind::Move;
        switch (h) {
            case 0: case 7: return CursorKind::ResizeNWSE;
            case 2: case 5: return CursorKind::ResizeNESW;
            case 3: case 4: return CursorKind::ResizeEW;
            default:        return CursorKind::ResizeNS;
        }
    };
    if (annot_resize_idx_ >= 0 && annot_resize_idx_ < static_cast<int>(annotations_.size()))
        return handle_cursor(annot_resize_handle_,
                             annotations_[static_cast<size_t>(annot_resize_idx_)].kind);
    if (annot_typing_ && selected_ >= 0 && (clips_[selected_].image || player_) && PointIn(video_rect_, pt))
        return CursorKind::IBeam;
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) && selected_ >= 0 && annot_zoom_ > 1.0f &&
        PointIn(video_rect_, pt))
        return CursorKind::Move;  // Alt held over a zoomed picture: drag pans it
    if (annot_move_idx_ >= 0 || annot_panning_) return CursorKind::Move;
    if (selected_ >= 0 && (clips_[selected_].image || player_) && PointIn(video_rect_, pt)) {
        int hidx = -1, hhandle = -1;
        if (AnnotHandleHitAt(pt, hidx, hhandle))
            return handle_cursor(hhandle, annotations_[static_cast<size_t>(hidx)].kind);
        const int hit = AnnotHitAt(pt);
        if (hit >= 0) {
            const int h = AnnotHandleAt(pt, hit);
            if (h >= 0) return handle_cursor(h, annotations_[static_cast<size_t>(hit)].kind);
            return CursorKind::Move;  // over a mark: grab to move
        }
        if (tool_ == AnnotTool::None && annot_zoom_ > 1.0f) return CursorKind::Move;  // pan the zoom
    }
    for (Control* b : const_cast<ClipsScreen*>(this)->Buttons()) {
        if (b->visible && b->CursorAt(pt) != CursorKind::Arrow) return b->CursorAt(pt);
    }
    const Hit h = HitAt(pt);
    switch (h.kind) {
        case Hit::Tile: case Hit::Timeline: case Hit::Marker: case Hit::Video:
            return CursorKind::Hand;
        case Hit::InHandle: case Hit::OutHandle: return CursorKind::Move;
        default: return CursorKind::Arrow;
    }
}

bool ClipsScreen::AnnotMouseDown(D2D1_POINT_2F pt) {
    if (annot_typing_) {
        const D2D1_RECT_F dst = AnnotMediaDst();
        const D2D1_SIZE_F ms  = AnnotMediaSize();
        const float sx = (dst.right - dst.left) / (std::max)(1.0f, ms.width);
        const float sy = (dst.bottom - dst.top) / (std::max)(1.0f, ms.height);
        const float fs = annot_text_font_img_ * sx;
        const D2D1_POINT_2F at{dst.left + annot_text_anchor_.x * sx, dst.top + annot_text_anchor_.y * sy};
        const float tw = (std::max)(static_cast<float>(annot_typing_text_.size()) * fs * 0.58f, fs * 1.2f);
        const D2D1_RECT_F box = D2D1::RectF(at.x - 14.0f * s_, at.y - 14.0f * s_,
                                            at.x + tw + 14.0f * s_, at.y + fs * 1.3f + 14.0f * s_);
        if (PointIn(box, pt)) return true;  // still editing
        CommitInlineText();                 // clicked away: keep the text, carry on
    }
    // Alt+press on a zoomed picture pans it, whatever tool is armed (draw/move/resize yield).
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) && annot_zoom_ > 1.0f && PointIn(video_rect_, pt)) {
        annot_panning_  = true;
        annot_pan_last_ = pt;
        return true;
    }
    if (tool_ != AnnotTool::None) {
        for (size_t i = 0; i < annot_dot_rects_.size(); ++i)
            if (PointIn(annot_dot_rects_[i], pt)) {
                annot_color_idx_ = static_cast<int>(i);
                if (host_) host_->RequestRepaint();
                return true;
            }
        if (PointIn(annot_custom_rect_, pt)) {
            // The custom dot: the overlay's own colour editor popup, seeded with the last
            // pick. (The common-dialog ChooseColor crashed the overlay outright when opened
            // over it -- an access violation in the dialog's own code -- so the custom
            // colour rides the popup system like every other picker here.)
            auto editor = std::make_unique<ColorEditorPopup>();
            editor->accent_foot = false;
            const D2D1_COLOR_F before      = annot_custom_color_;
            const int          before_idx  = annot_color_idx_;
            const D2D1_COLOR_F& cur        = AnnotColor();
            editor->SetColor((static_cast<uint32_t>(cur.r * 255.0f + 0.5f) << 16) |
                             (static_cast<uint32_t>(cur.g * 255.0f + 0.5f) << 8) |
                             static_cast<uint32_t>(cur.b * 255.0f + 0.5f));
            const auto apply = [this](uint32_t rgb) {
                annot_custom_color_ = D2D1::ColorF(((rgb >> 16) & 255) / 255.0f,
                                                   ((rgb >> 8) & 255) / 255.0f,
                                                   (rgb & 255) / 255.0f, 1.0f);
                annot_color_idx_ = static_cast<int>(kAnnotColorCount);  // select the custom dot
                if (host_) host_->RequestRepaint();
            };
            editor->on_preview = apply;
            editor->on_commit  = apply;
            editor->on_cancel  = [this, before, before_idx] {
                annot_custom_color_ = before;
                annot_color_idx_    = before_idx;
                if (host_) host_->RequestRepaint();
            };
            host_->ShowPopup(std::move(editor), annot_custom_rect_);
            return true;
        }
        const D2D1_RECT_F hit{D2D1::RectF(annot_slider_rect_.left, annot_slider_rect_.top - 10.0f * s_,
                                          annot_slider_rect_.right, annot_slider_rect_.bottom + 10.0f * s_)};
        if (PointIn(hit, pt)) {
            annot_slider_drag_ = true;
            SetAnnotSizeFromX(pt.x);
            return true;
        }
    }
    if (PointIn(video_rect_, pt)) {
        // A press on an existing mark grabs it to move (it comes to the front, like a
        // picked-up shape); a press elsewhere draws, prompts for text, or pans the zoom.
        int hit = AnnotHitAt(pt);
        int handle = hit >= 0 ? AnnotHandleAt(pt, hit) : -1;
        if (hit < 0 && AnnotHandleHitAt(pt, hit, handle)) {
            // A corner handle outside the body hit (an ellipse's corners): grab it anyway.
        }
        if (hit >= 0) {
            Annotation ann = std::move(annotations_[static_cast<size_t>(hit)]);
            annotations_.erase(annotations_.begin() + hit);
            annotations_.push_back(std::move(ann));
            const int idx = static_cast<int>(annotations_.size()) - 1;
            annot_hover_ = idx;
            annot_selected_ = idx;
            annot_move_done_idx_ = -1;
            if (!clips_[selected_].image && player_ && player_->Playing()) player_->Pause();
            if (handle >= 0) {
                // On a handle: resize from the grabbed geometry, not a move.
                annot_resize_idx_         = idx;
                annot_resize_handle_      = handle;
                annot_resize_orig_        = annotations_.back().pts;
                annot_resize_orig_width_  = annotations_.back().width;
            } else {
                annot_move_idx_          = idx;
                annot_move_orig_         = annotations_.back().pts;
                annot_move_orig_width_   = annotations_.back().width;
                annot_move_last_         = ToImagePoint(pt);
            }
            if (host_) host_->RequestRepaint();
            return true;
        }
        if (tool_ == AnnotTool::None) annot_selected_ = -1;  // pressed empty picture: let go
        if (tool_ == AnnotTool::None && annot_zoom_ > 1.0f) {
            annot_panning_  = true;
            annot_pan_last_ = pt;
            return true;
        }
    }
    if (tool_ == AnnotTool::Text) {
        if (PointIn(video_rect_, pt)) {
            if (!clips_[selected_].image && player_ && player_->Playing()) player_->Pause();
            OpenTextPrompt(pt);
        }
        return true;
    }
    if (tool_ != AnnotTool::None && PointIn(video_rect_, pt)) {
        if (!clips_[selected_].image && player_ && player_->Playing()) player_->Pause();
        annot_dragging_ = true;
        drag_pts_       = {ToImagePoint(pt)};
        return true;
    }
    return false;
}

bool ClipsScreen::OnMouseDown(D2D1_POINT_2F pt) {
    if (selected_ < 0) {
        for (Control* b : Buttons()) {
            if (b->OnMouseDown(pt)) return true;
        }
        if (bar_.Press(pt, scroll_y_)) return true;
        for (size_t i = 0; i < key_row_rects_.size(); ++i) {
            if (PointIn(key_row_rects_[i], pt)) {
                RunAction(ActiveKeyRows()[i].action);
                return true;
            }
        }
        const Hit h = HitAt(pt);
        if (h.kind == Hit::Tile) {
            const std::vector<int> vis = Visible();
            if (h.index >= static_cast<int>(vis.size())) return true;
            // A clip an add-on is working on opens once it's done: say so, and offer to stop it.
            if (const ClipAddonRun* run = RunOn(clips_[vis[h.index]])) {
                AskCancelRun(*run);
                return true;
            }
            const std::wstring& path = clips_[vis[h.index]].path;
            if (GetAsyncKeyState(VK_CONTROL) & 0x8000) {
                // Ctrl+click toggles this tile in the selection (never opens).
                const auto it = std::find(grid_selected_paths_.begin(), grid_selected_paths_.end(), path);
                if (it != grid_selected_paths_.end())
                    grid_selected_paths_.erase(it);
                else
                    grid_selected_paths_.push_back(path);
                if (host_) host_->RequestRepaint();
                return true;
            }
            if (!grid_selected_paths_.empty()) {
                // A selection is showing: a plain press collapses it to this tile; pressing
                // the sole selected tile again opens it, as a plain press always has.
                if (grid_selected_paths_.size() == 1 && grid_selected_paths_[0] == path) {
                    grid_selected_paths_.clear();
                    OpenClip(vis[h.index]);
                } else {
                    grid_selected_paths_ = {path};
                    if (host_) host_->RequestRepaint();
                }
                return true;
            }
            OpenClip(vis[h.index]);
            return true;
        }
        if (PointIn(grid_rect_, pt)) {
            // Empty grid: drag out a marquee (Ctrl adds to the selection instead of replacing).
            marquee_drag_     = true;
            marquee_additive_ = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            marquee_base_     = marquee_additive_ ? grid_selected_paths_ : std::vector<std::wstring>{};
            marquee_start_    = pt;
            marquee_cur_      = pt;
            return true;
        }
        return false;
    }
    for (Control* b : Buttons()) {
        if (b->OnMouseDown(pt)) return true;
    }
    for (size_t i = 0; i < key_row_rects_.size(); ++i) {
        if (PointIn(key_row_rects_[i], pt)) {
            RunAction(ActiveKeyRows()[i].action);
            return true;
        }
    }
    if (clips_[selected_].image) return AnnotMouseDown(pt);
    if (player_ && player_->GetState() == ClipPlayer::State::Ready && AnnotMouseDown(pt)) return true;
    if (!player_ || player_->GetState() != ClipPlayer::State::Ready) return false;
    const Hit h = HitAt(pt);
    switch (h.kind) {
        case Hit::InHandle:
            PushTrimUndo();
            drag_ = Drag::In;
            step_frame_ = -1;
            scrub_target_ = trim_in_;
            scrub_last_move_ms_ = motion::NowMs();
            scrub_last_seek_ms_ = 0.0;
            scrub_seeked_approx_ = -1.0;
            scrub_exact_pending_ = false;
            break;
        case Hit::OutHandle:
            PushTrimUndo();
            drag_ = Drag::Out;
            step_frame_ = -1;
            scrub_target_ = trim_out_;
            scrub_last_move_ms_ = motion::NowMs();
            scrub_last_seek_ms_ = 0.0;
            scrub_seeked_approx_ = -1.0;
            scrub_exact_pending_ = false;
            break;
        case Hit::Timeline:
            drag_ = Drag::Scrub;
            step_frame_ = -1;
            resume_after_scrub_ = player_->Playing();
            player_->Pause();
            scrub_target_ = TimelineTime(pt.x);
            scrub_last_move_ms_ = scrub_last_seek_ms_ = motion::NowMs();
            scrub_seeked_approx_ = scrub_target_;
            scrub_exact_pending_ = false;
            SeekTo(scrub_target_);  // a click lands exactly; a drag's moves coalesce on the timer
            break;
        // A seek, no scrub: a pixel of jitter would move the playhead off the marker.
        case Hit::Marker: SeekToMarker(marker_groups_[h.index].members.front()); break;
        case Hit::Video: TogglePlay(); return true;
        default: return false;
    }
    if (drag_ == Drag::In || drag_ == Drag::Out) player_->Pause();
    if (host_) host_->RequestRepaint();
    return true;
}

bool ClipsScreen::OnMouseUp(D2D1_POINT_2F pt) {
    if (marquee_drag_) {
        marquee_drag_ = false;
        const float dx = pt.x - marquee_start_.x, dy = pt.y - marquee_start_.y;
        if (std::hypot(dx, dy) < 4.0f * s_ && !marquee_additive_) {
            grid_selected_paths_.clear();  // a plain click on empty grid clears the selection
        }
        marquee_base_.clear();
        if (host_) host_->RequestRepaint();
        return true;
    }
    if (annot_resize_idx_ >= 0) {
        bool changed = false;
        if (annot_resize_idx_ < static_cast<int>(annotations_.size())) {
            const Annotation& a = annotations_[static_cast<size_t>(annot_resize_idx_)];
            changed = a.width != annot_resize_orig_width_ || a.pts.size() != annot_resize_orig_.size();
            for (size_t i = 0; !changed && i < a.pts.size(); ++i)
                changed = a.pts[i].x != annot_resize_orig_[i].x || a.pts[i].y != annot_resize_orig_[i].y;
        }
        if (changed) {
            annot_move_done_idx_   = annot_resize_idx_;
            annot_move_orig_       = annot_resize_orig_;
            annot_move_orig_width_ = annot_resize_orig_width_;
        }
        annot_resize_idx_ = -1;
        annot_resize_handle_ = -1;
        annot_resize_orig_.clear();
        if (host_) host_->RequestRepaint();
        return true;
    }
    if (annot_move_idx_ >= 0) {
        // Keep the pre-move points: the next undo reverts this move before dropping a mark.
        bool moved = false;
        if (annot_move_idx_ < static_cast<int>(annotations_.size())) {
            const auto& pts = annotations_[static_cast<size_t>(annot_move_idx_)].pts;
            if (pts.size() != annot_move_orig_.size()) {
                moved = true;
            } else {
                for (size_t i = 0; i < pts.size(); ++i)
                    if (pts[i].x != annot_move_orig_[i].x || pts[i].y != annot_move_orig_[i].y) moved = true;
            }
        }
        annot_move_done_idx_ = moved ? annot_move_idx_ : -1;
        if (!moved) annot_move_orig_.clear();
        annot_move_idx_ = -1;
        if (host_) host_->RequestRepaint();
        return true;
    }
    if (annot_panning_) {
        annot_panning_ = false;
        return true;
    }
    if (annot_slider_drag_) {
        annot_slider_drag_ = false;
        return true;
    }
    if (annot_dragging_) {
        annot_dragging_ = false;
        if (PointIn(video_rect_, pt)) {
            // Released on the picture: commit the mark.
            if (tool_ != AnnotTool::None && tool_ != AnnotTool::Text && drag_pts_.size() >= 2) {
                const D2D1_POINT_2F a = drag_pts_.front(), b = drag_pts_.back();
                if (std::hypot(b.x - a.x, b.y - a.y) > 1.0f) {
                    Annotation ann;
                    ann.kind     = tool_;
                    ann.at_frame = clips_[selected_].image ? -1 : CurrentFrame();
                    ann.pts      = drag_pts_;
                    ann.color    = AnnotColor();
                    if (tool_ == AnnotTool::Highlight) ann.color.a = 0.35f;
                    ann.width = AnnotWidthFor(tool_);
                    annotations_.push_back(std::move(ann));
                    annot_move_done_idx_ = -1;
                    annot_move_orig_.clear();
                    annot_hover_    = static_cast<int>(annotations_.size()) - 1;
                    annot_selected_ = annot_hover_;
                }
            }
            drag_pts_.clear();
            if (host_) host_->RequestRepaint();
            return true;
        }
        drag_pts_.clear();  // released outside: discard, and let the control under the pointer have its release
    }
    bool released = false;
    for (Control* b : Buttons()) released |= b->OnMouseUp(pt);
    released |= bar_.Release();
    if (drag_ == Drag::None) {
        if (released && host_) host_->RequestRepaint();
        return released;
    }
    if (drag_ == Drag::Scrub && player_) {
        // Land on the exact frame under the pointer (the drag itself only sent keyframe seeks),
        // then resume playback if the drag interrupted it.
        player_->Seek(scrub_target_);
        if (resume_after_scrub_) player_->Play();
    }
    if ((drag_ == Drag::In || drag_ == Drag::Out) && player_) SeekTo(trim_in_);
    drag_ = Drag::None;
    scrub_exact_pending_ = false;
    if (host_) host_->RequestRepaint();
    return true;
}

bool ClipsScreen::OnKeyDown(UINT vk) {
    if (selected_ < 0) {
        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) && vk == 'A') {
            grid_selected_paths_.clear();
            for (int i : Visible()) grid_selected_paths_.push_back(clips_[i].path);
            if (host_) host_->RequestRepaint();
            return true;
        }
        if (vk == VK_DELETE && !grid_selected_paths_.empty()) {
            DeleteSelectedClips();
            return true;
        }
        if (vk == VK_ESCAPE) {
            if (!grid_selected_paths_.empty()) {
                grid_selected_paths_.clear();
                if (host_) host_->RequestRepaint();
                return true;
            }
            if (host_) host_->CloseOverlay();
            return true;
        }
        return false;
    }
    const bool ctrl_down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    if (annot_typing_) {
        // Editing text on the picture: Enter commits, Esc discards, Backspace/Ctrl+Z erase a
        // character; every other key is swallowed so shortcuts don't fire mid-word.
        if (vk == VK_RETURN) {
            CommitInlineText();
        } else if (vk == VK_ESCAPE) {
            CancelInlineText();
        } else if (vk == VK_BACK || (ctrl_down && vk == 'Z')) {
            if (!annot_typing_text_.empty()) annot_typing_text_.pop_back();
            if (host_) host_->RequestRepaint();
        }
        return true;
    }
    if (clips_[selected_].image || player_) {
        // The editor's own undo: Ctrl+Z drops the last mark (or abandons the drag/move in
        // flight, restoring it); Esc mid-move puts the mark back instead of closing. On a
        // clip with no tool armed Ctrl+Z stays the trim undo (the table below).
        if (vk == VK_ESCAPE && annot_move_idx_ >= 0 &&
            annot_move_idx_ < static_cast<int>(annotations_.size())) {
            annotations_[static_cast<size_t>(annot_move_idx_)].pts   = annot_move_orig_;
            annotations_[static_cast<size_t>(annot_move_idx_)].width = annot_move_orig_width_;
            annot_move_idx_ = -1;
            annot_move_orig_.clear();
            if (host_) host_->RequestRepaint();
            return true;
        }
        if (ctrl_down && vk == 'Z' && (clips_[selected_].image || tool_ != AnnotTool::None)) {
            if (annot_move_idx_ >= 0 && annot_move_idx_ < static_cast<int>(annotations_.size())) {
                annotations_[static_cast<size_t>(annot_move_idx_)].pts   = annot_move_orig_;
            annotations_[static_cast<size_t>(annot_move_idx_)].width = annot_move_orig_width_;
                annot_move_idx_ = -1;
                annot_move_orig_.clear();
            } else if (annot_panning_) {
                annot_panning_ = false;
            } else if (annot_dragging_) {
                annot_dragging_ = false;
                drag_pts_.clear();
            } else {
                UndoAnnotation();
            }
            if (host_) host_->RequestRepaint();
            return true;
        }
        if (ctrl_down && vk == 'S') {
            RunAction(ClipAction::AnnotSave);
            return true;
        }
        if (!ctrl_down) {
            switch (vk) {
                case 'R': RunAction(ClipAction::AnnotRect); return true;
                case 'E': RunAction(ClipAction::AnnotEllipse); return true;
                case 'A': RunAction(ClipAction::AnnotArrow); return true;
                case 'P': RunAction(ClipAction::AnnotPen); return true;
                case 'H': RunAction(ClipAction::AnnotHighlight); return true;
                case 'T': RunAction(ClipAction::AnnotText); return true;
                case 'F': RunAction(ClipAction::AnnotFit); return true;
                case VK_OEM_PLUS: case VK_ADD: RunAction(ClipAction::ZoomIn); return true;
                case VK_OEM_MINUS: case VK_SUBTRACT: RunAction(ClipAction::ZoomOut); return true;
                case VK_DELETE: RunAction(ClipAction::AnnotDelete); return true;
                default: break;
            }
        }
    }
    for (const ClipShortcut& k : kClipShortcuts) {
        if (k.vk == vk && (!k.ctrl || ctrl_down)) {
            RunAction(k.action);
            return true;
        }
    }
    return false;
}

void ClipsScreen::OnMouseWheel(float delta) {
    if (selected_ >= 0 && (clips_[selected_].image || player_)) {
        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) {
            // Ctrl+wheel zooms on the pointer (one notch ~ x1.15).
            SetAnnotZoom(annot_zoom_ * std::pow(1.15f, delta),
                         pointer_.value_or(D2D1::Point2F((video_rect_.left + video_rect_.right) * 0.5f,
                                                         (video_rect_.top + video_rect_.bottom) * 0.5f)));
        } else if (annot_zoom_ > 1.0f) {
            annot_pan_.y -= delta * 60.0f * s_;
            ClampAnnotPan();
            if (host_) host_->RequestRepaint();
        }
        return;
    }
    if (selected_ >= 0) return;
    scroll_y_ -= delta * 120.0f * s_;  // `delta` is in notches: about half a tile row each
    const float view_h = grid_rect_.bottom - grid_rect_.top;
    scroll_y_ = std::clamp(scroll_y_, 0.0f, (std::max)(0.0f, content_h_ - view_h));
    if (host_) host_->RequestRepaint();
}

bool ClipsScreen::OnFrameTimer() {
    if (selected_ < 0 || !player_) return false;
    const UINT w = static_cast<UINT>(video_rect_.right - video_rect_.left);
    const UINT h = static_cast<UINT>(video_rect_.bottom - video_rect_.top);
    // Tick runs once per display refresh; repaint only for a new video frame (the time readout and
    // playhead move with it), not every refresh: 120 renders/s for a 30 fps clip on a 120 Hz panel.
    bool changed = player_->Tick(w, h);
    if (player_->GetState() == ClipPlayer::State::Ready) {
        ClipEntry& c = clips_[selected_];
        // A clip whose details hadn't loaded yet when it was opened: take the engine's duration.
        if (c.duration_s <= 0.0 && player_->Duration() > 0.0) {
            c.duration_s = player_->Duration();
            trim_out_ = c.duration_s;
            changed = true;
        }
        // Timeline drag seeks (clips_screen.h): coalesced to the latest target. While the pointer
        // moves, at most one cheap keyframe seek every kScrubSeekMs; once it has been still for
        // kScrubPauseMs, one exact seek lands on the frame under it. The mouse moves themselves
        // never seek, so a fast drag no longer floods Media Foundation with exact seeks.
        if (drag_ != Drag::None) {
            const double now = motion::NowMs();
            if (now - scrub_last_move_ms_ >= kScrubPauseMs) {
                if (scrub_exact_pending_) {
                    scrub_exact_pending_ = false;
                    scrub_seeked_approx_ = scrub_target_;
                    player_->Seek(scrub_target_);
                }
            } else if (now - scrub_last_seek_ms_ >= kScrubSeekMs && scrub_seeked_approx_ != scrub_target_) {
                scrub_seeked_approx_ = scrub_target_;
                scrub_last_seek_ms_ = now;
                player_->SeekApprox(scrub_target_);
            }
        }
    }
    if (!status_.empty() && motion::NowMs() >= status_until_) {
        status_.clear();
        changed = true;
    }
    return changed;
}

}  // namespace ombra_ui
