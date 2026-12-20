#pragma once

namespace med9 {

// Display name of the raw-CAN adapter this build talks to.
//
// CMake defines MED9_WICAN_ONLY when MED9_BUILD_OPENPORT=OFF (no openport2
// submodule / WiCAN-only build).  The GUI then names the WiCAN Pro everywhere
// instead of the OpenPort 2.0.
[[nodiscard]] inline constexpr const char* adapter_display_name() noexcept {
#ifdef MED9_WICAN_ONLY
    return "WiCAN Pro";
#else
    return "OpenPort 2.0";
#endif
}

} // namespace med9
