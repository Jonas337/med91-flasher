#pragma once

#include "private/can_port.hpp"
#include "private/j2534_api.hpp"

#include <functional>
#include <memory>

namespace med9::link_private {

// PassThruOpen, PassThruConnect(CAN, 500k), pass-all filter, loopback off, receive buffer cleared.
// `unload` runs after the last PassThru call.
[[nodiscard]] HostOpenResult open_j2534_session(const J2534Functions& api, std::function<void()> unload);

} // namespace med9::link_private
