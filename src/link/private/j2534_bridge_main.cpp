// med91-j2534-bridge.exe: loads a 32-bit J2534 driver for the 64-bit flasher (see j2534_bridge.hpp).
// Started by the flasher with the name of a pipe; useless on its own.

#include "private/j2534_bridge.hpp"
#include "private/j2534_library_win.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <cstdint>
#include <span>
#include <string>

namespace {

[[nodiscard]] bool read_exact(HANDLE pipe, std::span<std::uint8_t> out) {
    while (!out.empty()) {
        DWORD n = 0U;
        if (::ReadFile(pipe, out.data(), static_cast<DWORD>(out.size()), &n, nullptr) == 0 || n == 0U) {
            return false;
        }
        out = out.subspan(n);
    }
    return true;
}

[[nodiscard]] bool write_exact(HANDLE pipe, std::span<const std::uint8_t> data) {
    while (!data.empty()) {
        DWORD n = 0U;
        if (::WriteFile(pipe, data.data(), static_cast<DWORD>(data.size()), &n, nullptr) == 0 || n == 0U) {
            return false;
        }
        data = data.subspan(n);
    }
    return true;
}

} // namespace

int WINAPI wWinMain(HINSTANCE /*instance*/, HINSTANCE /*prev*/, PWSTR args, int /*show*/) {
    const std::wstring name = args != nullptr ? args : L"";
    if (!name.starts_with(L"\\\\.\\pipe\\med91-")) {
        ::MessageBoxW(nullptr, L"This helper is started by MED9.1 Flasher.", L"MED9.1 Flasher", MB_OK);
        return 2;
    }
    const HANDLE pipe =
        ::CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0U, nullptr, OPEN_EXISTING, 0U, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        return 3;
    }
    {
        med9::link_private::BridgeServer server{&med9::link_private::open_j2534_dll};
        std::array<std::uint8_t, 4> head{};
        while (read_exact(pipe, head)) {
            const std::uint32_t len = static_cast<std::uint32_t>(head[0]) |
                                      (static_cast<std::uint32_t>(head[1]) << 8U) |
                                      (static_cast<std::uint32_t>(head[2]) << 16U) |
                                      (static_cast<std::uint32_t>(head[3]) << 24U);
            if (len == 0U || len > med9::link_private::kMaxBridgeMessage) {
                break;
            }
            med9::Bytes request(len);
            if (!read_exact(pipe, request)) {
                break;
            }
            const med9::Bytes reply = server.handle(request);
            const auto n = static_cast<std::uint32_t>(reply.size());
            head = {static_cast<std::uint8_t>(n & 0xFFU), static_cast<std::uint8_t>((n >> 8U) & 0xFFU),
                    static_cast<std::uint8_t>((n >> 16U) & 0xFFU), static_cast<std::uint8_t>((n >> 24U) & 0xFFU)};
            if (!write_exact(pipe, head) || !write_exact(pipe, reply)) {
                break;
            }
        }
        // The server closes the driver here when the flasher has gone away.
    }
    (void)::CloseHandle(pipe);
    return 0;
}
