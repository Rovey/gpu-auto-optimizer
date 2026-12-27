#include "doctest/doctest.h"

#include "app/common.hpp"
#include "app/common_internal.hpp"
#include "core/boot.hpp"
#include "core/search.hpp"
#include "core/step_down.hpp"
#include <string>
#include <vector>

using gao::app::AllInOneOutcome;
using gao::app::driver_resets;
using gao::app::OptimizeOutcome;
using gao::app::UndervoltOutcome;

TEST_CASE("a run's driver resets are counted over its steps") {
    OptimizeOutcome overclock;
    overclock.ran = true;
    overclock.result.driver_resets = 1;
    CHECK(driver_resets(overclock) == 1);

    UndervoltOutcome undervolt;
    undervolt.ran = true;
    undervolt.result.driver_resets = 1;
    CHECK(driver_resets(undervolt) == 1);

    AllInOneOutcome all;
    all.overclock = overclock;
    CHECK(driver_resets(all) == 1);
    all.undervolt = undervolt;
    CHECK(driver_resets(all) == 2);
}

TEST_CASE("a step that did not run counts no driver reset") {
    OptimizeOutcome overclock;
    overclock.result.driver_resets = 1;   // never valid when the step did not run
    CHECK(driver_resets(overclock) == 0);

    UndervoltOutcome undervolt;
    undervolt.result.driver_resets = 1;
    CHECK(driver_resets(undervolt) == 0);

    CHECK(driver_resets(AllInOneOutcome{}) == 0);
}

namespace {

bool has_line(const std::vector<std::string>& lines, const std::string& part) {
    for (const std::string& l : lines)
        if (l.find(part) != std::string::npos) return true;
    return false;
}

gao::StabilityResult measured(double score, int power_w) {
    gao::StabilityResult s;
    s.verdict = gao::Verdict::Stable;
    s.score = score;
    s.avg_core_mhz = 2895;
    s.avg_mem_mhz = 15850;
    s.peak_temp_c = 71;
    s.end_fan_pct = 35;
    s.avg_power_w = power_w;
    s.seconds = 300;
    return s;
}

}

// Hardware check 99: run.log ended at the final test. The end of a run is
// now a set of lines that goes through the run's log like every other line.
TEST_CASE("the end of an all-in-one run is in its result lines, with the final test") {
    AllInOneOutcome all;
    all.ran = true;
    all.ok = true;
    all.profile.power_pct = 100;
    all.profile.core_mhz = 255;
    all.profile.mem_mhz = 1850;
    all.profile.undervolt = gao::UndervoltTune{965000, 2940000, 0};
    all.fan.ok = true;
    all.fan.hold_pct = 35;
    all.fan.hold_temp_c = 69;
    all.stock = measured(5786, 199);
    all.now = measured(5970, 171);
    all.overclock.ran = true;
    all.overclock.result.driver_resets = 1;
    const auto lines = gao::app::result_lines(all);
    REQUIRE_FALSE(lines.empty());
    CHECK(lines.front() == "RESULT: power 100 %, core +255 MHz, mem +1850 MHz, 2940 MHz at 965 mV, fans 35 % at 69 C");
    CHECK(has_line(lines, "driver resets during this run: 1"));
    CHECK(has_line(lines, "stock: score=5786 it/s"));
    CHECK(has_line(lines, "now:   score=5970 it/s"));
    CHECK(has_line(lines, "that is +3.2 % score and -14.1 % power against stock"));
}

TEST_CASE("a run that ended without a result says why in its result lines") {
    AllInOneOutcome all;
    all.ran = true;
    all.error = "aborted";
    CHECK(gao::app::result_lines(all).front() == "RESULT: not applied -- aborted");

    // Refused before anything was tuned (other programs on the card): the
    // same words as the other runs use.
    AllInOneOutcome refused;
    refused.error = "other programs are using the graphics card: chrome (1 %)";
    CHECK(gao::app::result_lines(refused) ==
          std::vector<std::string>{"RESULT: not started -- other programs are using the graphics card: chrome (1 %)"});

    OptimizeOutcome stopped;
    stopped.error = "another program is tuning the card";
    CHECK(gao::app::result_lines(stopped).front() == "RESULT: not started -- another program is tuning the card");

    OptimizeOutcome failed;
    failed.ran = true;
    failed.result.reason = "the driver reset twice";
    failed.result.stock_restored = true;
    failed.result.driver_resets = 2;
    const auto lines = gao::app::result_lines(failed);
    CHECK(lines.front() == "RESULT: not applied -- the driver reset twice (card at stock)");
    CHECK(has_line(lines, "driver resets during this run: 2"));
}

