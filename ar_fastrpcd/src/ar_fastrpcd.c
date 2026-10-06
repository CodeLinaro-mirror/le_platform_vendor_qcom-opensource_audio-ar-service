/*=========================================================================

  @file ar_fastrpcd.c

  @brief FastRPC default-listener registration daemon for the AR (AudioReach)
         audio stack. Registers the calling process as the DSP's default
         listener for the AUDIO_PD process domain on ADSP0/ADSP1/ADSP2,
         enabling dynamic .so module loading requests from the DSP to be
         serviced on the HLOS side.

  ==========================================================================*/

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#include <syslog.h>
#include <stdarg.h>
#include <stdio.h>
#include <errno.h>
#include <stdbool.h>
#include <systemd/sd-daemon.h>

#include "fastrpc_api.h"
#include "remote.h"
#include "adsp_default_listener.h"
#include "ssr_api.h"

#define MAX_LOG_BUF_SIZE             (256)
#define LOG_TAG                      "AR_FASTRPCD"

#define MAX_DOMAIN_CNT               (3)
#define AR_DOMAIN_TYPE               FASTRPC_HPASS
#define AR_PD_TYPE                   AUDIO_PD
#define MAX_NUM_RETRY                25
#define AR_FRPC_SLEEP_US             500000

#ifndef SOC_ID_FILE
#define SOC_ID_FILE                  "/sys/devices/soc0/soc_id"
#endif
#ifndef CHIPINFO_ID_NORD
#define CHIPINFO_ID_NORD             690
#endif
#ifndef CHIPINFO_ID_SECA
#define CHIPINFO_ID_SECA             742
#endif
#define AR_DSP_COUNT_NORD            3
#define AR_DSP_COUNT_SECA            2

// Global variables
static fastrpc_domain rpc_domains[MAX_DOMAIN_CNT];
static pthread_mutex_t g_ar_fastrpcd_ssr_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ar_fastrpcd_ssr_cond  = PTHREAD_COND_INITIALIZER;
static uint32_t g_ssr_restart_complete_count = 0;
static uint32_t g_ar_active_dsp_count = 0;

static void ar_fastrpcd_log(int severity, const char* fmt, ... );
static int fastrpc_init_internal(int domain, int pd, const char* name);
static int dsp_fastrpc_init_start(void);
static void *ar_fastprc_ssr_monitor_thread(void* args);
static int ar_frpcd_ssr_evt_callback(ssr_ss_id_t ss_id_mask, ssr_event_t event_id, void *ctx);
static int ar_fastrpcd_detect_active_dsp_count(void);
static uint64_t ar_fastrpcd_get_ssr_ss_id_mask(void);

static void ar_fastrpcd_log(int severity, const char* fmt, ... )
{
    va_list ap;
    char buf[MAX_LOG_BUF_SIZE];
    va_start(ap, fmt);
    vsnprintf(buf, MAX_LOG_BUF_SIZE, fmt, ap);
    va_end(ap);
    syslog(severity, "%s - %s", LOG_TAG, buf);
}

static int fastrpc_init_internal(int domain, int pd, const char* name)
{
    int32_t rc = 0;
    int32_t retry_count = MAX_NUM_RETRY;

    do
    {
        rc = fastrpc_pd_infra_init(domain, pd);
        if (rc) {
            ar_fastrpcd_log(LOG_WARNING,
                "fastrpc_pd_infra_init() failed for %s, try again", name);

            // sleep for 500ms before retry
            // as it takes some time for glink to be full ready for all domains
            usleep(AR_FRPC_SLEEP_US);
            --retry_count;
        }
    } while(rc && retry_count);

    if (rc) {
        ar_fastrpcd_log(LOG_ERR,
            "fastrpc_pd_infra_init() failed for Domain=%s, PD=Audio", name);
        return rc;
    }

    adsp_reset_listener_handle();
    rc = adsp_default_listener_register();

    if (rc) {
        ar_fastrpcd_log(LOG_ERR,
            "adsp_default_listener_register failed for %s", name);
        return rc;
    }

    ar_fastrpcd_log(LOG_NOTICE, "fastrpc_init_internal ok for %s", name);
    return rc;
}

