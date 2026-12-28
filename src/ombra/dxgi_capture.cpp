// DXGI Desktop Duplication capture (dxgi_capture.h): the border-free twin of Capture.
// The frame loop mirrors Capture's slot discipline exactly (same mutex, same publish
// counters) so the pacer, scaler and encoders cannot tell the sources apart; only the
// delivery differs -- a duplication thread copies each acquired desktop frame into the
// next stage slot instead of a WGC FrameArrived callback.
#include "ombra/dxgi_capture.h"

#include "ombra/capture.h"  // MonitorForDevice, MonitorHasDxgiOutput
#include "ombra/die.h"
#include "ombra/encode_target.h"  // CreateD3D11DeviceOnAdapter
#include "ombra/log.h"
#include "ombra/util.h"

#include <d3d11.h>
#include <d3d11_4.h>  // ID3D11Multithread
#include <d3dcompiler.h>  // D3DCompile: the cursor quad shaders below
#include <dxgi1_3.h>  // IDXGIDevice3 (Recreate's Trim)
#include <winrt/base.h>
#include <wrl/client.h>  // Microsoft::WRL::ComPtr (Loop's desktop texture)

#include <algorithm>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace ombra {

namespace {

std::string HrReason(const char* what, HRESULT hr) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s failed (hr=0x%08lX)", what, static_cast<unsigned long>(hr));
    return buf;
}

}  // namespace

std::function<std::unique_ptr<ICaptureSource>()> AutoCaptureFactory(const std::string& cfg_target) {
    const int build = OsBuildNumber();
    const bool dxgi = build >= kMinWindowsBuild && build < 22000 && cfg_target == "monitor";
    return [dxgi]() -> std::unique_ptr<ICaptureSource> {
        if (dxgi) return std::make_unique<DxgiCapture>();
        return std::make_unique<Capture>();
    };
}

bool DxgiCapture::Fail(const std::string& reason, bool nonfatal) {
    if (!nonfatal) die(reason.c_str());
    fault_reason_ = reason;
    return false;
}

