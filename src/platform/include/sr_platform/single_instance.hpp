#pragma once

#include "sr_platform/win_raii.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace sr::platform {

inline constexpr ULONG_PTR kIpcCopyDataMagic = 0x53524D31u; // 'SRM1'

enum class IpcCommandKind : uint32_t {
    ActivatePanel = 1,
    OpenPanel     = 2,
    ClosePanel    = 3,
    Exit          = 4,
    Status        = 5,
};

struct InstanceNames {
    uint64_t     dir_hash = 0;
    std::wstring mutex_name;       // Local\SonicRouteMini_Inst_<16hex>
    std::wstring host_window_name; // SonicRouteMini_Host_<16hex> (used as both window class & title)
};

// Computes deterministic data-dir-scoped mutex and host window names.
[[nodiscard]] InstanceNames BuildInstanceNames(std::wstring_view data_dir);

// Data-dir-scoped single-instance guard (zero idle background threads).
class SingleInstanceGuard {
public:
    SingleInstanceGuard() noexcept = default;
    ~SingleInstanceGuard() noexcept = default;

    SingleInstanceGuard(const SingleInstanceGuard&) = delete;
    SingleInstanceGuard& operator=(const SingleInstanceGuard&) = delete;
    SingleInstanceGuard(SingleInstanceGuard&&) noexcept = default;
    SingleInstanceGuard& operator=(SingleInstanceGuard&&) noexcept = default;

    // Acquires Local\SonicRouteMini_Inst_<16hex>.
    // Returns true if this process is the primary instance; false if already running or error.
    [[nodiscard]] bool TryAcquire(std::wstring_view data_dir, DWORD* out_win32_error = nullptr);
    void Release() noexcept;

    [[nodiscard]] bool IsPrimary() const noexcept { return static_cast<bool>(mutex_); }
    [[nodiscard]] const InstanceNames& Names() const noexcept { return names_; }

private:
    UniqueHandle  mutex_;
    InstanceNames names_{};
};

struct IpcReceivedCommand {
    IpcCommandKind kind = IpcCommandKind::ActivatePanel;
    std::wstring   reply_pipe_name;
};

// Primary host window WM_COPYDATA parser (returns true if message is a valid SonicRoute Mini IPC command).
[[nodiscard]] bool TryParseIpcCopyData(LPARAM lparam, IpcReceivedCommand& out_cmd);

// Primary host window one-shot reply helper for IpcCommandKind::Status (zero background threads).
[[nodiscard]] bool WriteIpcReply(std::wstring_view reply_pipe_name, std::string_view utf8_reply_json) noexcept;

// Secondary process IPC sender:
//   FindWindowW(class_name, title) + AllowSetForegroundWindow + SendMessageTimeoutW(WM_COPYDATA).
//   For Status, hosts a one-shot local named pipe on the caller side to receive JSON reply.
[[nodiscard]] bool SendCommandToPrimary(
    std::wstring_view data_dir,
    IpcCommandKind    command,
    std::string*      out_reply_json = nullptr,
    uint32_t          timeout_ms = 3000);

} // namespace sr::platform
