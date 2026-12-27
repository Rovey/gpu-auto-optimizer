#include "doctest/doctest.h"
#include "core/fan_curve.hpp"
#include "core/objectives.hpp"
#include <string>

using namespace gao;
using Clock = std::chrono::steady_clock;

namespace {
FanCurve simple() { return FanCurve{std::nullopt, {{40, 40}, {80, 80}}}; }
}

TEST_CASE("curve_pct interpolates between points and holds at the ends") {
    const FanCurve c = simple();
    CHECK(curve_pct(c, 30) == 40);
    CHECK(curve_pct(c, 40) == 40);
    CHECK(curve_pct(c, 60) == 60);
    CHECK(curve_pct(c, 61) == 61);
    CHECK(curve_pct(c, 80) == 80);
    CHECK(curve_pct(c, 95) == 80);
    const FanCurve d{std::nullopt, {{50, 30}, {65, 40}}};
    CHECK(curve_pct(d, 57) == 35);   // 30 + 10 * 7 / 15 = 34.67, rounded
}

TEST_CASE("valid rejects curves the controller cannot follow") {
    CHECK(valid(simple()));
    CHECK_FALSE(valid(FanCurve{std::nullopt, {{40, 40}}}));                                          // one point
    CHECK_FALSE(valid(FanCurve{std::nullopt, {{40, 40}, {45, 45}, {50, 50}, {55, 55}, {60, 60}, {65, 65}, {70, 70}}}));
    CHECK_FALSE(valid(FanCurve{std::nullopt, {{40, 40}, {40, 50}}}));                                // same temperature
    CHECK_FALSE(valid(FanCurve{std::nullopt, {{50, 40}, {40, 50}}}));                                // descending temperature
    CHECK_FALSE(valid(FanCurve{std::nullopt, {{40, 60}, {50, 50}}}));                                // fan % goes down
    CHECK_FALSE(valid(FanCurve{std::nullopt, {{40, 40}, {50, 101}}}));                               // above 100 %
    CHECK_FALSE(valid(FanCurve{std::nullopt, {{-5, 40}, {50, 50}}}));                                // below 0 C
    // The editor works on 20-100 C: a point outside it (a hand-edited gao.json)
    // would give its drag clamp a lower bound above the upper one.
    CHECK_FALSE(valid(FanCurve{std::nullopt, {{10, 40}, {50, 50}}}));
    CHECK_FALSE(valid(FanCurve{std::nullopt, {{40, 40}, {105, 100}}}));
    CHECK(valid(FanCurve{std::nullopt, {{20, 40}, {100, 100}}}));
    CHECK_FALSE(valid(FanCurve{15, {{40, 40}, {50, 50}}}));                                          // stop threshold out of 20-90
    CHECK(valid(FanCurve{50, {{50, 30}, {80, 100}}}));
}

TEST_CASE("every default curve is valid and reaches 100 % at the profile's limit") {
    for (const Preset p : {Preset::BestOfMyGpu, Preset::Quiet, Preset::CoolAndEfficient, Preset::MaxPerformance}) {
        const FanCurve c = default_curve(p);
        CHECK(valid(c));
        const int limit = objectives_for(p).max_temp_c;
        FanController ctrl(c, 30, limit);
        const FanCommand at_limit = ctrl.decide(limit, 20, Clock::now());
        CHECK_FALSE(at_limit.driver);
        CHECK(at_limit.pct == 100);
    }
    CHECK(default_curve(Preset::BestOfMyGpu).points.back().pct == 100);
    CHECK(default_curve(Preset::MaxPerformance).stop_below_c == std::nullopt);
    CHECK(default_curve(Preset::Quiet).stop_below_c == 50);
}

TEST_CASE("quieter_than compares every temperature from 30 C to the limit") {
    const FanCurve tested{50, {{50, 35}, {75, 100}}};
    CHECK_FALSE(quieter_than(tested, tested, 75));
    CHECK(quieter_than(FanCurve{50, {{50, 30}, {75, 100}}}, tested, 75));      // lower fan %
    CHECK(quieter_than(FanCurve{55, {{50, 35}, {75, 100}}}, tested, 75));      // higher fan-stop threshold
    CHECK_FALSE(quieter_than(FanCurve{45, {{50, 40}, {75, 100}}}, tested, 75));   // louder everywhere
}

