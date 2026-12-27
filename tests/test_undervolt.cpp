#include "core/undervolt.hpp"
#include "core/vf_curve.hpp"
#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace gao;

namespace {

// A card for the undervolt search: a curve shaped like the reference RTX
// 4070's (15 MHz grid, about 6 mV per point), a load that the power limit
// holds at 2760 MHz at stock, and an edge: a point raised by more than
// edge_khz above its built-in frequency computes wrong values.
struct UvCard {
    std::vector<int> volt_uv, base_khz, raw;
    int stock_load_khz = 2760000;
    int edge_khz = 210000;        // 3 s probes fail above this raise
    int long_edge_khz = 210000;   // probes of 30 s and longer fail above this one
    int lost_above_khz = -1;      // >= 0: a probe above this raise loses the device instead
    int long_lost_above_khz = -1; // the same for probes of 30 s and longer; -1: as the short ones
    int losses_left = 1;
    bool dead = false;            // after a driver reset, until recover()
    int slow_khz = 0;             // > 0: the card accepts the curve but runs this far below the frequency
    bool write_ok = true;
    int write_fails_above_khz = -1;   // >= 0: a curve write that raises a point by more than this fails
    bool baseline_ok = true;
    int stock_temp_c = 65;        // under load at stock, with the fans on the run's curve
    // The load has not run yet: it still sizes its batches and the card clocks
    // up from idle, so a short probe that starts here averages a clock far
    // below what the card runs (hardware check 92: 2323 MHz for 2790). Any
    // probe ends it; a long one hides it in its average.
    bool cold_load = true;
    std::vector<int> probe_limits;   // the temperature limit each probe was given
    int abort_at_probe = -1;
    bool aborted_now = false;
    bool with_recover = true;
    bool recover_fails = false;   // the driver does not come back: the card stays out of reach
    std::string stock_failure;    // not empty: what the control says about a reset to stock that failed
    bool with_prepare = false;    // the run offers UndervoltIo::prepare_load
    int prepares = 0;
    int blind_health_probes = 0;  // this many 5 s probes end NO TELEMETRY, the card computing normally
    std::vector<std::string> journal_at_first_recover;   // the file as it was when recover() was first called

    int probes = 0, recovers = 0, resets_to_stock = 0, rests = 0;
    std::vector<double> probe_seconds;
    std::vector<int> probe_raise_mhz;   // the raise each probe ran at (0 at stock)
    std::vector<std::string> journal, log;
    std::vector<std::string> measuring;   // what the search said it was measuring, with the length: "what|seconds"

