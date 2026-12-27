#include "gfx/icon_atlas.hpp"

#include <shellapi.h>

#include <algorithm>
#include <cstring>

namespace sr::ui {

namespace {

// Extracts icon HICON from a file path or "path,index" / "@path,-resId" string
HICON LoadIconFromSpec(std::wstring_view raw_path) noexcept {
    if (raw_path.empty()) {
        return nullptr;
    }

    std::wstring path(raw_path);
    if (!path.empty() && path[0] == L'@') {
        path.erase(0, 1);
    }

    // Expand environment variables like %SystemRoot% if present
    if (path.find(L'%') != std::wstring::npos) {
        wchar_t expanded[MAX_PATH * 2]{};
        const DWORD len = ::ExpandEnvironmentStringsW(path.c_str(), expanded, static_cast<DWORD>(std::size(expanded)));
        if (len > 0 && len < std::size(expanded)) {
            path.assign(expanded, len - 1);
        }
    }

    int icon_index = 0;
    bool has_index = false;
    const size_t comma = path.rfind(L',');
    if (comma != std::wstring::npos && comma + 1 < path.size()) {
        wchar_t* end_ptr = nullptr;
        const long parsed = ::wcstol(path.c_str() + comma + 1, &end_ptr, 10);
        if (end_ptr != nullptr && *end_ptr == L'\0') {
            icon_index = static_cast<int>(parsed);
            has_index  = true;
            path.resize(comma);
        }
    }

    // Strip surrounding quotes if any
    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
        path = path.substr(1, path.size() - 2);
    }
    if (path.empty()) {
        return nullptr;
    }

    if (has_index) {
        HICON large_icon = nullptr;
        if (::ExtractIconExW(path.c_str(), icon_index, &large_icon, nullptr, 1) > 0 && large_icon != nullptr) {
            return large_icon;
        }
    }

    SHFILEINFOW sfi{};
    if (::SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) != 0 && sfi.hIcon != nullptr) {
        return sfi.hIcon;
    }

    HICON fallback = nullptr;
    if (::ExtractIconExW(path.c_str(), 0, &fallback, nullptr, 1) > 0 && fallback != nullptr) {
        return fallback;
    }

    return nullptr;
}

// Pure-C++ premultiplied-alpha resample into an inner 30x30 region with a 1px transparent gutter
// inside the 32x32 atlas slot. Premultiplying RGB before filtering eliminates dark edge halos around
// bright anti-aliased icons, and the 1px gutter prevents bilinear bleed into neighboring atlas slots.
void ResampleAndPremul32(
    const uint32_t* src,
    int             sw,
    int             sh,
    uint32_t (&dst)[32u * 32u]) noexcept {
    std::memset(dst, 0, sizeof(dst));
    if (src == nullptr || sw <= 0 || sh <= 0) {
        return;
    }

    constexpr int kPad = 1;
    constexpr int kInner = 30; // [1..31) inside 32x32 slot

    auto premul_tap = [](uint32_t px, float& pr, float& pg, float& pb, float& pa) noexcept {
        pa = static_cast<float>((px >> 24) & 0xFFu);
        const float af = pa * (1.0f / 255.0f);
        pr = static_cast<float>((px >> 16) & 0xFFu) * af;
        pg = static_cast<float>((px >> 8)  & 0xFFu) * af;
        pb = static_cast<float>(px & 0xFFu)         * af;
    };

    for (int dy = 0; dy < kInner; ++dy) {
        const float fy = (static_cast<float>(dy) + 0.5f) * static_cast<float>(sh) / static_cast<float>(kInner) - 0.5f;
        const int y0   = std::clamp(static_cast<int>(fy), 0, sh - 1);
        const int y1   = std::clamp(y0 + 1, 0, sh - 1);
        const float wy = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);

        for (int dx = 0; dx < kInner; ++dx) {
            const float fx = (static_cast<float>(dx) + 0.5f) * static_cast<float>(sw) / static_cast<float>(kInner) - 0.5f;
            const int x0   = std::clamp(static_cast<int>(fx), 0, sw - 1);
            const int x1   = std::clamp(x0 + 1, 0, sw - 1);
            const float wx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);

            float r00, g00, b00, a00;
            float r10, g10, b10, a10;
            float r01, g01, b01, a01;
            float r11, g11, b11, a11;
            premul_tap(src[static_cast<size_t>(y0) * static_cast<size_t>(sw) + static_cast<size_t>(x0)], r00, g00, b00, a00);
            premul_tap(src[static_cast<size_t>(y0) * static_cast<size_t>(sw) + static_cast<size_t>(x1)], r10, g10, b10, a10);
            premul_tap(src[static_cast<size_t>(y1) * static_cast<size_t>(sw) + static_cast<size_t>(x0)], r01, g01, b01, a01);
            premul_tap(src[static_cast<size_t>(y1) * static_cast<size_t>(sw) + static_cast<size_t>(x1)], r11, g11, b11, a11);

            auto lerp2 = [&](float c00, float c10, float c01, float c11) noexcept -> float {
                const float top = c00 + (c10 - c00) * wx;
                const float bot = c01 + (c11 - c01) * wx;
                return top + (bot - top) * wy;
            };

            const uint32_t a = static_cast<uint32_t>(std::clamp(lerp2(a00, a10, a01, a11) + 0.5f, 0.0f, 255.0f));
            const uint32_t r = static_cast<uint32_t>(std::clamp(lerp2(r00, r10, r01, r11) + 0.5f, 0.0f, static_cast<float>(a)));
            const uint32_t g = static_cast<uint32_t>(std::clamp(lerp2(g00, g10, g01, g11) + 0.5f, 0.0f, static_cast<float>(a)));
            const uint32_t b = static_cast<uint32_t>(std::clamp(lerp2(b00, b10, b01, b11) + 0.5f, 0.0f, static_cast<float>(a)));

            dst[static_cast<size_t>(dy + kPad) * 32u + static_cast<size_t>(dx + kPad)] =
                (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
}

} // namespace

