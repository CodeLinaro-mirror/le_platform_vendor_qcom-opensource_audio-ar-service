/*=========================================================================

  @file ar_lpm.h

  @brief Low Power Management handler for audio-ar-service.
         Registers as "audio-umd" pm client; handles pm-enter/pm-exit/pm-cancel
         from sleep-notify@audio-umd.service.

==========================================================================*/

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifndef _AR_LPM_H_
#define _AR_LPM_H_

#include "audio_log_util.h"

/*
 * ar_lpm_init - register with the pm framework as "audio-umd".
 *
 * Spawns the background pm-monitor thread (inside pm_register).
 * Must be called after audio_service_base_init() so AGM SSR callbacks are live.
 *
 * Returns 0 on success, negative errno on failure.
 */
int HIDDEN_ATTR ar_lpm_init(void);

/*
 * ar_lpm_deinit - deregister from the pm framework and stop the monitor thread.
 *
 * Safe to call even if ar_lpm_init() was never called or failed.
 */
void HIDDEN_ATTR ar_lpm_deinit(void);

/* Notify the PM layer after SSR-UP recovery has restored the audio service. */
void HIDDEN_ATTR ar_lpm_ssr_up_notify(void);

#endif /* _AR_LPM_H_ */
