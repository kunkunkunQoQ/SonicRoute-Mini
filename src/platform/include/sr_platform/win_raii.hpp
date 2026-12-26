#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef STRICT
#define STRICT
#endif

#include <windows.h>
#include <objbase.h>

#include <cassert>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace sr::platform {

// Null-invalid Win32 HANDLE wrapper (events, mutexes, threads, tokens, etc.)
class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE h) noexcept : handle_(h) {}
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            Reset(other.Release());
        }
        return *this;
    }

    ~UniqueHandle() noexcept { Reset(); }

    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] bool IsValid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }
    explicit operator bool() const noexcept { return IsValid(); }

    void Reset(HANDLE h = nullptr) noexcept {
        if (handle_ != h) {
            if (IsValid()) {
                ::CloseHandle(handle_);
            }
            handle_ = h;
        }
    }

    [[nodiscard]] HANDLE Release() noexcept {
        return std::exchange(handle_, nullptr);
    }

    [[nodiscard]] HANDLE* Put() noexcept {
        Reset();
        return &handle_;
    }

    void Swap(UniqueHandle& other) noexcept {
        std::swap(handle_, other.handle_);
    }

private:
    HANDLE handle_ = nullptr;
};

// INVALID_HANDLE_VALUE-invalid Win32 HANDLE wrapper (CreateFileW, CreateNamedPipeW, etc.)
class UniqueFileHandle {
public:
    UniqueFileHandle() noexcept = default;
    explicit UniqueFileHandle(HANDLE h) noexcept : handle_(h) {}
    UniqueFileHandle(const UniqueFileHandle&) = delete;
    UniqueFileHandle& operator=(const UniqueFileHandle&) = delete;

