#include "sr_audio_capi.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "sr_audio/dsp.hpp"
#include "sr_audio/engine.hpp"
#include "sr_audio/types.hpp"

static_assert(sizeof(wchar_t) == sizeof(uint16_t), "Windows UTF-16 wchar_t must be 16-bit");

struct SrEngine_T {
    SRWLOCK                                  lock{};
    std::atomic<uint32_t>                    refs{1u};
    std::unique_ptr<sr::audio::AudioEngine>  engine;
    SrEventCallback                          on_event   = nullptr;
    SrCommandCallback                        on_command = nullptr;
    void*                                    user_ctx   = nullptr;

    SrEngine_T() noexcept {
        InitializeSRWLock(&lock);
    }

    void AddRef() noexcept {
        refs.fetch_add(1u, std::memory_order_relaxed);
    }

    void Release() noexcept {
        if (refs.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
            delete this;
        }
    }
};

struct SrMirror_T {
    SrEngine_T* engine_box = nullptr;
    uint64_t    mirror_id  = 0u;
};

namespace {

using sr::audio::AudioCommand;
using sr::audio::AudioEngine;
using sr::audio::CommandKind;
using sr::audio::CommandResult;
using sr::audio::DataFlow;
using sr::audio::EngineConfig;
using sr::audio::MirrorSpec;
using sr::audio::MirrorStats;
using sr::audio::MuteOp;
using sr::audio::SnapshotPtr;
using sr::audio::Status;

constexpr SrStatus ToSrStatus(Status st) noexcept {
    return static_cast<SrStatus>(st);
}

bool ValidateFlow(uint32_t flow, DataFlow& out_flow) noexcept {
    if (flow == SR_FLOW_RENDER) {
        out_flow = DataFlow::Render;
        return true;
    }
    if (flow == SR_FLOW_CAPTURE) {
        out_flow = DataFlow::Capture;
        return true;
    }
    return false;
}

bool ValidateMuteOp(int8_t op, bool allow_unchanged, MuteOp& out_op) noexcept {
    switch (op) {
        case -1:
            if (!allow_unchanged) {
                return false;
            }
            out_op = MuteOp::Unchanged;
            return true;
        case 0:
            out_op = MuteOp::Unmute;
            return true;
        case 1:
            out_op = MuteOp::Mute;
            return true;
        case 2:
            out_op = MuteOp::Toggle;
            return true;
        default:
            return false;
    }
}

template <size_t N>
void CopyWideToUtf16(const std::wstring& src, uint16_t (&dst)[N]) noexcept {
    static_assert(N >= 1u);
    const size_t n = std::min(src.size(), N - 1u);
    for (size_t i = 0; i < n; ++i) {
        dst[i] = static_cast<uint16_t>(src[i]);
    }
    dst[n] = 0u;
}

std::wstring Utf16ToWide(const uint16_t* src, size_t max_chars) noexcept {
    if (!src || max_chars == 0u) {
        return {};
    }
    size_t len = 0u;
    while (len < max_chars && src[len] != 0u) {
        ++len;
    }
    std::wstring out;
    out.resize(len);
    for (size_t i = 0; i < len; ++i) {
        out[i] = static_cast<wchar_t>(src[i]);
    }
    return out;
}

void EventTrampoline(void* ctx, uint32_t event_mask, uint64_t generation, int32_t hr_or_detail) noexcept {
    auto* box = static_cast<SrEngine_T*>(ctx);
    if (box && box->on_event) {
        box->on_event(box->user_ctx, event_mask, generation, hr_or_detail);
    }
}

void CommandTrampoline(void* ctx, const CommandResult& res) noexcept {
    auto* box = static_cast<SrEngine_T*>(ctx);
    if (box && box->on_command) {
        SrCommandResult c_res{};
        c_res.cmd_id        = res.cmd_id;
        c_res.drag_version  = res.drag_version;
        c_res.status        = ToSrStatus(res.status);
        c_res.hresult       = res.hresult;
        c_res.actual_scalar = res.actual_scalar;
        c_res.actual_muted  = res.actual_muted ? 1u : 0u;
        box->on_command(box->user_ctx, &c_res);
    }
}

void FillDeviceInfo(
    const sr::audio::EndpointInfo& src,
    const AudioEngine&             engine,
    uint64_t                       generation,
    SrDeviceInfo&                  dst) noexcept
{
    std::memset(&dst, 0, sizeof(dst));
    dst.endpoint_hash    = src.endpoint_hash;
    CopyWideToUtf16(src.id, dst.id);
    CopyWideToUtf16(src.friendly_name, dst.name);
    dst.flow             = (src.flow == DataFlow::Capture) ? SR_FLOW_CAPTURE : SR_FLOW_RENDER;
    dst.sample_rate_hz   = src.sample_rate_hz;
    dst.channels         = src.channels;
    dst.bits_per_sample  = src.bits_per_sample;
    dst.volume_scalar    = src.volume_scalar;
    dst.peak_level       = engine.ReadPeak(generation, src.peak_slot);
    dst.diagnostic_flags = static_cast<uint32_t>(src.diagnostics);
    dst.peak_slot        = src.peak_slot;
    dst.muted            = src.muted ? 1u : 0u;
    uint8_t roles        = 0u;
    if (src.is_default_console)    roles |= SR_ROLE_MASK_CONSOLE;
    if (src.is_default_multimedia) roles |= SR_ROLE_MASK_MULTIMEDIA;
    if (src.is_default_comms)      roles |= SR_ROLE_MASK_COMMUNICATIONS;
    dst.default_role_mask = roles;
    dst.available         = src.available ? 1u : 0u;
}

void FillAppInfo(
    const sr::audio::AppAudioInfo& src,
    const AudioEngine&             engine,
    uint64_t                       generation,
    SrAppSessionInfo&              dst) noexcept
{
    std::memset(&dst, 0, sizeof(dst));
    dst.pid               = src.pid;
    dst.session_count     = src.session_count;
    dst.process_create_ft = src.process_create_ft;
    dst.identity_hash     = src.identity_hash;
    CopyWideToUtf16(src.app_identity_key, dst.app_identity_key);
    CopyWideToUtf16(src.process_name, dst.exe_name);
    CopyWideToUtf16(src.display_name, dst.display_name);
    CopyWideToUtf16(src.icon_path, dst.icon_path);
    CopyWideToUtf16(src.routed_render_id, dst.routed_render_id);
    CopyWideToUtf16(src.routed_capture_id, dst.routed_capture_id);
    dst.render_volume     = src.render_volume;
    dst.capture_volume    = src.capture_volume;
    dst.peak_level        = engine.ReadPeak(generation, src.peak_slot);
    dst.diagnostic_flags  = static_cast<uint32_t>(src.diagnostics);
    dst.peak_slot         = src.peak_slot;
    dst.render_muted      = src.render_muted ? 1u : 0u;
    dst.capture_muted     = src.capture_muted ? 1u : 0u;

    uint8_t flags = 0u;
    if (src.has_active_render)   flags |= SR_APP_FLAG_ACTIVE_RENDER;
    if (src.has_active_capture)  flags |= SR_APP_FLAG_ACTIVE_CAPTURE;
    if (src.has_render_session)  flags |= SR_APP_FLAG_HAS_RENDER;
    if (src.has_capture_session) flags |= SR_APP_FLAG_HAS_CAPTURE;
    if (src.is_system_sounds)    flags |= SR_APP_FLAG_SYSTEM_SOUNDS;
    dst.state_flags = flags;
}

} // namespace