bool DxgiCapture::DuplicateOutput() {
    dupe_ = nullptr;
    if (!output1_) return false;
    const HRESULT hr = output1_->DuplicateOutput(device_.get(), dupe_.put());
    if (FAILED(hr)) {
        Log::Warn("dxgi capture: DuplicateOutput failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

bool DxgiCapture::DoOpen(bool capture_cursor, const CaptureTarget& target, const LUID& adapter, bool nonfatal) {
    nonfatal_open_       = nonfatal;
    waiting_for_display_ = false;
    fault_reason_.clear();
    if (target.mode != CaptureTarget::Mode::Monitor)
        return Fail("DXGI capture serves monitor targets only (window/game capture uses WGC)", nonfatal);

    std::string device_error;
    if (!CreateD3D11DeviceOnAdapter(adapter, device_, context_, device_error))
        return Fail(device_error, nonfatal);
    {
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&mt)))) mt->SetMultithreadProtected(TRUE);
    }

    monitor_ = MonitorForDevice(target.monitor_device);
    if (!monitor_) {
        waiting_for_display_ = true;
        return Fail("no display shows the monitor to record", nonfatal);
    }

    // The output behind that monitor, and its desktop size/rotation.
    winrt::com_ptr<IDXGIDevice> dxgi_device;
    if (FAILED(device_->QueryInterface(winrt::guid_of<IDXGIDevice>(), dxgi_device.put_void())))
        return Fail("QueryInterface(IDXGIDevice) failed", nonfatal);
    winrt::com_ptr<IDXGIAdapter> dxgi_adapter;
    if (FAILED(dxgi_device->GetAdapter(dxgi_adapter.put())))
        return Fail("GetAdapter failed", nonfatal);
    output1_ = nullptr;
    DXGI_OUTPUT_DESC desc{};
    bool found = false;
    for (UINT i = 0;; ++i) {
        winrt::com_ptr<IDXGIOutput> output;
        const HRESULT enum_hr = dxgi_adapter->EnumOutputs(i, output.put());
        if (enum_hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(enum_hr)) break;
        DXGI_OUTPUT_DESC candidate{};
        output->GetDesc(&candidate);
        if (candidate.Monitor != monitor_) continue;
        desc   = candidate;
        output_w_ = static_cast<uint32_t>(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
        output_h_ = static_cast<uint32_t>(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
        out_x_    = desc.DesktopCoordinates.left;
        out_y_    = desc.DesktopCoordinates.top;
        if (FAILED(output->QueryInterface(winrt::guid_of<IDXGIOutput1>(), output1_.put_void()))) {
            output1_ = nullptr;
            continue;
        }
        found = true;
        break;
    }
    if (!found || !output1_)
        return Fail("no DXGI output for the monitor to record", nonfatal);
    if (desc.Rotation != DXGI_MODE_ROTATION_IDENTITY)
        return Fail("DXGI capture does not support a rotated output (use window/game capture)", nonfatal);
    if (output_w_ == 0 || output_h_ == 0)
        return Fail("the DXGI output reports no desktop size", nonfatal);

    width_.store(output_w_ & ~1u, std::memory_order_release);
    height_.store(output_h_ & ~1u, std::memory_order_release);
    if (!DuplicateOutput()) {
        // Mirror WGC's sign-in race: an engine started at sign-in can be refused the monitor
        // while no GPU output shows it yet -- a wait, not a fault.
        if (nonfatal && !MonitorHasDxgiOutput(monitor_)) {
            waiting_for_display_ = true;
            fault_reason_        = "DuplicateOutput refused while no output shows the monitor";
            return false;
        }
        return Fail("DuplicateOutput failed", nonfatal);
    }
    if (FAILED(CreateStageTextures()))
        return Fail("stage texture creation failed", nonfatal);
    // The pacer's "a new frame landed" signal (ICaptureSource::FrameEvent); a failure only
    // leaves it null and the pacer falls back to its own timer batching.
    if (!frame_event_) frame_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    healthy_.store(true, std::memory_order_release);
    faulted_.store(false, std::memory_order_release);
    has_frame_.store(false, std::memory_order_release);
    latest_slot_.store(0, std::memory_order_release);
    encoding_slot_.store(kNoSlot, std::memory_order_release);
    write_slot_       = 0;
    frames_published_ = 0;
    pending_resize_.Clear();

    cursor_enabled_.store(capture_cursor, std::memory_order_release);
    Log::Info("capture target    monitor (DXGI duplication, no border)  %ux%u", Width(), Height());
    if (capture_cursor)
        Log::Info("dxgi capture: the mouse cursor is drawn into each frame (duplication metadata)");
    return true;
}

bool DxgiCapture::Open(bool capture_cursor, const CaptureTarget& target, const LUID& adapter) {
    return DoOpen(capture_cursor, target, adapter, false);
}

bool DxgiCapture::TryOpen(bool capture_cursor, const CaptureTarget& target, const LUID& adapter) {
    return DoOpen(capture_cursor, target, adapter, true);
}

HRESULT DxgiCapture::CreateStageTextures() {
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = Width();
    td.Height           = Height();
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (auto& slot : stage_) slot = nullptr;
    for (auto& slot : stage_) {
        const HRESULT hr = device_->CreateTexture2D(&td, nullptr, slot.put());
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

void DxgiCapture::StartCapture() {
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { Loop(); });
}

void DxgiCapture::Close() {
    running_.store(false, std::memory_order_release);
    if (thread_.joinable()) thread_.join();  // no publisher left: the event below is safe to close
    if (frame_event_) {
        CloseHandle(frame_event_);
        frame_event_ = nullptr;
    }
    dupe_ = nullptr;
    cursor_tex_ = nullptr;
    cursor_srv_ = nullptr;
    cursor_shape_valid_ = false;
    cursor_handle_      = nullptr;
    cursor_visible_     = false;
    cursor_glyph_w_ = cursor_glyph_h_ = 0;
}

void DxgiCapture::SetCursorCaptureEnabled(bool enabled) {
    cursor_enabled_.store(enabled, std::memory_order_release);
}

namespace {

struct CursorConstants {
    float rect[4];   // x, y, w, h in output pixels (top-left = hotspot position - shape hotspot)
    float frame[2];  // stage texture size in pixels
    float pad[2];
};

constexpr const char* kCursorVs = R"hlsl(
cbuffer CB : register(b0) { float4 rect; float2 frame; float2 pad; }
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut main(uint id : SV_VertexID) {
    float2 corner[6] = { float2(0,0), float2(0,1), float2(1,0), float2(1,0), float2(0,1), float2(1,1) };
    VSOut o;
    const float2 uv = corner[id];
    const float2 px = rect.xy + uv * rect.zw;
    o.pos = float4(px.x / frame.x * 2.0 - 1.0, 1.0 - px.y / frame.y * 2.0, 0.0, 1.0);
    o.uv = uv;
    return o;
}
)hlsl";
constexpr const char* kCursorPs = R"hlsl(
Texture2D tex : register(t0);
SamplerState samp : register(s0);
float4 main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET {
    return tex.Sample(samp, uv);
}
)hlsl";

}  // namespace