    UvCard() {
        for (int i = 0; i < 127; ++i) {
            volt_uv.push_back(450000 + i * 6250);
            base_khz.push_back(std::min(2925000, (390000 + i * 22500) / 15000 * 15000));
            raw.push_back(0);
        }
    }
    int core = 0, mem = 0, power = 100;   // the overclock, as the offset and power setters left it
    UndervoltBase base;                   // what go() hands the search
    int freq(std::size_t i) const { return base_khz[i] + raw[i]; }
    bool at_stock() const { return std::all_of(raw.begin(), raw.end(), [](int v) { return v == 0; }); }
    // No shape on the curve: stock, or a core offset alone (the same on every point).
    bool level() const { return std::all_of(raw.begin(), raw.end(), [this](int v) { return v == raw.front(); }); }
    // Where the card runs under load: at stock the power limit decides; with
    // a curve it takes the lowest voltage that gives the most frequency.
    std::size_t operating_point() const {
        if (level()) {   // the same point as at stock: a core offset moves the clock, not the voltage
            for (std::size_t i = 0; i < base_khz.size(); ++i)
                if (base_khz[i] >= stock_load_khz) return i;
            return base_khz.size() - 1;
        }
        int top = 0;
        for (std::size_t i = 0; i < raw.size(); ++i) top = std::max(top, freq(i));
        for (std::size_t i = 0; i < raw.size(); ++i)
            if (freq(i) == top) return i;
        return 0;
    }
    std::size_t stock_point() const {
        for (std::size_t i = 0; i < base_khz.size(); ++i)
            if (base_khz[i] >= stock_load_khz) return i;
        return 0;
    }
    GpuControl gpu() {
        GpuControl g;
        g.read_vf_curve = [this]() -> std::optional<std::vector<VfPoint>> {
            if (dead) return std::nullopt;
            std::vector<VfPoint> out;
            // Every point reads the most that it or any point below it runs (hardware check 72).
            int most = 0;
            for (std::size_t i = 0; i < raw.size(); ++i) {
                most = std::max(most, freq(i));
                out.push_back({static_cast<int>(i), volt_uv[i], most, raw[i]});
            }
            return out;
        };
        g.write_vf_offsets = [this](const std::vector<VfOffset>& offsets) {
            if (dead || !write_ok) return false;
            if (write_fails_above_khz >= 0)
                for (const VfOffset& o : offsets)
                    if (o.raw > write_fails_above_khz) return false;
            for (const VfOffset& o : offsets) raw[static_cast<std::size_t>(o.index)] = o.raw;
            return true;
        };
        g.reset_to_stock = [this] {
            if (dead) return false;
            ++resets_to_stock;
            std::fill(raw.begin(), raw.end(), 0);
            core = mem = 0;
            power = 100;
            return true;
        };
        // One table: a core offset is the same offset on every point.
        g.set_core_offset = [this](int mhz) {
            if (dead) return false;
            core = mhz;
            std::fill(raw.begin(), raw.end(), mhz * 1000);
            return true;
        };
        g.set_mem_offset = [this](int mhz) { if (dead) return false; mem = mhz; return true; };
        g.set_power_limit = [this](int pct) { if (dead) return false; power = pct; return true; };
        if (!stock_failure.empty()) g.stock_failure = [this] { return stock_failure; };
        if (with_recover)
            g.recover = [this] { if (recovers == 0) journal_at_first_recover = journal; ++recovers; if (recover_fails) return false; dead = false; std::fill(raw.begin(), raw.end(), 0); core = mem = 0; power = 100; return true; };
        return g;
    }
    StabilityResult probe(double seconds, int max_temp = 1000) {
        ++probes;
        probe_seconds.push_back(seconds);
        probe_limits.push_back(max_temp);
        StabilityResult s;
        s.seconds = seconds;
        if (probes == abort_at_probe) { aborted_now = true; s.verdict = Verdict::Aborted; return s; }
        if (seconds == 5 && blind_health_probes > 0) { --blind_health_probes; s.score = 5700; s.verdict = Verdict::NoTelemetry; return s; }
        const std::size_t op = operating_point();
        // At stock the power limit holds the clock between two points of the curve.
        const bool cold = cold_load && seconds < 30;
        cold_load = false;
        const int f = (level() ? stock_load_khz + raw.front() : freq(op) - slow_khz) - (cold ? 420000 : 0);
        const int raise = freq(op) - base_khz[op];
        probe_raise_mhz.push_back(raise / 1000);
        const double v = volt_uv[op] / static_cast<double>(volt_uv[stock_point()]);
        s.avg_core_mhz = f / 1000;
        s.score = 5700.0 * f / stock_load_khz;
        s.avg_power_w = static_cast<int>(std::lround(188 * v * v));
        s.peak_temp_c = static_cast<int>(std::lround(40 + (stock_temp_c - 40) * v * v));
        if (!baseline_ok && at_stock()) { s.verdict = Verdict::WrongResult; return s; }
        if (s.peak_temp_c > max_temp) { s.seconds = std::min(seconds, 1.0); s.verdict = Verdict::TooHot; return s; }
        const int lost_above = seconds >= 30 && long_lost_above_khz >= 0 ? long_lost_above_khz : lost_above_khz;
        if (lost_above >= 0 && raise > lost_above && losses_left > 0) {
            --losses_left;
            dead = true;   // the driver reset: the card is at stock and the connections are gone
            std::fill(raw.begin(), raw.end(), 0);
            core = mem = 0;
            power = 100;
            s.verdict = Verdict::DeviceLost;
            return s;
        }
        if (raise > (seconds >= 30 ? long_edge_khz : edge_khz)) s.verdict = Verdict::WrongResult;
        return s;
    }
    UndervoltResult go(std::vector<std::string> earlier_journal = {}) {
        Journal j(earlier_journal, [this](const std::string& line) { journal.push_back(line); return true; });
        UndervoltIo io;
        io.probe = [this](double seconds, int max_temp, double) { return probe(seconds, max_temp); };
        io.aborted = [this] { return aborted_now; };
        io.log = [this](const std::string& m) { log.push_back(m); };
        io.rest = [this](double) { ++rests; return true; };
        if (with_prepare) io.prepare_load = [this] { ++prepares; return true; };
        io.measuring = [this](const std::string& what, double seconds) {
            measuring.push_back(what + "|" + std::to_string(static_cast<int>(seconds)));
        };
        return find_undervolt(gpu(), j, io, 75, 0.7f, base);
    }
    bool logged(const std::string& what) const {
        for (const auto& m : log) if (m.find(what) != std::string::npos) return true;
        return false;
    }
    int count(const std::string& what) const {
        int n = 0;
        for (const auto& l : journal) n += l.find(what) != std::string::npos;
        return n;
    }
    // Raise (MHz) at the point the curve is anchored on now; 0 at stock.
    int applied_raise_mhz() const {
        if (level()) return raw.front() / 1000;
        const std::size_t op = operating_point();
        return (freq(op) - base_khz[op]) / 1000;
    }
};

}

TEST_CASE("the journal remembers an undervolt that froze the machine as a ceiling on the raise") {
    std::vector<std::string> lines;
    Journal j({}, [&](const std::string& l) { lines.push_back(l); return true; });
    const int id = j.begin(std::nullopt, std::nullopt, 150);
    REQUIRE(id > 0);
    CHECK(lines.back().find("\"uv\":150") != std::string::npos);

    Journal frozen(lines, [](const std::string&) { return true; });   // the begin was never completed
    CHECK(frozen.ceilings().uv_mhz == 150);
    CHECK(frozen.ceilings().core_mhz == INT_MAX);
    REQUIRE(frozen.freezes().size() == 1);
    CHECK(frozen.freezes()[0] == "undervolt +150");
    CHECK(frozen.freeze_entries()[0].caps_anything);

    REQUIRE(j.complete(id, "STABLE"));
    Journal finished(lines, [](const std::string&) { return true; });
    CHECK(finished.ceilings().uv_mhz == INT_MAX);
    CHECK(finished.freezes().empty());
}

