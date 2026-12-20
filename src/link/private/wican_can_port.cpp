#include "private/wican_can_port.hpp"
#include "private/wican_wire.hpp"

#include "private/os_env.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

// The WiCAN Pro runs a J2534 PassThru server on TCP (port 6809) and speaks a
// documented little-endian wire protocol (wire version 1).  This is the same
// server the 32-bit Windows driver (wican_j2534.dll) talks to.  The v1.2.0
// flasher is a 64-bit process that cannot load that DLL, so it talks to the
// server directly instead: no driver install, no DLL, and the same code path
// works on Linux and macOS.
//
// Protocol contract: wican-components/components/j2534_server/J2534_WIRE_PROTOCOL.md

namespace med9::link_private {
namespace wican_wire {

namespace {

std::uint16_t read_u16le(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(static_cast<unsigned>(p[0]) |
                                      (static_cast<unsigned>(p[1]) << 8U));
}

std::uint32_t read_u32le(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8U) |
           (static_cast<std::uint32_t>(p[2]) << 16U) |
           (static_cast<std::uint32_t>(p[3]) << 24U);
}

void write_u16le(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v & 0xFFU);
    p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
}

void write_u32le(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v & 0xFFU);
    p[1] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
    p[2] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
    p[3] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
}

void append_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    std::uint8_t bytes[4] = {};
    write_u32le(bytes, v);
    out.insert(out.end(), bytes, bytes + 4);
}

// One PASSTHRU_MSG for a raw-CAN channel: 24-byte head + [BE can id][data].
std::vector<std::uint8_t> can_message(std::uint32_t can_id,
                                      std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> msg(kMessageHeadSize + 4U + data.size(), 0U);
    write_u32le(msg.data(), kProtocolCan);
    write_u32le(msg.data() + 20U, static_cast<std::uint32_t>(4U + data.size()));
    msg[24] = static_cast<std::uint8_t>((can_id >> 24U) & 0xFFU);
    msg[25] = static_cast<std::uint8_t>((can_id >> 16U) & 0xFFU);
    msg[26] = static_cast<std::uint8_t>((can_id >> 8U) & 0xFFU);
    msg[27] = static_cast<std::uint8_t>(can_id & 0xFFU);
    if (!data.empty()) {
        std::memcpy(msg.data() + kMessageHeadSize + 4U, data.data(), data.size());
    }
    return msg;
}

} // namespace

std::vector<std::uint8_t> encode_frame(Type type,
                                       std::uint16_t seq,
                                       std::uint16_t channel,
                                       std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> out(kHeaderSize + payload.size(), 0U);
    write_u16le(out.data(), kMagic);
    out[2] = kFramingVersion;
    out[3] = static_cast<std::uint8_t>(type);
    write_u16le(out.data() + 4U, seq);
    write_u16le(out.data() + 6U, channel);
    write_u32le(out.data() + 8U, static_cast<std::uint32_t>(payload.size()));
    if (!payload.empty()) {
        std::memcpy(out.data() + kHeaderSize, payload.data(), payload.size());
    }
    return out;
}

std::optional<Header> parse_header(std::span<const std::uint8_t> header) {
    if (header.size() != kHeaderSize) {
        return std::nullopt;
    }
    if (read_u16le(header.data()) != kMagic || header[2] != kFramingVersion) {
        return std::nullopt;
    }
    Header out;
    out.version = header[2];
    out.type = static_cast<Type>(header[3]);
    out.seq = read_u16le(header.data() + 4U);
    out.channel = read_u16le(header.data() + 6U);
    out.length = read_u32le(header.data() + 8U);
    if (out.length > kMaxFrameLength) {
        return std::nullopt;
    }
    return out;
}

std::optional<Ack> parse_ack(std::span<const std::uint8_t> payload) {
    if (payload.size() < 4U) {
        return std::nullopt;
    }
    Ack out;
    out.status = read_u32le(payload.data());
    if (payload.size() >= 8U) {
        out.result = read_u32le(payload.data() + 4U);
    }
    return out;
}

std::optional<Message> parse_message(std::span<const std::uint8_t> payload) {
    if (payload.size() < kMessageHeadSize) {
        return std::nullopt;
    }
    Message out;
    out.protocol_id = read_u32le(payload.data());
    out.rx_status = read_u32le(payload.data() + 4U);
    out.tx_flags = read_u32le(payload.data() + 8U);
    out.timestamp = read_u32le(payload.data() + 12U);
    out.data_size = read_u32le(payload.data() + 20U);
    if (out.data_size > payload.size() - kMessageHeadSize) {
        return std::nullopt;
    }
    out.data.assign(payload.begin() + static_cast<std::ptrdiff_t>(kMessageHeadSize),
                    payload.begin() + static_cast<std::ptrdiff_t>(kMessageHeadSize + out.data_size));
    return out;
}

std::vector<std::uint8_t> hello_payload() {
    std::vector<std::uint8_t> out;
    append_u32(out, 1U); // highest wire version this client speaks: 1
    return out;
}