// Hardware check 98: the retest's score went to the console only.
TEST_CASE("a retest's result lines carry the test's score") {
    gao::app::RetestOutcome retest;
    retest.ran = true;
    retest.ok = true;
    retest.driver = "617.42";
    retest.driver_was = "617.14";
    retest.result.test = measured(5742, 190);
    const auto lines = gao::app::result_lines(retest);
    REQUIRE(lines.size() == 2);
    CHECK(lines[0].find("STABLE score=5742 it/s") != std::string::npos);
    CHECK(lines[1].rfind("RESULT: the tune holds on driver 617.42 (it was tested on 617.14) and is applied: ", 0) == 0);
}

TEST_CASE("a stepped retest names its step") {
    gao::app::RetestOutcome retest;
    retest.ran = true;
    retest.ok = true;
    retest.driver = "617.42";
    retest.driver_was = "617.14";
    retest.result.test = measured(5742, 190);
    retest.first_step = 1;
    retest.final_step = 2;
    const auto lines = gao::app::result_lines(retest);
    REQUIRE(lines.size() == 2);
    CHECK(lines[1].rfind("RESULT: the tune held at -10 % (step 2) after -5 % (step 1) failed", 0) == 0);
}

TEST_CASE("a retest that stepped from the tune the run found names it") {
    gao::app::RetestOutcome retest;
    retest.ran = true;
    retest.ok = true;
    retest.driver = "617.42";
    retest.driver_was = "617.14";
    retest.result.test = measured(5742, 190);
    retest.first_step = 0;
    retest.final_step = 1;
    const auto lines = gao::app::result_lines(retest);
    REQUIRE(lines.size() == 2);
    CHECK(lines[1].rfind("RESULT: the tune held at -5 % (step 1) after the tune the run found failed, on driver ", 0) == 0);
}

TEST_CASE("a retest that stepped more than once names the range that failed") {
    gao::app::RetestOutcome retest;
    retest.ran = true;
    retest.ok = true;
    retest.driver = "617.42";
    retest.driver_was = "617.14";
    retest.result.test = measured(5742, 190);
    retest.first_step = 1;
    retest.final_step = 3;
    auto lines = gao::app::result_lines(retest);
    REQUIRE(lines.size() == 2);
    CHECK(lines[1].rfind("RESULT: the tune held at -15 % (step 3) after -5 % (step 1) to -10 % (step 2) failed, on driver 617.42 "
                         "(it was tested on 617.14), and is applied: ",
                         0) == 0);
    retest.first_step = 0;
    lines = gao::app::result_lines(retest);
    REQUIRE(lines.size() == 2);
    CHECK(lines[1].rfind("RESULT: the tune held at -15 % (step 3) after the tune the run found to -10 % (step 2) failed, ", 0) == 0);
}

TEST_CASE("a retest on the driver the tune was tested on does not name it twice") {
    gao::app::RetestOutcome retest;
    retest.ran = true;
    retest.ok = true;
    retest.driver = "621.14";
    retest.driver_was = "621.14";
    retest.result.test = measured(5870, 164);
    auto lines = gao::app::result_lines(retest);
    REQUIRE(lines.size() == 2);
    CHECK(lines[1].rfind("RESULT: the tune holds on driver 621.14 and is applied: ", 0) == 0);
    CHECK(gao::app::retest_boot_line(retest).rfind("tested on driver 621.14: applied ", 0) == 0);
    retest.first_step = 1;
    retest.final_step = 3;
    lines = gao::app::result_lines(retest);
    REQUIRE(lines.size() == 2);
    CHECK(lines[1].rfind("RESULT: the tune held at -15 % (step 3) after -5 % (step 1) to -10 % (step 2) failed, on driver 621.14, and is "
                         "applied: ",
                         0) == 0);
    // After a driver update both are named.
    retest.driver = "621.30";
    CHECK(gao::app::retest_boot_line(retest).rfind("tested again on driver 621.30 (it was tested on 621.14): applied ", 0) == 0);
}

