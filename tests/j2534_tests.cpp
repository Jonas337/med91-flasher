#include "link.hpp"
#include "link/private/can_port.hpp"
#include "link/private/j2534_api.hpp"
#include "link/private/j2534_bridge.hpp"
#include "link/private/j2534_can_port.hpp"
#include "link/private/openport_test_hooks.hpp"

#include <doctest/doctest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace lp = med9::link_private;
using med9::Bytes;

// A J2534 driver as a table of plain functions, the way a DLL exports them.
struct MockDriver {
    std::int32_t open_rc = 0;
    std::int32_t connect_rc = 0;
    std::int32_t vbatt_rc = 0;
    std::int32_t write_rc = 0;
    std::int32_t read_rc_empty = lp::kJ2534Timeout;
    std::int32_t read_rc_msg = 0;
    std::vector<std::string> calls;
    std::vector<lp::PassThruMsg> sent;
    std::vector<lp::PassThruMsg> filters;
    std::deque<lp::PassThruMsg> rx;
};
MockDriver g_drv;

std::int32_t MED9_J2534_CALL drv_open(const void*, std::uint32_t* dev) {
    g_drv.calls.emplace_back("open");
    *dev = 0U; // 0 is a valid handle
    return g_drv.open_rc;
}
std::int32_t MED9_J2534_CALL drv_close(std::uint32_t) {
    g_drv.calls.emplace_back("close");
    return 0;
}
std::int32_t MED9_J2534_CALL drv_connect(
    std::uint32_t, std::uint32_t protocol, std::uint32_t flags, std::uint32_t baud, std::uint32_t* chan) {
    g_drv.calls.emplace_back("connect");
    CHECK(protocol == lp::kJ2534Can);
    CHECK(flags == 0U);
    CHECK(baud == 500'000U);
    *chan = 3U;
    return g_drv.connect_rc;
}
std::int32_t MED9_J2534_CALL drv_disconnect(std::uint32_t chan) {
    g_drv.calls.emplace_back("disconnect");
    CHECK(chan == 3U);
    return 0;
}
std::int32_t MED9_J2534_CALL drv_read(std::uint32_t, lp::PassThruMsg* msg, std::uint32_t* n, std::uint32_t) {
    if (g_drv.rx.empty()) {
        *n = 0U;
        return g_drv.read_rc_empty;
    }
    *msg = g_drv.rx.front();
    g_drv.rx.pop_front();
    *n = 1U;
    return g_drv.read_rc_msg;
}
std::int32_t MED9_J2534_CALL drv_write(std::uint32_t, const lp::PassThruMsg* msg, std::uint32_t*, std::uint32_t) {
    g_drv.sent.push_back(*msg);
    return g_drv.write_rc;
}
std::int32_t MED9_J2534_CALL drv_filter(
    std::uint32_t, std::uint32_t type, const lp::PassThruMsg* mask, const lp::PassThruMsg* pattern,
    const lp::PassThruMsg* flow, std::uint32_t* id) {
    CHECK(type == lp::kJ2534PassFilter);
    CHECK(flow == nullptr);
    g_drv.filters = {*mask, *pattern};
    *id = 1U;
    return 0;
}
std::int32_t MED9_J2534_CALL drv_last_error(char* text) {
    constexpr char kText[] = "mock says no";
    std::memcpy(text, kText, sizeof(kText));
    return 0;
}
std::int32_t MED9_J2534_CALL drv_ioctl(std::uint32_t handle, std::uint32_t id, const void*, void* out) {
    if (id == lp::kJ2534ReadVbatt) {
        CHECK(handle == 0U); // the device, not the channel
        *static_cast<std::uint32_t*>(out) = 12'450U;
        return g_drv.vbatt_rc;
    }
    return 0;
}
std::int32_t MED9_J2534_CALL drv_start_periodic(std::uint32_t, const lp::PassThruMsg* msg, std::uint32_t* id, std::uint32_t) {
    g_drv.sent.push_back(*msg);
    *id = 7U;
    return 0;
}
std::int32_t MED9_J2534_CALL drv_stop_periodic(std::uint32_t, std::uint32_t id) {
    CHECK(id == 7U);
    g_drv.calls.emplace_back("stop_periodic");
    return 0;
}

lp::J2534Functions mock_api() {
    g_drv = MockDriver{};
    lp::J2534Functions api;
    api.open = drv_open;
    api.close = drv_close;
    api.connect = drv_connect;
    api.disconnect = drv_disconnect;
    api.read_msgs = drv_read;
    api.write_msgs = drv_write;
    api.start_filter = drv_filter;
    api.get_last_error = drv_last_error;
    api.ioctl = drv_ioctl;
    api.start_periodic = drv_start_periodic;
    api.stop_periodic = drv_stop_periodic;
    return api;
}

lp::PassThruMsg rx_msg(std::uint32_t id, const Bytes& data, std::uint32_t rx_status = 0U) {
    lp::PassThruMsg m = lp::build_filter_msg(id);
    std::copy(data.begin(), data.end(), m.data.begin() + 4);
    m.data_size = static_cast<std::uint32_t>(4U + data.size());
    m.rx_status = rx_status;
    return m;
}

// The helper process without the process: requests go straight to a BridgeServer.
class DirectChannel final : public lp::BridgeChannel {
public:
    explicit DirectChannel(lp::BridgeServer::Opener opener) : server_(std::move(opener)) {}
    med9::Result<Bytes> exchange(
        std::span<const std::uint8_t> request, std::uint32_t, const std::atomic<bool>* cancel) override {
        if (cancel != nullptr && cancel->load()) {
            return med9::Error::aborted("cancelled");
        }
        if (crashed) {
            return med9::Error::device_open("The J2534 driver crashed");
        }
        return server_.handle(request);
    }
    void close() noexcept override {}
    bool crashed = false;

private:
    lp::BridgeServer server_;
};

// Every session test runs in-process and through the bridge.
struct Opened {
    lp::HostOpenResult res;
    DirectChannel* channel = nullptr;
};
Opened open_mock(bool bridged, const lp::J2534Functions& api) {
    if (!bridged) {
        return {lp::open_j2534_session(api, [] { g_drv.calls.emplace_back("unload"); }), nullptr};
    }
    auto channel = std::make_unique<DirectChannel>([api](const std::string& dll) {
        CHECK(dll == "C:\\x\\drv.dll");
        return lp::open_j2534_session(api, [] { g_drv.calls.emplace_back("unload"); });
    });
    auto* raw = channel.get();
    return {lp::open_bridged_port(std::move(channel), "C:\\x\\drv.dll", nullptr), raw};
}

} // namespace

