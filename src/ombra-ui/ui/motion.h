#pragma once

// The overlay's clock, and who keeps its frames coming. Controls change state at once: nothing here
// fades or moves, but the scrim's holes follow add-on panels sliding clear of the header. A timer read at draw time asks for the next frame, so there are none at rest.

namespace ombra_ui {

namespace motion {

double NowMs();  // steady_clock (QPC), finer than GetTickCount64's 15.6 ms steps
// Tests and `--drive`'s record mode drive time by hand; nullptr restores the real clock.
void SetClockForTest(double (*now_ms)());

// Asks for another frame: a timer read at draw time (a submenu's show delay) is still waiting.
void KeepRunning();
// True if one asked since the last call.
bool TakeRunning();

}  // namespace motion

// Who needs the host's frame clock: Clips playback, or a timer still waiting. What one tick paints.
struct FrameDemand {
    bool clips = false, timer = false;
    bool Running() const { return clips || timer; }
    // `clips_has_frame` is Clips' OnFrameTimer, asked only while it wants ticks (it advances the video).
    bool PaintOnTick(bool clips_has_frame) const { return timer || (clips && clips_has_frame); }
};

}  // namespace ombra_ui
