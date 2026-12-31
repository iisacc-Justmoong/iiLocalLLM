#pragma once
#include <string>

#include "Hardware.h"

namespace iiLocalLLM::detail {
GpuVendor gpuVendor(const std::string& description);
void probePlatformHardware(HardwareInfo& hardware);
void probeLlamaHardware(HardwareInfo& hardware);
} // namespace iiLocalLLM::detail