bool DxgiCapture::EnsureCursorPipeline() {
    if (cursor_pipeline_ok_) return true;
    const auto fail = [this](const char* what, HRESULT hr) {
        if (!cursor_pipeline_logged_) {
            cursor_pipeline_logged_ = true;
            Log::Warn("dxgi cursor pipeline: %s failed (hr=0x%08lX); frames carry no cursor", what,
                      static_cast<unsigned long>(hr));
        }
        return false;
    };
    ComPtr<ID3DBlob> vs_blob, ps_blob, errors;
    HRESULT hr = D3DCompile(kCursorVs, std::strlen(kCursorVs), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0,
                            &vs_blob, &errors);
    if (FAILED(hr)) return fail("vertex shader compile", hr);
    hr = D3DCompile(kCursorPs, std::strlen(kCursorPs), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps_blob,
                    &errors);
    if (FAILED(hr)) return fail("pixel shader compile", hr);
    hr = device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr,
                                     cursor_vs_.put());
    if (FAILED(hr)) return fail("vertex shader create", hr);
    hr = device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, cursor_ps_.put());
    if (FAILED(hr)) return fail("pixel shader create", hr);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth           = sizeof(CursorConstants);
    bd.Usage               = D3D11_USAGE_DEFAULT;
    bd.BindFlags           = D3D11_BIND_CONSTANT_BUFFER;
    hr                     = device_->CreateBuffer(&bd, nullptr, cursor_cb_.put());
    if (FAILED(hr)) return fail("constant buffer create", hr);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxAnisotropy  = 1;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    hr                = device_->CreateSamplerState(&sd, cursor_sampler_.put());
    if (FAILED(hr)) return fail("sampler create", hr);
    // The decoded shape is premultiplied: src.rgb + dst.rgb * (1 - src.a).
    D3D11_BLEND_DESC blend{};
    blend.RenderTarget[0].BlendEnable           = TRUE;
    blend.RenderTarget[0].SrcBlend              = D3D11_BLEND_ONE;
    blend.RenderTarget[0].DestBlend             = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = device_->CreateBlendState(&blend, cursor_blend_.put());
    if (FAILED(hr)) return fail("blend state create", hr);
    // The quad's winding (after the VS y-flip) is counter-clockwise on screen, opposite to
    // D3D's default clockwise front face -- with the default rasterizer state (cull back)
    // every triangle would be culled. Cull nothing.
    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode        = D3D11_FILL_SOLID;
    rs.CullMode        = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    hr                 = device_->CreateRasterizerState(&rs, cursor_rs_.put());
    if (FAILED(hr)) return fail("rasterizer state create", hr);
    hr = device_->CreateDeferredContext(0, cursor_deferred_.put());
    if (FAILED(hr)) return fail("deferred context create", hr);
    cursor_pipeline_ok_ = true;
    return true;
}