TEST_CASE("the controller follows the curve and never goes below the card's minimum") {
    FanController ctrl(FanCurve{std::nullopt, {{40, 10}, {80, 80}}}, 30, 90);
    const auto t = Clock::now();
    CHECK(ctrl.decide(40, 20, t).pct == 30);   // 10 % raised to the minimum
    CHECK_FALSE(ctrl.decide(40, 20, t).driver);
    CHECK(ctrl.decide(80, 20, t).pct == 80);
}

TEST_CASE("the controller hands the fans to the driver without a temperature reading") {
    FanController ctrl(simple(), 30, 90);
    const auto t = Clock::now();
    CHECK_FALSE(ctrl.decide(60, 20, t).driver);
    CHECK(ctrl.decide(-1, 20, t).driver);
}

TEST_CASE("at or above the profile's limit the controller demands 100 %") {
    FanController ctrl(FanCurve{50, {{50, 30}, {65, 40}}}, 30, 70);
    const auto t = Clock::now();
    CHECK(ctrl.decide(70, 20, t).pct == 100);
    CHECK(ctrl.decide(85, 20, t).pct == 100);
}

TEST_CASE("the fans start at the threshold and stop only well below it, idle, after a hold") {
    FanController ctrl(FanCurve{50, {{50, 30}, {80, 80}}}, 30, 90);
    auto t = Clock::now();
    CHECK(ctrl.decide(40, 20, t).driver);          // first reading below: the driver keeps them
    CHECK(ctrl.decide(49, 20, t).driver);
    CHECK_FALSE(ctrl.decide(50, 20, t).driver);    // at the threshold: the curve takes over
    t += std::chrono::seconds(10);
    CHECK_FALSE(ctrl.decide(45, 20, t).driver);    // 5 C below: still on the curve (gap is 8 C)
    CHECK_FALSE(ctrl.decide(42, 20, t).driver);    // 8 C below starts the hold, no stop yet
    t += std::chrono::seconds(59);
    CHECK_FALSE(ctrl.decide(42, 20, t).driver);
    t += std::chrono::seconds(1);
    CHECK(ctrl.decide(42, 20, t).driver);          // 60 s below and idle: stop
}

TEST_CASE("under load the fans never stop, however cool the card is") {
    FanController ctrl(FanCurve{50, {{50, 30}, {80, 80}}}, 30, 90);
    auto t = Clock::now();
    ctrl.decide(55, 90, t);
    for (int i = 0; i < 30; ++i) {
        t += std::chrono::seconds(10);
        CHECK_FALSE(ctrl.decide(40, 90, t).driver);   // 90 W: not idle
    }
    t += std::chrono::seconds(10);
    CHECK_FALSE(ctrl.decide(40, -1, t).driver);       // unknown power counts as load
}

TEST_CASE("the hold resets when the card warms up or draws power again") {
    FanController ctrl(FanCurve{50, {{50, 30}, {80, 80}}}, 30, 90);
    auto t = Clock::now();
    ctrl.decide(55, 20, t);
    ctrl.decide(42, 20, t);
    t += std::chrono::seconds(50);
    ctrl.decide(44, 20, t);                        // above the stop temperature: hold resets
    t += std::chrono::seconds(1);
    ctrl.decide(42, 20, t);
    t += std::chrono::seconds(59);
    CHECK_FALSE(ctrl.decide(42, 20, t).driver);    // only 59 s since the reset
    t += std::chrono::seconds(1);
    CHECK(ctrl.decide(42, 20, t).driver);
}

TEST_CASE("idle is a fifth of the card's power limit, never under 30 W") {
    CHECK(fan_idle_power_w(250) == 50);   // RTX 5070
    CHECK(fan_idle_power_w(200) == 40);   // RTX 4070
    CHECK(fan_idle_power_w(175) == 35);   // a 5070 at a 70 % limit
    CHECK(fan_idle_power_w(100) == 30);   // a small card keeps the old floor
    CHECK(fan_idle_power_w(0) == 30);     // limit unknown
}

