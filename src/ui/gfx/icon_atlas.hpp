#pragma once

#include "sr_platform/com_ptr.hpp"
#include "sr_platform/win_raii.hpp"

#include <d2d1_1.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sr::ui {

struct AtlasUvRect {
    float left   = 0.0f;
    float top    = 0.0f;
    float right  = 0.0f;
    float bottom = 0.0f;
    bool  valid  = false;
};

// Single 512x512 ID2D1Bitmap1 GPU grid atlas (16x16 grid of 32x32 slots = 256 icons in 1 MB VRAM).
// ZERO WIC! Extracts icons asynchronously via SHGetFileInfoW/ExtractIconExW + GetIconInfo/GetDIBits.
// The lazy extractor owns only its queue, never the GPU resources or the atlas.
class IconAtlas {
public:
    IconAtlas() noexcept = default;
    ~IconAtlas() noexcept { Shutdown(); }

    IconAtlas(const IconAtlas&) = delete;
    IconAtlas& operator=(const IconAtlas&) = delete;

    [[nodiscard]] bool Initialize(ID2D1Device* d2d_device, HWND notify_hwnd, UINT ready_msg) noexcept;
    void Shutdown() noexcept;

    [[nodiscard]] AtlasUvRect LookupOrRequest(uint64_t key_hash, std::wstring_view icon_path) noexcept;
    [[nodiscard]] bool DrainUploads() noexcept;
    [[nodiscard]] ID2D1Bitmap1* AtlasBitmap() const noexcept { return atlas_bitmap_.Get(); }

private:
    static constexpr uint32_t kAtlasSize   = 512u;
    static constexpr uint32_t kSlotSize    = 32u;
    static constexpr uint32_t kGridDim     = kAtlasSize / kSlotSize; // 16
    static constexpr uint32_t kMaxSlots    = kGridDim * kGridDim;    // 256
    static constexpr ULONGLONG kNegTtlMs   = 5000ULL;

    enum class SlotState : uint8_t {
        Empty = 0,
        Pending,
        Ready,
        Negative,
    };

    struct SlotEntry {
        uint64_t  key_hash       = 0;
        SlotState state          = SlotState::Empty;
        uint64_t  last_used_seq  = 0;
        ULONGLONG negative_until = 0;
    };

    struct PendingRequest {
        uint64_t     key_hash = 0;
        uint32_t     slot_idx = 0;
        std::wstring path;
    };

    struct CompletedIcon {
        uint64_t key_hash = 0;
        uint32_t slot_idx = 0;
        bool     ok       = false;
        uint32_t pixels[kSlotSize * kSlotSize]{};
    };

    struct WorkerState {
        sr::platform::SrwLock       lock;
        sr::platform::ConditionVar  cv;
        HWND                        notify_hwnd = nullptr;
        UINT                        ready_msg = 0;
        bool                        stop = false;
        std::vector<PendingRequest> requests;
        std::vector<CompletedIcon>  completed;
    };
    static DWORD WINAPI WorkerThreadProc(LPVOID param) noexcept;
    void QueueRequest(uint32_t slot, std::wstring_view path) noexcept;
    [[nodiscard]] static bool ExtractPremulBgra32(std::wstring_view raw_path, uint32_t (&out_px)[kSlotSize * kSlotSize]) noexcept;
    [[nodiscard]] static AtlasUvRect RectForSlot(uint32_t slot_idx) noexcept;

    HWND                        notify_hwnd_ = nullptr;
    UINT                        ready_msg_   = 0;
    sr::ComPtr<ID2D1Bitmap1>    atlas_bitmap_;

    SlotEntry                   slots_[kMaxSlots]{};
    uint64_t                    lru_seq_     = 0;

    std::shared_ptr<WorkerState> worker_;
    sr::platform::UniqueHandle  worker_thread_;
};

} // namespace sr::ui
