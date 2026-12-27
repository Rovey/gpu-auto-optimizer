#include "doctest/doctest.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "app/guarded_gpu.hpp"
#include "hw/gpu_control.hpp"
#include "hw/nvapi.hpp"
#include "hw/nvml.hpp"
#include <string>

// Why a reset to stock failed: the step, the driver's status and the values
// (issue #110: a laptop card on which a run only said "could not set the card
// to stock"). The driver libraries are stood in for; no card is touched.

namespace {

// nvml.dll for a card that reports its power limit and, like some laptop
// cards, may refuse to have it written.
namespace power_fake {
unsigned default_mw = 50000, now_mw = 50000;
int limit_rc = 0;         // what reading the limit returns
int set_rc = 0;           // what writing it returns
bool set_sticks = true;   // a write that returns success is in force afterwards
int sets = 0;

int init() { return 0; }
int shutdown() { return 0; }
int by_index(unsigned, void** dev) { *dev = &sets; return 0; }
int limit(void*, unsigned* mw) { *mw = now_mw; return limit_rc; }
int default_limit(void*, unsigned* mw) { *mw = default_mw; return 0; }
int constraints(void*, unsigned* lo, unsigned* hi) { *lo = default_mw / 2; *hi = default_mw / 5 * 6; return 0; }
int set(void*, unsigned mw) {
    ++sets;
    if (set_rc == 0 && set_sticks) now_mw = mw;
    return set_rc;
}
gao::Nvml::Fake card(unsigned default_limit_mw, unsigned limit_now_mw) {
    default_mw = default_limit_mw;
    now_mw = limit_now_mw;
    limit_rc = set_rc = sets = 0;
    set_sticks = true;
    gao::Nvml::Fake f;
    f.init = init;
    f.shutdown = shutdown;
    f.by_index = by_index;
    f.power_limit = limit;
    f.power_default = default_limit;
    f.power_constraints = constraints;
    f.power_set = set;
    return f;
}
}

constexpr int kNotSupported = 3, kNoPermission = 4;   // NVML_ERROR_NOT_SUPPORTED, NVML_ERROR_NO_PERMISSION

}

TEST_CASE("a driver status is given as its number, with what it means where that is known") {
    CHECK(gao::nvml_status_text(3) == "NVML error 3 (not supported)");
    CHECK(gao::nvml_status_text(4) == "NVML error 4 (no permission, needs administrator rights)");
    CHECK(gao::nvml_status_text(15) == "NVML error 15 (the card is lost)");
    CHECK(gao::nvml_status_text(999) == "NVML error 999 (unknown error)");
    CHECK(gao::nvml_status_text(7) == "NVML error 7");   // a code without words here still says which one

    CHECK(gao::nvapi_status_text(-104) == "NVAPI error -104 (not supported)");
    CHECK(gao::nvapi_status_text(-137) == "NVAPI error -137 (needs administrator rights)");
    CHECK(gao::nvapi_status_text(-3) == "NVAPI error -3 (no implementation)");
    CHECK(gao::nvapi_status_text(-5) == "NVAPI error -5 (invalid argument)");
    CHECK(gao::nvapi_status_text(-1) == "NVAPI error -1");
}

TEST_CASE("a power limit that is the default already is not written again") {
    gao::Nvml nvml;
    REQUIRE(nvml.Init(power_fake::card(50000, 50000)));
    power_fake::set_rc = kNotSupported;   // a card that reports the limit and refuses every write
    CHECK(nvml.SetPowerLimitPct(0, 100));
    power_fake::now_mw = 50400;           // within 1 % of the default
    CHECK(nvml.SetPowerLimitPct(0, 100));
    CHECK(power_fake::sets == 0);
}

TEST_CASE("a refused power limit write says the driver's status, the limit now and the one wanted") {
    gao::Nvml nvml;
    REQUIRE(nvml.Init(power_fake::card(50000, 60000)));
    power_fake::set_rc = kNotSupported;
    CHECK_FALSE(nvml.SetPowerLimitPct(0, 100));
    CHECK(power_fake::sets == 1);
    CHECK(nvml.Error() == "power limit: write refused, NVML error 3 (not supported), now 60 W, default 50 W");

    // Not elevated reads differently from a card that does not offer the write.
    power_fake::set_rc = kNoPermission;
    CHECK_FALSE(nvml.SetPowerLimitPct(0, 100));
    CHECK(nvml.Error() ==
          "power limit: write refused, NVML error 4 (no permission, needs administrator rights), now 60 W, default 50 W");

    // A limit other than the default, as a tune sets one. Half watts are not rounded away.
    power_fake::set_rc = kNotSupported;
    CHECK_FALSE(nvml.SetPowerLimitPct(0, 105));
    CHECK(nvml.Error() == "power limit: write refused, NVML error 3 (not supported), now 60 W, wanted 52.5 W");
}