TEST_CASE("find_undervolt: the lowest voltage that holds the stock load clock, minus the margin") {
    UvCard card;
    const auto r = card.go();
    REQUIRE(r.ok);
    // The load ran 2760 MHz at stock; the highest point of the curve that is
    // not above that is 2745 MHz, and that is what the card must keep.
    CHECK(r.freq_khz == 2745000);
    const auto own = static_cast<std::size_t>(
        std::find_if(card.base_khz.begin(), card.base_khz.end(), [](int f) { return f >= 2745000; }) - card.base_khz.begin());
    CHECK(r.stock_uv == card.volt_uv[own]);
    // The descent takes one point at a time, each a little more raise, and
    // stops at the first that fails: nothing above +210 passes, and nothing
    // beyond the first failure is tried.
    const auto first_fail = std::find_if(card.probe_raise_mhz.begin(), card.probe_raise_mhz.end(), [](int v) { return v > 210; });
    REQUIRE(first_fail != card.probe_raise_mhz.end());
    CHECK(std::count_if(card.probe_raise_mhz.begin(), card.probe_raise_mhz.end(), [](int v) { return v > 210; }) == 1);
    CHECK(std::is_sorted(card.probe_raise_mhz.begin() + 1, first_fail));   // after the baseline: ascending raise
    // Confirmed at the edge (it holds 30 s on this card), applied with the
    // same margin as a core offset: 70 % of the confirmed raise.
    CHECK(r.edge_uv == r.confirmed_uv);
    CHECK(r.applied_uv > r.confirmed_uv);
    CHECK(r.applied_uv < r.stock_uv);
    const int confirmed_raise = (r.freq_khz - card.base_khz[static_cast<std::size_t>(std::find(card.volt_uv.begin(), card.volt_uv.end(), r.confirmed_uv) - card.volt_uv.begin())]) / 1000;
    CHECK(card.applied_raise_mhz() <= apply_margin(confirmed_raise, 15, 0.7f));
    CHECK(card.applied_raise_mhz() > 0);
    CHECK(r.raise_khz == card.applied_raise_mhz() * 1000);   // what a saved profile is held to later
    // The result is what the soak ran on, and it is still applied.
    CHECK(card.probe_seconds.back() == kUvSoakS);
    CHECK(card.probe_raise_mhz.back() == card.applied_raise_mhz());
    CHECK(r.after.avg_core_mhz == 2745);
    CHECK(r.after.avg_power_w < r.baseline.avg_power_w);
    // Every entry was closed; the journal names the raise of each candidate.
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
    CHECK(card.count("\"uv\":") == card.count("\"begin\""));
    CHECK(card.logged("baseline: 300 s at stock"));
}

TEST_CASE("find_undervolt: an edge that does not hold 30 s is given up one point at a time") {
    UvCard card;
    card.long_edge_khz = 180000;   // 3 s probes pass up to +210, the long ones only up to +180
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(r.confirmed_uv > r.edge_uv);
    CHECK(card.logged("confirm"));
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
}

TEST_CASE("find_undervolt: a stop request ends the run with the card at stock") {
    UvCard card;
    card.abort_at_probe = 5;
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "aborted");
    CHECK(r.stock_restored);
    CHECK(card.at_stock());
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
}

TEST_CASE("find_undervolt: a raise that froze the machine before is never reached again") {
    UvCard card;
    const auto r = card.go({R"({"id":7,"state":"begin","uv":150})"});
    REQUIRE(r.ok);
    CHECK(*std::max_element(card.probe_raise_mhz.begin(), card.probe_raise_mhz.end()) < 150);
    CHECK(card.logged("a previous run froze the machine at undervolt +150"));
}

TEST_CASE("find_undervolt: a driver reset ends the descent; the card must prove it is back") {
    UvCard card;
    card.lost_above_khz = 150000;   // the first candidate above +150 loses the device, once
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(card.recovers == 1);
    CHECK(card.rests == 1);
    CHECK(card.logged("the driver was reset; reconnecting"));
    CHECK(card.logged("health:"));
    // The window names each part of the recovery, and nothing of it stays up afterwards.
    const auto shown = [&](const std::string& what) { return std::find(card.measuring.begin(), card.measuring.end(), what); };
    const auto reconnecting = shown("The driver was reset: reconnecting|0");
    const auto resting = shown("The driver was reset: resting before the card is loaded again|" + std::to_string(static_cast<int>(kRestAfterResetS)));
    const auto checking = shown("Checking that the card is back|" + std::to_string(static_cast<int>(kHealthProbeS)));
    REQUIRE(reconnecting != card.measuring.end());
    REQUIRE(resting != card.measuring.end());
    REQUIRE(checking != card.measuring.end());
    CHECK(reconnecting < resting);
    CHECK(resting < checking);
    REQUIRE(checking + 1 != card.measuring.end());
    CHECK(*(checking + 1) == "|0");
    // Nothing above the lost raise afterwards, and the confirm probe keeps
    // its distance from it.
    const auto lost = std::find_if(card.probe_raise_mhz.begin(), card.probe_raise_mhz.end(), [](int v) { return v > 150; });
    REQUIRE(lost != card.probe_raise_mhz.end());
    CHECK(std::all_of(lost + 1, card.probe_raise_mhz.end(), [](int v) { return v <= 150; }));
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
}

TEST_CASE("find_undervolt: a machine that goes down while the driver recovers leaves the raise that reset as a ceiling") {
    UvCard card;
    card.lost_above_khz = 150000;
    const auto r = card.go();
    REQUIRE(r.ok);
    const auto lost = std::find_if(card.probe_raise_mhz.begin(), card.probe_raise_mhz.end(), [](int v) { return v > 150; });
    REQUIRE(lost != card.probe_raise_mhz.end());
    Journal down(card.journal_at_first_recover, [](const std::string&) { return true; });
    CHECK(down.ceilings().uv_mhz == *lost);
    REQUIRE(down.freezes().size() == 1);
    CHECK(down.freezes()[0].find("while the driver recovered from a reset there") != std::string::npos);
    Journal after(card.journal, [](const std::string&) { return true; });   // the recovery ended
    CHECK(after.freezes().empty());
    CHECK(card.count("RECOVERED") == 1);
}

TEST_CASE("find_undervolt: a second driver reset ends the run at stock, nothing applied") {
    UvCard card;
    card.lost_above_khz = 150000;    // the first, in the descent
    card.long_lost_above_khz = 0;    // the second, in the confirm probe
    card.losses_left = 2;
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "the driver reset twice");
    CHECK(card.at_stock());
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
}

// GTX 1060, driver 560.94: rebuilding the stress load after a reset reset the
// driver once more; the health probe then had no telemetry while the card computed.
TEST_CASE("find_undervolt: a blind health probe right after the load was rebuilt gets a new connection and one more probe") {
    UvCard card;
    card.lost_above_khz = 150000;
    card.with_prepare = true;
    card.blind_health_probes = 1;
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(card.recovers == 2);
    CHECK(card.rests == 2);
    CHECK(card.prepares == 1);
    CHECK(card.logged("the telemetry dropped after the stress load was rebuilt; reconnecting"));
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
}

