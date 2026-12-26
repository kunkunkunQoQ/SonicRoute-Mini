#pragma once

#include <unknwn.h>

#include <cassert>
#include <cstddef>
#include <type_traits>
#include <utility>

namespace sr {

// Zero-WRL lightweight COM smart pointer (~120 LOC)
template <typename T>
class ComPtr {
public:
    using InterfaceType = T;

    constexpr ComPtr() noexcept = default;
    constexpr ComPtr(std::nullptr_t) noexcept {}

    explicit ComPtr(T* ptr) noexcept : ptr_(ptr) {
        InternalAddRef();
    }

    ComPtr(const ComPtr& other) noexcept : ptr_(other.ptr_) {
        InternalAddRef();
    }

    template <typename U, std::enable_if_t<std::is_convertible_v<U*, T*>, int> = 0>
    ComPtr(const ComPtr<U>& other) noexcept : ptr_(other.ptr_) {
        InternalAddRef();
    }

    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}

    template <typename U, std::enable_if_t<std::is_convertible_v<U*, T*>, int> = 0>
    ComPtr(ComPtr<U>&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}

    ~ComPtr() noexcept { Reset(); }

    ComPtr& operator=(std::nullptr_t) noexcept {
        Reset();
        return *this;
    }

    ComPtr& operator=(const ComPtr& other) noexcept {
        if (this != &other) {
            ComPtr(other).Swap(*this);
        }
        return *this;
    }

    template <typename U, std::enable_if_t<std::is_convertible_v<U*, T*>, int> = 0>
    ComPtr& operator=(const ComPtr<U>& other) noexcept {
        ComPtr(other).Swap(*this);
        return *this;
    }

    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            ComPtr(std::move(other)).Swap(*this);
        }
        return *this;
    }

    template <typename U, std::enable_if_t<std::is_convertible_v<U*, T*>, int> = 0>
    ComPtr& operator=(ComPtr<U>&& other) noexcept {
        ComPtr(std::move(other)).Swap(*this);
        return *this;
    }

    [[nodiscard]] T* Get() const noexcept { return ptr_; }
    [[nodiscard]] T* operator->() const noexcept {
        assert(ptr_ != nullptr);
        return ptr_;
    }

    // Asserts ptr_ is null to prevent accidental COM reference leaks on out-params
    [[nodiscard]] T** GetAddressOf() noexcept {
        assert(ptr_ == nullptr && "ComPtr::GetAddressOf requires null pointer");
        return &ptr_;
    }

    [[nodiscard]] T* const* GetAddressOf() const noexcept { return &ptr_; }

    [[nodiscard]] T** ReleaseAndGetAddressOf() noexcept {
        Reset();
        return &ptr_;
    }

    void Reset() noexcept {
        T* old = std::exchange(ptr_, nullptr);
        if (old != nullptr) {
            old->Release();
        }
    }

    void Attach(T* ptr) noexcept {
        if (ptr_ != ptr) {
            T* old = std::exchange(ptr_, ptr);
            if (old != nullptr) {
                old->Release();
            }
        }
    }

    [[nodiscard]] T* Detach() noexcept {
        return std::exchange(ptr_, nullptr);
    }

    template <typename U>
    [[nodiscard]] HRESULT As(ComPtr<U>& out) const noexcept {
        if (ptr_ == nullptr) {
            out.Reset();
            return E_POINTER;
        }
        return ptr_->QueryInterface(
            __uuidof(U), reinterpret_cast<void**>(out.ReleaseAndGetAddressOf()));
    }

    void Swap(ComPtr& other) noexcept {
        std::swap(ptr_, other.ptr_);
    }

    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    friend bool operator==(const ComPtr& a, const ComPtr& b) noexcept { return a.ptr_ == b.ptr_; }
    friend bool operator!=(const ComPtr& a, const ComPtr& b) noexcept { return a.ptr_ != b.ptr_; }
    friend bool operator==(const ComPtr& a, std::nullptr_t) noexcept { return a.ptr_ == nullptr; }
    friend bool operator!=(const ComPtr& a, std::nullptr_t) noexcept { return a.ptr_ != nullptr; }
    friend bool operator==(std::nullptr_t, const ComPtr& a) noexcept { return a.ptr_ == nullptr; }
    friend bool operator!=(std::nullptr_t, const ComPtr& a) noexcept { return a.ptr_ != nullptr; }

private:
    template <typename U>
    friend class ComPtr;

    void InternalAddRef() noexcept {
        if (ptr_ != nullptr) {
            ptr_->AddRef();
        }
    }

    T* ptr_ = nullptr;
};

namespace platform {
using sr::ComPtr;
} // namespace platform

} // namespace sr
