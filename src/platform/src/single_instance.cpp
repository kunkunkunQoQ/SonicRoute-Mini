#include "sr_platform/single_instance.hpp"

#include <cstdio>
#include <cwchar>

namespace sr::platform {

namespace {

inline constexpr wchar_t kReplyPipePrefix[] = L"\\\\.\\pipe\\SonicRouteMini_Reply_";
inline constexpr size_t  kMaxIpcReplyBytes  = 64u * 1024u;

struct IpcMessagePayload {
    uint32_t version = 1;
    uint32_t command = 0;
    wchar_t  reply_pipe_name[96]{};
};

std::wstring NormalizeDirForHash(std::wstring_view dir) {
    std::wstring norm(dir);
    for (wchar_t& c : norm) {
        if (c == L'/') c = L'\\';
    }
    while (norm.size() > 3 && norm.back() == L'\\') {
        norm.pop_back();
    }
    return norm;
}

bool IsValidReplyPipeName(std::wstring_view pipe_name) noexcept {
    constexpr std::wstring_view kPrefix(kReplyPipePrefix);
    if (pipe_name.size() <= kPrefix.size()) {
        return false;
    }
    if (pipe_name.compare(0, kPrefix.size(), kPrefix) != 0) {
        return false;
    }
    for (size_t i = kPrefix.size(); i < pipe_name.size(); ++i) {
        const wchar_t c = pipe_name[i];
        const bool ok = (c >= L'0' && c <= L'9')
                     || (c >= L'a' && c <= L'z')
                     || (c >= L'A' && c <= L'Z')
                     || c == L'_' || c == L'-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

void CancelAndDrain(HANDLE pipe, OVERLAPPED& pending) noexcept {
    // CancelIoEx requests cancellation asynchronously. Keep the stack buffer,
    // event and OVERLAPPED alive until the kernel has finished with them.
    (void)::CancelIoEx(pipe, &pending);
    DWORD ignored = 0;
    (void)::GetOverlappedResult(pipe, &pending, &ignored, TRUE);
}

bool ReadOverlappedPipeAll(HANDLE pipe, HANDLE event, std::string& out_data, uint32_t timeout_ms) {
    out_data.clear();
    char buf[4096]{};

    while (out_data.size() < kMaxIpcReplyBytes) {
        ::ResetEvent(event);
        OVERLAPPED ov{};
        ov.hEvent = event;

        const size_t remaining = kMaxIpcReplyBytes - out_data.size();
        const DWORD to_read = remaining < sizeof(buf) ? static_cast<DWORD>(remaining) : static_cast<DWORD>(sizeof(buf));

        DWORD bytes_read = 0;
        const BOOL ok = ::ReadFile(pipe, buf, to_read, &bytes_read, &ov);
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) {
                return true;
            }
            if (err != ERROR_IO_PENDING) {
                return false;
            }
            const DWORD wait_res = ::WaitForSingleObject(event, timeout_ms);
            if (wait_res != WAIT_OBJECT_0) {
                CancelAndDrain(pipe, ov);
                return false;
            }
            if (::GetOverlappedResult(pipe, &ov, &bytes_read, FALSE) == FALSE) {
                const DWORD ov_err = ::GetLastError();
                return ov_err == ERROR_BROKEN_PIPE || ov_err == ERROR_HANDLE_EOF;
            }
        }
        if (bytes_read == 0) {
            break;
        }
        out_data.append(buf, static_cast<size_t>(bytes_read));
    }
    return true;
}

} // namespace

InstanceNames BuildInstanceNames(std::wstring_view data_dir) {
    const std::wstring normalized = NormalizeDirForHash(data_dir);
    InstanceNames names{};
    names.dir_hash = Fnv1a64WideInsensitive(normalized);

    wchar_t hex16[17]{};
    FormatHex64Lower(names.dir_hash, hex16);

    names.mutex_name.reserve(48);
    names.mutex_name.append(L"Local\\SonicRouteMini_Inst_");
    names.mutex_name.append(hex16);

    names.host_window_name.reserve(40);
    names.host_window_name.append(L"SonicRouteMini_Host_");
    names.host_window_name.append(hex16);

    return names;
}

bool SingleInstanceGuard::TryAcquire(std::wstring_view data_dir, DWORD* out_win32_error) {
    if (out_win32_error) *out_win32_error = ERROR_SUCCESS;
    Release();

    names_ = BuildInstanceNames(data_dir);
    ::SetLastError(ERROR_SUCCESS);
    HANDLE h = ::CreateMutexW(nullptr, FALSE, names_.mutex_name.c_str());
    const DWORD err = ::GetLastError();

    if (h == nullptr) {
        if (out_win32_error) *out_win32_error = err;
        return false;
    }
    if (err == ERROR_ALREADY_EXISTS) {
        ::CloseHandle(h);
        if (out_win32_error) *out_win32_error = ERROR_ALREADY_EXISTS;
        return false;
    }

    mutex_.Reset(h);
    return true;
}

void SingleInstanceGuard::Release() noexcept {
    mutex_.Reset();
}

bool TryParseIpcCopyData(LPARAM lparam, IpcReceivedCommand& out_cmd) {
    out_cmd = IpcReceivedCommand{};
    if (lparam == 0) {
        return false;
    }
    const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lparam);
    if (cds->dwData != kIpcCopyDataMagic ||
        cds->cbData != sizeof(IpcMessagePayload) ||
        cds->lpData == nullptr) {
        return false;
    }

