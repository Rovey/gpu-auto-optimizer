#include "core/undervolt.hpp"
#include "core/vf_curve.hpp"

#include <algorithm>
#include <cstdio>
#include <optional>

namespace gao {

namespace {

constexpr int kStepMhz = 15;   // the grid the raise and its margin are counted on

bool is_reset_verdict(Verdict v) {
    return v == Verdict::DeviceLost || v == Verdict::Stalled || v == Verdict::NoTelemetry;
}

std::string describe(const char* verdict, const StabilityResult& s) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s  score=%.0f it/s  clock=%d MHz  peak=%d C  power=%d W", verdict, s.score, s.avg_core_mhz,
                  s.peak_temp_c, s.avg_power_w);
    return buf;
}

}

UndervoltResult find_undervolt(const GpuControl& gpu, Journal& journal, const UndervoltIo& io, int max_temp_c, float perf_push,
                               const UndervoltBase& base) {
    UndervoltResult r;
    auto log = [&](const std::string& m) { if (io.log) io.log("  " + m); };
    auto aborted = [&] { return io.aborted && io.aborted(); };
    auto to_stock = [&] { return gpu.reset_to_stock && gpu.reset_to_stock(); };
    const bool overclocked = base.power_pct != 100 || base.core_mhz != 0 || base.mem_mhz != 0;
    const char* at_base = overclocked ? "with the overclock" : "at stock";
    // The overclock the search runs on top of, set on a card that is at
    // stock. Each setter verifies by read-back. True without one.
    auto set_base = [&] {
        if (base.power_pct != 100 && !(gpu.set_power_limit && gpu.set_power_limit(base.power_pct))) return false;
        if (base.core_mhz != 0 && !(gpu.set_core_offset && gpu.set_core_offset(base.core_mhz))) return false;
        if (base.mem_mhz != 0 && !(gpu.set_mem_offset && gpu.set_mem_offset(base.mem_mhz))) return false;
        return true;
    };
    // What stops a probe: the profile's limit, or, once the reference is
    // known, what the card reached in it when that was more (see below).
    int limit_c = max_temp_c;
    // A probe, announced when it is long enough to be worth a countdown.
    auto probe = [&](const char* what, double seconds, double stall_below) {
        const bool announced = what && seconds >= kUvConfirmS && io.measuring;
        if (announced) io.measuring(what, seconds);
        const StabilityResult s = io.probe(seconds, limit_c, stall_below);
        if (announced) io.measuring("", 0);
        return s;
    };
    // Every way out that is not a success: the card goes back to stock, with
    // one reconnect if the plain reset does not get through.
    // The journal entry that guards a recovery (Journal::begin_recovery), as in
    // the search: open from before the reconnect until the card is back, or
    // until the way out has reset it. 0: none open.
    int recovery_entry = 0;
    auto end_recovery = [&](const char* verdict) {
        if (recovery_entry == 0) return;
        if (!journal.complete(recovery_entry, verdict))
            log("warning: the crash journal entry could not be closed; later runs will stay below this candidate");
        recovery_entry = 0;
    };
    auto finish_fail = [&](const std::string& why) {
        r.ok = false;
        r.reason = why;
        r.stock_restored = to_stock();
        if (!r.stock_restored && gpu.recover && gpu.recover()) r.stock_restored = to_stock();
        end_recovery(recovery_end_verdict(r.stock_restored));
        log("stopped: " + why + (r.stock_restored                               ? " -- card restored to stock"
                                 : gpu_unreachable(false, r.driver_resets) ? kGpuUnreachableLog
                                                                           : " -- reset FAILED, run `gao --reset`"));
        return r;
    };

    if (!gpu.read_vf_curve || !gpu.write_vf_offsets) {
        r.reason = "this card or driver does not offer the voltage/frequency curve";
        return r;   // nothing was touched
    }
    if (!to_stock()) return finish_fail(with_stock_failure(gpu, "could not set the card to stock"));
    {   // before any load: a curve that cannot be read or is not at stock ends the run here
        const auto first = gpu.read_vf_curve();
        if (!first || first->empty()) return finish_fail("the curve could not be read");
        if (std::any_of(first->begin(), first->end(), [](const VfPoint& p) { return p.raw_offset != 0; }))
            return finish_fail("the curve did not go back to stock");
    }

    if (!set_base()) return finish_fail("could not set the overclock the undervolt is searched on");

    if (base.measured) {
        r.baseline = *base.measured;
        log(std::string("baseline: ") + (overclocked ? "the overclock's own run: " : "the measurement at stock: ") +
            describe(verdict_name(r.baseline.verdict), r.baseline));
        // A run that was made before this search and handed over: what it
        // may be is what a measurement at stock may be. One that the
        // temperature stopped is not a card that failed (stock_refusal).
        if (const std::string why = stock_refusal(r.baseline); !why.empty()) return finish_fail(why);
    } else {
        log("baseline: " + std::to_string(static_cast<int>(kUvBaselineS)) + " s " + at_base);
        r.baseline = probe(overclocked ? "Measuring the card with the overclock" : "Measuring the card at stock", kUvBaselineS, 0.0);
        log("baseline: " + describe(verdict_name(r.baseline.verdict), r.baseline));
        if (r.baseline.verdict == Verdict::Aborted) return finish_fail("aborted");
        if (r.baseline.verdict == Verdict::TooHot)
            return finish_fail("the card got hotter than " + std::to_string(max_temp_c) + " C " + at_base);
        if (r.baseline.verdict != Verdict::Stable)
            return finish_fail(std::string("the card is not stable ") + at_base + " (" + verdict_name(r.baseline.verdict) + ")");
    }
    // An undervolt makes a card cooler than it was, never hotter. So a
    // candidate is not stopped below the temperature the card reached in the
    // reference: on a card that is above the profile's limit before anything
    // is changed, every candidate would end TOO HOT and read as "this card
    // holds no undervolt". kStockTempC stays what nothing goes beyond.
    limit_c = temp_ceiling(max_temp_c, r.baseline.peak_temp_c, gpu.temp_target_c);
    if (limit_c > max_temp_c)
        log("the card reached " + std::to_string(r.baseline.peak_temp_c) + " C " + at_base + ": candidates are stopped at " +
            std::to_string(limit_c) + " C, not at the profile's " + std::to_string(max_temp_c) + " C");
    if (base.measured) {
        // The reference was measured before this search began, and this
        // search's own load has not run yet. Its first seconds are slower
        // than the card is: the load sizes its batches and the card clocks
        // up from idle. A 3 s candidate that begins there averages a clock
        // far below the target and reads SLOW (hardware check 92: 2323 MHz
        // on a card that runs 2790), which ends the descent at its first
        // step. So the load runs a few seconds at the reference's settings
        // first. Only whether the card computes is taken from it.
        log("warming the load up: " + std::to_string(static_cast<int>(kUvWarmUpS)) + " s " + at_base);
        const StabilityResult warm = io.probe(kUvWarmUpS, limit_c, 0.0);
        if (warm.verdict == Verdict::Aborted) return finish_fail("aborted");
        if (warm.verdict == Verdict::TooHot)
            return finish_fail("the card got hotter than " + std::to_string(limit_c) + " C " + at_base);
        if (warm.verdict != Verdict::Stable)
            return finish_fail(std::string("the card is not stable ") + at_base + " (" + verdict_name(warm.verdict) + ")");
    }
    if (r.baseline.avg_core_mhz <= 0 || r.baseline.score <= 0) return finish_fail("the card did not report its clock under load");
    // Read now, with the card warm from the baseline: the built-in curve can
    // sit a step lower hot than cold, and the candidates are counted on it.
    const auto stock = gpu.read_vf_curve();
    if (!stock || stock->empty()) return finish_fail("the curve could not be read");
    const std::vector<VfPoint>& curve = *stock;   // the built-in curve plus the core offset, lowest voltage first

    // The clock to keep: the highest point of the curve that is not above
    // what the card ran. Its own position on the curve is where the descent
    // starts from.
    // Or a lower one of the caller's choosing; never more than the card ran.
    const bool chosen = base.clock_khz > 0 && base.clock_khz < r.baseline.avg_core_mhz * 1000;
    const int load_khz = chosen ? base.clock_khz : r.baseline.avg_core_mhz * 1000;
    int target = -1;
    for (int i = 0; i < static_cast<int>(curve.size()); ++i)
        if (curve[static_cast<std::size_t>(i)].freq_khz <= load_khz + kVfToleranceKhz) target = i;
    if (target < 0) return finish_fail("the load clock is below the card's curve");
    r.freq_khz = curve[static_cast<std::size_t>(target)].freq_khz;
    int own = 0;   // the lowest-voltage point that reaches the target by itself
    while (curve[static_cast<std::size_t>(own)].freq_khz < r.freq_khz) ++own;
    r.stock_uv = curve[static_cast<std::size_t>(own)].volt_uv;
    // What a candidate adds at its anchor, and what that point then runs
    // above its built-in frequency: the core offset is part of that.
    auto extra_mhz = [&](int pos) { return (r.freq_khz - curve[static_cast<std::size_t>(pos)].freq_khz) / 1000; };
    auto raise_mhz = [&](int pos) { return extra_mhz(pos) + base.core_mhz; };
    auto mv = [&](int pos) { return curve[static_cast<std::size_t>(pos)].volt_uv / 1000; };
    log("target: " + std::to_string(r.freq_khz / 1000) + " MHz, which the card reaches at " + std::to_string(r.stock_uv / 1000) +
        (overclocked ? " mV with the overclock" : " mV by itself"));

    const int ceiling = journal.ceilings().uv_mhz;
    if (ceiling != INT_MAX)
        log("warning: a previous run froze the machine at undervolt +" + std::to_string(ceiling) + "; staying below it from now on");

    std::string stopped;         // non-empty: the run must end
    StabilityResult last;        // of the candidate that ran last
    enum class Step { Pass, Fail, Reset, Stop };
    // One candidate: journal it, write its flat top, run the load, close the
    // entry. `what` names the probe in the log.
    auto candidate = [&](int pos, double seconds, const char* what) -> Step {
        if (aborted()) { stopped = "aborted"; return Step::Stop; }
        // A candidate that raises nothing (the curve only cut off, no core offset under it) is journaled without a
        // raise, like a probe at stock: it could never become a ceiling.
        const int id = journal.begin(std::nullopt, std::nullopt, raise_mhz(pos) > 0 ? std::optional<int>(raise_mhz(pos)) : std::nullopt);
        if (id < 0) { stopped = "could not write the journal"; return Step::Stop; }
        const VfApplyResult written = apply_flat_top(gpu, curve[static_cast<std::size_t>(pos)].index, r.freq_khz, kVfTailDropKhz,
                                                     base.core_mhz * 1000);
        if (!written.ok) {
            // Not a verdict on the candidate's stability: the card did not
            // take this curve. With the curve back at stock that only means
            // this candidate is not to be had, and the search goes on with
            // what passed; a curve that could not be cleared ends the run.
            journal.complete(id, "SET FAILED");
            log(std::string(what) + std::to_string(mv(pos)) + " mV (+" + std::to_string(raise_mhz(pos)) + " MHz): not set -- " + written.why);
            if (written.at_stock) return Step::Fail;
            stopped = "writing the curve failed: " + written.why;
            return Step::Stop;
        }
        last = probe(seconds >= kUvSoakS ? "Soak: the result has to hold" : "Confirming the lowest voltage", seconds,
                     kStalledScore * r.baseline.score);
        const char* verdict = verdict_name(last.verdict);
        bool pass = last.verdict == Verdict::Stable;
        if (pass && (last.avg_core_mhz * 1000 < r.freq_khz - kUvClockSlackKhz || last.score < kUvScoreKeep * r.baseline.score)) {
            pass = false;
            verdict = "SLOW";
        }
        if (!journal.complete(id, verdict)) { stopped = "could not write the journal"; return Step::Stop; }
        log(std::string(what) + std::to_string(mv(pos)) + " mV (+" + std::to_string(raise_mhz(pos)) + " MHz): " + describe(verdict, last));
        if (last.verdict == Verdict::Aborted) { stopped = "aborted"; return Step::Stop; }
        if (is_reset_verdict(last.verdict)) return Step::Reset;
        return pass ? Step::Pass : Step::Fail;
    };
    // After a driver reset: reconnect, stock, the overclock again, rest, and a
    // short probe that must compute normally again. False: `stopped` says why the run ends.
    auto recovered = [&]() -> bool {
        if (++r.driver_resets >= 2) { stopped = "the driver reset twice"; return false; }
        // What the window shows meanwhile; the short probes after it announce nothing, so it is cleared on every way out.
        const auto announce = [&](const char* what, double seconds) { if (io.measuring) io.measuring(what, seconds); };
        struct Cleared {
            const decltype(io.measuring)& measuring;
            ~Cleared() { if (measuring) measuring("", 0); }
        } cleared{io.measuring};
        // Reconnect, stock, the overclock again, rest.
        auto reconnect_and_rest = [&]() -> bool {
            announce("The driver was reset: reconnecting", 0);
            if (!gpu.recover || !gpu.recover()) { stopped = "the driver did not come back after a reset"; return false; }
            if (!to_stock()) { stopped = "could not set the card to stock while recovering"; return false; }
            if (!set_base()) { stopped = "could not set the overclock again after a driver reset"; return false; }
            if (io.rest) {
                log("resting " + std::to_string(static_cast<int>(kRestAfterResetS)) + " s before the card is loaded again");
                announce("The driver was reset: resting before the card is loaded again", kRestAfterResetS);
                if (!io.rest(kRestAfterResetS)) { stopped = "aborted"; return false; }
            }
            return true;
        };
        recovery_entry = journal.begin_recovery();
        if (recovery_entry < 0) { recovery_entry = 0; stopped = "could not write the journal"; return false; }
        log("the driver was reset; reconnecting");
        if (!reconnect_and_rest()) return false;
        if (io.prepare_load && !io.prepare_load()) { stopped = "the stress load could not be rebuilt after a driver reset"; return false; }
        announce("Checking that the card is back", kHealthProbeS);
        StabilityResult health = io.probe(kHealthProbeS, limit_c, 0.0);
        log("health: " + describe(verdict_name(health.verdict), health));
        // As in the search (GTX 1060, driver 560.94): rebuilding the load can
        // reset the driver once more, and the probe then has no telemetry
        // while the card computes. Counted, then one new connection and one
        // more probe; the load itself stays.
        if (io.prepare_load && health.verdict == Verdict::NoTelemetry) {
            ++r.driver_resets;
            log("the telemetry dropped after the stress load was rebuilt; reconnecting");
            if (!reconnect_and_rest()) return false;
            announce("Checking that the card is back", kHealthProbeS);
            health = io.probe(kHealthProbeS, limit_c, 0.0);
            log("health: " + describe(verdict_name(health.verdict), health));
        }
        if (health.verdict == Verdict::Aborted) { stopped = "aborted"; return false; }
        if (is_reset_verdict(health.verdict)) { ++r.driver_resets; stopped = "the card was not usable when checked after a driver reset"; return false; }
        if (health.verdict != Verdict::Stable || health.score < kHealthyScore * r.baseline.score) {
            stopped = "the card did not recover after a driver reset";
            return false;
        }
        end_recovery(kRecovered);
        return true;
    };

    // The descent: one point lower each time, until a candidate fails.
    int edge = -1;
    bool reset = false;
    for (int pos = own - 1; pos >= 0; --pos) {
        if (extra_mhz(pos) <= 0) continue;                       // the same clock at this voltage already
        if (raise_mhz(pos) * 1000 > kVfMaxRaiseKhz || raise_mhz(pos) >= ceiling) break;
        const Step step = candidate(pos, kUvProbeS, "");
        if (step == Step::Pass) { edge = pos; continue; }
        reset = step == Step::Reset;
        break;
    }
    if (!stopped.empty()) return finish_fail(stopped);
    if (reset && !recovered()) return finish_fail(stopped);
    // With a clock of the caller's choosing the point that reaches it by
    // itself is a result as well: the curve cut off there, nothing raised.
    const int top_pos = chosen ? own : own - 1;   // the highest position that may be the result
    if (edge < 0) {
        if (!chosen) return finish_fail("the card held no undervolt: the first step below its own voltage already failed");
        edge = own;
    }
    r.edge_uv = curve[static_cast<std::size_t>(edge)].volt_uv;

    // Confirm with a long probe; give up one point at a time, or
    // kResetBackoffSteps after a reset.
    int confirmed = -1;
    int pos = reset ? edge + kResetBackoffSteps : edge;
    pos = std::min(pos, top_pos);
    for (int tries = 0; tries < kUvConfirmTries && pos <= top_pos; ++tries) {
        const Step step = candidate(pos, kUvConfirmS, "confirm ");
        if (step == Step::Pass) { confirmed = pos; break; }
        if (step == Step::Stop) return finish_fail(stopped);
        if (step == Step::Reset && !recovered()) return finish_fail(stopped);
        pos += step == Step::Reset ? kResetBackoffSteps : 1;
    }
    if (confirmed < 0) return finish_fail("no undervolt held the 30 s probe");
    r.confirmed_uv = curve[static_cast<std::size_t>(confirmed)].volt_uv;

    // The margin, on the raise, as for a core offset: the lowest voltage
    // whose raise is within what is kept.
    const int kept_mhz = apply_margin(raise_mhz(confirmed), kStepMhz, perf_push);
    int applied = -1;
    for (int p = confirmed; p < own; ++p)
        if (extra_mhz(p) > 0 && raise_mhz(p) <= kept_mhz) { applied = p; break; }
    if (applied < 0 && chosen) applied = own;   // the margin allows no raise beyond the overclock: its curve, cut off
    if (applied < 0) return finish_fail("nothing was left of the undervolt after the safety margin");
    log("undervolt: lowest stable " + std::to_string(mv(edge)) + " mV, confirmed " + std::to_string(mv(confirmed)) + " mV, applying " +
        std::to_string(mv(applied)) + " mV (+" + std::to_string(raise_mhz(applied)) + " MHz at that point)");

    // The soak decides. A failure moves two points up; a reset more.
    for (int attempt = 0; attempt < kUvSoakAttempts && applied <= top_pos; ++attempt) {
        const Step step = candidate(applied, kUvSoakS, "soak ");
        if (step == Step::Pass) {
            r.ok = true;
            r.applied_uv = curve[static_cast<std::size_t>(applied)].volt_uv;
            r.applied_index = curve[static_cast<std::size_t>(applied)].index;
            r.raise_khz = raise_mhz(applied) * 1000;
            r.after = last;
            return r;
        }
        if (step == Step::Stop) return finish_fail(stopped);
        if (step == Step::Reset && !recovered()) return finish_fail(stopped);
        if (applied == top_pos) break;   // nothing higher to fall back to
        applied = std::min(applied + (step == Step::Reset ? kResetBackoffSteps : 2), top_pos);
    }
    return finish_fail("the soak failed");
}

