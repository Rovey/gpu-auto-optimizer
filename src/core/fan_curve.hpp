#pragma once
// Fan control as data and decisions: the curve, the per-second controller and
// the driver that writes through GpuControl. No hardware here; NVML lives in
// hw/nvml and reaches this code only through GpuControl.
#include "core/objectives.hpp"
#include "core/types.hpp"
#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace gao {

struct FanPoint {
    int temp_c;
    int pct;
    bool operator==(const FanPoint&) const = default;
};

struct FanCurve {
    std::optional<int> stop_below_c;   // below this the driver controls the fans (it stops them at idle)
    std::vector<FanPoint> points;      // 2-6, ascending temperature, non-decreasing fan %
    bool operator==(const FanCurve&) const = default;
};

// Leaving the curve for the fan-stop zone. A card under light load cools a
// few degrees with the fans on and warms past the threshold with them off, so
// a temperature gap alone makes the fans cycle every few seconds. They stop
// only when the card is well below the threshold AND idle for a hold time, and
// the hold doubles each time the fans had to restart soon after stopping.
// Idle is relative to the card: an RTX 5070 draws 39 W with a window and a
// video open, which a fixed 30 W never called idle, so its fans never stopped.
inline constexpr int kFanStopGapC = 8;                                  // stop only 8 C below the threshold
inline constexpr int kFanIdlePowerPct = 20;                             // and below this share of the power limit
inline constexpr int kFanIdlePowerW = 30;                               // but never below this power draw
// The power draw under which a card counts as idle; power_limit_w <= 0: unknown.
int fan_idle_power_w(int power_limit_w);
inline constexpr auto kFanStopHold = std::chrono::seconds(60);          // for this long, at first
inline constexpr auto kFanStopHoldMax = std::chrono::minutes(15);
inline constexpr auto kFanPendulum = std::chrono::minutes(5);           // a restart this soon doubles the hold
inline constexpr auto kFanCalm = std::chrono::minutes(10);              // stopped this long: back to the first hold
// Fans may not hold the minimum NVML reports: the reference RTX 4070 reports
// 30 % but stalls and restarts below 50 %. A fan that measures 0 % after this
// long at a manual speed has stalled, and the minimum goes up a step.
inline constexpr auto kFanStallGrace = std::chrono::seconds(4);
inline constexpr int kFanStallStep = 5;
inline constexpr int kFanStallMax = 70;   // still stalling above this: something else is wrong
inline constexpr auto kFanSlowDown = std::chrono::seconds(5);   // a lower speed must hold this long

// Fan curves by character, independent of the tuning profile: Best of my GPU
// can run with Silent, Cool & efficient with Normal.
enum class FanPreset { Silent, Normal, Cool, Aggressive };
FanCurve fan_preset_curve(FanPreset preset);
const char* fan_preset_name(FanPreset preset);   // "silent", "normal", "cool", "aggressive"
std::optional<FanPreset> fan_preset_from_name(const std::string& name);
// The profile's own fan preset: Quiet -> Silent, Best -> Normal, Cool -> Cool, Max -> Aggressive.
FanCurve default_curve(Preset preset);
// The curve for a temperature limit that is by_c higher than the one it was
// drawn against: a card that reaches more than a profile's limit by itself at
// stock runs that profile with a higher one (temp_ceiling in core/search.hpp),
// and a curve that reaches 100 % at the old limit would hold the fans there
// for good. The fan-stop threshold and the first point stay where they are,
// so the card idles as before; every point above moves up by by_c, held below
// the editor's 100 C in order. by_c <= 0: the curve as it is.
FanCurve shifted_curve(const FanCurve& c, int by_c);
bool valid(const FanCurve& c);
// The curve's own value at temp_c: linear between points, rounded to the
// nearest percent, the first/last point's value beyond the ends. No guard rails.
int curve_pct(const FanCurve& c, int temp_c);
// True when a gives a lower fan % than b at any temperature from 30 C up to
// max_temp_c, counting the fan-stop zone as 0 %.
bool quieter_than(const FanCurve& a, const FanCurve& b, int max_temp_c);

struct FanCommand {
    bool driver = true;   // hand the fans to the driver
    int pct = 0;          // otherwise: this manual speed
};