    const auto* payload = static_cast<const IpcMessagePayload*>(cds->lpData);
    if (payload->version != 1u) {
        return false;
    }
    if (payload->command < static_cast<uint32_t>(IpcCommandKind::ActivatePanel) ||
        payload->command > static_cast<uint32_t>(IpcCommandKind::Status)) {
        return false;
    }

    out_cmd.kind = static_cast<IpcCommandKind>(payload->command);
    const size_t name_len = wcsnlen(payload->reply_pipe_name, std::size(payload->reply_pipe_name));
    if (name_len > 0) {
        const std::wstring_view pipe_sv(payload->reply_pipe_name, name_len);
        if (IsValidReplyPipeName(pipe_sv)) {
            out_cmd.reply_pipe_name.assign(pipe_sv);
        }
    }
    return true;
}

bool WriteIpcReply(std::wstring_view reply_pipe_name, std::string_view utf8_reply_json) noexcept {
    if (!IsValidReplyPipeName(reply_pipe_name)) {
        return false;
    }
    wchar_t pipe_z[128]{};
    if (reply_pipe_name.size() >= std::size(pipe_z)) {
        return false;
    }
    wmemcpy(pipe_z, reply_pipe_name.data(), reply_pipe_name.size());
    pipe_z[reply_pipe_name.size()] = L'\0';

    UniqueFileHandle h(::CreateFileW(
        pipe_z,
        GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!h) {
        return false;
    }

    const size_t to_send = utf8_reply_json.size() > kMaxIpcReplyBytes
        ? kMaxIpcReplyBytes
        : utf8_reply_json.size();

    size_t offset = 0;
    while (offset < to_send) {
        const DWORD chunk = static_cast<DWORD>(to_send - offset);
        DWORD written = 0;
        if (::WriteFile(h.Get(), utf8_reply_json.data() + offset, chunk, &written, nullptr) == FALSE || written == 0) {
            return false;
        }
        offset += static_cast<size_t>(written);
    }
    // Do NOT call FlushFileBuffers here: on a named pipe client handle, FlushFileBuffers blocks
    // until the server reads all bytes, which would deadlock while the server waits on SendMessageTimeoutW.
    // Closing the handle leaves buffered bytes intact for the server to drain before EOF (ERROR_BROKEN_PIPE).
    return true;
}

bool SendCommandToPrimary(
    std::wstring_view data_dir,
    IpcCommandKind    command,
    std::string*      out_reply_json,
    uint32_t          timeout_ms) {
    if (out_reply_json != nullptr) {
        out_reply_json->clear();
    }

    const InstanceNames names = BuildInstanceNames(data_dir);
    HWND primary_hwnd = ::FindWindowW(names.host_window_name.c_str(), names.host_window_name.c_str());
    if (primary_hwnd == nullptr) {
        primary_hwnd = ::FindWindowExW(
            HWND_MESSAGE, nullptr, names.host_window_name.c_str(), names.host_window_name.c_str());
    }
    if (primary_hwnd == nullptr) {
        return false;
    }

    DWORD primary_pid = 0;
    ::GetWindowThreadProcessId(primary_hwnd, &primary_pid);
    if (primary_pid != 0 &&
        (command == IpcCommandKind::ActivatePanel || command == IpcCommandKind::OpenPanel)) {
        ::AllowSetForegroundWindow(primary_pid);
    }

    IpcMessagePayload payload{};
    payload.version = 1u;
    payload.command = static_cast<uint32_t>(command);

    UniqueFileHandle reply_pipe;
    UniqueHandle     ov_event;
    OVERLAPPED       connect_ov{};
    bool             connect_pending = false;

    if (command == IpcCommandKind::Status && out_reply_json != nullptr) {
        LARGE_INTEGER qpc{};
        ::QueryPerformanceCounter(&qpc);
        swprintf_s(
            payload.reply_pipe_name,
            L"%ls%lu_%lld",
            kReplyPipePrefix,
            static_cast<unsigned long>(::GetCurrentProcessId()),
            static_cast<long long>(qpc.QuadPart));

        reply_pipe.Reset(::CreateNamedPipeW(
            payload.reply_pipe_name,
            PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1u,
            4096u,
            static_cast<DWORD>(kMaxIpcReplyBytes),
            timeout_ms,
            nullptr));

        if (reply_pipe) {
            ov_event.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (ov_event) {
                connect_ov.hEvent = ov_event.Get();
                if (::ConnectNamedPipe(reply_pipe.Get(), &connect_ov) == FALSE) {
                    const DWORD err = ::GetLastError();
                    if (err == ERROR_IO_PENDING) {
                        connect_pending = true;
                    } else if (err != ERROR_PIPE_CONNECTED) {
                        reply_pipe.Reset();
                        payload.reply_pipe_name[0] = L'\0';
                    }
                }
            } else {
                reply_pipe.Reset();
                payload.reply_pipe_name[0] = L'\0';
            }
        } else {
            payload.reply_pipe_name[0] = L'\0';
        }
    }

    COPYDATASTRUCT cds{};
    cds.dwData = kIpcCopyDataMagic;
    cds.cbData = static_cast<DWORD>(sizeof(payload));
    cds.lpData = &payload;

    DWORD_PTR msg_result = 0;
    const LRESULT sent = ::SendMessageTimeoutW(
        primary_hwnd,
        WM_COPYDATA,
        0,
        reinterpret_cast<LPARAM>(&cds),
        SMTO_ABORTIFHUNG | SMTO_BLOCK,
        timeout_ms,
        &msg_result);

    if (sent == 0 || msg_result == 0) {
        if (connect_pending && reply_pipe) {
            CancelAndDrain(reply_pipe.Get(), connect_ov);
        }
        return false;
    }

    if (command == IpcCommandKind::Status && out_reply_json != nullptr) {
        if (!reply_pipe || !ov_event) return false;
        bool connected = !connect_pending;
        if (connect_pending) {
            const DWORD wait_res = ::WaitForSingleObject(ov_event.Get(), timeout_ms);
            if (wait_res == WAIT_OBJECT_0) {
                DWORD dummy = 0;
                connected = (::GetOverlappedResult(reply_pipe.Get(), &connect_ov, &dummy, FALSE) != FALSE);
            } else {
                CancelAndDrain(reply_pipe.Get(), connect_ov);
            }
        }
        if (!connected || !ReadOverlappedPipeAll(reply_pipe.Get(), ov_event.Get(), *out_reply_json, timeout_ms)
            || out_reply_json->empty()) {
            out_reply_json->clear();
            return false;
        }
    }

    return true;
}

} // namespace sr::platform