std::vector<std::uint8_t> connect_can_payload(std::uint32_t baud) {
    std::vector<std::uint8_t> out;
    append_u32(out, kProtocolCan);
    append_u32(out, 0U); // flags: 11-bit ids
    append_u32(out, baud);
    return out;
}

std::vector<std::uint8_t> pass_filter_payload() {
    std::vector<std::uint8_t> out;
    append_u32(out, kFilterPass);
    // A filter's mask/pattern message is the 24-byte head with data_size 4: the
    // CAN id word only (a zero mask passes every frame).  It is NOT a CAN frame
    // message, so the id bytes are not followed by any payload.
    const auto append_id_word = [&out](std::uint32_t word) {
        std::vector<std::uint8_t> msg(kMessageHeadSize + 4U, 0U);
        write_u32le(msg.data(), kProtocolCan);
        write_u32le(msg.data() + 8U, 0U);  // tx_flags 0
        write_u32le(msg.data() + 20U, 4U); // data_size
        msg[24] = static_cast<std::uint8_t>((word >> 24U) & 0xFFU);
        msg[25] = static_cast<std::uint8_t>((word >> 16U) & 0xFFU);
        msg[26] = static_cast<std::uint8_t>((word >> 8U) & 0xFFU);
        msg[27] = static_cast<std::uint8_t>(word & 0xFFU);
        out.insert(out.end(), msg.begin(), msg.end());
    };
    append_id_word(0U); // mask
    append_id_word(0U); // pattern
    return out;
}

std::vector<std::uint8_t> write_can_payload(std::uint32_t can_id,
                                            std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> out;
    append_u32(out, 1U); // count
    const auto msg = can_message(can_id, data);
    out.insert(out.end(), msg.begin(), msg.end());
    return out;
}

std::vector<std::uint8_t> start_periodic_payload(std::uint32_t can_id,
                                                 std::span<const std::uint8_t> data,
                                                 std::uint32_t interval_ms) {
    std::vector<std::uint8_t> out;
    append_u32(out, interval_ms);
    const auto msg = can_message(can_id, data);
    out.insert(out.end(), msg.begin(), msg.end());
    return out;
}

bool can_message_id(std::span<const std::uint8_t> data, std::uint32_t& id) noexcept {
    if (data.size() < 4U) {
        return false;
    }
    id = (static_cast<std::uint32_t>(data[0]) << 24U) |
         (static_cast<std::uint32_t>(data[1]) << 16U) |
         (static_cast<std::uint32_t>(data[2]) << 8U) |
         static_cast<std::uint32_t>(data[3]);
    return true;
}

std::span<const std::uint8_t> can_message_bytes(std::span<const std::uint8_t> data) noexcept {
    if (data.size() < 4U) {
        return {};
    }
    return data.subspan(4U);
}

const char* status_name(std::uint32_t status) noexcept {
    switch (status) {
        case kStatusNoError:
            return "NOERROR";
        case kStatusNotSupported:
            return "ERR_NOT_SUPPORTED";
        case kStatusInvalidChannelId:
            return "ERR_INVALID_CHANNEL_ID";
        case kStatusInvalidProtocolId:
            return "ERR_INVALID_PROTOCOL_ID";
        case kStatusNullParameter:
            return "ERR_NULL_PARAMETER";
        case kStatusInvalidIoctlValue:
            return "ERR_INVALID_IOCTL_VALUE";
        case kStatusInvalidFlags:
            return "ERR_INVALID_FLAGS";
        case kStatusFailed:
            return "ERR_FAILED";
        case kStatusDeviceNotConnected:
            return "ERR_DEVICE_NOT_CONNECTED";
        case kStatusTimeout:
            return "ERR_TIMEOUT";
        case kStatusInvalidMsg:
            return "ERR_INVALID_MSG";
        case kStatusExceededLimit:
            return "ERR_EXCEEDED_LIMIT";
        case kStatusMsgProtocolId:
            return "ERR_MSG_PROTOCOL_ID";
        case kStatusInvalidFilterId:
            return "ERR_INVALID_FILTER_ID";
        case kStatusNoFlowControl:
            return "ERR_NO_FLOW_CONTROL";
        case kStatusNotUnique:
            return "ERR_NOT_UNIQUE";
        case kStatusInvalidBaudrate:
            return "ERR_INVALID_BAUDRATE";
        case kStatusInvalidDeviceId:
            return "ERR_INVALID_DEVICE_ID";
        case kStatusDeviceInUse:
            return "ERR_DEVICE_IN_USE";
        default:
            return "unknown status";
    }
}

} // namespace wican_wire

namespace {

// ---------------------------------------------------------------------------
// Minimal TCP client (Winsock on Windows, BSD sockets elsewhere).
// ---------------------------------------------------------------------------

#ifdef _WIN32
using SocketHandle = SOCKET;
inline constexpr SocketHandle kNoSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
inline constexpr SocketHandle kNoSocket = -1;
#endif

void ensure_socket_runtime() {
#ifdef _WIN32
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA data{};
        (void)WSAStartup(MAKEWORD(2, 2), &data);
    });
#endif
}

