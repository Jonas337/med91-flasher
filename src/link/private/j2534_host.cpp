#include "private/can_port.hpp"

#ifndef _WIN32

namespace med9::link_private {

LinkHost make_j2534_host() {
    LinkHost host;
    host.probe = [] { return HostProbe{}; };
    return host;
}

} // namespace med9::link_private

#else

#include "private/j2534_api.hpp"
#include "private/j2534_bridge.hpp"
#include "private/j2534_library_win.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace med9::link_private {
namespace {

constexpr std::string_view kPrefix = "j2534:";
constexpr const wchar_t* kBridgeName = L"med91-j2534-bridge.exe";
constexpr DWORD kPipeBuffer = 64U * 1024U;
constexpr DWORD kStartTimeoutMs = 10'000U;
constexpr DWORD kWaitSliceMs = 50U;

[[nodiscard]] std::string to_utf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

[[nodiscard]] std::filesystem::path from_utf8(std::string_view text) {
    return std::filesystem::path{std::u8string(text.begin(), text.end())};
}

[[nodiscard]] std::string win_error(DWORD code) {
    return std::system_category().message(static_cast<int>(code)) + " (error " + std::to_string(code) + ")";
}

struct HandleCloser {
    void operator()(HANDLE h) const noexcept { (void)::CloseHandle(h); }
};
using Handle = std::unique_ptr<void, HandleCloser>;

[[nodiscard]] Handle own(HANDLE h) noexcept { return Handle{h == INVALID_HANDLE_VALUE ? nullptr : h}; }

// The helper process and the pipe to it.
class PipeChannel final : public BridgeChannel {
public:
    ~PipeChannel() override { PipeChannel::close(); }