TEST_CASE("J2534 frames carry their own padding and no TxFlags") {
    const Bytes a0 = {0xA0, 0x0F, 0xCA, 0xFF, 0x05, 0xFF};
    const auto msg = lp::build_tx_msg(0x740U, a0);
    CHECK(msg.protocol_id == lp::kJ2534Can);
    CHECK(msg.tx_flags == 0U);
    CHECK(msg.data_size == 12U);
    CHECK(Bytes(msg.data.begin(), msg.data.begin() + 12) ==
          Bytes{0x00, 0x00, 0x07, 0x40, 0xA0, 0x0F, 0xCA, 0xFF, 0x05, 0xFF, 0x00, 0x00});
}

TEST_CASE("J2534 received messages with an impossible size are dropped") {
    auto msg = rx_msg(0x300U, {0xA1});
    CHECK(lp::decode_can_msg(msg)->can_id == 0x300U);
    msg.data_size = 3U;
    CHECK_FALSE(lp::decode_can_msg(msg).has_value());
    msg.data_size = 99'999U;
    CHECK_FALSE(lp::decode_can_msg(msg).has_value());
}

TEST_CASE("J2534 driver bitness is read from the PE header") {
    Bytes pe(0x100U, 0U);
    pe[0] = 'M';
    pe[1] = 'Z';
    pe[0x3C] = 0x80U;
    pe[0x80] = 'P';
    pe[0x81] = 'E';
    pe[0x84] = 0x4CU;
    pe[0x85] = 0x01U;
    CHECK(lp::parse_pe_machine(pe) == lp::DllMachine::X86);
    pe[0x84] = 0x64U;
    pe[0x85] = 0x86U;
    CHECK(lp::parse_pe_machine(pe) == lp::DllMachine::X64);
    pe[0x3C] = 0xFEU; // header past the end
    CHECK(lp::parse_pe_machine(pe) == lp::DllMachine::Unknown);
    CHECK(lp::parse_pe_machine(Bytes{'M', 'Z'}) == lp::DllMachine::Unknown);
}

