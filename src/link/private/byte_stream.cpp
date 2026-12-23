#include "private/byte_stream.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace med9::link_private {
namespace {

constexpr std::uint32_t kWriteTimeoutMs = 2'000U;
constexpr std::uint32_t kCancelSliceMs = 50U;
#ifdef _WIN32
constexpr std::uint32_t kStuckMarginMs = 1'000U;
#endif

[[nodiscard]] std::string system_message(int code) {
    return std::system_category().message(code) + " (error " + std::to_string(code) + ")";
}

[[nodiscard]] bool is_cancelled(const std::atomic<bool>* cancel) noexcept {
    return cancel != nullptr && cancel->load(std::memory_order_acquire);
}

// --- TCP ---

#ifdef _WIN32
using SocketHandle = SOCKET;
using IoLen = int;
constexpr SocketHandle kNoSocket = INVALID_SOCKET;
[[nodiscard]] int last_net_error() noexcept { return WSAGetLastError(); }
[[nodiscard]] bool would_block(int err) noexcept { return err == WSAEWOULDBLOCK; }
[[nodiscard]] bool interrupted(int /*err*/) noexcept { return false; }
void close_socket(SocketHandle s) noexcept { (void)::closesocket(s); }
[[nodiscard]] bool make_nonblocking(SocketHandle s) noexcept {
    u_long on = 1U;
    return ::ioctlsocket(s, FIONBIO, &on) == 0;
}
[[nodiscard]] int poll_socket(SocketHandle s, short events, std::uint32_t timeout_ms, short& revents) noexcept {
    WSAPOLLFD pfd{};
    pfd.fd = s;
    pfd.events = events;
    const int rc = ::WSAPoll(&pfd, 1U, static_cast<int>(timeout_ms));
    revents = pfd.revents;
    return rc;
}
// Winsock stays initialised for the life of the process.
[[nodiscard]] bool net_ready() noexcept {
    static const bool ready = [] {
        WSADATA data{};
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return ready;
}
constexpr int kSendFlags = 0;
#else
using SocketHandle = int;
using IoLen = std::size_t;
constexpr SocketHandle kNoSocket = -1;
[[nodiscard]] int last_net_error() noexcept { return errno; }
[[nodiscard]] bool would_block(int err) noexcept {
    return err == EWOULDBLOCK || err == EAGAIN || err == EINPROGRESS;
}
[[nodiscard]] bool interrupted(int err) noexcept { return err == EINTR; }
void close_socket(SocketHandle s) noexcept { (void)::close(s); }
[[nodiscard]] bool make_nonblocking(SocketHandle s) noexcept {
    const int flags = ::fcntl(s, F_GETFL, 0);
    return flags >= 0 && ::fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
[[nodiscard]] int poll_socket(SocketHandle s, short events, std::uint32_t timeout_ms, short& revents) noexcept {
    pollfd pfd{s, events, 0};
    const int rc = ::poll(&pfd, 1U, static_cast<int>(timeout_ms));
    revents = pfd.revents;
    return rc;
}
[[nodiscard]] bool net_ready() noexcept { return true; }
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif
#endif

template <typename T>
[[nodiscard]] const char* as_chars(const T* p) noexcept {
    return static_cast<const char*>(static_cast<const void*>(p));
}

template <typename T>
[[nodiscard]] char* as_chars(T* p) noexcept {
    return static_cast<char*>(static_cast<void*>(p));
}

class TcpStream final : public ByteStream {
public:
    explicit TcpStream(SocketHandle s) noexcept : socket_(s) {}
    ~TcpStream() override { close(); }

    Done write_all(std::span<const std::uint8_t> data) override {
        while (!data.empty()) {
            const auto n = ::send(socket_, as_chars(data.data()), static_cast<IoLen>(data.size()), kSendFlags);
            if (n > 0) {
                data = data.subspan(static_cast<std::size_t>(n));
                continue;
            }
            const int err = last_net_error();
            if (!would_block(err) && !interrupted(err)) {
                return Error::device_open(system_message(err));
            }
            short revents = 0;
            if (poll_socket(socket_, POLLOUT, kWriteTimeoutMs, revents) == 0) {
                return Error::device_open("sending timed out");
            }
        }
        return ok();
    }

    Result<std::size_t> read_some(std::span<std::uint8_t> buf, std::uint32_t timeout_ms) override {
        short revents = 0;
        const int ready = poll_socket(socket_, POLLIN, timeout_ms, revents);
        if (ready == 0) {
            return std::size_t{0U};
        }
        if (ready < 0) {
            const int err = last_net_error();
            if (interrupted(err)) {
                return std::size_t{0U};
            }
            return Error::device_open(system_message(err));
        }
        const auto n = ::recv(socket_, as_chars(buf.data()), static_cast<IoLen>(buf.size()), 0);
        if (n > 0) {
            return static_cast<std::size_t>(n);
        }
        if (n == 0) {
            return Error::device_open("closed by the other side");
        }
        const int err = last_net_error();
        if (would_block(err) || interrupted(err)) {
            return std::size_t{0U};
        }
        return Error::device_open(system_message(err));
    }

    void close() noexcept override {
        if (socket_ != kNoSocket) {
            close_socket(std::exchange(socket_, kNoSocket));
        }
    }

private:
    SocketHandle socket_;
};

[[nodiscard]] Result<std::unique_ptr<ByteStream>> connect_one(
    const addrinfo& target,
    std::uint32_t timeout_ms,
    const std::atomic<bool>* cancel) {
    const SocketHandle s = ::socket(target.ai_family, target.ai_socktype, target.ai_protocol);
    if (s == kNoSocket) {
        return Error::device_open(system_message(last_net_error()));
    }
    auto stream = std::make_unique<TcpStream>(s);
    if (!make_nonblocking(s)) {
        return Error::device_open(system_message(last_net_error()));
    }
    const int one = 1;
    (void)::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, as_chars(&one), sizeof(one));
#ifdef SO_NOSIGPIPE
    (void)::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, as_chars(&one), sizeof(one));
#endif
    if (::connect(s, target.ai_addr, static_cast<socklen_t>(target.ai_addrlen)) != 0) {
        const int err = last_net_error();
        if (!would_block(err)) {
            return Error::device_open(system_message(err));
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (is_cancelled(cancel)) {
                return Error::aborted("Connection cancelled");
            }
            short revents = 0;
            const int ready = poll_socket(s, POLLOUT, kCancelSliceMs, revents);
            if (ready > 0) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return Error::device_open("no answer");
            }
        }
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        if (::getsockopt(s, SOL_SOCKET, SO_ERROR, as_chars(&so_error), &len) != 0) {
            so_error = last_net_error();
        }
        if (so_error != 0) {
            return Error::device_open(system_message(so_error));
        }
    }
    return std::unique_ptr<ByteStream>{std::move(stream)};
}

} // namespace