    Done start(const std::filesystem::path& exe) {
        static unsigned counter = 0U;
        const std::wstring name = L"\\\\.\\pipe\\med91-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(::GetTickCount64()) + L"-" + std::to_wstring(++counter);
        event_ = own(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        pipe_ = own(::CreateNamedPipeW(
            name.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1U, kPipeBuffer, kPipeBuffer, 0U, nullptr));
        if (event_ == nullptr || pipe_ == nullptr) {
            return Error::device_open("Cannot create the J2534 helper pipe: " + win_error(::GetLastError()));
        }
        // Ends the helper together with this program, even while a driver call hangs.
        job_ = own(::CreateJobObjectW(nullptr, nullptr));
        if (job_ != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            (void)::SetInformationJobObject(job_.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits));
        }
        std::wstring cmd = L"\"" + exe.wstring() + L"\" " + name;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                             nullptr, &si, &pi) == 0) {
            return Error::device_open("Cannot start " + to_utf8(exe) + ": " + win_error(::GetLastError()));
        }
        process_ = own(pi.hProcess);
        (void)::CloseHandle(pi.hThread);
        if (job_ != nullptr) {
            (void)::AssignProcessToJobObject(job_.get(), process_.get());
        }
        OVERLAPPED ov = fresh_overlapped();
        if (::ConnectNamedPipe(pipe_.get(), &ov) == 0) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_IO_PENDING) {
                MED9_TRY(n, finish(ov, deadline_in(kStartTimeoutMs), nullptr));
                (void)n;
            } else if (err != ERROR_PIPE_CONNECTED) {
                return Error::device_open("The J2534 helper did not connect: " + win_error(err));
            }
        }
        return ok();
    }

    Result<Bytes> exchange(
        std::span<const std::uint8_t> request,
        std::uint32_t timeout_ms,
        const std::atomic<bool>* cancel) override {
        const std::uint64_t deadline = deadline_in(timeout_ms);
        const auto len = static_cast<std::uint32_t>(request.size());
        Bytes out;
        out.reserve(4U + request.size());
        for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
            out.push_back(static_cast<std::uint8_t>((len >> shift) & 0xFFU));
        }
        out.insert(out.end(), request.begin(), request.end());
        MED9_TRY_DONE(transfer_all(std::span<std::uint8_t>{out}, true, deadline, cancel));

        std::array<std::uint8_t, 4> head{};
        MED9_TRY_DONE(transfer_all(head, false, deadline, cancel));
        std::uint32_t reply_len = 0U;
        for (std::size_t i = 0U; i < head.size(); ++i) {
            reply_len |= static_cast<std::uint32_t>(head.at(i)) << (8U * i);
        }
        if (reply_len == 0U || reply_len > kMaxBridgeMessage) {
            return Error::device_open("The J2534 helper sent garbled data");
        }
        Bytes reply(reply_len);
        MED9_TRY_DONE(transfer_all(reply, false, deadline, cancel));
        return reply;
    }

    void close() noexcept override {
        pipe_.reset(); // The helper ends when its pipe does.
        if (process_ != nullptr) {
            if (::WaitForSingleObject(process_.get(), 2'000U) != WAIT_OBJECT_0) {
                (void)::TerminateProcess(process_.get(), 1U);
            }
            process_.reset();
        }
        job_.reset();
    }

private:
    [[nodiscard]] static std::uint64_t deadline_in(std::uint32_t ms) noexcept { return ::GetTickCount64() + ms; }

    [[nodiscard]] OVERLAPPED fresh_overlapped() noexcept {
        OVERLAPPED ov{};
        ov.hEvent = event_.get();
        (void)::ResetEvent(event_.get());
        return ov;
    }

    Done transfer_all(
        std::span<std::uint8_t> buf,
        bool write,
        std::uint64_t deadline,
        const std::atomic<bool>* cancel) {
        while (!buf.empty()) {
            OVERLAPPED ov = fresh_overlapped();
            const auto size = static_cast<DWORD>(buf.size());
            const BOOL done = write ? ::WriteFile(pipe_.get(), buf.data(), size, nullptr, &ov)
                                    : ::ReadFile(pipe_.get(), buf.data(), size, nullptr, &ov);
            if (done == 0 && ::GetLastError() != ERROR_IO_PENDING) {
                return helper_gone();
            }
            MED9_TRY(n, finish(ov, deadline, cancel));
            if (n == 0U) {
                return helper_gone();
            }
            buf = buf.subspan(n);
        }
        return ok();
    }

    // Waits for an overlapped operation; it is always finished or cancelled on return.
    Result<DWORD> finish(OVERLAPPED& ov, std::uint64_t deadline, const std::atomic<bool>* cancel) {
        for (;;) {
            const std::array<HANDLE, 2> waits = {event_.get(), process_.get()};
            const DWORD got = ::WaitForMultipleObjects(2U, waits.data(), FALSE, kWaitSliceMs);
            DWORD n = 0U;
            if (got == WAIT_OBJECT_0) {
                return ::GetOverlappedResult(pipe_.get(), &ov, &n, TRUE) != 0 ? Result<DWORD>{n}
                                                                              : Result<DWORD>{helper_gone()};
            }
            const bool cancelled = cancel != nullptr && cancel->load(std::memory_order_acquire);
            const bool timed_out = ::GetTickCount64() >= deadline;
            if (got == WAIT_TIMEOUT && !cancelled && !timed_out) {
                continue;
            }
            (void)::CancelIoEx(pipe_.get(), &ov);
            (void)::GetOverlappedResult(pipe_.get(), &ov, &n, TRUE);
            if (cancelled) {
                (void)::TerminateProcess(process_.get(), 1U);
                return Error::aborted("J2534 open cancelled");
            }
            if (timed_out && got == WAIT_TIMEOUT) {
                (void)::TerminateProcess(process_.get(), 1U);
                return Error::device_open("The J2534 driver stopped answering");
            }
            return helper_gone();
        }
    }

    [[nodiscard]] static Error helper_gone() {
        return Error::device_open("The J2534 driver crashed or its helper was closed");
    }

    Handle event_;
    Handle pipe_;
    Handle job_;
    Handle process_;
};

[[nodiscard]] std::filesystem::path bridge_path() {
    std::wstring buf(32'768U, L'\0');
    const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(n);
    return std::filesystem::path{buf}.parent_path() / kBridgeName;
}

[[nodiscard]] DllMachine machine_of(const std::filesystem::path& dll) {
    Bytes head(4096U);
    std::ifstream in(dll, std::ios::binary);
    in.read(static_cast<char*>(static_cast<void*>(head.data())), static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));
    return parse_pe_machine(head);
}

struct InstalledDriver {
    std::string name;
    std::string dll;
};

[[nodiscard]] std::optional<std::wstring> reg_string(HKEY key, const wchar_t* value) {
    std::array<wchar_t, 1024> buf{};
    DWORD bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    if (::RegGetValueW(key, nullptr, value, RRF_RT_REG_SZ, nullptr, buf.data(), &bytes) != ERROR_SUCCESS ||
        buf.front() == L'\0') {
        return std::nullopt;
    }
    return std::wstring{buf.data()};
}