void DxgiCapture::DecodeCursorTexture() {
    const uint32_t w = cursor_shape_.Width, h = cursor_shape_.Height;
    cursor_tex_ = nullptr;
    cursor_srv_ = nullptr;
    cursor_shape_valid_ = false;
    cursor_glyph_w_ = cursor_glyph_h_ = 0;
    if (w == 0 || h == 0 || cursor_shape_buf_.empty()) return;
    // Monochrome shapes report twice the glyph height: the XOR mask and the AND mask are
    // stacked vertically in one buffer (Height rows total), so the glyph is Height/2.
    const bool     mono = cursor_shape_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
    const uint32_t th   = mono ? h / 2 : h;
    if (th == 0) return;
    const auto bit = [](const uint8_t* rows, uint32_t pitch, uint32_t x, uint32_t y) {
        return (rows[y * pitch + (x >> 3)] >> (7 - (x & 7))) & 1u;
    };
    std::vector<uint8_t> px(static_cast<size_t>(w) * th * 4, 0);
    const uint8_t* buf = cursor_shape_buf_.data();
    const uint32_t pitch = cursor_shape_.Pitch;
    if (mono) {
        const uint32_t mask_pitch = (std::max)(pitch, (w + 31) / 32 * 4);
        if (cursor_shape_buf_.size() < static_cast<size_t>(mask_pitch) * h) return;
        const uint8_t* and_rows = buf + static_cast<size_t>(mask_pitch) * th;
        for (uint32_t y = 0; y < th; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const bool and_bit = bit(and_rows, mask_pitch, x, y) != 0;
                const bool xor_bit = bit(buf, mask_pitch, x, y) != 0;
                uint8_t* dst = &px[(static_cast<size_t>(y) * w + x) * 4];
                if (!and_bit) {
                    const uint8_t v = xor_bit ? 0 : 255;  // XOR 1: black, XOR 0: white
                    dst[0] = dst[1] = dst[2] = v;
                    dst[3]       = 255;
                }
                // AND set: transparent (the XOR-invert case is approximated away).
            }
    } else {
        const uint32_t row_bytes = w * 4;
        if (pitch < row_bytes || cursor_shape_buf_.size() < static_cast<size_t>(pitch) * h) return;
        const bool masked = cursor_shape_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR;
        const uint32_t mask_pitch = (w + 31) / 32 * 4;
        const uint8_t* mask_rows  = buf + static_cast<size_t>(pitch) * h;
        if (masked && cursor_shape_buf_.size() < static_cast<size_t>(pitch) * h + static_cast<size_t>(mask_pitch) * h)
            return;
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* src_row = buf + static_cast<size_t>(y) * pitch;
            uint8_t* dst_row       = &px[static_cast<size_t>(y) * w * 4];
            if (!masked) {
                std::memcpy(dst_row, src_row, row_bytes);  // BGRA, as the duplication hands it over
            } else {
                for (uint32_t x = 0; x < w; ++x) {
                    if (bit(mask_rows, mask_pitch, x, y)) continue;  // masked out: stays transparent
                    std::memcpy(dst_row + x * 4, src_row + x * 4, 4);
                }
            }
        }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = w;
    td.Height           = th;
    td.MipLevels        = 1;
    td.ArraySize        = 1;
    td.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{px.data(), w * 4, 0};
    if (FAILED(device_->CreateTexture2D(&td, &init, cursor_tex_.put()))) return;
    if (FAILED(device_->CreateShaderResourceView(cursor_tex_.get(), nullptr, cursor_srv_.put()))) {
        cursor_tex_ = nullptr;
        return;
    }
    cursor_glyph_w_     = w;
    cursor_glyph_h_     = th;
    cursor_shape_valid_ = true;
}

