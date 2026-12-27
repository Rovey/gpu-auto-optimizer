#pragma once
#include "app/gui/worker.hpp"
#include "core/fan_curve.hpp"
#include "core/config.hpp"
#include "core/step_down.hpp"
#include "core/types.hpp"
#include "core/vf_curve.hpp"
#include <algorithm>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gao::gui {

enum class Page { Dashboard, Optimize, Fan, About };
enum class Screen { Choose, Run, Results };   // the Optimize page's state

// Something the app did or was told this session, shown in the log with the
// boot.log lines.
struct Note {
    std::string time;   // "YYYY-MM-DD HH:MM", as in boot.log
    std::string text;
    bool warn = false;
};

// Everything the window shows, refreshed by the main loop about once a second.
struct UiState {
    Page page = Page::Dashboard;
    Screen screen = Screen::Choose;
    Preset preset = Preset::AllInOne;   // what the one button does when nothing else is picked
    bool elevated = false;

    std::string gpu_name;
    std::string driver;
    Telemetry telemetry;
    std::deque<float> temp_history;    // last minute, one sample per second
    std::deque<float> power_history;

    std::optional<Profile> profile;
    bool profile_driver_ok = false;
    bool profile_gpu_ok = false;
    std::optional<AppliedState> applied;
    // The voltage/frequency curve seen from the saved undervolt. Empty: no
    // undervolt is saved, or the curve could not be read.
    std::optional<CurveState> curve;
    // The card's clock grid, for the -5 % / +5 % previews: read from the curve
    // with the saved undervolt's, kDefaultGridKhz when it could not be read.
    int grid_khz = kDefaultGridKhz;
    bool boot_on = false;
    int strikes = 0;
    std::vector<std::string> boot_log;   // the last lines of boot.log, oldest first
    std::vector<Note> notes;             // this session, oldest first

    bool fan_available = false;           // elevated and the card has fan control
    bool fan_control = false;
    std::optional<FanCurve> fan_curve;    // the active curve
    std::optional<FanCurve> fan_tested;   // what the tune was tested with
    int fan_min_pct = 0;
    int fan_max_temp_c = 75;      // the limit the fans run at 100 % from: the profile's, or this card's when it is higher
    int fan_limit_raised_c = 0;   // by how much it is above the profile's own; the presets move up with it
    FanState fan_state;
    // While a run from this window is under way the curve driver above is
    // released and the run has the fans: what the card reports then (a
    // speed set by hand or not; empty when it could not be read), and
    // whether the run is measuring the fans right now.
    bool run_active = false;
    bool run_tunes_fans = false;
    bool run_fans_other = false;   // the run says another program holds the fans (run_fans)
    std::optional<bool> fan_manual;
    std::optional<FanPreset> optimize_fan;   // fan curve for the next run; empty: the profile's own
    // The voltage/frequency curve during a run from this window, read back
    // once a second: as the run last left it, and as it last read at stock.
    // Both stay after the run, for its result screen. Empty: no run yet, or
    // the card does not offer the curve.
    std::vector<VfPoint> run_curve;
    std::vector<VfPoint> run_stock;

    std::string update_version;   // a newer release that can be installed ("0.3.2"); empty: none known
    bool update_busy = false;     // it is being downloaded and installed
    std::string update_error;     // why the last attempt failed
    bool update_check = true;     // look for a new release when the app starts
    // One click is to be all of it: a run that ends saved also switches
    // apply-at-logon on, unless this is unticked on the Optimize page.
    bool keep_at_logon = true;
    bool aborting = false;   // Abort was clicked; the run is putting the card back
    unsigned seen_run = 0;   // the last run the Optimize page followed (OptimizeWorker::Snapshot::run_id)
};

// The Optimize page's screen for this frame. A run that started since the
// page last looked is followed, also one that ended before any frame saw it
// running: a refusal (another tuning tool open, more than one NVIDIA GPU)
// ends at once, and then shows as "Not started" with its reason instead of
// leaving the page where it was. The run screen moves on to the results
// when the run has ended. An Abort clicked in an earlier run is forgotten
// here: the run screen is never drawn once a run has ended, so it cannot.
inline Screen follow_run(UiState& s, const OptimizeWorker::Snapshot& run) {
    if (run.run_id != s.seen_run) {
        s.seen_run = run.run_id;
        s.screen = Screen::Run;
        s.aborting = false;
    }
    if (run.running) s.screen = Screen::Run;
    else if (s.screen == Screen::Run && run.ended()) s.screen = Screen::Results;
    return s.screen;
}

// A reason with a link in it, as {the text without the link, the link}: the
// window gives the link a line of its own, because wrapping breaks it at its
// dots. The link runs from "https://" to the next space. Without one the
// link is empty.
inline std::pair<std::string, std::string> split_link(const std::string& text) {
    const size_t from = text.find("https://");
    if (from == std::string::npos) return {text, {}};
    const size_t to = std::min(text.find(' ', from), text.size());
    std::string rest = text.substr(0, from) + (to < text.size() ? text.substr(to + 1) : std::string());
    while (!rest.empty() && rest.back() == ' ') rest.pop_back();
    return {rest, text.substr(from, to - from)};
}