namespace {
// Runs the fans on the user's RTX 5070 curve, then cools to 36 C at power_w.
FanController warm_5070(Clock::time_point& t, int power_w) {
    FanController ctrl(FanCurve{50, {{50, 60}, {70, 80}, {75, 100}}}, 30, 75);
    ctrl.decide(55, 120, t, 250);
    t += std::chrono::seconds(1);
    ctrl.decide(36, power_w, t, 250);
    return ctrl;
}
}

// Seen on the RTX 5070: 36 C, 39 W with the app's window and a video open,
// and the fans held at 60 % for good, because 39 W was never under 30 W.
TEST_CASE("an RTX 5070 at 39 W with a window open counts as idle and its fans stop") {
    auto t = Clock::now();
    FanController ctrl = warm_5070(t, 39);
    t += std::chrono::seconds(59);
    CHECK_FALSE(ctrl.decide(36, 39, t, 250).driver);
    t += std::chrono::seconds(1);
    CHECK(ctrl.decide(36, 39, t, 250).driver);
}

TEST_CASE("an RTX 5070 at its 24-26 W idle stops its fans") {
    auto t = Clock::now();
    FanController ctrl = warm_5070(t, 25);
    for (int w : {24, 26, 25}) {
        t += std::chrono::seconds(20);
        ctrl.decide(36, w, t, 250);
    }
    t += std::chrono::seconds(1);
    CHECK(ctrl.decide(36, 24, t, 250).driver);
}

TEST_CASE("an RTX 5070 under light load above a fifth of its limit keeps its fans") {
    auto t = Clock::now();
    FanController ctrl = warm_5070(t, 60);
    for (int i = 0; i < 30; ++i) {
        t += std::chrono::seconds(10);
        CHECK_FALSE(ctrl.decide(40, 60, t, 250).driver);   // 60 W: over 50 W
    }
    // Without a known limit, idle is still under 30 W: 39 W is load.
    t += std::chrono::seconds(10);
    CHECK_FALSE(ctrl.decide(36, 39, t).driver);
}

TEST_CASE("below the threshold, until they stop, the fans run at the minimum, not the curve's first point") {
    auto t = Clock::now();
    FanController ctrl = warm_5070(t, 39);
    CHECK(ctrl.decide(36, 39, t, 250).pct == 65);   // 55 C's speed: lowering waits 5 s, as always
    t += std::chrono::seconds(5);
    CHECK(ctrl.decide(36, 39, t, 250).pct == 30);   // the card's minimum
    t += std::chrono::seconds(1);
    CHECK(ctrl.decide(48, 39, t, 250).pct == 30);   // still below 50 C
    CHECK(ctrl.decide(50, 39, t, 250).pct == 60);   // at the threshold: the curve again, at once
    // A curve without a fan-stop zone keeps its first point below it.
    FanController always(FanCurve{std::nullopt, {{50, 60}, {75, 100}}}, 30, 75);
    CHECK(always.decide(36, 39, t, 250).pct == 60);
}

namespace {
// Runs the fans, lets them stop after `hold`, returns the time of the stop.
Clock::time_point cycle_to_stop(FanController& ctrl, Clock::time_point t, std::chrono::seconds hold) {
    ctrl.decide(55, 20, t);
    ctrl.decide(42, 20, t);
    t += hold - std::chrono::seconds(1);
    REQUIRE_FALSE(ctrl.decide(42, 20, t).driver);
    t += std::chrono::seconds(1);
    REQUIRE(ctrl.decide(42, 20, t).driver);
    return t;
}
}

