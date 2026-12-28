#include "ombra-ui/clip_player.h"

#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/paths.h"

#include <mfapi.h>
#include <mferror.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

namespace {

// The bundled preview transcoder, next to this executable: decoder\ffmpeg.exe (installed) or
// ffmpeg.exe beside it. A build from source has neither, and clips need the system decoders then.
std::wstring PreviewDecoderExe() {
    wchar_t exe[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::wstring dir(exe, n);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    dir.resize(slash + 1);
    for (const wchar_t* rel : {L"decoder\\ffmpeg.exe", L"ffmpeg.exe"}) {
        const std::wstring path = dir + rel;
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return path;
    }
    return {};
}

// Cached H.264 previews live under data_dir\preview, named from the source path, size and mtime so
// an edited or replaced file never reuses an old preview.
std::wstring PreviewPathFor(const std::wstring& source) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (source.empty() || !GetFileAttributesExW(source.c_str(), GetFileExInfoStandard, &fad)) return {};
    const std::wstring base = ombra::Instance().data_dir;
    if (base.empty()) return {};
    const std::wstring dir = base + L"\\preview";
    CreateDirectoryW(dir.c_str(), nullptr);
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](const void* p, size_t bytes) {
        const auto* b = static_cast<const unsigned char*>(p);
        for (size_t i = 0; i < bytes; ++i) {
            h ^= b[i];
            h *= 1099511628211ull;
        }
    };
    std::wstring lower = source;
    for (wchar_t& c : lower)
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    mix(lower.data(), lower.size() * sizeof(wchar_t));
    mix(&fad.nFileSizeLow, sizeof(fad.nFileSizeLow));
    mix(&fad.nFileSizeHigh, sizeof(fad.nFileSizeHigh));
    mix(&fad.ftLastWriteTime, sizeof(fad.ftLastWriteTime));
    wchar_t name[64];
    swprintf_s(name, L"preview-%016llx.mp4", static_cast<unsigned long long>(h));
    return dir + L"\\" + name;
}

