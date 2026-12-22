#include "private/j2534_library_win.hpp"
#include "private/j2534_api.hpp"
#include "private/j2534_can_port.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bit>
#include <filesystem>
#include <system_error>
#include <utility>

namespace med9::link_private {
namespace {

template <typename Fn>
void resolve(HMODULE lib, const char* name, Fn& out) noexcept {
    out = std::bit_cast<Fn>(::GetProcAddress(lib, name));
}

[[nodiscard]] HostOpenResult load_failed(std::string message) {
    HostOpenResult out;
    out.health = LinkHealth::OpenFailed;
    out.guidance = message;
    out.error = Error::device_open(std::move(message));
    return out;
}

} // namespace

HostOpenResult open_j2534_dll(const std::string& dll_path) {
    const std::filesystem::path path{std::u8string(dll_path.begin(), dll_path.end())};
    // The altered search path finds the DLLs a driver keeps in its own folder.
    HMODULE lib = ::LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (lib == nullptr) {
        const int err = static_cast<int>(::GetLastError());
        std::string msg = "Cannot load the J2534 driver " + dll_path + ": " +
                          std::system_category().message(err) + " (error " + std::to_string(err) + ")";
        if (err == ERROR_MOD_NOT_FOUND) {
            msg += ". A component it needs is missing, often the Visual C++ x86 redistributable";
        }
        return load_failed(std::move(msg));
    }
    J2534Functions api;
    resolve(lib, "PassThruOpen", api.open);
    resolve(lib, "PassThruClose", api.close);
    resolve(lib, "PassThruConnect", api.connect);
    resolve(lib, "PassThruDisconnect", api.disconnect);
    resolve(lib, "PassThruReadMsgs", api.read_msgs);
    resolve(lib, "PassThruWriteMsgs", api.write_msgs);
    resolve(lib, "PassThruStartMsgFilter", api.start_filter);
    resolve(lib, "PassThruGetLastError", api.get_last_error);
    resolve(lib, "PassThruIoctl", api.ioctl);
    resolve(lib, "PassThruStartPeriodicMsg", api.start_periodic);
    resolve(lib, "PassThruStopPeriodicMsg", api.stop_periodic);
    if (!api.has_required()) {
        (void)::FreeLibrary(lib);
        return load_failed(dll_path + " is not a J2534 v04.04 driver (PassThru functions are missing)");
    }
    return open_j2534_session(api, [lib] { (void)::FreeLibrary(lib); });
}

} // namespace med9::link_private