/*
 * Seca carries only ADSP0 (LPASS) + ADSP1 (GPDSP0); ADSP2 (GPDSP1) is not
 * present on that chip, so neither the SSR subscription mask nor the
 * restart-complete wait count can be the fixed 3-domain value used on Nord.
 */
static int ar_fastrpcd_detect_active_dsp_count(void)
{
    FILE *fp = NULL;
    uint32_t soc_id = 0;
    int count = -1;

    fp = fopen(SOC_ID_FILE, "r");
    if (NULL == fp) {
        ar_fastrpcd_log(LOG_ERR, "Error opening file %s", SOC_ID_FILE);
        return -ENOENT;
    }

    if (fscanf(fp, "%u", &soc_id) != 1) {
        ar_fastrpcd_log(LOG_ERR, "Failed to read soc_id from %s", SOC_ID_FILE);
        fclose(fp);
        return -EIO;
    }
    fclose(fp);

    if (soc_id == CHIPINFO_ID_NORD) {
        count = AR_DSP_COUNT_NORD;
    } else if (soc_id == CHIPINFO_ID_SECA) {
        count = AR_DSP_COUNT_SECA;
    } else {
        ar_fastrpcd_log(LOG_ERR, "soc_id[%u] is not recognized", soc_id);
        return -EINVAL;
    }

    ar_fastrpcd_log(LOG_NOTICE, "soc_id[%u] detected, active_dsp_count=%d",
        soc_id, count);
    return count;
}

static uint64_t ar_fastrpcd_get_ssr_ss_id_mask(void)
{
    uint64_t ss_id_mask = (uint64_t)SS_ID_LPASS;

    if (g_ar_active_dsp_count >= 2) {
        ss_id_mask |= (uint64_t)SS_ID_ADSP1;
    }
    if (g_ar_active_dsp_count >= 3) {
        ss_id_mask |= (uint64_t)SS_ID_ADSP2;
    }

    return ss_id_mask;
}

static int dsp_fastrpc_init_start(void)
{
    int rc = 0;
    fastrpc_domain *domain = NULL;
    system_req_payload req = {0};

    req.id = FASTRPC_GET_DOMAINS;
    req.sys.domains = rpc_domains;
    req.sys.flags = DOMAINS_LIST_FLAGS_SET_TYPE(req.sys.flags, AR_DOMAIN_TYPE);
    req.sys.max_domains = MAX_DOMAIN_CNT;

    rc = remote_system_request(&req);
    if (rc) {
        ar_fastrpcd_log(LOG_ERR, "remote system request failed");
        goto exit;
    }

    for (int i = 0; i < req.sys.num_domains; i++) {
        domain = &req.sys.domains[i];

        if (domain->type != AR_DOMAIN_TYPE) {
            ar_fastrpcd_log(LOG_WARNING, "unexpected domain name %s domain id %d",
                domain->name, domain->id);
                continue;
        }

        // no concurrency supported for fastrpc default register API
        // handle it one by one
        rc = fastrpc_init_internal(domain->id, AR_PD_TYPE, domain->name);
        if (rc) {
            ar_fastrpcd_log(LOG_ERR, "register fail on domain %s domain->id %d",
                domain->name, domain->id);
            goto exit;
        }
    }

exit:
    return rc;
}

static void *ar_fastprc_ssr_monitor_thread(void* args)
{
    while (1) {

        pthread_mutex_lock(&g_ar_fastrpcd_ssr_mutex);
        while (g_ssr_restart_complete_count != g_ar_active_dsp_count) {
            pthread_cond_wait(&g_ar_fastrpcd_ssr_cond, &g_ar_fastrpcd_ssr_mutex);
        }
        pthread_mutex_unlock(&g_ar_fastrpcd_ssr_mutex);

        if (0 != dsp_fastrpc_init_start()) {
            ar_fastrpcd_log(LOG_ERR, "ar_fastrpcd: dsp_fastrpc_init error");
        }

        pthread_mutex_lock(&g_ar_fastrpcd_ssr_mutex);
        g_ssr_restart_complete_count = 0;
        pthread_mutex_unlock(&g_ar_fastrpcd_ssr_mutex);
    }

    return NULL;
}