bool IconAtlas::Initialize(ID2D1Device* d2d_device, HWND notify_hwnd, UINT ready_msg) noexcept {
    Shutdown();

    if (d2d_device == nullptr) {
        return false;
    }

    notify_hwnd_ = notify_hwnd;
    ready_msg_   = ready_msg;

    sr::ComPtr<ID2D1DeviceContext> tmp_ctx;
    HRESULT hr = d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, tmp_ctx.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !tmp_ctx) {
        return false;
    }

    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    hr = tmp_ctx->CreateBitmap(
        D2D1::SizeU(kAtlasSize, kAtlasSize),
        nullptr,
        0,
        &props,
        atlas_bitmap_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        return false;
    }

    for (auto& s : slots_) {
        s = SlotEntry{};
    }
    lru_seq_ = 0;
    return true;
}

void IconAtlas::Shutdown() noexcept {
    if (auto worker = std::move(worker_)) {
        {
            sr::platform::SrwExclusiveGuard guard(worker->lock);
            worker->stop = true;
            worker->requests.clear();
            worker->completed.clear();
        }
        worker->cv.WakeAll();
        // Keep UI thread responsive: WorkerState is shared_ptr-owned and safely detaches if a
        // slow shell extension is still inside SHGetFileInfoW. Wait only briefly here.
        (void)::WaitForSingleObject(worker_thread_.Get(), 100);
        worker_thread_.Reset();
    }

    atlas_bitmap_.Reset();
    for (auto& s : slots_) {
        s = SlotEntry{};
    }
    lru_seq_ = 0;
}

AtlasUvRect IconAtlas::RectForSlot(uint32_t slot_idx) noexcept {
    const uint32_t gx = slot_idx % kGridDim;
    const uint32_t gy = slot_idx / kGridDim;
    AtlasUvRect r{};
    // Inset by the 1px transparent gutter on every side to eliminate linear-filter edge bleed.
    r.left   = static_cast<float>(gx * kSlotSize) + 1.0f;
    r.top    = static_cast<float>(gy * kSlotSize) + 1.0f;
    r.right  = static_cast<float>((gx + 1u) * kSlotSize) - 1.0f;
    r.bottom = static_cast<float>((gy + 1u) * kSlotSize) - 1.0f;
    r.valid  = true;
    return r;
}