void collect_drivers(REGSAM view, std::vector<InstalledDriver>& out) {
    HKEY root = nullptr;
    if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\PassThruSupport.04.04", 0U, KEY_READ | view, &root) !=
        ERROR_SUCCESS) {
        return;
    }
    for (DWORD i = 0U;; ++i) {
        std::array<wchar_t, 256> name{};
        DWORD len = static_cast<DWORD>(name.size());
        if (::RegEnumKeyExW(root, i, name.data(), &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        HKEY key = nullptr;
        if (::RegOpenKeyExW(root, name.data(), 0U, KEY_READ | view, &key) != ERROR_SUCCESS) {
            continue;
        }
        // TP2.0 needs raw CAN; a driver that says it has none is left out.
        DWORD can = 1U;
        DWORD bytes = sizeof(can);
        (void)::RegGetValueW(key, nullptr, L"CAN", RRF_RT_REG_DWORD, nullptr, &can, &bytes);
        const auto dll = reg_string(key, L"FunctionLibrary");
        const auto display = reg_string(key, L"Name");
        (void)::RegCloseKey(key);
        std::error_code ec;
        if (can == 0U || !dll.has_value() || !std::filesystem::is_regular_file(*dll, ec)) {
            continue;
        }
        InstalledDriver drv{to_utf8(display.value_or(name.data())), to_utf8(*dll)};
        const bool known = std::any_of(out.begin(), out.end(), [&](const InstalledDriver& other) {
            return ::_wcsicmp(from_utf8(other.dll).c_str(), dll->c_str()) == 0;
        });
        if (!known) {
            out.push_back(std::move(drv));
        }
    }
    (void)::RegCloseKey(root);
}

// The WiCAN driver sends raw CAN frames without waiting for the bus unless told otherwise,
// which would defeat the frame spacing TP2.0 needs. The helper inherits this setting.
void prepare_driver_environment() {
    constexpr const wchar_t* kName = L"WICAN_J2534_WRITE_WAIT";
    if (::GetEnvironmentVariableW(kName, nullptr, 0U) == 0U) {
        (void)::SetEnvironmentVariableW(kName, L"1");
    }
}

[[nodiscard]] HostOpenResult open_driver(std::string_view id, const std::atomic<bool>* cancel) {
    const std::string dll{id.substr(std::min(id.size(), kPrefix.size()))};
    prepare_driver_environment();
    if (machine_of(from_utf8(dll)) == DllMachine::X64) {
        return open_j2534_dll(dll);
    }
    auto channel = std::make_unique<PipeChannel>();
    const Done started = channel->start(bridge_path());
    if (!started.ok()) {
        HostOpenResult out;
        out.health = LinkHealth::OpenFailed;
        out.guidance = started.error().message;
        out.error = started.error();
        return out;
    }
    return open_bridged_port(std::move(channel), dll, cancel);
}

// What probing learned, kept so that each poll does not reread the DLLs.
struct KnownDrivers {
    std::map<std::string, DllMachine> machines; // by DLL path
    std::map<std::string, std::string, std::less<>> labels; // by endpoint ID
};

[[nodiscard]] HostProbe probe_drivers(KnownDrivers& known) {
    std::vector<InstalledDriver> drivers;
    collect_drivers(KEY_WOW64_32KEY, drivers);
    collect_drivers(KEY_WOW64_64KEY, drivers);
    std::error_code ec;
    const bool have_bridge = std::filesystem::is_regular_file(bridge_path(), ec);

    HostProbe out;
    for (const InstalledDriver& drv : drivers) {
        const auto [it, fresh] = known.machines.try_emplace(drv.dll, DllMachine::Unknown);
        if (fresh) {
            it->second = machine_of(from_utf8(drv.dll));
        }
        CableChoice choice;
        choice.id = std::string{kPrefix} + drv.dll;
        choice.label = "J2534: " + drv.name;
        choice.manual_only = true;
        known.labels[choice.id] = choice.label;
        if (it->second == DllMachine::Unknown) {
            choice.ready = false;
            choice.issue = LinkHealth::OpenFailed;
            choice.guidance = drv.dll + " is not a driver for this kind of computer.";
        } else if (it->second == DllMachine::X86 && !have_bridge) {
            choice.ready = false;
            choice.issue = LinkHealth::OpenFailed;
            choice.guidance = "This is a 32-bit J2534 driver. It needs the optional helper med91-j2534-bridge.exe "
                              "in the same folder as med91-flasher.exe.";
        }
        out.choices.push_back(std::move(choice));
    }
    return out;
}

} // namespace

LinkHost make_j2534_host() {
    const auto known = std::make_shared<KnownDrivers>();
    LinkHost host;
    host.probe = [known] { return probe_drivers(*known); };
    host.open_cancellable = [known](std::string_view id, const std::atomic<bool>* cancel) {
        HostOpenResult out = open_driver(id, cancel);
        if (const auto it = known->labels.find(id); it != known->labels.end()) {
            out.label = it->second;
        }
        return out;
    };
    return host;
}

} // namespace med9::link_private

#endif
