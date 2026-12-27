#include "hw/gpu_control.hpp"
#include "core/vf_curve.hpp"
#include <memory>

namespace gao {

bool remove_curve_shape(Nvapi& nvapi, unsigned gpu, std::string* why) {
    std::string refused;   // what the driver answered to a write it did not accept
    GpuControl curve;
    curve.read_vf_curve = [&nvapi, gpu] { return nvapi.ReadVfCurve(gpu); };
    curve.write_vf_offsets = [&](const std::vector<VfOffset>& offsets) {
        const bool ok = nvapi.WriteVfRawOffsets(gpu, offsets);
        if (!ok) refused = nvapi.Error();
        return ok;
    };
    if (remove_vf_shape(curve, why)) return true;
    if (why && !refused.empty()) *why += " (" + refused + ")";
    return false;
}

// Wires the two drivers into the single struct core code sees. Callbacks the
// hardware cannot support are left empty on purpose, so callers can tell.
GpuControl make_gpu_control(Nvml& nvml, Nvapi& nvapi, unsigned gpu) {
    GpuControl c;
    c.read = [&nvml, gpu] { return nvml.Read(gpu); };
    c.set_core_offset = [&nvapi, gpu](int mhz) { return nvapi.SetCoreOffsetMhz(gpu, mhz); };
    c.set_mem_offset = [&nvapi, gpu](int mhz) { return nvapi.SetMemOffsetMhz(gpu, mhz); };
    const bool power = nvml.PowerLimitRangePct(gpu).has_value();
    if (power) {
        c.set_power_limit = [&nvml, gpu](int pct) { return nvml.SetPowerLimitPct(gpu, pct); };
        // {0, 0} when the query fails later on; the power step skips such a range.
        c.power_limit_range_pct = [&nvml, gpu] { return nvml.PowerLimitRangePct(gpu).value_or(std::pair{0, 0}); };
    }
    c.read_vf_curve = [&nvapi, gpu] { return nvapi.ReadVfCurve(gpu); };
    c.write_vf_offsets = [&nvapi, gpu](const std::vector<VfOffset>& offsets) { return nvapi.WriteVfRawOffsets(gpu, offsets); };
    // Stock = the built-in voltage/frequency curve, offsets 0 and, where the
    // card allows it, the default power limit. A plain core offset is the
    // same offset on every point of the curve and goes with the offset reset,
    // as it always did; only a shape (a flat top) is zeroed first, and only
    // then does the curve add a write, or a way to fail, to a reset.
    //
    // Every step is tried whatever the one before it did, and each one that
    // failed is kept with what the driver said, for stock_failure: "could not
    // set the card to stock" alone does not tell which write a card refused
    // (issue #110).
    const auto failure = std::make_shared<std::string>();
    c.reset_to_stock = [&nvapi, &nvml, gpu, power, failure] {
        failure->clear();
        auto failed = [&](const std::string& why) { *failure += (failure->empty() ? "" : "; ") + why; };
        std::string why;
        if (!remove_curve_shape(nvapi, gpu, &why)) failed(why);
        if (!nvapi.ResetOffsets(gpu)) failed(nvapi.Error());
        if (power && !nvml.SetPowerLimitPct(gpu, 100)) failed(nvml.Error());
        return failure->empty();
    };
    c.stock_failure = [failure] { return *failure; };
    // What is applied right now, straight from the driver. A card without
    // power control counts as 100 %.
    c.read_applied = [&nvapi, &nvml, gpu, power]() -> std::optional<AppliedState> {
        const auto offsets = nvapi.ReadOffsetsMhz(gpu);
        if (!offsets) return std::nullopt;
        const auto pct = power ? nvml.PowerLimitPct(gpu) : std::optional<int>(100);
        if (!pct) return std::nullopt;
        return AppliedState{offsets->first, offsets->second, *pct};
    };
    // The offset ranges the driver reports, verified against another tool in
    // hardware check 45. core/search still runs them through plausible_range.
    c.clock_offset_range_mhz = [&nvapi, gpu] { return nvapi.ReadOffsetRangesMhz(gpu); };
    c.temp_target_c = nvml.TempTarget(gpu).value_or(0);
    c.temp_target_default_c = nvapi.TempTargetDefaultC(gpu).value_or(0);
    // Fans: only when NVML reports some and a manual range. Empty otherwise,
    // so core code can tell the card has no fan control.
    if (nvml.FanCount(gpu) > 0) {
        if (const auto range = nvml.FanRangePct(gpu)) {
            c.fan_min_pct = range->first;
            c.set_fan_pct = [&nvml, gpu](int pct) { return nvml.SetFanPct(gpu, pct); };
            c.set_fan_auto = [&nvml, gpu] { return nvml.SetFanAuto(gpu); };
            c.read_fan = [&nvml, gpu] { return nvml.ReadFan(gpu); };
        }
    }
    return c;
}

}
