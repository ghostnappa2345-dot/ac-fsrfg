#include "gpu_info.h"

#include <cstdio>

namespace acdb {

GpuVendor VendorFromId(uint32_t vendorId) {
    switch (vendorId) {
        case 0x1002: return GpuVendor::Amd;
        case 0x10DE: return GpuVendor::Nvidia;
        case 0x8086: return GpuVendor::Intel;
        case 0: return GpuVendor::Unknown;
        default: return GpuVendor::Other;
    }
}

const char* VendorName(GpuVendor vendor) {
    switch (vendor) {
        case GpuVendor::Amd: return "AMD";
        case GpuVendor::Nvidia: return "NVIDIA";
        case GpuVendor::Intel: return "Intel";
        case GpuVendor::Other: return "other";
        case GpuVendor::Unknown: break;
    }
    return "unknown";
}

std::string DriverVersionText(int64_t umdVersion) {
    const uint64_t v = static_cast<uint64_t>(umdVersion);
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", static_cast<unsigned>((v >> 48) & 0xFFFF),
                  static_cast<unsigned>((v >> 32) & 0xFFFF), static_cast<unsigned>((v >> 16) & 0xFFFF),
                  static_cast<unsigned>(v & 0xFFFF));
    return buf;
}

}  // namespace acdb