TEST_CASE("find_undervolt: a second blind health probe after the load was rebuilt ends the run at stock") {
    UvCard card;
    card.lost_above_khz = 150000;
    card.with_prepare = true;
    card.blind_health_probes = 2;
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "the card was not usable when checked after a driver reset");
    CHECK(card.recovers == 2);
    CHECK(card.at_stock());
}

TEST_CASE("find_undervolt: a card that cannot be set to stock at the start gives the reason its control has") {
    UvCard card;
    card.dead = true;   // every write fails
    card.with_recover = false;
    card.stock_failure = "power limit: write refused, NVML error 3 (not supported), now 60 W, default 50 W";
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "could not set the card to stock: power limit: write refused, NVML error 3 (not supported), now 60 W, default 50 W");
    CHECK(card.probes == 0);
}

TEST_CASE("find_undervolt: a reset without a way to reconnect ends the run") {
    UvCard card;
    card.lost_above_khz = 150000;
    card.with_recover = false;
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "the driver did not come back after a reset");
}

TEST_CASE("find_undervolt: a card that takes the curve but does not run the frequency holds no undervolt") {
    UvCard card;
    card.slow_khz = 105000;
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "the card held no undervolt: the first step below its own voltage already failed");
    CHECK(card.at_stock());
    CHECK(card.logged("SLOW"));
}

TEST_CASE("find_undervolt: a candidate that runs a thermal step slow keeps being searched") {
    // Seen on an RTX 3080 Ti (2026-10-12, 0.4.8-rc1): the flat top read back
    // on the target, but under the 3 s load the card heated and its built-in
    // curve sank further than the slack allowed. The first candidate read
    // SLOW at 98 % of the stock score, and the run stopped at its first
    // step. The slack is there for exactly this movement; the score is what
    // guards the speed.
    UvCard card;
    card.slow_khz = 60000;   // between the old slack (45 MHz) and the new one
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK_FALSE(card.logged("SLOW"));
}

TEST_CASE("find_undervolt: refusals before anything is tried") {
    {
        UvCard card;
        card.baseline_ok = false;
        const auto r = card.go();
        CHECK_FALSE(r.ok);
        CHECK(r.reason == "the card is not stable at stock (WRONG RESULT)");
        CHECK(card.count("\"uv\":") == 0);
    }
    {
        UvCard card;
        Journal j({}, [](const std::string&) { return true; });
        UndervoltIo io;
        io.probe = [&](double seconds, int, double) { return card.probe(seconds); };
        GpuControl none;   // a card without the curve calls
        const auto r = find_undervolt(none, j, io, 75, 0.7f);
        CHECK_FALSE(r.ok);
        CHECK(r.reason == "this card or driver does not offer the voltage/frequency curve");
        CHECK(card.probes == 0);
    }
    {
        UvCard card;
        card.write_ok = false;
        const auto r = card.go();
        CHECK_FALSE(r.ok);
        CHECK(card.at_stock());
        CHECK(card.count("SET FAILED") == 1);
    }
}

TEST_CASE("find_undervolt: a journal that cannot be written stops before the card is touched") {
    UvCard card;
    Journal j({}, [](const std::string&) { return false; });
    UndervoltIo io;
    io.probe = [&](double seconds, int, double) { return card.probe(seconds); };
    const auto r = find_undervolt(card.gpu(), j, io, 75, 0.7f);
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "could not write the journal");
    CHECK(card.at_stock());
    CHECK(card.probes == 1);   // the baseline only
}

// The curve of the reference RTX 4070 as `gao --curve` printed it on driver
// 617.14 (hardware check 61), with the +135 MHz core offset that was applied
// taken off again: millivolts, and the built-in MHz of each point.
namespace {
const int kRtx4070Mv[] = {
    450, 460, 465, 470, 475, 485, 490, 495, 500, 510, 515, 520, 525, 535, 540, 545, 550, 560, 565, 570, 575, 585,
    590, 595, 600, 610, 615, 620, 625, 635, 640, 645, 650, 660, 665, 670, 675, 685, 690, 695, 700, 710, 715, 720,
    725, 735, 740, 745, 750, 760, 765, 770, 775, 785, 790, 795, 800, 810, 815, 820, 825, 835, 840, 845, 850, 860,
    865, 870, 875, 885, 890, 895, 900, 910, 915, 920, 925, 935, 940, 945, 950, 960, 965, 970, 975, 985, 990, 995,
    1000, 1010, 1015, 1020, 1025, 1035, 1040, 1045, 1050, 1060, 1065, 1070, 1075, 1085, 1090, 1095, 1100, 1110, 1115,
    1120, 1125, 1135, 1140, 1145, 1150, 1160, 1165, 1170, 1175, 1185, 1190, 1195, 1200, 1210, 1215, 1220, 1225, 1235,
    1240
};
const int kRtx4070Mhz[] = {
    255, 300, 330, 375, 405, 450, 480, 525, 555, 600, 630, 675, 705, 735, 780, 810, 840, 885, 915, 945, 975, 1020,
    1050, 1080, 1110, 1155, 1185, 1215, 1245, 1275, 1305, 1335, 1365, 1395, 1425, 1455, 1485, 1515, 1545, 1575, 1590,
    1620, 1650, 1665, 1695, 1725, 1740, 1770, 1770, 1785, 1815, 1830, 1860, 1890, 1920, 1950, 1980, 1995, 2025, 2055,
    2085, 2100, 2130, 2160, 2175, 2205, 2220, 2250, 2280, 2295, 2325, 2340, 2370, 2385, 2415, 2430, 2460, 2475, 2505,
    2520, 2535, 2565, 2580, 2595, 2610, 2625, 2640, 2655, 2670, 2685, 2700, 2700, 2715, 2730, 2745, 2760, 2760, 2775,
    2790, 2790, 2805, 2820, 2820, 2835, 2835, 2850, 2850, 2865, 2865, 2880, 2880, 2895, 2895, 2895, 2910, 2910, 2910,
    2910, 2925, 2925, 2925, 2925, 2925, 2925, 2925, 2925, 2925
};
}

