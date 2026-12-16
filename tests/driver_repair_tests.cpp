#include "doctest/doctest.h"

#include "engine/engine.hpp"
#include "link/driver_repair.hpp"
#include "link/private/driver_repair_test_hooks.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace {

struct ScopedHookReset {
    ~ScopedHookReset() { med9::link_private::DriverRepairTestHooks::set_launcher({}); }
};

struct ScopedTempDir {
    std::filesystem::path root;

    ScopedTempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = std::filesystem::temp_directory_path() /
               ("med9_driver_repair_test_" + std::to_string(stamp));
        std::filesystem::create_directories(root);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

std::string path_to_utf8_test(const std::filesystem::path& p) {
    const std::u8string u8 = p.u8string();
    std::string out;
    out.reserve(u8.size());
    for (const char8_t ch : u8) {
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

} // namespace

TEST_CASE("driver_repair: path resolution normalizes app_dir cleanly") {
    CHECK(med9::resolve_driver_installer_path("").empty());
    CHECK(med9::driver_repair::resolve_installer_path("").empty());

    // Invalid UTF-8 bytes must fail safely without throwing.
    const std::string bad_utf8 = std::string{"abc"} + static_cast<char>(0xFF) + "def";
    CHECK(med9::resolve_driver_installer_path(bad_utf8).empty());

    const std::filesystem::path expected_spaced =
        (std::filesystem::path{"C:/Program Files/MED9 Flasher"} / "drivers" /
         "openport-winusb-setup.exe")
            .lexically_normal();
    CHECK(med9::resolve_driver_installer_path("C:/Program Files/MED9 Flasher") ==
          path_to_utf8_test(expected_spaced));
    CHECK(med9::resolve_driver_installer_path("C:/Program Files/MED9 Flasher/") ==
          path_to_utf8_test(expected_spaced));
    CHECK(med9::resolve_driver_installer_path("C:/Program Files/MED9 Flasher/.") ==
          path_to_utf8_test(expected_spaced));
    CHECK(med9::driver_repair::resolve_installer_path("C:/Program Files/MED9 Flasher") ==
          med9::resolve_driver_installer_path("C:/Program Files/MED9 Flasher"));
}

TEST_CASE("driver_repair: missing installer and directory edge cases return fallback guidance") {
    ScopedHookReset hook_reset;
    ScopedTempDir tmp;

    int calls = 0;
    med9::link_private::DriverRepairTestHooks::set_launcher(
        [&](const std::filesystem::path&, const std::filesystem::path&) {
            ++calls;
            return med9::link_private::DriverRepairTestHooks::ExecResult{
                med9::link_private::DriverRepairTestHooks::ExecOutcome::Started, "", {}};
        });

    // Empty app_dir -> MissingInstaller without calling launcher.
    const med9::DriverRepairResult empty_res = med9::launch_driver_installer("");
    CHECK(empty_res.status == med9::DriverRepairLaunch::MissingInstaller);
    CHECK(empty_res.detail.find("openport-winusb-setup.exe") != std::string::npos);
    CHECK(calls == 0);

    // Missing file inside real app_dir -> MissingInstaller with expected path in detail.
    const std::string app_dir = path_to_utf8_test(tmp.root);
    const med9::DriverRepairResult missing_res = med9::launch_driver_installer(app_dir);
    CHECK(missing_res.status == med9::DriverRepairLaunch::MissingInstaller);
    CHECK(missing_res.installer_path == med9::resolve_driver_installer_path(app_dir));
    CHECK(missing_res.detail.find("openport-winusb-setup.exe") != std::string::npos);
    CHECK(missing_res.detail.find("drivers/") != std::string::npos);
    CHECK(calls == 0);

    // A directory at the installer path must not be treated as a launchable binary.
    std::filesystem::create_directories(tmp.root / "drivers" / "openport-winusb-setup.exe");
    const med9::DriverRepairResult dir_res = med9::launch_driver_installer(app_dir);
    CHECK(dir_res.status == med9::DriverRepairLaunch::MissingInstaller);
    CHECK(calls == 0);
}

TEST_CASE("driver_repair: duplicate launch prevention, UAC cancellation, and completion") {
    ScopedHookReset hook_reset;
    ScopedTempDir tmp;

    const std::filesystem::path drivers_dir = tmp.root / "drivers";
    const std::filesystem::path installer = drivers_dir / "openport-winusb-setup.exe";
    std::filesystem::create_directories(drivers_dir);
    {
        std::ofstream out(installer, std::ios::binary);
        out << "stub";
    }

    const std::string app_dir = path_to_utf8_test(tmp.root);
    std::atomic<bool> running{false};
    int launch_count = 0;
    std::filesystem::path seen_exe;
    std::filesystem::path seen_dir;
    auto next_outcome = med9::link_private::DriverRepairTestHooks::ExecOutcome::Started;
    std::string next_detail;

    med9::link_private::DriverRepairTestHooks::set_launcher(
        [&](const std::filesystem::path& exe_path, const std::filesystem::path& working_dir) {
            ++launch_count;
            seen_exe = exe_path;
            seen_dir = working_dir;
            med9::link_private::DriverRepairTestHooks::ExecResult r;
            r.outcome = next_outcome;
            r.detail = next_detail;
            if (next_outcome == med9::link_private::DriverRepairTestHooks::ExecOutcome::Started) {
                running.store(true, std::memory_order_release);
                r.is_still_running = [&running]() {
                    return running.load(std::memory_order_acquire);
                };
            }
            return r;
        });

    CHECK_FALSE(med9::is_driver_installer_running());

    // 1. Successful launch tracks active process and passes exact exe + working dir.
    const med9::DriverRepairResult first = med9::launch_driver_installer(app_dir);
    CHECK(first.status == med9::DriverRepairLaunch::Started);
    CHECK(launch_count == 1);
    CHECK(seen_exe == installer.lexically_normal());
    CHECK(seen_dir == drivers_dir.lexically_normal());
    CHECK(med9::is_driver_installer_running());

    // 2. Duplicate launch while running is rejected without re-invoking the launcher.
    const med9::DriverRepairResult dup = med9::launch_driver_installer(app_dir);
    CHECK(dup.status == med9::DriverRepairLaunch::AlreadyRunning);
    CHECK(launch_count == 1);
    CHECK(med9::is_driver_installer_running());

    // 3. Once installer exits, running flag clears and subsequent actions are allowed.
    running.store(false, std::memory_order_release);
    CHECK_FALSE(med9::is_driver_installer_running());

    // 4. User cancelling UAC returns UserCancelled and leaves running state false.
    next_outcome = med9::link_private::DriverRepairTestHooks::ExecOutcome::UserCancelled;
    next_detail = "UAC prompt cancelled";
    const med9::DriverRepairResult cancelled = med9::launch_driver_installer(app_dir);
    CHECK(cancelled.status == med9::DriverRepairLaunch::UserCancelled);
    CHECK(cancelled.detail == "UAC prompt cancelled");
    CHECK(launch_count == 2);
    CHECK_FALSE(med9::is_driver_installer_running());

    // 5. Generic failure returns Failed with detail and allows retry.
    next_outcome = med9::link_private::DriverRepairTestHooks::ExecOutcome::Failed;
    next_detail = "Windows error 5";
    const med9::DriverRepairResult failed = med9::launch_driver_installer(app_dir);
    CHECK(failed.status == med9::DriverRepairLaunch::Failed);
    CHECK(failed.detail == "Windows error 5");
    CHECK(launch_count == 3);
    CHECK_FALSE(med9::is_driver_installer_running());

    // 6. Retry after failure/cancel starts cleanly.
    next_outcome = med9::link_private::DriverRepairTestHooks::ExecOutcome::Started;
    next_detail.clear();
    const med9::DriverRepairResult retry = med9::launch_driver_installer(app_dir);
    CHECK(retry.status == med9::DriverRepairLaunch::Started);
    CHECK(launch_count == 4);
    CHECK(med9::is_driver_installer_running());
}
