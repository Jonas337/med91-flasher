#pragma once

#include <string>
#include <string_view>

namespace med9::driver_repair {

enum class LaunchStatus {
    Started,
    AlreadyRunning,
    MissingInstaller,
    UserCancelled,
    Failed,
    UnsupportedPlatform,
};

struct LaunchResult {
    LaunchStatus status = LaunchStatus::Failed;
    std::string installer_path;
    std::string detail;
};

inline constexpr std::string_view kInstallerDirName = "drivers";
inline constexpr std::string_view kInstallerFileName = "openport-winusb-setup.exe";

// Resolves <app_dir>/drivers/openport-winusb-setup.exe as a normalized UTF-8 path
// (returns empty string when app_dir is empty or invalid UTF-8).
[[nodiscard]] std::string resolve_installer_path(std::string_view app_dir);

// Checks that <app_dir>/drivers/openport-winusb-setup.exe exists, guards against
// duplicate launches while an earlier run is still active, and starts it elevated
// via Windows UAC ("runas"). Never called automatically.
[[nodiscard]] LaunchResult launch_installer(std::string_view app_dir);

// Returns true while a previously launched driver installer process is still running.
[[nodiscard]] bool is_installer_running() noexcept;

} // namespace med9::driver_repair