TEST_CASE("find_undervolt on the reference RTX 4070's curve, with its measured core edge") {
    UvCard card;
    card.volt_uv.clear();
    card.base_khz.clear();
    for (int v : kRtx4070Mv) card.volt_uv.push_back(v * 1000);
    for (int f : kRtx4070Mhz) card.base_khz.push_back(f * 1000);
    card.raw.assign(card.base_khz.size(), 0);
    card.stock_load_khz = 2766000;   // what the card ran under the stress load at stock
    card.edge_khz = card.long_edge_khz = 210000;   // core +210 was confirmed, +225 computed wrong values
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(r.freq_khz == 2760000);
    CHECK(r.stock_uv == 1045000);       // where the card runs 2760 MHz by itself
    CHECK(r.edge_uv == 960000);         // +195 MHz at that point; the next one down asks +225
    CHECK(r.confirmed_uv == 960000);
    CHECK(r.applied_uv == 985000);      // the margin keeps +135 MHz, as for the core offset
    CHECK(card.applied_raise_mhz() == 135);
    // Sixty millivolts less for the same clock: about a ninth of the power.
    CHECK(r.after.avg_power_w < r.baseline.avg_power_w * 0.92);
}

TEST_CASE("find_undervolt: a candidate the card will not take ends the descent; what passed is kept") {
    UvCard card;
    card.write_fails_above_khz = 120000;   // the driver refuses to raise a point by more than 120 MHz
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(card.count("SET FAILED") == 1);
    CHECK(card.logged("not set -- writing the curve failed -- curve at stock"));
    CHECK(*std::max_element(card.probe_raise_mhz.begin(), card.probe_raise_mhz.end()) <= 120);
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
}

TEST_CASE("find_undervolt: the card is measured at stock for as long as the soak lasts") {
    // What the result is compared with must be like for like: a card is not
    // heated through after half a minute, so its temperature and fan speed
    // then say nothing next to those of a five-minute soak.
    UvCard card;
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(kUvBaselineS == kUvSoakS);
    CHECK(card.probe_seconds.front() == kUvSoakS);
    CHECK(card.probe_raise_mhz.front() == 0);   // at stock
    CHECK(r.baseline.seconds == kUvSoakS);
    CHECK(r.after.seconds == kUvSoakS);
}

TEST_CASE("find_undervolt: every long measurement is announced with its length, and its end") {
    // For the countdown on the run screen. The short probes of the descent are not announced.
    UvCard card;
    REQUIRE(card.go().ok);
    const std::vector<std::string> expected = {"Measuring the card at stock|300", "|0", "Confirming the lowest voltage|30", "|0",
                                               "Soak: the result has to hold|300", "|0"};
    CHECK(card.measuring == expected);
    // A measurement that is cut short is ended too.
    UvCard stopped;
    stopped.abort_at_probe = 1;
    CHECK_FALSE(stopped.go().ok);
    CHECK(stopped.measuring == std::vector<std::string>{"Measuring the card at stock|300", "|0"});
}

TEST_CASE("find_undervolt over an overclock: the overclocked clock on less voltage, the offset kept below the anchor") {
    // What every guide teaches: overclock first, then undervolt that. On the
    // card the two are one table, so the search writes them as one shape.
    UvCard card;
    card.base = UndervoltBase{105, 60, 800, std::nullopt};
    const auto r = card.go();
    REQUIRE(r.ok);
    // The clock to keep is the one the card runs with the overclock: 60 MHz above the 2745 of stock.
    CHECK(r.freq_khz == 2805000);
    CHECK(card.core == 60);
    CHECK(card.mem == 800);
    CHECK(card.power == 105);
    const auto anchor = static_cast<std::size_t>(std::find(card.volt_uv.begin(), card.volt_uv.end(), r.applied_uv) - card.volt_uv.begin());
    for (std::size_t i = 0; i < anchor; ++i) CHECK(card.raw[i] == 60000);   // the overclock, untouched below the anchor
    CHECK(card.freq(anchor) == 2805000);
    CHECK(r.applied_uv < r.stock_uv);
    // The raise is counted over the built-in curve, offset included: that is what the silicon is asked for.
    CHECK(r.raise_khz == card.freq(anchor) - card.base_khz[anchor]);
    CHECK(r.raise_khz > 60000);
    CHECK(std::count_if(card.probe_raise_mhz.begin(), card.probe_raise_mhz.end(), [](int v) { return v > 210; }) == 1);   // the one that found the edge
    const int confirmed_raise = (r.freq_khz - card.base_khz[static_cast<std::size_t>(
                                     std::find(card.volt_uv.begin(), card.volt_uv.end(), r.confirmed_uv) - card.volt_uv.begin())]) / 1000;
    CHECK(r.raise_khz / 1000 <= apply_margin(confirmed_raise, 15, 0.7f));
    // The journal names the whole raise too, so a freeze caps later runs whatever their overclock.
    CHECK(card.count("\"uv\":60}") == 0);
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
    CHECK(card.logged("with the overclock"));
}

TEST_CASE("find_undervolt over an overclock: its own five-minute run is the reference, nothing is measured twice") {
    UvCard card;
    StabilityResult soak;
    soak.verdict = Verdict::Stable;
    soak.seconds = 300;
    soak.score = 5900;
    soak.avg_core_mhz = 2820;   // the overclock run's soak
    soak.avg_power_w = 199;
    card.base = UndervoltBase{100, 60, 0, soak};
    const auto r = card.go();
    REQUIRE(r.ok);
    // No five minutes of its own: a few seconds to get the load going, then the candidates.
    CHECK(card.probe_seconds.front() == kUvWarmUpS);
    CHECK(card.probe_seconds[1] == kUvProbeS);
    CHECK(r.baseline.score == 5900);
    CHECK(r.freq_khz == 2805000);
    CHECK(card.measuring.front() == "Confirming the lowest voltage|30");
}

