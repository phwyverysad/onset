#include "ombra/pacer.h"
#include "ombra/log.h"

#include <windows.h>
#include <mmsystem.h>  // timeBeginPeriod/timeEndPeriod (winmm) — the timer fallback path

#include <algorithm>
#include <chrono>

namespace ombra {

namespace {
int64_t QpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

// A steady-clock deadline as a relative 100 ns waitable-timer due time: negative = relative, never
// 0 (0 would be treated as already-expired-and-cancel: some builds fire it immediately without
// waiting), rounded toward the passed deadline.
LONGLONG DueFromNow(std::chrono::steady_clock::time_point target) {
    const auto now = std::chrono::steady_clock::now();
    if (target <= now) return -1;
    const auto rel_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(target - now).count();
    LONGLONG due = -(static_cast<LONGLONG>(rel_ns / 100));
    return due == 0 ? -1 : due;
}

// Arms the manual-reset high-resolution timer to fire at `target`. False if SetWaitableTimerEx
// refused (rare: resource exhaustion, a handle gone bad across a sleep/resume); the caller falls
// back to a plain sleep for that wait and counts it, never logs here (hot path).
bool ArmTimer(HANDLE timer, std::chrono::steady_clock::time_point target) {
    if (!timer) return false;
    LARGE_INTEGER due;
    due.QuadPart = DueFromNow(target);
    return SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0) != FALSE;
}
}  // namespace

void Pacer::Start(ICaptureSource& capture, IVideoEncoder& encoder, uint32_t fps, AuCallback cb,
                   PreEncodeCallback pre_encode_cb, FrameScaler* scaler) {
    // Both auto-reset, created before the thread that waits on them starts. Closed in the
    // destructor, after Stop() has joined the thread.
    if (!stop_event_) stop_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wake_event_.load(std::memory_order_acquire))
        wake_event_.store(CreateEventW(nullptr, FALSE, FALSE, nullptr), std::memory_order_release);
    running_.store(true);
    thread_ = std::thread(&Pacer::Run, this, &capture, &encoder, fps, std::move(cb),
                           std::move(pre_encode_cb), scaler);
}

void Pacer::Stop() {
    running_.store(false);
    if (void* stop = stop_event_) SetEvent(static_cast<HANDLE>(stop));
    if (thread_.joinable()) thread_.join();
}

void Pacer::Wake() {
    if (void* wake = wake_event_.load(std::memory_order_acquire)) SetEvent(static_cast<HANDLE>(wake));
}

Pacer::~Pacer() {
    Stop();
    if (stop_event_) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
    if (void* wake = wake_event_.exchange(nullptr, std::memory_order_acq_rel))
        CloseHandle(static_cast<HANDLE>(wake));
}

