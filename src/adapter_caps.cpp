#include "adapter_caps.h"

#include <cstdio>

namespace acdb {

std::string LuidText(const LUID& luid) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%08lX:%08lX", static_cast<unsigned long>(luid.HighPart),
                  static_cast<unsigned long>(luid.LowPart));
    return buf;
}

}  // namespace acdb
