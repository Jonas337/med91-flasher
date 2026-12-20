#include "link/private/wican_can_port.hpp"
#include "link/private/wican_wire.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace wire = med9::link_private::wican_wire;
using med9::CableChoice;
using med9::Error;
using med9::ErrorKind;
using med9::LinkHealth;
using med9::link_private::HostProbe;
using med9::link_private::LinkHost;

std::uint32_t u32_at(const std::vector<std::uint8_t>& v, std::size_t off) {
    return static_cast<std::uint32_t>(v.at(off)) |
           (static_cast<std::uint32_t>(v.at(off + 1U)) << 8U) |
           (static_cast<std::uint32_t>(v.at(off + 2U)) << 16U) |
           (static_cast<std::uint32_t>(v.at(off + 3U)) << 24U);
}

std::span<const std::uint8_t> bytes_of(const std::vector<std::uint8_t>& v) {
    return std::span<const std::uint8_t>(v.data(), v.size());
}

} // namespace

TEST_CASE("WiCAN wire: encode_frame writes the documented 12-byte little-endian header") {
    const std::array<std::uint8_t, 4> payload = {0x05U, 0x00U, 0x00U, 0x00U};
    const auto bytes = wire::encode_frame(wire::Type::Connect, 0x1234U, 0x0007U, payload);
    REQUIRE(bytes.size() == wire::kHeaderSize + payload.size());
    CHECK(bytes[0] == 0x35U); // magic 0x4A35, little-endian
    CHECK(bytes[1] == 0x4AU);
    CHECK(bytes[2] == 1U); // framing version
    CHECK(bytes[3] == 0x04U); // CONNECT
    CHECK(bytes[4] == 0x34U);
    CHECK(bytes[5] == 0x12U);
    CHECK(bytes[6] == 0x07U);
    CHECK(bytes[7] == 0x00U);
    CHECK(bytes[8] == 4U);
    CHECK(bytes[9] == 0U);
    CHECK(bytes[10] == 0U);
    CHECK(bytes[11] == 0U);
    CHECK(bytes[12] == 0x05U);

    const auto header = wire::parse_header(std::span<const std::uint8_t>(bytes.data(), wire::kHeaderSize));
    REQUIRE(header.has_value());
    CHECK(header->version == 1U);
    CHECK(header->type == wire::Type::Connect);
    CHECK(header->seq == 0x1234U);
    CHECK(header->channel == 7U);
    CHECK(header->length == 4U);
}

TEST_CASE("WiCAN wire: parse_header rejects bad magic, version and overlong frames") {
    std::array<std::uint8_t, wire::kHeaderSize> good = {
        0x35U, 0x4AU, 1U, 0x81U, 0x00U, 0x00U, 0x01U, 0x00U, 0x24U, 0x00U, 0x00U, 0x00U};
    REQUIRE(wire::parse_header(good).has_value());
    CHECK(wire::parse_header(good)->type == wire::Type::RxMsg);
    CHECK(wire::parse_header(good)->channel == 1U);
    CHECK(wire::parse_header(good)->length == 0x24U);

    auto bad_magic = good;
    bad_magic[0] = 0x36U;
    CHECK_FALSE(wire::parse_header(bad_magic).has_value());

    auto bad_version = good;
    bad_version[2] = 2U;
    CHECK_FALSE(wire::parse_header(bad_version).has_value());

    auto too_long = good;
    too_long[8] = 0x00U;
    too_long[9] = 0x20U; // 0x2000 = 8192 > the 4164-byte device frame cap
    too_long[10] = 0x00U;
    too_long[11] = 0x00U;
    CHECK_FALSE(wire::parse_header(too_long).has_value());

    // Fewer than 12 bytes is never a complete header.
    CHECK_FALSE(wire::parse_header(std::span<const std::uint8_t>(good.data(), 11U)).has_value());
}

TEST_CASE("WiCAN wire: hello/CONNECT/READ_VBATT payloads match the wire examples") {
    const auto hello = wire::hello_payload();
    REQUIRE(hello.size() == 4U);
    CHECK(u32_at(hello, 0U) == 1U); // ask for wire version 1

    const auto connect = wire::connect_can_payload(wire::kCan500k);
    REQUIRE(connect.size() == 12U);
    CHECK(u32_at(connect, 0U) == 5U); // CAN
    CHECK(u32_at(connect, 4U) == 0U); // 11-bit ids
    CHECK(u32_at(connect, 8U) == 500000U);

    const auto connect_frame = wire::encode_frame(wire::Type::Connect, 3U, 0U, connect);
    // 35 4A 01 04 03 00 00 00 0C 00 00 00 | 05 00 00 00 | 00 00 00 00 | 20 A1 07 00
    REQUIRE(connect_frame.size() == 24U);
    CHECK(connect_frame[12] == 0x05U);
    CHECK(connect_frame[20] == 0x20U);
    CHECK(connect_frame[21] == 0xA1U);
    CHECK(connect_frame[22] == 0x07U);
    CHECK(connect_frame[23] == 0x00U);
}