TEST_CASE("the logon refusal on a PC with two NVIDIA GPUs says why") {
    const std::string text = gao::app::decision_text(gao::BootDecision::SeveralGpus, gao::Config{}, "617.14");
    CHECK(text == gao::kSeveralGpusRefusal);
    CHECK(text.find("more than one NVIDIA GPU") != std::string::npos);
    CHECK(text.find("Nothing was changed.") != std::string::npos);
    // It ends with what someone with two cards can do about it.
    const std::string ask = "If you have two NVIDIA cards and want to help make this work, open an issue at "
                            "https://github.com/Rovey/gpu-auto-optimizer/issues";
    CHECK(text.size() >= ask.size());
    CHECK(text.compare(text.size() - ask.size(), ask.size(), ask) == 0);
}

TEST_CASE("the logon refusal after too many crashes offers the step down first") {
    gao::Config c;
    c.boot_strikes = gao::kMaxBootStrikes;
    CHECK(gao::app::decision_text(gao::BootDecision::TooManyStrikes, c, "617.14") ==
          "disabled after " + std::to_string(gao::kMaxBootStrikes) +
              " crashes; turn boot-apply on again to retry; or lower the tune 5 % and turn boot-apply on again");
}

namespace {
// The found tune of a saved profile that was lowered to `step`, with `failed` on record.
gao::Config stepped_config(int step, int failed) {
    gao::Config c;
    gao::Profile p;
    p.power_pct = 110;
    p.core_mhz = 150;
    p.mem_mhz = 1000;
    p.driver = "617.14";
    p.gpu = "GPU-1";
    c.profile = gao::at_step(p, step, gao::kDefaultGridKhz);
    c.profile->step_down->failed_step = failed;
    return c;
}
}

TEST_CASE("the logon refusal of a tune that failed its test names the step") {
    gao::Config c = stepped_config(2, 2);
    CHECK(gao::app::decision_text(gao::BootDecision::FailedTest, c, "617.14") ==
          "the saved tune failed its test at -10 % (step 2); optimize again or lower it 5 %");
    c = stepped_config(gao::kMaxStep, gao::kMaxStep);
    CHECK(gao::app::decision_text(gao::BootDecision::FailedTest, c, "617.14") ==
          "the saved tune failed its test at -50 % (step 10); optimize again");
}

TEST_CASE("a stepped retest that found no step that holds names the steps that failed") {
    gao::app::RetestOutcome retest;
    retest.ran = true;
    retest.driver = retest.driver_was = "617.14";
    retest.result.test = measured(5742, 190);
    retest.result.test.verdict = gao::Verdict::WrongResult;
    retest.error = "the tune did not hold on driver 617.14 (WRONG RESULT); optimize again -- card at stock";
    retest.first_step = 1;
    retest.final_step = 10;
    auto lines = gao::app::result_lines(retest);
    REQUIRE(lines.size() == 2);
    CHECK(lines[1] == "RESULT: not applied -- -5 % (step 1) to -50 % (step 10) failed: " + retest.error);
    retest.first_step = 0;
    retest.final_step = 1;
    lines = gao::app::result_lines(retest);
    CHECK(lines[1] == "RESULT: not applied -- the tune the run found to -5 % (step 1) failed: " + retest.error);
    // One step that failed on its own is named too, at step 0 not.
    retest.first_step = retest.final_step = 2;
    CHECK(gao::app::result_lines(retest)[1] == "RESULT: not applied -- -10 % (step 2) failed: " + retest.error);
    retest.first_step = retest.final_step = 0;
    CHECK(gao::app::result_lines(retest)[1] == "RESULT: not applied -- " + retest.error);
    // Stopped: the step under test did not fail.
    retest.first_step = 1;
    retest.final_step = 2;
    retest.result.test.verdict = gao::Verdict::Aborted;
    retest.error = "aborted -- card at stock";
    CHECK(gao::app::result_lines(retest)[1] == "RESULT: not applied -- " + retest.error);
    // Stopped after a step down: the step under test is on the card and saved, and the line says so.
    retest.reapplied = true;
    retest.driver = retest.driver_was = "621.14";
    retest.error = "aborted -- -10 % (step 2) is on the card again";
    const std::string stopped = gao::app::result_lines(retest)[1];
    CHECK(stopped.rfind("RESULT: stopped while testing -10 % (step 2) on driver 621.14, after -5 % (step 1) failed; "
                        "-10 % (step 2) is applied and saved, not tested on its own: ", 0) == 0);
    CHECK(stopped.find("not applied") == std::string::npos);
    retest.first_step = 0;
    retest.final_step = 3;
    CHECK(gao::app::retest_stopped_line(retest).find(", after the tune the run found to -10 % (step 2) failed; ") != std::string::npos);
}

