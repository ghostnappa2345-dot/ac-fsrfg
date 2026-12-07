#pragma once
// Adapter identification by PCI vendor ID, for the log and the panel.
// FidelityFX frame generation picks its own path (ML on RDNA 4, analytical on
// RDNA 2/3) inside the runtime, so no architecture guess is made here.
#include <cstdint>
#include <string>

namespace acdb {

enum class GpuVendor { Unknown, Amd, Nvidia, Intel, Other };

GpuVendor VendorFromId(uint32_t vendorId);   // 0x1002 AMD, 0x10DE NVIDIA, 0x8086 Intel
const char* VendorName(GpuVendor vendor);    // "AMD", "NVIDIA", "Intel", "other", "unknown"

// The user-mode driver version from IDXGIAdapter::CheckInterfaceSupport as
// "a.b.c.d".
std::string DriverVersionText(int64_t umdVersion);

}  // namespace acdb
