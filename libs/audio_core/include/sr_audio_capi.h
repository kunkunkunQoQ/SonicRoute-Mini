#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(SR_AUDIO_CORE_BUILD_DLL)
  #define SR_API __declspec(dllexport)
#elif defined(SR_AUDIO_CORE_USE_DLL)
  #define SR_API __declspec(dllimport)
#else
  #define SR_API
#endif

#define SR_CALL __cdecl

#define SR_AUDIO_ABI_VERSION_MAJOR 1u
#define SR_AUDIO_ABI_VERSION_MINOR 0u
#define SR_AUDIO_ABI_VERSION ((SR_AUDIO_ABI_VERSION_MAJOR << 16) | SR_AUDIO_ABI_VERSION_MINOR)

#define SR_MAX_DEVICE_ID_CHARS 128u
#define SR_MAX_NAME_CHARS      128u
#define SR_MAX_EXE_NAME_CHARS  64u
#define SR_MAX_IDENTITY_CHARS  260u
#define SR_MAX_PEAK_SLOTS      512u

typedef int32_t SrStatus;
enum {
    SR_OK                     = 0,
    SR_S_PARTIAL_OR_UNSAVED   = 1,
    SR_ERR_INVALID_ARG        = -1,
    SR_ERR_ABI_MISMATCH       = -2,
    SR_ERR_BUFFER_TOO_SMALL   = -3,
    SR_ERR_NOT_SUPPORTED      = -4,
    SR_ERR_NOT_ROUTABLE       = -5,
    SR_ERR_DEVICE_NOT_FOUND   = -6,
    SR_ERR_COM_FAILURE        = -7,
    SR_ERR_BUSY               = -8,
    SR_ERR_QUEUE_FULL         = -9,
    SR_ERR_INTERNAL           = -10
};

enum {
    SR_FLOW_RENDER  = 0u,
    SR_FLOW_CAPTURE = 1u
};

enum {
    SR_FEAT_PROCESS_LOOPBACK = 1u << 0,
    SR_FEAT_AVX2             = 1u << 1,
    SR_FEAT_ARM64_NEON       = 1u << 2,
    SR_FEAT_RT_MIRROR        = 1u << 3
};

enum {
    SR_EVT_SNAPSHOT_CHANGED    = 1u << 0,
    SR_EVT_PEAKS_UPDATED       = 1u << 1,
    SR_EVT_COMMAND_COMPLETED   = 1u << 2,
    SR_EVT_MIRROR_STATE        = 1u << 3,
    SR_EVT_DIAGNOSTICS_CHANGED = 1u << 4,
    SR_EVT_ENGINE_FAULT        = 1u << 5
};

enum {
    SR_DIAG_NONE                       = 0u,
    SR_DIAG_DEVICE_IN_EXCLUSIVE_USE    = 1u << 0,
    SR_DIAG_PROTECTED_PROCESS_FALLBACK = 1u << 1,
    SR_DIAG_LOOPBACK_SILENT_OR_DRM     = 1u << 2,
    SR_DIAG_SHORT_PERIOD_DEGRADED      = 1u << 3
};

enum {
    SR_APP_FLAG_ACTIVE_RENDER  = 1u << 0,
    SR_APP_FLAG_ACTIVE_CAPTURE = 1u << 1,
    SR_APP_FLAG_HAS_RENDER     = 1u << 2,
    SR_APP_FLAG_HAS_CAPTURE    = 1u << 3,
    SR_APP_FLAG_SYSTEM_SOUNDS  = 1u << 4
};

enum {
    SR_ROLE_MASK_CONSOLE        = 1u << 0,
    SR_ROLE_MASK_MULTIMEDIA     = 1u << 1,
    SR_ROLE_MASK_COMMUNICATIONS = 1u << 2
};

enum {
    SR_ENGINE_FLAG_INCLUDE_SYSTEM_SOUNDS = 1u << 0,
    SR_ENGINE_FLAG_WATCH_IDLE_SESSIONS   = 1u << 1
};

enum {
    SR_MIRROR_FLAG_INCLUDE_TREE = 1u << 0,
    SR_MIRROR_FLAG_EXCLUDE_TREE = 1u << 1
};

enum {
    SR_MIRROR_STATE_STOPPED    = 0u,
    SR_MIRROR_STATE_STARTING   = 1u,
    SR_MIRROR_STATE_RUNNING    = 2u,
    SR_MIRROR_STATE_RECOVERING = 3u,
    SR_MIRROR_STATE_FAULTED    = 4u
};