extern "C" {

SR_API SrStatus SR_CALL sr_abi_query(SrAbiInfo* out_info) {
    if (!out_info) {
        return SR_ERR_INVALID_ARG;
    }
    if (out_info->struct_size != sizeof(SrAbiInfo)) {
        return SR_ERR_ABI_MISMATCH;
    }

    out_info->abi_version = SR_AUDIO_ABI_VERSION;
    out_info->features    = AudioEngine::QueryFeatureFlags();
    out_info->os_build    = AudioEngine::QueryOsBuildNumber();
    return SR_OK;
}

SR_API SrStatus SR_CALL sr_engine_create(const SrEngineConfig* cfg, SrEngineHandle* out_engine) {
    if (!cfg || !out_engine) {
        return SR_ERR_INVALID_ARG;
    }
    *out_engine = nullptr;

    if (cfg->struct_size != sizeof(SrEngineConfig)) {
        return SR_ERR_ABI_MISMATCH;
    }
    if ((cfg->abi_version >> 16u) != SR_AUDIO_ABI_VERSION_MAJOR) {
        return SR_ERR_ABI_MISMATCH;
    }

    SrEngine_T* box = new (std::nothrow) SrEngine_T();
    if (!box) {
        return SR_ERR_INTERNAL;
    }

    box->on_event   = cfg->on_event;
    box->on_command = cfg->on_command_result;
    box->user_ctx   = cfg->user_ctx;

    EngineConfig cpp_cfg{};
    cpp_cfg.include_system_sounds  = (cfg->flags & SR_ENGINE_FLAG_INCLUDE_SYSTEM_SOUNDS) != 0u;
    cpp_cfg.watch_sessions_on_idle = (cfg->flags & SR_ENGINE_FLAG_WATCH_IDLE_SESSIONS) != 0u;
    cpp_cfg.sync_cluster_ms        = std::min(cfg->sync_cluster_ms, 80u);
    cpp_cfg.on_event               = cfg->on_event ? &EventTrampoline : nullptr;
    cpp_cfg.on_command_result      = cfg->on_command_result ? &CommandTrampoline : nullptr;
    cpp_cfg.user_ctx               = box;

    const Status st = AudioEngine::Create(cpp_cfg, box->engine);
    if (st != Status::Ok || !box->engine) {
        box->Release();
        return (st == Status::Ok) ? SR_ERR_INTERNAL : ToSrStatus(st);
    }

    *out_engine = box;
    return SR_OK;
}

SR_API void SR_CALL sr_engine_destroy(SrEngineHandle engine) {
    if (!engine) {
        return;
    }

    std::unique_ptr<AudioEngine> doomed;
    AcquireSRWLockExclusive(&engine->lock);
    doomed = std::move(engine->engine);
    ReleaseSRWLockExclusive(&engine->lock);

    // Destroy outside lock so worker thread joins cleanly without blocking callbacks
    doomed.reset();
    engine->Release();
}

SR_API SrStatus SR_CALL sr_engine_read_snapshot(
    SrEngineHandle    engine,
    SrSnapshotHeader* out_header,
    SrDeviceInfo*     devices_buf, uint32_t devices_cap, uint32_t* out_devices_written,
    SrAppSessionInfo* apps_buf,    uint32_t apps_cap,    uint32_t* out_apps_written)
{
    if (out_devices_written) *out_devices_written = 0u;
    if (out_apps_written)    *out_apps_written    = 0u;

    if (!engine || !out_header) {
        return SR_ERR_INVALID_ARG;
    }
    if (out_header->struct_size != sizeof(SrSnapshotHeader)) {
        return SR_ERR_ABI_MISMATCH;
    }
    if ((devices_cap > 0u && !devices_buf) || (apps_cap > 0u && !apps_buf)) {
        return SR_ERR_INVALID_ARG;
    }

    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }

    const AudioEngine& cpp_engine = *engine->engine;
    const SnapshotPtr snap        = cpp_engine.LatestSnapshot();
    if (!snap) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INTERNAL;
    }

    const uint32_t total_devices = static_cast<uint32_t>(snap->render_endpoints.size() + snap->capture_endpoints.size());
    const uint32_t total_apps    = static_cast<uint32_t>(snap->apps.size());

    std::memset(out_header, 0, sizeof(SrSnapshotHeader));
    out_header->struct_size         = sizeof(SrSnapshotHeader);
    out_header->generation          = snap->generation;
    out_header->timestamp_qpc       = snap->timestamp_qpc;
    out_header->device_count        = total_devices;
    out_header->app_count           = total_apps;
    out_header->active_mirror_count = snap->active_mirror_count;
    out_header->total_peak_slots    = snap->total_peak_slots;
    out_header->foreground_pid      = snap->foreground_pid;
    out_header->all_mics_muted      = snap->all_mics_muted ? 1u : 0u;
    out_header->any_mic_present     = snap->any_mic_present ? 1u : 0u;
    out_header->last_hr             = snap->last_hr;
    CopyWideToUtf16(snap->default_render_id, out_header->default_render_id);
    CopyWideToUtf16(snap->default_capture_id, out_header->default_capture_id);

    uint32_t dev_written = 0u;
    if (devices_buf && devices_cap > 0u) {
        for (const auto& ep : snap->render_endpoints) {
            if (dev_written >= devices_cap) break;
            FillDeviceInfo(ep, cpp_engine, snap->generation, devices_buf[dev_written++]);
        }
        for (const auto& ep : snap->capture_endpoints) {
            if (dev_written >= devices_cap) break;
            FillDeviceInfo(ep, cpp_engine, snap->generation, devices_buf[dev_written++]);
        }
    }

    uint32_t app_written = 0u;
    if (apps_buf && apps_cap > 0u) {
        for (const auto& app : snap->apps) {
            if (app_written >= apps_cap) break;
            FillAppInfo(app, cpp_engine, snap->generation, apps_buf[app_written++]);
        }
    }

    ReleaseSRWLockShared(&engine->lock);

    if (out_devices_written) *out_devices_written = dev_written;
    if (out_apps_written)    *out_apps_written    = app_written;

    if (devices_cap < total_devices || apps_cap < total_apps) {
        return SR_ERR_BUFFER_TOO_SMALL;
    }
    return SR_OK;
}