// Previews are a cache: drop ones nobody has opened in a week so the folder cannot grow forever.
void PrunePreviews(const std::wstring& dir) {
    if (dir.empty()) return;
    const std::wstring pattern = dir + L"\\preview-*.mp4";
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER now_u{}, then_u{};
    now_u.LowPart = now.dwLowDateTime;
    now_u.HighPart = now.dwHighDateTime;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        then_u.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        then_u.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        // FILETIME is 100 ns units; a week is 7 * 24 * 3600 * 10^7.
        if (now_u.QuadPart > then_u.QuadPart && now_u.QuadPart - then_u.QuadPart > 6048000000000ull) {
            const std::wstring full = dir + L"\\" + fd.cFileName;
            DeleteFileW(full.c_str());
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

// Runs the bundled ffmpeg once: the source clip -> dst (H.264 video, audio streams copied).
// Writes dst.part and renames on success; cancelled stops the child. nullptr on cancel/failure.
bool TranscodePreview(const std::wstring& ffmpeg, const std::wstring& src, const std::wstring& dst,
                      const std::atomic<bool>& cancel) {
    const std::wstring part = dst + L".part";
    DeleteFileW(part.c_str());
    const std::wstring cmd = L"\"" + ffmpeg + L"\" -hide_banner -loglevel error -nostdin -y -i \"" + src +
                             L"\" -map 0:v:0 -map 0:a? -c:v libx264 -preset ultrafast -crf 18 -pix_fmt yuv420p "
                             L"-c:a copy -movflags +faststart -f mp4 \"" + part + L"\"";
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(ffmpeg.c_str(), buf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
        ombra::Log::Warn("clips: couldn't start the bundled preview transcoder (err=%lu)", GetLastError());
        return false;
    }
    bool cancelled = false;
    for (;;) {
        const DWORD w = WaitForSingleObject(pi.hProcess, 100);
        if (w == WAIT_OBJECT_0) break;
        if (cancel.load(std::memory_order_acquire)) {
            cancelled = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (cancelled) {
        DeleteFileW(part.c_str());
        return false;
    }
    if (code != 0) {
        ombra::Log::Warn("clips: bundled preview transcoder exited with %lu", static_cast<unsigned long>(code));
        DeleteFileW(part.c_str());
        return false;
    }
    DeleteFileW(dst.c_str());
    if (!MoveFileExW(part.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(part.c_str());
        return false;
    }
    return true;
}

}  // namespace

bool ClipPlayer::PreviewFallbackAvailable() { return !PreviewDecoderExe().empty(); }

// The engine requires a callback; Tick polls GetReadyState/GetError instead of trusting events,
// which can belong to the previous source.
class ClipPlayer::Notify final : public IMFMediaEngineNotify {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *out = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }
    STDMETHODIMP EventNotify(DWORD, DWORD_PTR, DWORD) override { return S_OK; }

private:
    std::atomic<ULONG> refs_{1};
};

ClipPlayer::ClipPlayer() = default;

ClipPlayer::~ClipPlayer() {
    CancelPreview();
    if (engine_) engine_->Shutdown();
    engine_ex_.Reset();
    engine_.Reset();
    frame_.Reset();
    manager_.Reset();
    device_.Reset();
    if (notify_) notify_->Release();
    if (mf_started_) MFShutdown();
}

bool ClipPlayer::Init(ID3D11Device* device) {
    if (engine_) return true;
    if (!device || FAILED(MFStartup(MF_VERSION))) return false;
    mf_started_ = true;
    device_ = device;
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) mt->SetMultithreadProtected(TRUE);

    UINT token = 0;
    if (FAILED(MFCreateDXGIDeviceManager(&token, &manager_)) || FAILED(manager_->ResetDevice(device_.Get(), token))) {
        ombra::Log::Warn("clips: no DXGI device manager; preview unavailable");
        return false;
    }
    ComPtr<IMFMediaEngineClassFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return false;
    notify_ = new Notify();
    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(&attr, 3);
    attr->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, manager_.Get());
    attr->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify_);
    attr->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    const HRESULT hr = factory->CreateInstance(0, attr.Get(), &engine_);
    if (FAILED(hr)) {
        ombra::Log::Warn("clips: IMFMediaEngine creation failed (0x%08lX); preview unavailable", static_cast<unsigned long>(hr));
        engine_.Reset();
        return false;
    }
    engine_.As(&engine_ex_);
    engine_->SetMuted(muted_);
    engine_->SetVolume(volume_);
    SetRate(rate_);
    return true;
}

void ClipPlayer::SetSourceFile(const std::wstring& path) {
    state_ = State::Loading;
    streams_selected_ = false;
    selection_dirty_ = false;
    selection_pending_ = false;
    play_when_ready_ = false;
    audio_streams_.clear();
    audio_enabled_.clear();
    error_.clear();
    have_frame_ = false;
    engine_->Pause();
    BSTR url = SysAllocString(path.c_str());
    engine_->SetSource(url);
    SysFreeString(url);
}

void ClipPlayer::Open(const std::wstring& path, bool via_preview) {
    if (!engine_) return;
    LogPacing();
    CancelPreview();
    source_path_ = path;
    preview_source_.clear();
    pending_preview_.clear();
    tried_preview_ = false;
    preview_switch_pending_ = false;
    pending_seek_ = -1.0;
    pending_play_ = false;
    loop_start_ = loop_end_ = 0.0;
    // Clips in AV1 or HEVC are previewed through the bundled transcoder from the start: it needs
    // no Windows codec extension, and works the same on a clean Windows and on one whose Store
    // decoder is broken.
    if (via_preview && PreviewFallbackAvailable() && StartPreviewFallback()) return;
    SetSourceFile(path);
}

void ClipPlayer::CancelPreview() {
    preview_cancel_.store(true, std::memory_order_release);
    if (preview_thread_.joinable()) preview_thread_.join();
    preview_cancel_.store(false, std::memory_order_relaxed);
    preview_done_.store(0, std::memory_order_relaxed);
    preparing_preview_ = false;
}