TEST_CASE("fans that restart soon after stopping wait twice as long next time, up to 15 minutes") {
    using std::chrono::seconds;
    FanController ctrl(FanCurve{50, {{50, 30}, {80, 80}}}, 30, 90);
    auto t = Clock::now();
    ctrl.decide(55, 20, t);
    t = cycle_to_stop(ctrl, t, seconds(60));
    t += seconds(30);                                // restart 30 s later: pendulum
    t = cycle_to_stop(ctrl, t, seconds(120));
    t += seconds(30);
    t = cycle_to_stop(ctrl, t, seconds(240));
    t += seconds(30);
    t = cycle_to_stop(ctrl, t, seconds(480));
    t += seconds(30);
    t = cycle_to_stop(ctrl, t, seconds(900));        // 960 capped at 15 minutes
    t += seconds(30);
    t = cycle_to_stop(ctrl, t, seconds(900));
    t += seconds(600);                               // stopped 10 minutes: the pendulum is over
    cycle_to_stop(ctrl, t, seconds(60));
}

TEST_CASE("the controller raises at once and lowers only after 5 s") {
    FanController ctrl(simple(), 30, 90);
    auto t = Clock::now();
    CHECK(ctrl.decide(70, 20, t).pct == 70);
    CHECK(ctrl.decide(75, 20, t).pct == 75);          // up: immediate
    t += std::chrono::seconds(1);
    CHECK(ctrl.decide(60, 20, t).pct == 75);          // down: held
    t += std::chrono::seconds(4);
    CHECK(ctrl.decide(60, 20, t).pct == 75);          // 4 s: still held
    t += std::chrono::seconds(1);
    CHECK(ctrl.decide(60, 20, t).pct == 60);          // 5 s lower: follows
    t += std::chrono::seconds(1);
    CHECK(ctrl.decide(50, 20, t).pct == 60);          // a new drop starts a new wait
    CHECK(ctrl.decide(70, 20, t).pct == 70);          // and a rise cancels it
}

#include "core/types.hpp"

namespace {
// A fake card: records writes and reports what a real driver would.
struct FakeFans {
    bool manual = false;
    int target = 30;
    int writes = 0;
    bool fail_writes = false;
    int stall_below = 0;   // a manual target below this measures 0 %, like the reference card below 50 %
    unsigned generation = 0;   // moves on with a reconnect
    GpuControl gpu() {
        GpuControl g;
        g.fan_min_pct = 30;
        g.fan_generation = [this] { return generation; };
        g.set_fan_pct = [this](int pct) {
            ++writes;
            if (fail_writes) return false;
            manual = true;
            target = pct;
            return true;
        };
        g.set_fan_auto = [this] { manual = false; return true; };
        g.read_fan = [this] {
            const int speed = manual ? (target < stall_below ? 0 : target) : 0;
            return std::optional<FanReading>(FanReading{manual, target, speed});
        };
        return g;
    }
};
}

TEST_CASE("the driver writes the curve and hands the fans back on release") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    CHECK(d.tick(60, 20, t).mode == FanMode::Curve);
    CHECK(f.manual);
    CHECK(f.target == 60);
    d.release();
    CHECK_FALSE(f.manual);
    CHECK(d.state().mode == FanMode::Driver);
}

TEST_CASE("the driver only writes on a change of 2 % or more") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    d.tick(60, 20, t);
    d.tick(61, 20, t);   // 61 %: 1 % more, no write
    CHECK(f.writes == 1);
    d.tick(62, 20, t);   // 62 %: 2 % more, written
    CHECK(f.writes == 2);
    CHECK(f.target == 62);
}

TEST_CASE("a driver reset is re-applied") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    d.tick(60, 20, t);
    f.manual = false;   // TDR: the driver took the fans back
    CHECK(d.tick(60, 20, t).mode == FanMode::Curve);
    CHECK(f.manual);
    CHECK(f.writes == 2);
}

TEST_CASE("another tool's manual speed makes the driver step aside") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    d.tick(60, 20, t);
    f.target = 45;   // Afterburner set 45 %
    CHECK(d.tick(70, 20, t).mode == FanMode::Foreign);
    CHECK(f.target == 45);   // not overwritten
    CHECK(f.manual);         // and not handed back either: the other tool owns it
    CHECK(d.tick(80, 20, t).mode == FanMode::Foreign);
    CHECK(f.writes == 1);
}