SR_API SrStatus SR_CALL sr_engine_read_peaks(
    SrEngineHandle engine,
    uint64_t       expected_generation,
    float*         out_peaks,
    uint32_t       peaks_cap,
    uint32_t*      out_peaks_written)
{
    if (out_peaks_written) {
        *out_peaks_written = 0u;
    }
    if (!engine || (peaks_cap > 0u && !out_peaks)) {
        return SR_ERR_INVALID_ARG;
    }

    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint32_t written = engine->engine->ReadPeaksBatch(expected_generation, out_peaks, peaks_cap);
    ReleaseSRWLockShared(&engine->lock);

    if (out_peaks_written) {
        *out_peaks_written = written;
    }
    return SR_OK;
}

SR_API SrStatus SR_CALL sr_engine_set_peak_metering(SrEngineHandle engine, uint8_t enabled, uint32_t interval_ms) {
    if (!engine) {
        return SR_ERR_INVALID_ARG;
    }
    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint64_t id = engine->engine->SetMeteringActive(enabled != 0u, interval_ms);
    ReleaseSRWLockShared(&engine->lock);
    return (id != 0u) ? SR_OK : SR_ERR_QUEUE_FULL;
}

SR_API SrStatus SR_CALL sr_engine_set_endpoint_watch(SrEngineHandle engine, uint8_t enabled) {
    if (!engine) {
        return SR_ERR_INVALID_ARG;
    }
    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint64_t id = engine->engine->SetEndpointWatchActive(enabled != 0u);
    ReleaseSRWLockShared(&engine->lock);
    return (id != 0u) ? SR_OK : SR_ERR_QUEUE_FULL;
}

