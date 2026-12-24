// What is hurting clips right now, for get_status.conditions: kinds and numbers only. The UI
// words each kind; the engine decides when one applies, so every client reads the same verdict.
#pragma once

#include <chrono>
#include <optional>
#include <string>

namespace ombra {

// A save's frames right now (get_status.frames): stored, of them repeated, and dropped.
struct FrameCounts {
    double seconds = 0, frames = 0, repeated = 0, dropped = 0;
};

enum class ConditionSeverity { Warning, Danger };

// The one frame condition, or None. Drops win over a slow source: they're Ombra's own, and two
// entries for one stutter would count twice.
struct FrameCondition {
    enum class Kind { None, FramesDropped, SourceFps, PresetSlow } kind = Kind::None;
    ConditionSeverity severity = ConditionSeverity::Warning;
    double seconds = 0;      // the span judged
    double dropped_pct = 0;  // FramesDropped, PresetSlow
    double sent_fps = 0;     // SourceFps: new frames per second
    double fps = 0;          // SourceFps: the output rate
    int    preset = 0;       // PresetSlow: the explicit preset (PresetIndex) that can't keep up
};

// `fps` is the output rate. `judge_source`: the source is a running game, whose repeated frames
// mean it rendered below the output rate. A display or a window repeats frames whenever it stands
// still, and its clip doesn't stutter for it.
inline FrameCondition JudgeFrames(const FrameCounts& in, double fps, bool judge_source) {
    FrameCondition out;
    // Too little footage to say anything: the first seconds after a start or a rebuild.
    if (in.seconds < 10 || in.frames <= 0) return out;
    out.seconds = in.seconds;
    // Thresholds as OBS's stats dock colours skipped frames: over 1% a warning, over 5% an error.
    const double dropped_pct = in.dropped * 100.0 / (in.frames + in.dropped);
    if (dropped_pct > 1.0) {
        out.kind = FrameCondition::Kind::FramesDropped;
        out.severity = dropped_pct > 5.0 ? ConditionSeverity::Danger : ConditionSeverity::Warning;
        out.dropped_pct = dropped_pct;
        return out;
    }
    if (!judge_source || fps <= 0) return FrameCondition{};
    const double sent = (in.frames - in.repeated) / in.seconds;
    if (sent >= fps * 0.9) return FrameCondition{};
    out.kind = FrameCondition::Kind::SourceFps;
    out.sent_fps = sent;
    out.fps = fps;
    out.dropped_pct = dropped_pct;  // under 1%: "dropped none" only when it is 0
    return out;
}

// `frames` (JudgeFrames') once an explicit preset `preset` can't keep up (the supervisor's verdict,
// auto_preset.h): the slow preset replaces it, whatever it was. It is the cause with a fix ("Use
// Auto"), and one stutter must not make two entries. It stands with no drops yet too: encodes near the
// frame period are one hitch from dropping. Auto, or p1, has nothing faster, so it never gets here.
inline FrameCondition WithSlowPreset(const FrameCondition& frames, const FrameCounts& in, int preset) {
    FrameCondition out;
    out.kind = FrameCondition::Kind::PresetSlow;
    out.preset = preset;
    out.seconds = in.seconds;
    out.dropped_pct = in.frames > 0 ? in.dropped * 100.0 / (in.frames + in.dropped) : 0;
    out.severity = frames.kind == FrameCondition::Kind::FramesDropped ? frames.severity : ConditionSeverity::Warning;
    return out;
}

// Recording that should run and doesn't: since when, and whether the GPU is why (it hung or was
// removed). PipelineSupervisor keeps it; a target that isn't open or a dark display is a wait, not this.
struct RecordingOutage {
    std::chrono::steady_clock::time_point since;
    bool gpu = false;

    double Seconds(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const {
        return std::chrono::duration<double>(now - since).count();
    }
};

// Most faults are over within seconds and a save holds the picture across them, so an outage shows
// (status, tray, toast, a save's answer, the error report) only from here on.
inline constexpr std::chrono::seconds kOutageShownAfter{10};

// Whether an encoder's FaultCode ("the failing call:status") says the GPU hung or went away. Only
// known ones: any other failure must not blame the GPU.
inline bool FaultIsGpu(const std::string& code) {
    const auto starts = [&](const char* s) { return code.rfind(s, 0) == 0; };
    if (starts("GPU removed") || starts("QueryOutput returned no frame within the timeout")) return true;
    // Quick Sync: still in execution or busy past the frame budget, device lost, GPU hang.
    return code == "SyncOperation:1" || code == "EncodeFrameAsync:2" || code == "SyncOperation:-13" ||
           code == "EncodeFrameAsync:-13" || code == "SyncOperation:-21" || code == "EncodeFrameAsync:-21";
}

// When an outage goes to the Earlier list and when it pops up. The list gets each outage once. The
// popup only comes over a game (on the desktop the tray, Home and the bell say it), once per outage
// and at most once an hour: a GPU that keeps hanging would otherwise interrupt every match.
class OutageNotices {
public:
    struct Step {
        bool note = false, popup = false;
    };
    static constexpr std::chrono::hours kPopupEvery{1};

    // Asked about once a second while an outage lasts, so a game started in the middle of one still
    // gets the popup. `game_running` is only called when the answer decides something.
    template <typename GameRunning>
    Step Tick(const RecordingOutage& outage, std::chrono::steady_clock::time_point now, GameRunning&& game_running) {
        Step step;
        if (now - outage.since < kOutageShownAfter) return step;
        if (noted_ != outage.since) {
            noted_    = outage.since;
            step.note = true;
        }
        if (popped_ == outage.since || (last_popup_ && now - *last_popup_ < kPopupEvery) || !game_running()) return step;
        popped_     = outage.since;
        last_popup_ = now;
        step.popup  = true;
        return step;
    }

private:
    std::optional<std::chrono::steady_clock::time_point> noted_, popped_;  // the outage's `since`
    std::optional<std::chrono::steady_clock::time_point> last_popup_;
};

}  // namespace ombra
