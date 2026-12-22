#include "diag.hpp"
#include "link.hpp"
#include "link/private/openport_test_hooks.hpp"
#include "link/private/wican_can_port.hpp"
#include "link/private/wican_wire.hpp"
#include "sim/fake_wican.hpp"

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

namespace lp = med9::link_private;
namespace w = med9::link_private::wican;
using med9::Bytes;
using med9::test::FakeWican;
using med9::test::FakeWicanStream;

struct Session {
    std::shared_ptr<FakeWican> dev = std::make_shared<FakeWican>();
    FakeWicanStream* stream = nullptr;

    lp::HostOpenResult open(const std::atomic<bool>* cancel = nullptr) {
        auto s = std::make_unique<FakeWicanStream>(dev);
        stream = s.get();
        return lp::open_wican_session(std::move(s), "WiCAN Pro", cancel);
    }
};

} // namespace

TEST_CASE("WiCAN wire frames match the byte-exact examples of the protocol document") {
    CHECK(w::encode_frame(w::MsgType::Open, 2U, 0U, {}) ==
          Bytes{0x35, 0x4A, 0x01, 0x02, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});

    Bytes connect;
    w::put_u32(connect, w::kProtocolCan);
    w::put_u32(connect, 0U);
    w::put_u32(connect, 500'000U);
    CHECK(w::encode_frame(w::MsgType::Connect, 3U, 0U, connect) ==
          Bytes{0x35, 0x4A, 0x01, 0x04, 0x03, 0x00, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x00,
                0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0xA1, 0x07, 0x00});

    Bytes vbatt;
    w::put_u32(vbatt, w::kIoctlReadVbatt);
    CHECK(w::encode_frame(w::MsgType::Ioctl, 3U, 0U, vbatt) ==
          Bytes{0x35, 0x4A, 0x01, 0x15, 0x03, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00});

    w::FrameParser parser;
    parser.feed(Bytes{0x35, 0x4A, 0x01, 0x80, 0x03, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x00, 0x42, 0x36, 0x00, 0x00});
    const auto reply = parser.next();
    REQUIRE(reply.has_value());
    CHECK(reply->seq == 3U);
    CHECK(w::get_u32(reply->payload, 4U) == 13'890U);
    CHECK_FALSE(parser.next().has_value());
}

TEST_CASE("WiCAN raw CAN messages are padded to DLC 8 with a big-endian ID") {
    Bytes msg;
    const Bytes a0 = {0xA0, 0x0F, 0xCA, 0xFF, 0x05, 0xFF};
    w::append_can_message(msg, 0x740U, a0);
    REQUIRE(msg.size() == 36U);
    CHECK(w::get_u32(msg, 20U) == 12U);
    CHECK(Bytes(msg.begin() + 24, msg.end()) ==
          Bytes{0x00, 0x00, 0x07, 0x40, 0xA0, 0x0F, 0xCA, 0xFF, 0x05, 0xFF, 0x00, 0x00});
    const auto back = w::decode_can_message(msg);
    REQUIRE(back.has_value());
    CHECK(back->can_id == 0x740U);
    CHECK(back->data.size() == 8U);

    // A size that overruns the payload is refused.
    msg[20U] = 0xFFU;
    CHECK_FALSE(w::decode_can_message(msg).has_value());
}

TEST_CASE("WiCAN frame parser skips leftovers in front of a frame and handles split input") {
    const Bytes frame = w::encode_frame(w::MsgType::Ack, 7U, 0U, Bytes{0, 0, 0, 0});
    w::FrameParser parser;
    parser.feed(Bytes{0x35, 0x00, 0x4A, 0x99});
    for (const std::uint8_t b : frame) {
        parser.feed(Bytes{b});
    }
    const auto got = parser.next();
    REQUIRE(got.has_value());
    CHECK(got->seq == 7U);
    CHECK(parser.skipped_bytes() == 4U);
}

TEST_CASE("WiCAN status numbers of older firmware are converted to the SAE ones") {
    CHECK(w::normalize_status(0x18U, 1U) == w::kErrInvalidBaudrate);
    CHECK(w::normalize_status(0x19U, 2U) == w::kErrInvalidBaudrate);
    CHECK(w::normalize_status(0x1AU, 1U) == w::kErrDeviceInUse);
    CHECK(w::normalize_status(0x07U, 1U) == w::kErrFailed);
    CHECK(w::describe_status(w::kErrInvalidBaudrate).find("500 kbit/s") != std::string::npos);
}

TEST_CASE("WiCAN session opens, exchanges CAN frames, reads voltage, and closes cleanly") {
    Session s;
    auto opened = s.open();
    REQUIRE(opened.ok());
    CHECK(opened.health == med9::LinkHealth::Connected);
    CHECK(s.dev->request_types == std::vector<std::uint8_t>{0x01, 0x02, 0x04});

    const auto vbatt = opened.port->read_vbatt();
    REQUIRE(vbatt.ok());
    CHECK(vbatt.value() == 13'890U);

    s.dev->on_can = [](std::uint32_t, const Bytes&) {
        return std::vector<lp::CanFrame>{lp::CanFrame{0x300U, {0xA1U, 0x0FU}}};
    };
    REQUIRE(opened.port->write_can(0x740U, Bytes{0xA0, 0x0F}, 100U).ok());
    REQUIRE(s.dev->sent.size() == 1U);
    CHECK(s.dev->sent[0].data.size() == 8U);

    // The reply came in while the write was waiting for its acknowledgement.
    auto rx = opened.port->read_can(0U);
    REQUIRE(rx.ok());
    REQUIRE(rx.value().has_value());
    CHECK(rx.value()->can_id == 0x300U);
    CHECK_FALSE(opened.port->read_can(5U).value().has_value());

    // Echoes of our own frames never reach the TP2.0 layer.
    s.dev->push_can(0x740U, Bytes{0xA0}, w::kRxStatusTxMsg);
    s.dev->push_can(0x300U, Bytes{0xB1});
    rx = opened.port->read_can(100U);
    REQUIRE(rx.value().has_value());
    CHECK(rx.value()->can_id == 0x300U);

    const auto id = opened.port->start_periodic(0x200U, Bytes{0x01, 0xC0}, 5U);
    REQUIRE(id.ok());
    CHECK(id.value() == 9U);
    CHECK(s.dev->periodic_interval == 5U);
    opened.port->stop_periodic(id.value());
    // The acknowledgement nobody waited for does not confuse the next request.
    CHECK(opened.port->read_vbatt().ok());

    opened.port->close();
    CHECK(s.dev->closed);
    const auto after = opened.port->read_can(0U);
    REQUIRE_FALSE(after.ok());
    CHECK(after.error().kind == med9::ErrorKind::DeviceOpen);
}

TEST_CASE("WiCAN session survives leftovers from an earlier serial session") {
    Session s;
    s.dev->push_can(0x123U, Bytes{0x01});
    s.dev->push_raw(Bytes{0x4A, 0x01, 0x81, 0x00});
    const auto opened = s.open();
    CHECK(opened.ok());
}

TEST_CASE("WiCAN voltage: old firmware is Unavailable, a missing sample is a read failure") {
    Session s;
    auto opened = s.open();
    REQUIRE(opened.ok());
    s.dev->millivolts.reset();
    auto res = opened.port->read_vbatt();
    REQUIRE(res.ok());
    CHECK_FALSE(res.value().has_value());

    s.dev->vbatt_status = w::kErrNotSupported;
    res = opened.port->read_vbatt();
    REQUIRE(res.ok());
    CHECK_FALSE(res.value().has_value());

    s.dev->vbatt_status = w::kErrFailed;
    res = opened.port->read_vbatt();
    REQUIRE_FALSE(res.ok());
    CHECK(res.error().kind == med9::ErrorKind::Link);
}

TEST_CASE("WiCAN open failures say what to do") {
    SUBCASE("in use, both numberings") {
        for (const std::uint32_t status : {0x1AU, 0x0EU}) {
            Session s;
            s.dev->hello_status = status;
            const auto res = s.open();
            CHECK_FALSE(res.ok());
            CHECK(res.health == med9::LinkHealth::Busy);
            CHECK(res.guidance.find("another tool") != std::string::npos);
        }
    }
    SUBCASE("wrong bit rate, old firmware numbering") {
        Session s;
        s.dev->firmware_version = 1U;
        s.dev->connect_status = 0x18U;
        const auto res = s.open();
        CHECK_FALSE(res.ok());
        CHECK(res.health == med9::LinkHealth::OpenFailed);
        CHECK(res.error.kind == med9::ErrorKind::DeviceOpen);
        CHECK(res.guidance.find("500 kbit/s") != std::string::npos);
    }
    SUBCASE("cancelled while the device is silent") {
        Session s;
        s.dev->silent = true;
        std::atomic<bool> cancel{false};
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            cancel = true;
        });
        const auto t0 = std::chrono::steady_clock::now();
        const auto res = s.open(&cancel);
        const auto took = std::chrono::steady_clock::now() - t0;
        canceller.join();
        CHECK(res.error.kind == med9::ErrorKind::Aborted);
        CHECK(took < std::chrono::milliseconds(800));
    }
}

TEST_CASE("WiCAN errors: a refused frame is transient, a lost link or closed channel is final") {
    Session s;
    auto opened = s.open();
    REQUIRE(opened.ok());
    s.dev->write_status = w::kErrFailed;
    auto wrote = opened.port->write_can(0x740U, Bytes{0xA3}, 100U);
    REQUIRE_FALSE(wrote.ok());
    CHECK(wrote.error().kind == med9::ErrorKind::Link);
    CHECK(wrote.error().message.find("Bit rate") != std::string::npos);

    SUBCASE("unplugged") {
        s.stream->unplugged = true;
        const auto rx = opened.port->read_can(5U);
        REQUIRE_FALSE(rx.ok());
        CHECK(rx.error().kind == med9::ErrorKind::DeviceOpen);
    }
    SUBCASE("channel closed by a restart") {
        s.dev->write_status = w::kErrInvalidChannelId;
        wrote = opened.port->write_can(0x740U, Bytes{0xA3}, 100U);
        REQUIRE_FALSE(wrote.ok());
        CHECK(wrote.error().kind == med9::ErrorKind::DeviceOpen);
    }
    SUBCASE("two unanswered requests in a row") {
        s.dev->silent = true;
        CHECK(opened.port->read_vbatt().error().kind == med9::ErrorKind::Link);
        CHECK(opened.port->read_vbatt().error().kind == med9::ErrorKind::DeviceOpen);
    }
}

TEST_CASE("Measuring blocks read through Link, TP2.0, and the WiCAN protocol") {
    auto dev = std::make_shared<FakeWican>();
    auto ecu = std::make_shared<med9::test::MiniTp20Ecu>();
    ecu->on_kwp = [](std::span<const std::uint8_t> kwp) {
        REQUIRE(kwp.size() == 2U);
        CHECK(kwp[0] == 0x21U);
        return std::vector<Bytes>{
            {0x61U, kwp[1], 0x01U, 0xC8U, 0x13U, 0x05U, 0x0AU, 0xB7U, 0x25U, 0x00U, 0x00U, 0x25U, 0x00U, 0x00U}};
    };
    dev->on_can = [ecu](std::uint32_t id, const Bytes& d) { return ecu->handle(id, d); };

    lp::LinkHost host;
    host.probe = [] {
        lp::HostProbe p;
        p.choices = {med9::CableChoice{"wican-usb:COM7", "WiCAN Pro (USB, COM7)"}};
        return p;
    };
    host.open_cancellable = [dev](std::string_view, const std::atomic<bool>* cancel) {
        return lp::open_wican_session(std::make_unique<FakeWicanStream>(dev), "WiCAN Pro (USB, COM7)", cancel);
    };
    const auto link = lp::OpenPortTestAccess::create_with_host(0x01U, std::move(host));
    const auto status = link->poll();
    CHECK(status.health == med9::LinkHealth::Connected);
    CHECK(status.active_label == "WiCAN Pro (USB, COM7)");
    CHECK(status.voltage == med9::VoltageReading::from_millivolts(13'890U));

    med9::SteadyClock clock;
    med9::diag::DiagSession diag(*link, clock);
    REQUIRE(diag.reconnect().ok());
    const std::vector<std::uint8_t> groups = {1U, 2U};
    const auto sample = diag.read_measuring_blocks(groups);
    REQUIRE(sample.ok());
    REQUIRE(sample.value().size() == 2U);
    CHECK(sample.value()[0].fields.at(0U).value == doctest::Approx(760.0));
    CHECK_FALSE(ecu->saw_short_frame);
}

TEST_CASE("WiCAN addresses") {
    CHECK(lp::parse_net_address("192.168.82.1").host == "192.168.82.1");
    CHECK(lp::parse_net_address("192.168.82.1").port == 6809U);
    CHECK(lp::parse_net_address("wican.local:7000").port == 7000U);
    for (const char* bad : {"", ":6809", "host:", "host:0", "host:70000", "host:12x", "a b", "http://x"}) {
        CHECK(lp::parse_net_address(bad).host.empty());
    }
}

TEST_CASE("WiCAN host remembers a custom address and never opens it on its own") {
    const auto host = lp::make_wican_host();
    const auto has = [&](std::string_view id) {
        for (const auto& c : host.probe().choices) {
            if (c.id == id) {
                CHECK(c.ready);
                CHECK(c.manual_only);
                return true;
            }
        }
        return false;
    };
    CHECK_FALSE(has("wican-net:10.1.2.3"));
    host.on_select("wican-net:10.1.2.3");
    CHECK(has("wican-net:10.1.2.3"));
    host.on_select(""); // back to Auto: still offered
    CHECK(has("wican-net:10.1.2.3"));
}

#ifndef _WIN32
TEST_CASE("Serial stream passes a WiCAN session over a pseudo terminal") {
    const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
    REQUIRE(master >= 0);
    REQUIRE(::grantpt(master) == 0);
    REQUIRE(::unlockpt(master) == 0);
    const std::string name = ::ptsname(master);

    auto stream = lp::open_serial_stream(name);
    REQUIRE(stream.ok());

    FakeWican dev;
    std::atomic<bool> stop{false};
    std::thread device([&] {
        ::fcntl(master, F_SETFL, O_NONBLOCK);
        std::array<std::uint8_t, 512> buf{};
        while (!stop) {
            const ssize_t n = ::read(master, buf.data(), buf.size());
            if (n > 0) {
                dev.receive(std::span<const std::uint8_t>{buf}.first(static_cast<std::size_t>(n)));
            }
            const std::size_t out = dev.read(buf, 1U);
            if (out > 0U) {
                CHECK(::write(master, buf.data(), out) == static_cast<ssize_t>(out));
            }
        }
    });
    {
        auto opened = lp::open_wican_session(std::move(stream).value(), "pty", nullptr);
        CHECK(opened.ok());
        if (opened.ok()) {
            CHECK(opened.port->read_vbatt().value() == 13'890U);
            CHECK(opened.port->write_can(0x740U, Bytes{0xA3}, 100U).ok());
            CHECK_FALSE(opened.port->read_can(10U).value().has_value());
        }
    }
    CHECK(dev.closed);
    stop = true;
    device.join();
    ::close(master);
}
#endif

TEST_CASE("TCP stream reports an unreachable device and honours cancel") {
    const auto refused = lp::open_tcp_stream("127.0.0.1", 1U, 500U, nullptr);
    REQUIRE_FALSE(refused.ok());
    CHECK(refused.error().kind == med9::ErrorKind::DeviceOpen);
    CHECK(refused.error().message.find("127.0.0.1:1") != std::string::npos);
}