void close_socket(SocketHandle s) noexcept {
    if (s == kNoSocket) {
        return;
    }
#ifdef _WIN32
    (void)::closesocket(s);
#else
    (void)::close(s);
#endif
}

bool set_nonblocking(SocketHandle s, bool on) noexcept {
#ifdef _WIN32
    u_long mode = on ? 1UL : 0UL;
    return ::ioctlsocket(s, FIONBIO, &mode) == 0;
#else
    const int flags = ::fcntl(s, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    const int next = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return ::fcntl(s, F_SETFL, next) == 0;
#endif
}

bool connect_in_progress() noexcept {
#ifdef _WIN32
    const int e = ::WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINVAL;
#else
    return errno == EINPROGRESS || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

std::string socket_error_text() {
#ifdef _WIN32
    return "WSA error " + std::to_string(static_cast<int>(::WSAGetLastError()));
#else
    return std::strerror(errno);
#endif
}

// >0 ready, 0 timeout, <0 error.
int wait_socket(SocketHandle s, bool for_write, int timeout_ms) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval tv{};
    tv.tv_sec = static_cast<decltype(tv.tv_sec)>(timeout_ms / 1000);
    tv.tv_usec = static_cast<decltype(tv.tv_usec)>((timeout_ms % 1000) * 1000);
#ifdef _WIN32
    const int rc = for_write ? ::select(0, nullptr, &set, nullptr, &tv)
                             : ::select(0, &set, nullptr, nullptr, &tv);
#else
    const int rc = for_write ? ::select(s + 1, nullptr, &set, nullptr, &tv)
                             : ::select(s + 1, &set, nullptr, nullptr, &tv);
#endif
    return rc;
}

bool socket_connected_ok(SocketHandle s) noexcept {
#ifdef _WIN32
    char opt[sizeof(int)] = {};
    int len = static_cast<int>(sizeof(opt));
    if (::getsockopt(s, SOL_SOCKET, SO_ERROR, opt, &len) != 0) {
        return false;
    }
    int err = 0;
    std::memcpy(&err, opt, sizeof(err));
    return err == 0;
#else
    int err = 0;
    socklen_t len = sizeof(err);
    if (::getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) != 0) {
        return false;
    }
    return err == 0;
#endif
}

void set_tcp_nodelay(SocketHandle s) noexcept {
    const int on = 1;
    char value[sizeof(int)] = {};
    std::memcpy(value, &on, sizeof(on));
#ifdef _WIN32
    (void)::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, value, static_cast<int>(sizeof(value)));
#else
    (void)::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, value, sizeof(value));
#endif
}

SocketHandle connect_tcp(const std::string& host,
                         std::uint16_t port,
                         std::uint32_t timeout_ms,
                         std::string& error) {
    ensure_socket_runtime();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* result = nullptr;
    const std::string port_text = std::to_string(static_cast<unsigned>(port));
    if (::getaddrinfo(host.c_str(), port_text.c_str(), &hints, &result) != 0 || result == nullptr) {
        error = "cannot resolve host '" + host + "'";
        return kNoSocket;
    }

    SocketHandle connected = kNoSocket;
    std::string last = "connect failed";
    for (addrinfo* ai = result; ai != nullptr && connected == kNoSocket; ai = ai->ai_next) {
        SocketHandle s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == kNoSocket) {
            last = socket_error_text();
            continue;
        }
        if (!set_nonblocking(s, true)) {
            last = socket_error_text();
            close_socket(s);
            continue;
        }
        const int rc = ::connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        bool ready = rc == 0;
        if (!ready && connect_in_progress()) {
            const int sel = wait_socket(s, true, static_cast<int>(timeout_ms));
            ready = sel > 0 && socket_connected_ok(s);
        }
        if (ready) {
            (void)set_nonblocking(s, false);
            set_tcp_nodelay(s);
            connected = s;
        } else {
            last = socket_error_text();
            close_socket(s);
        }
    }
    ::freeaddrinfo(result);

    if (connected == kNoSocket) {
        error = "cannot reach " + host + ":" + port_text + " (" + last + ")";
    }
    return connected;
}

bool send_all(SocketHandle s, std::span<const std::uint8_t> bytes) {
    std::vector<char> buf(bytes.size());
    if (!bytes.empty()) {
        std::memcpy(buf.data(), bytes.data(), bytes.size());
    }
    std::size_t sent = 0U;
    while (sent < buf.size()) {
        const int chunk = static_cast<int>(std::min<std::size_t>(buf.size() - sent, 65536U));
        const auto rc = ::send(s, buf.data() + sent, chunk, 0);
        if (rc <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(rc);
    }
    return true;
}

enum class RecvStatus { Ok, Timeout, Closed };

RecvStatus recv_exact(SocketHandle s,
                      char* dst,
                      std::size_t n,
                      std::chrono::steady_clock::time_point deadline) {
    std::size_t got = 0U;
    while (got < n) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return RecvStatus::Timeout;
        }
        const auto remain =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int wait_ms = static_cast<int>(std::clamp<std::int64_t>(remain, 1, 60000));
        const int sel = wait_socket(s, false, wait_ms);
        if (sel == 0) {
            return RecvStatus::Timeout;
        }
        if (sel < 0) {
            return RecvStatus::Closed;
        }
        const auto rc = ::recv(s, dst + got, static_cast<int>(n - got), 0);
        if (rc == 0) {
            return RecvStatus::Closed;
        }
        if (rc < 0) {
            return RecvStatus::Closed;
        }
        got += static_cast<std::size_t>(rc);
    }
    return RecvStatus::Ok;
}