TEST_CASE("find_undervolt over an overclock: after a driver reset the overclock is set again before the next candidate") {
    UvCard card;
    card.base = UndervoltBase{100, 60, 0, std::nullopt};
    card.edge_khz = card.long_edge_khz = 300000;   // room above the overclock: the reset costs four points of it
    card.lost_above_khz = 270000;
    const auto r = card.go();
    INFO(r.reason);
    REQUIRE(r.ok);
    CHECK(card.recovers == 1);
    CHECK(card.core == 60);
    const auto anchor = static_cast<std::size_t>(std::find(card.volt_uv.begin(), card.volt_uv.end(), r.applied_uv) - card.volt_uv.begin());
    for (std::size_t i = 0; i < anchor; ++i) CHECK(card.raw[i] == 60000);
}

TEST_CASE("find_undervolt over an overclock: every failure ends at stock, the overclock gone with it") {
    UvCard card;
    card.base = UndervoltBase{105, 60, 800, std::nullopt};
    card.abort_at_probe = 6;
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.stock_restored);
    CHECK(card.at_stock());
    CHECK(card.core == 0);
    CHECK(card.mem == 0);
    CHECK(card.power == 100);
}

TEST_CASE("find_undervolt over an overclock that leaves no room: nothing is kept, the card ends at stock") {
    // The edge is 75 MHz over the built-in curve and the overclock takes 60 of
    // it: 70 % of what holds is less than the overclock itself.
    UvCard card;
    card.edge_khz = card.long_edge_khz = 75000;
    card.base = UndervoltBase{100, 60, 0, std::nullopt};
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "nothing was left of the undervolt after the safety margin");
    CHECK(card.at_stock());
}

TEST_CASE("find_undervolt at a clock between stock and the overclock: the balance of the two") {
    // The overclock runs 2805 MHz; the caller asks for 2760, most of the way back to
    // the 2745 of stock. Less clock needs less voltage for the same raise.
    UvCard card;
    card.base = UndervoltBase{100, 60, 0, std::nullopt, 2760000};
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(r.freq_khz == 2760000);
    CHECK(r.after.avg_core_mhz == 2760);
    const auto anchor = static_cast<std::size_t>(std::find(card.volt_uv.begin(), card.volt_uv.end(), r.applied_uv) - card.volt_uv.begin());
    CHECK(card.freq(anchor) == 2760000);
    for (std::size_t i = 0; i < anchor; ++i) CHECK(card.raw[i] == 60000);
    // Against the same search at the full overclocked clock: a lower voltage.
    UvCard full;
    full.base = UndervoltBase{100, 60, 0, std::nullopt, 0};
    const auto f = full.go();
    REQUIRE(f.ok);
    CHECK(r.applied_uv < f.applied_uv);
    // A clock above what the card ran is not taken: the card's own it is then.
    UvCard above;
    above.base = UndervoltBase{100, 60, 0, std::nullopt, 2900000};
    CHECK(above.go().freq_khz == 2805000);
}

TEST_CASE("find_undervolt at a chosen clock: when the margin allows no more raise, the overclock's curve cut off there is the result") {
    // The edge is 75 MHz over the built-in curve and the overclock takes 60 of
    // it: nothing more may be raised. At the full overclocked clock that is no
    // result at all; at a lower one the cut itself already saves voltage.
    UvCard card;
    card.edge_khz = card.long_edge_khz = 75000;
    card.base = UndervoltBase{100, 60, 0, std::nullopt, 2760000};
    const auto r = card.go();
    INFO(r.reason);
    REQUIRE(r.ok);
    CHECK(r.freq_khz == 2760000);
    CHECK(r.raise_khz == 60000);   // the overclock's own, nothing on top
    const auto anchor = static_cast<std::size_t>(std::find(card.volt_uv.begin(), card.volt_uv.end(), r.applied_uv) - card.volt_uv.begin());
    for (std::size_t i = 0; i <= anchor; ++i) CHECK(card.raw[i] == 60000);
    for (std::size_t i = anchor + 1; i < card.raw.size(); ++i) CHECK(card.freq(i) < 2760000);
    CHECK(curve_state(*card.gpu().read_vf_curve(), r.applied_uv, 60000) == CurveState::FlatTop);
    CHECK(card.probe_seconds.back() == kUvSoakS);   // soaked like any other result
}

namespace {

// The card at stock as every run measures it first (app/common_run_steps.cpp, measure_stock): five minutes
// with the fans left to the NVIDIA driver, stopped at kStockTempC.
StabilityResult stock_run(Verdict verdict, double seconds, int peak_temp_c) {
    StabilityResult s;
    s.verdict = verdict;
    s.seconds = seconds;
    s.peak_temp_c = peak_temp_c;
    s.score = 5600;
    s.avg_core_mhz = 2760;
    s.avg_power_w = 188;
    return s;
}

}