TEST_CASE("fans handed back to the driver by the other program are the curve's again (F-T5-0)") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    CHECK_FALSE(d.stepped_aside());
    f.manual = true;
    f.target = 56;   // FanControl holds 56 %
    CHECK(d.tick(60, 150, t).mode == FanMode::Foreign);
    CHECK(d.stepped_aside());
    CHECK(d.tick(60, 150, t).mode == FanMode::Foreign);   // still manual: still its
    CHECK(f.writes == 0);
    f.manual = false;   // FanControl closed: the driver has them again
    const FanState s = d.tick(60, 150, t);
    CHECK(s.mode == FanMode::Curve);
    CHECK(f.manual);
    CHECK(f.target == 60);
    CHECK(d.stepped_aside());   // what was measured meanwhile was not on the curve alone
}

TEST_CASE("handed back below the fan-stop threshold, the driver keeps the fans until the card warms up") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, FanCurve{50, {{50, 52}, {70, 52}, {75, 100}}}, 75);
    const auto t = Clock::now();
    f.manual = true;
    f.target = 56;
    CHECK(d.tick(40, 15, t).mode == FanMode::Foreign);
    f.manual = false;
    CHECK(d.tick(40, 15, t).mode == FanMode::Driver);
    CHECK(f.writes == 0);
    CHECK(d.tick(52, 150, t + std::chrono::seconds(1)).mode == FanMode::Curve);
    CHECK(f.target == 52);
}

TEST_CASE("without a fan reading the driver keeps stepping aside") {
    FakeFans f;
    GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    f.manual = true;
    f.target = 56;
    CHECK(d.tick(60, 150, t).mode == FanMode::Foreign);
    g.read_fan = [] { return std::optional<FanReading>(); };
    f.manual = false;
    CHECK(d.tick(60, 150, t).mode == FanMode::Foreign);
    CHECK(f.writes == 0);
}

TEST_CASE("a failed write hands the fans back and stops") {
    FakeFans f;
    f.fail_writes = true;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    CHECK(d.tick(60, 20, t).mode == FanMode::Failed);
    CHECK_FALSE(f.manual);
    CHECK(d.tick(70, 20, t).mode == FanMode::Failed);
    CHECK(f.writes == 1);
}

TEST_CASE("after a reconnect a failed fan write gets the curve back") {
    FakeFans f;
    f.fail_writes = true;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    CHECK(d.tick(60, 20, t).mode == FanMode::Failed);
    f.fail_writes = false;
    CHECK(d.tick(60, 20, t).mode == FanMode::Failed);   // the same connection: it stays stopped
    CHECK(f.writes == 1);
    ++f.generation;
    CHECK(d.tick(60, 20, t).mode == FanMode::Curve);
    CHECK(f.manual);
    CHECK(f.target == 60);
}

TEST_CASE("a fan write that fails on the new connection stops until the next one") {
    FakeFans f;
    f.fail_writes = true;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    d.tick(60, 20, t);
    ++f.generation;
    CHECK(d.tick(60, 20, t).mode == FanMode::Failed);
    CHECK(f.writes == 2);
    CHECK(d.tick(60, 20, t).mode == FanMode::Failed);
    CHECK(f.writes == 2);
}

TEST_CASE("a control that never reconnects keeps a failed fan write stopped") {
    FakeFans f;
    f.fail_writes = true;
    GpuControl g = f.gpu();
    g.fan_generation = {};
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    d.tick(60, 20, t);
    f.fail_writes = false;
    ++f.generation;
    CHECK(d.tick(60, 20, t).mode == FanMode::Failed);
    CHECK(f.writes == 1);
}

TEST_CASE("no temperature reading hands the fans to the driver") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    d.tick(60, 20, t);
    CHECK(d.tick(-1, 20, t).mode == FanMode::Driver);
    CHECK_FALSE(f.manual);
}

TEST_CASE("a new curve applies on the next tick without a false 'another program'") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);
    const auto t = Clock::now();
    d.tick(60, 20, t);
    d.set_curve(FanCurve{std::nullopt, {{40, 70}, {80, 100}}}, 90);
    CHECK(d.tick(60, 20, t).mode == FanMode::Curve);
    CHECK(f.target == 85);
}

