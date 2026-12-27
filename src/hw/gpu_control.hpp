#pragma once
#include "core/types.hpp"
#include "hw/nvapi.hpp"
#include "hw/nvml.hpp"

namespace gao {

// Wires the two drivers into the single struct core code sees. nvml and
// nvapi must outlive the returned GpuControl (its callbacks capture them by
// reference); both are expected to have had Init() called already.
GpuControl make_gpu_control(Nvml& nvml, Nvapi& nvapi, unsigned gpu);

// The first step of a reset to stock: a shape on the voltage/frequency curve
// (a flat top) taken off, judged by reading back. True when there was none.
// False: `why` says so, with the driver's answer to a write it refused.
bool remove_curve_shape(Nvapi& nvapi, unsigned gpu, std::string* why);

}
