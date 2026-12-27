#include "app/common_internal.hpp"
#include <tlhelp32.h>
#include "core/step_down.hpp"
#include "core/watchdog.hpp"
#include "hw/gpu_users.hpp"
#include "hw/nvidia_app.hpp"
#include "hw/nvml.hpp"
#include "hw/stress.hpp"
#include <chrono>
#include <cstdio>
#include <memory>

namespace gao::app {

MeasuredRun measured_run(const StabilityResult& r) {
    return {r.score, r.avg_core_mhz, r.avg_mem_mhz, r.peak_temp_c, r.end_fan_pct, r.avg_power_w};
}

namespace {
MeasuredRun counted_run(const StabilityResult& r) {
    const StabilityResult::Counted& c = r.counted;
    MeasuredRun m{c.score, c.avg_core_mhz, c.avg_mem_mhz, r.peak_temp_c, r.end_fan_pct, c.avg_power_w};
    m.counted_s = c.seconds;
    m.avg_temp_c = c.avg_temp_c;
    m.avg_fan_pct = c.avg_fan_pct;
    return m;
}
}

AgainstStock counted_against_stock(const StabilityResult& stock, const StabilityResult& tuned) {
    return AgainstStock{counted_run(stock), counted_run(tuned)};
}

// Both runs, or nothing: a comparison with half its numbers says nothing.
std::optional<AgainstStock> against_stock(const StabilityResult& stock, const StabilityResult& tuned) {
    if (stock.score <= 0 || tuned.score <= 0) return std::nullopt;
    return AgainstStock{measured_run(stock), measured_run(tuned)};
}

namespace {

// After a measurement at stock that the temperature stopped: without load,
// this far below it before the run loads the card again, or this long. The
// steps that follow have limits of their own.
constexpr int kCoolDownC = 15;
constexpr int kCoolDownMaxS = 60;

std::string stock_line(const StabilityResult& s) {
    char line[400];
    std::snprintf(line, sizeof(line), "  stock: %s  score=%.0f it/s  clock=%d MHz  peak=%d C  fan=%s  power=%d W", verdict_name(s.verdict),
                  s.score, s.avg_core_mhz, s.peak_temp_c, reading(s.end_fan_pct, " %").c_str(), s.avg_power_w);
    return line;
}
}

bool is_refusal(const std::string& reason) {
    return reason == kSeveralGpusRefusal || reason == kAutoTuningRefusal || reason == kAlreadyRunning ||
           reason.ends_with(kOtherToolRefusalTail);
}

// Why no run starts on this PC (core/boot.hpp: several_gpus); empty when it
// may. A failed count reads as one card: the run's own NVML init reports it.
std::string several_gpus_refusal() {
    Nvml nvml;
    if (!nvml.Init()) return {};
    return several_gpus(nvml.DeviceCount()) ? kSeveralGpusRefusal : std::string();
}

// The file names of the programs that run now; none when they cannot be had.
std::vector<std::string> running_programs() {
    std::vector<std::string> running;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return running;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    for (BOOL more = Process32FirstW(snap, &e); more; more = Process32NextW(snap, &e)) {
        std::string name;   // the names looked for are ASCII; anything else cannot match
        for (const wchar_t* c = e.szExeFile; *c; ++c) name += *c < 128 ? static_cast<char>(*c) : '?';
        running.push_back(std::move(name));
    }
    CloseHandle(snap);
    return running;
}

// Why no run starts next to another tuning tool (core/search.hpp); empty when
// none runs. A list of programs that cannot be had reads as none: this check
// is a courtesy, the run's own verifications are what it relies on.
std::string other_tool() {
    if (const std::string tool = other_tool_refusal(running_programs()); !tool.empty()) return tool;
    // The NVIDIA app may run; its Automatic Tuning may not be on. Unknown
    // (nothing documents where it is kept) counts as off.
    if (nvidia_auto_tuning().value_or(false)) return kAutoTuningRefusal;
    return {};
}

// The look at what else uses the card, and the question about it, before a
// run (core/busy_card.hpp). A run that is one step of a longer one does not
// ask again.
BusyGate busy_before_run(const OptimizeHooks& hooks) {
    if (hooks.busy_asked) return {};
    if (hooks.log)
        if (const std::string fans = fan_tool_warning(running_programs()); !fans.empty()) hooks.log(fans);
    return busy_gate(
        [&] {
            if (hooks.measuring) hooks.measuring("Looking at what else uses the card", kBusyLookS);
            auto use = gpu_use(kBusyLookS);
            if (hooks.measuring) hooks.measuring("", 0);
            return use;
        },
        hooks.busy, [&](const std::string& m) { if (hooks.log) hooks.log(m); });
}

StockOutcome measure_stock(const OptimizeHooks& hooks, const std::optional<FanCurve>& curve, const int curve_limit_c) {
    StockOutcome out;
    auto fail = [&](const std::string& why) { out.error = why; return out; };
    const TuningLock lock;
    if (!lock.owned()) return fail(kAlreadyRunning);
    std::string why;
    if (!prepare_state(&why)) return fail(why);
    GuardedGpu hw(kGpu);
    if (!hw.Init(&why)) return fail(why);
    auto load = std::make_unique<Stress>();
    if (!load->Init()) return fail("stress init failed: " + load->Error());
    const GpuControl& gpu = hw.control();
    // The emergency handlers for the whole measurement, as during the search:
    // without them Ctrl+C on the command line ends the process here, and the
    // tune the run found on the card is not put back.
    if (hooks.active_gpu) hooks.active_gpu(&gpu);
    struct Unregister {
        const OptimizeHooks& h;
        ~Unregister() { if (h.active_gpu) h.active_gpu(nullptr); }
    } unregister{hooks};
    if (!gpu.reset_to_stock || !gpu.reset_to_stock()) return fail(with_stock_failure(gpu, "could not set the card to stock"));
    out.temp_target_c = gpu.temp_target_c;
    // The run's fan curve, when given, from here to the end of the cool-down;
    // handed back to the driver on every way out (FanRelease).
    std::optional<FanDriver> fans;
    if (curve) fans.emplace(gpu, *curve, curve_limit_c, fan_min_for(load_config(), hw.GpuUuid(), gpu.fan_min_pct));
    std::optional<FanRelease> fan_release;
    if (fans) fan_release.emplace(*fans, hw, gpu, hooks);
    const KeepAwake keep_awake;
    auto log = [&](const std::string& m) { if (hooks.log) hooks.log(m); };
    // In every run's log, whatever the profile: a target that another tool
    // left on the card makes this a measurement of something else than stock.
    log(temp_target_text(gpu.temp_target_c, gpu.temp_target_default_c));
    if (hooks.measuring) hooks.measuring("Measuring the card at stock", kLongRunS);
    // What the card did meanwhile, a line every ten seconds: the readings the
    // measurement takes anyway, written down. Nothing of the measurement changes.
    TraceClock trace;
    const auto began = std::chrono::steady_clock::now();
    std::optional<std::pair<double, Telemetry>> unlogged;   // the latest reading that got no line
    const bool crashed = !guarded([&] {
        out.result = run_stability(
            [&] { return load->Batch(); },
            [&] {
                const Telemetry t = fans ? read_with_fans(gpu, *fans, hooks) : gpu.read();
                const double at = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
                if (t.ok && trace.due(at)) {
                    log(trace_line(at, t));
                    unlogged.reset();
                } else if (t.ok) {
                    unlogged = std::make_pair(at, t);
                }
                return t;
            },
            kLongRunS, kStockTempC, hooks.aborted);
    });
    if (hooks.measuring) hooks.measuring("", 0);
    if (crashed) {
        (void)load.release();   // as in run_optimize: a load that faulted is left alone
        return fail("access violation while the card was measured at stock");
    }
    if (unlogged) log(trace_line(unlogged->first, unlogged->second));   // how it ended, when that fell between two lines
    log(stock_line(out.result));
    out.on_curve = fans && fans_drove(gpu, *fans);
    // Said when it was so, not only on the way to a limit: the result is
    // compared with this measurement (F-T4-3).
    if (fans && fans->stepped_aside())
        log("  the fans were another program's during this measurement, not the run's curve");
    out.error = stock_refusal(out.result);
    if (!out.error.empty() || out.result.verdict != Verdict::TooHot) return out;
    // The card reached the limit with the fans it had. What was measured
    // until then is the "before" of a run on the driver's fans; the run goes
    // on, with the fans on a curve from here. On the run's own curve it is
    // only the ceiling's measurement (run_undervolt). The fans of another
    // program are neither the driver's nor taken over by a curve (#90).
    const bool other_fans = !out.on_curve && ((fans && fans->stepped_aside()) || fan_tool_running());
    log("  the card reached " + std::to_string(out.result.peak_temp_c) + " C at stock " +
        (out.on_curve ? "with the fans on the run's curve" : other_fans ? "with another fan program running" : "with the driver's own fan control") +
        " (fans at " + reading(out.result.end_fan_pct, " %") + "): the measurement stopped there, after " +
        std::to_string(static_cast<int>(out.result.seconds)) + " s." +
        (out.on_curve || other_fans ? "" : " The run goes on with the fans on a curve."));
    if (hooks.measuring) hooks.measuring("Letting the card cool down", kCoolDownMaxS);
    for (int i = 0; i < kCoolDownMaxS * 4 && !(hooks.aborted && hooks.aborted()); ++i) {
        const Telemetry t = fans ? read_with_fans(gpu, *fans, hooks) : gpu.read();
        if (!t.ok || t.temp_c <= kStockTempC - kCoolDownC) break;
        Sleep(250);
    }
    if (hooks.measuring) hooks.measuring("", 0);
    return out;
}

// One reading of a run, with the fans moved along their curve.
Telemetry read_with_fans(const GpuControl& gpu, FanDriver& fans, const OptimizeHooks& hooks) {
    const Telemetry t = gpu.read();
    const FanMode before = fans.state().mode;
    const FanState now = fans.tick(t.temp_c, t.power_w, std::chrono::steady_clock::now(), t.power_limit_w);
    if (now.mode != before && now.mode == FanMode::Failed && hooks.log) hooks.log(kFansFailedLine);
    if (now.mode != before && now.mode == FanMode::Foreign && hooks.log) hooks.log(kFansForeignLine);
    if (before == FanMode::Failed && now.mode == FanMode::Curve && hooks.log) hooks.log("fans: back on the run's curve after the reconnect");
    // Not when taking them back failed: the driver has them then, and the line above said so.
    const bool handed_back = before == FanMode::Foreign && now.mode != FanMode::Foreign && now.mode != FanMode::Failed;
    if (handed_back && hooks.log) hooks.log(kFansHandedBackLine);
    return t;
}

bool fans_drove(const GpuControl& gpu, const FanDriver& fans) {
    return gpu.set_fan_pct && fans.state().mode != FanMode::Failed && fans.state().mode != FanMode::Foreign && !fans.stepped_aside();
}

bool fan_tool_running() { return !fan_tool_warning(running_programs()).empty(); }

std::vector<BusyProgram> busy_now() { return busy_programs(gpu_use(kBusyLookS)); }

std::optional<Profile> tune_before_run() {
    const Config cfg = load_config();
    if (!cfg.profile) return std::nullopt;
    GuardedGpu hw(kGpu);
    std::string why;
    if (!hw.Init(&why) || !tune_on_card(hw.control(), *cfg.profile)) return std::nullopt;
    return cfg.profile;
}

bool put_back_after_stop(const std::optional<Profile>& before_run, const OptimizeHooks& hooks, bool* as_before) {
    if (!before_run) return false;
    auto log = [&](const std::string& m) { if (hooks.log) hooks.log(m); };
    // A stepped test that was stopped saved the step under test and put it back
    // itself: the step the run found on the card failed, and does not go back.
    const std::optional<Profile> before = put_back_target(before_run, load_config().profile);
    if (!before) {
        log("stopped: the tune that was on the card before the run is not put back: the saved tune is gone, or failed its test");
        return false;
    }
    const bool same = *before == *before_run;
    if (as_before) *as_before = same;
    const TuningLock lock;   // the watchdog keeps out of it meanwhile
    GuardedGpu hw(kGpu);
    std::string why;
    if (!hw.Init(&why)) {
        log("stopped: the tune that was on the card could not be put back (" + why + ")");
        return false;
    }
    const GpuControl& gpu = hw.control();
    if (tune_on_card(gpu, *before)) return true;   // stopped before the card was touched
    bool clean = false;
    if (!apply_profile(gpu, *before, &why, &clean)) {
        log("stopped: the tune that was on the card could not be put back (" + why + ") -- " +
            (clean ? "card at stock" : "reset to stock FAILED, run `gao --reset`"));
        return false;
    }
    log(std::string(same ? "stopped: the tune that was on the card before the run is back: "
                         : "stopped: the tune saved now is back: ") +
        profile_text(*before));
    return true;
}

}