namespace {

// "score 2610 against 2696 it/s (-3.2 %), power 197 against 178 W (+10.7 %),
// 84 against 83 C, fans 89 against 79 %": the counted parts, after first.
std::string compared_text(const StabilityResult::Counted& s, const StabilityResult::Counted& a) {
    char buf[300];
    int n = std::snprintf(buf, sizeof(buf), "score %.0f against %.0f it/s (%+.1f %%)", a.score, s.score, (a.score / s.score - 1) * 100);
    auto more = [&](const char* fmt, auto... v) {
        if (n > 0 && n < static_cast<int>(sizeof(buf))) n += std::snprintf(buf + n, sizeof(buf) - n, fmt, v...);
    };
    if (a.avg_power_w >= 0 && s.avg_power_w > 0)
        more(", power %d against %d W (%+.1f %%)", a.avg_power_w, s.avg_power_w, (double(a.avg_power_w) / s.avg_power_w - 1) * 100);
    if (a.avg_temp_c >= 0 && s.avg_temp_c >= 0) more(", %d against %d C", a.avg_temp_c, s.avg_temp_c);
    if (a.avg_fan_pct >= 0 && s.avg_fan_pct >= 0) more(", fans %d against %d %%", a.avg_fan_pct, s.avg_fan_pct);
    return buf;
}

}