TEST_CASE("a refused power limit write on a card whose limit cannot be read invents no wattage") {
    gao::Nvml nvml;
    REQUIRE(nvml.Init(power_fake::card(50000, 60000)));
    power_fake::limit_rc = kNotSupported;
    power_fake::set_rc = kNotSupported;
    CHECK_FALSE(nvml.SetPowerLimitPct(0, 100));
    CHECK(power_fake::sets == 1);
    CHECK(nvml.Error() == "power limit: write refused, NVML error 3 (not supported), default 50 W");
}

TEST_CASE("a power limit write the driver accepted and the card did not take says what reads back") {
    gao::Nvml nvml;
    REQUIRE(nvml.Init(power_fake::card(50000, 60000)));
    power_fake::set_sticks = false;
    CHECK_FALSE(nvml.SetPowerLimitPct(0, 100));
    CHECK(nvml.Error() == "power limit: written, but it reads back 60 W, default 50 W");
}

TEST_CASE("a reset to stock tries every step and names each one that failed") {
    gao::Nvml nvml;
    REQUIRE(nvml.Init(power_fake::card(50000, 60000)));
    power_fake::set_rc = kNotSupported;
    gao::Nvapi nvapi;   // never initialised: every call fails without reaching a driver
    const gao::GpuControl gpu = gao::make_gpu_control(nvml, nvapi, 0);
    REQUIRE(gpu.reset_to_stock);
    REQUIRE(gpu.stock_failure);
    CHECK(gpu.stock_failure().empty());   // nothing failed yet

    CHECK_FALSE(gpu.reset_to_stock());
    CHECK(power_fake::sets == 1);   // the power limit was still tried after the offsets failed
    CHECK(gpu.stock_failure() ==
          "core offset: NVAPI not initialized; memory offset: NVAPI not initialized; "
          "power limit: write refused, NVML error 3 (not supported), now 60 W, default 50 W");

    // The next reset says what failed then, not what failed before.
    power_fake::now_mw = 50000;
    CHECK_FALSE(gpu.reset_to_stock());
    CHECK(gpu.stock_failure() == "core offset: NVAPI not initialized; memory offset: NVAPI not initialized");
}

// A run reaches the card through GuardedGpu. After the tests of
// test_driver_fault.cpp: a caught fault marks NVML for the rest of the process.
TEST_CASE("a run is told why its reset to stock failed, also when the driver call faulted") {
    bool ok = true, faults = false;
    gao::GpuControl inner;
    inner.reset_to_stock = [&] {
        if (faults) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);   // as a driver library does after a driver reset
        return ok;
    };
    inner.stock_failure = [&] { return std::string(ok ? "" : "power limit: write refused, NVML error 3 (not supported), default 50 W"); };
    gao::app::GuardedGpu hw(0, inner);
    const gao::GpuControl& gpu = hw.control();
    REQUIRE(gpu.reset_to_stock);
    REQUIRE(gpu.stock_failure);

    CHECK(gpu.reset_to_stock());
    CHECK(gpu.stock_failure().empty());

    ok = false;
    CHECK_FALSE(gpu.reset_to_stock());
    CHECK(gpu.stock_failure() == "power limit: write refused, NVML error 3 (not supported), default 50 W");

    ok = true;
    CHECK(gpu.reset_to_stock());
    CHECK(gpu.stock_failure().empty());   // a reset that worked leaves no reason behind

    faults = true;
    CHECK_FALSE(gpu.reset_to_stock());
    CHECK(gpu.stock_failure() == "a call into the NVIDIA driver faulted");

    faults = false;   // the libraries are not called again until a reconnect
    CHECK_FALSE(gpu.reset_to_stock());
    CHECK(gpu.stock_failure() == "there is no connection to the NVIDIA driver");
    CHECK_FALSE(gpu.recover());   // a stand-in has no libraries to reconnect to, and the test reaches no card
}