void Pacer::Run(ICaptureSource* capture, IVideoEncoder* encoder, uint32_t fps, AuCallback cb,
                 PreEncodeCallback pre_encode_cb, FrameScaler* scaler) {
    Log::SetThreadName("pacer");
    using clock  = std::chrono::steady_clock;
    const auto period = std::chrono::nanoseconds(1'000'000'000ULL / fps);

    // A wake-up that waits for a core shows as a held frame in the clip, at the moments a game is
    // busiest. 1080p60, normal-priority load on all 16 threads, 30 s, three runs each (2026-11-03):
    // late ticks 559/597/96 -> 1/5/1, wait overshoot p99 ~15 -> 0.75 ms, no measurable loss of the
    // load's own throughput. The thread sleeps most of each tick.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    // Timer setup happens once, before the tick loop — this is startup cost, not per-tick cost,
    // so logging here is fine even though nothing in the loop below may log (the hot-loop rule).
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
                                          CREATE_WAITABLE_TIMER_MANUAL_RESET |
                                              CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    bool used_time_begin_period = false;
    if (timer) {
        timer_handle_ = timer;
        backend_used_ = PacerTimerBackend::kHighResWaitableTimer;
        Log::Info("pacer timer backend: high-resolution waitable timer");
    } else {
        // Pre-Windows 10 1803, or the flag is otherwise unsupported. timeBeginPeriod(1) raises
        // the *global* system timer resolution to ~1ms, which sleep_until's underlying wait then
        // inherits — coarser than the waitable timer path and it affects the whole system for as
        // long as this process holds it, but it's a real fallback, not a silent no-op.
        timeBeginPeriod(1);
        used_time_begin_period = true;
        backend_used_ = PacerTimerBackend::kTimeBeginPeriod;
        Log::Info("pacer timer backend: timeBeginPeriod(1) fallback "
                  "(CreateWaitableTimerExW high-res flag unsupported)");
    }

    HANDLE stop_event  = static_cast<HANDLE>(stop_event_);
    HANDLE wake_event  = wake_event_.load(std::memory_order_acquire);
    // The source's "a new frame was published" event, when it has one: lets a held run sleep until
    // the screen actually changes instead of waking every period to discover it didn't. Null for
    // sources without one (test fakes): a held run then just batches its sleeps on the timer.
    HANDLE frame_event = capture->FrameEvent();

    uint64_t   last_frame      = 0;  // SlotClaim::frame of the previous claim
    bool       have_last_frame = false;  // false until the first claim: it always encodes
    uint64_t   tick_index      = 0;  // the next tick's CFR index
    // The output timeline's wall clock. `tick_index` is due at `tick_time`; every tick emitted —
    // encoded or held — moves both on by one period. A held run advances the grid in one step
    // when it wakes (see below), so tick_index / tick_time stay locked to real time however long
    // the loop slept.
    clock::time_point tick_time = clock::now();
    const clock::time_point first_frame_deadline = tick_time + kFirstFrameWait;
    bool       waiting_for_first_frame = true;
    bool       first_record = true;
    // The previous tick repeated the picture before it. Nothing has changed on screen: the next
    // ticks are held (no scaler, no encoder, no AU bytes) until the source publishes a new frame.
    bool       holding = false;

    // A held run batches its sleeps: instead of waking every period to re-submit the same
    // picture, sleep through up to ~100 ms of ticks in one wait (capped so screenshot, preset and
    // health checks stay prompt, and bounded by `batch_periods` at high frame rates) and emit the
    // owed held ticks in one burst on the same tick grid. A new frame wakes the wait at once
    // through the source's frame event. Sources that don't publish one (test fakes) keep the
    // per-tick wait: without the event a batch could sleep straight past a fresh frame.
    const int batch_periods =
        frame_event ? static_cast<int>((std::clamp)(int64_t{100'000'000} / period.count(), int64_t{1}, int64_t{32}))
                    : 1;
    // A wake after a stall of minutes (suspend/resume) must not materialise an hour of held
    // descriptors in one burst: at most a minute's worth are emitted, the rest is a resync-style
    // advance of the grid (counted as dropped ticks, the picture holds across the gap anyway).
    const uint64_t max_hold_burst = static_cast<uint64_t>(fps) * 60;
    LARGE_INTEGER qpf{};
    QueryPerformanceFrequency(&qpf);
    const int64_t period_qpc = (std::max)(int64_t{1}, qpf.QuadPart / static_cast<int64_t>(fps));

    uint32_t preset_seq = 0;

    // Waits until `target` on the high-resolution timer, returning early on Stop(). False when the
    // loop was asked to stop. (The timer's own arm failure falls back to a plain sleep for that
    // one wait and counts it — see TimerArmFailures.)
    auto wait_until = [&](clock::time_point target) -> bool {
        if (timer && ArmTimer(timer, target)) {
            HANDLE handles[2];
            DWORD  n = 0;
            if (stop_event) handles[n++] = stop_event;
            handles[n++] = timer;
            const DWORD r = WaitForMultipleObjects(n, handles, FALSE, INFINITE);
            if (stop_event && r == WAIT_OBJECT_0) return false;
            return running_.load(std::memory_order_relaxed);
        }
        if (timer) ++timer_arm_failures_;
        std::this_thread::sleep_until(target);
        return running_.load(std::memory_order_relaxed);
    };

    // Waits through a held picture: returns on a new frame (frame_event), a Wake() request, Stop,
    // or at `deadline` (the end of this held batch). The timer is armed at the deadline; without
    // one (no timer handle, or arming failed) the wait uses a plain timeout instead.
    auto wait_hold = [&](clock::time_point deadline) {
        bool timer_armed = ArmTimer(timer, deadline);
        if (timer && !timer_armed) ++timer_arm_failures_;
        HANDLE handles[4];
        DWORD  n = 0;
        if (stop_event) handles[n++] = stop_event;
        if (frame_event) handles[n++] = frame_event;
        if (wake_event) handles[n++] = wake_event;
        if (timer_armed) handles[n++] = timer;
        if (n == 0) {
            std::this_thread::sleep_until(deadline);
            return;
        }
        DWORD timeout = INFINITE;
        if (!timer_armed) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
            timeout = left > 0 ? static_cast<DWORD>(left) : 0;
        }
        WaitForMultipleObjects(n, handles, FALSE, timeout);
    };

    // Emits one held tick on the timeline: no scaler, no encoder, no AU bytes. The muxer times
    // video by tick index and holds the previous sample's picture across the delta, so all the
    // ring needs is the descriptor (ring.Append with length 0, repeated).
    const IVideoEncoder::AccessUnit held_au{nullptr, 0, false, true};
    auto emit_held = [&](uint64_t index, int64_t qpc) {
        if (recorder_) {
            FlightRecord br;
            br.flags |= FlightRecord::kDuplicate;
            br.qpc = qpc;
            recorder_->Push(br);
        }
        const Tick t{index, qpc, true};
        cb(held_au, t);
        ++duplicate_ticks_;
        ++ticks_submitted_;
    };

    while (running_.load(std::memory_order_relaxed)) {
        // Between two encodes and before the wait, so the change (0.1-0.6 ms on NVENC) comes out of
        // the tick's slack, not its encode time. Tried once per new value: a refused one waits for
        // the next Open, which reads the same wanted preset.
        if (preset_wanted_) {
            const int want = preset_wanted_->load(std::memory_order_relaxed);
            if (want != preset_tried_ && want >= 1 && want <= 7) {
                preset_tried_ = want;
                const auto result = encoder->SetPreset(PresetName(want));
                preset_report_.store(++preset_seq << 8 | static_cast<uint32_t>(want) << 4 | static_cast<uint32_t>(result),
                                     std::memory_order_release);
                if (encoder->Faulted()) {
                    running_.store(false, std::memory_order_release);
                    break;
                }
            }
        }

        FlightRecord rec;  // this tick's line in the flight recorder, pushed once it's encoded/held

        if (holding) {
            // Nothing new has arrived since the last tick: sleep through this batch of ticks, or
            // until the source publishes a frame / Wake() / Stop(). Then emit the held ticks that
            // came due and claim the source once below to see whether it has a new picture for
            // the latest of them.
            const auto deadline = tick_time + period * (batch_periods - 1);
            wait_hold(deadline);
            if (!running_.load(std::memory_order_relaxed)) break;
            // Checked once per wake (cheap — see Capture::IsHealthy's comment): a fault is caught
            // before this tick claims a slot from a capture session that's already gone.
            if (!capture->IsHealthy()) {
                running_.store(false, std::memory_order_release);
                break;
            }
            const auto woke = clock::now();
            uint64_t   slots = 0;
            if (woke >= tick_time) slots = static_cast<uint64_t>((woke - tick_time) / period) + 1;
            // The latest due slot is claimed and emitted below; the older ones are held ticks.
            if (slots > 1) {
                uint64_t held = slots - 1;
                if (held > max_hold_burst) {
                    const uint64_t dropped = held - max_hold_burst;
                    tick_index += dropped;
                    tick_time  += period * dropped;
                    ++resync_count_;
                    held = max_hold_burst;
                }
                const int64_t last_qpc = QpcNow();
                const int64_t base_qpc = last_qpc - static_cast<int64_t>(held) * period_qpc;
                for (uint64_t i = 0; i < held; ++i)
                    emit_held(tick_index + i, base_qpc + static_cast<int64_t>(i) * period_qpc);
                tick_index += held;
                tick_time  += period * held;
            }
        } else {
            // Active pacing: one tick per grid slot.
            const auto now = clock::now();
            if (now > tick_time) {
                ++late_ticks_;  // already past deadline before we even waited
                rec.flags |= FlightRecord::kLate;
            }

            // If the pacer has fallen more than a full period behind (a stall — GPU contention, a
            // debugger pause, whatever), waiting for tick_time would return instantly for every
            // backlogged tick and burst-submit them to "catch up." That bunches frames instead of
            // dropping them, which breaks the frames<->wall-time relationship the ring's save window
            // depends on. Resync instead: drop the backlog, count it, and resume on the next tick of the
            // same grid. tick_index skips the dropped ticks too, so the frame before the gap plays
            // through it: the mux times video by index and audio by QPC, and an index that only counted
            // submitted frames made an overloaded encoder's clips sped up and out of sync.
            if (now > tick_time + period) {
                const auto skipped = (now - tick_time) / period + 1;
                tick_time += skipped * period;
                if (!waiting_for_first_frame) tick_index += static_cast<uint64_t>(skipped);
                ++resync_count_;
                rec.flags |= FlightRecord::kResync;
                rec.skipped = static_cast<uint8_t>(std::min<int64_t>(skipped, 255));
            }
            if (!wait_until(tick_time)) break;

            const auto woke = clock::now();
            const double overshoot_ms = std::chrono::duration<double, std::milli>(woke - tick_time).count();
            wait_overshoot_ms_.Record(overshoot_ms);
            rec.overshoot_us = static_cast<uint16_t>(std::clamp(overshoot_ms * 1000.0, 0.0, 65535.0));

            // DXGI_ERROR_DEVICE_REMOVED/RESET and "WGC item closed" are recoverable at
            // runtime, never a die() here. Checked once per tick (cheap — see Capture::IsHealthy's
            // comment) so a fault is caught before this tick claims a slot from a capture session
            // that's already gone. Stopping the loop and returning is this thread's whole
            // responsibility; PipelineSupervisor's watchdog is what notices
            // TicksSubmitted() has stopped advancing / capture->IsHealthy() is false and rebuilds —
            // this function does not know it is being supervised.
            if (!capture->IsHealthy()) {
                running_.store(false, std::memory_order_release);
                break;
            }

            // Before the claim, so a skipped tick leaves no slot marked as encoding, and before
            // tick_index moves, so the first AU is still index 0 and the timeline has no gap.
            if (waiting_for_first_frame) {
                if (!capture->HasFrame() && woke < first_frame_deadline) {
                    ++first_frame_wait_ticks_;
                    tick_time += period;
                    continue;
                }
                waiting_for_first_frame = false;
            }
        }

        ICaptureSource::SlotClaim claim    = capture->ClaimSlotForEncoding();
        bool                      repeated = have_last_frame && claim.frame == last_frame;
        if (repeated && frame_event && !holding) {
            // The tick can land a hair before the source publishes its next frame (two clocks:
            // the pacer's grid and WGC's/synthetic capture's own present thread), so a single
            // repeated claim is usually jitter, not a held screen. Give the source the rest of
            // this tick's slot to deliver a newer frame before calling it held; only a frame
            // still absent when the next tick is due is a real hold. The event was possibly
            // left signaled by the publish we already hold (the claim above raced it), so drain
            // it and look again before waiting on it.
            const auto deadline = tick_time + period;
            for (;;) {
                if (!running_.load(std::memory_order_relaxed)) break;
                if (!capture->IsHealthy()) {
                    running_.store(false, std::memory_order_release);
                    break;
                }
                capture->ReleaseEncodingSlot();
                WaitForSingleObject(frame_event, 0);  // drops a signal for the frame already claimed
                claim    = capture->ClaimSlotForEncoding();
                repeated = claim.frame == last_frame;
                if (!repeated || clock::now() >= deadline) break;
                wait_hold(deadline);
            }
            if (!running_.load(std::memory_order_relaxed)) {
                capture->ReleaseEncodingSlot();
                break;
            }
        }
        const uint32_t slot = claim.slot;
        have_last_frame = true;
        last_frame = claim.frame;
        if (repeated) rec.flags |= FlightRecord::kDuplicate;

        Tick tick{tick_index, QpcNow(), repeated};
        if (pre_encode_cb) pre_encode_cb(*capture, slot, tick);

        if (repeated) {
            // Held tick: the source has nothing newer than the picture the last tick showed, so
            // the scaler and the encoder are not touched at all. Encoding every held tick was
            // the price of a still screen on AV1/HEVC (where a byte-identical replay is rejected
            // by decoders, so each duplicate tick went through the encoder); on every codec the
            // ring only needs the timeline entry, because the mux holds the previous sample's
            // picture across this tick's index (the stts delta).
            if (recorder_) {
                rec.qpc      = tick.qpc;
                rec.au_bytes = 0;
                if (first_record) rec.flags |= FlightRecord::kFirst;
                first_record = false;
                recorder_->Push(rec);
            }
            cb(held_au, tick);
            capture->ReleaseEncodingSlot();
            ++duplicate_ticks_;
            ++ticks_submitted_;
            ++tick_index;
            tick_time += period;
            holding = true;
            continue;
        }

        // A fresh frame: scale/encode it, hand the AU to the ring.
        const auto encode_start = clock::now();
        IVideoEncoder::AccessUnit au;
        if (scaler) {
            scaler->Scale(slot);
            au = encoder->EncodeSlot(0, scaler->Width(), scaler->Height(), tick_index);
        } else {
            au = encoder->EncodeSlot(slot, capture->Width(), capture->Height(), tick_index);
        }
        const double encode_ms = std::chrono::duration<double, std::milli>(clock::now() - encode_start).count();
        encode_ms_.Record(encode_ms);
        if (recorder_) {
            rec.qpc       = tick.qpc;
            rec.encode_us = static_cast<uint32_t>(std::min(encode_ms * 1000.0, 4.0e9));
            rec.au_bytes  = au.ok ? static_cast<uint32_t>(std::min<size_t>(au.size, UINT32_MAX)) : 0;
            if (au.ok && au.is_keyframe) rec.flags |= FlightRecord::kKeyframe;
            if (!au.ok) rec.flags |= FlightRecord::kEncodeFail;
            if (first_record) rec.flags |= FlightRecord::kFirst;
            first_record = false;
            recorder_->Push(rec);
        }
        if (!au.ok) {
            // encoder->FaultReason() already logged once from inside EncodeSlot (Encoder::
            // ReportFault) — nothing more to do here than stop cleanly. `cb` must not run: `au`
            // carries no valid data (Encoder::AccessUnit's contract, encoder.h).
            capture->ReleaseEncodingSlot();
            running_.store(false, std::memory_order_release);
            break;
        }
        cb(au, tick);
        encoder->UnlockLast();
        capture->ReleaseEncodingSlot();
        if (encoder->Faulted()) {
            // UnlockLast() failed after a successful EncodeSlot — this tick's AU was still valid
            // and already handed to `cb` (already appended to the ring), so finish the loop body
            // normally and stop only *after* counting this tick, rather than discarding a tick
            // that was genuinely good.
            ++ticks_submitted_;
            ++tick_index;
            running_.store(false, std::memory_order_release);
            break;
        }

        ++ticks_submitted_;
        ++tick_index;
        tick_time += period;
        holding = false;
    }

    // Off the tick path: the loop has ended.
    Log::Info("pacer stopped  first-frame wait %llu ticks%s",
              static_cast<unsigned long long>(first_frame_wait_ticks_.load()),
              waiting_for_first_frame ? " (no frame yet)" : "");
    if (timer) CloseHandle(timer);
    if (used_time_begin_period) timeEndPeriod(1);
    timer_handle_ = nullptr;
}

