#ifdef __cplusplus
#error "test_capi_c11.c must be compiled as pure C11 (/TC), not C++!"
#endif

#include "sr_audio_capi.h"

#include <math.h>
#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* C11 compile-time ABI & struct layout verification */
_Static_assert(SR_AUDIO_ABI_VERSION == ((1u << 16) | 0u), "Unexpected ABI version");
_Static_assert(sizeof(SrAbiInfo) == 16u, "SrAbiInfo ABI size mismatch");
_Static_assert(alignof(SrAbiInfo) == 4u, "SrAbiInfo ABI align mismatch");
_Static_assert(offsetof(SrAbiInfo, os_build) == 12u, "SrAbiInfo.os_build offset mismatch");

_Static_assert(sizeof(SrCommandResult) == 32u, "SrCommandResult ABI size mismatch");
_Static_assert(offsetof(SrCommandResult, actual_scalar) == 20u, "SrCommandResult.actual_scalar offset mismatch");
_Static_assert(offsetof(SrCommandResult, actual_muted) == 24u, "SrCommandResult.actual_muted offset mismatch");

_Static_assert(sizeof(SrMirrorStats) == 40u, "SrMirrorStats ABI size mismatch");
_Static_assert(offsetof(SrMirrorStats, frames_rendered) == 8u, "SrMirrorStats.frames_rendered offset mismatch");
_Static_assert(offsetof(SrMirrorStats, drift_ratio) == 24u, "SrMirrorStats.drift_ratio offset mismatch");
_Static_assert(offsetof(SrMirrorStats, state) == 36u, "SrMirrorStats.state offset mismatch");

_Static_assert(offsetof(SrEngineConfig, on_event) == 16u, "SrEngineConfig.on_event offset mismatch");
_Static_assert(offsetof(SrDeviceInfo, id) == 8u, "SrDeviceInfo.id offset mismatch");
_Static_assert(offsetof(SrDeviceInfo, flow) == 520u, "SrDeviceInfo.flow offset mismatch");
_Static_assert(offsetof(SrSnapshotHeader, generation) == 8u, "SrSnapshotHeader.generation offset mismatch");
_Static_assert(offsetof(SrMirrorSpec, target_device_id) == 16u, "SrMirrorSpec.target_device_id offset mismatch");