TEST_CASE("a retest that ran and failed tells a running tray to stop keeping the tune") {
    gao::app::RetestOutcome retest;
    retest.ran = true;
    retest.result.test = measured(5742, 190);
    CHECK_FALSE(gao::app::retest_failed(retest));   // it held, and only the save went wrong
    retest.result.test.verdict = gao::Verdict::WrongResult;
    CHECK(gao::app::retest_failed(retest));
    retest.ok = true;
    CHECK_FALSE(gao::app::retest_failed(retest));
    retest.ok = false;
    retest.result.test.verdict = gao::Verdict::Aborted;
    CHECK_FALSE(gao::app::retest_failed(retest));   // stopped: the tune it found is put back
    retest.result.test = gao::StabilityResult{};       // refused before the test: nothing changed
    CHECK_FALSE(gao::app::retest_failed(retest));
}

TEST_CASE("a tune that failed its test can be lowered, not raised") {
    std::string why;
    const gao::Config failed = stepped_config(2, 2);
    const auto down = gao::app::step_base(failed, -1, "617.14", "GPU-1", 1, &why);
    REQUIRE(down);
    CHECK(down->step_down->step == 2);
    CHECK_FALSE(gao::app::step_base(failed, 1, "617.14", "GPU-1", 1, &why));
    CHECK(why == gao::app::decision_text(gao::BootDecision::FailedTest, failed, "617.14"));
    // Every other refusal holds both ways.
    CHECK_FALSE(gao::app::step_base(failed, -1, "617.42", "GPU-1", 1, &why));
    CHECK_FALSE(gao::app::step_base(failed, -1, "617.14", "GPU-2", 1, &why));
    // Strikes only gate the logon apply.
    gao::Config struck = stepped_config(2, 1);
    struck.boot_strikes = gao::kMaxBootStrikes;
    CHECK(gao::app::step_base(struck, 1, "617.14", "GPU-1", 1, &why));
}

TEST_CASE("a step that was refused before anything was written says the card was not changed") {
    CHECK(gao::app::step_not_applied("profile values out of range; nothing applied", true) ==
          "not applied, the card was not changed: profile values out of range; nothing applied");
    CHECK(gao::app::step_not_applied("setting core +150 MHz failed -- card at stock", true) ==
          "not applied: setting core +150 MHz failed -- card at stock");
    CHECK(gao::app::step_not_applied("setting core +150 MHz failed -- reset to stock FAILED, run `gao --reset`", false) ==
          "not applied: setting core +150 MHz failed -- reset to stock FAILED, run `gao --reset`");
}

namespace {
// A five-minute measurement whose whole-run numbers differ from its counted
// half, so that a test sees which of the two is shown and kept.
gao::StabilityResult judged_run(double score, int power_w, int avg_temp_c, int avg_fan_pct, int peak_temp_c, int end_fan_pct) {
    gao::StabilityResult r;
    r.seconds = 300;
    r.score = score - 100;          // the whole run, warm-up included
    r.avg_power_w = power_w + 10;
    r.avg_core_mhz = 2800;
    r.avg_mem_mhz = 10500;
    r.peak_temp_c = peak_temp_c;
    r.end_fan_pct = end_fan_pct;
    r.counted = {150, score, power_w, 2790, 10501, avg_temp_c, avg_fan_pct};
    return r;
}
}