AtlasUvRect IconAtlas::LookupOrRequest(uint64_t key_hash, std::wstring_view icon_path) noexcept {
    if (!atlas_bitmap_ || key_hash == 0u || icon_path.empty()) {
        return {};
    }

    const ULONGLONG now = ::GetTickCount64();
    ++lru_seq_;

    uint32_t empty_slot   = kMaxSlots;
    uint32_t lru_slot     = kMaxSlots;
    uint64_t min_lru_seq  = UINT64_MAX;

    for (uint32_t i = 0; i < kMaxSlots; ++i) {
        auto& s = slots_[i];
        if (s.state != SlotState::Empty && s.key_hash == key_hash) {
            s.last_used_seq = lru_seq_;
            if (s.state == SlotState::Ready) {
                return RectForSlot(i);
            }
            if (s.state == SlotState::Pending) {
                return {};
            }
            if (s.state == SlotState::Negative) {
                if (now < s.negative_until) {
                    return {};
                }
                // Expired negative cache -> retry in same slot
                QueueRequest(i, icon_path);
                return {};
            }
        }
        if (s.state == SlotState::Empty && empty_slot == kMaxSlots) {
            empty_slot = i;
        }
        if (s.state != SlotState::Pending && s.last_used_seq < min_lru_seq) {
            min_lru_seq = s.last_used_seq;
            lru_slot    = i;
        }
    }

    const uint32_t chosen = (empty_slot < kMaxSlots) ? empty_slot : lru_slot;
    if (chosen == kMaxSlots) return {}; // All slots still have outstanding requests.
    slots_[chosen].key_hash       = key_hash;
    slots_[chosen].last_used_seq  = lru_seq_;
    slots_[chosen].negative_until = 0;

    QueueRequest(chosen, icon_path);

    return {};
}

bool IconAtlas::DrainUploads() noexcept {
    if (!atlas_bitmap_ || !worker_) {
        return false;
    }

    std::vector<CompletedIcon> ready;
    {
        sr::platform::SrwExclusiveGuard guard(worker_->lock);
        if (worker_->completed.empty()) {
            return false;
        }
        ready.swap(worker_->completed);
    }

    const ULONGLONG now = ::GetTickCount64();
    bool uploaded_any   = false;

    for (const auto& item : ready) {
        if (item.slot_idx >= kMaxSlots) continue;
        auto& slot = slots_[item.slot_idx];
        if (slot.key_hash != item.key_hash) continue;

        if (!item.ok) {
            slot.state          = SlotState::Negative;
            slot.negative_until = now + kNegTtlMs;
            continue;
        }

        const uint32_t gx = item.slot_idx % kGridDim;
        const uint32_t gy = item.slot_idx / kGridDim;
        D2D1_RECT_U dst_rect{};
        dst_rect.left   = gx * kSlotSize;
        dst_rect.top    = gy * kSlotSize;
        dst_rect.right  = dst_rect.left + kSlotSize;
        dst_rect.bottom = dst_rect.top + kSlotSize;

        if (SUCCEEDED(atlas_bitmap_->CopyFromMemory(&dst_rect, item.pixels, kSlotSize * 4u))) {
            slot.state   = SlotState::Ready;
            uploaded_any = true;
        } else {
            slot.state          = SlotState::Negative;
            slot.negative_until = now + kNegTtlMs;
        }
    }

    return uploaded_any;
}

void IconAtlas::QueueRequest(uint32_t slot, std::wstring_view path) noexcept {
    if (!worker_) {
        auto worker = std::make_shared<WorkerState>();
        worker->notify_hwnd = notify_hwnd_;
        worker->ready_msg = ready_msg_;
        auto* arg = new (std::nothrow) std::shared_ptr<WorkerState>(worker);
        HANDLE h = arg ? ::CreateThread(nullptr, 0, &WorkerThreadProc, arg, 0, nullptr) : nullptr;
        if (!h) {
            delete arg;
            slots_[slot].state = SlotState::Negative;
            slots_[slot].negative_until = ::GetTickCount64() + kNegTtlMs;
            return;
        }
        worker_ = std::move(worker);
        worker_thread_.Reset(h);
    }
    slots_[slot].state = SlotState::Pending;
    sr::platform::SrwExclusiveGuard guard(worker_->lock);
    worker_->requests.push_back(PendingRequest{slots_[slot].key_hash, slot, std::wstring(path)});
    worker_->cv.WakeOne();
}