Result<std::unique_ptr<ByteStream>> open_tcp_stream(
    const std::string& host,
    std::uint16_t port,
    std::uint32_t timeout_ms,
    const std::atomic<bool>* cancel) {
    const std::string where = host + ":" + std::to_string(port);
    if (!net_ready()) {
        return Error::device_open("Networking is not available on this computer");
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &found) != 0 || found == nullptr) {
        return Error::device_open("Cannot find " + host + " on the network");
    }
    const std::unique_ptr<addrinfo, void (*)(addrinfo*)> guard{found, [](addrinfo* p) { ::freeaddrinfo(p); }};
    std::string reason = "no address";
    for (const addrinfo* it = found; it != nullptr; it = it->ai_next) {
        auto res = connect_one(*it, timeout_ms, cancel);
        if (res.ok() || res.error().kind == ErrorKind::Aborted) {
            return res;
        }
        reason = res.error().message;
    }
    return Error::device_open("Cannot connect to " + where + ": " + reason);
}

#ifdef _WIN32

// --- Windows serial ports ---

namespace {

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) noexcept : handle_(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    ~UniqueHandle() { reset(); }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }
    void reset() noexcept {
        if (handle_ != nullptr) {
            (void)::CloseHandle(std::exchange(handle_, nullptr));
        }
    }

private:
    HANDLE handle_ = nullptr;
};

[[nodiscard]] std::string win_message(DWORD code) { return system_message(static_cast<int>(code)); }

