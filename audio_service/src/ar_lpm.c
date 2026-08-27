/*=========================================================================

  @file ar_lpm.c

  @brief Low Power Management handler for audio-ar-service.

  Registers as the "audio-umd" pm client so that the systemd drop-in
  sleep-notify@audio-umd.service can gate Deep Sleep / S2R transitions:

    ExecStart    = pm-notify audio-umd pm-enter
    ExecStopPost = pm-notify audio-umd pm-exit

  Implements pm_ops_s callbacks:
    pm_enter  - quiesce audio and record this cycle's pm mode.
    pm_exit   - restore device_sg directly for S2R. DS/QB remains
                asynchronous when SSR recovery is unavailable.

==========================================================================*/

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#include <errno.h>
#include <stdbool.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "audio_log_util.h"
#include <bootkpi/logging.h>
#include "coreinit.h"
#include "ar_lpm.h"
#include "ar_prm.h"
#include "device_sg.h"
#include "pm_client_lib.h"
#include "pcm_client_lib.h"
#include "agm/agm_api.h"

#define PM_CLIENT_NAME        "audio-umd"
#define PM_ENTER_STOP_TIMEOUT_MS  3000   /* max wait for device subgraph to stop */
#define PM_ENTER_POLL_INTERVAL_MS   50
#define PM_MODE_INVALID           ((enum PM_MODE)-1)

enum ar_lpm_event {
    AR_LPM_EVENT_DEEP_SLEEP,
    AR_LPM_EVENT_SUSPEND_RAM,
    AR_LPM_EVENT_QUICK_BOOT,
    AR_LPM_EVENT_RESUME_RAM,
    AR_LPM_EVENT_CANCEL,
};

typedef struct ar_lpm_ctx {
    /* Protects PM-cycle state owned by this context. */
    pthread_mutex_t mutex;
    pm_client_t pm_handle;
    bool is_suspended;
    /* Protected by g_lpm_ssr_wait_mutex; true only during an active DS wait. */
    bool ssr_wait_armed;
    enum PM_MODE entered_mode;
} ar_lpm_ctx_t;

/* PM client context. Access is coordinated with g_lpm_ssr_wait_mutex when
 * the SSR callback and context teardown can run concurrently. */
static ar_lpm_ctx_t *g_ar_lpm_ctx = NULL;

/* Process-lifetime semaphore used by DS pm-exit to wait for SSR UP. */
static sem_t g_lpm_ssr_resume_sem;

/* Protects SSR wait arming, semaphore token draining/posting, and context
 * pointer lifetime across ar_lpm_ssr_up_notify() and ar_lpm_deinit(). */
static pthread_mutex_t g_lpm_ssr_wait_mutex = PTHREAD_MUTEX_INITIALIZER;

static int audio_pm_wait_for_sessions(void)
{
    bool active;
    int waited_ms = 0;

    while (waited_ms < PM_ENTER_STOP_TIMEOUT_MS) {
        active = agm_has_active_sessions();
        if (!active)
            return 0;

        usleep(PM_ENTER_POLL_INTERVAL_MS * 1000);
        waited_ms += PM_ENTER_POLL_INTERVAL_MS;
    }

    AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                   "audio pm: user session(s) still active after %dms",
                   waited_ms);
    return -EBUSY;
}

static int audio_pm_audio_stop(void)
{
    int32_t rc;

    if (audio_service_get_sg_params(NULL, NULL))
        device_sg_deinit();

    rc = ar_prm_release_default_mclk();
    if (rc != 0) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "audio_pm_audio_stop: ar_prm_release_default_mclk failed rc=%d",
                       rc);
    }

    return rc;
}

static int audio_pm_audio_start(void)
{
    int32_t rc;
    uint32_t device_id;
    uint32_t device_kv;

    rc = ar_prm_set_default_mclk();
    if (rc != 0) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "audio_pm_audio_start: ar_prm_set_default_mclk failed rc=%d",
                       rc);
    }

    if (audio_service_get_sg_params(&device_id, &device_kv))
        device_sg_init((int)device_id, device_kv);

    return rc;
}