// After a restart for a new driver whose version the saved tune was tested on
// (called only then): a driver install leaves the card at stock, so the tune
// goes back on as at logon, when the app can write to the card, the tune is
// this card's, it is not on the card already, and the user wants it kept
// applied (Apply at logon on, or the copy before kept it applied).
inline bool put_back_after_driver_restart(bool elevated, bool has_profile, bool gpu_ok, bool wanted, bool on_card) {
    return elevated && has_profile && gpu_ok && wanted && !on_card;
}

// ------------------------------------------------- -5 % / +5 % (tune steps)

// The Dashboard's step buttons and the tray's step items: as Apply saved
// tune, only elevated, with a saved tune for this driver and card, and not
// while a run or a test is under way.
inline bool step_usable(const UiState& s) {
    return s.elevated && s.profile && s.profile_gpu_ok && s.profile_driver_ok && !s.run_active;
}

// "-10 % (step 2)", or "the tune the run found" at step 0.
inline std::string step_name(int step) { return step == 0 ? std::string("the tune the run found") : step_text(step); }

// The -5 % button's tooltip: where it goes and the tune that sets, or why not.
inline std::string step_down_tip(const Profile& p, int grid_khz) {
    const int n = current_step(p);
    if (n >= kMaxStep) return "Lower than this: optimize again";
    if (!can_step_down(p, grid_khz)) return "This tune cannot be lowered further in 5 % steps; optimize again";
    return "\xE2\x88\x92" "5 %: to " + step_text(n + 1) + " (" + app::profile_text(at_step(p, n + 1, grid_khz)) + ")";
}

// The +5 % button's tooltip, likewise.
inline std::string step_up_tip(const Profile& p, int grid_khz) {
    const int n = current_step(p);
    if (n == 0) return "This is the tune the run found";
    if (!can_step_up(p)) return "+5 %: " + step_name(n - 1) + " failed a test";
    return "+5 %: back to " + step_name(n - 1) + " (" + app::profile_text(at_step(p, n - 1, grid_khz)) + ")";
}

// The tray menu's items: "Lower tune 5 % (to -10 %)", "Raise tune 5 % (back to -5 %)".
inline std::string step_down_item(const Profile& p, int grid_khz) {
    if (!can_step_down(p, grid_khz)) return "Lower tune 5 %";
    return "Lower tune 5 % (to -" + std::to_string((current_step(p) + 1) * kStepPct) + " %)";
}
inline std::string step_up_item(const Profile& p) {
    const int n = current_step(p);
    if (n == 0 || !can_step_up(p)) return "Raise tune 5 %";
    if (n == 1) return "Raise tune 5 % (back to the tune the run found)";
    return "Raise tune 5 % (back to -" + std::to_string((n - 1) * kStepPct) + " %)";
}

// "Test this step (5 min)": a step that was not tested on its own and has not
// failed a test, while the driver and card are the ones it was saved on.
inline bool test_step_shown(const UiState& s) {
    return s.elevated && s.profile && s.profile->step_down && s.profile->step_down->step > 0 && !s.profile->step_down->tested &&
           !failed_its_test(*s.profile) && s.profile_gpu_ok && s.profile_driver_ok;
}

// The saved tune's step for the Dashboard: "-10 % (step 2), tested"; "" at step 0.
inline std::string step_status(const Profile& p) {
    if (!p.step_down || p.step_down->step == 0) return {};
    return step_text(p.step_down->step) + (failed_its_test(p)    ? ", failed a test"
                                           : p.step_down->tested ? ", tested"
                                                                 : ", not tested on its own; from a tested tune");
}

struct UiActions {
    std::function<void(Preset)> optimize;
    std::function<void()> abort;
    std::function<void(BusyAnswer)> answer_busy;          // to the run's question about other programs on the card
    // With a profile: the elevated copy opens on the Optimize page with it
    // selected, so the choice made here is not lost.
    std::function<void(std::optional<Preset>)> restart_elevated;
    std::function<void()> apply_profile;
    std::function<void()> retest;                         // the saved tune, five minutes, on the driver that is installed now
    std::function<void(int)> step;                        // -1: lower the saved tune 5 %, +1: raise it 5 %
    std::function<void()> revert_to_stock;
    std::function<void(bool)> set_boot;
    std::function<void()> detect_gpu;
    std::function<void(const FanCurve&)> set_fan_curve;   // saves it as the active curve
    std::function<void(bool)> set_fan_control;
    std::function<void()> reset_fan_curve;                // back to the tested/default curve
    std::function<void()> install_update;                 // download the new release, replace the app, restart
    std::function<void(bool)> set_update_check;
};

// Fonts (Segoe UI with Segoe Fluent Icons merged in) and the colour scheme.
// Call load_fonts() once before the first frame, apply_style() on every DPI change.
void load_fonts(const std::string& fonts_dir);
void apply_style(float dpi_scale);

void push_history(std::deque<float>& h, float v);
void draw_ui(UiState& s, const OptimizeWorker::Snapshot& run, const UiActions& act);

}