// Turns a temperature into a fan command once a second. Holds the fan-stop
// hysteresis and the "fast up, slow down" state, and applies the guard rails.
class FanController {
public:
    FanController(FanCurve curve, int min_pct, int max_temp_c);
    // power_w: -1 when unknown, which counts as load. power_limit_w: the card's
    // current limit, 0 when unknown (idle is then below kFanIdlePowerW).
    // Below the fan-stop threshold, until they stop, the fans run at the minimum.
    FanCommand decide(int temp_c, int power_w, std::chrono::steady_clock::time_point now, int power_limit_w = 0);
    void set_min_pct(int min_pct) { min_pct_ = min_pct; }

private:
    FanCurve curve_;
    int min_pct_;
    int max_temp_c_;
    bool in_stop_ = false;
    std::optional<int> last_pct_;
    std::optional<std::chrono::steady_clock::time_point> lower_since_;
    std::optional<std::chrono::steady_clock::time_point> calm_since_;   // cool and idle since
    std::optional<std::chrono::steady_clock::time_point> stopped_at_;   // when we last let the fans stop
    std::chrono::steady_clock::duration hold_ = kFanStopHold;
};

enum class FanMode {
    Driver,    // the driver controls the fans (fan-stop zone, no reading, or not started)
    Curve,     // we set a manual speed
    Foreign,   // another program set a manual speed; we stepped aside until it hands them back
    Failed,    // a write did not verify; handed back and stopped until a reconnect
};

struct FanState {
    FanMode mode = FanMode::Driver;
    int pct = 0;       // the manual speed, when mode is Curve
    int min_pct = 0;   // the lowest manual speed in use (NVML's, or higher once learned)
};

// Who has the fans, for the label next to the fan speed. Outside a run the
// app's own curve driver knows (app_mode; app_controls: fan control is on
// and the card has it). During a run started from the app that driver is
// released and knows nothing: what the card reports decides (manual: a
// speed set by hand; nullopt when it could not be read). A manual speed is
// the run's then, set by its own curve or, while it tunes the fans
// (run_tunes_fans), by its measurement; unless the run said another program
// holds them (run_fans_other, core/search.hpp run_fans).
enum class FanOwner { Unknown, Driver, Curve, Other, Run, Measuring };
FanOwner fan_owner(FanMode app_mode, bool app_controls, bool run_active, bool run_tunes_fans, std::optional<bool> manual,
                   bool run_fans_other = false);
// Short on purpose: it shares a tile with the speed ("(measuring)" was cut off there).
const char* fan_owner_label(FanOwner owner);   // "", " (driver)", " (curve)", " (other program)", " (run)", " (tuning)"

// Writes a FanController's decisions through GpuControl, once a second.
// Writes only on a change of 2 % or more (or to reach 100 %), re-applies after
// a driver reset, steps aside when another program set the fans (and takes them
// again once that program hands them back to the driver), and hands the fans
// back to the driver on release() or on any failed write.
class FanDriver {
public:
    // min_pct: a minimum learned earlier for this card; never below NVML's own.
    FanDriver(const GpuControl& gpu, FanCurve curve, int max_temp_c, int min_pct = 0);
    FanState tick(int temp_c, int power_w, std::chrono::steady_clock::time_point now, int power_limit_w = 0);
    // Keeps what was written, so no false "another program"; an unchanged
    // curve keeps the controller's hysteresis and slow-down state too.
    void set_curve(FanCurve curve, int max_temp_c);
    void release();
    FanState state() const { return state_; }
    // Another program held the fans at some point since this driver started:
    // whatever was measured meanwhile was not on this curve alone.
    bool stepped_aside() const { return stepped_aside_; }

private:
    void fail();
    const GpuControl& gpu_;
    FanCurve curve_;
    int max_temp_c_;
    FanController ctrl_;
    FanState state_;
    std::optional<int> written_;   // the manual speed we set, while it is ours
    std::optional<std::chrono::steady_clock::time_point> written_at_;
    std::optional<unsigned> failed_on_;   // the connection a fan call failed on; empty: a reconnect does not help
    int min_pct_;
    bool stepped_aside_ = false;
};

}