SR_API SrStatus SR_CALL sr_engine_set_foreground_pid(SrEngineHandle engine, uint32_t pid) {
    if (!engine) {
        return SR_ERR_INVALID_ARG;
    }
    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    (void)engine->engine->SetForegroundPid(pid);
    ReleaseSRWLockShared(&engine->lock);
    return SR_OK;
}

SR_API SrStatus SR_CALL sr_engine_notify_power_resume(SrEngineHandle engine) {
    if (!engine) {
        return SR_ERR_INVALID_ARG;
    }
    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint64_t id = engine->engine->NotifyPowerResume();
    ReleaseSRWLockShared(&engine->lock);
    return (id != 0u) ? SR_OK : SR_ERR_QUEUE_FULL;
}

SR_API SrStatus SR_CALL sr_engine_set_default_device(
    SrEngineHandle  engine,
    const uint16_t* device_id,
    uint32_t        flow,
    uint8_t         include_comms,
    uint64_t*       out_cmd_id)
{
    if (out_cmd_id) *out_cmd_id = 0u;
    DataFlow cpp_flow = DataFlow::Render;
    if (!engine || !device_id || device_id[0] == 0u || !ValidateFlow(flow, cpp_flow)) {
        return SR_ERR_INVALID_ARG;
    }

    AudioCommand cmd{};
    cmd.kind        = CommandKind::SetDefaultDevice;
    cmd.flow        = cpp_flow;
    cmd.bool_flag_a = (include_comms != 0u);
    cmd.endpoint_id = Utf16ToWide(device_id, SR_MAX_DEVICE_ID_CHARS * 2u);
    if (cmd.endpoint_id.empty()) {
        return SR_ERR_INVALID_ARG;
    }

    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint64_t id = engine->engine->PostCommand(cmd);
    ReleaseSRWLockShared(&engine->lock);

    if (out_cmd_id) *out_cmd_id = id;
    return (id != 0u) ? SR_OK : SR_ERR_QUEUE_FULL;
}