/* Must be called with ctx->mutex held. */
static void audio_pm_enter_record(ar_lpm_ctx_t *ctx, enum PM_MODE mode)
{
    pthread_mutex_lock(&g_lpm_ssr_wait_mutex);

    if (mode == PM_MODE_DS) {
        while (sem_trywait(&g_lpm_ssr_resume_sem) == 0)
            ;
        ctx->ssr_wait_armed = true;
    } else {
        ctx->ssr_wait_armed = false;
    }

    pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);

    ctx->entered_mode = mode;
}

/* Must be called with ctx->mutex held. */
static int audio_pm_exit_wait_for_ssr(ar_lpm_ctx_t *ctx, enum PM_MODE mode)
{
    struct timespec ts;
    enum PM_MODE entered_mode;

    entered_mode = ctx->entered_mode;

    if (entered_mode == PM_MODE_INVALID) {
        pthread_mutex_lock(&g_lpm_ssr_wait_mutex);
        ctx->ssr_wait_armed = false;
        pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "pm-exit mode=%d without matching pm-enter", mode);
        return -EINVAL;
    }

    if (mode != entered_mode) {
        ctx->entered_mode = PM_MODE_INVALID;
        pthread_mutex_lock(&g_lpm_ssr_wait_mutex);
        ctx->ssr_wait_armed = false;
        pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "pm-exit mode mismatch: enter=%d exit=%d",
                       entered_mode, mode);
        return -EINVAL;
    }

    ctx->entered_mode = PM_MODE_INVALID;
    /* S2R retains DSP state; skip the DS SSR wait and disarm. */
    if (mode != PM_MODE_DS) {
        pthread_mutex_lock(&g_lpm_ssr_wait_mutex);
        ctx->ssr_wait_armed = false;
        pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);
        return 0;
    }

    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += 5;

    int ret = 0;

    if (sem_clockwait(&g_lpm_ssr_resume_sem, CLOCK_MONOTONIC, &ts) == -1) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "DS pm-exit: DSP did not come back within 5s (errno=%d)", errno);
        ret = -ETIMEDOUT;
    }

    pthread_mutex_lock(&g_lpm_ssr_wait_mutex);
    ctx->ssr_wait_armed = false;
    pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);

    return ret;
}

void ar_lpm_ssr_up_notify(void)
{
    pthread_mutex_lock(&g_lpm_ssr_wait_mutex);

    if (g_ar_lpm_ctx && g_ar_lpm_ctx->ssr_wait_armed)
        sem_post(&g_lpm_ssr_resume_sem);

    pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);
}

/* Must be called with ctx->mutex held. */
static int ar_lpm_handle_event(ar_lpm_ctx_t *ctx, enum ar_lpm_event event)
{
    int ret = 0;

    if (!ctx)
        return -EINVAL;

    if (event == AR_LPM_EVENT_DEEP_SLEEP)
        bootkpi_log_line("ar deep sleep start");
    else if (event == AR_LPM_EVENT_QUICK_BOOT)
        bootkpi_log_line("ar quick boot start");

    switch (event) {
    case AR_LPM_EVENT_DEEP_SLEEP:
    case AR_LPM_EVENT_SUSPEND_RAM:
        if (!ctx->is_suspended) {
            /* Mark the graph suspended before teardown starts so a partial
             * stop remains recoverable if a later step fails. */
            ctx->is_suspended = true;
            ret = audio_pm_audio_stop();
            if (ret != 0) {
                int restore_ret = audio_pm_audio_start();

                if (restore_ret == 0) {
                    ctx->is_suspended = false;
                } else {
                    AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                                   "audio stop failed rc=%d and restore failed rc=%d; "
                                   "leaving suspended state for retry",
                                   ret, restore_ret);
                }
            }
        }
        break;

    case AR_LPM_EVENT_QUICK_BOOT:
        /* DS/QB graph and MCLK recovery is performed by the SSR callback. */
        ctx->is_suspended = false;
        break;

    case AR_LPM_EVENT_RESUME_RAM:
    case AR_LPM_EVENT_CANCEL:
        if (ctx->is_suspended) {
            ret = audio_pm_audio_start();
            if (ret == 0)
                ctx->is_suspended = false;
        }
        break;

    default:
        ret = -EINVAL;
        break;
    }

    if (ret == 0) {
        if (event == AR_LPM_EVENT_DEEP_SLEEP)
            bootkpi_log_line("ar deep sleep complete");
        else if (event == AR_LPM_EVENT_QUICK_BOOT)
            bootkpi_log_line("ar quick boot complete");
    }

    return ret;
}

