#pragma once
// What the run files (common_*.cpp) share among themselves; not part of
// the interface of common.hpp.
#include "app/common.hpp"
#include "app/guarded_gpu.hpp"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "core/fan_curve.hpp"
#include "core/stability.hpp"
#include <optional>
#include <string>

namespace gao::app {

struct KeepAwake {
    KeepAwake() { SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED); }
    ~KeepAwake() { SetThreadExecutionState(ES_CONTINUOUS); }
};

constexpr double kLongRunS = 300;      // as the soaks: the two sides of the comparison last equally long

// How long a look at what else uses the card lasts, in samples a second apart.
constexpr int kBusyLookS = 3;

MeasuredRun measured_run(const StabilityResult& r);
std::optional<AgainstStock> against_stock(const StabilityResult& stock, const StabilityResult& tuned);
std::string several_gpus_refusal();
std::string other_tool();
BusyGate busy_before_run(const OptimizeHooks& hooks);

// The card at stock under load, five minutes: the "before" of every result.
// It brings its own drivers and stress load, like the searches. The fans
// follow `curve` (with curve_limit_c as its limit) when one is given, so that
// the result can be compared under the same fan control (#84); without one
// they stay with the NVIDIA driver.
struct StockOutcome {
    std::string error;       // why no run follows: it did not run, was stopped, or the card failed at stock
    StabilityResult result;
    bool on_curve = false;   // the curve drove the fans to the end (not when the card's fans cannot be set)
    int temp_target_c = 0;   // the card's own temperature target (GpuControl), 0 or less when it reports none
};

// The curve drove the fans for the whole of what `fans` measured: they could
// be set, no write failed, and no other program held them at any point.
bool fans_drove(const GpuControl& gpu, const FanDriver& fans);
// FanControl runs now (fan_tool_warning).
bool fan_tool_running();

// The card's clock grid from its V/F curve; kDefaultGridKhz when it cannot be read.
int grid_khz_of(const GpuControl& gpu);

StockOutcome measure_stock(const OptimizeHooks& hooks, const std::optional<FanCurve>& curve = {}, int curve_limit_c = 0);

// The wait between a driver reset and the next load (io.rest of the runs).
// The card is left alone: no load, no driver call, no fan tick, and no log
// line (the caller says that it rests). Short slices, so a stop request ends
// the wait within a quarter of a second. False: cut short by one.
bool rest_without_load(const OptimizeHooks& hooks, double seconds);
Telemetry read_with_fans(const GpuControl& gpu, FanDriver& fans, const OptimizeHooks& hooks);

// The fans of a run back to the driver, on every exit: done, aborted, failed
// or thrown.
struct FanRelease {
    FanDriver& f;
    const GuardedGpu& hw;
    const GpuControl& gpu;
    const OptimizeHooks& hooks;
    ~FanRelease() {
        f.release();
        // A hand-back that did not reach the driver, from a fan driver
        // that failed earlier or from the release() above, is remembered
        // by `hw`; the fans may still be at a manual speed. One more
        // attempt, and only then: a hand-back that was delivered is not
        // repeated, it would take the fans from another program that set
        // them since. Hand back only, never a speed.
        if (hw.FanAutoOwed() && gpu.set_fan_auto) gpu.set_fan_auto();
        if (!hw.FanAutoOwed()) return;
        // No reconnect at exit, so nothing will deliver it any more. A
        // destructor must not throw; the line is lost if it cannot be built.
        try {
            if (hooks.log)
                hooks.log("fans: could not be handed back to the driver; they may still be at a manual speed -- run `gao --fan auto`");
        } catch (...) {
        }
    }
};

}