typedef struct SrEngine_T* SrEngineHandle;
typedef struct SrMirror_T* SrMirrorHandle;

typedef void (SR_CALL *SrEventCallback)(
    void*    user_ctx,
    uint32_t event_mask,
    uint64_t snapshot_generation,
    int32_t  hr_or_detail);

#pragma pack(push, 8)

typedef struct SrCommandResult {
    uint64_t cmd_id;
    uint32_t drag_version;
    SrStatus status;
    int32_t  hresult;
    float    actual_scalar;
    uint8_t  actual_muted;
    uint8_t  reserved[3];
} SrCommandResult;

typedef void (SR_CALL *SrCommandCallback)(
    void*                  user_ctx,
    const SrCommandResult* result);

typedef struct SrAbiInfo {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t features;
    uint32_t os_build;
} SrAbiInfo;

typedef struct SrEngineConfig {
    uint32_t          struct_size;
    uint32_t          abi_version;
    uint32_t          flags;
    uint32_t          sync_cluster_ms; /* 0..80 ms, default 45 ms */
    SrEventCallback   on_event;
    SrCommandCallback on_command_result;
    void*             user_ctx;
} SrEngineConfig;

typedef struct SrDeviceInfo {
    uint64_t endpoint_hash;
    uint16_t id[SR_MAX_DEVICE_ID_CHARS];
    uint16_t name[SR_MAX_NAME_CHARS];
    uint32_t flow;
    uint32_t sample_rate_hz;
    uint16_t channels;
    uint16_t bits_per_sample;
    float    volume_scalar;
    float    peak_level;
    uint32_t diagnostic_flags;
    uint32_t peak_slot;
    uint8_t  muted;
    uint8_t  default_role_mask;
    uint8_t  available;
    uint8_t  reserved;
} SrDeviceInfo;

typedef struct SrAppSessionInfo {
    uint32_t pid;
    uint32_t session_count;
    uint64_t process_create_ft;
    uint64_t identity_hash;
    uint16_t app_identity_key[SR_MAX_IDENTITY_CHARS];
    uint16_t exe_name[SR_MAX_EXE_NAME_CHARS];
    uint16_t display_name[SR_MAX_NAME_CHARS];
    uint16_t icon_path[SR_MAX_IDENTITY_CHARS];
    uint16_t routed_render_id[SR_MAX_DEVICE_ID_CHARS];
    uint16_t routed_capture_id[SR_MAX_DEVICE_ID_CHARS];
    float    render_volume;
    float    capture_volume;
    float    peak_level;
    uint32_t diagnostic_flags;
    uint32_t peak_slot;
    uint8_t  render_muted;
    uint8_t  capture_muted;
    uint8_t  state_flags;
    uint8_t  reserved;
} SrAppSessionInfo;

typedef struct SrSnapshotHeader {
    uint32_t struct_size;
    uint32_t reserved;
    uint64_t generation;
    uint64_t timestamp_qpc;
    uint32_t device_count;
    uint32_t app_count;
    uint32_t active_mirror_count;
    uint32_t total_peak_slots;
    uint32_t foreground_pid;
    uint8_t  all_mics_muted;
    uint8_t  any_mic_present;
    uint8_t  reserved2[2];
    int32_t  last_hr;
    uint32_t reserved3;
    uint16_t default_render_id[SR_MAX_DEVICE_ID_CHARS];
    uint16_t default_capture_id[SR_MAX_DEVICE_ID_CHARS];
} SrSnapshotHeader;

typedef struct SrMirrorSpec {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t target_pid;
    uint32_t flags;
    uint16_t target_device_id[SR_MAX_DEVICE_ID_CHARS];
    float    gain; /* 0.0..3.0; >1.0 engages C^2 soft-knee limiter */
    uint8_t  muted;
    uint8_t  reserved[3];
} SrMirrorSpec;

typedef struct SrMirrorStats {
    uint64_t frames_captured;
    uint64_t frames_rendered;
    uint32_t underruns;
    uint32_t overruns;
    float    drift_ratio;
    float    estimated_latency_ms;
    int32_t  last_hr;
    uint32_t state;
} SrMirrorStats;

#pragma pack(pop)

/* 1. ABI Handshake */
SR_API SrStatus SR_CALL sr_abi_query(SrAbiInfo* out_info);

/* 2. Engine Lifecycle */
SR_API SrStatus SR_CALL sr_engine_create(const SrEngineConfig* cfg, SrEngineHandle* out_engine);
SR_API void     SR_CALL sr_engine_destroy(SrEngineHandle engine);

