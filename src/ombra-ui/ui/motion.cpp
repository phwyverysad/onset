#include "ombra-ui/ui/motion.h"

#include <chrono>

namespace ombra_ui::motion {

namespace {
double (*g_clock)() = nullptr;
bool g_running = false;
}  // namespace

double NowMs() {
    if (g_clock) return g_clock();
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

void SetClockForTest(double (*now_ms)()) { g_clock = now_ms; }

bool TakeRunning() {
    const bool r = g_running;
    g_running = false;
    return r;
}

void KeepRunning() { g_running = true; }

}  // namespace ombra_ui::motion
