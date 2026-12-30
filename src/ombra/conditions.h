// What is hurting clips right now, for get_status.conditions: kinds and numbers only. The UI
// words each kind; the engine decides when one applies, so every client reads the same verdict.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

// A save's frames right now (get_status.frames): stored, of them repeated, and dropped.
struct FrameCounts {
    double seconds = 0, frames = 0, repeated = 0, dropped = 0;
};

enum class ConditionSeverity { Warning, Danger };

// The one frame condition, or None. Drops win over a slow source: they're Onset's own, and two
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

// Which of the recorded displays don't record, as every surface words it (displays_down.h). Plain
// numbers, so it crosses processes as it is.
struct DisplaysDown {
    uint32_t down = 0, total = 0;  // displays waiting for a picture (dark, unplugged) aren't counted
    uint32_t number = 0;           // the only one down: the N of \\.\DISPLAYN; 0 when unknown
    bool     primary = false;      // the only one down is the main display

    bool Any() const { return down > 0; }
    bool All() const { return down > 0 && down >= total; }
    bool Partial() const { return down > 0 && down < total; }
    bool operator==(const DisplaysDown&) const = default;
};

// A save that wrote some of its files, not all: "Saved 1 of 2 parts", or clips when more than one
// display had a file to write. Plain numbers, so it crosses processes as it is.
struct PartlySaved {
    uint32_t saved    = 0;  // files written
    uint32_t of       = 0;  // files there should be; 0: not a partial save
    bool     displays = false;
    bool     retry    = false;  // saving again takes the same footage, and it's still in the buffer

    bool Any() const { return saved > 0 && saved < of; }
    bool operator==(const PartlySaved&) const = default;
};

// One recorded display's state, for JudgeDisplays.
struct DisplayState {
    uint32_t                       number = 0;  // as DisplaysDown
    bool                           primary = false;
    bool                           waiting = false;  // for a picture to record: neither healthy nor down
    std::optional<RecordingOutage> outage;           // however short
};

// What the user is told about recording over every display: one with a shown outage is down.
struct RecordingDown {
    DisplaysDown displays;
    bool         gpu = false;       // the GPU is why, for any of them
    bool         settling = false;  // another display's outage is too short to show yet
    bool         paused = false;    // an outage waits for its dark display: not shown, not over
    std::chrono::steady_clock::time_point since;  // the latest start: all of `displays` down from here

    double Seconds(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const {
        return RecordingOutage{since}.Seconds(now);
    }
};

inline RecordingDown JudgeDisplays(const std::vector<DisplayState>& displays, std::chrono::steady_clock::time_point now) {
    RecordingDown out;
    for (const DisplayState& d : displays) {
        if (d.waiting) {
            out.paused |= d.outage.has_value();
            continue;
        }
        ++out.displays.total;
        if (!d.outage) continue;
        if (now - d.outage->since < kOutageShownAfter) {
            out.settling = true;
            continue;
        }
        out.since = out.displays.down ? (std::max)(out.since, d.outage->since) : d.outage->since;
        out.gpu |= d.outage->gpu;
        ++out.displays.down;
        out.displays.number  = d.number;
        out.displays.primary = d.primary;
    }
    if (out.displays.down != 1) {
        out.displays.number  = 0;
        out.displays.primary = false;
    }
    return out;
}

// When an outage goes to the Earlier list and when it pops up. The list gets each outage once, and
// once more when the last display still recording goes down too. The popup only comes over a game (on
// the desktop the tray, Home and the bell say it), once for each of those and at most once an hour: a
// GPU that keeps hanging would otherwise interrupt every match.
class OutageNotices {
public:
    struct Step {
        bool note = false, popup = false;
    };
    static constexpr std::chrono::hours kPopupEvery{1};

    // Asked about once a second while an outage lasts, so a game started in the middle of one still
    // gets the popup. `game_running` is only called when the answer decides something.
    template <typename GameRunning>
    Step Tick(const RecordingDown& down, std::chrono::steady_clock::time_point now, GameRunning&& game_running) {
        Step step;
        const int level = down.displays.All() ? 2 : down.displays.Any() ? 1 : 0;
        if (!level) {
            // Over, or paused: then it stays told, but as only some displays if another records again.
            const int told = !down.paused ? 0 : down.displays.total ? 1 : 2;
            noted_  = (std::min)(noted_, told);
            popped_ = (std::min)(popped_, told);
            return step;
        }
        // A hang takes every display down, seconds apart: one notice, once it's clear which.
        if (down.settling) return step;
        if (noted_ < level) {
            noted_    = level;
            step.note = true;
        }
        if (popped_ >= level || (last_popup_ && now - *last_popup_ < kPopupEvery) || !game_running()) return step;
        popped_     = level;
        last_popup_ = now;
        step.popup  = true;
        return step;
    }

private:
    int noted_ = 0, popped_ = 0;  // this outage's level told so far: 1 some displays, 2 all
    std::optional<std::chrono::steady_clock::time_point> last_popup_;
};

}  // namespace ombra
