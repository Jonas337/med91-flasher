#include "private/j2534_can_port.hpp"

#include <array>
#include <chrono>
#include <deque>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace med9::link_private {
namespace {

class J2534CanPort final : public CanPort {
public:
    J2534CanPort(const J2534Functions& api, std::function<void()> unload)
        : api_(api), unload_(std::move(unload)) {}

    ~J2534CanPort() override { close(); }

    [[nodiscard]] std::int32_t open_device() {
        // Adopted only on success, so a failing driver's stray out-value is never closed.
        std::uint32_t dev = 0U;
        const std::int32_t rc = api_.open(nullptr, &dev);
        if (rc == kJ2534Ok) {
            device_ = dev;
        }
        return rc;
    }

    Done connect() {
        std::uint32_t chan = 0U;
        const std::int32_t rc = api_.connect(*device_, kJ2534Can, 0U, kJ2534Can500k, &chan);
        if (rc != kJ2534Ok) {
            return make_error(rc, "PassThruConnect(CAN, 500 kbit/s)");
        }
        channel_ = chan;
        // TP2.0 picks its CAN IDs at run time, so every frame has to pass.
        const PassThruMsg any = build_filter_msg(0U);
        std::uint32_t filter = 0U;
        const std::int32_t frc = api_.start_filter(*channel_, kJ2534PassFilter, &any, &any, nullptr, &filter);
        if (frc != kJ2534Ok) {
            return make_error(frc, "PassThruStartMsgFilter");
        }
        if (api_.ioctl != nullptr) {
            // Best effort; the echo ring catches drivers that mirror our frames anyway.
            const SConfig loopback{kJ2534CfgLoopback, 0U};
            const SConfigList list{1U, &loopback};
            (void)api_.ioctl(*channel_, kJ2534SetConfig, &list, nullptr);
            (void)api_.ioctl(*channel_, kJ2534ClearRxBuffer, nullptr, nullptr);
        }
        return ok();
    }

    Done write_can(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t timeout_ms) override {
        if (!channel_.has_value()) {
            return closed();
        }
        if (data.size() > 8U) {
            return Error::invalid_input("CAN payload cannot exceed 8 bytes");
        }
        const PassThruMsg msg = build_tx_msg(can_id, data);
        std::uint32_t count = 1U;
        const std::int32_t rc = api_.write_msgs(*channel_, &msg, &count, timeout_ms);
        if (rc != kJ2534Ok) {
            return make_error(rc, "PassThruWriteMsgs");
        }
        if (count == 0U) {
            return Error::link("PassThruWriteMsgs sent nothing");
        }
        remember_tx(echo_ring_, can_id, data);
        return ok();
    }

    Result<std::optional<CanFrame>> read_can(std::uint32_t timeout_ms) override {
        return read_past_echoes(*this, echo_ring_, timeout_ms);
    }