/* pm_enter callback — called by pm-monitor thread on pm-enter notification */
static int audio_pm_enter(void *ctxt, enum PM_MODE mode)
{
    ar_lpm_ctx_t *ctx = ctxt;
    int ret;

    if (!ctx || (mode != PM_MODE_DS && mode != PM_MODE_S2R))
        return -EINVAL;

    pthread_mutex_lock(&ctx->mutex);

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                   "pm-enter received mode=%d", (int)mode);

    /*
     * Stop the device subgraph so the PCM session is torn down cleanly
     * before we check for active sessions.  Without this, the reference
     * session shows up as active and we would always NACK regardless of
     * whether user audio is running.
     */
    ret = ar_lpm_handle_event(ctx, mode == PM_MODE_DS ?
                              AR_LPM_EVENT_DEEP_SLEEP :
                              AR_LPM_EVENT_SUSPEND_RAM);
    if (ret < 0) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "pm-enter: audio stop failed ret=%d, sending NACK", ret);
        pthread_mutex_unlock(&ctx->mutex);
        return ret;
    }

    /*
     * Poll until no started sessions remain or timeout expires. Any sessions
     * still alive after that are genuine user sessions, so restore audio and
     * NACK the suspend request.
     */
    ret = audio_pm_wait_for_sessions();
    if (ret != 0) {
        /* Restore audio so it remains functional after the NACK */
        (void)ar_lpm_handle_event(ctx, AR_LPM_EVENT_CANCEL);
        pthread_mutex_unlock(&ctx->mutex);
        return ret;
    }

    audio_pm_enter_record(ctx, mode);
    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                   "pm-enter: reference session torn down, recorded mode=%d",
                   (int)mode);
    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                   "pm-enter: sending ACK");

    pthread_mutex_unlock(&ctx->mutex);
    return 0;
}

/*
 * PCM impose callback for STR. This is an independent OFF/TUR_L1 pair and
 * must not arm or wait on the Deep Sleep SSR semaphore.
 */
static int audio_pm_impose(void *ctxt, int level)
{
    ar_lpm_ctx_t *ctx = ctxt;
    int ret;

    if (!ctx)
        return -EINVAL;

    pthread_mutex_lock(&ctx->mutex);
    if (ctx->entered_mode != PM_MODE_INVALID) {
        enum PM_MODE entered_mode = ctx->entered_mode;
        pthread_mutex_unlock(&ctx->mutex);
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "impose level=%d rejected during PM mode=%d",
                       level, (int)entered_mode);
        return -EBUSY;
    }

    switch (level) {
    case VPP_VLVL_OFF:
        ret = ar_lpm_handle_event(ctx, AR_LPM_EVENT_SUSPEND_RAM);
        if (ret != 0)
            goto out;

        ret = audio_pm_wait_for_sessions();
        if (ret != 0) {
            (void)ar_lpm_handle_event(ctx, AR_LPM_EVENT_CANCEL);
            goto out;
        }

        AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                       "impose OFF: audio suspended for STR");
        break;

    case VPP_VLVL_TUR_L1:
        ret = ar_lpm_handle_event(ctx, AR_LPM_EVENT_RESUME_RAM);
        if (ret != 0)
            goto out;

        AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                       "impose TUR_L1: audio restored after STR");
        break;

    default:
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "impose: unsupported PCM level=%d", level);
        ret = -EINVAL;
        break;
    }

out:
    pthread_mutex_unlock(&ctx->mutex);
    return ret;
}