TEST_CASE("find_undervolt: a card that runs hot at stock is not refused, and its candidates are not stopped for being hot") {
    // A 3080 Ti: 86 C at stock with the driver's fans, and still 83 C with the
    // fans at 100 %. The undervolt profile measured stock itself with a limit
    // of 75 C and ended there: `the card is not stable at stock (TOO HOT)`.
    // Nothing is unstable, and an undervolt only makes that card cooler.
    UvCard card;
    card.stock_temp_c = 83;
    card.base.measured = stock_run(Verdict::TooHot, 159, 86);   // stopped at the hard limit, kept as the "before"
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(r.baseline.verdict == Verdict::TooHot);
    CHECK(r.baseline.seconds == 159);
    CHECK(card.probe_seconds.front() == kUvWarmUpS);   // stock is not measured a second time: the load only warms up
    CHECK(card.probe_seconds[1] == kUvProbeS);
    // No probe is stopped at the profile's 75 C: the card was hotter than that
    // before anything was changed. The hard limit is what is left.
    REQUIRE_FALSE(card.probe_limits.empty());
    for (const int limit : card.probe_limits) CHECK(limit == kStockTempC);
    CHECK(card.logged("baseline: the measurement at stock"));
    CHECK(card.logged("the card reached 86 C at stock: candidates are stopped at 85 C, not at the profile's 75 C"));
    CHECK(r.after.peak_temp_c < 83);   // cooler than it was
    CHECK(card.applied_raise_mhz() > 0);
}

TEST_CASE("find_undervolt: on a card that stays under the profile's limit at stock, that limit is what stops a probe") {
    UvCard card;
    card.base.measured = stock_run(Verdict::Stable, 300, 67);
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(r.baseline.seconds == 300);
    for (const int limit : card.probe_limits) CHECK(limit == 75);
    CHECK(card.logged("baseline: the measurement at stock"));
    CHECK_FALSE(card.logged("candidates are stopped at"));
}

TEST_CASE("find_undervolt: a card that was warmer at stock than the profile allows is held to what it reached, not to the hard limit") {
    UvCard card;
    card.stock_temp_c = 78;
    card.base.measured = stock_run(Verdict::Stable, 300, 80);   // five minutes at 80 C: never hotter than that
    const auto r = card.go();
    REQUIRE(r.ok);
    for (const int limit : card.probe_limits) CHECK(limit == 80);
}

TEST_CASE("find_undervolt: a measurement at stock that measured nothing starts no search") {
    UvCard card;
    card.base.measured = stock_run(Verdict::TooHot, 4, 88);   // hot before it got going
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason.find("cool down") != std::string::npos);
    CHECK(card.probes == 0);
    CHECK(card.at_stock());
}

TEST_CASE("find_undervolt over an overclock: a reference that got too hot says so, and does not call the card unstable") {
    UvCard card;
    card.stock_temp_c = 83;
    card.base = UndervoltBase{100, 60, 0};   // no run of its own: the search measures with the overclock, at the profile's limit
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason.find("hotter than 75 C with the overclock") != std::string::npos);
    CHECK(r.reason.find("not stable") == std::string::npos);
    CHECK(card.at_stock());
}

TEST_CASE("find_undervolt: with the reference handed over, the first candidate is not judged on a load that has not run yet") {
    // Hardware check 92, and every All in one run before it: the reference
    // came from an earlier run, the search's own load started with the first
    // 3 s candidate, and that read `SLOW  clock=2323 MHz` on a card that runs
    // 2790. The search ended with "the card held no undervolt", or, in All in
    // one, kept the overclock's curve cut off and nothing below it.
    UvCard card;
    card.base.measured = stock_run(Verdict::Stable, 300, 65);
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK_FALSE(card.logged("SLOW"));
    CHECK(card.probe_raise_mhz.front() == 0);        // the warm-up runs at stock
    CHECK(card.probe_raise_mhz[1] > 0);              // and the first candidate after it
    CHECK(card.applied_raise_mhz() > 15);            // a descent, not one step
    CHECK(card.logged("warming the load up"));
    // The same search with the reference measured by itself needs no warm-up: its five minutes are one.
    UvCard own;
    REQUIRE(own.go().ok);
    CHECK(own.probe_seconds.front() == kUvBaselineS);
    CHECK(own.probe_seconds[1] == kUvProbeS);
    CHECK_FALSE(own.logged("warming the load up"));
    CHECK(own.applied_raise_mhz() == card.applied_raise_mhz());
}

TEST_CASE("find_undervolt: a card that fails while the load warms up starts no search") {
    UvCard card;
    card.base.measured = stock_run(Verdict::Stable, 300, 65);
    card.baseline_ok = false;   // wrong results at stock
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "the card is not stable at stock (WRONG RESULT)");
    CHECK(card.probes == 1);
    CHECK(card.at_stock());
    // A stop request there ends the run as everywhere else.
    UvCard stopped;
    stopped.base.measured = stock_run(Verdict::Stable, 300, 65);
    stopped.abort_at_probe = 1;
    const auto s2 = stopped.go();
    CHECK_FALSE(s2.ok);
    CHECK(s2.reason == "aborted");
}

namespace {
// A measurement that ran its full length, with its counted part.
StabilityResult measured(double score, int power_w, int temp_c, int fan_pct) {
    StabilityResult r;
    r.verdict = Verdict::Stable;
    r.seconds = 300;
    r.score = score;
    r.peak_temp_c = temp_c + 1;
    r.counted = {150, score, power_w, 2790, 10500, temp_c, fan_pct};
    return r;
}
}

TEST_CASE("judge_against_stock: the reference RTX 4070's undervolt is kept for its power") {
    // Check 75, step 3: 5725 it/s on 172 W against 5641 it/s on 194 W at stock.
    const StockJudgement j = judge_against_stock(measured(5641, 194, 66, 60), measured(5725, 172, 63, 58), true);
    CHECK(j.keep);
    CHECK(j.why.find("power 172 against 194 W (-11.3 %)") != std::string::npos);
}

TEST_CASE("judge_against_stock: a measurement at stock that the temperature stopped compares with nothing") {
    // The GTX 1080 Ti of rc1: stock stopped after 119 s at 86 C.
    StabilityResult stock;
    stock.verdict = Verdict::TooHot;
    stock.seconds = 119;
    stock.score = 2696;
    stock.peak_temp_c = 86;
    const StockJudgement j = judge_against_stock(stock, measured(2610, 197, 84, 89), true);
    CHECK_FALSE(j.keep);
    CHECK(j.why == "not compared: the measurement at stock did not run its full length (TOO HOT at 86 C after 119 s)");
}