class SerialStream final : public ByteStream {
public:
    SerialStream(UniqueHandle port, UniqueHandle read_event, UniqueHandle write_event) noexcept
        : port_(std::move(port)),
          read_event_(std::move(read_event)),
          write_event_(std::move(write_event)) {}
    ~SerialStream() override { close(); }

    Done write_all(std::span<const std::uint8_t> data) override {
        while (!data.empty()) {
            OVERLAPPED ov{};
            ov.hEvent = write_event_.get();
            DWORD n = 0U;
            if (::WriteFile(port_.get(), data.data(), static_cast<DWORD>(data.size()), nullptr, &ov) == 0 &&
                ::GetLastError() != ERROR_IO_PENDING) {
                return Error::device_open(win_message(::GetLastError()));
            }
            // The port's write timeout ends this wait.
            if (::GetOverlappedResult(port_.get(), &ov, &n, TRUE) == 0) {
                return Error::device_open(win_message(::GetLastError()));
            }
            if (n == 0U) {
                return Error::device_open("sending timed out");
            }
            data = data.subspan(n);
        }
        return ok();
    }

    Result<std::size_t> read_some(std::span<std::uint8_t> buf, std::uint32_t timeout_ms) override {
        // Wait for one byte, then take what the port reports as queued: never asks for more than
        // is there, because drivers differ in when such a read returns.
        std::size_t got = 0U;
        MED9_TRY(queued, bytes_queued());
        if (queued == 0U && timeout_ms > 0U) {
            MED9_TRY(first, read_now(buf.first(1U), timeout_ms));
            if (first == 0U) {
                return std::size_t{0U};
            }
            got = first;
            MED9_TRY(more, bytes_queued());
            queued = more;
        }
        const std::size_t want = std::min(queued, buf.size() - got);
        if (want > 0U) {
            MED9_TRY(rest, read_now(buf.subspan(got, want), std::max(timeout_ms, 1U)));
            got += rest;
        }
        return got;
    }

    void close() noexcept override { port_.reset(); }

    [[nodiscard]] static bool set_timeouts(HANDLE port, std::uint32_t read_ms) noexcept {
        COMMTIMEOUTS to{};
        to.ReadTotalTimeoutConstant = read_ms;
        to.WriteTotalTimeoutConstant = kWriteTimeoutMs;
        return ::SetCommTimeouts(port, &to) != 0;
    }

private:
    Result<std::size_t> bytes_queued() {
        DWORD errors = 0U;
        COMSTAT stat{};
        if (::ClearCommError(port_.get(), &errors, &stat) == 0) {
            return Error::device_open(win_message(::GetLastError()));
        }
        return static_cast<std::size_t>(stat.cbInQue);
    }

    Result<std::size_t> read_now(std::span<std::uint8_t> buf, std::uint32_t timeout_ms) {
        if (timeout_ms != last_timeout_ms_) {
            if (!set_timeouts(port_.get(), timeout_ms)) {
                return Error::device_open(win_message(::GetLastError()));
            }
            last_timeout_ms_ = timeout_ms;
        }
        OVERLAPPED ov{};
        ov.hEvent = read_event_.get();
        if (::ReadFile(port_.get(), buf.data(), static_cast<DWORD>(buf.size()), nullptr, &ov) == 0 &&
            ::GetLastError() != ERROR_IO_PENDING) {
            return Error::device_open(win_message(::GetLastError()));
        }
        // The port's own timeout ends the read; this only guards against a stuck driver.
        const bool stuck = ::WaitForSingleObject(read_event_.get(), timeout_ms + kStuckMarginMs) != WAIT_OBJECT_0;
        if (stuck) {
            (void)::CancelIoEx(port_.get(), &ov);
        }
        DWORD n = 0U;
        const DWORD err = ::GetOverlappedResult(port_.get(), &ov, &n, TRUE) != 0 ? ERROR_SUCCESS : ::GetLastError();
        if (stuck) {
            return Error::device_open("the port stopped responding");
        }
        if (err != ERROR_SUCCESS && err != ERROR_TIMEOUT) {
            return Error::device_open(win_message(err));
        }
        return static_cast<std::size_t>(n);
    }