StockJudgement judge_against_stock(const StabilityResult& stock, const StabilityResult& after, bool same_fans) {
    const auto not_compared = [](const std::string& why) { return StockJudgement{false, "not compared: " + why}; };
    if (stock.verdict != Verdict::Stable || stock.counted.seconds <= 0 || stock.counted.score <= 0) {
        char buf[200];
        std::snprintf(buf, sizeof(buf), "the measurement at stock did not run its full length (%s at %d C after %.0f s)",
                      verdict_name(stock.verdict), stock.peak_temp_c, stock.seconds);
        return not_compared(buf);
    }
    if (after.verdict != Verdict::Stable || after.counted.seconds <= 0 || after.counted.score <= 0)
        return not_compared("the result's soak did not run its full length");
    if (!same_fans) return not_compared("the fans were not under the same control at stock and with the result");

    const StabilityResult::Counted& s = stock.counted;
    const StabilityResult::Counted& a = after.counted;
    const std::string numbers = " (" + compared_text(s, a) + ", over the last " + std::to_string(static_cast<int>(a.seconds + 0.5)) + " s)";
    if (a.score < kNotSlowerScore * s.score) return {false, "slower than stock" + numbers};

    const bool temps = a.avg_temp_c >= 0 && s.avg_temp_c >= 0, fans = a.avg_fan_pct >= 0 && s.avg_fan_pct >= 0;
    const int warmer = temps ? a.avg_temp_c - s.avg_temp_c : 0, louder = fans ? a.avg_fan_pct - s.avg_fan_pct : 0;
    const bool cooler = temps && warmer <= -kKeepCoolerC, quieter = fans && louder <= -kKeepQuieterPts;
    if (temps && warmer > kKeepCoolerC && !quieter) return {false, "warmer than stock, with the fans no slower" + numbers};
    if (fans && louder > kKeepQuieterPts && !cooler) return {false, "louder than stock, with the card no cooler" + numbers};

    const bool less_power = a.avg_power_w >= 0 && s.avg_power_w > 0 && a.avg_power_w <= kKeepPowerShare * s.avg_power_w + 1e-9;
    if (!less_power && !cooler && !quieter) return {false, "no gain against stock: not less power, not cooler, not quieter" + numbers};
    return {true, compared_text(s, a)};
}

}