void DxgiCapture::DrawCursorLocked(const DXGI_OUTDUPL_FRAME_INFO& info, uint32_t slot) {
    // Live position/visibility/shape-handle from the system cursor, polled every frame.
    // Duplication PointerPosition is only filled in on mouse-update frames (and is not
    // reliable on shape-only updates), which made the recorded cursor blink in and out;
    // the poll is authoritative and smooth. Duplication still supplies shape + hotspot.
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    bool handle_changed = false;
    if (GetCursorInfo(&ci)) {
        handle_changed  = cursor_handle_ != static_cast<void*>(ci.hCursor);
        cursor_handle_  = static_cast<void*>(ci.hCursor);
        cursor_visible_ = (ci.flags & CURSOR_SHOWING) != 0;
        cursor_pos_x_   = ci.ptScreenPos.x - out_x_;
        cursor_pos_y_   = ci.ptScreenPos.y - out_y_;
    } else {
        cursor_pos_x_   = info.PointerPosition.Position.x;
        cursor_pos_y_   = info.PointerPosition.Position.y;
        cursor_visible_ = info.PointerPosition.Visible != FALSE;
        handle_changed  = true;
    }
    if (handle_changed || info.PointerShapeBufferSize > 0 || !cursor_shape_valid_) {
        UINT need = info.PointerShapeBufferSize;
        if (need == 0)
            dupe_->GetFramePointerShape(0, nullptr, &need, &cursor_shape_);
        if (need > 0) {
            cursor_shape_buf_.assign(need, 0);
            DXGI_OUTDUPL_POINTER_SHAPE_INFO shape{};
            UINT required = 0;
            if (SUCCEEDED(dupe_->GetFramePointerShape(need, cursor_shape_buf_.data(), &required, &shape)) &&
                required <= need) {
                cursor_shape_ = shape;
                DecodeCursorTexture();
            }
        }
    }
    if (!cursor_visible_ || !cursor_shape_valid_ || !cursor_tex_ || !cursor_srv_) return;
    if (!EnsureCursorPipeline()) return;
    if (!slot_rtv_[slot]) {
        if (FAILED(device_->CreateRenderTargetView(stage_[slot].get(), nullptr, slot_rtv_[slot].put()))) return;
    }
    D3D11_TEXTURE2D_DESC sd{};
    stage_[slot]->GetDesc(&sd);
    CursorConstants cb{};
    cb.rect[0] = static_cast<float>(cursor_pos_x_ - cursor_shape_.HotSpot.x);
    cb.rect[1] = static_cast<float>(cursor_pos_y_ - cursor_shape_.HotSpot.y);
    cb.rect[2] = static_cast<float>(cursor_glyph_w_);
    cb.rect[3] = static_cast<float>(cursor_glyph_h_);
    cb.frame[0] = static_cast<float>(sd.Width);
    cb.frame[1] = static_cast<float>(sd.Height);
    // Recorded on a deferred context and played back with a single ExecuteCommandList:
    // this thread shares the immediate context with the pacer's scaler, which sets its
    // own pipeline state around its draw. Changing that state here directly would
    // interleave with the scaler's calls and corrupt both draws; one
    // ExecuteCommandList call (restoring immediate state) is atomic against them.
    context_->UpdateSubresource(cursor_cb_.get(), 0, nullptr, &cb, 0, 0);
    ID3D11DeviceContext* deferred = cursor_deferred_.get();
    ID3D11RenderTargetView* rtv = slot_rtv_[slot].get();
    deferred->OMSetRenderTargets(1, &rtv, nullptr);
    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(sd.Width), static_cast<float>(sd.Height), 0.0f, 1.0f};
    deferred->RSSetViewports(1, &vp);
    D3D11_RECT scissor{0, 0, static_cast<LONG>(sd.Width), static_cast<LONG>(sd.Height)};
    deferred->RSSetScissorRects(1, &scissor);
    deferred->OMSetBlendState(cursor_blend_.get(), nullptr, 0xFFFFFFFF);
    deferred->RSSetState(cursor_rs_.get());
    deferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred->IASetInputLayout(nullptr);
    deferred->VSSetShader(cursor_vs_.get(), nullptr, 0);
    ID3D11Buffer* cb_ptr = cursor_cb_.get();
    deferred->VSSetConstantBuffers(0, 1, &cb_ptr);
    deferred->PSSetShader(cursor_ps_.get(), nullptr, 0);
    ID3D11ShaderResourceView* srv = cursor_srv_.get();
    deferred->PSSetShaderResources(0, 1, &srv);
    ID3D11SamplerState* samp = cursor_sampler_.get();
    deferred->PSSetSamplers(0, 1, &samp);
    deferred->Draw(6, 0);
    const HRESULT finish_hr = deferred->FinishCommandList(TRUE, cursor_list_.put());
    if (SUCCEEDED(finish_hr))
        context_->ExecuteCommandList(cursor_list_.get(), TRUE);
}