    UniqueFileHandle(UniqueFileHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE)) {}

    UniqueFileHandle& operator=(UniqueFileHandle&& other) noexcept {
        if (this != &other) {
            Reset(other.Release());
        }
        return *this;
    }

    ~UniqueFileHandle() noexcept { Reset(); }

    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] bool IsValid() const noexcept {
        return handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr;
    }
    explicit operator bool() const noexcept { return IsValid(); }

    void Reset(HANDLE h = INVALID_HANDLE_VALUE) noexcept {
        if (handle_ != h) {
            if (IsValid()) {
                ::CloseHandle(handle_);
            }
            handle_ = h;
        }
    }

    [[nodiscard]] HANDLE Release() noexcept {
        return std::exchange(handle_, INVALID_HANDLE_VALUE);
    }

    [[nodiscard]] HANDLE* Put() noexcept {
        Reset();
        return &handle_;
    }

    void Swap(UniqueFileHandle& other) noexcept {
        std::swap(handle_, other.handle_);
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

// Registry HKEY RAII wrapper
class UniqueRegKey {
public:
    UniqueRegKey() noexcept = default;
    explicit UniqueRegKey(HKEY key) noexcept : key_(key) {}
    UniqueRegKey(const UniqueRegKey&) = delete;
    UniqueRegKey& operator=(const UniqueRegKey&) = delete;

    UniqueRegKey(UniqueRegKey&& other) noexcept
        : key_(std::exchange(other.key_, nullptr)) {}

    UniqueRegKey& operator=(UniqueRegKey&& other) noexcept {
        if (this != &other) {
            Reset(other.Release());
        }
        return *this;
    }

    ~UniqueRegKey() noexcept { Reset(); }

    [[nodiscard]] HKEY Get() const noexcept { return key_; }
    explicit operator bool() const noexcept { return key_ != nullptr; }

    void Reset(HKEY key = nullptr) noexcept {
        if (key_ != key) {
            if (key_ != nullptr) {
                ::RegCloseKey(key_);
            }
            key_ = key;
        }
    }

    [[nodiscard]] HKEY Release() noexcept {
        return std::exchange(key_, nullptr);
    }

    [[nodiscard]] HKEY* Put() noexcept {
        Reset();
        return &key_;
    }

private:
    HKEY key_ = nullptr;
};

// HMODULE RAII wrapper (FreeLibrary on scope exit)
class UniqueHModule {
public:
    UniqueHModule() noexcept = default;
    explicit UniqueHModule(HMODULE mod) noexcept : mod_(mod) {}
    UniqueHModule(const UniqueHModule&) = delete;
    UniqueHModule& operator=(const UniqueHModule&) = delete;

    UniqueHModule(UniqueHModule&& other) noexcept
        : mod_(std::exchange(other.mod_, nullptr)) {}

    UniqueHModule& operator=(UniqueHModule&& other) noexcept {
        if (this != &other) {
            Reset(other.Release());
        }
        return *this;
    }

    ~UniqueHModule() noexcept { Reset(); }

    [[nodiscard]] HMODULE Get() const noexcept { return mod_; }
    explicit operator bool() const noexcept { return mod_ != nullptr; }

    void Reset(HMODULE mod = nullptr) noexcept {
        if (mod_ != mod) {
            if (mod_ != nullptr) {
                ::FreeLibrary(mod_);
            }
            mod_ = mod;
        }
    }

    [[nodiscard]] HMODULE Release() noexcept {
        return std::exchange(mod_, nullptr);
    }

    template <typename Fn>
    [[nodiscard]] Fn GetProc(const char* proc_name) const noexcept {
        if (mod_ == nullptr || proc_name == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<Fn>(::GetProcAddress(mod_, proc_name));
    }

private:
    HMODULE mod_ = nullptr;
};

// CoTaskMemFree RAII wrapper for COM / Shell allocated buffers
template <typename T>
class UniqueCoTaskMem {
public:
    UniqueCoTaskMem() noexcept = default;
    explicit UniqueCoTaskMem(T* ptr) noexcept : ptr_(ptr) {}
    UniqueCoTaskMem(const UniqueCoTaskMem&) = delete;
    UniqueCoTaskMem& operator=(const UniqueCoTaskMem&) = delete;

    UniqueCoTaskMem(UniqueCoTaskMem&& other) noexcept
        : ptr_(std::exchange(other.ptr_, nullptr)) {}

    UniqueCoTaskMem& operator=(UniqueCoTaskMem&& other) noexcept {
        if (this != &other) {
            Reset(other.Release());
        }
        return *this;
    }

    ~UniqueCoTaskMem() noexcept { Reset(); }

    [[nodiscard]] T* Get() const noexcept { return ptr_; }
    [[nodiscard]] T* operator->() const noexcept { return ptr_; }
    [[nodiscard]] T& operator*() const noexcept { return *ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    void Reset(T* ptr = nullptr) noexcept {
        if (ptr_ != ptr) {
            if (ptr_ != nullptr) {
                ::CoTaskMemFree(ptr_);
            }
            ptr_ = ptr;
        }
    }

    [[nodiscard]] T* Release() noexcept {
        return std::exchange(ptr_, nullptr);
    }

    [[nodiscard]] T** Put() noexcept {
        Reset();
        return &ptr_;
    }

private:
    T* ptr_ = nullptr;
};

// Lightweight Win32 SRWLOCK wrapper (zero CRT mutex overhead)
class SrwLock {
public:
    SrwLock() noexcept = default;
    SrwLock(const SrwLock&) = delete;
    SrwLock& operator=(const SrwLock&) = delete;
    SrwLock(SrwLock&&) = delete;
    SrwLock& operator=(SrwLock&&) = delete;

    void LockExclusive() noexcept { ::AcquireSRWLockExclusive(&lock_); }
    [[nodiscard]] bool TryLockExclusive() noexcept {
        return ::TryAcquireSRWLockExclusive(&lock_) != 0;
    }
    void UnlockExclusive() noexcept { ::ReleaseSRWLockExclusive(&lock_); }

    void LockShared() noexcept { ::AcquireSRWLockShared(&lock_); }
    [[nodiscard]] bool TryLockShared() noexcept {
        return ::TryAcquireSRWLockShared(&lock_) != 0;
    }
    void UnlockShared() noexcept { ::ReleaseSRWLockShared(&lock_); }

    [[nodiscard]] SRWLOCK* NativeHandle() noexcept { return &lock_; }

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
};

class SrwExclusiveGuard {
public:
    explicit SrwExclusiveGuard(SrwLock& lock) noexcept : lock_(&lock) {
        lock_->LockExclusive();
    }
    SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
    SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;

    ~SrwExclusiveGuard() noexcept {
        if (lock_ != nullptr) {
            lock_->UnlockExclusive();
        }
    }

    void Unlock() noexcept {
        if (lock_ != nullptr) {
            lock_->UnlockExclusive();
            lock_ = nullptr;
        }
    }

private:
    SrwLock* lock_ = nullptr;
};

class SrwSharedGuard {
public:
    explicit SrwSharedGuard(SrwLock& lock) noexcept : lock_(&lock) {
        lock_->LockShared();
    }
    SrwSharedGuard(const SrwSharedGuard&) = delete;
    SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;

    ~SrwSharedGuard() noexcept {
        if (lock_ != nullptr) {
            lock_->UnlockShared();
        }
    }

    void Unlock() noexcept {
        if (lock_ != nullptr) {
            lock_->UnlockShared();
            lock_ = nullptr;
        }
    }

private:
    SrwLock* lock_ = nullptr;
};

// Lightweight Win32 CONDITION_VARIABLE wrapper paired with SrwLock
class ConditionVar {
public:
    ConditionVar() noexcept = default;
    ConditionVar(const ConditionVar&) = delete;
    ConditionVar& operator=(const ConditionVar&) = delete;
    ConditionVar(ConditionVar&&) = delete;
    ConditionVar& operator=(ConditionVar&&) = delete;

    void WakeOne() noexcept { ::WakeConditionVariable(&cv_); }
    void WakeAll() noexcept { ::WakeAllConditionVariable(&cv_); }

    // Caller must hold lock exclusively. Returns false on timeout (ERROR_TIMEOUT).
    bool WaitExclusive(SrwLock& lock, DWORD timeout_ms = INFINITE) noexcept {
        return ::SleepConditionVariableSRW(&cv_, lock.NativeHandle(), timeout_ms, 0) != FALSE;
    }

    // Caller must hold lock shared. Returns false on timeout (ERROR_TIMEOUT).
    bool WaitShared(SrwLock& lock, DWORD timeout_ms = INFINITE) noexcept {
        return ::SleepConditionVariableSRW(
                   &cv_, lock.NativeHandle(), timeout_ms, CONDITION_VARIABLE_LOCKMODE_SHARED) != FALSE;
    }

    [[nodiscard]] CONDITION_VARIABLE* NativeHandle() noexcept { return &cv_; }

private:
    CONDITION_VARIABLE cv_ = CONDITION_VARIABLE_INIT;
};

// RAII COM apartment initializer (properly balances CoUninitialize on S_OK / S_FALSE only)
class ScopedComInit {
public:
    explicit ScopedComInit(DWORD coinit_flags = COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE) noexcept
        : hr_(::CoInitializeEx(nullptr, coinit_flags)) {}

    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;
    ScopedComInit(ScopedComInit&&) = delete;
    ScopedComInit& operator=(ScopedComInit&&) = delete;

    ~ScopedComInit() noexcept {
        if (SUCCEEDED(hr_)) {
            ::CoUninitialize();
        }
    }

    [[nodiscard]] HRESULT Hr() const noexcept { return hr_; }
    [[nodiscard]] bool Succeeded() const noexcept { return SUCCEEDED(hr_); }
    [[nodiscard]] bool ChangedMode() const noexcept { return hr_ == RPC_E_CHANGED_MODE; }
    explicit operator bool() const noexcept { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }

private:
    HRESULT hr_ = E_FAIL;
};

// UTF-8 <-> UTF-16LE conversions via Win32 MultiByteToWideChar / WideCharToMultiByte
[[nodiscard]] inline std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty() || utf8.size() > static_cast<size_t>(INT_MAX)) {
        return {};
    }
    const int src_len = static_cast<int>(utf8.size());
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), src_len, nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(needed), L'\0');
    const int written = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), src_len, result.data(), needed);
    if (written <= 0) {
        return {};
    }
    result.resize(static_cast<size_t>(written));
    return result;
}

[[nodiscard]] inline std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty() || wide.size() > static_cast<size_t>(INT_MAX)) {
        return {};
    }
    const int src_len = static_cast<int>(wide.size());
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), src_len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(needed), '\0');
    const int written = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), src_len, result.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    result.resize(static_cast<size_t>(written));
    return result;
}

// 64-bit FNV-1a ASCII case-insensitive hash for Windows paths, device IDs, and identity keys
[[nodiscard]] constexpr uint64_t Fnv1a64WideInsensitive(std::wstring_view text) noexcept {
    uint64_t hash = 14695981039346656037ULL;
    for (wchar_t ch : text) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
        }
        hash ^= static_cast<uint64_t>(static_cast<uint16_t>(ch));
        hash *= 1099511628211ULL;
    }
    return hash;
}

// Formats a 64-bit value as 16 lowercase hex wide characters + null terminator
inline void FormatHex64Lower(uint64_t value, wchar_t (&out)[17]) noexcept {
    static constexpr wchar_t kHexDigits[] = L"0123456789abcdef";
    for (int i = 15; i >= 0; --i) {
        out[i] = kHexDigits[value & 0xFu];
        value >>= 4;
    }
    out[16] = L'\0';
}

} // namespace sr::platform