    Result<std::optional<RawCanFrame>> read_raw(std::uint32_t timeout_ms) override {
        if (!channel_.has_value()) {
            return closed();
        }
        std::uint32_t count = 1U;
        rx_ = PassThruMsg{};
        const auto t0 = std::chrono::steady_clock::now();
        const std::int32_t rc = api_.read_msgs(*channel_, &rx_, &count, timeout_ms);
        // Some drivers report a timeout or an overflow together with a good message.
        const bool has_msg = count > 0U && (rc == kJ2534Ok || rc == kJ2534Timeout || rc == kJ2534BufferOverflow);
        if (has_msg) {
            return decode_can_msg(rx_);
        }
        if (j2534_rc_is_fatal(rc)) {
            return make_error(rc, "PassThruReadMsgs");
        }
        // Keeps the caller's deadline loops from spinning on drivers that ignore the timeout.
        if (timeout_ms > 0U && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return std::optional<RawCanFrame>{std::nullopt};
    }

    Result<std::optional<std::uint32_t>> read_vbatt() override {
        if (!device_.has_value()) {
            return closed();
        }
        if (api_.ioctl == nullptr) {
            return std::optional<std::uint32_t>{std::nullopt};
        }
        std::uint32_t mv = 0U;
        const std::int32_t rc = api_.ioctl(*device_, kJ2534ReadVbatt, nullptr, &mv);
        if (rc == kJ2534NotSupported || rc == kJ2534InvalidIoctlId) {
            return std::optional<std::uint32_t>{std::nullopt};
        }
        if (rc != kJ2534Ok) {
            return make_error(rc, "PassThruIoctl(READ_VBATT)");
        }
        return std::optional<std::uint32_t>{mv};
    }

    Result<std::uint32_t> start_periodic(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t interval_ms) override {
        if (!channel_.has_value()) {
            return closed();
        }
        if (api_.start_periodic == nullptr || api_.stop_periodic == nullptr) {
            return Error::link("the J2534 driver has no periodic messages");
        }
        const PassThruMsg msg = build_tx_msg(can_id, data);
        std::uint32_t id = 0U;
        const std::int32_t rc = api_.start_periodic(*channel_, &msg, &id, interval_ms);
        if (rc != kJ2534Ok) {
            return make_error(rc, "PassThruStartPeriodicMsg");
        }
        return id;
    }

    void stop_periodic(std::uint32_t msg_id) noexcept override {
        if (api_.stop_periodic != nullptr && channel_.has_value()) {
            (void)api_.stop_periodic(*channel_, msg_id);
        }
    }

    void close() noexcept override {
        if (channel_.has_value()) {
            (void)api_.disconnect(*channel_);
            channel_.reset();
        }
        if (device_.has_value()) {
            (void)api_.close(*device_);
            device_.reset();
        }
        echo_ring_.clear();
        if (unload_) {
            const auto unload = std::exchange(unload_, nullptr);
            unload();
        }
    }

    [[nodiscard]] Error make_error(std::int32_t rc, const char* what) const {
        std::array<char, 1024> text{}; // SAE promises 80 characters; real drivers write more.
        (void)api_.get_last_error(text.data());
        text.back() = '\0';
        std::string msg = std::string{what} + " failed (J2534 error " + std::to_string(rc) + ")";
        if (text.front() != '\0') {
            msg += ": " + std::string{text.data()};
        }
        return j2534_rc_is_fatal(rc) ? Error::device_open(std::move(msg)) : Error::link(std::move(msg));
    }

private:
    [[nodiscard]] static Error closed() { return Error::device_open("The J2534 device is closed"); }

    J2534Functions api_;
    std::function<void()> unload_;
    std::optional<std::uint32_t> device_;
    std::optional<std::uint32_t> channel_;
    PassThruMsg rx_;
    std::deque<CanFrame> echo_ring_;
};

[[nodiscard]] HostOpenResult failed(LinkHealth health, std::string guidance, std::string message) {
    HostOpenResult out;
    out.health = health;
    out.guidance = std::move(guidance);
    out.error = Error::device_open(std::move(message));
    return out;
}

} // namespace

HostOpenResult open_j2534_session(const J2534Functions& api, std::function<void()> unload) {
    auto port = std::make_unique<J2534CanPort>(api, std::move(unload));
    const std::int32_t rc = port->open_device();
    if (rc != kJ2534Ok) {
        const std::string detail = port->make_error(rc, "PassThruOpen").message;
        if (rc == kJ2534DeviceInUse) {
            return failed(LinkHealth::Busy, "Another program is using this J2534 device. Close it and try again.", detail);
        }
        return failed(
            LinkHealth::OpenFailed,
            "The J2534 driver found no device. Check that the interface is plugged in and powered, "
            "and that no other diagnostic program is using it. (" + detail + ")",
            detail);
    }
    const Done connected = port->connect();
    if (!connected.ok()) {
        const std::string& detail = connected.error().message;
        return failed(LinkHealth::OpenFailed, detail, detail);
    }
    HostOpenResult out;
    out.health = LinkHealth::Connected;
    out.port = std::move(port);
    return out;
}

} // namespace med9::link_private