void DxgiCapture::MarkUnhealthy(const char* issue) {
    health_issue_ = issue;
    faulted_.store(true, std::memory_order_release);
}

void DxgiCapture::Loop() {
    Log::SetThreadName("dxgi-capture");
    ComInit com;
    bool acquired = false;
    while (running_.load(std::memory_order_acquire)) {
        if (!dupe_) {
            MarkUnhealthy("desktop duplication lost (recreate failed)");
            break;
        }
        ComPtr<IDXGIResource> resource;
        DXGI_OUTDUPL_FRAME_INFO info{};
        const HRESULT hr = dupe_->AcquireNextFrame(100, &info, resource.GetAddressOf());
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (hr == DXGI_ERROR_ACCESS_LOST) {
            // Mode change / output gone: duplicate again (OBS's recovery shape). A few
            // tries with the monitor still there usually land; persistent failure is the
            // supervisor's rebuild to handle.
            dupe_ = nullptr;
            for (int attempt = 0; attempt < 20 && running_.load(std::memory_order_acquire); ++attempt) {
                Sleep(50);
                if (DuplicateOutput()) break;
            }
            if (!dupe_) {
                MarkUnhealthy("desktop duplication lost (ACCESS_LOST, recreate failed)");
                break;
            }
            continue;
        }
        if (FAILED(hr)) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "AcquireNextFrame failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
            MarkUnhealthy(buf);
            break;
        }
        acquired = true;
        ComPtr<ID3D11Texture2D> desktop;
        if (FAILED(resource.As(&desktop))) {
            dupe_->ReleaseFrame();
            acquired = false;
            MarkUnhealthy("duplicated frame is not a D3D11 texture");
            break;
        }
        D3D11_TEXTURE2D_DESC td{};
        desktop->GetDesc(&td);
        const uint32_t content_w = td.Width & ~1u;
        const uint32_t content_h = td.Height & ~1u;
        if (const auto step = pending_resize_.OnFrame(content_w, content_h, Width(), Height());
            step == PendingResize::Step::Started)
            Log::Info("capture size change  content=%ux%u  desc=%ux%u  current=%ux%u", content_w, content_h,
                      td.Width, td.Height, Width(), Height());
        {
            std::lock_guard<std::mutex> lock(context_mutex_);
            const uint32_t next_slot = (write_slot_ + 1) % kSlots;
            const uint32_t use_slot =
                next_slot == encoding_slot_.load(std::memory_order_acquire)
                    ? (next_slot + 1) % kSlots
                    : next_slot;
            const D3D11_BOX box{0, 0, 0,
                                (std::min)({td.Width, Width(), td.Width}),
                                (std::min)({td.Height, Height(), td.Height}),
                                1};
            context_->CopySubresourceRegion(stage_[use_slot].get(), 0, 0, 0, 0, desktop.Get(), 0, &box);
            if (cursor_enabled_.load(std::memory_order_acquire)) DrawCursorLocked(info, use_slot);
            write_slot_ = use_slot;
            frames_published_.fetch_add(1, std::memory_order_release);
            latest_slot_.store(use_slot, std::memory_order_release);
            has_frame_.store(true, std::memory_order_release);
        }
        if (frame_event_) SetEvent(frame_event_);  // wakes the pacer out of a held run
        dupe_->ReleaseFrame();
        acquired = false;
    }
    if (acquired && dupe_) dupe_->ReleaseFrame();
}