TEST_CASE("an undervolt judged against stock shows the averages it was judged on, and the peak apart") {
    UndervoltOutcome o;
    o.ran = true;
    o.saved = true;
    o.result.ok = true;
    o.result.freq_khz = 2790000;
    o.result.applied_uv = 990000;
    o.result.stock_uv = 1100000;
    o.result.baseline.score = 5600;   // the ceiling's measurement; not what is compared
    o.before = judged_run(5641, 194, 66, 60, 68, 61);
    o.after = judged_run(5625, 155, 59, 55, 61, 56);
    o.fans_on_curve = true;
    const auto lines = gao::app::result_lines(o);
    CHECK(has_line(lines, "  before: averages of the last 150 s: score=5641 it/s  core=2790 MHz  power=194 W  temp=66 C  fan=60 %;  "
                          "whole 300 s: peak=68 C  fan at the end=61 %"));
    CHECK(has_line(lines, "  after:  averages of the last 150 s: score=5625 it/s  core=2790 MHz  power=155 W  temp=59 C  fan=55 %;  "
                          "whole 300 s: peak=61 C  fan at the end=56 %"));
    CHECK(has_line(lines, "  both with the fans on the app's curve; the result was judged on the averages"));
    CHECK_FALSE(has_line(lines, "score=5600"));
    CHECK_FALSE(has_line(lines, "score=5541"));   // the whole run's score is not the one compared
}

TEST_CASE("an undervolt judged while another program had the fans does not say they were on the app's curve (F-T4-3)") {
    UndervoltOutcome o;
    o.ran = true;
    o.saved = true;
    o.result.ok = true;
    o.result.freq_khz = 2790000;
    o.result.applied_uv = 990000;
    o.result.stock_uv = 1100000;
    o.before = judged_run(5402, 193, 71, 56, 74, 56);
    o.after = judged_run(5386, 149, 61, 56, 63, 56);
    const auto lines = gao::app::result_lines(o);   // fans_on_curve: false, as with FanControl at 56 %
    CHECK_FALSE(has_line(lines, "both with the fans on the app's curve"));
    CHECK(has_line(lines, "  not with the fans on the app's curve (another program or the driver had them); the result was judged on "
                          "the averages"));
}

namespace {
// A card whose fans another program holds at 56 % until `manual` is cleared; the run's own writes can be made to fail.
struct HeldFans {
    bool manual = true;
    bool writes_fail = false;
    std::vector<std::string> log;
    gao::GpuControl gpu() {
        gao::GpuControl g;
        g.read = [] {
            gao::Telemetry t;
            t.temp_c = 60;
            t.power_w = 150;
            t.ok = true;
            return t;
        };
        g.read_fan = [this] { return std::optional<gao::FanReading>(gao::FanReading{manual, 56, 56}); };
        g.set_fan_pct = [this](int) { return !writes_fail; };
        g.set_fan_auto = [this] { manual = false; return true; };
        return g;
    }
    gao::app::OptimizeHooks hooks() {
        gao::app::OptimizeHooks h;
        h.log = [this](const std::string& line) { log.push_back(line); };
        return h;
    }
};
}

TEST_CASE("a run says in its log when another program holds the fans, and when it hands them back") {
    HeldFans card;
    const gao::GpuControl gpu = card.gpu();
    const gao::app::OptimizeHooks hooks = card.hooks();
    gao::FanDriver fans(gpu, gao::fan_preset_curve(gao::FanPreset::Normal), 75);
    gao::app::read_with_fans(gpu, fans, hooks);
    gao::app::read_with_fans(gpu, fans, hooks);   // still held: said once
    CHECK(card.log == std::vector<std::string>{gao::kFansForeignLine});
    CHECK(gao::run_fans(card.log).other_holds);
    card.manual = false;   // FanControl closed
    gao::app::read_with_fans(gpu, fans, hooks);
    CHECK(card.log == std::vector<std::string>{gao::kFansForeignLine, gao::kFansHandedBackLine});
    CHECK_FALSE(gao::run_fans(card.log).other_holds);
}

TEST_CASE("fans handed back while the run's own write fails are the driver's: the log does not say the curve has them") {
    HeldFans card;
    const gao::GpuControl gpu = card.gpu();
    const gao::app::OptimizeHooks hooks = card.hooks();
    gao::FanDriver fans(gpu, gao::fan_preset_curve(gao::FanPreset::Normal), 75);
    gao::app::read_with_fans(gpu, fans, hooks);
    card.manual = false;        // a driver reset takes the fans from the other program...
    card.writes_fail = true;    // ...and the run's write right after it does not verify
    gao::app::read_with_fans(gpu, fans, hooks);
    CHECK(fans.state().mode == gao::FanMode::Failed);
    CHECK(card.log == std::vector<std::string>{gao::kFansForeignLine, gao::kFansFailedLine});
    CHECK_FALSE(gao::run_fans(card.log).other_holds);   // the window stops saying another program holds them
}