SR_API SrStatus SR_CALL sr_engine_set_app_route(
    SrEngineHandle  engine,
    uint32_t        pid,
    const uint16_t* device_id,
    uint32_t        flow,
    uint8_t         propagate_siblings,
    uint8_t         remember_route,
    uint64_t*       out_cmd_id)
{
    if (out_cmd_id) *out_cmd_id = 0u;
    DataFlow cpp_flow = DataFlow::Render;
    if (!engine || !ValidateFlow(flow, cpp_flow)) {
        return SR_ERR_INVALID_ARG;
    }
    if (pid == 0u) {
        return SR_ERR_NOT_ROUTABLE;
    }

    AudioCommand cmd{};
    cmd.kind        = CommandKind::SetAppRoute;
    cmd.flow        = cpp_flow;
    cmd.pid         = pid;
    cmd.bool_flag_a = (propagate_siblings != 0u);
    cmd.bool_flag_b = (remember_route != 0u);
    if (device_id && device_id[0] != 0u) {
        cmd.endpoint_id = Utf16ToWide(device_id, SR_MAX_DEVICE_ID_CHARS * 2u);
    }

    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint64_t id = engine->engine->PostCommand(cmd);
    ReleaseSRWLockShared(&engine->lock);

    if (out_cmd_id) *out_cmd_id = id;
    return (id != 0u) ? SR_OK : SR_ERR_QUEUE_FULL;
}

SR_API SrStatus SR_CALL sr_engine_reset_all_app_routes(
    SrEngineHandle engine,
    uint8_t        clear_saved_memory,
    uint64_t*      out_cmd_id)
{
    if (out_cmd_id) *out_cmd_id = 0u;
    if (!engine) {
        return SR_ERR_INVALID_ARG;
    }

    AudioCommand cmd{};
    cmd.kind        = CommandKind::ResetAllAppRoutes;
    cmd.bool_flag_a = (clear_saved_memory != 0u);

    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint64_t id = engine->engine->PostCommand(cmd);
    ReleaseSRWLockShared(&engine->lock);

    if (out_cmd_id) *out_cmd_id = id;
    return (id != 0u) ? SR_OK : SR_ERR_QUEUE_FULL;
}

SR_API SrStatus SR_CALL sr_engine_set_device_volume(
    SrEngineHandle  engine,
    const uint16_t* device_id,
    uint32_t        flow,
    float           scalar,
    int8_t          mute_op,
    uint32_t        drag_version,
    uint64_t*       out_cmd_id)
{
    if (out_cmd_id) *out_cmd_id = 0u;
    DataFlow cpp_flow = DataFlow::Render;
    MuteOp   cpp_mute = MuteOp::Unchanged;
    if (!engine || !device_id || device_id[0] == 0u ||
        !ValidateFlow(flow, cpp_flow) || !ValidateMuteOp(mute_op, true, cpp_mute))
    {
        return SR_ERR_INVALID_ARG;
    }

    AudioCommand cmd{};
    cmd.kind         = CommandKind::SetEndpointVolume;
    cmd.flow         = cpp_flow;
    cmd.scalar       = scalar;
    cmd.mute_op      = cpp_mute;
    cmd.drag_version = drag_version;
    cmd.endpoint_id  = Utf16ToWide(device_id, SR_MAX_DEVICE_ID_CHARS * 2u);

    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint64_t id = engine->engine->PostCommand(cmd);
    ReleaseSRWLockShared(&engine->lock);

    if (out_cmd_id) *out_cmd_id = id;
    return (id != 0u) ? SR_OK : SR_ERR_QUEUE_FULL;
}

