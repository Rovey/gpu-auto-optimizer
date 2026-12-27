#include "hw/nvapi.hpp"
#include "core/vf_curve.hpp"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstring>

namespace gao {

namespace {

// QueryInterface ids. Proven against this hardware by the project's Python
// implementation (src/backends/nvapi.py, tag v0.9-python) -- see task-5-brief.md.
constexpr unsigned kInitializeId       = 0x0150E828;
// Was 0x0D22BDD7 (a digit-shifted typo the prior Python implementation
// carried for months without noticing, because a failed NvAPI_Unload is
// silent -- nothing reads its return value). The task brief that flagged
// this bug named 0xD22BDD7F as the fix; a standalone read-only probe
// (nvapi_QueryInterface with no other calls, then a harmless
// Initialize->Unload cycle) showed that value ALSO resolves to null, while
// 0xD22BDD7E resolves to a real function pointer that returns NVAPI_OK when
// called right after NvAPI_Initialize(). 0xD22BDD7E also matches
// arcnmx/nvapi-rs's id table (sys/src/nvid.rs) independently of the probe,
// so it is used here instead of the brief's stated value.
constexpr unsigned kUnloadId           = 0xD22BDD7E;
constexpr unsigned kEnumPhysicalGpusId = 0xE5AC921F;
constexpr unsigned kGetPstates20Id     = 0x6FF81213;
constexpr unsigned kSetPstates20Id     = 0x0F4DAE6B;

// NV_GPU_PERF_PSTATES20_INFO, V2. Whole-buffer size and the version tag that
// must be written into the buffer before every GET and SET call.
constexpr int kBufferSize = 7416;
constexpr unsigned kVersionV2 = kBufferSize | (2u << 16);  // 0x00021CF8

// Byte offsets into the buffer. version/editable/numPstates are the header;
// the two deltas sit inside the P0 entry. All of this is undocumented by
// NVIDIA and comes from the same proven Python source as the ids above.
constexpr int kOffVersion = 0;      // uint32
constexpr int kOffEditable = 4;     // uint32 -- must be 1 or SET is a no-op
constexpr int kOffNumPstates = 8;   // uint32 -- 1 restricts the SET to P0
constexpr int kOffCoreDelta = 40;   // int32, kHz
constexpr int kOffMemDelta = 84;    // int32, kHz
// The public NV_GPU_PERF_PSTATES20_PARAM_DELTA is {value, valueRange.min,
// valueRange.max}, which puts each range right behind its delta. Unlike the
// deltas, these offsets were not proven by the Python implementation; they
// hold only as far as docs/hardware-checks.md check 45 says they do.
constexpr int kOffCoreDeltaMin = 44;   // int32, kHz
constexpr int kOffCoreDeltaMax = 48;   // int32, kHz
constexpr int kOffMemDeltaMin = 88;    // int32, kHz
constexpr int kOffMemDeltaMax = 92;    // int32, kHz

constexpr int kToleranceKhz = 1000;
constexpr unsigned kMaxPhysicalGpus = 64;  // NVAPI_MAX_PHYSICAL_GPUS

using nvapi_status_t = int;
constexpr nvapi_status_t kNvapiOk = 0;

typedef void* (*fn_query)(unsigned);
typedef nvapi_status_t (*fn_initialize)();
typedef nvapi_status_t (*fn_unload)();
typedef nvapi_status_t (*fn_enum)(void**, unsigned*);
typedef nvapi_status_t (*fn_get_pstates20)(void*, void*);
typedef nvapi_status_t (*fn_set_pstates20)(void*, void*);

void PutU32(unsigned char* buf, int offset, unsigned value) {
    std::memcpy(buf + offset, &value, sizeof(value));
}

int GetI32(const unsigned char* buf, int offset) {
    int value = 0;
    std::memcpy(&value, buf + offset, sizeof(value));
    return value;
}

}  // namespace

void* Nvapi::QueryFn(unsigned id) {
    if (!query_) return nullptr;
    return ((fn_query)query_)(id);
}

bool Nvapi::Init() {
    // System32 only, as for nvml.dll: never from the exe's own folder.
    HMODULE h = LoadLibraryExA("nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) { error_ = "could not load nvapi64.dll"; return false; }
    lib_ = h;

    query_ = (void*)GetProcAddress(h, "nvapi_QueryInterface");
    if (!query_) { error_ = "nvapi_QueryInterface not found in nvapi64.dll"; return false; }

    auto initialize = (fn_initialize)QueryFn(kInitializeId);
    if (!initialize) { error_ = "NvAPI_Initialize: nvapi_QueryInterface returned null"; return false; }
    if (initialize() != kNvapiOk) { error_ = "NvAPI_Initialize failed"; return false; }
    inited_ = true;  // NvAPI_Unload is now required from the destructor, even if the rest of Init() fails below.

    auto enum_gpus = (fn_enum)QueryFn(kEnumPhysicalGpusId);
    if (!enum_gpus) { error_ = "NvAPI_EnumPhysicalGPUs: nvapi_QueryInterface returned null"; return false; }

    void* handles[kMaxPhysicalGpus] = {};
    unsigned count = 0;
    if (enum_gpus(handles, &count) != kNvapiOk) { error_ = "NvAPI_EnumPhysicalGPUs failed"; return false; }

    gpus_.assign(handles, handles + count);
    if (gpus_.empty()) { error_ = "NvAPI_EnumPhysicalGPUs returned no GPUs"; return false; }
    vf_units_.assign(gpus_.size(), 0);

    return true;
}

std::string nvapi_status_text(int status) {
    const char* meaning = status == -3     ? "no implementation"
                          : status == -5   ? "invalid argument"
                          : status == -9   ? "incompatible struct version"
                          : status == -104 ? "not supported"
                          : status == -137 ? "needs administrator rights"
                                           : nullptr;
    return "NVAPI error " + std::to_string(status) + (meaning ? " (" + std::string(meaning) + ")" : std::string());
}

void* Nvapi::GpuHandle(unsigned gpu) {
    if (!inited_) { error_ = "NVAPI not initialized"; return nullptr; }
    if (gpu >= gpus_.size()) { error_ = "GPU index out of range"; return nullptr; }
    return gpus_[gpu];
}

bool Nvapi::GetPstates20(unsigned gpu, unsigned char* buf) {
    void* handle = GpuHandle(gpu);
    if (!handle) return false;  // error_ set by GpuHandle

    auto get_pstates20 = (fn_get_pstates20)QueryFn(kGetPstates20Id);
    if (!get_pstates20) { error_ = "NvAPI_GPU_GetPstates20: nvapi_QueryInterface returned null"; return false; }

    std::memset(buf, 0, kBufferSize);
    PutU32(buf, kOffVersion, kVersionV2);  // the driver requires the version tag pre-set on entry
    const nvapi_status_t rc = get_pstates20(handle, buf);
    if (rc != kNvapiOk) { error_ = "NvAPI_GPU_GetPstates20: " + nvapi_status_text(rc); return false; }
    return true;
}

std::optional<std::pair<int, int>> Nvapi::ReadOffsetsMhz(unsigned gpu) {
    unsigned char buf[kBufferSize];
    if (!GetPstates20(gpu, buf)) return std::nullopt;  // error_ set by GetPstates20
    return std::make_pair(GetI32(buf, kOffCoreDelta) / 1000, GetI32(buf, kOffMemDelta) / 1000);
}

std::optional<ClockOffsetRanges> Nvapi::ReadOffsetRangesMhz(unsigned gpu) {
    unsigned char buf[kBufferSize];
    if (!GetPstates20(gpu, buf)) return std::nullopt;  // error_ set by GetPstates20
    ClockOffsetRanges r;
    r.core = {GetI32(buf, kOffCoreDeltaMin) / 1000, GetI32(buf, kOffCoreDeltaMax) / 1000};
    r.mem = {GetI32(buf, kOffMemDeltaMin) / 1000, GetI32(buf, kOffMemDeltaMax) / 1000};
    return r;
}

bool Nvapi::SetDeltaKhz(unsigned gpu, int offset_bytes, int khz) {
    // Every failure names the offset, the step and the driver's status: a
    // reset to stock writes both offsets, and a run shows what this says.
    auto fail = [&](const std::string& why) {
        error_ = (offset_bytes == kOffCoreDelta ? "core offset: " : "memory offset: ") + why;
        return false;
    };
    void* handle = GpuHandle(gpu);
    if (!handle) return fail(error_);  // GpuHandle said why

    unsigned char buf[kBufferSize];
    if (!GetPstates20(gpu, buf)) return fail(error_);  // GetPstates20 said why; buf holds the current state otherwise

    auto set_pstates20 = (fn_set_pstates20)QueryFn(kSetPstates20Id);
    if (!set_pstates20) return fail("NvAPI_GPU_SetPstates20: nvapi_QueryInterface returned null");

    // Minimal SET: restrict the edit to P0 and mark it editable. This is the
    // technique already proven on this hardware; without it the driver can
    // accept the call and report success while leaving the delta untouched.
    PutU32(buf, kOffVersion, kVersionV2);
    PutU32(buf, kOffEditable, 1);
    PutU32(buf, kOffNumPstates, 1);
    PutU32(buf, offset_bytes, static_cast<unsigned>(khz));  // int32 stored bit-for-bit

    const nvapi_status_t rc = set_pstates20(handle, buf);
    if (rc != kNvapiOk) return fail("write refused, " + nvapi_status_text(rc));

    // NvAPI_GPU_SetPstates20 can return NVAPI_OK for a delta it did not
    // actually apply. This read-back is the only way to know whether the
    // write landed, and it is the entire reason this function exists.
    unsigned char verify_buf[kBufferSize];
    if (!GetPstates20(gpu, verify_buf)) return fail("written, but it could not be read back, " + error_);
    const int actual_khz = GetI32(verify_buf, offset_bytes);
    const int diff = actual_khz > khz ? actual_khz - khz : khz - actual_khz;
    if (diff > kToleranceKhz)
        return fail("written, but it reads back " + std::to_string(actual_khz) + " kHz, wanted " + std::to_string(khz) + " kHz");
    return true;
}

bool Nvapi::SetCoreOffsetMhz(unsigned gpu, int mhz) { return SetDeltaKhz(gpu, kOffCoreDelta, mhz * 1000); }

// ---- the voltage/frequency curve ------------------------------------------
//
// Interface ids and buffer versions as the project's Python implementation
// used them on the reference RTX 4070 (src/backends/nvapi_vfcurve.py, tag
// v0.9-python). Each buffer's first word is its size with version 1 in the
// upper half.
namespace {
constexpr unsigned kGetClockBoostMaskId = 0x507B4B59;
constexpr unsigned kGetVfpCurveId = 0x21537AD4;
constexpr unsigned kGetClockBoostTableId = 0x23F1B133;
constexpr unsigned kSetClockBoostTableId = 0x0733E009;
constexpr unsigned VfVersion(std::size_t size) { return static_cast<unsigned>(size) | (1u << 16); }
// NvAPI_GPU_GetArchInfo, a public call of nvapi.h. NV_GPU_ARCH_INFO, version
// 2: four words, the version, the architecture, the implementation and the
// revision.
constexpr unsigned kGetArchInfoId = 0xD8265D24;
constexpr std::size_t kArchInfoSize = 16;
constexpr unsigned kArchInfoVersion = static_cast<unsigned>(kArchInfoSize) | (2u << 16);
constexpr int kArchInfoArchitecture = 4;   // byte offset
}

bool Nvapi::VfCall(unsigned gpu, unsigned id, const char* name, unsigned char* buf) {
    void* handle = GpuHandle(gpu);
    if (!handle) return false;   // error_ set by GpuHandle
    auto call = (fn_get_pstates20)QueryFn(id);   // the same shape: (gpu handle, buffer)
    if (!call) { error_ = std::string(name) + ": nvapi_QueryInterface returned null"; return false; }
    const nvapi_status_t rc = call(handle, buf);
    if (rc != kNvapiOk) { error_ = std::string(name) + ": " + nvapi_status_text(rc); return false; }
    return true;
}

namespace {
// NvAPI_GPU_ClientThermalPoliciesGetInfo: undocumented, and what other tools
// read the range of their "temp limit" slider from. Read here only.
constexpr unsigned kThermalPoliciesInfoId = 0x0D258BB5;
constexpr std::size_t kThermalInfoSize = 88;   // the size driver 617.42 accepts, as version 1
constexpr int kThermalCount = 4, kThermalMin = 16, kThermalDefault = 20, kThermalMax = 24;   // byte offsets
}

std::optional<int> parse_thermal_policy_default(const unsigned char* info, const std::size_t size) {
    if (!info || size < static_cast<std::size_t>(kThermalMax) + 4) return std::nullopt;
    if (info[kThermalCount] == 0) return std::nullopt;   // no policy
    const int lo = GetI32(info, kThermalMin) / 256, def = GetI32(info, kThermalDefault) / 256, hi = GetI32(info, kThermalMax) / 256;
    if (lo < 40 || hi > 110 || def < lo || def > hi) return std::nullopt;
    return def;
}

std::optional<int> Nvapi::TempTargetDefaultC(unsigned gpu) {
    unsigned char buf[kThermalInfoSize] = {};
    PutU32(buf, 0, VfVersion(kThermalInfoSize));
    if (!VfCall(gpu, kThermalPoliciesInfoId, "ClientThermalPoliciesGetInfo", buf)) return std::nullopt;
    return parse_thermal_policy_default(buf, sizeof(buf));
}

int Nvapi::VfUnitsPerKhz(unsigned gpu) {
    if (gpu < vf_units_.size() && vf_units_[gpu] != 0) return vf_units_[gpu];
    unsigned char info[kArchInfoSize] = {};
    PutU32(info, 0, kArchInfoVersion);
    // An architecture that cannot be read is taken for one that counts in
    // kHz, as every card was before this call was made, and asked again at
    // the next read.
    if (!VfCall(gpu, kGetArchInfoId, "GetArchInfo", info)) return 1;
    const int units = vf_units_per_khz(static_cast<unsigned>(GetI32(info, kArchInfoArchitecture)));
    if (gpu < vf_units_.size()) vf_units_[gpu] = units;
    return units;
}

bool Nvapi::ReadVfBuffers(unsigned gpu, bool fill_mask, unsigned char* mask, unsigned char* status, unsigned char* control) {
    std::memset(mask, 0, kVfMaskSize);
    PutU32(mask, 0, VfVersion(kVfMaskSize));
    if (fill_mask) std::memset(mask + kVfHeaderBegin, 0xFF, 32);
    if (!VfCall(gpu, kGetClockBoostMaskId, "GetClockBoostMask", mask)) return false;
    // The other two requests name the slots they want with the mask the
    // first call answered.
    std::memset(status, 0, kVfStatusSize);
    PutU32(status, 0, VfVersion(kVfStatusSize));
    std::memcpy(status + kVfHeaderBegin, mask + kVfHeaderBegin, kVfEntries - kVfHeaderBegin);
    if (!VfCall(gpu, kGetVfpCurveId, "GetVFPCurve", status)) return false;
    std::memset(control, 0, kVfControlSize);
    PutU32(control, 0, VfVersion(kVfControlSize));
    std::memcpy(control + kVfHeaderBegin, mask + kVfHeaderBegin, kVfEntries - kVfHeaderBegin);
    return VfCall(gpu, kGetClockBoostTableId, "GetClockBoostTable", control);
}

std::optional<std::vector<VfPoint>> Nvapi::ReadVfCurve(unsigned gpu) {
    // Off the stack: 22 kB together.
    std::vector<unsigned char> mask(kVfMaskSize), status(kVfStatusSize), control(kVfControlSize);
    const int units = VfUnitsPerKhz(gpu);
    for (const bool fill_mask : {false, true}) {   // some drivers only answer when asked for every slot
        if (!ReadVfBuffers(gpu, fill_mask, mask.data(), status.data(), control.data())) continue;
        auto points = parse_vf_curve(mask.data(), status.data(), control.data(), units);
        if (!points.empty()) return points;
        error_ = "the driver reported no curve points";
    }
    return std::nullopt;   // error_ set above
}

bool Nvapi::WriteVfRawOffsets(unsigned gpu, const std::vector<VfOffset>& offsets) {
    std::vector<unsigned char> mask(kVfMaskSize), status(kVfStatusSize), control(kVfControlSize);
    bool read = false;
    for (const bool fill_mask : {false, true}) {
        if (!ReadVfBuffers(gpu, fill_mask, mask.data(), status.data(), control.data())) continue;
        if (!parse_vf_curve(mask.data(), status.data(), control.data()).empty()) { read = true; break; }
    }
    if (!read) { if (error_.empty()) error_ = "the curve could not be read before the write"; return false; }
    // The table as it is now, with only the named slots changed.
    const int units = VfUnitsPerKhz(gpu);
    for (const VfOffset& o : offsets) {
        if (o.index < 0 || o.index >= kVfSlots) { error_ = "curve slot out of range"; return false; }
        put_vf_raw_offset(control.data(), o.index, o.raw, units);
    }
    PutU32(control.data(), 0, VfVersion(kVfControlSize));
    if (!VfCall(gpu, kSetClockBoostTableId, "SetClockBoostTable", control.data())) return false;
    Sleep(100);   // the read-back that follows must see the new table
    return true;
}
bool Nvapi::SetMemOffsetMhz(unsigned gpu, int mhz) { return SetDeltaKhz(gpu, kOffMemDelta, mhz * 1000); }

bool Nvapi::ResetOffsets(unsigned gpu) {
    // Two independent verified writes rather than one combined buffer edit:
    // each still goes through SetDeltaKhz, so a driver that silently ignores
    // either half is caught exactly the same way a single-offset set is.
    //
    // Best-effort across both, deliberately: reset is the escape hatch a
    // user reaches for after something went wrong, so a failed core reset
    // must not skip the memory reset. Report failure if either failed, but
    // always attempt both, and say what each one that failed said: each
    // names its own offset.
    const bool core_ok = SetDeltaKhz(gpu, kOffCoreDelta, 0);
    const std::string core_error = error_;
    const bool mem_ok = SetDeltaKhz(gpu, kOffMemDelta, 0);
    if (core_ok && mem_ok) return true;
    if (!core_ok) error_ = mem_ok ? core_error : core_error + "; " + error_;
    return false;
}

Nvapi::~Nvapi() {
    if (inited_ && query_) {
        auto unload = (fn_unload)QueryFn(kUnloadId);
        if (unload) unload();
    }
    if (lib_) FreeLibrary((HMODULE)lib_);
}

}
