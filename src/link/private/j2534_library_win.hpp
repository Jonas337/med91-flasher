#pragma once

#include "private/can_port.hpp"

#include <string>

namespace med9::link_private {

// Loads a J2534 driver DLL of this process's own bitness and opens a CAN session on it.
[[nodiscard]] HostOpenResult open_j2534_dll(const std::string& dll_path);

} // namespace med9::link_private