SR_API SrStatus SR_CALL sr_engine_set_app_volume(
    SrEngineHandle engine,
    uint32_t       pid,
    uint32_t       flow,
    float          scalar,
    int8_t         mute_op,
    uint32_t       drag_version,
    uint64_t*      out_cmd_id)
{
    if (out_cmd_id) *out_cmd_id = 0u;
    DataFlow cpp_flow = DataFlow::Render;
    MuteOp   cpp_mute = MuteOp::Unchanged;
    if (!engine || !ValidateFlow(flow, cpp_flow) || !ValidateMuteOp(mute_op, true, cpp_mute)) {
        return SR_ERR_INVALID_ARG;
    }

    AudioCommand cmd{};
    cmd.kind         = CommandKind::SetAppVolume;
    cmd.flow         = cpp_flow;
    cmd.pid          = pid;
    cmd.scalar       = scalar;
    cmd.mute_op      = cpp_mute;
    cmd.drag_version = drag_version;

    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint64_t id = engine->engine->PostCommand(cmd);
    ReleaseSRWLockShared(&engine->lock);

    if (out_cmd_id) *out_cmd_id = id;
    return (id != 0u) ? SR_OK : SR_ERR_QUEUE_FULL;
}

SR_API SrStatus SR_CALL sr_engine_set_global_mic_mute(
    SrEngineHandle engine,
    int8_t         mute_op,
    uint64_t*      out_cmd_id)
{
    if (out_cmd_id) *out_cmd_id = 0u;
    MuteOp cpp_mute = MuteOp::Unchanged;
    if (!engine || !ValidateMuteOp(mute_op, false, cpp_mute)) {
        return SR_ERR_INVALID_ARG;
    }

    AudioCommand cmd{};
    cmd.kind    = CommandKind::SetGlobalMicMute;
    cmd.flow    = DataFlow::Capture;
    cmd.mute_op = cpp_mute;

    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const uint64_t id = engine->engine->PostCommand(cmd);
    ReleaseSRWLockShared(&engine->lock);

    if (out_cmd_id) *out_cmd_id = id;
    return (id != 0u) ? SR_OK : SR_ERR_QUEUE_FULL;
}

SR_API SrStatus SR_CALL sr_mirror_start(SrEngineHandle engine, const SrMirrorSpec* spec, SrMirrorHandle* out_mirror) {
    if (!engine || !spec || !out_mirror) {
        return SR_ERR_INVALID_ARG;
    }
    *out_mirror = nullptr;

    if (spec->struct_size != sizeof(SrMirrorSpec)) {
        return SR_ERR_ABI_MISMATCH;
    }
    if ((spec->abi_version >> 16u) != SR_AUDIO_ABI_VERSION_MAJOR) {
        return SR_ERR_ABI_MISMATCH;
    }

    MirrorSpec cpp_spec{};
    cpp_spec.target_pid       = spec->target_pid;
    cpp_spec.include_tree     = (spec->flags & SR_MIRROR_FLAG_EXCLUDE_TREE) == 0u;
    cpp_spec.target_device_id = Utf16ToWide(spec->target_device_id, SR_MAX_DEVICE_ID_CHARS);
    cpp_spec.gain             = spec->gain;
    cpp_spec.muted            = (spec->muted != 0u);

    uint64_t mirror_id = 0u;
    AcquireSRWLockShared(&engine->lock);
    if (!engine->engine) {
        ReleaseSRWLockShared(&engine->lock);
        return SR_ERR_INVALID_ARG;
    }
    const Status st = engine->engine->StartMirror(cpp_spec, mirror_id);
    if (st == Status::Ok) {
        engine->AddRef();
    }
    ReleaseSRWLockShared(&engine->lock);

    if (st != Status::Ok) {
        return ToSrStatus(st);
    }

    SrMirror_T* handle = new (std::nothrow) SrMirror_T();
    if (!handle) {
        AcquireSRWLockShared(&engine->lock);
        if (engine->engine) {
            engine->engine->StopMirror(mirror_id);
        }
        ReleaseSRWLockShared(&engine->lock);
        engine->Release();
        return SR_ERR_INTERNAL;
    }

    handle->engine_box = engine;
    handle->mirror_id  = mirror_id;
    *out_mirror        = handle;
    return SR_OK;
}