TEST_CASE("WiCAN wire: drive an RX_MSG payload and extract the CAN id and bytes") {
    // RX_MSG payload: 24-byte PASSTHRU_MSG head + [BE CAN id][frame].
    std::vector<std::uint8_t> payload(24U + 10U, 0U);
    payload[0] = 5U; // protocol CAN
    payload[20] = 10U; // data_size
    payload[24] = 0x00U;
    payload[25] = 0x00U;
    payload[26] = 0x03U;
    payload[27] = 0x00U; // CAN id 0x300
    payload[28] = 0xA1U;
    payload[29] = 0x0FU;
    payload[30] = 0xCAU;
    payload[31] = 0xFFU;
    payload[32] = 0x05U;
    payload[33] = 0xFFU;

    const auto msg = wire::parse_message(payload);
    REQUIRE(msg.has_value());
    CHECK(msg->protocol_id == 5U);
    CHECK(msg->rx_status == 0U);
    CHECK(msg->data_size == 10U);
    REQUIRE(msg->data.size() == 10U);
    std::uint32_t can_id = 0U;
    REQUIRE(wire::can_message_id(msg->data, can_id));
    CHECK(can_id == 0x300U);
    const auto data = wire::can_message_bytes(msg->data);
    REQUIRE(data.size() == 6U);
    CHECK(data[0] == 0xA1U);
    CHECK(data[5] == 0xFFU);

    // A message whose data_size overruns the payload is rejected.
    std::vector<std::uint8_t> truncated = payload;
    truncated.resize(30U);
    CHECK_FALSE(wire::parse_message(truncated).has_value());
}

TEST_CASE("WiCAN wire: parse_ack reads the status and the optional result word") {
    const std::vector<std::uint8_t> ack8 = {0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0x00U, 0x00U, 0x00U};
    const auto full = wire::parse_ack(bytes_of(ack8));
    REQUIRE(full.has_value());
    CHECK(full->status == 0U);
    REQUIRE(full->result.has_value());
    CHECK(full->result.value() == 1U);

    const std::vector<std::uint8_t> ack4 = {0x1AU, 0x00U, 0x00U, 0x00U};
    const auto short_ack = wire::parse_ack(bytes_of(ack4));
    REQUIRE(short_ack.has_value());
    CHECK(short_ack->status == wire::kStatusDeviceInUse);
    CHECK_FALSE(short_ack->result.has_value());

    CHECK_FALSE(wire::parse_ack(std::span<const std::uint8_t>(ack4.data(), 3U)).has_value());
    CHECK(std::string_view{wire::status_name(wire::kStatusDeviceInUse)} == "ERR_DEVICE_IN_USE");
    CHECK(std::string_view{wire::status_name(wire::kStatusInvalidBaudrate)} == "ERR_INVALID_BAUDRATE");
    CHECK(std::string_view{wire::status_name(0xDEADU)} == "unknown status");
}

TEST_CASE("WiCAN wire: WRITE_MSGS for raw CAN sets tx_flags 0 (no ISO15765_FRAME_PAD)") {
    const std::array<std::uint8_t, 6> frame = {0xA0U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU};
    const auto payload = wire::write_can_payload(0x740U, frame);
    REQUIRE(payload.size() == 4U + wire::kMessageHeadSize + 4U + frame.size());

    CHECK(u32_at(payload, 0U) == 1U); // count
    const std::size_t head = 4U;
    CHECK(u32_at(payload, head + 0U) == 5U); // protocol CAN
    CHECK(u32_at(payload, head + 4U) == 0U); // rx_status
    CHECK(u32_at(payload, head + 8U) == 0U); // tx_flags: raw CAN, no pad flag
    CHECK(u32_at(payload, head + 20U) == 4U + frame.size()); // data_size

    const std::size_t data = head + wire::kMessageHeadSize;
    CHECK(payload[data + 0U] == 0x00U);
    CHECK(payload[data + 1U] == 0x00U);
    CHECK(payload[data + 2U] == 0x07U);
    CHECK(payload[data + 3U] == 0x40U);
    CHECK(payload[data + 4U] == 0xA0U);
    CHECK(payload[data + 9U] == 0xFFU);

    // A 6-byte frame must keep data_size 10, never the padded DLC 8+4.
    CHECK(payload.size() == 4U + 24U + 10U);
}

TEST_CASE("WiCAN wire: PASS filter payload is type 1 with a zero mask and zero pattern") {
    const auto payload = wire::pass_filter_payload();
    REQUIRE(payload.size() == 4U + 2U * (wire::kMessageHeadSize + 4U));
    CHECK(u32_at(payload, 0U) == 1U); // PASS_FILTER
    for (std::size_t i = 0U; i < 2U; ++i) {
        const std::size_t base = 4U + i * (wire::kMessageHeadSize + 4U);
        CHECK(u32_at(payload, base + 0U) == 5U); // protocol CAN
        CHECK(u32_at(payload, base + 8U) == 0U); // tx_flags 0 (a filter must not carry pad)
        CHECK(u32_at(payload, base + 20U) == 4U); // data_size: the id word only
        CHECK(payload[base + 24U] == 0U);
        CHECK(payload[base + 25U] == 0U);
        CHECK(payload[base + 26U] == 0U);
        CHECK(payload[base + 27U] == 0U);
    }
}

