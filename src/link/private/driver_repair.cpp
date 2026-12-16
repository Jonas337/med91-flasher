#include "driver_repair.hpp"
#include "private/driver_repair_test_hooks.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace med9::driver_repair {
namespace {

[[nodiscard]] bool is_valid_utf8(std::string_view text) noexcept {
    std::size_t i = 0U;
    while (i < text.size()) {
        const auto b0 = static_cast<unsigned char>(text.at(i));
        if (b0 == 0x00U) {
            return false;
        }
        if (b0 <= 0x7FU) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2U && b0 <= 0xDFU) {
            if (i + 1U >= text.size()) {
                return false;
            }
            const auto b1 = static_cast<unsigned char>(text.at(i + 1U));
            if (b1 < 0x80U || b1 > 0xBFU) {
                return false;
            }
            i += 2U;
            continue;
        }
        if (b0 >= 0xE0U && b0 <= 0xEFU) {
            if (i + 2U >= text.size()) {
                return false;
            }
            const auto b1 = static_cast<unsigned char>(text.at(i + 1U));
            const auto b2 = static_cast<unsigned char>(text.at(i + 2U));
            if (b2 < 0x80U || b2 > 0xBFU) {
                return false;
            }
            if (b0 == 0xE0U) {
                if (b1 < 0xA0U || b1 > 0xBFU) {
                    return false;
                }
            } else if (b0 == 0xEDU) {
                if (b1 < 0x80U || b1 > 0x9FU) {
                    return false;
                }
            } else if (b1 < 0x80U || b1 > 0xBFU) {
                return false;
            }
            i += 3U;
            continue;
        }
        if (b0 >= 0xF0U && b0 <= 0xF4U) {
            if (i + 3U >= text.size()) {
                return false;
            }
            const auto b1 = static_cast<unsigned char>(text.at(i + 1U));
            const auto b2 = static_cast<unsigned char>(text.at(i + 2U));
            const auto b3 = static_cast<unsigned char>(text.at(i + 3U));
            if (b2 < 0x80U || b2 > 0xBFU || b3 < 0x80U || b3 > 0xBFU) {
                return false;
            }
            if (b0 == 0xF0U) {
                if (b1 < 0x90U || b1 > 0xBFU) {
                    return false;
                }
            } else if (b0 == 0xF4U) {
                if (b1 < 0x80U || b1 > 0x8FU) {
                    return false;
                }
            } else if (b1 < 0x80U || b1 > 0xBFU) {
                return false;
            }
            i += 4U;
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] std::filesystem::path utf8_to_path(std::string_view utf8) {
    if (utf8.empty() || !is_valid_utf8(utf8)) {
        return {};
    }
    try {
        std::u8string u8;
        u8.reserve(utf8.size());
        for (const char ch : utf8) {
            u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
        }
        return std::filesystem::path(u8);
    } catch (const std::exception&) {
        return {};
    }
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    try {
        const std::u8string u8 = path.u8string();
        std::string out;
        out.reserve(u8.size());
        for (const char8_t ch : u8) {
            out.push_back(static_cast<char>(ch));
        }
        return out;
    } catch (const std::exception&) {
        std::string fallback;
        const auto& native = path.native();
        fallback.reserve(native.size());
        for (const auto ch : native) {
            const auto code = static_cast<std::uint32_t>(
                static_cast<std::make_unsigned_t<std::filesystem::path::value_type>>(ch));
            fallback.push_back((code >= 0x20U && code < 0x7FU) ? static_cast<char>(code) : '?');
        }
        return fallback;
    }
}

[[nodiscard]] std::filesystem::path build_installer_path(std::string_view app_dir) {
    const std::filesystem::path base = utf8_to_path(app_dir);
    if (base.empty()) {
        return {};
    }
    return (base / kInstallerDirName / kInstallerFileName).lexically_normal();
}

struct InstallerProcessState {
    std::mutex mutex;
    bool launch_in_flight = false;
    link_private::DriverRepairTestHooks::LauncherFn mock_launcher;
    std::function<bool()> mock_running_probe;
#ifdef _WIN32
    HANDLE process_handle = nullptr;
#endif

    InstallerProcessState() = default;
    InstallerProcessState(const InstallerProcessState&) = delete;
    InstallerProcessState& operator=(const InstallerProcessState&) = delete;

    ~InstallerProcessState() {
#ifdef _WIN32
        if (process_handle != nullptr) {
            static_cast<void>(CloseHandle(process_handle));
            process_handle = nullptr;
        }
#endif
    }

    // Must be called with mutex held.
    [[nodiscard]] bool poll_running_locked() noexcept {
        if (launch_in_flight) {
            return true;
        }
        if (mock_running_probe) {
            try {
                if (mock_running_probe()) {
                    return true;
                }
            } catch (...) {
                // Treat a throwing test probe as terminated.
            }
            mock_running_probe = nullptr;
            return false;
        }
#ifdef _WIN32
        if (process_handle != nullptr) {
            const DWORD wait = WaitForSingleObject(process_handle, 0U);
            if (wait == static_cast<DWORD>(WAIT_TIMEOUT)) {
                return true;
            }
            static_cast<void>(CloseHandle(process_handle));
            process_handle = nullptr;
        }
#endif
        return false;
    }
};

InstallerProcessState& process_state() {
    static InstallerProcessState state;
    return state;
}

} // namespace

std::string resolve_installer_path(std::string_view app_dir) {
    const std::filesystem::path full = build_installer_path(app_dir);
    if (full.empty()) {
        return {};
    }
    return path_to_utf8(full);
}

bool is_installer_running() noexcept {
    try {
        InstallerProcessState& st = process_state();
        const std::lock_guard<std::mutex> lock(st.mutex);
        return st.poll_running_locked();
    } catch (...) {
        return false;
    }
}

LaunchResult launch_installer(std::string_view app_dir) {
    LaunchResult out;
    const std::filesystem::path exe_path = build_installer_path(app_dir);
    if (!exe_path.empty()) {
        out.installer_path = path_to_utf8(exe_path);
    }

    InstallerProcessState& st = process_state();
    link_private::DriverRepairTestHooks::LauncherFn mock_fn;
    {
        const std::lock_guard<std::mutex> lock(st.mutex);
        mock_fn = st.mock_launcher;
        if (st.poll_running_locked()) {
            out.status = LaunchStatus::AlreadyRunning;
            out.detail = "The OpenPort driver installer is already running.";
            return out;
        }
    }

#ifndef _WIN32
    if (!mock_fn) {
        out.status = LaunchStatus::UnsupportedPlatform;
        out.detail = "The bundled OpenPort driver installer is only available on Windows.";
        return out;
    }
#endif

    std::error_code ec;
    const auto file_status = exe_path.empty()
        ? std::filesystem::file_status{}
        : std::filesystem::status(exe_path, ec);
    if (exe_path.empty() || ec || !std::filesystem::is_regular_file(file_status)) {
        out.status = LaunchStatus::MissingInstaller;
        if (!out.installer_path.empty()) {
            out.detail =
                "Expected bundled installer at:\n" + out.installer_path +
                "\n\nDownload and run openport-winusb-setup.exe as Administrator, or place it in "
                "the drivers/ folder next to med91-flasher.exe.";
        } else {
            out.detail =
                "Could not determine the application directory for drivers/openport-winusb-setup.exe. "
                "Download and run openport-winusb-setup.exe as Administrator.";
        }
        return out;
    }

    {
        const std::lock_guard<std::mutex> lock(st.mutex);
        if (st.poll_running_locked()) {
            out.status = LaunchStatus::AlreadyRunning;
            out.detail = "The OpenPort driver installer is already running.";
            return out;
        }
        st.launch_in_flight = true;
    }

    struct InFlightReset {
        InstallerProcessState* state = nullptr;
        bool active = true;
        ~InFlightReset() {
            if (active && state != nullptr) {
                const std::lock_guard<std::mutex> lock(state->mutex);
                state->launch_in_flight = false;
            }
        }
    } guard{&st, true};

    const std::filesystem::path dir_path = exe_path.parent_path();

    if (mock_fn) {
        link_private::DriverRepairTestHooks::ExecResult exec_res = mock_fn(exe_path, dir_path);
        const std::lock_guard<std::mutex> lock(st.mutex);
        st.launch_in_flight = false;
        guard.active = false;
        switch (exec_res.outcome) {
            case link_private::DriverRepairTestHooks::ExecOutcome::Started:
                st.mock_running_probe = std::move(exec_res.is_still_running);
                out.status = LaunchStatus::Started;
                out.detail = std::move(exec_res.detail);
                return out;
            case link_private::DriverRepairTestHooks::ExecOutcome::UserCancelled:
                out.status = LaunchStatus::UserCancelled;
                out.detail = exec_res.detail.empty()
                    ? std::string{"Administrator permission was cancelled."}
                    : std::move(exec_res.detail);
                return out;
            case link_private::DriverRepairTestHooks::ExecOutcome::Failed:
                out.status = LaunchStatus::Failed;
                out.detail = exec_res.detail.empty()
                    ? std::string{"Failed to start openport-winusb-setup.exe."}
                    : std::move(exec_res.detail);
                return out;
        }
        out.status = LaunchStatus::Failed;
        return out;
    }

#ifdef _WIN32
    const std::wstring exe_w = exe_path.wstring();
    const std::wstring dir_w = dir_path.wstring();

    // Use ShellExecuteExW with "runas" (equivalent to ShellExecuteW(..., L"runas", ...))
    // so we receive ERROR_CANCELLED directly and get hProcess to track completion without casts.
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = static_cast<DWORD>(sizeof(sei));
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = nullptr;
    sei.lpVerb = L"runas";
    sei.lpFile = exe_w.c_str();
    sei.lpParameters = nullptr;
    sei.lpDirectory = dir_w.empty() ? nullptr : dir_w.c_str();
    sei.nShow = SW_SHOWNORMAL;

    const BOOL launched = ShellExecuteExW(&sei);
    const DWORD last_err = (launched == FALSE) ? GetLastError() : 0UL;

    {
        const std::lock_guard<std::mutex> lock(st.mutex);
        st.launch_in_flight = false;
        guard.active = false;
        if (launched != FALSE) {
            if (st.process_handle != nullptr) {
                static_cast<void>(CloseHandle(st.process_handle));
            }
            st.process_handle = sei.hProcess;
            out.status = LaunchStatus::Started;
            return out;
        }
    }

    if (last_err == static_cast<DWORD>(ERROR_CANCELLED)) {
        out.status = LaunchStatus::UserCancelled;
        out.detail =
            "Administrator permission was cancelled. Click \"Fix OpenPort Driver\" again when ready.";
        return out;
    }

    out.status = LaunchStatus::Failed;
    out.detail =
        "Failed to start openport-winusb-setup.exe (Windows error " + std::to_string(last_err) +
        "). Run the installer manually as Administrator from:\n" + out.installer_path;
    return out;
#else
    {
        const std::lock_guard<std::mutex> lock(st.mutex);
        st.launch_in_flight = false;
        guard.active = false;
    }
    out.status = LaunchStatus::UnsupportedPlatform;
    out.detail = "The bundled OpenPort driver installer is only available on Windows.";
    return out;
#endif
}

} // namespace med9::driver_repair

namespace med9::link_private {

void DriverRepairTestHooks::set_launcher(LauncherFn fn) {
    driver_repair::InstallerProcessState& st = driver_repair::process_state();
    const std::lock_guard<std::mutex> lock(st.mutex);
    st.mock_launcher = std::move(fn);
    st.mock_running_probe = nullptr;
    st.launch_in_flight = false;
#ifdef _WIN32
    if (st.process_handle != nullptr) {
        static_cast<void>(CloseHandle(st.process_handle));
        st.process_handle = nullptr;
    }
#endif
}

} // namespace med9::link_private