SR_API SrStatus SR_CALL sr_mirror_update_gain(SrMirrorHandle mirror, float gain, uint8_t muted) {
    if (!mirror || !mirror->engine_box) {
        return SR_ERR_INVALID_ARG;
    }

    SrEngine_T* box = mirror->engine_box;
    AcquireSRWLockShared(&box->lock);
    if (!box->engine) {
        ReleaseSRWLockShared(&box->lock);
        return SR_ERR_INVALID_ARG;
    }
    const Status st = box->engine->UpdateMirrorGain(mirror->mirror_id, gain, muted != 0u);
    ReleaseSRWLockShared(&box->lock);
    return ToSrStatus(st);
}

SR_API SrStatus SR_CALL sr_mirror_get_stats(SrMirrorHandle mirror, SrMirrorStats* out_stats) {
    if (!mirror || !mirror->engine_box || !out_stats) {
        return SR_ERR_INVALID_ARG;
    }
    std::memset(out_stats, 0, sizeof(SrMirrorStats));

    MirrorStats cpp_stats{};
    SrEngine_T* box = mirror->engine_box;
    AcquireSRWLockShared(&box->lock);
    if (!box->engine) {
        ReleaseSRWLockShared(&box->lock);
        return SR_ERR_INVALID_ARG;
    }
    const Status st = box->engine->GetMirrorStats(mirror->mirror_id, cpp_stats);
    ReleaseSRWLockShared(&box->lock);

    if (st != Status::Ok) {
        return ToSrStatus(st);
    }

    out_stats->frames_captured      = cpp_stats.frames_captured;
    out_stats->frames_rendered      = cpp_stats.frames_rendered;
    out_stats->underruns            = cpp_stats.underruns;
    out_stats->overruns             = cpp_stats.overruns;
    out_stats->drift_ratio          = cpp_stats.drift_ratio;
    out_stats->estimated_latency_ms = cpp_stats.estimated_latency_ms;
    out_stats->last_hr              = cpp_stats.last_hr;
    out_stats->state                = cpp_stats.state;
    return SR_OK;
}

SR_API void SR_CALL sr_mirror_stop(SrMirrorHandle mirror) {
    if (!mirror) {
        return;
    }
    SrEngine_T* box = mirror->engine_box;
    if (box) {
        AcquireSRWLockShared(&box->lock);
        if (box->engine) {
            box->engine->StopMirror(mirror->mirror_id);
        }
        ReleaseSRWLockShared(&box->lock);
        box->Release();
    }
    delete mirror;
}

SR_API void SR_CALL sr_dsp_apply_gain_f32(const float* src, float* dst, uint32_t count, float gain) {
    sr::audio::dsp::ApplyGainSoftLimit(src, dst, count, gain);
}

SR_API void SR_CALL sr_dsp_sanitize_f32(const float* src, float* dst, uint32_t count) {
    sr::audio::dsp::SanitizeFloat(src, dst, count);
}

SR_API void SR_CALL sr_dsp_pcm16_to_f32(const int16_t* src, float* dst, uint32_t count) {
    sr::audio::dsp::Pcm16ToFloat(src, dst, count);
}

SR_API void SR_CALL sr_dsp_f32_to_pcm16(const float* src, int16_t* dst, uint32_t count) {
    sr::audio::dsp::FloatToPcm16(src, dst, count);
}

SR_API void SR_CALL sr_dsp_stereo_to_surround_f32(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) {
    sr::audio::dsp::StereoToSurround(stereo_src, dst, frame_count, out_channels);
}

} // extern "C"