bool ClipPlayer::StartPreviewFallback() {
    if (tried_preview_ || source_path_.empty()) return false;
    tried_preview_ = true;
    const std::wstring ffmpeg = PreviewDecoderExe();
    if (ffmpeg.empty()) return false;
    const std::wstring dst = PreviewPathFor(source_path_);
    if (dst.empty()) return false;
    // Remember where playback was and whether it was playing, to restore after the switch.
    if (state_ == State::Ready) {
        const double t = engine_->GetCurrentTime();
        if (std::isfinite(t) && t > 0.0) pending_seek_ = t;
        pending_play_ = !engine_->IsPaused() && !engine_->IsEnded();
    }
    engine_->Pause();
    engine_->SetSource(nullptr);
    have_frame_ = false;
    error_.clear();
    state_ = State::Loading;
    WIN32_FILE_ATTRIBUTE_DATA cached{};
    if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &cached) &&
        (cached.nFileSizeHigh > 0 || cached.nFileSizeLow > 0)) {
        preview_source_ = dst;
        SwitchToPreviewSource();
        return true;
    }
    pending_preview_ = dst;
    preparing_preview_ = true;
    preview_done_.store(0, std::memory_order_relaxed);
    preview_cancel_.store(false, std::memory_order_relaxed);
    const std::wstring dir = dst.substr(0, dst.find_last_of(L'\\'));
    ombra::Log::Info("clips: bundled preview transcoder for \"%ls\"", source_path_.c_str());
    preview_thread_ = std::thread([this, ffmpeg, src = source_path_, dst, part_dir = dir] {
        const DWORD started = GetTickCount();
        PrunePreviews(part_dir);
        const std::atomic<bool>& cancel = preview_cancel_;
        const bool ok = TranscodePreview(ffmpeg, src, dst, cancel);
        ombra::Log::Info("clips: preview transcode %s in %lu ms",
                         ok ? "ready" : (preview_cancel_.load(std::memory_order_acquire) ? "cancelled" : "failed"),
                         static_cast<unsigned long>(GetTickCount() - started));
        preview_done_.store(ok ? 1 : -1, std::memory_order_release);
    });
    return true;
}

void ClipPlayer::SwitchToPreviewSource() {
    preview_switch_pending_ = true;
    preparing_preview_ = false;
    state_ = State::Loading;
    streams_selected_ = false;
    selection_dirty_ = false;
    selection_pending_ = false;
    play_when_ready_ = false;
    audio_streams_.clear();
    audio_enabled_.clear();
    error_.clear();
    have_frame_ = false;
    engine_->Pause();
    BSTR url = SysAllocString(preview_source_.c_str());
    engine_->SetSource(url);
    SysFreeString(url);
}

void ClipPlayer::Close() {
    if (!engine_) return;
    LogPacing();
    CancelPreview();
    preview_switch_pending_ = false;
    pending_seek_ = -1.0;
    pending_play_ = false;
    source_path_.clear();
    preview_source_.clear();
    pending_preview_.clear();
    engine_->Pause();
    // An empty source unloads the file (and its decoder surfaces) but keeps the engine.
    engine_->SetSource(nullptr);
    state_ = State::Empty;
    have_frame_ = false;
}

void ClipPlayer::Play() {
    if (!engine_) return;
    if (state_ == State::Loading) {  // Space right after opening a clip: play once it's loaded
        play_when_ready_ = true;
        return;
    }
    if (state_ != State::Ready) return;
    if (engine_->IsEnded()) engine_->SetCurrentTime(loop_end_ > loop_start_ ? loop_start_ : 0.0);
    if (selection_dirty_) {
        selection_dirty_ = false;
        engine_ex_->ApplyStreamSelections();
        selection_pending_ = true;
    }
    const double at = engine_->GetCurrentTime();
    engine_->Play();
    if (selection_pending_) {
        selection_pending_ = false;
        engine_->SetCurrentTime(at);
    }
}