TEST_CASE("judge_against_stock: the soak without a counted part, or other fan control, compares with nothing") {
    StabilityResult soak = measured(5725, 172, 63, 58);
    soak.counted = {};
    CHECK(judge_against_stock(measured(5641, 194, 66, 60), soak, true).why == "not compared: the result's soak did not run its full length");
    const StockJudgement j = judge_against_stock(measured(5641, 194, 66, 60), measured(5725, 172, 63, 58), false);
    CHECK_FALSE(j.keep);
    CHECK(j.why == "not compared: the fans were not under the same control at stock and with the result");
}

TEST_CASE("judge_against_stock: slower than 99 % of stock is not kept, whatever it saves") {
    const StockJudgement j = judge_against_stock(measured(5000, 200, 70, 60), measured(4940, 150, 60, 40), true);
    CHECK_FALSE(j.keep);
    CHECK(j.why.starts_with("slower than stock (score 4940 against 5000 it/s (-1.2 %)"));
    CHECK(judge_against_stock(measured(5000, 200, 70, 60), measured(4950, 150, 70, 60), true).keep);   // exactly 99 %
}

TEST_CASE("judge_against_stock: warmer without being quieter, or louder without being cooler, is a regression") {
    const StabilityResult stock = measured(5000, 200, 70, 60);
    CHECK(judge_against_stock(stock, measured(5000, 180, 73, 58), true).why.starts_with("warmer than stock, with the fans no slower"));
    CHECK(judge_against_stock(stock, measured(5000, 180, 70, 66), true).why.starts_with("louder than stock, with the card no cooler"));
    CHECK(judge_against_stock(stock, measured(5000, 180, 72, 60), true).keep);   // 2 C warmer is within the tolerance
    CHECK(judge_against_stock(stock, measured(5000, 180, 70, 65), true).keep);   // 5 points louder too
    // Warmer and quieter by enough, or louder and cooler by enough: a trade, not a regression.
    CHECK(judge_against_stock(stock, measured(5000, 210, 74, 55), true).keep);
    CHECK(judge_against_stock(stock, measured(5000, 210, 68, 70), true).keep);
}

TEST_CASE("judge_against_stock: more power alone does not discard a result that is cooler or quieter") {
    CHECK(judge_against_stock(measured(5000, 200, 70, 60), measured(5000, 210, 67, 60), true).keep);
    CHECK(judge_against_stock(measured(5000, 200, 70, 60), measured(5000, 210, 70, 55), true).keep);
}

TEST_CASE("judge_against_stock: finishing the soak keeps nothing that gained nothing") {
    const StabilityResult stock = measured(5000, 200, 70, 60);
    const StockJudgement j = judge_against_stock(stock, measured(5000, 195, 69, 57), true);   // -2.5 %, 1 C, 3 points
    CHECK_FALSE(j.keep);
    CHECK(j.why == "no gain against stock: not less power, not cooler, not quieter (score 5000 against 5000 it/s (+0.0 %), "
                   "power 195 against 200 W (-2.5 %), 69 against 70 C, fans 57 against 60 %, over the last 150 s)");
    CHECK(judge_against_stock(stock, measured(5000, 194, 70, 60), true).keep);   // exactly 97 % of the power
}

TEST_CASE("judge_against_stock: a reading the card does not give is not judged") {
    // No fan speed on either side: only power and temperature count.
    CHECK(judge_against_stock(measured(5000, 200, 70, -1), measured(5000, 180, 70, -1), true).keep);
    CHECK_FALSE(judge_against_stock(measured(5000, 200, 70, -1), measured(5000, 199, 73, -1), true).keep);
    // No power reading: cooler or quieter must carry it.
    CHECK_FALSE(judge_against_stock(measured(5000, -1, 70, 60), measured(5000, -1, 70, 60), true).keep);
    CHECK(judge_against_stock(measured(5000, -1, 70, 60), measured(5000, -1, 68, 60), true).keep);
}

// Hardware check 115: a driver reset that takes the card out of reach for good.
TEST_CASE("find_undervolt: a card that stays out of reach after a driver reset is reported as unreachable") {
    UvCard card;
    card.lost_above_khz = 150000;
    card.recover_fails = true;
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "the driver did not come back after a reset");
    CHECK(r.driver_resets == 1);
    CHECK_FALSE(r.stock_restored);
    CHECK(gao::gpu_unreachable(r.stock_restored, r.driver_resets));
    CHECK(card.logged("the GPU could not be reached after a driver reset; restart Windows"));
    CHECK_FALSE(card.logged("run `gao --reset`"));
    CHECK(card.count("\"GPU UNREACHABLE\"") == 1);
    CHECK(card.count("RECOVERED") == 0);
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
}

TEST_CASE("find_undervolt: a recovery that ends the run with the card at stock is closed as RECOVERY FAILED") {
    UvCard card;
    card.lost_above_khz = 150000;
    card.blind_health_probes = 1;   // the health probe after the reset has no telemetry: the card is not back
    const auto r = card.go();
    CHECK_FALSE(r.ok);
    CHECK(r.reason == "the card was not usable when checked after a driver reset");
    CHECK(r.stock_restored);
    CHECK(card.count("\"RECOVERY FAILED\"") == 1);
    CHECK(card.count("RECOVERED") == 0);
    CHECK(card.count("\"GPU UNREACHABLE\"") == 0);
    CHECK(card.count("\"begin\"") == card.count("\"complete\""));
}

TEST_CASE("find_undervolt: a recovery that gets the card back is closed as RECOVERED") {
    UvCard card;
    card.lost_above_khz = 150000;
    const auto r = card.go();
    REQUIRE(r.ok);
    CHECK(card.count("\"RECOVERED\"") == 1);
    CHECK(card.count("RECOVERY FAILED") == 0);
    CHECK(card.count("GPU UNREACHABLE") == 0);
}