TEST_CASE("the saved comparison of a judged undervolt keeps the averages it was judged on, and survives the profile file") {
    const gao::AgainstStock a = gao::app::counted_against_stock(judged_run(5641, 194, 66, 60, 68, 61), judged_run(5625, 155, 59, 55, 61, 56));
    CHECK(a.stock.score == doctest::Approx(5641));
    CHECK(a.stock.power_w == 194);
    CHECK(a.stock.core_mhz == 2790);
    CHECK(a.stock.mem_mhz == 10501);
    CHECK(a.stock.avg_temp_c == 66);
    CHECK(a.stock.avg_fan_pct == 60);
    CHECK(a.stock.counted_s == doctest::Approx(150));
    CHECK(a.stock.peak_temp_c == 68);   // the whole run's, apart
    CHECK(a.stock.fan_pct == 61);
    CHECK(a.tuned.score == doctest::Approx(5625));
    CHECK(a.tuned.power_w == 155);
    CHECK(a.tuned.avg_temp_c == 59);
    CHECK(a.tuned.avg_fan_pct == 55);
    CHECK(a.tuned.peak_temp_c == 61);

    gao::Config c;
    c.profile = gao::Profile{gao::Preset::Undervolt, 100, 0, 0, "617.42", "GPU-1", "2026-11-14 18:00"};
    c.profile->undervolt = gao::UndervoltTune{990000, 2790000, 0};
    c.profile->against_stock = a;
    const gao::Config back = gao::from_json(gao::to_json(c));
    REQUIRE(back.profile);
    REQUIRE(back.profile->against_stock);
    CHECK(*back.profile->against_stock == a);
}

TEST_CASE("an undervolt that gained nothing against stock is not applied, and says why") {
    UndervoltOutcome o;
    o.ran = true;
    o.result.ok = false;
    o.result.stock_restored = true;
    o.result.reason = "no gain against stock: not less power, not cooler, not quieter (score 5000 against 5000 it/s (+0.0 %))";
    CHECK(gao::app::result_lines(o).front() ==
          "RESULT: not applied -- no gain against stock: not less power, not cooler, not quieter (score 5000 against 5000 it/s "
          "(+0.0 %)) (card at stock)");
}

// Hardware check 115: a reset to stock that failed after a driver reset.
TEST_CASE("a run that lost the card to a driver reset says so, and to restart Windows") {
    OptimizeOutcome lost;
    lost.ran = true;
    lost.result.reason = "could not set the card to stock while recovering";
    lost.result.stock_restored = false;
    lost.result.driver_resets = 1;
    CHECK(gao::app::gpu_unreachable(lost));
    const auto lines = gao::app::result_lines(lost);
    CHECK(lines.front() == "RESULT: not applied -- could not set the card to stock while recovering (reset to stock FAILED, the GPU could not be reached)");
    CHECK(has_line(lines, "could not be restored to stock or confirmed"));
    CHECK(has_line(lines, "may still run changed clocks"));
    CHECK(has_line(lines, "restart Windows; `gao --reset` will not help while the driver does not answer"));
    CHECK(has_line(lines, "Start no other run until the card answers again"));
    CHECK_FALSE(has_line(lines, "card at stock"));
    CHECK_FALSE(has_line(lines, "run `gao --reset`"));
    CHECK(has_line(lines, "driver resets during this run: 1"));

    UndervoltOutcome uv;
    uv.ran = true;
    uv.result.reason = "the driver did not come back after a reset";
    uv.result.stock_restored = false;
    uv.result.driver_resets = 1;
    CHECK(gao::app::gpu_unreachable(uv));
    CHECK(has_line(gao::app::result_lines(uv), "restart Windows"));

    AllInOneOutcome all;
    all.ran = true;
    all.overclock = lost;
    all.error = std::string("the overclock: could not set the card to stock while recovering (its own reset to stock failed; tried again)") +
                gao::app::kGpuUnreachableEnd;
    CHECK(gao::app::gpu_unreachable(all));
    CHECK(has_line(gao::app::result_lines(all), "restart Windows"));
}

