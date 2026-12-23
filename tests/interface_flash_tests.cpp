// A complete calibration write through each interface type, down to its own wire format, with the
// simulated ECU behind VW TP2.0 frames.

#include "checksum.hpp"
#include "flasher.hpp"
#include "link.hpp"
#include "link/private/j2534_api.hpp"
#include "link/private/j2534_can_port.hpp"
#include "link/private/openport_test_hooks.hpp"
#include "link/private/wican_can_port.hpp"
#include "sim/fake_wican.hpp"
#include "sim/firmware_ecu.hpp"
#include "sim/virtual_clock.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace lp = med9::link_private;
using med9::Bytes;

struct EcuOnCan {
    Bytes initial = Bytes(0x200000U, 0xA5U);
    med9::test::FirmwareEcu firmware{Bytes{'1', 'K', '0', '9', '0', '7', '1', '1', '5', 'J'}, 0x12345678U, initial};
    med9::test::MiniTp20Ecu tp20;

    EcuOnCan() {
        tp20.on_channel = [this] { REQUIRE(firmware.channel_setup().ok()); };
        tp20.on_kwp = [this](std::span<const std::uint8_t> kwp) {
            std::vector<Bytes> replies = {firmware.send(kwp)};
            const auto pending = [](const Bytes& r) { return r.size() == 3U && r[0] == 0x7FU && r[2] == 0x78U; };
            while (pending(replies.back())) {
                replies.push_back(firmware.recv());
            }
            return replies;
        };
    }
};

// The J2534 API is plain functions, so the mock driver needs a global to work on.
EcuOnCan* g_ecu = nullptr;
std::deque<lp::PassThruMsg> g_rx;

void transmit(const lp::PassThruMsg& msg) {
    const auto frame = lp::decode_can_msg(msg);
    REQUIRE(frame.has_value());
    for (const lp::CanFrame& reply : g_ecu->tp20.handle(frame->can_id, frame->data)) {
        lp::PassThruMsg out = lp::build_filter_msg(reply.can_id);
        std::copy(reply.data.begin(), reply.data.end(), out.data.begin() + 4);
        out.data_size = static_cast<std::uint32_t>(4U + reply.data.size());
        g_rx.push_back(out);
    }
}

lp::J2534Functions simulated_driver() {
    lp::J2534Functions api;
    api.open = [](const void*, std::uint32_t*) -> std::int32_t { return 0; };
    api.close = [](std::uint32_t) -> std::int32_t { return 0; };
    api.connect = [](std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t*)
                      -> std::int32_t { return 0; };
    api.disconnect = [](std::uint32_t) -> std::int32_t { return 0; };
    api.read_msgs = [](std::uint32_t, lp::PassThruMsg* msg, std::uint32_t* n, std::uint32_t)
                        -> std::int32_t {
        if (g_rx.empty()) {
            *n = 0U;
            return lp::kJ2534Timeout;
        }
        *msg = g_rx.front();
        g_rx.pop_front();
        return 0;
    };
    api.write_msgs = [](std::uint32_t, const lp::PassThruMsg* msg, std::uint32_t*, std::uint32_t)
                         -> std::int32_t {
        transmit(*msg);
        return 0;
    };
    api.start_filter = [](std::uint32_t, std::uint32_t, const lp::PassThruMsg*, const lp::PassThruMsg*,
                          const lp::PassThruMsg*, std::uint32_t*) -> std::int32_t { return 0; };
    api.get_last_error = [](char* text) -> std::int32_t {
        *text = '\0';
        return 0;
    };
    return api;
}

void check_full_write(EcuOnCan& ecu, const std::function<lp::HostOpenResult()>& open) {
    lp::LinkHost host;
    host.open = [&](std::string_view) { return open(); };
    med9::test::VirtualClock clock;
    const auto link = lp::OpenPortTestAccess::create_with_host(0x01U, std::move(host), &clock);

    auto cal = med9::flash::prepare_cal(med9::test::make_valid_bin_with_pn("1K0907115J"));
    REQUIRE(cal.ok());
    const Bytes image(cal.value().image().begin(), cal.value().image().end());
    med9::flash::Med9Flasher flasher(*link, clock);
    const auto verdict = flasher.flash_cal(std::move(cal).value(), "FLASH");
    REQUIRE_MESSAGE(verdict.ok(), (verdict.ok() ? "" : verdict.error().message));
    CHECK(verdict.value() == med9::flash::FlashVerdict::Confirmed);

    // The calibration arrived byte for byte, and nothing else changed.
    const Bytes& flash = ecu.firmware.flash;
    CHECK(std::equal(flash.begin() + 0x1C0000, flash.begin() + 0x1F0000, image.begin() + 0x1C0000));
    CHECK(std::equal(flash.begin(), flash.begin() + 0x1C0000, ecu.initial.begin()));
    CHECK(std::equal(flash.begin() + 0x1F0000, flash.end(), ecu.initial.begin() + 0x1F0000));
    CHECK_FALSE(ecu.tp20.saw_short_frame);
}

} // namespace

TEST_CASE("Calibration write through a WiCAN Pro J2534 session") {
    EcuOnCan ecu;
    auto dev = std::make_shared<med9::test::FakeWican>();
    dev->keep_sent = false;
    dev->max_read = 4096U;
    dev->on_can = [&](std::uint32_t id, const Bytes& data) { return ecu.tp20.handle(id, data); };
    check_full_write(ecu, [&] {
        return lp::open_wican_session(std::make_unique<med9::test::FakeWicanStream>(dev), "WiCAN Pro", nullptr);
    });
}

TEST_CASE("Calibration write through a J2534 driver") {
    EcuOnCan ecu;
    g_ecu = &ecu;
    g_rx.clear();
    check_full_write(ecu, [] { return lp::open_j2534_session(simulated_driver(), nullptr); });
    g_ecu = nullptr;
}
