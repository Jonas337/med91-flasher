#pragma once

#include "driver_repair.hpp"

#include <filesystem>
#include <functional>
#include <string>

namespace med9::link_private {

struct DriverRepairTestHooks {
    enum class ExecOutcome {
        Started,
        UserCancelled,
        Failed,
    };

    struct ExecResult {
        ExecOutcome outcome = ExecOutcome::Failed;
        std::string detail;
        std::function<bool()> is_still_running;
    };

    using LauncherFn = std::function<ExecResult(
        const std::filesystem::path& exe_path,
        const std::filesystem::path& working_dir)>;

    // Installs a mock elevated launcher for tests (works on all platforms).
    // Pass an empty LauncherFn to restore production behavior and clear mock state.
    static void set_launcher(LauncherFn fn);
};

} // namespace med9::link_private