TEST_CASE("a card without fan control never gets a write") {
    GpuControl g;   // every fan callback empty
    FanDriver d(g, simple(), 90);
    CHECK(d.tick(60, 20, Clock::now()).mode == FanMode::Driver);
}

TEST_CASE("re-setting the same curve keeps the controller's state") {
    FakeFans f;
    const GpuControl g = f.gpu();
    const FanCurve c{50, {{50, 30}, {80, 80}}};
    FanDriver d(g, c, 90);
    auto t = Clock::now();
    CHECK(d.tick(55, 20, t).mode == FanMode::Curve);   // on the curve
    d.set_curve(c, 90);                            // the tray re-syncs every 30 s
    CHECK(d.tick(48, 20, t).mode == FanMode::Curve);   // within the 3 C hysteresis: still on the curve
    CHECK(d.tick(70, 20, t).pct == 63);
    d.set_curve(c, 90);
    t += std::chrono::seconds(1);
    CHECK(d.tick(60, 20, t).pct == 63);                // the slow-down wait survives the re-sync
}

TEST_CASE("another tool's manual speed is detected while the driver has the fans") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, FanCurve{50, {{50, 30}, {80, 80}}}, 90);
    const auto t = Clock::now();
    CHECK(d.tick(40, 20, t).mode == FanMode::Driver);   // fan-stop zone
    f.manual = true;                                // Afterburner sets 45 %
    f.target = 45;
    CHECK(d.tick(60, 20, t).mode == FanMode::Foreign);
    CHECK(f.target == 45);
    CHECK(f.writes == 0);
}

TEST_CASE("fan presets are valid, ordered from quiet to loud, and back each profile's default") {
    const FanPreset all[] = {FanPreset::Silent, FanPreset::Normal, FanPreset::Cool, FanPreset::Aggressive};
    for (const FanPreset p : all) CHECK(valid(fan_preset_curve(p)));
    for (size_t i = 1; i < std::size(all); ++i)   // each one louder than the one before at some temperature
        CHECK(quieter_than(fan_preset_curve(all[i - 1]), fan_preset_curve(all[i]), 83));
    CHECK(default_curve(Preset::Quiet) == fan_preset_curve(FanPreset::Silent));
    CHECK(default_curve(Preset::BestOfMyGpu) == fan_preset_curve(FanPreset::Normal));
    CHECK(default_curve(Preset::CoolAndEfficient) == fan_preset_curve(FanPreset::Cool));
    CHECK(default_curve(Preset::MaxPerformance) == fan_preset_curve(FanPreset::Aggressive));
}

TEST_CASE("fan preset names round-trip") {
    for (const FanPreset p : {FanPreset::Silent, FanPreset::Normal, FanPreset::Cool, FanPreset::Aggressive})
        CHECK(fan_preset_from_name(fan_preset_name(p)) == p);
    CHECK(std::string(fan_preset_name(FanPreset::Silent)) == "silent");
    CHECK_FALSE(fan_preset_from_name("turbo").has_value());
}

TEST_CASE("a fan that stalls at its manual speed raises the minimum until it runs") {
    using std::chrono::seconds;
    FakeFans f;
    f.stall_below = 50;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90);                   // simple(): 40 % at 35 C
    auto t = Clock::now();
    CHECK(d.tick(35, 20, t).pct == 40);
    for (int i = 1; i <= 3; ++i) CHECK(d.tick(35, 20, t + seconds(i)).pct == 40);   // spin-up grace: no verdict yet
    t += seconds(4);
    FanState s = d.tick(35, 20, t);
    CHECK(s.min_pct == 45);                         // stalled at 40 for 4 s: minimum raised
    CHECK(f.target == 45);
    t += seconds(4);
    s = d.tick(35, 20, t);
    CHECK(s.min_pct == 50);
    CHECK(f.target == 50);
    for (int i = 1; i <= 10; ++i) s = d.tick(35, 20, t + seconds(i));
    CHECK(s.min_pct == 50);                         // 50 % runs: no more raises
    CHECK(s.mode == FanMode::Curve);
}

