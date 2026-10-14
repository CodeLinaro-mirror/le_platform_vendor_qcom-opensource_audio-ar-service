/*=========================================================================

  @file ar_qlf_diag.h

  @brief Public API for the AR 2.0 QLF (Qualcomm Logging Framework)
         diagnostic wrapper module.

  Provides QLF client initialization and postmortem triggering for the
  AR 2.0 audio service. General logging uses AUDIO_BASE_LOG() from
  audio_log_util.h; critical and error messages are mirrored to the QLF
  ring buffer by the audio logging utility.

  All code is guarded by ENABLE_QLF.

==========================================================================*/

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifndef _AR_QLF_DIAG_H_
#define _AR_QLF_DIAG_H_

#ifdef ENABLE_QLF

#include <stdint.h>
#include <syslog.h>
#include <stdbool.h>
#include "qlf_client.h"

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

/* =========================================================================
 * Constants
 * ========================================================================= */

/** QLF client name registered with the QLF framework. */
#define AR_QLF_CLIENT_NAME              "ar_audio_service"

/** Boot-up diagnostic event name (max 31 chars + null). */
#define AR_AUDIO_SERVICE_BOOT_UP_EVENT  "ar_audio_service_boot_up"

/**
 * Controller diagnostic-crossover event name (max 31 chars + null).
 * AR 2.0 for controller-side triggers (e.g. SSR / stream / low-power-mode fault
 * paths) that need a postmortem dump outside of the boot-up flow. The current
 * shutdown path and AGM graph-failure path use this event.
 */
#define AR_CONTROLLER_DX_EVENT          "ar_controller_dx_event"

/* =========================================================================
 * Public API
 * ========================================================================= */

/**
 * @brief Initialize the QLF client for the AR 2.0 audio service.
 *
 * Populates a QLFConfig_t, calls QLF_Init(), and registers the command
 * callback ar_qlf_event_callback(). Called by the QLF startup worker.
 *
 * @return 0 on success.
 */
int32_t ar_qlf_init(void);

/**
 * @brief Start QLF initialization asynchronously.
 *
 * Launches a detached worker that initializes QLF, waits for /var/log to be
 * available, marks diagnostics ready, and triggers the boot-up postmortem.
 * Returns without waiting for the worker to complete; failure to start the
 * worker does not block audio-service initialization. Thread-creation errors
 * are logged internally; QLF startup failure does not block the service.
 */
void ar_qlf_startup(void);

/**
 * @brief Return whether AR QLF diagnostics are ready for use.
 *
 * Readiness is published only after QLF initialization succeeds and the
 * startup worker confirms that /var/log is available for postmortem output.
 *
 * @return true when AR callers may use QLF diagnostics.
 */
bool ar_qlf_is_ready(void);

/**
 * @brief Publish AR QLF diagnostic readiness.
 *
 * Intended for the startup worker after QLF initialization and /var/log
 * readiness have both been confirmed.
 */
void ar_qlf_set_ready(bool ready);

/**
 * @brief Trigger a QLF postmortem event.
 *
 * Wraps QLF_TriggerPostMortem() and signals the QLF command thread to invoke
 * the callback and dump logs. Error details are emitted through AUDIO_BASE_LOG()
 * and mirrored to the ring buffer by audio-log-util when severity is ERROR or
 * CRITICAL.
 *
 * @param[in] event_name  Unique event name string; max 31 chars + null.
 *                        Must not be NULL.
 * @return 0 on success, -EAGAIN when QLF diagnostics are not ready.
 */
int32_t ar_qlf_trigger_postmortem(const char *event_name);

#ifdef __cplusplus
}
#endif /* __cplusplus */

#endif /* ENABLE_QLF */
#endif /* _AR_QLF_DIAG_H_ */
