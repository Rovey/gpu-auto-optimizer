#include "app/gui/ui_widgets.hpp"
#include <cctype>
#include <cstdio>
#include <optional>

namespace gao::gui {

namespace {

// A before/after table; `rows` fills it through `row(name, before, after)`.
// The two runs it compares differ in length, and it says so: a card is not
// heated through after half a minute, so the temperature and the fan speed
// of the short run read lower than they would on a warm card.
// on_curve: both sides ran with the fans on the app's curve and were judged
// on the averages of their counted part (app::UndervoltOutcome::before); the
// headers and the note say so.
template <typename Rows>
void comparison(const StabilityResult& before, const StabilityResult& after, Rows rows, bool on_curve = false) {
    if (!ImGui::BeginTable("cmp", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_BordersOuter |
                                         ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_PadOuterX))
        return;
    ImGui::TableSetupColumn("");
    ImGui::TableSetupColumn(on_curve ? "Before (stock, fans on the app's curve)" : ("Before (stock, " + duration_text(before.seconds) + ")").c_str());
    ImGui::TableSetupColumn(on_curve ? "After (fans on the app's curve)" : ("After (" + duration_text(after.seconds) + ")").c_str());
    ImGui::TableHeadersRow();
    rows([](const char* name, const std::string& a, const std::string& b) {
        ImGui::TableNextRow(ImGuiTableRowFlags_None, em() * 1.6f);
        ImGui::TableNextColumn(); dim(name);
        ImGui::TableNextColumn(); ImGui::TextUnformatted(a.c_str());
        ImGui::TableNextColumn(); ImGui::TextUnformatted(b.c_str());
    });
    ImGui::EndTable();
    if (on_curve)
        wrapped(kDim, "Both ran five minutes with the fans on the app's curve. The averages are of the last " +
                          std::to_string(static_cast<int>(after.counted.seconds + 0.5)) + " s" +
                          " of each, when the card was warm: the result was judged on them. The peak temperature and the fan speed "
                          "at the end are of the whole run.");
    else if (before.verdict == Verdict::TooHot)
        wrapped(kDim, "The stock run was stopped at " + reading(before.peak_temp_c, " \xC2\xB0""C") + " after " + duration_text(before.seconds) +
                          ": with its fans at " + reading(before.end_fan_pct, " %") +
                          " the card gets that hot under full load.");
    else if (after.seconds > 3 * before.seconds)
        wrapped(kDim, "The stock run lasted " + duration_text(before.seconds) +
                          ", too short to heat the card through: its temperature and fan speed read lower than they would after " +
                          duration_text(after.seconds) + ". Score, clock and power compare directly.");
}

constexpr const char* kStockFailed =
    "Setting the card back to stock FAILED. Click Revert to stock on the Dashboard; if that fails too, restart the PC.";
// app::gpu_unreachable: the reset failed after a driver reset.
constexpr const char* kGpuUnreachable =
    "The graphics card could not be reached after a driver reset. Its settings could not be set back to stock or confirmed, "
    "so it may still run changed clocks, power limit or fan speed. Restart Windows: Revert to stock will not help while the "
    "driver does not answer. Start no other run until the card answers again.";

std::string sentence(std::string text) {
    if (!text.empty()) text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    return text;
}

// An undervolt the comparison with stock did not keep. The run did its work,
// so this is no error: no red, and no request for a problem report.
void not_kept(const app::UndervoltOutcome& o, bool put_back) {
    heading("Not kept");
    wrapped(kWarn, sentence(for_window(o.result.reason)) + ".");
    wrapped(kDim, "A result is kept only when it is about as fast as stock and uses less power, runs cooler or is quieter.");
    if (app::gpu_unreachable(o)) wrapped(kBad, kGpuUnreachable);
    else if (!put_back) wrapped(o.result.stock_restored ? kText : kBad, o.result.stock_restored ? "The card is back at stock." : kStockFailed);
    wrapped(kText, "Nothing was saved.");
}

// A run that ended without a result. A stop the user chose (Abort, or not
// starting next to other programs) is said calmly; anything else in red, with
// the engine's reason and where its log is. A refusal (app::is_refusal) says
// so with its reason alone. at_stock: empty when the card was not touched;
// false when setting it back failed. unreachable: that failure followed a
// driver reset (app::gpu_unreachable); in hardware check 115 a restart of Windows mended it.
void no_result(bool ran, const std::string& reason, std::optional<bool> at_stock, bool put_back, bool unreachable = false) {
    if (stopped_by_user(reason)) {
        heading("Stopped");
        if (!ran && !reason.starts_with("aborted")) wrapped(kText, "You did not start the run: nothing on the card was changed.");
        else if (unreachable) wrapped(kBad, std::string("You stopped the run. ") + kGpuUnreachable);
        else if (put_back) wrapped(kText, "You stopped the run.");
        else if (at_stock.value_or(true))
            wrapped(kText, ran ? "You stopped the run. The card is back at stock." : "You stopped the run before it searched for anything.");
        else wrapped(kBad, std::string("You stopped the run. ") + kStockFailed);
        if (!ran && !reason.starts_with("aborted")) wrapped(kDim, "The programs were: " + reason.substr(reason.find(':') + 2) + ".");
        return;
    }
    heading(ran ? "Not applied" : "Not started");
    const auto [text, link] = split_link(sentence(for_window(reason)));
    wrapped(kBad, text);
    if (!link.empty()) wrapped(kBad, link);
    if (!ran && app::is_refusal(reason)) return;
    if (unreachable) wrapped(kBad, kGpuUnreachable);
    else if (ran && !put_back) wrapped(kText, at_stock.value_or(true) ? "The card is back at stock." : kStockFailed);
    wrapped(kDim, "Nothing was saved. If this looks wrong, send run.log from %ProgramData%\\GpuAutoOptimizer with a problem report.");
}

// What a finished run found. True when a result is applied.
bool optimize_result(const app::OptimizeOutcome& o, bool put_back) {
    if (!o.ran) {
        no_result(false, o.error, std::nullopt, put_back);
        return false;
    }
    if (!o.result.ok) {
        no_result(true, o.result.reason, o.result.stock_restored, put_back, app::gpu_unreachable(o));
        return false;
    }
    const OptimizeResult& r = o.result;
    heading(done_heading(o.stock, r.soak).c_str());
    char line[200];
    std::snprintf(line, sizeof(line), "Applied: power %d %%, core +%d MHz, memory +%d MHz", r.power_pct, r.core_mhz, r.mem_mhz);
    wrapped(kGood, line);
    std::snprintf(line, sizeof(line),
                  "Highest stable: core +%d MHz, memory +%d MHz. Applied a little below that, as a safety margin.",
                  r.core_confirmed, r.mem_confirmed);
    wrapped(kDim, line);
    ImGui::Spacing();
    const StabilityResult& before = o.stock;   // five minutes, like the soak
    comparison(before, r.soak, [&](auto row) {
        row("Speed (stress test)", score_text(before.score), against(before.score, r.soak.score, "it/s"));
        row("Core clock", reading(before.avg_core_mhz, " MHz"), reading(r.soak.avg_core_mhz, " MHz"));
        row("Memory clock", reading(before.avg_mem_mhz, " MHz"), reading(r.soak.avg_mem_mhz, " MHz"));
        row("Peak temperature", reading(before.peak_temp_c, " \xC2\xB0""C"), reading(r.soak.peak_temp_c, " \xC2\xB0""C"));
        row("Fan speed at the end", reading(before.end_fan_pct, " %"), reading(r.soak.end_fan_pct, " %"));
        row("Power", reading(before.avg_power_w, " W"),
            before.avg_power_w > 0 && r.soak.avg_power_w >= 0 ? against(before.avg_power_w, r.soak.avg_power_w, "W")
                                                              : reading(r.soak.avg_power_w, " W"));
    });
    return true;
}

bool undervolt_result(const app::UndervoltOutcome& o, bool put_back) {
    if (!o.ran) {
        no_result(false, o.error, std::nullopt, put_back);
        return false;
    }
    if (!o.result.ok) {
        if (o.not_kept) not_kept(o, put_back);
        else no_result(true, o.result.reason, o.result.stock_restored, put_back, app::gpu_unreachable(o));
        return false;
    }
    const UndervoltResult& r = o.result;
    const bool judged = o.before && o.after;   // against stock, on the same fan curve, over the counted part
    const StabilityResult& before = judged ? *o.before : r.baseline;
    const StabilityResult& after = judged ? *o.after : r.after;
    heading((judged ? done_heading(before.counted.score, after.counted.score, before.counted.avg_power_w, after.counted.avg_power_w)
                    : done_heading(before, after))
                .c_str());
    char line[200];
    std::snprintf(line, sizeof(line), "Applied: %d MHz at %d mV instead of %d mV", r.freq_khz / 1000, r.applied_uv / 1000,
                  r.stock_uv / 1000);
    wrapped(kGood, line);
    std::snprintf(line, sizeof(line),
                  "Lowest stable voltage: %d mV, confirmed at %d mV. Applied a little above that, as a safety margin.",
                  r.edge_uv / 1000, r.confirmed_uv / 1000);
    wrapped(kDim, line);
    ImGui::Spacing();
    if (judged) {
        const StabilityResult::Counted &b = before.counted, &a = after.counted;
        comparison(before, after, [&](auto row) {
            row("Speed (stress test), average", score_text(b.score), against(b.score, a.score, "it/s"));
            row("Core clock, average", reading(b.avg_core_mhz, " MHz"), reading(a.avg_core_mhz, " MHz"));
            row("Voltage for that clock", std::to_string(r.stock_uv / 1000) + " mV", std::to_string(r.applied_uv / 1000) + " mV");
            row("Power, average", reading(b.avg_power_w, " W"),
                b.avg_power_w > 0 && a.avg_power_w >= 0 ? against(b.avg_power_w, a.avg_power_w, "W") : reading(a.avg_power_w, " W"));
            row("Temperature, average", reading(b.avg_temp_c, " \xC2\xB0""C"), reading(a.avg_temp_c, " \xC2\xB0""C"));
            row("Fan speed, average", reading(b.avg_fan_pct, " %"), reading(a.avg_fan_pct, " %"));
            row("Peak temperature, whole run", reading(before.peak_temp_c, " \xC2\xB0""C"), reading(after.peak_temp_c, " \xC2\xB0""C"));
            row("Fan speed at the end", reading(before.end_fan_pct, " %"), reading(after.end_fan_pct, " %"));
        }, o.fans_on_curve);   // not "on the app's curve" when another program had the fans (F-T4-3)
        if (!o.fans_on_curve)
            wrapped(kDim, "The fans were not on the app's curve throughout: another program or the NVIDIA driver had them. The "
                          "averages are of the last " + std::to_string(static_cast<int>(after.counted.seconds + 0.5)) +
                              " s of each run, when the card was warm: the result was judged on them.");
        return true;
    }
    comparison(before, after, [&](auto row) {
        row("Speed (stress test)", score_text(before.score), against(before.score, after.score, "it/s"));
        row("Core clock", reading(before.avg_core_mhz, " MHz"), reading(after.avg_core_mhz, " MHz"));
        row("Voltage for that clock", std::to_string(r.stock_uv / 1000) + " mV", std::to_string(r.applied_uv / 1000) + " mV");
        row("Peak temperature", reading(before.peak_temp_c, " \xC2\xB0""C"), reading(after.peak_temp_c, " \xC2\xB0""C"));
        row("Fan speed at the end", reading(before.end_fan_pct, " %"), reading(after.end_fan_pct, " %"));
        row("Power", reading(before.avg_power_w, " W"),
            before.avg_power_w > 0 && after.avg_power_w >= 0 ? against(before.avg_power_w, after.avg_power_w, "W")
                                                             : reading(after.avg_power_w, " W"));
    });
    return true;
}

// The all-in-one run: what the card runs now, next to what it ran at stock.
bool all_in_one_result(const app::AllInOneOutcome& o, bool put_back) {
    if (!o.ok) {
        // Its reason ends in "-- card at stock" or "-- reset to stock FAILED, ...".
        no_result(o.ran, o.error, o.ran ? std::optional<bool>(o.error.find("FAILED") == std::string::npos) : std::nullopt, put_back,
                  app::gpu_unreachable(o));
        return false;
    }
    const Profile& p = o.profile;
    heading(done_heading(o.stock, o.now).c_str());
    wrapped(kGood, "Applied: core " + offset(p.core_mhz) + ", memory " + offset(p.mem_mhz) + ", power limit " + std::to_string(p.power_pct) +
                       " %" + (p.undervolt ? ", " + undervolt_text(*p.undervolt) : std::string()));
    if (o.fan.ok)
        wrapped(kGood, "Fans: " + std::to_string(o.fan.hold_pct) + " % keeps the card at " + std::to_string(o.fan.hold_temp_c) +
                           " \xC2\xB0""C under full load; the fan curve goes through that point.");
    if (!o.undervolt_note.empty()) wrapped(kWarn, "No undervolt on top of the overclock: " + o.undervolt_note + ".");
    if (!o.fan_note.empty()) wrapped(kWarn, "Fans: " + o.fan_note + ".");
    if (!o.disturbed.empty()) wrapped(kWarn, "The numbers below are not clean: " + o.disturbed + ".");
    ImGui::Spacing();
    comparison(o.stock, o.now, [&](auto row) {
        row("Speed (stress test)", score_text(o.stock.score), against(o.stock.score, o.now.score, "it/s"));
        row("Core clock", reading(o.stock.avg_core_mhz, " MHz"), reading(o.now.avg_core_mhz, " MHz"));
        row("Memory clock", reading(o.stock.avg_mem_mhz, " MHz"), reading(o.now.avg_mem_mhz, " MHz"));
        row("Peak temperature", reading(o.stock.peak_temp_c, " \xC2\xB0""C"), reading(o.now.peak_temp_c, " \xC2\xB0""C"));
        row("Fan speed at the end", reading(o.stock.end_fan_pct, " %"), reading(o.now.end_fan_pct, " %"));
        row("Power", reading(o.stock.avg_power_w, " W"),
            o.stock.avg_power_w > 0 && o.now.avg_power_w >= 0 ? against(o.stock.avg_power_w, o.now.avg_power_w, "W")
                                                              : reading(o.now.avg_power_w, " W"));
    });
    return true;
}

// The saved tune after its five minutes on a new driver. True: it is applied.
bool retest_result(const app::RetestOutcome& o, bool put_back) {
    if (!o.ok) {
        if (stopped_by_user(o.error)) {
            heading("Stopped");
            // "aborted -- reset to stock FAILED, ..." (common_retest.cpp) must not read as a calm stop,
            // unless the tune from before the test was put back after all (worker.cpp).
            if (app::gpu_unreachable(o)) wrapped(kBad, std::string("You stopped the test. ") + kGpuUnreachable);
            else if (!put_back && o.error.find("FAILED") != std::string::npos)
                wrapped(kBad, std::string("You stopped the test. ") + kStockFailed);
            else wrapped(kText, "You stopped the test.");
            // After a step down the step under test is on the card and saved, not the tune from before the test.
            if (o.reapplied)
                wrapped(kText, "The saved tune is now " + step_text(o.final_step) + ", the step under test, and it is on the card. " +
                                   "It is not tested on its own: the step above it failed.");
            return false;
        }
        heading("Not applied");
        wrapped(kBad, for_window(o.error));
        if (app::gpu_unreachable(o)) wrapped(kBad, kGpuUnreachable);
        if (o.result.test.seconds > 0)
            wrapped(kText, "The saved tune is kept as it is and stays off on this driver. Optimize again to find one that holds.");
        return false;
    }
    heading("The tune holds");
    wrapped(kGood, "Five minutes of full load on driver " + o.driver + " (it was tested on " + o.driver_was +
                       "): stable. It is applied again: core " + offset(o.profile.core_mhz) + ", memory " + offset(o.profile.mem_mhz) +
                       ", power limit " + std::to_string(o.profile.power_pct) + " %" +
                       (o.profile.undervolt ? ", " + undervolt_text(*o.profile.undervolt) : std::string()));
    const StabilityResult& t = o.result.test;
    wrapped(kDim, "Speed " + score_text(t.score) + ", core " + reading(t.avg_core_mhz, " MHz") + ", memory " +
                      reading(t.avg_mem_mhz, " MHz") + ", peak " + reading(t.peak_temp_c, " \xC2\xB0""C") + ", fans " +
                      reading(t.end_fan_pct, " %") + " at the end, " + reading(t.avg_power_w, " W") + ".");
    return true;
}

// After a driver reset the run recovers, but Windows and the other programs
// may not: on an RTX 5070 the desktop stayed black but for this window
// (hardware check 99). "Nothing left to do" would not be true then.
std::string reset_note(int resets) {
    return "The graphics driver was reset during this run" +
           (resets > 1 ? " (" + std::to_string(resets) + " times)" : std::string()) +
           ". The run recovered, but Windows and other programs may not have: if windows stay black or do not respond, "
           "sign out and back in, or restart the computer.";
}

}

void results(UiState& s, const OptimizeWorker::Snapshot& run, const UiActions& act) {
    if (!run.ended()) {
        s.screen = Screen::Choose;
        return;
    }
    begin_card("results");
    const bool applied = run.retest       ? retest_result(*run.retest, run.put_back)
                         : run.all_in_one ? all_in_one_result(*run.all_in_one, run.put_back)
                         : run.undervolt  ? undervolt_result(*run.undervolt, run.put_back)
                                          : optimize_result(*run.outcome, run.put_back);
    // Stopped, and the saved tune that was on the card before the run is on it again (worker.cpp).
    if (!applied && run.put_back && run.put_back_as_before) wrapped(kText, "Your saved tune is on the card again, as it was before the run.");
    const int resets = run.all_in_one ? app::driver_resets(*run.all_in_one)
                       : run.undervolt ? app::driver_resets(*run.undervolt)
                       : run.outcome   ? app::driver_resets(*run.outcome)
                                       : 0;
    if (!applied && resets > 0) wrapped(kWarn, reset_note(resets));
    if (applied) {
        const bool saved = run.retest ? true : run.all_in_one ? run.all_in_one->ok : run.undervolt ? run.undervolt->saved : run.outcome->saved;
        ImGui::Spacing();
        if (saved && s.boot_on)
            wrapped(kText, resets > 0 ? "Saved, and applied at every logon from now on."
                                      : "Saved, and applied at every logon from now on. There is nothing left to do.");
        else if (saved) wrapped(kText, "Saved. It stays applied until reboot; turn on apply at logon to keep it.");
        else wrapped(kWarn, "Not saved: " + (run.undervolt ? run.undervolt->save_note : run.outcome ? run.outcome->save_note : std::string()));
        if (run.outcome && !run.outcome->busy_note.empty())
            wrapped(kWarn, run.outcome->busy_note + ". The numbers of this run and the ones at stock were not measured on the same card, "
                           "so the comparison can be off by several percent.");
        if (resets > 0) wrapped(kWarn, reset_note(resets));
        // What finishes the task first; Revert, which undoes the run, last
        // and apart at the right.
        ImGui::Spacing();
        if (saved && !s.boot_on && primary_button("Apply at every logon")) act.set_boot(true);
        if (saved && !s.boot_on) ImGui::SameLine();
        if (ImGui::Button("Done")) {
            s.screen = Screen::Choose;
            s.page = Page::Dashboard;
        }
        const std::string revert = with_icon(kIconUndo, "Revert to stock");
        align_right(button_width(revert));
        if (ImGui::Button(revert.c_str())) act.revert_to_stock();
    } else if (ImGui::Button(with_icon(kIconBack, "Back").c_str())) {
        s.screen = Screen::Choose;
    }
    end_card();
    if (applied) curve_card(s, "As the run left it. Higher is faster at that voltage.", false);
}

}