void ClipPlayer::Pause() {
    play_when_ready_ = false;
    if (engine_) engine_->Pause();
    LogPacing();
}

bool ClipPlayer::Playing() const {
    if (engine_ && state_ == State::Loading) return play_when_ready_;
    return engine_ && state_ == State::Ready && !engine_->IsPaused() && !engine_->IsEnded();
}

void ClipPlayer::Seek(double seconds) {
    if (!engine_ || state_ != State::Ready) return;
    LogPacing();
    const double t = std::clamp(seconds, 0.0, Duration());
    // Normal (exact) mode said explicitly: frame stepping relies on it, and approximate would snap
    // to a keyframe.
    if (!engine_ex_ || FAILED(engine_ex_->SetCurrentTimeEx(t, MF_MEDIA_ENGINE_SEEK_MODE_NORMAL))) engine_->SetCurrentTime(t);
}

void ClipPlayer::SeekApprox(double seconds) {
    if (!engine_ || state_ != State::Ready) return;
    const double t = std::clamp(seconds, 0.0, Duration());
    // Approximate mode snaps to a keyframe: the decoder only has to decode one I-frame, so a drag
    // that seeks many times a second gets a picture back between moves instead of cancelling an
    // exact seek (which decodes from the keyframe to the target) over and over.
    if (!engine_ex_ || FAILED(engine_ex_->SetCurrentTimeEx(t, MF_MEDIA_ENGINE_SEEK_MODE_APPROXIMATE))) engine_->SetCurrentTime(t);
}

double ClipPlayer::Position() const { return engine_ && state_ == State::Ready ? engine_->GetCurrentTime() : 0.0; }

double ClipPlayer::Duration() const {
    if (!engine_ || state_ != State::Ready) return 0.0;
    const double d = engine_->GetDuration();
    return std::isfinite(d) ? d : 0.0;
}

void ClipPlayer::SetMuted(bool muted) {
    muted_ = muted;
    if (engine_) engine_->SetMuted(muted);
}

void ClipPlayer::SetVolume(double volume) {
    volume_ = std::clamp(volume, 0.0, 1.0);
    if (engine_) engine_->SetVolume(volume_);
}

void ClipPlayer::SetRate(double rate) {
    rate_ = rate;
    pacing_.last_pts = -1;
    if (!engine_) return;
    // The default rate is what a new source starts at; the other is the one playing now.
    engine_->SetDefaultPlaybackRate(rate_);
    engine_->SetPlaybackRate(rate_);
}

void ClipPlayer::SetAudioTrackEnabled(size_t index, bool enabled) {
    if (!engine_ex_ || index >= audio_streams_.size() || audio_enabled_[index] == enabled) return;
    audio_enabled_[index] = enabled;
    engine_ex_->SetStreamSelection(audio_streams_[index], enabled);
    if (!Playing()) {
        selection_dirty_ = true;  // applied by the next Play (selection_dirty_)
        return;
    }
    engine_ex_->ApplyStreamSelections();
    selection_pending_ = true;
}

bool ClipPlayer::EnsureFrame(UINT, UINT) {
    if (!video_w_ || !video_h_) return false;
    // Native size, always: TransferVideoFrame then copies 1:1 (no MF scaling), and the one
    // remaining scale -- the D2D draw into the video rect -- uses high-quality cubic
    // (clips_screen.cpp). The old fit-to-panel texture double-filtered every frame soft.
    const UINT w = video_w_;
    const UINT h = video_h_;
    if (frame_) {
        D3D11_TEXTURE2D_DESC d{};
        frame_->GetDesc(&d);
        if (d.Width == w && d.Height == h) return true;
        frame_.Reset();
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &frame_))) return false;
    ++frame_generation_;
    have_frame_ = false;  // a new texture holds nothing until the next transfer
    return true;
}

