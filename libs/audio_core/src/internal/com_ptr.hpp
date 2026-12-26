#pragma once

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <unknwn.h>

namespace sr::audio::detail {

// IID_IAgileObject = {94EA2B94-E9CC-49E0-C0FF-EE64CA8F5B90}
inline constexpr GUID kIidAgileObject = {
    0x94ea2b94u, 0xe9ccu, 0x49e0u,
    { 0xc0u, 0xffu, 0xeeu, 0x64u, 0xcau, 0x8fu, 0x5bu, 0x90u }
};

// Lightweight zero-WRL intrusive COM smart pointer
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

    template <typename U>
        requires std::is_convertible_v<U*, T*>
    ComPtr(const ComPtr<U>& other) noexcept : ptr_(other.Get()) {
        InternalAddRef();
    }

    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}

    template <typename U>
        requires std::is_convertible_v<U*, T*>
    ComPtr(ComPtr<U>&& other) noexcept : ptr_(other.Detach()) {}

    ~ComPtr() noexcept {
        InternalRelease();
    }

    ComPtr& operator=(std::nullptr_t) noexcept {
        InternalRelease();
        return *this;
    }

    ComPtr& operator=(T* ptr) noexcept {
        if (ptr_ != ptr) {
            ComPtr(ptr).Swap(*this);
        }
        return *this;
    }

    ComPtr& operator=(const ComPtr& other) noexcept {
        if (this != &other) {
            ComPtr(other).Swap(*this);
        }
        return *this;
    }

    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            InternalRelease();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    void Swap(ComPtr& other) noexcept {
        T* tmp     = ptr_;
        ptr_       = other.ptr_;
        other.ptr_ = tmp;
    }

    void Reset() noexcept {
        InternalRelease();
    }

    void Attach(T* ptr) noexcept {
        if (ptr_ != ptr) {
            InternalRelease();
            ptr_ = ptr;
        }
    }

    [[nodiscard]] T* Detach() noexcept {
        return std::exchange(ptr_, nullptr);
    }

    [[nodiscard]] T* Get() const noexcept { return ptr_; }
    [[nodiscard]] T* operator->() const noexcept { return ptr_; }
    [[nodiscard]] T& operator*() const noexcept { return *ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    // Releases any currently held pointer before returning address for COM out-param
    [[nodiscard]] T** Put() noexcept {
        InternalRelease();
        return &ptr_;
    }

    [[nodiscard]] void** PutVoid() noexcept {
        InternalRelease();
        return reinterpret_cast<void**>(&ptr_);
    }

    [[nodiscard]] T** ReleaseAndGetAddressOf() noexcept {
        return Put();
    }

    template <typename U>
    HRESULT As(ComPtr<U>& out) const noexcept {
        out.Reset();
        if (!ptr_) {
            return E_POINTER;
        }
        return ptr_->QueryInterface(__uuidof(U), out.PutVoid());
    }

    HRESULT As(REFIID riid, void** ppv) const noexcept {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (!ptr_) {
            return E_POINTER;
        }
        return ptr_->QueryInterface(riid, ppv);
    }

    friend bool operator==(const ComPtr& a, const ComPtr& b) noexcept { return a.ptr_ == b.ptr_; }
    friend bool operator!=(const ComPtr& a, const ComPtr& b) noexcept { return a.ptr_ != b.ptr_; }
    friend bool operator==(const ComPtr& a, std::nullptr_t) noexcept { return a.ptr_ == nullptr; }
    friend bool operator!=(const ComPtr& a, std::nullptr_t) noexcept { return a.ptr_ != nullptr; }

private:
    void InternalAddRef() noexcept {
        if (ptr_) {
            ptr_->AddRef();
        }
    }

    void InternalRelease() noexcept {
        T* p = std::exchange(ptr_, nullptr);
        if (p) {
            p->Release();
        }
    }

    T* ptr_ = nullptr;
};

// Lightweight atomic-refcounted COM implementation base (zero WRL, /GR- clean)
template <typename Derived, typename Iface, bool Agile = true>
class ComObjectBase : public Iface {
public:
    ComObjectBase() noexcept = default;
    ComObjectBase(const ComObjectBase&) = delete;
    ComObjectBase& operator=(const ComObjectBase&) = delete;

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;

        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(Iface))) {
            *ppv = static_cast<Iface*>(this);
            AddRef();
            return S_OK;
        }

        if constexpr (Agile) {
            if (IsEqualIID(riid, kIidAgileObject)) {
                *ppv = static_cast<IUnknown*>(static_cast<Iface*>(this));
                AddRef();
                return S_OK;
            }
        }

        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override {
        return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG prev = ref_count_.fetch_sub(1u, std::memory_order_acq_rel);
        if (prev == 1u) {
            delete static_cast<Derived*>(this);
            return 0u;
        }
        return prev - 1u;
    }

protected:
    virtual ~ComObjectBase() noexcept = default;

private:
    std::atomic<ULONG> ref_count_{1u};
};

template <typename Derived, typename... Args>
ComPtr<Derived> MakeComObject(Args&&... args) noexcept {
    ComPtr<Derived> out;
    out.Attach(new (std::nothrow) Derived(std::forward<Args>(args)...));
    return out;
}

} // namespace sr::audio::detail