    UniqueHandle port_;
    UniqueHandle read_event_;
    UniqueHandle write_event_;
    std::optional<std::uint32_t> last_timeout_ms_;
};

// COM port names are ASCII.
[[nodiscard]] std::string narrow_ascii(std::wstring_view text) {
    std::string out;
    for (const wchar_t ch : text) {
        out.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
    }
    return out;
}

class RegKey {
public:
    RegKey(HKEY parent, const std::wstring& path) noexcept {
        if (::RegOpenKeyExW(parent, path.c_str(), 0U, KEY_READ, &key_) != ERROR_SUCCESS) {
            key_ = nullptr;
        }
    }
    ~RegKey() {
        if (key_ != nullptr) {
            (void)::RegCloseKey(key_);
        }
    }
    RegKey(const RegKey&) = delete;
    RegKey& operator=(const RegKey&) = delete;
    RegKey(RegKey&&) = delete;
    RegKey& operator=(RegKey&&) = delete;
    [[nodiscard]] HKEY get() const noexcept { return key_; }
    [[nodiscard]] explicit operator bool() const noexcept { return key_ != nullptr; }

private:
    HKEY key_ = nullptr;
};

[[nodiscard]] std::vector<std::wstring> sub_keys(const RegKey& key) {
    std::vector<std::wstring> out;
    for (DWORD i = 0U;; ++i) {
        std::array<wchar_t, 256> name{};
        DWORD len = static_cast<DWORD>(name.size());
        if (::RegEnumKeyExW(key.get(), i, name.data(), &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            return out;
        }
        out.emplace_back(name.data(), len);
    }
}

// Ports that exist at this moment; the USB branch below also remembers unplugged ones.
[[nodiscard]] std::vector<std::wstring> active_com_ports() {
    std::vector<std::wstring> out;
    const RegKey key{HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM"};
    for (DWORD i = 0U; key; ++i) {
        std::array<wchar_t, 256> name{};
        std::array<wchar_t, 64> port{};
        DWORD name_len = static_cast<DWORD>(name.size());
        DWORD bytes = static_cast<DWORD>((port.size() - 1U) * sizeof(wchar_t));
        DWORD type = 0U;
        const LSTATUS rc = ::RegEnumValueW(
            key.get(), i, name.data(), &name_len, nullptr, &type, static_cast<BYTE*>(static_cast<void*>(port.data())), &bytes);
        if (rc == ERROR_MORE_DATA) {
            continue;
        }
        if (rc != ERROR_SUCCESS) {
            break;
        }
        if (type == REG_SZ) {
            out.emplace_back(port.data());
        }
    }
    return out;
}

} // namespace

Result<std::unique_ptr<ByteStream>> open_serial_stream(const std::string& port) {
    std::wstring path = L"\\\\.\\";
    path.append(port.begin(), port.end());
    UniqueHandle handle{::CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE, 0U, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr)};
    if (!handle) {
        const DWORD err = ::GetLastError();
        return Error::device_open(
            err == ERROR_ACCESS_DENIED ? port + " is in use by another program"
                                       : "Cannot open " + port + ": " + win_message(err));
    }
    DCB dcb{};
    dcb.DCBlength = sizeof(dcb);
    (void)::GetCommState(handle.get(), &dcb);
    dcb.BaudRate = CBR_115200; // Has no meaning on a USB port.
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.ByteSize = 8U;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fDtrControl = DTR_CONTROL_ENABLE; // The WiCAN starts the session when DTR goes up.
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fNull = FALSE;
    dcb.fAbortOnError = FALSE;
    if (::SetCommState(handle.get(), &dcb) == 0 || !SerialStream::set_timeouts(handle.get(), 1U)) {
        return Error::device_open("Cannot configure " + port + ": " + win_message(::GetLastError()));
    }
    (void)::SetupComm(handle.get(), 16384U, 16384U);
    (void)::PurgeComm(handle.get(), PURGE_RXCLEAR | PURGE_TXCLEAR | PURGE_RXABORT | PURGE_TXABORT);
    UniqueHandle read_event{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    UniqueHandle write_event{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!read_event || !write_event) {
        return Error::device_open("Cannot open " + port + ": " + win_message(::GetLastError()));
    }
    return std::unique_ptr<ByteStream>{
        std::make_unique<SerialStream>(std::move(handle), std::move(read_event), std::move(write_event))};
}

std::vector<std::string> list_usb_serial_ports(std::uint16_t vid, std::uint16_t pid) {
    std::array<wchar_t, 32> prefix{};
    (void)std::swprintf(
        prefix.data(), prefix.size(), L"VID_%04X&PID_%04X", static_cast<unsigned>(vid), static_cast<unsigned>(pid));
    const std::wstring usb_path = L"SYSTEM\\CurrentControlSet\\Enum\\USB";
    const std::vector<std::wstring> active = active_com_ports();
    std::vector<std::string> out;
    const RegKey usb{HKEY_LOCAL_MACHINE, usb_path};
    if (!usb || active.empty()) {
        return out;
    }
    for (const std::wstring& device : sub_keys(usb)) {
        // The serial function of a composite device sits under ...&MI_00.
        if (::_wcsnicmp(device.c_str(), prefix.data(), std::wcslen(prefix.data())) != 0) {
            continue;
        }
        const RegKey device_key{usb.get(), device};
        for (const std::wstring& instance : device_key ? sub_keys(device_key) : std::vector<std::wstring>{}) {
            const RegKey params{device_key.get(), instance + L"\\Device Parameters"};
            std::array<wchar_t, 64> name{};
            DWORD bytes = static_cast<DWORD>((name.size() - 1U) * sizeof(wchar_t));
            DWORD type = 0U;
            if (params && ::RegQueryValueExW(params.get(), L"PortName", nullptr, &type,
                                             static_cast<BYTE*>(static_cast<void*>(name.data())), &bytes) == ERROR_SUCCESS &&
                type == REG_SZ && std::find(active.begin(), active.end(), name.data()) != active.end()) {
                out.push_back(narrow_ascii(name.data()));
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::uint32_t> local_ipv4_addresses() {
    std::vector<std::uint32_t> out;
    ULONG size = 0U;
    if (::GetIpAddrTable(nullptr, &size, FALSE) != ERROR_INSUFFICIENT_BUFFER) {
        return out;
    }
    // MIB_IPADDRTABLE is a DWORD count followed by rows, all DWORD aligned.
    std::vector<DWORD> buf(size / sizeof(DWORD) + 1U);
    auto* table = static_cast<MIB_IPADDRTABLE*>(static_cast<void*>(buf.data()));
    if (::GetIpAddrTable(table, &size, FALSE) != NO_ERROR) {
        return out;
    }
    const std::span<const MIB_IPADDRROW> rows{&table->table[0], table->dwNumEntries};
    for (const MIB_IPADDRROW& row : rows) {
        if ((row.wType & (MIB_IPADDR_DISCONNECTED | MIB_IPADDR_DELETED)) == 0 && row.dwAddr != 0U) {
            out.push_back(ntohl(row.dwAddr));
        }
    }
    return out;
}

#else

// --- POSIX serial ports ---

namespace {

class SerialStream final : public ByteStream {
public:
    explicit SerialStream(int fd) noexcept : fd_(fd) {}
    ~SerialStream() override { close(); }

    Done write_all(std::span<const std::uint8_t> data) override {
        while (!data.empty()) {
            const ssize_t n = ::write(fd_, data.data(), data.size());
            if (n > 0) {
                data = data.subspan(static_cast<std::size_t>(n));
                continue;
            }
            if (n < 0 && !would_block(errno) && !interrupted(errno)) {
                return Error::device_open(system_message(errno));
            }
            pollfd pfd{fd_, POLLOUT, 0};
            if (::poll(&pfd, 1U, static_cast<int>(kWriteTimeoutMs)) == 0) {
                return Error::device_open("sending timed out");
            }
        }
        return ok();
    }

    Result<std::size_t> read_some(std::span<std::uint8_t> buf, std::uint32_t timeout_ms) override {
        pollfd pfd{fd_, POLLIN, 0};
        const int ready = ::poll(&pfd, 1U, static_cast<int>(timeout_ms));
        if (ready == 0 || (ready < 0 && interrupted(errno))) {
            return std::size_t{0U};
        }
        if (ready < 0) {
            return Error::device_open(system_message(errno));
        }
        const ssize_t n = ::read(fd_, buf.data(), buf.size());
        if (n > 0) {
            return static_cast<std::size_t>(n);
        }
        if (n < 0 && (would_block(errno) || interrupted(errno))) {
            return std::size_t{0U};
        }
        return Error::device_open(n == 0 ? std::string{"unplugged"} : system_message(errno));
    }

    void close() noexcept override {
        if (fd_ >= 0) {
            (void)::close(std::exchange(fd_, -1));
        }
    }

private:
    int fd_;
};

} // namespace

Result<std::unique_ptr<ByteStream>> open_serial_stream(const std::string& port) {
    const int fd = ::open(port.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        const int err = errno;
        std::string msg = "Cannot open " + port + ": " + system_message(err);
        if (err == EACCES) {
            msg += ". Add your user to the dialout group";
        }
        return Error::device_open(std::move(msg));
    }
    auto stream = std::make_unique<SerialStream>(fd);
    if (::ioctl(fd, TIOCEXCL) != 0) {
        return Error::device_open(port + " is in use by another program");
    }
    termios tio{};
    if (::tcgetattr(fd, &tio) != 0) {
        return Error::device_open(port + " is not a serial port");
    }
    ::cfmakeraw(&tio);
    tio.c_cflag |= static_cast<tcflag_t>(CLOCAL | CREAD);
    (void)::cfsetspeed(&tio, B115200); // Has no meaning on a USB port.
    if (::tcsetattr(fd, TCSANOW, &tio) != 0) {
        return Error::device_open("Cannot configure " + port + ": " + system_message(errno));
    }
    // The WiCAN starts the session when DTR goes up. Pseudo terminals have no DTR.
    int dtr = TIOCM_DTR;
    (void)::ioctl(fd, TIOCMBIS, &dtr);
    (void)::tcflush(fd, TCIOFLUSH);
    return std::unique_ptr<ByteStream>{std::move(stream)};
}

std::vector<std::string> list_usb_serial_ports(std::uint16_t vid, std::uint16_t pid) {
    std::vector<std::string> out;
    std::error_code ec;
#ifdef __APPLE__
    (void)vid;
    (void)pid;
    for (const auto& entry : std::filesystem::directory_iterator("/dev", ec)) {
        const std::string path = entry.path().string();
        if (path.starts_with("/dev/cu.usbmodem")) {
            out.push_back(path);
        }
    }
#else
    const auto read_id = [](const std::filesystem::path& file) {
        std::ifstream in(file);
        std::string text;
        in >> text;
        return text;
    };
    const auto hex4 = [](std::uint16_t v) {
        std::array<char, 8> buf{};
        (void)std::snprintf(buf.data(), buf.size(), "%04x", static_cast<unsigned>(v));
        return std::string{buf.data()};
    };
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/tty", ec)) {
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("ttyACM")) {
            continue;
        }
        // <tty>/device is the USB interface; the IDs belong to its parent device.
        std::error_code link_ec;
        const auto usb_interface = std::filesystem::canonical(entry.path() / "device", link_ec);
        if (link_ec) {
            continue;
        }
        const auto usb_device = usb_interface.parent_path();
        if (read_id(usb_device / "idVendor") == hex4(vid) && read_id(usb_device / "idProduct") == hex4(pid)) {
            out.push_back("/dev/" + name);
        }
    }
#endif
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::uint32_t> local_ipv4_addresses() {
    std::vector<std::uint32_t> out;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) {
        return out;
    }
    for (const ifaddrs* it = list; it != nullptr; it = it->ifa_next) {
        if (it->ifa_addr != nullptr && it->ifa_addr->sa_family == AF_INET && (it->ifa_flags & IFF_UP) != 0U) {
            sockaddr_in addr{};
            std::memcpy(&addr, it->ifa_addr, sizeof(addr));
            out.push_back(ntohl(addr.sin_addr.s_addr));
        }
    }
    ::freeifaddrs(list);
    return out;
}

#endif

} // namespace med9::link_private