bool ClipPlayer::Tick(UINT max_w, UINT max_h) {
    if (!engine_ || state_ == State::Empty) return false;
    bool changed = false;

    // The bundled preview transcoder runs on its own thread while the clip looks like it is
    // loading; once it ends, the engine opens the H.264 preview in place of the source.
    if (preparing_preview_) {
        const int done = preview_done_.load(std::memory_order_acquire);
        if (done == 0) return false;
        if (preview_thread_.joinable()) preview_thread_.join();
        preparing_preview_ = false;
        if (done > 0) {
            preview_source_ = pending_preview_;
            SwitchToPreviewSource();
            return true;
        }
        if (preview_cancel_.load(std::memory_order_acquire)) return false;
        state_ = State::Failed;
        error_ = N_(L"Couldn't prepare a preview for this clip");
        return true;
    }

    // State comes from the engine itself, not from the notify flags: switching clips quickly, the
    // previous source's late events (an error from unloading it, its LOADEDDATA) would otherwise be
    // read as the new clip's.
    auto source_error = [this]() -> USHORT {
        ComPtr<IMFMediaError> err;
        if (FAILED(engine_->GetError(&err)) || !err) return MF_MEDIA_ENGINE_ERR_NOERROR;
        return err->GetErrorCode();
    };
    if (state_ == State::Loading) {
        if (const USHORT code = source_error(); code != MF_MEDIA_ENGINE_ERR_NOERROR) {
            ComPtr<IMFMediaError> err;
            engine_->GetError(&err);
            const HRESULT hr = err ? err->GetExtendedErrorCode() : E_FAIL;
            ombra::Log::Warn("clips: media engine error %u hr=0x%08lX", code, static_cast<unsigned long>(hr));
            // No decoder for this clip's codec (or the Store decoder failed): fall back to the
            // bundled transcoder's H.264 preview when this build carries one.
            if (StartPreviewFallback()) return true;
            state_ = State::Failed;
            wchar_t buf[96];
            swprintf_s(buf, L"This clip can't be played (error %u, 0x%08lX)", code, static_cast<unsigned long>(hr));
            error_ = buf;
            return true;
        }
        const USHORT ready = engine_->GetReadyState();
        if (ready < MF_MEDIA_ENGINE_READY_HAVE_METADATA) return false;
        DWORD w = 0, h = 0;
        engine_->GetNativeVideoSize(&w, &h);
        video_w_ = w;
        video_h_ = h;
        // Every audio track plays, as the clip sounds with all of them: on its own the engine
        // picks one per alternate group (it picked Mic over Desktop on the user's clips).
        if (engine_ex_ && !streams_selected_) {
            streams_selected_ = true;
            DWORD streams = 0;
            engine_ex_->GetNumberOfStreams(&streams);
            for (DWORD i = 0; i < streams; ++i) {
                PROPVARIANT v;
                PropVariantInit(&v);
                if (SUCCEEDED(engine_ex_->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &v)) && v.vt == VT_CLSID &&
                    *v.puuid == MFMediaType_Audio) {
                    engine_ex_->SetStreamSelection(i, TRUE);
                    audio_streams_.push_back(i);
                    audio_enabled_.push_back(true);
                }
                PropVariantClear(&v);
            }
            selection_dirty_ = true;  // applied by the first Play
        }
        if (ready < MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) return false;
        state_ = State::Ready;
        preview_switch_pending_ = false;
        if (play_when_ready_) {
            play_when_ready_ = false;
            if (selection_dirty_) engine_ex_->ApplyStreamSelections();
            selection_dirty_ = selection_pending_ = false;  // from 0 either way
            engine_->Play();
        }
        // A switched-to preview restores where the original source was and whether it played.
        const double restore = pending_seek_;
        const bool play_after = pending_play_;
        pending_seek_ = -1.0;
        pending_play_ = false;
        if (restore >= 0.0) {
            const double dur = Duration();
            const double t = std::clamp(restore, 0.0, dur > 0.0 ? dur : restore);
            if (engine_ex_) engine_ex_->SetCurrentTimeEx(t, MF_MEDIA_ENGINE_SEEK_MODE_NORMAL);
            else engine_->SetCurrentTime(t);
        }
        if (play_after) Play();
        changed = true;
    }
    if (state_ != State::Ready) return changed;

    if (const USHORT code = source_error(); code != MF_MEDIA_ENGINE_ERR_NOERROR) {
        ComPtr<IMFMediaError> err;
        engine_->GetError(&err);
        const HRESULT hr = err ? err->GetExtendedErrorCode() : E_FAIL;
        // The engine loaded the source but could not decode it (missing or broken Store decoder,
        // or a damaged frame mid-clip): try the bundled H.264 preview before giving up.
        ombra::Log::Warn("clips: media engine error %u hr=0x%08lX at %.2f s", code,
                         static_cast<unsigned long>(hr), Position());
        if (StartPreviewFallback()) return true;
        state_ = State::Failed;
        error_ = N_(L"Playback stopped with an error");  // translated where it's drawn (clips_screen.cpp)
        return true;
    }
    if (loop_end_ > loop_start_ && !engine_->IsPaused() && engine_->GetCurrentTime() >= loop_end_) {
        engine_->SetCurrentTime(loop_start_);
        pacing_.last_pts = -1;
    }

    LONGLONG pts = 0;
    if (!EnsureFrame(max_w, max_h)) return changed;
    const bool new_frame = engine_->OnVideoStreamTick(&pts) == S_OK;
    if (new_frame || !have_frame_) {
        D3D11_TEXTURE2D_DESC d{};
        frame_->GetDesc(&d);
        const MFVideoNormalizedRect src{0.0f, 0.0f, 1.0f, 1.0f};
        const RECT dst{0, 0, static_cast<LONG>(d.Width), static_cast<LONG>(d.Height)};
        const MFARGB border{0, 0, 0, 255};
        if (SUCCEEDED(engine_->TransferVideoFrame(frame_.Get(), &src, &dst, &border))) {
            have_frame_ = true;
            changed = true;
            if (new_frame && !engine_->IsPaused() && rate_ == 1.0) NotePacing(pts);
        }
    }
    return changed;
}

