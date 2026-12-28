// The border-free monitor capture for Windows 10: DXGI Desktop Duplication instead of Windows
// Graphics Capture. WGC on Windows 10 always draws its yellow border around the captured item
// on the live screen (the API that turns it off, GraphicsCaptureSession.IsBorderRequired, is
// Windows 11 only) -- in every screenshot another tool takes while recording, and around the
// recording monitor the whole time. Desktop Duplication has no border at all: it is the
// monitor-only capture OBS uses for displays, swapped in here only where WGC's border cannot
// be turned off (Windows 10, monitor targets; see AutoCaptureFactory). Tradeoffs, documented
// in the README: rotated outputs are refused, and window/game targets still use WGC. The
// cursor duplication reports separately is composited into each frame when capture_cursor
// is on (DrawCursorLocked), matching WGC's composited cursor.
#pragma once

#include "ombra/capture_source.h"

#include <dxgi1_2.h>

#include <memory>
#include <mutex>

namespace ombra {

// One factory for PipelineSupervisor::SetCaptureFactory: DXGI duplication on Windows 10
// (build < 22000) for monitor targets, WGC Capture everywhere else. `cfg_target` is config's
// capture.target string ("monitor" | "game" | "window"); only "monitor" ever resolves to a
// pure monitor target, so only it can take the DXGI path. Rebuilt per generation by the
// supervisor, which is also where a target change lands (reconfig re-points the factory).
std::function<std::unique_ptr<ICaptureSource>()> AutoCaptureFactory(const std::string& cfg_target);

// The DXGI-duplication ICaptureSource: monitor targets only (Open/TryOpen fault otherwise).
class DxgiCapture final : public ICaptureSource {
public:
    ~DxgiCapture() override { Close(); }

    bool Open(bool capture_cursor, const CaptureTarget& target, const LUID& adapter) override;
    bool TryOpen(bool capture_cursor, const CaptureTarget& target, const LUID& adapter) override;
    const std::string& FaultReason() const override { return fault_reason_; }
    bool WaitingForDisplay() const override { return waiting_for_display_; }

    void StartCapture() override;
    void Close() override;
    void SetCursorCaptureEnabled(bool enabled) override;

    ID3D11Device*    Device() const override { return device_.get(); }
    ID3D11Texture2D* SlotTexture(uint32_t slot) const override { return stage_[slot].get(); }
    uint32_t         Width() const override { return width_.load(std::memory_order_acquire); }
    uint32_t         Height() const override { return height_.load(std::memory_order_acquire); }

    SlotClaim ClaimSlotForEncoding() override;
    void      ReleaseEncodingSlot() override { encoding_slot_.store(kNoSlot, std::memory_order_release); }
    bool      HasFrame() const override { return has_frame_.load(std::memory_order_acquire); }
    // Signaled by Loop whenever a desktop frame is published (capture_source.h's FrameEvent).
    void*     FrameEvent() const override { return frame_event_; }

    bool     SizeChanged() const override { return pending_resize_.Changed(); }
    uint32_t PendingWidth() const override { return pending_resize_.Width(); }
    uint32_t PendingHeight() const override { return pending_resize_.Height(); }
    uint32_t PendingRevision() const override { return pending_resize_.Revision(); }
    bool     IsTargetMinimized() const override { return false; }
    bool     Recreate(uint32_t w, uint32_t h) override;

    bool        IsHealthy() const override;
    const char* HealthIssue() const override;

    void ReadSlotRegionBGRA(uint32_t slot, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                            std::vector<uint8_t>& out_bgra, uint32_t& out_row_pitch) override;
    void ReleaseReadbackStaging() override;
    bool CopySlotToStagingTexture(uint32_t slot, winrt::com_ptr<ID3D11Texture2D>& out_tex) override;

    void TestInjectItemClosed() override;
    void TestInjectDeviceRemoved() override;
    void TestForceContentSize(uint32_t w, uint32_t h) override;

private:
    bool DoOpen(bool capture_cursor, const CaptureTarget& target, const LUID& adapter, bool nonfatal);
    bool Fail(const std::string& reason, bool nonfatal);
    HRESULT CreateStageTextures();
    bool DuplicateOutput();  // (re)creates dupe_ for monitor_; false leaves dupe_ null
    bool EnsureCursorPipeline();
    void DecodeCursorTexture();
    void DrawCursorLocked(const DXGI_OUTDUPL_FRAME_INFO& info, uint32_t slot);
    void Loop();
    void MarkUnhealthy(const char* issue);