bool DxgiCapture::Recreate(uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> lock(context_mutex_);
    width_.store(w, std::memory_order_release);
    height_.store(h, std::memory_order_release);
    if (FAILED(CreateStageTextures())) {
        Log::Warn("dxgi capture recreate at %ux%u failed", w, h);
        return false;
    }
    for (auto& rtv : slot_rtv_) rtv = nullptr;  // stage textures were replaced; views are stale
    context_->ClearState();
    context_->Flush();
    if (winrt::com_ptr<IDXGIDevice3> dxgi; SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(dxgi.put())))) dxgi->Trim();
    write_slot_ = 0;
    latest_slot_.store(0, std::memory_order_release);
    encoding_slot_.store(kNoSlot, std::memory_order_release);
    has_frame_.store(false, std::memory_order_release);
    pending_resize_.Clear();
    Log::Info("dxgi capture recreated at %ux%u", w, h);
    return true;
}

bool DxgiCapture::IsHealthy() const {
    if (faulted_.load(std::memory_order_acquire)) return false;
    return device_ && device_->GetDeviceRemovedReason() == S_OK;
}

const char* DxgiCapture::HealthIssue() const {
    if (faulted_.load(std::memory_order_acquire)) return health_issue_.c_str();
    if (device_ && device_->GetDeviceRemovedReason() != S_OK) return "DXGI_ERROR_DEVICE_REMOVED/RESET";
    return "healthy";
}

ICaptureSource::SlotClaim DxgiCapture::ClaimSlotForEncoding() {
    std::lock_guard<std::mutex> lock(context_mutex_);
    const uint32_t slot = latest_slot_.load(std::memory_order_relaxed);
    encoding_slot_.store(slot, std::memory_order_release);
    return {slot, frames_published_.load(std::memory_order_relaxed)};
}

void DxgiCapture::ReadSlotRegionBGRA(uint32_t slot, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                     std::vector<uint8_t>& out_bgra, uint32_t& out_row_pitch) {
    std::lock_guard<std::mutex> lock(context_mutex_);
    out_bgra.clear();
    out_row_pitch = 0;
    if (!readback_staging_ || readback_w_ != w || readback_h_ != h) {
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width            = w;
        sd.Height           = h;
        sd.MipLevels        = 1;
        sd.ArraySize        = 1;
        sd.Format           = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage            = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
        readback_staging_ = nullptr;
        readback_w_ = 0;
        readback_h_ = 0;
        if (FAILED(device_->CreateTexture2D(&sd, nullptr, readback_staging_.put()))) return;
        readback_w_ = w;
        readback_h_ = h;
    }
    D3D11_BOX box{x, y, 0, x + w, y + h, 1};
    context_->CopySubresourceRegion(readback_staging_.get(), 0, 0, 0, 0, stage_[slot].get(), 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(readback_staging_.get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
    out_bgra.resize(static_cast<size_t>(mapped.RowPitch) * h);
    std::memcpy(out_bgra.data(), mapped.pData, out_bgra.size());
    out_row_pitch = mapped.RowPitch;
    context_->Unmap(readback_staging_.get(), 0);
}

void DxgiCapture::ReleaseReadbackStaging() {
    std::lock_guard<std::mutex> lock(context_mutex_);
    readback_staging_ = nullptr;
    readback_w_ = 0;
    readback_h_ = 0;
}

bool DxgiCapture::CopySlotToStagingTexture(uint32_t slot, winrt::com_ptr<ID3D11Texture2D>& out_tex) {
    out_tex = nullptr;
    std::lock_guard<std::mutex> lock(context_mutex_);
    if (slot >= kSlots || !stage_[slot]) return false;
    D3D11_TEXTURE2D_DESC td{};
    stage_[slot]->GetDesc(&td);
    td.Usage          = D3D11_USAGE_STAGING;
    td.BindFlags      = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags      = 0;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, out_tex.put()))) return false;
    context_->CopyResource(out_tex.get(), stage_[slot].get());
    return true;
}

void DxgiCapture::TestInjectItemClosed() { MarkUnhealthy("desktop duplication closed (test injected)"); }

void DxgiCapture::TestInjectDeviceRemoved() { MarkUnhealthy("device-removed injected by faulttest (synthetic, not a real TDR)"); }

void DxgiCapture::TestForceContentSize(uint32_t w, uint32_t h) {
    pending_resize_.OnFrame(w & ~1u, h & ~1u, Width(), Height());
}

}  // namespace ombra