DWORD WINAPI IconAtlas::WorkerThreadProc(LPVOID param) noexcept {
    auto* arg = static_cast<std::shared_ptr<WorkerState>*>(param);
    auto worker = std::move(*arg);
    delete arg;
    sr::platform::ScopedComInit com(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    for (;;) {
        PendingRequest req{};
        {
            sr::platform::SrwExclusiveGuard guard(worker->lock);
            while (!worker->stop && worker->requests.empty()) {
                (void)worker->cv.WaitExclusive(worker->lock, INFINITE);
            }
            if (worker->stop) return 0;
            req = std::move(worker->requests.back());
            worker->requests.pop_back();
        }

        CompletedIcon result{};
        result.key_hash = req.key_hash;
        result.slot_idx = req.slot_idx;
        result.ok       = ExtractPremulBgra32(req.path, result.pixels);

        sr::platform::SrwExclusiveGuard guard(worker->lock);
        if (worker->stop) return 0;
        const bool should_notify = worker->completed.empty();
        worker->completed.push_back(result);
        if (should_notify && worker->notify_hwnd && worker->ready_msg) {
            (void)::PostMessageW(worker->notify_hwnd, worker->ready_msg, 0, 0);
        }
    }
}

bool IconAtlas::ExtractPremulBgra32(std::wstring_view raw_path, uint32_t (&out_px)[kSlotSize * kSlotSize]) noexcept {
    HICON hicon = LoadIconFromSpec(raw_path);
    if (hicon == nullptr) {
        return false;
    }

    ICONINFO ii{};
    if (::GetIconInfo(hicon, &ii) == FALSE) {
        ::DestroyIcon(hicon);
        return false;
    }

    bool ok = false;
    HDC screen_dc = ::GetDC(nullptr);
    if (screen_dc != nullptr) {
        BITMAP bm{};
        if (ii.hbmColor != nullptr && ::GetObjectW(ii.hbmColor, sizeof(bm), &bm) != 0 &&
            bm.bmWidth > 0 && bm.bmHeight > 0 && bm.bmWidth <= 256 && bm.bmHeight <= 256) {
            const int bw = bm.bmWidth;
            const int bh = bm.bmHeight;

            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth       = bw;
            bmi.bmiHeader.biHeight      = -bh;
            bmi.bmiHeader.biPlanes      = 1;
            bmi.bmiHeader.biBitCount    = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            std::vector<uint32_t> src(static_cast<size_t>(bw) * static_cast<size_t>(bh), 0u);
            if (::GetDIBits(screen_dc, ii.hbmColor, 0, static_cast<UINT>(bh), src.data(), &bmi, DIB_RGB_COLORS) != 0) {
                bool any_alpha = false;
                for (uint32_t p : src) {
                    if ((p >> 24) != 0u) {
                        any_alpha = true;
                        break;
                    }
                }
                if (!any_alpha && ii.hbmMask != nullptr) {
                    std::vector<uint32_t> mask(src.size(), 0u);
                    if (::GetDIBits(screen_dc, ii.hbmMask, 0, static_cast<UINT>(bh), mask.data(), &bmi, DIB_RGB_COLORS) != 0) {
                        for (size_t i = 0; i < src.size(); ++i) {
                            const bool transparent = (mask[i] & 0x00FFFFFFu) != 0u;
                            src[i] = (src[i] & 0x00FFFFFFu) | (transparent ? 0x00000000u : 0xFF000000u);
                        }
                    }
                }

                ResampleAndPremul32(src.data(), bw, bh, out_px);
                ok = true;
            }
        }
        ::ReleaseDC(nullptr, screen_dc);
    }

    if (ii.hbmColor != nullptr) ::DeleteObject(ii.hbmColor);
    if (ii.hbmMask != nullptr) ::DeleteObject(ii.hbmMask);
    ::DestroyIcon(hicon);
    return ok;
}

} // namespace sr::ui
