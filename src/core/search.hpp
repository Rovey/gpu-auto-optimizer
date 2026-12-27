#pragma once
#include "core/journal.hpp"
#include "core/objectives.hpp"
#include "core/stability.hpp"
#include "core/types.hpp"
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace gao {

// Search limits used when the card reports no usable offset range.
inline constexpr int kCoreFallbackMaxMhz = 300;
inline constexpr int kMemFallbackMaxMhz = 1500;

// A reported maximum above these is taken for a misread buffer, not a real
// card. Wide on purpose: they exist to catch garbage (kHz read as MHz, a
// shifted layout), not to cap a card. First guesses, checked against the
// ranges read in docs/hardware-checks.md check 45.
inline constexpr int kCoreRangeSanityMhz = 2000;
inline constexpr int kMemRangeSanityMhz = 6000;

// True when a reported range can be trusted as an upper bound: it spans
// stock (min <= 0 < max), the offset applied right now lies inside it, and
// its maximum is at most sanity_max_mhz.
bool plausible_range(const OffsetRange& range, int applied_mhz, int sanity_max_mhz);

// The highest offsets the search may try and apply_profile may apply.
struct SearchBounds {
    int core_max_mhz = kCoreFallbackMaxMhz;
    int mem_max_mhz = kMemFallbackMaxMhz;
    bool core_from_card = false;   // false: the fallback is in use
    bool mem_from_card = false;
};

// The card's reported range where it is plausible, the fallback otherwise;
// core and memory are judged independently. Needs both
// gpu.clock_offset_range_mhz and gpu.read_applied; without either, or when
// either read fails, both bounds are the fallback.
SearchBounds search_bounds(const GpuControl& gpu);

// Highest value in lo, lo+step, ... (<= hi, < ceiling) for which is_stable
// holds, assuming stability is monotonic: once a value fails, every higher
// one fails too. lo itself is assumed stable (it is stock) and never probed.
int highest_stable(int lo, int hi, int step, int ceiling, const std::function<bool(int)>& is_stable);

// Like highest_stable, but for a range whose top may be far beyond the edge:
// bisecting such a range would start with a probe hundreds of MHz too high.
// Climbs lo+stride, lo+2*stride, ... until a probe fails or the top is
// reached, then bisects between the last passing and the first failing value
// on the step grid. The first failing probe is at most one stride above the
// highest stable value. No value is probed twice, lo is never probed, and
// nothing above hi or at or above ceiling is. With stride == step, as
// optimize uses it, it climbs one step at a time and never bisects.
int climb_to_edge(int lo, int hi, int step, int stride, int ceiling, const std::function<bool(int)>& is_stable);

// Lowest value in hi, hi-step, ... (>= lo) for which passes holds, assuming
// passing is monotonic upward. hi is the reference and is assumed to pass;
// it is never probed.
int lowest_passing(int lo, int hi, int step, const std::function<bool(int)>& passes);

// The offset to apply: perf_push * max, rounded down to a step, and always at
// least one step below max so a 3 s probe's blind spot has headroom.
int apply_margin(int max, int step, float perf_push);

// Memory overclocks fail by losing bandwidth before they fail by producing
// errors: GDDR6X/GDDR6 retry bad transfers. The memory search therefore looks
// for the bandwidth peak, not the stability ceiling.
//
// It does so in two passes. The scan goes up and only has to find where it
// ends: a step that fails, or one that has clearly lost bandwidth. Then the
// offset to keep is read again, starting kPeakMarginSteps below the highest
// step the scan passed and going down from there. Where the scan ended no
// longer decides the offset by itself: on the reference RTX 4070, whose
// bandwidth rises until its memory fails, scans that ended by chance saved
// +100, +650 and +1600 MHz on one day (hardware check 94), and the cause was
// another program on the card that made the readings scatter (check 96).
//
// The scan ends once a step is this far below the best. Far more than the
// readings move by themselves, also next to another program (up to 3 %):
// where the scan ends by chance, the offset is chance again.
inline constexpr double kBandwidthDrop = 0.05;
// Within 1 % of the best counts as the best, in the second pass: one 50 MHz
// step is worth ~0.5 %, so a narrower band would let noise pick the offset.
inline constexpr double kBandwidthTie = 0.01;
// A step of the scan whose reading would end it is the middle one of this
// many readings, so one low reading decides nothing; and the best that
// readings are held against is the highest middle of three steps in a row, so
// one high reading does not either. A reading that did not settle is taken
// again up to this many times. On the reference card single readings ended
// scans at +250, at +1000 and not at all on one day, and the runs saved +100,
// +650 and +1600 MHz (hardware check 94).
inline constexpr int kBandwidthReadings = 3;
// How far below the highest step the scan passed the second pass begins, in
// steps. The highest steps are where the memory is about to give out: the
// stress load passes them for three seconds, and a longer look at them is
// what a confirm probe is for, further down. Four steps is where confirming
// starts after a reset, too.
inline constexpr int kPeakMarginSteps = 4;

// A confirm probe that ends too hot keeps the clock edge (heat is the power
// step's and the soak's business), but only when the clock was loaded this
// long first: clearly longer than the 3 s probe that found the edge. Too hot
// before that, the card was above the limit when the probe began, and the
// probe says nothing about the clock.
inline constexpr double kConfirmMinS = 10;

// A probe judged STABLE that scores below this fraction of the baseline is
// STALLED: the card stopped computing without a wrong value or a lost device.
// Measured on an RTX 5070 past its edge: 167 it/s against a baseline of 5869
// (3 %). A working card stays far above a quarter: the lowest score recorded
// in docs/hardware-checks.md is 5486 against a reference of 5718 (96 %, RTX
// 4070 at a lowered power limit).
inline constexpr double kStalledScore = 0.25;

// After a driver reset the card is left alone, at stock, before it is loaded
// again, and must then prove it is back: a short probe at stock that is STABLE
// and scores at least kHealthyScore of the baseline. A card that computes but
// is not back gets another rest and another probe, kHealthTries probes in all.
// First choices, not measured: on an RTX 5070 a probe two seconds after a
// reset ran at 6 % of the baseline score.
inline constexpr double kRestAfterResetS = 20;
inline constexpr double kHealthProbeS = 5;
inline constexpr double kHealthyScore = 0.9;
inline constexpr int kHealthTries = 3;

// After a reset event the search explores nothing new, and the long probes
// keep their distance from where it happened: confirmation starts this many
// grid steps below the last value that passed (in a bandwidth scan: below the
// bandwidth peak of the values that passed), and a confirm try or a soak
// attempt that had a reset event is followed by one this many steps lower.
inline constexpr int kResetBackoffSteps = 4;

struct MemSample {
    bool stable = false;
    double gbps = 0;
};

// Where a bandwidth scan ended, and why.
struct MemScanEnd {
    int top = 0;   // the highest offset that passed; lo when none did
    enum class Why {
        Failed,    // the step above `top` was not stable
        Dropped,   // `top` itself was stable but more than kBandwidthDrop below the best
        Limit,     // hi or the ceiling
    } why = Why::Limit;
};

// The first pass: scans lo, lo+step, ... (<= hi, < ceiling), sampling lo too,
// until a sample is not stable or its gbps is more than kBandwidthDrop below
// the best so far, where the best is the highest middle value of three steps
// in a row. A step that would end the scan is sampled kBandwidthReadings
// times first, and its middle reading counts.
MemScanEnd bandwidth_scan(int lo, int hi, int step, int ceiling, const std::function<MemSample(int)>& sample);

// The highest offset the second pass reads: kPeakMarginSteps below the
// highest offset that can have passed. `known_edge` is where the memory gave
// out in an earlier run (INT_MAX: nowhere): a scan that was held below it
// counts its margin from that edge, not a second time from where it was held.
int second_pass_top(const MemScanEnd& end, int lo, int step, int known_edge);

// The second pass: samples top, top-step, ... (>= lo) until a sample is more
// than kBandwidthTie below the best of them, or not stable. Returns the
// lowest offset within kBandwidthTie of the best, so noise on a flat curve
// never drifts the result upward; `top` when not one sample was stable.
int bandwidth_peak_below(int top, int lo, int step, const std::function<MemSample(int)>& sample);

// "Search fast, confirm long": re-checks edge with a long probe; on failure
// steps down and retries, at most `tries` probes, never probing lo (stock) or
// anything below it. Returns the first value that holds, or lo.
// step_down: asked after each failed try how many steps to go down; empty = one.
int confirm_edge(int edge, int lo, int step, int tries, const std::function<bool(int)>& holds,
                 const std::function<int()>& step_down = {});

// One stress run: seconds of load, aborting above max_temp_c.
using Probe = std::function<StabilityResult(double seconds, int max_temp_c, double stall_below)>;

// The measurement at stock that goes before a run, with the fans left to the
// NVIDIA driver: the "before" of the result. It stops at kStockTempC.
inline constexpr int kStockTempC = 85;
// The temperature a run may reach on this card: the profile's limit, or what
// the card reached in the measurement at stock when that is more, and never
// more than the card's own temperature target, the point from which it slows
// itself down (GpuControl::temp_target_c). A card that is above a profile's
// limit before anything is changed is not made to pay for coolness it never
// had, and is not driven to where it throttles either.
// peak_at_stock_c: -1 when there is no reading. card_target_c: 0 or less
// when the card reports none; kStockTempC is the top then, and also when the
// card's target is above it: the measurement at stock stops at kStockTempC,
// so nothing above that was seen. A target below the profile's own limit
// does not lower that limit.
int temp_ceiling(int profile_limit_c, int peak_at_stock_c, int card_target_c = 0);
inline constexpr double kStockMinS = 30;   // stopped sooner than this, it measured nothing to compare a result with
// Why no run follows this measurement; empty when one does. A card that
// reached kStockTempC is not unstable: the driver's own fan control lets some
// cards get that hot under full load (a 3080 Ti did, with its fans at 65 %).
// What was measured until then is the "before", and the run goes on with the
// fans on a curve, which is what keeps the card below the profile's limit.
std::string stock_refusal(const StabilityResult& stock);
// The measurement at stock stopped at kStockTempC with nothing left to cool
// the card with: its fans at 100 % at the end, or fans the app cannot set
// (fans_settable false: no fan control, or a curve that could not drive them).
// Another measurement at stock under the same load stops as well, on any
// curve, and so does the Undervolt profile's own, after which it refuses
// (hardware check 112: a GTX 1080 Ti at 86 C with its fans at 100 %). Near
// certain, not certain: a cooler room can change it.
bool hot_at_stock_at_full_fans(const StabilityResult& stock, bool fans_settable);
// Whether the Undervolt profile measures the card at stock a second time, on
// the curve moved up to stock_ceiling: only when the ceiling is above the
// profile's limit, and not when the first measurement already stopped at
// kStockTempC with full fans: the second, with less fan, would only cost time.
bool measure_stock_again(int stock_ceiling, int profile_limit_c, const StabilityResult& first, bool fans_settable);
// Why the Undervolt profile does not search: its measurement at stock did not
// end stable, so there is nothing to judge an undervolt against. The card was
// set to stock for that measurement and stays there. second_skipped: the
// second measurement was not run (measure_stock_again). saved_tune: a tune is
// saved; the run did not touch it.
std::string undervolt_not_compared(const StabilityResult& stock, bool second_skipped, bool saved_tune);
// Why no run starts next to another tuning tool, given the file names of the
// programs that run now; empty when none of them is one. MSI Afterburner
// sets clocks and fans itself, and RivaTuner hooks into every program that
// uses the card, the stress load among them.
std::string other_tool_refusal(const std::vector<std::string>& running);
// A warning when FanControl runs, given the same names; empty when it does not.
// Such a tool does not stop a run, but while it holds the fans the run's
// numbers depend on its curve, and a run sees that only once it looks at the
// fans (#90).
std::string fan_tool_warning(const std::vector<std::string>& running);
// The run's log lines when another program sets the fans, and when it hands
// them back to the driver (the run's curve then has them again).
inline constexpr const char* kFansForeignLine = "fans: another program set them; leaving them alone";
inline constexpr const char* kFansHandedBackLine = "fans: another program handed them back; the run's curve has them again";
// A write of the run's curve that did not verify: the driver has the fans from there.
inline constexpr const char* kFansFailedLine = "fans: a write did not verify; the driver has them again";
// How tune_fan begins its first line: from there the run sets the fans itself, whoever had them.
inline constexpr const char* kFanTuneStartLine = "fan tune: the lowest fan speed that keeps the card at ";
// What a run's log says about the fans so far, for the window (F-T4-1, F-T4-2).
struct RunFans {
    bool tool_running = false;   // the run started with FanControl running (fan_tool_warning)
    // Another program holds them now: the last word on it was kFansForeignLine.
    // Each fan curve of a run says so again when it finds them held. One that
    // ends while they are held leaves the word standing: fans handed back in
    // the seconds before the next curve starts are taken without a line, and
    // the window goes on saying that the other program has them.
    bool other_holds = false;
};
RunFans run_fans(const std::vector<std::string>& log);
// The `fans:` value of `gao --status`, given the programs that run: who most
// likely set a manual speed, since the card itself does not say. The app's
// window/tray copy runs as GpuAutoOptimizer.exe.
std::string fan_status_text(const FanReading& fan, const std::vector<std::string>& running);
// What follows the tool's name in that refusal.
inline constexpr const char* kOtherToolRefusalTail =
    " is running. Close it, also its icon in the notification area, and start again: a run cannot share the card with a "
    "program that sets clocks and fans or draws over what the card shows";

struct OptimizeIo {
    Probe probe;
    std::function<bool()> aborted;                      // polled between probes; the probe itself must honour it too
    std::function<void(const std::string&)> log;
    // GB/s at the currently applied settings; nullopt when the measurement
    // failed. Empty: the memory is searched by stability alone, which goes
    // far past the point where memory that corrects its own errors stops
    // getting faster. The app always gives one; when it fails at stock, the
    // memory is left at stock.
    std::function<std::optional<double>()> bandwidth;
    // Asked after `bandwidth` returned nothing: true when the load measured
    // but its readings did not agree (other programs using the card, say).
    // That is no sign of a driver reset. Empty: every failure may be one.
    std::function<bool()> bandwidth_unsettled;
    // Waits without loading the card; returns false when the wait was cut short
    // by a stop request. Empty: the search does not wait, and does not log
    // that it did.
    std::function<bool(double seconds)> rest;
    // Makes the stress load ready for a probe after a driver reset (a fresh
    // device), outside any timing. False: not ready yet. Empty: nothing to do.
    std::function<bool()> prepare_load;
    // What the search does now, for whoever shows it: the step, and how long
    // it lasts when that is known (0: a few seconds, or as long as it takes).
    // Optional.
    std::function<void(const std::string& what, double seconds)> measuring;
};

struct OptimizeResult {
    bool ok = false;
    std::string reason;        // why it stopped, when !ok
    bool stock_restored = false;   // when !ok: did the reset to stock succeed?
    int power_pct = 100;
    int core_mhz = 0;
    int mem_mhz = 0;
    int core_max_stable = 0;
    int mem_max_stable = 0;
    int core_confirmed = 0;   // edge that held a 30 s probe; the margin applies to this
    int mem_confirmed = 0;
    StabilityResult baseline;
    StabilityResult soak;
    // Reset events in this run, each counted once: a baseline, power, candidate,
    // soak or health probe that ended DEVICE LOST, STALLED or NO TELEMETRY (the
    // last two only suggest a reset); and, when the card can be reconnected
    // (gpu.recover), a candidate, power or soak write that failed and a
    // bandwidth measurement that failed on a stable candidate above memory +0
    // (not one whose readings only did not settle: io.bandwidth_unsettled).
    // With gpu.recover the run ends at the second one, or at the third when
    // the first came in the memory search and the core was searched after
    // it, so this is 0 to 3.
    int driver_resets = 0;
};

// A reset to stock that failed after a driver reset in the same run: the driver
// took the card away and no write reaches it. Hardware check 115 (GTX 1060,
// driver 560.94): a new connection, `gao --reset` of this and of the release
// before, and a restart of the device all failed; only a restart of Windows
// brought the card back. A reset that fails with no driver reset in the run is
// a refused write on a card that still answers, and keeps its own advice.
inline bool gpu_unreachable(bool stock_restored, int driver_resets) { return !stock_restored && driver_resets > 0; }
// How a recovery's journal entry (Journal::begin_recovery) is closed. Any
// verdict closes the entry; the word is for whoever reads the file.
//   RECOVERED        the health probe passed: the card is back
//   RECOVERY FAILED  the run ended before that (stopped, aborted, or the
//                    card was not back) and its way out set the card to stock
//   GPU UNREACHABLE  as RECOVERY FAILED, but the reset to stock failed too
inline constexpr const char* kRecovered = "RECOVERED";
inline const char* recovery_end_verdict(bool stock_restored) { return stock_restored ? "RECOVERY FAILED" : "GPU UNREACHABLE"; }
// The end of a log line that says so.
inline constexpr const char* kGpuUnreachableLog =
    " -- reset FAILED: the GPU could not be reached after a driver reset; restart Windows";

// The whole tuning run (spec §3): baseline, power, memory, core, soak. Leaves
// the result applied when ok; any !ok return leaves the card at stock, or
// says in stock_restored that it could not.
// A profile that promises speed (Objectives::faster_than_stock) keeps its
// result only when the soak scored at least this share of the measurement at
// stock. One percent is the scatter of two five-minute runs, not a slower
// card.
inline constexpr double kNotSlowerScore = 0.99;

// stock: the card measured at stock just before, by the caller and with the
// same load. When it was stable it is the baseline, and the search takes none
// of its own. Stable or stopped by the temperature, it is what a profile that
// promises speed must not end slower than.
OptimizeResult optimize(const GpuControl& gpu, const Objectives& obj, Journal& journal, const OptimizeIo& io,
                        const std::optional<StabilityResult>& stock = {});

}
