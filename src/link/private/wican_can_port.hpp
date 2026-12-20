#pragma once

#include "private/can_port.hpp"

#include <string_view>

namespace med9::link_private {

// Endpoint ids of the WiCAN host carry this prefix ("wican:<host>:<port>").
inline constexpr std::string_view kWicanEndpointPrefix = "wican:";

// Probes the WiCAN Pro's J2534 TCP server (port 6809) for reachable endpoints
// and opens a CanPort on it.  While a port is open the active endpoint stays
// visible to probe() without opening a second TCP connection (the WiCAN
// serves one tester at a time and queues another).
//
// Endpoints: MED9_WICAN_HOST (optional; "host" or "host:port") overrides the
// defaults 192.168.82.1 (USB cable, network mode) and 192.168.80.1 (WiCAN's
// WiFi access point); MED9_WICAN_PORT overrides the port (6809).
[[nodiscard]] LinkHost make_wican_host();

// Merges two hosts into one picker: primary choices first, then secondary.
// open() routes ids that start with secondary_prefix to secondary.
[[nodiscard]] LinkHost merge_hosts(LinkHost primary,
                                   LinkHost secondary,
                                   std::string_view secondary_prefix);

// The default Link host: native OpenPort 2.0 plus the WiCAN Pro TCP transport.
[[nodiscard]] LinkHost make_link_host();

} // namespace med9::link_private