static int ar_frpcd_ssr_evt_callback(ssr_ss_id_t ss_id_mask, ssr_event_t event_id, void *ctx)
{
    ar_fastrpcd_log(LOG_NOTICE,
        "SSR callback with ss_id_mask 0x%04x, event_id %d", ss_id_mask, event_id);

    switch(event_id) {
        case SSR_EVENT_RESTART_START:
            // do nothing, fastrpc lib will clean up itself
            break;

        case SSR_EVENT_RESTART_COMPLETE:
            // only wake up the listener registration thread
            // once SSR restart completion for all domains
            pthread_mutex_lock(&g_ar_fastrpcd_ssr_mutex);
            g_ssr_restart_complete_count++;
            if (g_ssr_restart_complete_count == g_ar_active_dsp_count) {
                pthread_cond_signal(&g_ar_fastrpcd_ssr_cond);
            }
            pthread_mutex_unlock(&g_ar_fastrpcd_ssr_mutex);
            break;
        default:
            ar_fastrpcd_log(LOG_ERR,
                "SSR callback called with unknown event_id %04x", event_id);
            break;
    }

    return 0;
}

int main(int argc, char **argv)
{
    void *ssr_handle = NULL;
    uint64_t event_mask = 0;
    uint64_t ss_id_mask = 0;
    uint64_t client_magic = 0;
    pthread_t ar_fastrpc_tid;
    int active_dsp_count = 0;

    pthread_setname_np(pthread_self(), "ar_fastrpcd_main");

    active_dsp_count = ar_fastrpcd_detect_active_dsp_count();
    if (active_dsp_count <= 0) {
        ar_fastrpcd_log(LOG_ERR, "ar_fastrpcd: failed to detect active DSP count");
        return EXIT_FAILURE;
    }
    g_ar_active_dsp_count = (uint32_t)active_dsp_count;
    ss_id_mask = ar_fastrpcd_get_ssr_ss_id_mask();

    if (0 != dsp_fastrpc_init_start()) {
        ar_fastrpcd_log(LOG_ERR, "ar_fastrpcd: dsp_fastrpc_init error");
        return EXIT_FAILURE;
    }

    sd_notify(0, "READY=1");
    ar_fastrpcd_log(LOG_NOTICE,
        "ar_fastrpcd Initialization Completed. Notified as READY");

    if (0 != pthread_create(&ar_fastrpc_tid, NULL, ar_fastprc_ssr_monitor_thread, NULL)) {
        ar_fastrpcd_log(LOG_ERR, "ar_fastrpcd: failed to create ssr_monitor_thread");
        return EXIT_FAILURE;
    }

    event_mask = (ss_id_mask << SS_ID_SHIFT) |
                (SSR_EVENT_RESTART_START | SSR_EVENT_RESTART_COMPLETE);

    if (ssr_register_callback_events(client_magic, ar_frpcd_ssr_evt_callback,
        event_mask, &ssr_handle, "ar-fastrpcd", NULL) != 0)
    {
        ar_fastrpcd_log(LOG_ERR, "ar_fastrpcd SSR registration failed");
        return EXIT_FAILURE;
    }

    ar_fastrpcd_log(LOG_NOTICE,
        "ar_fastrpcd ssr registration done, ss_id_mask = 0x%llx event_mask = 0x%llx",
        ss_id_mask, event_mask);

    // keep the service alive
    pause();

    if (0 != ssr_unregister_callback(ssr_handle))
    {
        ar_fastrpcd_log(LOG_ERR, "ar_fastrpcd SSR de-registration failed");
    }

    ar_fastrpcd_log(LOG_ERR, "ar_fastrpcd: Exiting...");

    return EXIT_SUCCESS;
}