/* 3. Caller-Owned Blittable Snapshot Read & Lock-Free Hot Peak Read */
SR_API SrStatus SR_CALL sr_engine_read_snapshot(
    SrEngineHandle    engine,
    SrSnapshotHeader* out_header,
    SrDeviceInfo*     devices_buf, uint32_t devices_cap, uint32_t* out_devices_written,
    SrAppSessionInfo* apps_buf,    uint32_t apps_cap,    uint32_t* out_apps_written);

SR_API SrStatus SR_CALL sr_engine_read_peaks(
    SrEngineHandle engine,
    uint64_t       expected_generation,
    float*         out_peaks,
    uint32_t       peaks_cap,
    uint32_t*      out_peaks_written);

/* 4. Visibility-Scoped Subscriptions & System Signals */
SR_API SrStatus SR_CALL sr_engine_set_peak_metering(SrEngineHandle engine, uint8_t enabled, uint32_t interval_ms);
SR_API SrStatus SR_CALL sr_engine_set_endpoint_watch(SrEngineHandle engine, uint8_t enabled);
SR_API SrStatus SR_CALL sr_engine_set_foreground_pid(SrEngineHandle engine, uint32_t pid);
SR_API SrStatus SR_CALL sr_engine_notify_power_resume(SrEngineHandle engine);

/* 5. Routing & Mixer Commands (non-blocking async queue) */
SR_API SrStatus SR_CALL sr_engine_set_default_device(
    SrEngineHandle  engine,
    const uint16_t* device_id,
    uint32_t        flow,
    uint8_t         include_comms,
    uint64_t*       out_cmd_id);

SR_API SrStatus SR_CALL sr_engine_set_app_route(
    SrEngineHandle  engine,
    uint32_t        pid,
    const uint16_t* device_id,
    uint32_t        flow,
    uint8_t         propagate_siblings,
    uint8_t         remember_route,
    uint64_t*       out_cmd_id);

SR_API SrStatus SR_CALL sr_engine_reset_all_app_routes(
    SrEngineHandle engine,
    uint8_t        clear_saved_memory,
    uint64_t*      out_cmd_id);

SR_API SrStatus SR_CALL sr_engine_set_device_volume(
    SrEngineHandle  engine,
    const uint16_t* device_id,
    uint32_t        flow,
    float           scalar,   /* < 0.0f means unchanged */
    int8_t          mute_op,  /* -1=unchanged, 0=unmute, 1=mute, 2=toggle */
    uint32_t        drag_version,
    uint64_t*       out_cmd_id);

SR_API SrStatus SR_CALL sr_engine_set_app_volume(
    SrEngineHandle engine,
    uint32_t       pid,
    uint32_t       flow,
    float          scalar,    /* < 0.0f means unchanged */
    int8_t         mute_op,   /* -1=unchanged, 0=unmute, 1=mute, 2=toggle */
    uint32_t       drag_version,
    uint64_t*      out_cmd_id);

SR_API SrStatus SR_CALL sr_engine_set_global_mic_mute(
    SrEngineHandle engine,
    int8_t         mute_op,   /* 0=unmute, 1=mute, 2=toggle */
    uint64_t*      out_cmd_id);

/* 6. Real-Time Multi-Output Capture Forwarding / Mirroring */
SR_API SrStatus SR_CALL sr_mirror_start(SrEngineHandle engine, const SrMirrorSpec* spec, SrMirrorHandle* out_mirror);
SR_API SrStatus SR_CALL sr_mirror_update_gain(SrMirrorHandle mirror, float gain, uint8_t muted);
SR_API SrStatus SR_CALL sr_mirror_get_stats(SrMirrorHandle mirror, SrMirrorStats* out_stats);
SR_API void     SR_CALL sr_mirror_stop(SrMirrorHandle mirror);

/* 7. Standalone SIMD DSP Kernels (C++20 / Mainline Parity) */
SR_API void SR_CALL sr_dsp_apply_gain_f32(const float* src, float* dst, uint32_t count, float gain);
SR_API void SR_CALL sr_dsp_sanitize_f32(const float* src, float* dst, uint32_t count);
SR_API void SR_CALL sr_dsp_pcm16_to_f32(const int16_t* src, float* dst, uint32_t count);
SR_API void SR_CALL sr_dsp_f32_to_pcm16(const float* src, int16_t* dst, uint32_t count);
SR_API void SR_CALL sr_dsp_stereo_to_surround_f32(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels);

#ifdef __cplusplus
}
#endif