/* pm_exit callback — called by pm-monitor thread on pm-exit notification */
static int audio_pm_exit(void *ctxt, enum PM_MODE mode)
{
    int ret;
    ar_lpm_ctx_t *ctx = ctxt;

    if (!ctx || (mode != PM_MODE_DS && mode != PM_MODE_S2R))
        return -EINVAL;

    pthread_mutex_lock(&ctx->mutex);

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                   "pm-exit received mode=%d", (int)mode);

    if (mode == PM_MODE_DS) {
        ret = audio_pm_exit_wait_for_ssr(ctx, mode);
        if (ret != 0) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                           "pm-exit: mode check or ssr wait failed ret=%d, sending NACK", ret);
            pthread_mutex_unlock(&ctx->mutex);
            return ret;
        }
    }

    /*
     * S2R / DSP retention: DSP was never powered down so SSR did not fire.
     * audio_service_ssr_cb() never ran, so device_sg was not restored.
     * Bring it up here — equivalent to AWE's RESUME_RAM / awemgr_audio_start() path.
     *
     * DS / QB: SSR UP callback already called device_sg_init() before posting
     * g_lpm_ssr_resume_sem, so we must not call it again here.
     */
    if (mode == PM_MODE_S2R) {
        ret = ar_lpm_handle_event(ctx, AR_LPM_EVENT_RESUME_RAM);
        if (ret < 0) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                           "pm-exit S2R: audio resume failed ret=%d, sending NACK",
                           ret);
            ctx->entered_mode = PM_MODE_INVALID;
            pthread_mutex_unlock(&ctx->mutex);
            return ret;
        }
    } else {
        (void)ar_lpm_handle_event(ctx, AR_LPM_EVENT_QUICK_BOOT);
    }

    ctx->entered_mode = PM_MODE_INVALID;

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                   "pm-exit: DSP ready, sending ACK");
    pthread_mutex_unlock(&ctx->mutex);
    return 0;
}

static struct pm_ops_s g_pm_ops = {
    .pm_enter  = audio_pm_enter,
    .pm_exit   = audio_pm_exit,
    .pm_cancel = NULL,
    .impose    = audio_pm_impose,
    .impose_v2 = NULL,
};

int ar_lpm_init(void)
{
    int ret;
    ar_lpm_ctx_t *ctx;

    if (g_ar_lpm_ctx)
        return 0;

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "ar_lpm_init: failed to allocate PM context");
        return -ENOMEM;
    }
    ret = pthread_mutex_init(&ctx->mutex, NULL);
    if (ret != 0) {
        free(ctx);
        return -ret;
    }

    if (sem_init(&g_lpm_ssr_resume_sem, 0, 0) != 0) {
        ret = -errno;
        goto fail_ctx;
    }
    ctx->entered_mode = PM_MODE_INVALID;

    pthread_mutex_lock(&g_lpm_ssr_wait_mutex);
    g_ar_lpm_ctx = ctx;
    pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);

    ret = pm_register(PM_CLIENT_NAME, &g_pm_ops, ctx, &ctx->pm_handle);
    if (ret < 0) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                       "pm_register(%s) failed ret=%d", PM_CLIENT_NAME, ret);
        sem_destroy(&g_lpm_ssr_resume_sem);
        goto fail_ctx;
    }

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                   "pm_register(%s) succeeded", PM_CLIENT_NAME);
    return 0;

fail_ctx:
    pthread_mutex_lock(&g_lpm_ssr_wait_mutex);
    g_ar_lpm_ctx = NULL;
    pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);

    pthread_mutex_destroy(&ctx->mutex);
    free(ctx);
    return ret;
}

void ar_lpm_deinit(void)
{
    ar_lpm_ctx_t *ctx;

    pthread_mutex_lock(&g_lpm_ssr_wait_mutex);
    ctx = g_ar_lpm_ctx;
    if (!ctx) {
        pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);
        return;
    }

    ctx->ssr_wait_armed = false;
    g_ar_lpm_ctx = NULL;
    pthread_mutex_unlock(&g_lpm_ssr_wait_mutex);

    pm_deregister(ctx->pm_handle);
    pthread_mutex_destroy(&ctx->mutex);
    sem_destroy(&g_lpm_ssr_resume_sem);
    free(ctx);
    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                   "pm_deregister(%s) done", PM_CLIENT_NAME);
}
