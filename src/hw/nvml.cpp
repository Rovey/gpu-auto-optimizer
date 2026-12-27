#include "hw/nvml.hpp"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <mutex>

namespace gao {

using nvmlReturn_t = int;
static constexpr nvmlReturn_t NVML_SUCCESS = 0;
using nvmlDevice_t = void*;

typedef nvmlReturn_t (*fn_init)();
typedef nvmlReturn_t (*fn_shutdown)();
typedef nvmlReturn_t (*fn_count)(unsigned*);
typedef nvmlReturn_t (*fn_byIndex)(unsigned, nvmlDevice_t*);
typedef nvmlReturn_t (*fn_clock)(nvmlDevice_t, int type, unsigned*);
typedef nvmlReturn_t (*fn_temp)(nvmlDevice_t, int sensor, unsigned*);
typedef nvmlReturn_t (*fn_power)(nvmlDevice_t, unsigned*);
typedef nvmlReturn_t (*fn_powerlimit)(nvmlDevice_t, unsigned*);
typedef nvmlReturn_t (*fn_fan)(nvmlDevice_t, unsigned*);

static fn_init        p_init = nullptr;
static fn_shutdown    p_shutdown = nullptr;
static fn_count       p_count = nullptr;
static fn_byIndex     p_byIndex = nullptr;
static fn_clock       p_clock = nullptr;
static fn_temp        p_temp = nullptr;
static fn_power       p_power = nullptr;
static fn_powerlimit  p_powerlimit = nullptr;
static fn_fan         p_fan = nullptr;
static fn_temp        p_temp_threshold = nullptr;   // nvmlDeviceGetTemperatureThreshold: (device, threshold type, value)
typedef nvmlReturn_t (*fn_pl_default)(nvmlDevice_t, unsigned*);
typedef nvmlReturn_t (*fn_pl_constraints)(nvmlDevice_t, unsigned*, unsigned*);
typedef nvmlReturn_t (*fn_pl_set)(nvmlDevice_t, unsigned);
static fn_pl_default     p_pl_default = nullptr;
static fn_pl_constraints p_pl_constraints = nullptr;
static fn_pl_set         p_pl_set = nullptr;
typedef nvmlReturn_t (*fn_driver)(char*, unsigned);
typedef nvmlReturn_t (*fn_uuid)(nvmlDevice_t, char*, unsigned);
static fn_driver p_driver = nullptr;
static fn_uuid p_uuid = nullptr;
typedef nvmlReturn_t (*fn_fan_count)(nvmlDevice_t, unsigned*);
typedef nvmlReturn_t (*fn_fan_range)(nvmlDevice_t, unsigned*, unsigned*);
typedef nvmlReturn_t (*fn_fan_set)(nvmlDevice_t, unsigned, unsigned);
typedef nvmlReturn_t (*fn_fan_default)(nvmlDevice_t, unsigned);
typedef nvmlReturn_t (*fn_fan_get)(nvmlDevice_t, unsigned, unsigned*);
static fn_fan_count   p_fan_count = nullptr;
static fn_fan_range   p_fan_range = nullptr;
static fn_fan_set     p_fan_set = nullptr;
static fn_fan_default p_fan_default = nullptr;
static fn_fan_get     p_fan_target = nullptr;
static fn_fan_get     p_fan_policy = nullptr;
static fn_fan_get     p_fan_speed = nullptr;
constexpr unsigned kFanPolicyAuto = 0;     // NVML_FAN_POLICY_TEMPERATURE_CONTINOUS_SW
constexpr unsigned kFanPolicyManual = 1;   // NVML_FAN_POLICY_MANUAL
static std::atomic<bool> g_abandoned{false};

constexpr nvmlReturn_t NVML_ERROR_FUNCTION_NOT_FOUND = 13;   // also said here for an entry point the library does not have

std::string nvml_status_text(int status) {
    const char* meaning = status == 2                              ? "invalid argument"
                          : status == 3                            ? "not supported"
                          : status == 4                            ? "no permission, needs administrator rights"
                          : status == NVML_ERROR_FUNCTION_NOT_FOUND ? "not in this nvml.dll"
                          : status == 15                           ? "the card is lost"
                          : status == 16                           ? "the card needs a reset"
                          : status == 999                          ? "unknown error"
                                                                   : nullptr;
    return "NVML error " + std::to_string(status) + (meaning ? " (" + std::string(meaning) + ")" : std::string());
}

// A power limit for a message: whole watts where it is, else to a tenth.
static std::string watts(unsigned mw) {
    const unsigned tenths = (mw + 50) / 100;
    return std::to_string(tenths / 10) + (tenths % 10 ? "." + std::to_string(tenths % 10) : std::string()) + " W";
}

void Nvml::Abandon() { g_abandoned = true; }
bool Nvml::Abandoned() { return g_abandoned; }

// One NVML session for the whole process, whatever the number of Nvml
// objects: the library's state is one per process, and after a driver reset
// only a complete nvmlShutdown and a new nvmlInit make it usable again.
//
// What a driver reset does (hardware check 84, driver 617.42): the clock,
// temperature and power readings come from memory the driver shares with the
// process. A reset takes that memory away and the library goes on reading
// it: every such call is an access violation from then on, and one that was
// caught has left NVML's count of calls in flight one too high, so that
// nvmlShutdown never returns (Abandon). The calls that ask the driver
// instead, the power limit and the fan speed, answer a reset with a status.
// So they go first (device()): when one that worked before says the card is
// gone, the session is stale, nothing reads the shared memory, and the
// session is stopped and started again.
constexpr nvmlReturn_t NVML_ERROR_GPU_IS_LOST = 15;
constexpr nvmlReturn_t NVML_ERROR_RESET_REQUIRED = 16;
constexpr nvmlReturn_t NVML_ERROR_UNKNOWN = 999;   // what 617.42 answers after a reset
static ULONGLONG g_refresh_wait_ms = 2000;         // the driver needs a moment, and so does a call still in flight

static std::mutex g_session;              // start, stop and refresh; never held across a reading
static int g_users = 0;                   // initialised Nvml objects
static bool g_up = false;                 // the library holds our one nvmlInit
static std::atomic<bool> g_stale{false};
static std::atomic<ULONGLONG> g_stale_since{0};
// Per card (bit = index): the call has answered with a reading in this session.
static std::atomic<unsigned> g_limit_worked{0}, g_fan_worked{0};

static bool gone(nvmlReturn_t status) {
    return status == NVML_ERROR_GPU_IS_LOST || status == NVML_ERROR_RESET_REQUIRED || status == NVML_ERROR_UNKNOWN;
}

// The two calls that are safe on a card that is gone, for one card. False:
// one that worked before now says the card is gone.
static bool card_there(unsigned index, nvmlDevice_t dev) {
    const unsigned bit = index < 32 ? 1u << index : 0;
    unsigned v = 0;
    if (p_powerlimit) {
        const nvmlReturn_t status = p_powerlimit(dev, &v);
        if (status == NVML_SUCCESS) g_limit_worked |= bit;
        else if ((g_limit_worked & bit) && gone(status)) return false;
    }
    if (p_fan) {
        const nvmlReturn_t status = p_fan(dev, &v);
        if (status == NVML_SUCCESS) g_fan_worked |= bit;
        else if ((g_fan_worked & bit) && gone(status)) return false;
    }
    return true;
}

// g_session held. Stops the stale session and starts a new one; it counts
// only when every card that answered before answers again.
static bool refresh_locked() {
    if (!g_stale) return true;
    if (g_abandoned || !p_init) return false;   // the session cannot be stopped any more; the app restarts
    if (GetTickCount64() - g_stale_since < g_refresh_wait_ms) return false;
    const unsigned cards = g_limit_worked | g_fan_worked;
    if (g_up && p_shutdown) p_shutdown();
    g_up = false;
    g_stale_since = GetTickCount64();   // for when this attempt came too early
    if (p_init() != NVML_SUCCESS) return false;
    g_up = true;
    for (unsigned index = 0; index < 32; ++index) {
        if (!(cards & (1u << index))) continue;
        nvmlDevice_t dev = nullptr;
        if (!p_byIndex || p_byIndex(index, &dev) != NVML_SUCCESS || !card_there(index, dev)) return false;
    }
    g_stale = false;
    return true;
}

// The handle every call on a card starts with. False: no call may be made
// now, because the object is not initialised, the card does not answer, or
// the session is stale and could not be refreshed yet.
static bool device(bool inited, unsigned index, nvmlDevice_t* dev) {
    if (!inited) return false;
    if (g_stale) {
        const std::lock_guard<std::mutex> lock(g_session);
        if (!refresh_locked()) return false;
    }
    if (p_byIndex(index, dev) != NVML_SUCCESS) return false;
    if (card_there(index, *dev)) return true;
    if (!g_stale.exchange(true)) g_stale_since = GetTickCount64();
    return false;
}

// g_session held.
static bool start_locked() {
    if (g_up && g_stale && !g_abandoned && !refresh_locked()) return false;
    if (!g_up) {
        if (p_init() != NVML_SUCCESS) return false;
        g_up = true;
        g_stale = false;
        g_limit_worked = 0;
        g_fan_worked = 0;
    }
    ++g_users;
    return true;
}

bool Nvml::Init(const Fake& fake) {
    const std::lock_guard<std::mutex> lock(g_session);
    p_init = fake.init;
    p_shutdown = fake.shutdown;
    p_byIndex = fake.by_index;
    p_powerlimit = fake.power_limit;
    p_fan = fake.fan;
    p_clock = fake.clock;
    p_temp = fake.temperature;
    p_temp_threshold = fake.temp_threshold;
    p_pl_default = fake.power_default;
    p_pl_constraints = fake.power_constraints;
    p_pl_set = fake.power_set;
    g_refresh_wait_ms = fake.refresh_wait_ms;
    inited_ = start_locked();
    return inited_;
}

std::optional<LibraryStamp> nvml_library_stamp() {
    wchar_t dir[MAX_PATH];
    const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return std::nullopt;
    const std::wstring path = std::wstring(dir) + L"\\nvml.dll";
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return std::nullopt;
    LibraryStamp s;
    s.write_time = (static_cast<unsigned long long>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
    s.size = (static_cast<unsigned long long>(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
    return s;
}

bool Nvml::Init() {
    // System32 only: gao runs elevated at logon, and the exe's own folder
    // must never be able to supply this DLL.
    HMODULE h = LoadLibraryExA("nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) { error_ = "could not load nvml.dll"; return false; }
    lib_ = h;
    p_init       = (fn_init)GetProcAddress(h, "nvmlInit_v2");
    p_shutdown   = (fn_shutdown)GetProcAddress(h, "nvmlShutdown");
    p_count      = (fn_count)GetProcAddress(h, "nvmlDeviceGetCount_v2");
    p_byIndex    = (fn_byIndex)GetProcAddress(h, "nvmlDeviceGetHandleByIndex_v2");
    p_clock      = (fn_clock)GetProcAddress(h, "nvmlDeviceGetClockInfo");
    p_temp       = (fn_temp)GetProcAddress(h, "nvmlDeviceGetTemperature");
    p_temp_threshold = (fn_temp)GetProcAddress(h, "nvmlDeviceGetTemperatureThreshold");
    p_power      = (fn_power)GetProcAddress(h, "nvmlDeviceGetPowerUsage");
    p_powerlimit = (fn_powerlimit)GetProcAddress(h, "nvmlDeviceGetPowerManagementLimit");
    p_fan        = (fn_fan)GetProcAddress(h, "nvmlDeviceGetFanSpeed");
    p_pl_default     = (fn_pl_default)GetProcAddress(h, "nvmlDeviceGetPowerManagementDefaultLimit");
    p_pl_constraints = (fn_pl_constraints)GetProcAddress(h, "nvmlDeviceGetPowerManagementLimitConstraints");
    p_pl_set         = (fn_pl_set)GetProcAddress(h, "nvmlDeviceSetPowerManagementLimit");
    p_driver = (fn_driver)GetProcAddress(h, "nvmlSystemGetDriverVersion");
    p_uuid = (fn_uuid)GetProcAddress(h, "nvmlDeviceGetUUID");
    p_fan_count   = (fn_fan_count)GetProcAddress(h, "nvmlDeviceGetNumFans");
    p_fan_range   = (fn_fan_range)GetProcAddress(h, "nvmlDeviceGetMinMaxFanSpeed");
    p_fan_set     = (fn_fan_set)GetProcAddress(h, "nvmlDeviceSetFanSpeed_v2");
    p_fan_default = (fn_fan_default)GetProcAddress(h, "nvmlDeviceSetDefaultFanSpeed_v2");
    p_fan_target  = (fn_fan_get)GetProcAddress(h, "nvmlDeviceGetTargetFanSpeed");
    p_fan_policy  = (fn_fan_get)GetProcAddress(h, "nvmlDeviceGetFanControlPolicy_v2");
    p_fan_speed   = (fn_fan_get)GetProcAddress(h, "nvmlDeviceGetFanSpeed_v2");
    if (!p_init || !p_byIndex) { error_ = "required NVML entry points not found"; return false; }
    const std::lock_guard<std::mutex> lock(g_session);
    const bool stale = g_stale;
    inited_ = start_locked();
    if (!inited_) error_ = stale ? "the card has not come back after a driver reset" : "nvmlInit_v2 failed";
    return inited_;
}

int Nvml::DeviceCount() {
    // -1 means "not ready" (not initialized, or the query failed) and is
    // never conflated with a genuine zero-device result, mirroring the
    // fan_pct sentinel convention in Telemetry. Error() carries the reason.
    if (!inited_) { error_ = "NVML not initialized"; return -1; }
    if (!p_count) { error_ = "nvmlDeviceGetCount_v2 not available"; return -1; }
    unsigned n = 0;
    if (p_count(&n) != NVML_SUCCESS) { error_ = "nvmlDeviceGetCount_v2 failed"; return -1; }
    return static_cast<int>(n);
}

Telemetry Nvml::Read(unsigned index) {
    Telemetry t;
    nvmlDevice_t dev = nullptr;
    if (!device(inited_, index, &dev)) return t;
    unsigned v = 0;
    // Every field below stays at its -1 default (its "unknown" sentinel)
    // unless the driver actually reports a reading: a missing symbol or a
    // non-zero status must never be read as 0, since 0 is itself a real
    // value for several of these (an idle card's fan, a card at its thermal
    // floor). core_ok/temp_ok track the two readings the search depends on,
    // for t.ok below.
    bool core_ok = false;
    bool temp_ok = false;
    if (p_clock && p_clock(dev, /*GRAPHICS*/0, &v) == NVML_SUCCESS) { t.core_mhz = static_cast<int>(v); core_ok = true; }
    if (p_clock && p_clock(dev, /*MEM*/2, &v) == NVML_SUCCESS)      t.mem_mhz = static_cast<int>(v);
    if (p_temp && p_temp(dev, /*GPU*/0, &v) == NVML_SUCCESS)        { t.temp_c = static_cast<int>(v); temp_ok = true; }
    if (p_power && p_power(dev, &v) == NVML_SUCCESS)                t.power_w = static_cast<int>(v / 1000);
    if (p_powerlimit && p_powerlimit(dev, &v) == NVML_SUCCESS)      t.power_limit_w = static_cast<int>(v / 1000);
    if (p_fan && p_fan(dev, &v) == NVML_SUCCESS) t.fan_pct = static_cast<int>(v);
    // A device handle alone is not proof the readings this app relies on
    // (the thermal abort, the fan-curve search) are real, rather than a
    // failed call masquerading as a plausible zero. mem/power/fan may still
    // be -1 (unknown) with ok == true; callers check those individually.
    t.ok = core_ok && temp_ok;
    return t;
}

std::optional<std::pair<int, int>> Nvml::PowerLimitRangePct(unsigned index) {
    nvmlDevice_t dev = nullptr;
    unsigned def = 0, lo = 0, hi = 0;
    if (!device(inited_, index, &dev)) { error_ = "NVML device not available"; return std::nullopt; }
    if (!p_pl_default || p_pl_default(dev, &def) != NVML_SUCCESS || def == 0) {
        error_ = "nvmlDeviceGetPowerManagementDefaultLimit failed"; return std::nullopt;
    }
    if (!p_pl_constraints || p_pl_constraints(dev, &lo, &hi) != NVML_SUCCESS) {
        error_ = "nvmlDeviceGetPowerManagementLimitConstraints failed"; return std::nullopt;
    }
    // Round inward so every percent in the range is actually settable.
    const int min_pct = static_cast<int>((static_cast<unsigned long long>(lo) * 100 + def - 1) / def);
    const int max_pct = static_cast<int>(static_cast<unsigned long long>(hi) * 100 / def);
    return std::make_pair(min_pct, max_pct);
}

bool Nvml::SetPowerLimitPct(unsigned index, int pct) {
    nvmlDevice_t dev = nullptr;
    unsigned def = 0, now = 0;
    // Every failure says the step, the driver's status and the limits it is
    // about: on a card that refuses the write (some laptop cards do) nothing
    // else tells why a run could not start (issue #110).
    auto fail = [&](const std::string& why) { error_ = "power limit: " + why; return false; };
    if (!device(inited_, index, &dev)) return fail("NVML device not available");
    const nvmlReturn_t default_rc = p_pl_default ? p_pl_default(dev, &def) : NVML_ERROR_FUNCTION_NOT_FOUND;
    if (default_rc != NVML_SUCCESS) return fail("the default could not be read, " + nvml_status_text(default_rc));
    if (def == 0) return fail("the driver reports a default of 0 W");
    const unsigned target = static_cast<unsigned>(static_cast<unsigned long long>(def) * pct / 100);
    const std::string wanted = (pct == 100 ? "default " : "wanted ") + watts(target);
    auto close_enough = [&](unsigned mw) {
        const long long diff = static_cast<long long>(mw) - static_cast<long long>(target);
        return (diff < 0 ? -diff : diff) <= def / 100;
    };
    // Already there: no write. Some cards report constraints but refuse the
    // set call; without this, resetting to a default they already have
    // would fail and block every run.
    const bool now_known = p_powerlimit && p_powerlimit(dev, &now) == NVML_SUCCESS;
    if (now_known && close_enough(now)) return true;
    const nvmlReturn_t set_rc = p_pl_set ? p_pl_set(dev, target) : NVML_ERROR_FUNCTION_NOT_FOUND;
    if (set_rc != NVML_SUCCESS)
        return fail("write refused, " + nvml_status_text(set_rc) + ", " + (now_known ? "now " + watts(now) + ", " : std::string()) + wanted);
    // Never trust the return code: read the limit back.
    const nvmlReturn_t back_rc = p_powerlimit ? p_powerlimit(dev, &now) : NVML_ERROR_FUNCTION_NOT_FOUND;
    if (back_rc != NVML_SUCCESS) return fail("written, but it could not be read back, " + nvml_status_text(back_rc) + ", " + wanted);
    if (!close_enough(now)) return fail("written, but it reads back " + watts(now) + ", " + wanted);
    return true;
}

std::string Nvml::DriverVersion() {
    char buf[96] = {};
    if (!inited_ || !p_driver || p_driver(buf, sizeof(buf)) != NVML_SUCCESS) {
        error_ = "nvmlSystemGetDriverVersion failed";
        return {};
    }
    return buf;
}

std::optional<int> Nvml::PowerLimitPct(unsigned index) {
    nvmlDevice_t dev = nullptr;
    unsigned def = 0, now = 0;
    if (!device(inited_, index, &dev)) return std::nullopt;
    if (!p_pl_default || p_pl_default(dev, &def) != NVML_SUCCESS || def == 0) return std::nullopt;
    if (!p_powerlimit || p_powerlimit(dev, &now) != NVML_SUCCESS) return std::nullopt;
    return static_cast<int>((static_cast<unsigned long long>(now) * 100 + def / 2) / def);
}

std::optional<int> Nvml::TempTarget(unsigned index) {
    constexpr int kAcousticCurr = 5;   // NVML_TEMPERATURE_THRESHOLD_ACOUSTIC_CURR: the target in force now
    nvmlDevice_t dev = nullptr;
    unsigned c = 0;
    if (!p_temp_threshold || !device(inited_, index, &dev) || p_temp_threshold(dev, kAcousticCurr, &c) != NVML_SUCCESS)
        return std::nullopt;
    // What can be a limit at all: the reference RTX 4070 lets it be set from 65 to 88 C.
    if (c < 40 || c > 110) return std::nullopt;
    return static_cast<int>(c);
}

std::string Nvml::GpuUuid(unsigned index) {
    nvmlDevice_t dev = nullptr;
    char buf[96] = {};
    if (!p_uuid || !device(inited_, index, &dev) || p_uuid(dev, buf, sizeof(buf)) != NVML_SUCCESS) {
        error_ = "nvmlDeviceGetUUID failed";
        return {};
    }
    return buf;
}

Nvml::~Nvml() {
    if (g_abandoned) return;   // see Abandon(): nvmlShutdown would never return
    if (inited_) {
        const std::lock_guard<std::mutex> lock(g_session);
        if (--g_users == 0 && g_up) {   // the last one out stops the session
            if (p_shutdown) p_shutdown();
            g_up = false;
        }
    }
    if (lib_) FreeLibrary((HMODULE)lib_);
}

int Nvml::FanCount(unsigned index) {
    nvmlDevice_t dev = nullptr;
    unsigned n = 0;
    if (!p_fan_count || !device(inited_, index, &dev) || p_fan_count(dev, &n) != NVML_SUCCESS) return 0;
    return static_cast<int>(n);
}

std::optional<std::pair<int, int>> Nvml::FanRangePct(unsigned index) {
    nvmlDevice_t dev = nullptr;
    unsigned lo = 0, hi = 0;
    if (!p_fan_range || !device(inited_, index, &dev) || p_fan_range(dev, &lo, &hi) != NVML_SUCCESS)
        return std::nullopt;
    return std::make_pair(static_cast<int>(lo), static_cast<int>(hi));
}

bool Nvml::SetFanPct(unsigned index, int pct) {
    nvmlDevice_t dev = nullptr;
    const int fans = FanCount(index);
    if (fans == 0 || !p_fan_set || !p_fan_target || !device(inited_, index, &dev)) {
        error_ = "fan control not available"; return false;
    }
    for (unsigned f = 0; f < static_cast<unsigned>(fans); ++f)
        if (p_fan_set(dev, f, static_cast<unsigned>(pct)) != NVML_SUCCESS) {
            error_ = "nvmlDeviceSetFanSpeed_v2 failed (elevated?)"; return false;
        }
    // Never trust the return code: read every fan's target back.
    for (unsigned f = 0; f < static_cast<unsigned>(fans); ++f) {
        unsigned target = 0;
        if (p_fan_target(dev, f, &target) != NVML_SUCCESS || static_cast<int>(target) != pct) {
            error_ = "fan " + std::to_string(f) + " target read back " + std::to_string(target) + " %, requested " +
                     std::to_string(pct) + " %";
            return false;
        }
    }
    return true;
}

bool Nvml::SetFanAuto(unsigned index) {
    nvmlDevice_t dev = nullptr;
    const int fans = FanCount(index);
    if (fans == 0 || !p_fan_default || !p_fan_policy || !device(inited_, index, &dev)) {
        error_ = "fan control not available"; return false;
    }
    bool ok = true;
    for (unsigned f = 0; f < static_cast<unsigned>(fans); ++f) {   // every fan, even after one fails
        unsigned policy = kFanPolicyManual;
        if (p_fan_default(dev, f) != NVML_SUCCESS || p_fan_policy(dev, f, &policy) != NVML_SUCCESS || policy != kFanPolicyAuto) {
            error_ = "fan " + std::to_string(f) + " did not return to driver control";
            ok = false;
        }
    }
    return ok;
}

std::optional<FanReading> Nvml::ReadFan(unsigned index) {
    nvmlDevice_t dev = nullptr;
    unsigned policy = 0, target = 0;
    if (!p_fan_policy || !p_fan_target || !device(inited_, index, &dev)) return std::nullopt;
    if (p_fan_policy(dev, 0, &policy) != NVML_SUCCESS || p_fan_target(dev, 0, &target) != NVML_SUCCESS) return std::nullopt;
    // The slowest fan: one stalled fan is enough to call the speed too low.
    int speed = -1;
    const int fans = FanCount(index);
    for (unsigned f = 0; p_fan_speed && f < static_cast<unsigned>(fans); ++f) {
        unsigned s = 0;
        if (p_fan_speed(dev, f, &s) != NVML_SUCCESS) { speed = -1; break; }
        speed = speed < 0 ? static_cast<int>(s) : (std::min)(speed, static_cast<int>(s));
    }
    return FanReading{policy == kFanPolicyManual, static_cast<int>(target), speed};
}

}