TEST_CASE("WiCAN wire: periodic payload carries interval then one CAN message") {
    const std::array<std::uint8_t, 5> c0 = {0xC0U, 0x00U, 0x10U, 0x00U, 0x03U};
    const auto payload = wire::start_periodic_payload(0x200U, c0, 5U);
    REQUIRE(payload.size() == 4U + wire::kMessageHeadSize + 4U + c0.size());
    CHECK(u32_at(payload, 0U) == 5U); // interval_ms
    CHECK(u32_at(payload, 4U + 20U) == 4U + c0.size());
    CHECK(payload[4U + 24U + 2U] == 0x02U);
    CHECK(payload[4U + 24U + 3U] == 0x00U);
}

TEST_CASE("merge_hosts: choices are listed primary-first and open() routes by id prefix") {
    LinkHost primary;
    primary.probe = []() {
        HostProbe p;
        p.health = LinkHealth::Searching;
        p.choices.push_back(CableChoice{"openport-a", "OpenPort 2.0 (COM4)", true,
                                        LinkHealth::Searching, {}});
        return p;
    };
    primary.open = [](std::string_view) {
        med9::link_private::HostOpenResult r;
        r.label = "primary-open";
        r.health = LinkHealth::Connected;
        return r;
    };

    LinkHost secondary;
    secondary.probe = []() {
        HostProbe p;
        p.choices.push_back(CableChoice{"wican:192.168.82.1:6809", "WiCAN Pro (192.168.82.1)",
                                        true, LinkHealth::Searching, {}});
        return p;
    };
    secondary.open = [](std::string_view) {
        med9::link_private::HostOpenResult r;
        r.label = "secondary-open";
        r.health = LinkHealth::Connected;
        return r;
    };

    const auto merged = med9::link_private::merge_hosts(primary, secondary, "wican:");
    REQUIRE(static_cast<bool>(merged.probe));
    REQUIRE(static_cast<bool>(merged.open));
    REQUIRE(static_cast<bool>(merged.open_cancellable));

    const HostProbe probed = merged.probe();
    REQUIRE(probed.choices.size() == 2U);
    CHECK(probed.choices[0].id == "openport-a");
    CHECK(probed.choices[1].id == "wican:192.168.82.1:6809");

    // HostOpenResult::ok() is port != nullptr; the stubs only set a label, so
    // the routing is proven by which stub's label came back.
    const auto via_primary = merged.open("openport-a");
    CHECK(via_primary.label == "primary-open");

    const auto via_secondary = merged.open("wican:192.168.82.1:6809");
    CHECK(via_secondary.label == "secondary-open");

    const auto via_cancellable = merged.open_cancellable("wican:192.168.82.1:6809", nullptr);
    CHECK(via_cancellable.label == "secondary-open");
}

TEST_CASE("merge_hosts: a blocked primary health is not hidden by a Searching secondary") {
    LinkHost primary;
    primary.probe = []() {
        HostProbe p;
        p.health = LinkHealth::Busy;
        p.guidance = "OpenPort is busy";
        return p;
    };
    LinkHost secondary;
    secondary.probe = []() {
        HostProbe p;
        p.health = LinkHealth::Searching;
        p.guidance = "no WiCAN";
        return p;
    };
    const auto merged = med9::link_private::merge_hosts(primary, secondary, "wican:");
    const HostProbe probed = merged.probe();
    CHECK(probed.health == LinkHealth::Busy);
    CHECK(probed.guidance.find("OpenPort is busy") != std::string::npos);
    CHECK(probed.guidance.find("no WiCAN") != std::string::npos);
}

TEST_CASE("WiCAN host: probe is offline-safe and a dead endpoint fails as DeviceOpen") {
    const auto host = med9::link_private::make_wican_host();
    REQUIRE(static_cast<bool>(host.probe));
    REQUIRE(static_cast<bool>(host.open));
    REQUIRE(static_cast<bool>(host.open_cancellable));

    const HostProbe probed = host.probe(); // no WiCAN on the build machine: just no choices
    for (const auto& c : probed.choices) {
        CHECK(c.id.rfind("wican:", 0U) == 0U);
    }

    const auto failed = host.open("wican:127.0.0.1:1");
    CHECK_FALSE(failed.ok());
    CHECK(failed.error.kind == ErrorKind::DeviceOpen);

    const auto bad_id = host.open("not-a-wican-id");
    CHECK_FALSE(bad_id.ok());
    CHECK(bad_id.error.kind == ErrorKind::DeviceOpen);
}

TEST_CASE("WiCAN host: the default Link host is a valid combined host") {
    const auto host = med9::link_private::make_link_host();
    REQUIRE(static_cast<bool>(host.probe));
    REQUIRE(static_cast<bool>(host.open));
    REQUIRE(static_cast<bool>(host.open_cancellable));
    const HostProbe probed = host.probe();
    for (const auto& c : probed.choices) {
        CHECK(!c.id.empty());
    }
}
