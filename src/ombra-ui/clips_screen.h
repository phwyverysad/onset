#pragma once

// The Clips screen: every saved clip under output.root as a grid of thumbnails, and a player for
// one of them with a trim timeline, Save trimmed, Copy, Show in folder and Delete. Browsing files
// is Explorer's job; this is for the clip you just saved.
//
// An isolated instance (tests, --drive) never sees the user's clips: its root is the sandbox's
// own clips folder, whatever output.root says.

#include "ombra-ui/clip_player.h"
#include "ombra/clip_file.h"
#include "ombra/marker.h"
#include "ombra-ui/screens.h"
#include "ombra-ui/ui/controls.h"
#include "ombra-ui/ui/theme.h"
#include "ombra-ui/ui/widget.h"

#include <windows.h>
#include <d2d1_1.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <map>  // annotation text-format cache
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ombra_ui {

// The player's keyboard shortcuts, one table: OnKeyDown dispatches from it and anything that
// lists the keys draws from it, so the two can't disagree.
enum class ClipAction {
    PlayPause, Back5, Forward5, PrevFrame, NextFrame, PrevMarker, NextMarker,
    StartHere, EndHere, UndoTrim, Close,
    // Markup (stills and video frames alike; the image shortcuts card's rows).
    AnnotRect, AnnotEllipse, AnnotArrow, AnnotPen, AnnotHighlight, AnnotText,
    AnnotUndo, AnnotDelete, AnnotSave, AnnotFit, ZoomIn, ZoomOut,
    GridSelectAll, GridDelete  // the library grid's shortcuts card rows
};
struct ClipShortcut {
    UINT        vk;
    const wchar_t* key;    // as drawn
    ClipAction  action;
    const wchar_t* label;
    bool        ctrl = false;  // needs Ctrl held (plain vk match would fire on the bare key)
};
extern const ClipShortcut kClipShortcuts[];
extern const size_t kClipShortcutCount;

// Frame `index`'s time on a clip's 1/fps grid, a quarter frame in: an exact seek there shows that
// frame and not the one before (a seek onto the boundary can resolve either way).
inline double FrameSeekTime(int64_t index, double fps) { return (static_cast<double>(index) + 0.25) / fps; }
// The frame showing at `seconds`.
inline int64_t FrameAt(double seconds, double fps) { return static_cast<int64_t>(std::floor(seconds * fps + 1e-6)); }
// A clip's markers on its presentation timeline: the tag counts from the first video sample.
inline std::vector<ombra::FileMarker> MarkersOf(const ombra::ClipInfo& info) {
    std::vector<ombra::FileMarker> m = ombra::ReadFileMarkers(info.markers_json);
    for (ombra::FileMarker& f : m) f.at_s += info.video_offset_s;
    // A marker past the end has nothing to show (and a huge time breaks frame math).
    if (info.duration_s > 0.0)
        std::erase_if(m, [&](const ombra::FileMarker& f) { return f.at_s > info.duration_s; });
    return m;
}
// The marker a jump from `frame` lands on (dir +1 next, -1 previous), or -1: compared as frames,
// since a seek lands a quarter frame in, which can be before the marker's own time. Markers on
// the frame on screen are skipped, so a repeated jump always moves.
inline int AdjacentMarker(const std::vector<ombra::FileMarker>& markers, int64_t frame, double fps, int dir) {
    const int n = static_cast<int>(markers.size());
    if (dir > 0) {
        for (int i = 0; i < n; ++i)
            if (FrameAt(markers[i].at_s, fps) > frame) return i;
    } else {
        for (int i = n - 1; i >= 0; --i)
            if (FrameAt(markers[i].at_s, fps) < frame) return i;
    }
    return -1;
}

struct ClipEntry {
    std::wstring path;
    std::wstring game;         // the per-game folder, else the file name's leading words
    FILETIME     written{};
    uint64_t     bytes = 0;
    bool         info_loaded = false;
    bool         image = false;  // a screenshot PNG (same folder, same grid); no player, no trim
    double       duration_s = 0.0;
    std::vector<double> keyframes_s;
    std::vector<ombra::FileMarker> markers;  // at_s in presentation time, as keyframes_s (MarkersOf)
    std::vector<uint8_t> thumb_bgra;  // decoded off the UI thread; becomes `thumb` in Draw
    UINT         thumb_w = 0, thumb_h = 0;
    ComPtr<ID2D1Bitmap1> thumb;
    // Images only: the full-size decode, held until Draw builds `thumb`-sized bitmap for the
    // grid and the full-size one for the open view (then cleared, best memory wins).
    std::vector<uint8_t> image_bgra;
    UINT         image_w = 0, image_h = 0;
};

// An add-on running a clip action (the engine's addon_runs), as its clip's tile shows it.
struct ClipAddonRun {
    std::string  addon;          // its id: addon_cancel names it
    std::string  action;         // the clip action's id
    std::wstring name, path, text;
    double       fraction = -1;  // 0..1, -1 when it gave none
    bool         more_wait = false;  // other saved clips wait for it; a cancel drops them
};

// An add-on's clip actions (the engine's addon_clip_actions), as the tile menu's Add-ons submenu
// lists them.
struct ClipAddonActions {
    std::string  addon;
    std::wstring name;
    std::vector<std::pair<std::string, std::wstring>> actions;  // id, title
    std::string  state = "ready";  // else why addon_run would refuse it (protocol.h, addon_clip_actions)
    std::wstring icon = {};  // its picture's path; may be empty
};

class ClipsScreen {
public:
    explicit ClipsScreen(ScreenHost* host);
    ~ClipsScreen();

    // Entering the screen: lists `root` (output.root, expanded) again, back on the grid.
    void Open(const std::wstring& root);
    // Leaving it (another screen, or the overlay hiding): stops playback, unloads the clip.
    void Leave();
    // Before the overlay's D3D11 device goes away.
    void ReleaseDeviceResources();
    // Blocks up to `timeout_ms` while a trim is still being written (the process is about to end).
    void WaitForWrites(DWORD timeout_ms);

    // The panel height that fits a 16:9 preview at `width` plus the player's controls. The grid
    // gets the same height, so opening a clip doesn't resize the panel.
    static float PanelHeightFor(float width, const Theme& theme, float dpi_scale);
    void Layout(const D2D1_RECT_F& bounds, float dpi_scale);
    void Draw(ID2D1DeviceContext* dc, const Theme& theme, float dpi_scale);
    bool OnMouseMove(D2D1_POINT_2F pt);
    CursorKind CursorAt(D2D1_POINT_2F pt) const;
    bool OnMouseDown(D2D1_POINT_2F pt);
    bool OnMouseUp(D2D1_POINT_2F pt);
    bool OnKeyDown(UINT vk);
    bool OnChar(wchar_t ch);  // inline text on a screenshot (see OpenTextPrompt)
    void OnMouseWheel(float delta);
    // A right-click at `pt`, or the menu key / Shift+F10 (no point: the tile under the pointer):
    // the clip tile's menu. False when there's no tile there to open one for.
    bool OnContextMenu(std::optional<D2D1_POINT_2F> pt);
    // The host's frame timer (SetFrameTimer): true when the screen needs a repaint.
    bool OnFrameTimer();
    bool QueryHoverTooltip(std::wstring* text, D2D1_POINT_2F* anchor);
    // The overlay's 1 s status timer while Clips shows: asks the engine which add-ons are running.
    void OnStatusTick();

    // Tests and --drive.
    // Clip file names in grid order, under sort `sort` (an index into the sort menu).
    std::vector<std::wstring> GridNamesForTest(int sort);
    void SetClipFactsForTest(int index, uint64_t bytes, double duration_s, const std::wstring& game) {
        clips_[index].bytes = bytes;
        clips_[index].duration_s = duration_s;
        clips_[index].game = game;
    }
    void SetClipMarkersForTest(int index, std::vector<ombra::FileMarker> markers) { clips_[index].markers = std::move(markers); }
    // The split button's menu, as if its arrow was clicked.
    void OpenSaveMenuForTest() { if (save_split_.on_menu) save_split_.on_menu(); }
    const std::wstring& Root() const { return root_; }
    size_t ClipCount() const { return clips_.size(); }
    bool PlayerOpen() const { return selected_ >= 0; }
    void CloseClip();  // back to the grid
    int SelectedForTest() const { return selected_; }
    void OpenClipForTest(int index) { OpenClip(index); }
    // A refresh's reply holding these of the current entries, in this order.
    void ApplyListForTest(const std::vector<int>& keep) {
        std::vector<ClipEntry> next;
        for (int i : keep) next.push_back(clips_[i]);
        ApplyList(std::move(next));
    }
    std::wstring OpenPathForTest() const { return selected_ >= 0 ? clips_[selected_].path : std::wstring(); }
    void SetTrimForTest(double in, double out) { PushTrimUndo(); trim_in_ = in; trim_out_ = out; }
    std::pair<double, double> TrimForTest() const { return {trim_in_, trim_out_}; }
    double ClipDurationForTest(int index) const { return clips_[index].duration_s; }
    const std::wstring& StatusForTest() const { return status_; }
    void SetAnnotToolForTest(int tool) { tool_ = static_cast<AnnotTool>(tool); }
    float AnnotZoomForTest() const { return annot_zoom_; }
    D2D1_RECT_F AnnotDstForTest() const { return AnnotMediaDst(); }
    int AnnotCountForTest() const { return static_cast<int>(annotations_.size()); }
    int GridSelectedCountForTest() const { return static_cast<int>(grid_selected_paths_.size()); }
    bool GridPathSelectedForTest(const std::wstring& path) const { return IsGridSelected(path); }
    // A frame-exact save shown as running at done/total on the open clip (no child process).
    void SetExportForTest(uint32_t done, uint32_t total);
    const std::wstring& ClipPathForTest(int index) const { return clips_[index].path; }
    const std::wstring& ClipGameForTest(int index) const { return clips_[index].game; }
    // The middle of grid tile `i` (Visible() order) as Layout placed it, unscrolled.
    D2D1_POINT_2F TileCenterForTest(int i) const {
        const D2D1_RECT_F& r = tile_rects_[i];
        return D2D1::Point2F((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f);
    }
    // As if addon_runs had answered `runs`.
    void SetAddonRunsForTest(std::vector<ClipAddonRun> runs) { ApplyRuns(std::move(runs), runs_ended_); }
    // As if addon_clip_actions had answered `actions`, their pictures loaded as `pictures`.
    void SetAddonActionsForTest(std::vector<ClipAddonActions> actions, std::vector<FileIcon> pictures = {}) {
        addon_actions_ = std::move(actions);
        for (FileIcon& p : pictures) {
            const std::wstring path = p.path;
            addon_pictures_[path].image = std::make_shared<const FileIcon>(std::move(p));
        }
    }
    // `--drive` record mode: every listed clip has its details and thumbnail, and an open clip has
    // loaded, so a filmed frame never shows a half-loaded grid.
    bool SettledForDriver() const {
        for (const ClipEntry& c : clips_)
            if (!c.info_loaded) return false;
        return !player_ || player_->GetState() != ClipPlayer::State::Loading;
    }

private:
    struct Hit;  // what a point is over
    Hit HitAt(D2D1_POINT_2F pt) const;

    void LoadList();
    std::wstring ClipsFolderSig() const;  // cheap change fingerprint of the clips folders
    void ApplyList(std::vector<ClipEntry> next);
    void LoadDetails(uint64_t generation, std::vector<std::wstring> paths);
    std::vector<int> Visible() const;  // clips_ indices under the current filter
    // Add-on runs: the polled list replaces runs_; a run that ended relists (its clip may be new).
    void RequestRuns();
    void ApplyRuns(std::vector<ClipAddonRun> runs, std::optional<uint64_t> ended);
    const ClipAddonRun* RunOn(const ClipEntry& clip) const;
    void AskCancelRun(const ClipAddonRun& run);  // a copy is taken: runs_ changes under the question
    void CancelRun(const ClipAddonRun& run, bool only_this);  // only_this: the clips waiting for it still run
    // The Add-ons submenu's list, asked on entering and after a run ends (a crash may turn one off).
    void RequestAddonActions();
    void StartAddonAction(const std::string& addon, const std::string& action, const std::wstring& path);
    void DrawRun(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& thumb, const ClipAddonRun& run, size_t slot);
    void OpenClip(int index);
    void SetStatus(const std::wstring& text);

    // Screenshot annotation (the open image's markup): tools, drag state and the saved
    // composite. Points are stored in image pixels, widths in image pixels too (converted
    // from screen sizes at commit), so the preview and the saved file render identically.
    enum class AnnotTool { None, Rect, Ellipse, Arrow, Pen, Highlight, Text };
    struct Annotation {
        AnnotTool kind = AnnotTool::None;
        std::vector<D2D1_POINT_2F> pts;  // image pixels
        int64_t at_frame = -1;           // video only: the frame this mark belongs to (-1: stills)
        std::wstring text;               // Text only: pts[0] is the anchor (top-left)
        D2D1_COLOR_F color{1.0f, 1.0f, 1.0f, 1.0f};
        float width = 0;  // stroke width in image px (Text: font size)
    };
    void DrawAnnotations(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& dst, float img_w,
                         float img_h, int64_t show_frame = -1);  // -1: every mark (stills)
    void SaveAnnotatedImage();
    void SaveAnnotatedFrame();  // video: the current frame + its marks, as a PNG copy
    void OpenTextPrompt(D2D1_POINT_2F screen_pt);  // starts inline typing at the press (no popup)
    void CommitInlineText();
    void CancelInlineText();
    D2D1_RECT_F ImageCoverDst() const;              // cover-fit rect of the open image in video_rect_
    D2D1_RECT_F AnnotFitDst() const;                // the same, before zoom/pan (zoom 1, pan 0)
    D2D1_POINT_2F ToImagePoint(D2D1_POINT_2F screen_pt) const;
    int AnnotHitAt(D2D1_POINT_2F screen_pt) const;  // topmost mark under the pointer, else -1
    void SetAnnotZoom(float zoom, D2D1_POINT_2F centre_screen);  // keeps centre_screen's image point put
    void ClampAnnotPan();
    D2D1_COLOR_F AnnotColor() const;  // the selected preset, or the custom pick past the presets
    void UndoAnnotation();  // last move reverts first, then the newest mark goes
    void DeleteSelectedAnnotation();
    bool IsGridSelected(const std::wstring& path) const {
        return std::find(grid_selected_paths_.begin(), grid_selected_paths_.end(), path) !=
               grid_selected_paths_.end();
    }
    void DeleteSelectedClips();  // grid: recycle every selected clip after one confirm
    D2D1_RECT_F AnnotBBox(const Annotation& a, float pad_img) const;  // image-px bounds (+pad)
    int AnnotHandleAt(D2D1_POINT_2F screen_pt, int idx) const;  // resize handle under pt, else -1
    // Topmost mark's handle under pt (body hit not required: an ellipse's corner handles sit
    // outside the curve, so a body-first test would never reach them).
    bool AnnotHandleHitAt(D2D1_POINT_2F screen_pt, int& idx_out, int& handle_out) const;
    void DrawAnnotSelection(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& dst,
                            float img_w, float img_h, const Annotation& a);
    D2D1_SIZE_F AnnotMediaSize() const;  // open image or video frame size, px (0 when none)
    D2D1_RECT_F AnnotMediaDst() const;   // where that media sits on screen (fit + zoom/pan)
    bool AnnotMouseDown(D2D1_POINT_2F pt);  // the markup press path, shared by image and video
    void DrawAnnotOverlays(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& dst,
                           float img_w, float img_h);  // selection box + typing preview
    void DrawAnnotToolbar(ID2D1DeviceContext* dc, const Theme& theme, float s);
    // The whole composite (draw + readback + PNG) runs on a worker with its own D2D context:
    // any of those steps can stall for seconds on the UI thread while the engine's
    // capture+encode owns the GPU, and the overlay must never wait on them.
    void DrawAnnotationsImpl(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& dst,
                             float img_w, float img_h, int64_t show_frame,
                             const std::vector<Annotation>& anns, const Annotation* preview);
    bool SaveAnnotCopy(ID3D11Texture2D* src_tex, UINT w, UINT h, int64_t show_frame,
                       const std::wstring& clip_path);
    std::wstring AnnotDstPath(const std::wstring& clip_path) const;
    float AnnotWidthFor(AnnotTool tool) const;      // screen px -> image px at the current fit
    void SetAnnotSizeFromX(float x);                // the options row's slider, x in screen px
    IDWriteTextFormat* TextFormatFor(float size_px);  // cached clone of the Body format at size_px

    // Player actions
    void RunAction(ClipAction a);
    void StepFrame(int dir);
    int64_t CurrentFrame() const;  // the frame on screen (or the one a step is heading to)
    void SetStartHere();
    void SetEndHere();
    // Previous (trim_in_, trim_out_) pairs, newest last: pushed before every trim change
    // (I/O keys, handle drags), popped by UndoTrim. Cleared when a clip opens.
    void PushTrimUndo();
    void UndoTrim();
    void ReplaceOriginal();
    bool ReplaceWithTrim(const std::wstring& src, const std::wstring& trim);
    void TogglePlay();
    void SeekTo(double seconds);
    double SnapToKeyframe(double seconds) const;
    // The kept range starts between keyframes: saving re-encodes it (`ombra.exe export`).
    bool NeedsReencode() const;
    // A frame-exact save, run by `ombra.exe export` (clip_reencode.h) so it outlives the overlay.
    struct SaveDone {
        ombra::TrimResult r;
        std::wstring      src, dst;
        double            a = 0.0, out_saved = 0.0;
        std::vector<bool> tracks;
        bool              then_copy = false, replace = false;
        uint64_t          gen = 0;
        int               replaced = -1;  // the export child's replace: 1 done, 0 kept both, -1 the UI's to do
    };
    void StartExport(const SaveDone& d, double end_s);
    void CancelExport();
    void SaveFinished(const SaveDone& d);
    bool Trimmed() const;
    bool TracksOff() const;  // some audio track switched off: left out of saves and copies
    std::wstring OffTrackNames() const;
    void UpdateActionLabels();
    // Replace: the trim takes the original's name and times, and the original goes to the Recycle Bin.
    enum class SaveMode { Copy, CopyThenClipboard, Replace };
    void SaveTrimmed(SaveMode mode);
    void CopyToClipboard(const std::wstring& path);
    void ShowInFolder(const std::wstring& path);
    void DeleteClip(const std::wstring& path);  // asks first
    // A name prompt at `at` for a grid tile's clip; a good name renames it in its folder.
    void OpenRenamePrompt(const std::wstring& path, D2D1_POINT_2F at);
    void RenameClip(const std::wstring& path, const std::wstring& name);
    bool ClipHeld(const ClipEntry& clip) const;  // an add-on or an export works on it: no rename or delete
    void RebuildGames();                         // the filter chips from clips_

    // Markers close enough to overlap draw as one: the highest-ranked, with a count.
    struct MarkerGroup {
        float            x = 0.0f;
        int              lead = 0;   // index into the clip's markers
        std::vector<int> members;
        D2D1_RECT_F      icon{};     // as last drawn: hover and click test this
    };
    std::vector<MarkerGroup> GroupMarkers(float min_gap) const;
    void DrawMarkers(ID2D1DeviceContext* dc, const Theme& theme, const D2D1_RECT_F& track);
    std::wstring MarkerTooltip(const MarkerGroup& g) const;
    // Seeks to the open clip's marker `i`, onto its frame.
    void SeekToMarker(int i);
    void JumpMarker(int dir);

    double TimelineTime(float x) const;
    float  TimelineX(double seconds) const;

    ScreenHost* host_ = nullptr;
    std::wstring root_;
    std::wstring clips_sig_;  // clips-folder signature at the last tick (OnStatusTick reload)
    uint64_t     generation_ = 0;  // bumped per LoadList; stale worker results are dropped
    bool         loading_ = false;
    std::vector<ClipEntry> clips_;
    std::vector<std::wstring> games_;  // filter chips, in first-seen (newest clip) order
    int          filter_ = -1;         // index into games_, -1 = all
    enum class Sort { Newest, Oldest, Largest, Longest, Game } sort_ = Sort::Newest;
    float        scroll_y_ = 0.0f;
    float        content_h_ = 0.0f;
    ScrollBar    bar_;                 // the grid's, placed by Draw
    int          hover_tile_ = -1;
    std::optional<D2D1_POINT_2F> pointer_;  // the last mouse move: the menu key's tile is under it
    std::vector<ClipAddonRun> runs_;
    bool         runs_pending_ = false;
    int          runs_missed_ = 0;              // unanswered polls in a row
    std::optional<uint64_t> runs_ended_;        // the engine's count at the last answer
    using RunKey = std::pair<std::string, std::wstring>;  // a run's add-on and clip
    static RunKey KeyOf(const ClipAddonRun& r) { return {r.addon, r.path}; }
    bool Cancelling(const ClipAddonRun& run) const;
    std::vector<RunKey> cancelling_;            // runs whose cancel was sent
    std::vector<ClipAddonActions> addon_actions_;
    struct AddonPicture {
        double                          time = 0;  // the engine's icon_time for it
        std::shared_ptr<const FileIcon> image;     // null until loaded
    };
    std::map<std::wstring, AddonPicture> addon_pictures_;  // by path
    bool         actions_pending_ = false;
    std::vector<std::string> starting_;         // add-on ids whose addon_run was sent, unanswered
    // One ✕ per run (in runs_ order), placed on its tile by Draw; hidden when the tile isn't drawn.
    std::vector<std::unique_ptr<IconButtonControl>> run_cancel_btns_;

    // Player view
    int          selected_ = -1;       // index into clips_, -1 = grid
    std::unique_ptr<ClipPlayer> player_;
    bool         player_failed_init_ = false;
    // The clip's codec when Windows has no decoder for it (AV1 or HEVC): the store button's notice.
    std::optional<ombra::VideoCodec> needs_extension_;
    double       trim_in_ = 0.0, trim_out_ = 0.0;
    std::vector<std::pair<double, double>> trim_undo_;
    double       fps_ = 0.0;           // the open clip's, 0 unknown
    int64_t      step_frame_ = -1;     // the frame the last step went to, -1 after any other seek or play
    enum class Drag { None, Scrub, In, Out } drag_ = Drag::None;
    // Timeline drags (the playhead and the trim handles) coalesce their seeks on the frame timer:
    // mouse moves only move the playhead (scrub_target_) and stamp scrub_last_move_ms_; the timer
    // sends a cheap keyframe seek at most every kScrubSeekMs while the pointer moves, then one
    // exact seek once it pauses or the button is released. Firing an exact seek per mouse move
    // made Media Foundation cancel every seek before it finished, so the preview stuttered.
    static constexpr double kScrubSeekMs  = 50.0;   // min gap between keyframe seeks while moving
    static constexpr double kScrubPauseMs = 140.0;  // pointer still this long: land on the exact frame
    double       scrub_target_ = 0.0;         // where the drag wants the playhead, seconds
    double       scrub_last_move_ms_ = 0.0;   // motion::NowMs() of the last mouse move
    double       scrub_last_seek_ms_ = 0.0;   // motion::NowMs() of the last keyframe seek sent
    double       scrub_seeked_approx_ = -1.0; // the target of that keyframe seek (-1: none yet)
    bool         scrub_exact_pending_ = false;  // the pointer paused/moved: an exact seek is owed
    // The open clip's audio tracks (file order) and which are on. Off = not heard, and left out
    // of Save and Copy.
    std::vector<std::wstring> track_names_;
    std::vector<bool>         track_on_;
    std::vector<std::unique_ptr<ToggleChipControl>> track_chips_;  // one per track that fits
    VolumeControl             volume_;  // mute and level
    bool         resume_after_scrub_ = false;
    bool         busy_ = false;        // a trim is being written
    // The running frame-exact save, if any. The child keeps going when the overlay closes; a
    // reopened overlay sees its source as busy (ombra::ClipBusy) and leaves it alone.
    struct Export {
        bool         active = false;
        bool         finishing = false;  // muxing or replacing: too late to cancel
        bool         replace = false;
        uint32_t     done = 0, total = 0;
        std::wstring src, dst;
        HANDLE       cancel = nullptr;   // inherited by the child; set = stop
        uint64_t     id = 0;             // a finished export's replies are dropped if this moved on
    } export_;
    uint64_t     export_ids_ = 0;
    // Trims in flight, shared with their workers (which may outlive a timed-out wait).
    std::shared_ptr<std::atomic<int>> writes_ = std::make_shared<std::atomic<int>>(0);
    struct { std::wstring src; double in = 0, out = 0; std::vector<bool> tracks; std::wstring dst; } last_trim_;  // Copy reuses it
    std::wstring status_;
    double       status_until_ = 0;  // motion::NowMs(), so --drive's record mode films it on its clock
    ComPtr<ID2D1Bitmap1> frame_bitmap_;
    uint64_t     frame_bitmap_generation_ = 0;
    ComPtr<ID2D1Bitmap1> image_bitmap_;  // the open screenshot's full-size bitmap (images only)

    // Annotation state (images only; cleared whenever a clip/image opens or closes).
    AnnotTool tool_ = AnnotTool::None;
    std::vector<Annotation> annotations_;
    int annot_color_idx_ = 2;  // red (kAnnotColors order in clips_screen.cpp)
    // Per-tool stroke/font sizes in DIP (the options popup's Size slider), indexed by tool - 1:
    // Rect, Ellipse, Arrow, Pen, Highlight, Text.
    float annot_sizes_[6] = {3.0f, 3.0f, 3.0f, 4.0f, 16.0f, 20.0f};
    bool annot_dragging_ = false;
    std::vector<D2D1_POINT_2F> drag_pts_;  // image px, the mark being drawn
    std::vector<std::unique_ptr<IconButtonControl>> tool_btns_;  // Rect..Text, in toolbar order
    IconButtonControl annot_undo_btn_;
    IconButtonControl annot_save_btn_;
    D2D1_RECT_F annot_toolbar_{};
    // The inline options row under the toolbar (Size slider + colour dots for the active tool;
    // no modal popup -- a press on the image starts drawing at once, which a popup ate).
    D2D1_RECT_F annot_options_rect_{};
    D2D1_RECT_F annot_slider_rect_{};  // the track; hit expands it vertically at the hit test
    std::vector<D2D1_RECT_F> annot_dot_rects_;
    bool annot_slider_drag_ = false;
    // Moving an existing mark: hover shows the move cursor, a press grabs the topmost mark
    // under the pointer and drags it (brought to the front). Esc/Ctrl+Z mid-drag restores it.
    int annot_move_idx_ = -1;
    int annot_move_done_idx_ = -1;  // a finished move undo can still revert (orig pts kept below)
    std::vector<D2D1_POINT_2F> annot_move_orig_;
    D2D1_POINT_2F annot_move_last_{};
    // Zoom/pan of the picture itself (1 = fit). ImageCoverDst applies both, so drawing,
    // hit-testing and the saved composite all follow without special cases.
    float annot_zoom_ = 1.0f;
    D2D1_POINT_2F annot_pan_{};
    bool annot_panning_ = false;
    D2D1_POINT_2F annot_pan_last_{};
    IconButtonControl annot_zoom_out_btn_;
    IconButtonControl annot_zoom_in_btn_;
    IconButtonControl annot_zoom_fit_btn_;
    D2D1_RECT_F annot_zoom_label_rect_{};
    // The custom colour dot (last in the row): picked in the Windows colour dialog, kept
    // between marks. annot_color_idx_ == kAnnotColorCount selects it.
    D2D1_COLOR_F annot_custom_color_{0.55f, 0.3f, 0.95f, 1.0f};
    D2D1_RECT_F annot_custom_rect_{};
    uint64_t annot_last_save_ms_ = 0;  // a second click inside the window is a mis-click, not a copy
    bool annot_saving_ = false;        // a composite readback is in flight on a worker
    std::mutex annot_draw_mutex_;      // serializes annotation rasterizing (UI draws vs save worker)
    float annot_move_orig_width_ = 0;  // the moved/resized mark's width before the drag (undo)
    // Selection chrome: the hovered/grabbed mark wears a padded box with eight handles
    // (an arrow just its two endpoints); a handle drag resizes instead of moving.
    int annot_hover_ = -1;
    int annot_selected_ = -1;  // sticky: the last grabbed/drawn mark keeps its box until cleared
    int annot_resize_idx_ = -1;
    int annot_resize_handle_ = -1;  // 0 TL, 1 TM, 2 TR, 3 ML, 4 MR, 5 BL, 6 BM, 7 BR (arrow: 0/1)
    std::vector<D2D1_POINT_2F> annot_resize_orig_;
    float annot_resize_orig_width_ = 0;
    // Live text box while the text prompt is up: anchor preview of what is being typed.
    bool annot_typing_ = false;
    std::wstring annot_typing_text_;
    D2D1_POINT_2F annot_text_anchor_{};
    float annot_text_font_img_ = 0;
    ID2D1DeviceContext* last_dc_ = nullptr;     // from the last Draw; the save composite's context
    const Theme*        last_theme_ = nullptr;  // ditto (text formats for annotations)
    std::map<uint32_t, ComPtr<IDWriteTextFormat>> text_fmts_;  // by size*100


    // Geometry from Layout (device pixels).
    float        s_ = 1.0f;
    D2D1_RECT_F  card_rect_{};
    D2D1_RECT_F  bounds_{};  // inside the card's padding
    D2D1_RECT_F  grid_rect_{};
    D2D1_RECT_F  video_rect_{};
    D2D1_RECT_F  timeline_rect_{};
    std::vector<MarkerGroup> marker_groups_;  // as DrawMarkers last drew them
    int          marker_hover_ = -1;          // index into marker_groups_
    ChipGroupControl filter_chips_;  // [0] = All, then games_
    std::vector<D2D1_RECT_F> tile_rects_;  // per Visible() entry, unscrolled

    // Grid multi-selection (by path, so it survives list reloads): marquee drag on the empty
    // grid, Ctrl+click toggles, Ctrl+A takes all visible. A plain tile press with a selection
    // collapses it to that tile; pressing the sole selected tile opens it as before.
    std::vector<std::wstring> grid_selected_paths_;
    bool marquee_drag_ = false;
    bool marquee_additive_ = false;
    D2D1_POINT_2F marquee_start_{}, marquee_cur_{};
    std::vector<std::wstring> marquee_base_;

    ButtonControl     open_folder_btn_;
    IconButtonControl close_btn_;
    IconButtonControl play_btn_;
    SelectControl     sort_select_;
    SelectControl     speed_select_;
    SplitButtonControl save_split_;  // Save trimmed; its arrow also offers Replace original
    ButtonControl     copy_btn_;
    ButtonControl     show_btn_;
    ButtonControl     delete_btn_;
    ButtonControl     store_btn_;  // "Get the AV1 Video Extension"
    ButtonControl     cancel_export_btn_;

    // Shortcuts card beside the player: each row shows its keys and runs the action on click.
    struct KeyRow { std::vector<std::wstring> keys; std::wstring label; ClipAction action; bool group_start; std::wstring group; };
    static const std::vector<KeyRow>& KeyRows();
    static const std::vector<KeyRow>& AnnotKeyRows();
    static const std::vector<KeyRow>& GridKeyRows();
    const std::vector<KeyRow>& ActiveKeyRows() const {
        if (selected_ < 0) return GridKeyRows();
        return clips_[selected_].image ? AnnotKeyRows() : KeyRows();
    }
    D2D1_RECT_F  keys_card_{};
    std::vector<D2D1_RECT_F> key_row_rects_;
    int          key_hover_ = -1;
    float KeysCardFlow(ID2D1DeviceContext* dc, const Theme& t, float s, bool draw);
    std::vector<Control*> Buttons();
};

}  // namespace ombra_ui