TEST_CASE("a learned minimum is used from the start") {
    FakeFans f;
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90, 50);
    CHECK(d.tick(35, 20, Clock::now()).pct == 50);
    CHECK(d.state().min_pct == 50);
}

TEST_CASE("fans that stall even at 70 % go back to the driver") {
    using std::chrono::seconds;
    FakeFans f;
    f.stall_below = 101;                            // never runs
    const GpuControl g = f.gpu();
    FanDriver d(g, simple(), 90, 65);
    auto t = Clock::now();
    d.tick(35, 20, t);
    t += seconds(4);
    CHECK(d.tick(35, 20, t).min_pct == 70);
    t += seconds(4);
    CHECK(d.tick(35, 20, t).mode == FanMode::Failed);
    CHECK_FALSE(f.manual);
    const int writes = f.writes;
    ++f.generation;                                 // a reconnect does not make these fans spin
    CHECK(d.tick(35, 20, t).mode == FanMode::Failed);
    CHECK(f.writes == writes);
}

TEST_CASE("who has the fans, for the label next to the fan speed") {
    // No run: what the app's own curve driver says, as before.
    CHECK(fan_owner(FanMode::Curve, true, false, false, std::nullopt) == FanOwner::Curve);
    CHECK(fan_owner(FanMode::Foreign, true, false, false, std::nullopt) == FanOwner::Other);
    CHECK(fan_owner(FanMode::Driver, true, false, false, std::nullopt) == FanOwner::Driver);
    CHECK(fan_owner(FanMode::Driver, false, false, false, std::nullopt) == FanOwner::Unknown);   // fan control is off or absent
    // During a run the app's own driver is released and says nothing: the
    // card does. A speed set by hand is the run's; while the run measures the
    // fans it says so.
    CHECK(fan_owner(FanMode::Driver, true, true, false, true) == FanOwner::Run);
    CHECK(fan_owner(FanMode::Driver, true, true, true, true) == FanOwner::Measuring);
    // The run left the fans to the NVIDIA driver (the undervolt search does), or handed them back.
    CHECK(fan_owner(FanMode::Driver, true, true, false, false) == FanOwner::Driver);
    CHECK(fan_owner(FanMode::Driver, true, true, true, false) == FanOwner::Driver);   // between two speeds of the tune
    // The fans could not be read: no claim either way.
    CHECK(fan_owner(FanMode::Driver, true, true, true, std::nullopt) == FanOwner::Unknown);
    // A run on a card without fan control is still a run: the label follows the card, not the setting.
    CHECK(fan_owner(FanMode::Driver, false, true, false, true) == FanOwner::Run);
    // The run is over: back to what the app's own driver says.
    CHECK(fan_owner(FanMode::Driver, true, false, true, true) == FanOwner::Driver);
    CHECK(fan_owner(FanMode::Curve, true, false, true, true) == FanOwner::Curve);
    // FanControl holds a manual speed during a run: not "(run)" (F-T4-2).
    CHECK(fan_owner(FanMode::Driver, true, true, false, true, true) == FanOwner::Other);
    CHECK(fan_owner(FanMode::Driver, true, true, true, true, true) == FanOwner::Other);
    CHECK(fan_owner(FanMode::Driver, true, true, false, false, true) == FanOwner::Driver);   // handed back to the driver
    CHECK(fan_owner(FanMode::Driver, true, false, false, true, true) == FanOwner::Driver);   // no run: the run's word is old
}

TEST_CASE("every owner of the fans has its label") {
    CHECK(std::string(fan_owner_label(FanOwner::Unknown)).empty());
    CHECK(std::string(fan_owner_label(FanOwner::Driver)) == " (driver)");
    CHECK(std::string(fan_owner_label(FanOwner::Curve)) == " (curve)");
    CHECK(std::string(fan_owner_label(FanOwner::Other)) == " (other program)");
    CHECK(std::string(fan_owner_label(FanOwner::Run)) == " (run)");
    CHECK(std::string(fan_owner_label(FanOwner::Measuring)) == " (tuning)");
    // The label shares a tile with the speed: none much longer than the one that is known to fit.
    for (FanOwner o : {FanOwner::Driver, FanOwner::Curve, FanOwner::Run, FanOwner::Measuring})
        CHECK(std::string(fan_owner_label(o)).size() <= std::string(" (driver)").size());
}