TEST_CASE("J2534 session, in-process and bridged") {
    for (const bool bridged : {false, true}) {
        CAPTURE(bridged);
        const auto api = mock_api();
        auto [res, channel] = open_mock(bridged, api);
        REQUIRE(res.ok());
        REQUIRE(g_drv.filters.size() == 2U);
        CHECK(g_drv.filters[0].data_size == 4U);
        CHECK(g_drv.filters[0].tx_flags == 0U);

        CHECK(res.port->read_vbatt().value() == 12'450U);
        for (const std::int32_t rc : {lp::kJ2534NotSupported, lp::kJ2534InvalidIoctlId}) {
            g_drv.vbatt_rc = rc; // no voltmeter: Unavailable, which does not block Write
            const auto v = res.port->read_vbatt();
            REQUIRE(v.ok());
            CHECK_FALSE(v.value().has_value());
        }

        const Bytes a0 = {0xA0, 0x0F, 0xCA, 0xFF, 0x05, 0xFF};
        REQUIRE(res.port->write_can(0x740U, a0, 100U).ok());
        CHECK(g_drv.sent.back().data_size == 12U);

        // A flagged echo, an unflagged padded echo, then the ECU's frame.
        g_drv.rx = {rx_msg(0x740U, a0, lp::kRxTxMsgType),
                    rx_msg(0x740U, {0xA0, 0x0F, 0xCA, 0xFF, 0x05, 0xFF, 0x00, 0x00}),
                    rx_msg(0x300U, {0xA1, 0x0F})};
        auto rx = res.port->read_can(50U);
        REQUIRE(rx.ok());
        REQUIRE(rx.value().has_value());
        CHECK(*rx.value() == lp::CanFrame{0x300U, {0xA1, 0x0F}});
        CHECK_FALSE(res.port->read_can(2U).value().has_value());

        // The raw view keeps echoes and marks them.
        g_drv.rx = {rx_msg(0x740U, a0, lp::kRxTxMsgType)};
        const auto raw = res.port->read_raw(1U);
        REQUIRE(raw.value().has_value());
        CHECK(raw.value()->is_tx_echo);

        // An overflow warning comes together with a good message.
        g_drv.read_rc_msg = lp::kJ2534BufferOverflow;
        g_drv.rx = {rx_msg(0x300U, {0xB1})};
        CHECK(res.port->read_can(1U).value().has_value());

        const auto per = res.port->start_periodic(0x200U, a0, 5U);
        REQUIRE(per.ok());
        CHECK(per.value() == 7U);
        res.port->stop_periodic(per.value());

        g_drv.write_rc = 0x07;
        auto wrote = res.port->write_can(0x740U, a0, 100U);
        REQUIRE_FALSE(wrote.ok());
        CHECK(wrote.error().kind == med9::ErrorKind::Link);
        CHECK(wrote.error().message.find("mock says no") != std::string::npos);
        g_drv.read_rc_empty = lp::kJ2534DeviceNotConnected;
        CHECK(res.port->read_can(1U).error().kind == med9::ErrorKind::DeviceOpen);

        res.port->close();
        CHECK(g_drv.calls == std::vector<std::string>{
                                 "open", "connect", "stop_periodic", "disconnect", "close", "unload"});
        CHECK(res.port->write_can(0x740U, a0, 100U).error().kind == med9::ErrorKind::DeviceOpen);
        CHECK(res.port->read_can(1U).error().kind == med9::ErrorKind::DeviceOpen);
    }
}

TEST_CASE("J2534 open failures, in-process and bridged") {
    for (const bool bridged : {false, true}) {
        CAPTURE(bridged);
        auto api = mock_api();
        g_drv.open_rc = lp::kJ2534DeviceNotConnected;
        auto res = open_mock(bridged, api).res;
        CHECK(res.health == med9::LinkHealth::OpenFailed);
        CHECK(res.error.kind == med9::ErrorKind::DeviceOpen);
        CHECK(res.guidance.find("mock says no") != std::string::npos);
        // A device that never opened is not closed.
        CHECK(g_drv.calls == std::vector<std::string>{"open", "unload"});

        api = mock_api();
        g_drv.open_rc = lp::kJ2534DeviceInUse;
        CHECK(open_mock(bridged, api).res.health == med9::LinkHealth::Busy);

        api = mock_api();
        g_drv.connect_rc = 0x19;
        res = open_mock(bridged, api).res;
        CHECK(res.health == med9::LinkHealth::OpenFailed);
        CHECK(res.error.message.find("PassThruConnect") != std::string::npos);
        CHECK(g_drv.calls == std::vector<std::string>{"open", "connect", "close", "unload"});
    }
}

TEST_CASE("J2534 driver without optional functions still works") {
    auto api = mock_api();
    api.ioctl = nullptr;
    api.start_periodic = nullptr;
    auto res = lp::open_j2534_session(api, nullptr);
    REQUIRE(res.ok());
    CHECK_FALSE(res.port->read_vbatt().value().has_value());
    // The TP2.0 layer then repeats 0xC0 from the host.
    CHECK(res.port->start_periodic(0x200U, Bytes{0x01}, 5U).error().kind == med9::ErrorKind::Link);
}

TEST_CASE("J2534 bridge: a crashed driver is a lost device, a cancelled open is an abort") {
    const auto api = mock_api();
    auto [res, channel] = open_mock(true, api);
    REQUIRE(res.ok());
    channel->crashed = true;
    CHECK(res.port->read_can(1U).error().kind == med9::ErrorKind::DeviceOpen);
    CHECK(res.port->read_vbatt().error().kind == med9::ErrorKind::DeviceOpen);

    std::atomic<bool> cancel{true};
    auto cancelled = lp::open_bridged_port(
        std::make_unique<DirectChannel>([](const std::string&) { return lp::HostOpenResult{}; }), "x", &cancel);
    CHECK(cancelled.error.kind == med9::ErrorKind::Aborted);
    CHECK(cancelled.health == med9::LinkHealth::Searching);
}

TEST_CASE("J2534 bridge server answers malformed requests with an error") {
    lp::BridgeServer server{[](const std::string&) { return lp::HostOpenResult{}; }};
    for (const Bytes& bad : {Bytes{}, Bytes{0x02}, Bytes{0x63, 0x01}, Bytes{0x01, 0xFF, 0xFF, 0xFF, 0xFF}}) {
        const Bytes reply = server.handle(bad);
        REQUIRE_FALSE(reply.empty());
        CHECK(reply[0] == 1U);
    }
}

TEST_CASE("Automatic selection leaves J2534 drivers alone; choosing one opens it") {
    int opens = 0;
    std::string selected;
    lp::LinkHost j2534;
    j2534.probe = [] {
        lp::HostProbe p;
        med9::CableChoice c{"j2534:C:\\x\\drv.dll", "J2534: Mock"};
        c.manual_only = true;
        p.choices = {c};
        return p;
    };
    j2534.open_cancellable = [&](std::string_view, const std::atomic<bool>*) {
        ++opens;
        return lp::open_j2534_session(mock_api(), nullptr);
    };
    j2534.on_select = [&](std::string_view id) { selected = std::string{id}; };
    lp::LinkHost other;
    other.probe = [] {
        lp::HostProbe p;
        p.guidance = "hint";
        return p;
    };
    std::vector<lp::HostEntry> entries;
    entries.push_back({"", other});
    entries.push_back({"j2534:", j2534});
    const auto link = lp::OpenPortTestAccess::create_with_host(0x01U, lp::make_multi_host(std::move(entries)));

    auto status = link->poll();
    CHECK(status.health == med9::LinkHealth::Searching);
    CHECK(status.guidance == "hint");
    CHECK(status.choices.size() == 1U);
    CHECK_FALSE(link->channel_setup().ok());
    CHECK(opens == 0);

    link->select_cable("j2534:C:\\x\\drv.dll");
    CHECK(selected == "j2534:C:\\x\\drv.dll");
    status = link->poll();
    CHECK(opens == 1);
    CHECK(status.health == med9::LinkHealth::Connected);
    CHECK(status.active_label == "J2534: Mock");
    CHECK(status.voltage.millivolts == 12'450U);
}

TEST_CASE("Merged hosts: a usable interface outranks another one's problem") {
    lp::LinkHost blocked;
    blocked.probe = [] {
        lp::HostProbe p;
        p.health = med9::LinkHealth::DriverBlocked;
        p.guidance = "blocked";
        return p;
    };
    bool plugged = false;
    lp::LinkHost wican;
    wican.probe = [&] {
        lp::HostProbe p;
        if (plugged) {
            p.choices = {med9::CableChoice{"wican-usb:COM7", "WiCAN"}};
        }
        return p;
    };
    const auto host = lp::make_multi_host({{"", blocked}, {"wican-", wican}});
    CHECK(host.probe().health == med9::LinkHealth::DriverBlocked);
    plugged = true;
    CHECK(host.probe().health == med9::LinkHealth::Searching);
    CHECK(host.probe().guidance.empty());
}