// ---------------------------------------------------------------------------
// WiCAN endpoint naming
// ---------------------------------------------------------------------------

constexpr std::uint32_t kProbeTimeoutMs = 150U;
constexpr std::uint32_t kOpenTimeoutMs = 2500U;
constexpr std::uint32_t kCloseTimeoutMs = 200U;
constexpr std::uint16_t kDefaultWicanPort = 6809U;
constexpr const char* kUsbNetworkHost = "192.168.82.1";
constexpr const char* kWifiApHost = "192.168.80.1";

struct WicanTarget {
    std::string host;
    std::uint16_t port = kDefaultWicanPort;
};

std::string endpoint_id_for(const WicanTarget& t) {
    return "wican:" + t.host + ":" + std::to_string(static_cast<unsigned>(t.port));
}

std::string endpoint_label_for(const WicanTarget& t) {
    return "WiCAN Pro (" + t.host + ")";
}

bool parse_port(std::string_view text, std::uint16_t& out) noexcept {
    if (text.empty() || text.size() > 5U) {
        return false;
    }
    unsigned value = 0U;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10U + static_cast<unsigned>(c - '0');
    }
    if (value == 0U || value > 65535U) {
        return false;
    }
    out = static_cast<std::uint16_t>(value);
    return true;
}

// "wican:<host>:<port>", or "wican:<host>" (default port).  Empty id -> default target.
bool parse_endpoint_id(std::string_view id, WicanTarget& out) {
    out = WicanTarget{};
    if (id.empty()) {
        out.host = kUsbNetworkHost;
        return true;
    }
    if (id.rfind(kWicanEndpointPrefix, 0) != 0) {
        return false;
    }
    const std::string_view rest = id.substr(kWicanEndpointPrefix.size());
    if (rest.empty()) {
        out.host = kUsbNetworkHost;
        return true;
    }
    const auto colon = rest.rfind(':');
    if (colon == std::string_view::npos) {
        out.host = std::string{rest};
        return !out.host.empty();
    }
    std::uint16_t port = kDefaultWicanPort;
    if (!parse_port(rest.substr(colon + 1U), port)) {
        return false;
    }
    out.host = std::string{rest.substr(0U, colon)};
    out.port = port;
    return !out.host.empty();
}

std::vector<WicanTarget> wican_candidates() {
    std::vector<WicanTarget> out;
    const auto host_env = get_env("MED9_WICAN_HOST");
    std::uint16_t port = kDefaultWicanPort;
    if (const auto port_env = get_env("MED9_WICAN_PORT"); port_env.has_value()) {
        std::uint16_t parsed = 0U;
        if (parse_port(*port_env, parsed)) {
            port = parsed;
        }
    }
    if (host_env.has_value() && !host_env->empty()) {
        WicanTarget t;
        t.host = *host_env;
        t.port = port;
        // "host:port" in the environment too
        const auto colon = t.host.rfind(':');
        if (colon != std::string::npos) {
            std::uint16_t parsed = 0U;
            if (parse_port(std::string_view{t.host}.substr(colon + 1U), parsed)) {
                t.host = t.host.substr(0U, colon);
                t.port = parsed;
            }
        }
        out.push_back(std::move(t));
        return out;
    }
    out.push_back(WicanTarget{kUsbNetworkHost, port}); // USB cable, network mode
    out.push_back(WicanTarget{kWifiApHost, port});     // WiCAN's own WiFi access point
    return out;
}

bool tcp_reachable(const WicanTarget& t, std::uint32_t timeout_ms) {
    std::string error;
    const SocketHandle s = connect_tcp(t.host, t.port, timeout_ms, error);
    if (s == kNoSocket) {
        return false;
    }
    close_socket(s);
    return true;
}

// ---------------------------------------------------------------------------
// Shared host state: while a port is open, probe() must not open a second TCP
// connection (the WiCAN serves one tester at a time and queues another).
// ---------------------------------------------------------------------------

struct WicanHostState {
    std::mutex mutex;
    bool active = false;
    std::string endpoint_id;
    std::string label;
};

[[nodiscard]] Error wican_status_error(std::uint32_t status, std::string_view op) {
    char code[16] = {};
    (void)std::snprintf(code, sizeof(code), "0x%02X", static_cast<unsigned>(status));
    std::string msg = "WiCAN " + std::string{op} + ": " + wican_wire::status_name(status) +
                      " (" + code + ")";
    switch (status) {
        case wican_wire::kStatusDeviceInUse:
            msg += " -- another J2534 tester is connected to the WiCAN; close it and retry.";
            return Error::device_open(std::move(msg));
        case wican_wire::kStatusInvalidBaudrate:
            msg += " -- set the WiCAN CAN bus bit rate to 500 kbit/s (WiCAN web UI, CAN bus page).";
            return Error::link(std::move(msg));
        case wican_wire::kStatusDeviceNotConnected:
        case wican_wire::kStatusInvalidChannelId:
            return Error::device_open(std::move(msg));
        case wican_wire::kStatusNotSupported:
            msg += " -- this WiCAN firmware does not support the operation; update the firmware.";
            return Error::link(std::move(msg));
        default:
            return Error::link(std::move(msg));
    }
}