TEST_CASE("a curve moves up with the limit: the first point stays, the rest go up by the difference") {
    // The example of docs/planned.md: Normal, drawn against 75 C, on a card
    // whose limit is 85 C.
    const FanCurve moved = shifted_curve(fan_preset_curve(FanPreset::Normal), 10);
    CHECK(moved == FanCurve{50, {{50, 35}, {70, 45}, {80, 65}, {85, 100}}});
    // The card idles as before: the fan-stop threshold and the first point.
    CHECK(moved.stop_below_c == fan_preset_curve(FanPreset::Normal).stop_below_c);
    CHECK(moved.points.front() == fan_preset_curve(FanPreset::Normal).points.front());
    // A curve whose last point is above the limit it was drawn against moves the same way.
    CHECK(shifted_curve(fan_preset_curve(FanPreset::Silent), 10) == FanCurve{50, {{50, 30}, {75, 40}, {85, 55}, {90, 75}}});
}

TEST_CASE("a limit that did not go up leaves the curve exactly as it is") {
    for (const FanPreset p : {FanPreset::Silent, FanPreset::Normal, FanPreset::Cool, FanPreset::Aggressive}) {
        CHECK(shifted_curve(fan_preset_curve(p), 0) == fan_preset_curve(p));
        CHECK(shifted_curve(fan_preset_curve(p), -5) == fan_preset_curve(p));   // a lower limit moves nothing down
    }
    const FanCurve drawn{std::nullopt, {{40, 40}, {70, 90}}};
    CHECK(shifted_curve(drawn, 0) == drawn);
}

TEST_CASE("a moved curve is still one the controller can follow") {
    // Whatever the preset and however far: valid, and never past the editor's 100 C.
    for (const FanPreset p : {FanPreset::Silent, FanPreset::Normal, FanPreset::Cool, FanPreset::Aggressive})
        for (int by = 1; by <= 40; ++by) {
            const FanCurve moved = shifted_curve(fan_preset_curve(p), by);
            CAPTURE(fan_preset_name(p));
            CAPTURE(by);
            CHECK(valid(moved));
            CHECK(moved.points.size() == fan_preset_curve(p).points.size());
            for (size_t i = 0; i < moved.points.size(); ++i) CHECK(moved.points[i].pct == fan_preset_curve(p).points[i].pct);
        }
    // Points that would pass 100 C stack up below it, in order.
    CHECK(shifted_curve(FanCurve{std::nullopt, {{40, 40}, {90, 80}, {95, 100}}}, 20) == FanCurve{std::nullopt, {{40, 40}, {99, 80}, {100, 100}}});
}

TEST_CASE("on a card that runs hot the fans no longer go to 100 % at the profile's 75 C") {
    // The tester's RTX 3080 Ti with its undervolt: 74 C under load. With the
    // curve as drawn and the profile's limit that was 93 % fan (it ran 66 % at
    // stock); with the limit this card has, 85 C, and the curve moved with it,
    // the same temperature asks for 53 %.
    const FanCurve normal = fan_preset_curve(FanPreset::Normal);
    const auto t = Clock::now();
    FanController as_it_was(normal, 30, 75);
    CHECK(as_it_was.decide(74, 230, t).pct == 93);
    CHECK(as_it_was.decide(75, 230, t).pct == 100);
    FanController moved(shifted_curve(normal, 85 - 75), 30, 85);
    CHECK(moved.decide(74, 230, t).pct == 53);
    CHECK(moved.decide(80, 230, t).pct == 65);
    CHECK(moved.decide(84, 230, t).pct == 93);
    CHECK(moved.decide(85, 230, t).pct == 100);   // the limit still means every fan there is
}