static float make_f32_bits(uint32_t bits) {
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

int sr_run_c11_abi_tests(void) {
    int failures = 0;

    printf("[ RUN      ] C11Abi.QueryAndDspExports\n");

    /* 1. sr_abi_query handshake & error handling */
    if (sr_abi_query(NULL) != SR_ERR_INVALID_ARG) {
        fprintf(stderr, "  C11Abi: sr_abi_query(NULL) expected SR_ERR_INVALID_ARG\n");
        ++failures;
    }

    {
        SrAbiInfo bad;
        memset(&bad, 0, sizeof(bad));
        bad.struct_size = 8u;
        if (sr_abi_query(&bad) != SR_ERR_ABI_MISMATCH) {
            fprintf(stderr, "  C11Abi: sr_abi_query(bad size) expected SR_ERR_ABI_MISMATCH\n");
            ++failures;
        }
    }

    {
        SrAbiInfo info;
        memset(&info, 0, sizeof(info));
        info.struct_size = (uint32_t)sizeof(SrAbiInfo);
        if (sr_abi_query(&info) != SR_OK) {
            fprintf(stderr, "  C11Abi: sr_abi_query(valid) failed\n");
            ++failures;
        } else {
            if (info.abi_version != SR_AUDIO_ABI_VERSION) {
                fprintf(stderr, "  C11Abi: abi_version mismatch\n");
                ++failures;
            }
            if (info.os_build == 0u) {
                fprintf(stderr, "  C11Abi: os_build == 0\n");
                ++failures;
            }
        }
    }

    /* 2. sr_dsp_sanitize_f32 */
    {
        float in_buf[5];
        float out_buf[5];
        in_buf[0] = make_f32_bits(0x7FC00001u); /* +NaN */
        in_buf[1] = make_f32_bits(0x7F800000u); /* +Inf */
        in_buf[2] = make_f32_bits(0xFF800000u); /* -Inf */
        in_buf[3] = 0.5f;
        in_buf[4] = -0.25f;

        sr_dsp_sanitize_f32(in_buf, out_buf, 5u);
        if (out_buf[0] != 0.0f || out_buf[1] != 1.0f || out_buf[2] != -1.0f ||
            out_buf[3] != 0.5f || out_buf[4] != -0.25f) {
            fprintf(stderr, "  C11Abi: sr_dsp_sanitize_f32 mismatch\n");
            ++failures;
        }
    }

    /* 3. sr_dsp_apply_gain_f32 (mute, linear, soft-knee) */
    {
        const float src[4] = {0.5f, -0.5f, 0.25f, 1.0f};
        float dst[4];

        sr_dsp_apply_gain_f32(src, dst, 4u, 0.0f);
        if (dst[0] != 0.0f || dst[1] != 0.0f || dst[2] != 0.0f || dst[3] != 0.0f) {
            fprintf(stderr, "  C11Abi: sr_dsp_apply_gain_f32(0.0f) failed\n");
            ++failures;
        }

        sr_dsp_apply_gain_f32(src, dst, 4u, 2.0f);
        /* 0.25 * 2 = 0.5 <= 0.75 linear; 1.0 * 2 = 2.0 soft-limited < 1.0 */
        if (fabsf(dst[2] - 0.5f) > 1.0e-5f || !(dst[3] > 0.99f && dst[3] < 1.0f)) {
            fprintf(stderr, "  C11Abi: sr_dsp_apply_gain_f32(2.0f) failed (dst[2]=%f dst[3]=%f)\n",
                    (double)dst[2], (double)dst[3]);
            ++failures;
        }
    }

    /* 4. sr_dsp_pcm16_to_f32 & sr_dsp_f32_to_pcm16 */
    {
        const int16_t pcm_in[4] = {-32768, 0, 16384, 32767};
        float f32[4];
        int16_t pcm_out[4];

        sr_dsp_pcm16_to_f32(pcm_in, f32, 4u);
        if (fabsf(f32[0] + 1.0f) > 1.0e-6f || f32[1] != 0.0f || fabsf(f32[2] - 0.5f) > 1.0e-6f) {
            fprintf(stderr, "  C11Abi: sr_dsp_pcm16_to_f32 failed\n");
            ++failures;
        }

        sr_dsp_f32_to_pcm16(f32, pcm_out, 4u);
        if (pcm_out[1] != 0 || pcm_out[2] < 16383 || pcm_out[2] > 16384 || pcm_out[3] < 32766) {
            fprintf(stderr, "  C11Abi: sr_dsp_f32_to_pcm16 failed\n");
            ++failures;
        }
    }

    /* 5. sr_dsp_stereo_to_surround_f32 (5.1) */
    {
        const float stereo[4] = {0.25f, -0.75f, -0.5f, 0.125f};
        float surround[12];
        memset(surround, 0x7F, sizeof(surround));

        sr_dsp_stereo_to_surround_f32(stereo, surround, 2u, 6u);
        if (surround[0] != 0.25f || surround[1] != -0.75f ||
            surround[2] != 0.0f || surround[3] != 0.0f || surround[4] != 0.0f || surround[5] != 0.0f ||
            surround[6] != -0.5f || surround[7] != 0.125f ||
            surround[8] != 0.0f || surround[9] != 0.0f || surround[10] != 0.0f || surround[11] != 0.0f) {
            fprintf(stderr, "  C11Abi: sr_dsp_stereo_to_surround_f32 failed\n");
            ++failures;
        }
    }

    if (failures == 0) {
        printf("[       OK ] C11Abi.QueryAndDspExports\n");
    } else {
        printf("[  FAILED  ] C11Abi.QueryAndDspExports (%d failure(s))\n", failures);
    }
    return failures == 0 ? 0 : 1;
}