Done check_wican_status(const wican_wire::Ack& ack, std::string_view op) {
    if (ack.status == wican_wire::kStatusNoError) {
        return ok();
    }
    return wican_status_error(ack.status, op);
}

// ---------------------------------------------------------------------------
// CanPort over the WiCAN J2534 TCP server.
// ---------------------------------------------------------------------------

class WicanTcpPort final : public CanPort {
public:
    WicanTcpPort(SocketHandle sock,
                 std::string endpoint_id,
                 std::string label,
                 std::shared_ptr<WicanHostState> state)
        : sock_(sock),
          endpoint_id_(std::move(endpoint_id)),
          label_(std::move(label)),
          state_(std::move(state)) {}

    ~WicanTcpPort() override { close(); }

    WicanTcpPort(const WicanTcpPort&) = delete;
    WicanTcpPort& operator=(const WicanTcpPort&) = delete;

    // HELLO -> OPEN -> CONNECT(CAN 500k) -> PASS filter, on a fresh TCP connection.
    Done handshake() {
        MED9_TRY(hello, request(wican_wire::Type::Hello, 0U,
                                wican_wire::hello_payload(), kOpenTimeoutMs, "HELLO"));
        MED9_TRY_DONE(check_wican_status(hello, "HELLO"));
        if (!hello.result.has_value()) {
            return Error::protocol("WiCAN HELLO returned no wire version");
        }

        MED9_TRY(opened, request(wican_wire::Type::Open, 0U, {}, kOpenTimeoutMs, "OPEN"));
        MED9_TRY_DONE(check_wican_status(opened, "OPEN"));

        const auto connect_payload = wican_wire::connect_can_payload(wican_wire::kCan500k);
        MED9_TRY(connected, request(wican_wire::Type::Connect, 0U,
                                    connect_payload, kOpenTimeoutMs, "CONNECT(CAN)"));
        MED9_TRY_DONE(check_wican_status(connected, "CONNECT(CAN)"));
        if (!connected.result.has_value() || connected.result.value() == 0U ||
            connected.result.value() > 0xFFFFU) {
            return Error::protocol("WiCAN CONNECT(CAN) returned no channel id");
        }
        channel_ = static_cast<std::uint16_t>(connected.result.value());

        const auto filter_payload = wican_wire::pass_filter_payload();
        MED9_TRY(filtered, request(wican_wire::Type::StartFilter, channel_,
                                   filter_payload, kOpenTimeoutMs, "START_FILTER(PASS)"));
        MED9_TRY_DONE(check_wican_status(filtered, "START_FILTER(PASS)"));
        handshake_done_ = true;
        return ok();
    }

    Done write_can(std::uint32_t can_id,
                   std::span<const std::uint8_t> data,
                   std::uint32_t timeout_ms) override {
        if (sock_ == kNoSocket) {
            return Error::device_open("WiCAN Pro connection is closed");
        }
        if (data.size() > 8U) {
            return Error::invalid_input("CAN payload cannot exceed 8 bytes");
        }
        const auto payload = wican_wire::write_can_payload(can_id, data);
        MED9_TRY(ack, request(wican_wire::Type::WriteMsgs, channel_, payload, timeout_ms,
                              "WRITE_MSGS"));
        MED9_TRY_DONE(check_wican_status(ack, "WRITE_MSGS"));

        // Echo backstop: if the link ever mirrors our own TX back as RX_MSG, the
        // ring absorbs it (both content and DLC-8 zero padding are matched).
        if (echo_ring_.size() >= kEchoRingSize) {
            echo_ring_.pop_front();
        }
        echo_ring_.push_back(CanFrame{can_id, Bytes(data.begin(), data.end())});
        return ok();
    }

    Result<std::optional<CanFrame>> read_can(std::uint32_t timeout_ms) override {
        if (sock_ == kNoSocket) {
            return Error::device_open("WiCAN Pro connection is closed");
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            const auto frame = pop_can_frame();
            if (frame.has_value()) {
                return std::optional<CanFrame>{frame};
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return std::optional<CanFrame>{std::nullopt};
            }
            auto next = read_wire_frame(deadline);
            if (!next.ok()) {
                return std::move(next).error();
            }
            if (!next.value().has_value()) {
                return std::optional<CanFrame>{std::nullopt};
            }
            absorb(std::move(next.value().value()));
        }
    }

