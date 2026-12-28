// The frame clock (ui/motion.h): who keeps it on.
#include <doctest/doctest.h>

#include "ombra-ui/ui/motion.h"

using namespace ombra_ui;

TEST_CASE("motion: Clips playback and a timer share the frame clock without stopping each other") {
    FrameDemand d;
    d.clips = true;                     // a clip is playing
    d.timer = true;                    // and a submenu's delay starts
    d.clips = false;                    // Clips stops playback meanwhile
    CHECK(d.Running());                 // the timer still gets its frames
    CHECK(d.PaintOnTick(false));
    d = {};
    d.clips = true;
    d.timer = true;
    d.timer = false;                   // the timer ends while the clip plays
    CHECK(d.Running());
    CHECK(d.PaintOnTick(true));         // a new video frame still paints
    CHECK_FALSE(d.PaintOnTick(false));  // and a tick without one paints nothing
    d.clips = false;
    CHECK_FALSE(d.Running());           // both done: no clock, no redraws at rest
}