    winrt::com_ptr<ID3D11Device>        device_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    winrt::com_ptr<IDXGIOutput1>           output1_;  // the monitor's output (dupe_ hangs off it)
    winrt::com_ptr<IDXGIOutputDuplication> dupe_;
    uint32_t                            output_w_ = 0, output_h_ = 0;
    HMONITOR                            monitor_ = nullptr;
    bool                                nonfatal_open_ = false;
    bool                                waiting_for_display_ = false;
    std::string                         fault_reason_;

    std::mutex context_mutex_;  // slot select + copy, exactly as Capture's
    winrt::com_ptr<ID3D11Texture2D> stage_[kSlots];
    std::atomic<uint32_t> width_{0}, height_{0};
    std::atomic<uint32_t> latest_slot_{0};
    std::atomic<uint64_t> frames_published_{0};
    std::atomic<uint32_t> encoding_slot_{kNoSlot};
    std::atomic<bool>     has_frame_{false};
    uint32_t              write_slot_ = 0;  // under context_mutex_
    PendingResize         pending_resize_;

    winrt::com_ptr<ID3D11Texture2D> readback_staging_;
    uint32_t                        readback_w_ = 0, readback_h_ = 0;

    // Cursor compositing state (capture thread, under context_mutex_): the decoded shape
    // texture + a two-shader quad pipeline, created lazily on first use.
    std::atomic<bool>                cursor_enabled_{false};
    winrt::com_ptr<ID3D11VertexShader>   cursor_vs_;
    winrt::com_ptr<ID3D11PixelShader>    cursor_ps_;
    winrt::com_ptr<ID3D11Buffer>         cursor_cb_;
    winrt::com_ptr<ID3D11SamplerState>   cursor_sampler_;
    winrt::com_ptr<ID3D11BlendState>     cursor_blend_;
    winrt::com_ptr<ID3D11RasterizerState> cursor_rs_;
    winrt::com_ptr<ID3D11DeviceContext>  cursor_deferred_;
    winrt::com_ptr<ID3D11CommandList>    cursor_list_;
    winrt::com_ptr<ID3D11Texture2D>      cursor_tex_;
    winrt::com_ptr<ID3D11ShaderResourceView> cursor_srv_;
    winrt::com_ptr<ID3D11RenderTargetView>   slot_rtv_[kSlots];
    bool     cursor_pipeline_ok_ = false;
    bool     cursor_pipeline_logged_ = false;
    uint32_t cursor_glyph_w_ = 0, cursor_glyph_h_ = 0;  // decoded shape size (mono reports 2x height)
    // Position/visibility are polled from GetCursorInfo every frame: duplication's
    // PointerPosition is only filled in on mouse-update frames (and unreliable on
    // shape-only updates), which made the recorded cursor blink in and out. The poll is
    // authoritative and smooth; duplication still supplies the shape pixels + hotspot.
    int      cursor_pos_x_ = 0, cursor_pos_y_ = 0;  // output-relative, hotspot at this point
    bool     cursor_visible_ = false;
    void*    cursor_handle_ = nullptr;  // last HCURSOR seen via GetCursorInfo (shape-change signal)
    int      out_x_ = 0, out_y_ = 0;    // output origin in screen coordinates
    DXGI_OUTDUPL_POINTER_SHAPE_INFO cursor_shape_{};
    std::vector<uint8_t> cursor_shape_buf_;
    bool     cursor_shape_valid_ = false;

    std::atomic<bool> running_{false};
    std::atomic<bool> healthy_{true};
    std::atomic<bool> faulted_{false};
    std::string       health_issue_ = "healthy";
    std::thread       thread_;
    HANDLE            frame_event_ = nullptr;  // auto-reset, set by Loop after a publish; closed in Close()
};

}  // namespace ombra