    Result<std::optional<RawCanFrame>> read_raw(std::uint32_t timeout_ms) override {
        if (sock_ == kNoSocket) {
            return Error::device_open("WiCAN Pro connection is closed");
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (!pending_.empty()) {
                auto msg = std::move(pending_.front());
                pending_.pop_front();
                std::uint32_t can_id = 0U;
                if (!wican_wire::can_message_id(msg.data, can_id)) {
                    continue;
                }
                const auto bytes = wican_wire::can_message_bytes(msg.data);
                return std::optional<RawCanFrame>{RawCanFrame{
                    can_id, Bytes(bytes.begin(), bytes.end()),
                    (msg.rx_status & wican_wire::kRxTxMsgType) != 0U}};
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return std::optional<RawCanFrame>{std::nullopt};
            }
            auto next = read_wire_frame(deadline);
            if (!next.ok()) {
                return std::move(next).error();
            }
            if (!next.value().has_value()) {
                return std::optional<RawCanFrame>{std::nullopt};
            }
            absorb(std::move(next.value().value()));
        }
    }

    Result<std::optional<std::uint32_t>> read_vbatt() override {
        if (sock_ == kNoSocket) {
            return Error::device_open("WiCAN Pro connection is closed");
        }
        std::vector<std::uint8_t> payload;
        payload.push_back(static_cast<std::uint8_t>(wican_wire::kIoctlReadVbatt & 0xFFU));
        payload.push_back(static_cast<std::uint8_t>((wican_wire::kIoctlReadVbatt >> 8U) & 0xFFU));
        payload.push_back(0U);
        payload.push_back(0U);
        MED9_TRY(ack, request(wican_wire::Type::Ioctl, 0U, payload, kOpenTimeoutMs,
                              "READ_VBATT"));
        if (ack.status == wican_wire::kStatusNoError) {
            if (!ack.result.has_value()) {
                return std::optional<std::uint32_t>{std::nullopt};
            }
            return std::optional<std::uint32_t>{ack.result.value()};
        }
        if (ack.status == wican_wire::kStatusNotSupported ||
            ack.status == wican_wire::kStatusInvalidIoctlValue) {
            return std::optional<std::uint32_t>{std::nullopt};
        }
        return wican_status_error(ack.status, "READ_VBATT");
    }

    Result<std::uint32_t> start_periodic(std::uint32_t can_id,
                                         std::span<const std::uint8_t> data,
                                         std::uint32_t interval_ms) override {
        if (sock_ == kNoSocket) {
            return Error::device_open("WiCAN Pro connection is closed");
        }
        const auto payload = wican_wire::start_periodic_payload(can_id, data, interval_ms);
        MED9_TRY(ack, request(wican_wire::Type::StartPeriodic, channel_, payload,
                              kOpenTimeoutMs, "START_PERIODIC"));
        MED9_TRY_DONE(check_wican_status(ack, "START_PERIODIC"));
        if (!ack.result.has_value()) {
            return Error::protocol("WiCAN START_PERIODIC returned no periodic id");
        }
        return ack.result.value();
    }

    void stop_periodic(std::uint32_t msg_id) noexcept override {
        if (sock_ == kNoSocket) {
            return;
        }
        std::vector<std::uint8_t> payload;
        payload.push_back(static_cast<std::uint8_t>(msg_id & 0xFFU));
        payload.push_back(static_cast<std::uint8_t>((msg_id >> 8U) & 0xFFU));
        payload.push_back(static_cast<std::uint8_t>((msg_id >> 16U) & 0xFFU));
        payload.push_back(static_cast<std::uint8_t>((msg_id >> 24U) & 0xFFU));
        (void)request(wican_wire::Type::StopPeriodic, channel_, payload, kCloseTimeoutMs,
                      "STOP_PERIODIC");
    }

    void close() noexcept override {
        if (sock_ != kNoSocket) {
            if (handshake_done_) {
                (void)request(wican_wire::Type::Disconnect, channel_, {}, kCloseTimeoutMs,
                              "DISCONNECT");
                (void)request(wican_wire::Type::Close, 0U, {}, kCloseTimeoutMs, "CLOSE");
            }
            close_socket(sock_);
            sock_ = kNoSocket;
        }
        handshake_done_ = false;
        pending_.clear();
        echo_ring_.clear();
        if (state_ != nullptr) {
            const std::lock_guard<std::mutex> lock(state_->mutex);
            state_->active = false;
            state_->endpoint_id.clear();
            state_->label.clear();
        }
        state_.reset();
    }

private:
    Result<wican_wire::Ack> request(wican_wire::Type type,
                                    std::uint16_t channel,
                                    std::span<const std::uint8_t> payload,
                                    std::uint32_t timeout_ms,
                                    const char* op) {
        if (sock_ == kNoSocket) {
            return Error::device_open("WiCAN Pro connection is closed");
        }
        seq_ = static_cast<std::uint16_t>(seq_ + 1U);
        if (seq_ == 0U) {
            seq_ = 1U;
        }
        const auto bytes = wican_wire::encode_frame(type, seq_, channel, payload);
        if (!send_all(sock_, bytes)) {
            return Error::device_open("WiCAN Pro connection lost while sending");
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            auto next = read_wire_frame(deadline);
            if (!next.ok()) {
                return std::move(next).error();
            }
            if (!next.value().has_value()) {
                return Error::link(std::string{"WiCAN did not answer "} + op + " within " +
                                   std::to_string(timeout_ms) + " ms");
            }
            wican_wire::Frame& frame = next.value().value();
            if (frame.type == wican_wire::Type::Ack && frame.seq == seq_) {
                auto ack = wican_wire::parse_ack(frame.payload);
                if (!ack.has_value()) {
                    return Error::protocol("WiCAN sent a malformed ACK");
                }
                return std::move(*ack);
            }
            if (frame.type == wican_wire::Type::RxMsg) {
                absorb(std::move(frame));
                continue;
            }
            // Stale ACK or EVENT (wire version 2 only): not ours, skip.
        }
    }