void ClipPlayer::NotePacing(LONGLONG pts) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    Pacing& p = pacing_;
    if (p.last_pts >= 0 && pts > p.last_pts) {
        const LONGLONG step = pts - p.last_pts;
        if (!p.frame_step || step < p.frame_step) p.frame_step = step;
        if (step * 2 > p.frame_step * 3) p.skipped += static_cast<uint32_t>((step + p.frame_step / 2) / p.frame_step - 1);
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        p.wall_ms.push_back(static_cast<float>(double(now.QuadPart - p.last_qpc) * 1000.0 / double(f.QuadPart)));
        ++p.frames;
    }
    p.last_pts = pts;
    p.last_qpc = now.QuadPart;
}

void ClipPlayer::LogPacing() {
    Pacing& p = pacing_;
    if (p.frames >= 30 && p.frame_step > 0) {
        std::vector<float> w = p.wall_ms;
        std::sort(w.begin(), w.end());
        double mean = 0.0, var = 0.0;
        for (float v : w) mean += v;
        mean /= double(w.size());
        for (float v : w) var += (v - mean) * (v - mean);
        ombra::Log::Info("clips: played %u frames at %.1f fps, %u skipped; interval mean %.1f sd %.1f "
                         "p5 %.1f p95 %.1f max %.1f ms",
                         p.frames, 1e7 / double(p.frame_step), p.skipped, mean, std::sqrt(var / double(w.size())),
                         w[w.size() * 5 / 100], w[w.size() * 95 / 100], w.back());
    }
    p = Pacing{};
}

bool ClipPlayer::HasDecoder(const GUID& subtype) {
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, subtype};
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_ALL, &in, nullptr, &acts, &count))) return false;
    for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
    CoTaskMemFree(acts);
    return count > 0;
}

}  // namespace ombra_ui
