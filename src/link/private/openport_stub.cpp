// Fallback link backend for builds without the third_party/openport2 submodule
// (CMake option MED9_BUILD_OPENPORT=OFF, or the submodule is absent).
//
// It provides the same two symbols the OpenPort backend exports to the rest of
// the link layer — echo_ring_take() and make_openport_host() — but the host
// reports no OpenPort cable.  The WiCAN Pro TCP transport (wican_can_port.cpp)
// is unaffected and is the only adapter in such a build.
//
// The OpenPort-specific test hooks (OpenPortTestAccess::wrap_openport_device /
// open_openport_for_test) are not defined here; they are only referenced by the
// test targets, which require the real openport2 backend.

#include "private/can_port.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <span>
#include <string_view>

namespace med9::link_private {

bool echo_ring_take(
    std::deque<CanFrame>& ring,
    std::uint32_t can_id,
    std::span<const std::uint8_t> data) {
    const auto it = std::find_if(ring.begin(), ring.end(), [&](const CanFrame& rec) {
        if (rec.can_id != can_id || data.size() < rec.data.size()) {
            return false;
        }
        // Only exact-length echoes or DLC-8 zero-padded echoes match.
        if (data.size() != rec.data.size() && data.size() != 8U) {
            return false;
        }
        if (!std::equal(rec.data.begin(), rec.data.end(), data.begin())) {
            return false;
        }
        const auto tail = data.subspan(rec.data.size());
        return std::all_of(tail.begin(), tail.end(), [](std::uint8_t b) { return b == 0U; });
    });
    if (it == ring.end()) {
        return false;
    }
    ring.erase(it);
    return true;
}

LinkHost make_openport_host() {
    LinkHost host;
    host.probe = []() -> HostProbe {
        HostProbe out;
        out.health = LinkHealth::Searching;
        out.guidance = "OpenPort 2.0 support is not built in (openport2 submodule missing).";
        return out;
    };
    host.open = [](std::string_view) -> HostOpenResult {
        HostOpenResult out;
        out.health = LinkHealth::Searching;
        out.error = Error::device_open("OpenPort 2.0 support is not built in");
        out.guidance = "OpenPort 2.0 support is not built in (openport2 submodule missing).";
        return out;
    };
    host.open_cancellable = [](std::string_view,
                               const std::atomic<bool>*) -> HostOpenResult {
        HostOpenResult out;
        out.health = LinkHealth::Searching;
        out.error = Error::device_open("OpenPort 2.0 support is not built in");
        out.guidance = "OpenPort 2.0 support is not built in (openport2 submodule missing).";
        return out;
    };
    return host;
}

} // namespace med9::link_private