PacerLatencyStats Pacer::ComputeLatencyStats() const {
    const auto overshoot = wait_overshoot_ms_.Read();
    const auto encode    = encode_ms_.Read();
    PacerLatencyStats stats;
    stats.wait_overshoot_p50_ms = overshoot.Percentile(0.50);
    stats.wait_overshoot_p99_ms = overshoot.Percentile(0.99);
    stats.encode_p50_ms         = encode.Percentile(0.50);
    stats.encode_p99_ms         = encode.Percentile(0.99);
    return stats;
}

Pacer::PresetReport Pacer::LastPresetChange() const {
    const uint32_t v = preset_report_.load(std::memory_order_acquire);
    return {v >> 8, static_cast<int>(v >> 4 & 0xF), static_cast<IVideoEncoder::PresetChange>(v & 0xF)};
}

TickCounters Pacer::ReadCounters() const {
    TickCounters c;
    c.ticks          = ticks_submitted_.load(std::memory_order_relaxed);
    c.duplicates     = duplicate_ticks_.load(std::memory_order_relaxed);
    c.late           = late_ticks_.load(std::memory_order_relaxed);
    c.resyncs        = resync_count_.load(std::memory_order_relaxed);
    c.wait_overshoot = wait_overshoot_ms_.Read();
    c.encode         = encode_ms_.Read();
    return c;
}

}  // namespace ombra