TEST_CASE("a failed reset with no driver reset, and a recovery that got stock back, keep their words") {
    OptimizeOutcome refused;   // a write the card refused while it still answered
    refused.ran = true;
    refused.result.reason = "could not reset to stock";
    refused.result.stock_restored = false;
    refused.result.driver_resets = 0;
    CHECK_FALSE(gao::app::gpu_unreachable(refused));
    CHECK(gao::app::result_lines(refused) ==
          std::vector<std::string>{"RESULT: not applied -- could not reset to stock (reset to stock FAILED, run `gao --reset`)"});

    OptimizeOutcome back;   // a driver reset, and the way out got stock back
    back.ran = true;
    back.result.reason = "the driver reset twice";
    back.result.stock_restored = true;
    back.result.driver_resets = 2;
    CHECK_FALSE(gao::app::gpu_unreachable(back));
    CHECK(gao::app::result_lines(back).front() == "RESULT: not applied -- the driver reset twice (card at stock)");

    AllInOneOutcome all;   // its own reset failed, but no step lost the card
    all.ran = true;
    all.error = "the fan tune: a write did not verify -- reset to stock FAILED, run `gao --reset`";
    CHECK_FALSE(gao::app::gpu_unreachable(all));
    CHECK_FALSE(has_line(gao::app::result_lines(all), "restart Windows"));
}

// Issue #110: a laptop card on which a run only said that it could not set the
// card to stock, with nothing to tell which step the driver had refused.
TEST_CASE("a run that could not set the card to stock says which step failed, in its RESULT line too") {
    const std::string why = "power limit: write refused, NVML error 3 (not supported), now 60 W, default 50 W";
    gao::GpuControl gpu;
    gpu.stock_failure = [&] { return why; };
    UndervoltOutcome o;   // not started: the reset comes before the measurement at stock
    o.error = gao::with_stock_failure(gpu, "could not set the card to stock");
    CHECK(gao::app::result_lines(o) == std::vector<std::string>{"RESULT: not started -- could not set the card to stock: " + why});
    CHECK_FALSE(gao::app::is_refusal(o.error));   // a fault: the window keeps run.log with it

    // A control that gives no reason, and a reset that did not fail, leave the words as they were.
    CHECK(gao::with_stock_failure(gao::GpuControl{}, "could not set the card to stock") == "could not set the card to stock");
    gpu.stock_failure = [] { return std::string(); };
    CHECK(gao::with_stock_failure(gpu, "could not set the card to stock") == "could not set the card to stock");
}

// Hardware check 115, the paths after the overclock and the undervolt: the
// fan step of All in one and the retest end their reasons with stock_end.
TEST_CASE("a way out to stock says where it left the card, and after a driver reset that the GPU could not be reached") {
    gao::GpuControl stock, refused, none;
    stock.reset_to_stock = [] { return true; };
    refused.reset_to_stock = [] { return false; };
    using gao::app::reset_and_say;
    CHECK(reset_and_say(stock, "aborted", false) == "aborted -- card at stock");
    CHECK(reset_and_say(stock, "aborted", true) == "aborted -- card at stock");
    CHECK(reset_and_say(refused, "aborted", false) == "aborted -- reset to stock FAILED, run `gao --reset`");
    CHECK(reset_and_say(refused, "aborted", true) == "aborted -- reset to stock FAILED, the GPU could not be reached");
    CHECK(reset_and_say(none, "aborted", false) == "aborted -- reset to stock FAILED, run `gao --reset`");
    CHECK(gao::app::stock_end(false, true) == std::string(gao::app::kGpuUnreachableEnd));
}

TEST_CASE("All in one: the card lost in the fan step, and the reset to stock failed after it") {
    gao::GpuControl refused;
    refused.reset_to_stock = [] { return false; };
    AllInOneOutcome all;
    all.ran = true;
    all.error = gao::app::reset_and_say(refused, "the tune could not be put back after a driver reset in the final test", true);
    CHECK(gao::app::gpu_unreachable(all));   // the window's words come from this (ui_results.cpp)
    const auto lines = gao::app::result_lines(all);
    REQUIRE(lines.size() == 3);
    CHECK(lines[0] == "RESULT: not applied -- the tune could not be put back after a driver reset in the final test -- reset to stock "
                      "FAILED, the GPU could not be reached");
    CHECK(lines[1] == gao::app::kGpuUnreachableLines[0]);
    CHECK(lines[2] == gao::app::kGpuUnreachableLines[1]);
    CHECK_FALSE(has_line(lines, "run `gao --reset`"));
    CHECK_FALSE(has_line(lines, "card at stock"));
}