    Result<std::optional<wican_wire::Frame>> read_wire_frame(
        std::chrono::steady_clock::time_point deadline) {
        std::array<char, wican_wire::kHeaderSize> header{};
        switch (recv_exact(sock_, header.data(), header.size(), deadline)) {
            case RecvStatus::Ok:
                break;
            case RecvStatus::Timeout:
                return std::optional<wican_wire::Frame>{std::nullopt};
            case RecvStatus::Closed:
                return Error::device_open("WiCAN Pro closed the connection");
        }
        std::array<std::uint8_t, wican_wire::kHeaderSize> raw_header{};
        std::memcpy(raw_header.data(), header.data(), header.size());
        const auto parsed = wican_wire::parse_header(raw_header);
        if (!parsed.has_value()) {
            return Error::protocol("WiCAN sent a malformed frame header");
        }
        std::vector<char> payload(parsed->length);
        if (parsed->length > 0U) {
            switch (recv_exact(sock_, payload.data(), payload.size(), deadline)) {
                case RecvStatus::Ok:
                    break;
                case RecvStatus::Timeout:
                    return std::optional<wican_wire::Frame>{std::nullopt};
                case RecvStatus::Closed:
                    return Error::device_open("WiCAN Pro closed the connection");
            }
        }
        wican_wire::Frame frame;
        frame.type = parsed->type;
        frame.seq = parsed->seq;
        frame.channel = parsed->channel;
        frame.payload.assign(payload.begin(), payload.end());
        return std::optional<wican_wire::Frame>{std::move(frame)};
    }

    void absorb(wican_wire::Frame frame) {
        if (frame.type != wican_wire::Type::RxMsg) {
            return;
        }
        auto msg = wican_wire::parse_message(frame.payload);
        if (!msg.has_value()) {
            return;
        }
        if (pending_.size() >= kMaxPendingMessages) {
            pending_.pop_front();
        }
        pending_.push_back(std::move(*msg));
    }

    std::optional<CanFrame> pop_can_frame() {
        while (!pending_.empty()) {
            auto msg = std::move(pending_.front());
            pending_.pop_front();
            if ((msg.rx_status & wican_wire::kRxTxMsgType) != 0U) {
                continue;
            }
            if (msg.protocol_id != wican_wire::kProtocolCan) {
                continue;
            }
            std::uint32_t can_id = 0U;
            if (!wican_wire::can_message_id(msg.data, can_id)) {
                continue;
            }
            const auto bytes = wican_wire::can_message_bytes(msg.data);
            if (echo_ring_take(echo_ring_, can_id, bytes)) {
                continue;
            }
            return CanFrame{can_id, Bytes(bytes.begin(), bytes.end())};
        }
        return std::nullopt;
    }

    static constexpr std::size_t kMaxPendingMessages = 512U;

    SocketHandle sock_ = kNoSocket;
    bool handshake_done_ = false;
    std::uint16_t channel_ = 0U;
    std::uint16_t seq_ = 0U;
    std::string endpoint_id_;
    std::string label_;
    std::shared_ptr<WicanHostState> state_;
    std::deque<wican_wire::Message> pending_;
    std::deque<CanFrame> echo_ring_;
};

// ---------------------------------------------------------------------------
// Open one WiCAN endpoint (TCP connect + handshake).
// ---------------------------------------------------------------------------

HostOpenResult open_wican_endpoint(std::string_view endpoint_id,
                                   const std::atomic<bool>* cancel,
                                   const std::shared_ptr<WicanHostState>& state) {
    HostOpenResult out;
    WicanTarget target;
    if (!parse_endpoint_id(endpoint_id, target)) {
        out.health = LinkHealth::OpenFailed;
        out.error = Error::device_open("Invalid WiCAN endpoint: " + std::string{endpoint_id});
        return out;
    }
    if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        out.health = LinkHealth::Searching;
        out.error = Error::aborted("WiCAN open cancelled");
        return out;
    }

    std::string connect_error;
    const SocketHandle sock = connect_tcp(target.host, target.port, kOpenTimeoutMs, connect_error);
    if (sock == kNoSocket) {
        out.health = LinkHealth::Searching;
        out.error = Error::device_open("WiCAN Pro: " + connect_error);
        out.guidance = "Check that the WiCAN Pro is powered and reachable (USB network mode: "
                       "192.168.82.1, WiFi AP: 192.168.80.1) and that its J2534 server is enabled.";
        return out;
    }

    const std::string id = endpoint_id_for(target);
    const std::string label = endpoint_label_for(target);
    auto port = std::make_unique<WicanTcpPort>(sock, id, label, state);
    const Done hs = port->handshake();
    if (!hs.ok()) {
        port->close();
        out.health = LinkHealth::OpenFailed;
        out.error = hs.error();
        out.guidance = hs.error().message;
        return out;
    }
    if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        port->close();
        out.health = LinkHealth::Searching;
        out.error = Error::aborted("WiCAN open cancelled");
        return out;
    }

    {
        const std::lock_guard<std::mutex> lock(state->mutex);
        state->active = true;
        state->endpoint_id = id;
        state->label = label;
    }
    out.port = std::move(port);
    out.label = label;
    out.health = LinkHealth::Connected;
    return out;
}

} // namespace

