#pragma once
// Adapter identification helpers.
#include <windows.h>

#include <string>

namespace acdb {

// "HHHHHHHH:LLLLLLLL" (HighPart:LowPart), as the log prints LUIDs.
std::string LuidText(const LUID& luid);

}  // namespace acdb