TEST_CASE("All in one: the card lost in the fan step and back again keeps its words") {
    // The final test reset the driver, and the tune went back on: the run ends with its result.
    AllInOneOutcome back;
    back.ran = true;
    back.ok = true;
    back.profile.power_pct = 100;
    back.fan_note = "the final test ended DEVICE LOST; the tuned fan curve is not kept";
    back.stock = measured(5786, 199);
    back.now = measured(5970, 171);
    CHECK_FALSE(gao::app::gpu_unreachable(back));
    const auto lines = gao::app::result_lines(back);
    CHECK(lines.front().starts_with("RESULT: power 100 %"));
    CHECK(has_line(lines, "  fans: the final test ended DEVICE LOST; the tuned fan curve is not kept"));
    CHECK_FALSE(has_line(lines, "FAILED"));

    // A reset in the fan step, then a stop: the reset to stock worked.
    gao::GpuControl stock;
    stock.reset_to_stock = [] { return true; };
    AllInOneOutcome stopped;
    stopped.ran = true;
    stopped.error = gao::app::reset_and_say(stock, "aborted", true);
    CHECK_FALSE(gao::app::gpu_unreachable(stopped));
    CHECK(gao::app::result_lines(stopped) == std::vector<std::string>{"RESULT: not applied -- aborted -- card at stock"});
}

TEST_CASE("All in one: a reset to stock the card refused in the fan step, with no driver reset, keeps `gao --reset`") {
    gao::GpuControl refused;
    refused.reset_to_stock = [] { return false; };
    AllInOneOutcome all;
    all.ran = true;
    all.error = gao::app::reset_and_say(refused, "access violation while the fans were tuned", false);
    CHECK_FALSE(gao::app::gpu_unreachable(all));
    CHECK(gao::app::result_lines(all) ==
          std::vector<std::string>{"RESULT: not applied -- access violation while the fans were tuned -- reset to stock FAILED, run `gao --reset`"});
}

TEST_CASE("a retest that lost the card to a driver reset says so, and a failed write without one keeps `gao --reset`") {
    gao::app::RetestOutcome lost;
    lost.ran = true;
    lost.driver = lost.driver_was = "617.14";
    lost.result.test = measured(5742, 190);
    lost.result.test.verdict = gao::Verdict::DeviceLost;
    lost.driver_resets = 1;
    lost.error = "the tune did not hold on driver 617.14 (DEVICE LOST); optimize again" + gao::app::stock_end(false, true);
    CHECK(gao::app::gpu_unreachable(lost));
    auto lines = gao::app::result_lines(lost);
    REQUIRE(lines.size() == 4);   // the test, RESULT, the two lines of advice
    CHECK(lines[1] == "RESULT: not applied -- the tune did not hold on driver 617.14 (DEVICE LOST); optimize again -- reset to stock "
                      "FAILED, the GPU could not be reached");
    CHECK(lines[2] == gao::app::kGpuUnreachableLines[0]);
    CHECK(lines[3] == gao::app::kGpuUnreachableLines[1]);

    gao::app::RetestOutcome refused = lost;
    refused.result.test.verdict = gao::Verdict::WrongResult;
    refused.driver_resets = 0;
    refused.error = "the tune did not hold on driver 617.14 (WRONG RESULT); optimize again" + gao::app::stock_end(false, false);
    CHECK_FALSE(gao::app::gpu_unreachable(refused));
    lines = gao::app::result_lines(refused);
    REQUIRE(lines.size() == 2);
    CHECK(lines[1].ends_with(" -- reset to stock FAILED, run `gao --reset`"));

    gao::app::RetestOutcome back = lost;   // a driver reset, and stock written after it
    back.error = "the tune did not hold on driver 617.14 (DEVICE LOST); optimize again" + gao::app::stock_end(true, true);
    CHECK_FALSE(gao::app::gpu_unreachable(back));
    CHECK(gao::app::result_lines(back).back().ends_with(" -- card at stock"));

    gao::app::RetestOutcome stopped = lost;   // stopped: the GUI shows it as a stop, with the same advice
    stopped.error = "aborted" + gao::app::stock_end(false, true);
    CHECK(gao::app::gpu_unreachable(stopped));
}