LinkHost make_wican_host() {
    auto state = std::make_shared<WicanHostState>();
    LinkHost host;

    host.probe = [state]() -> HostProbe {
        HostProbe out;
        bool active = false;
        std::string active_id;
        std::string active_label;
        {
            const std::lock_guard<std::mutex> lock(state->mutex);
            active = state->active;
            active_id = state->endpoint_id;
            active_label = state->label;
        }
        if (active) {
            // Never probe with a second TCP connection while we hold the session:
            // the WiCAN serves one tester at a time and would queue it.
            CableChoice choice;
            choice.id = active_id;
            choice.label = active_label;
            choice.ready = true;
            out.choices.push_back(std::move(choice));
            return out;
        }
        for (const auto& candidate : wican_candidates()) {
            if (!tcp_reachable(candidate, kProbeTimeoutMs)) {
                continue;
            }
            CableChoice choice;
            choice.id = endpoint_id_for(candidate);
            choice.label = endpoint_label_for(candidate);
            choice.ready = true;
            out.choices.push_back(std::move(choice));
            break;
        }
        return out;
    };

    host.open = [state](std::string_view endpoint_id) -> HostOpenResult {
        return open_wican_endpoint(endpoint_id, nullptr, state);
    };
    host.open_cancellable = [state](std::string_view endpoint_id,
                                    const std::atomic<bool>* cancel) -> HostOpenResult {
        return open_wican_endpoint(endpoint_id, cancel, state);
    };
    return host;
}

LinkHost merge_hosts(LinkHost primary,
                     LinkHost secondary,
                     std::string_view secondary_prefix) {
    const std::string prefix(secondary_prefix);
    auto is_secondary = [prefix](std::string_view id) {
        return id.size() >= prefix.size() && id.substr(0U, prefix.size()) == prefix;
    };

    LinkHost host;
    host.probe = [primary, secondary]() -> HostProbe {
        HostProbe out;
        HostProbe a;
        if (primary.probe) {
            a = primary.probe();
        }
        HostProbe b;
        if (secondary.probe) {
            b = secondary.probe();
        }
        out.choices = std::move(a.choices);
        out.choices.insert(out.choices.end(), b.choices.begin(), b.choices.end());
        out.health = (a.health != LinkHealth::Searching) ? a.health : b.health;
        out.guidance = a.guidance;
        if (!b.guidance.empty()) {
            if (!out.guidance.empty()) {
                out.guidance += " | ";
            }
            out.guidance += b.guidance;
        }
        return out;
    };

    host.open = [primary, secondary, is_secondary](std::string_view id) -> HostOpenResult {
        if (is_secondary(id)) {
            if (secondary.open) {
                return secondary.open(id);
            }
            HostOpenResult out;
            out.health = LinkHealth::OpenFailed;
            out.error = Error::device_open("No WiCAN host configured");
            return out;
        }
        if (primary.open) {
            return primary.open(id);
        }
        HostOpenResult out;
        out.health = LinkHealth::OpenFailed;
        out.error = Error::device_open("No J2534 host configured");
        return out;
    };

    host.open_cancellable = [primary, secondary, is_secondary](std::string_view id,
                                           const std::atomic<bool>* cancel) -> HostOpenResult {
        if (is_secondary(id)) {
            if (secondary.open_cancellable) {
                return secondary.open_cancellable(id, cancel);
            }
            if (secondary.open) {
                return secondary.open(id);
            }
            HostOpenResult out;
            out.health = LinkHealth::OpenFailed;
            out.error = Error::device_open("No WiCAN host configured");
            return out;
        }
        if (primary.open_cancellable) {
            return primary.open_cancellable(id, cancel);
        }
        if (primary.open) {
            return primary.open(id);
        }
        HostOpenResult out;
        out.health = LinkHealth::OpenFailed;
        out.error = Error::device_open("No J2534 host configured");
        return out;
    };
    return host;
}

LinkHost make_link_host() {
#ifdef MED9_WICAN_ONLY
    // No OpenPort backend in this build: the WiCAN Pro is the only adapter.
    return make_wican_host();
#else
    return merge_hosts(make_openport_host(), make_wican_host(), kWicanEndpointPrefix);
#endif
}

} // namespace med9::link_private
