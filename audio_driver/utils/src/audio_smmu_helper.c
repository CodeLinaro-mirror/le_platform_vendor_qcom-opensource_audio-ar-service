/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#include "audio_smmu_helper.h"
#include <errno.h>
#ifdef AR_SUBPROCESS
#include <stdbool.h>
#endif

#ifdef AR_SUBPROCESS
extern int ar_server_add_to_msg_q(ar_child_process_opcodes_t opcode, uint64_t dmabuf_token,
                                  int *kiumd_fds, int kiumd_counts, int32_t dmabuf_fd);
extern int ar_server_wait_ack(ar_child_process_opcodes_t opcode, uint64_t dmabuf_token);

static uint64_t s_next_dmabuf_token; /* 0 is reserved as "no token" */

static uint64_t ar_smmu_alloc_dmabuf_token(void)
{
    uint64_t token;

    token = __atomic_add_fetch(&s_next_dmabuf_token, 1, __ATOMIC_SEQ_CST);
    /* token == 0 only on UINT64_MAX wrap; at 1M map calls/sec this takes ~584,000 years.
     * Kept to surface it in logs if the impossible somehow happened. */
    if (token == 0) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU, "DMA-BUF token space exhausted");
    }
    return token;
}
#endif

#define EOK 0

static struct audio_smmu_helper* asmmu = NULL;
static struct plat_vfio pvfio[DEVICE_NUM_MAX];

#ifdef AR_SUBPROCESS
static int * audio_smmu_get_kiumd_fds(int* count)
{
    int * kiumd_fds = malloc(DEVICE_NUM_MAX * sizeof(int));
    if (NULL == kiumd_fds)
    {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU, "malloc for kiumd_fds failed");
        return NULL;
    }

    /* Only include valid FDs — skip zero/stdin placeholders.
     * The server rejects the entire array if any entry is <= STDERR_FILENO.
     */
    int valid = 0;
    for (int i = 0; i < DEVICE_NUM_MAX; i++)
    {
        if (pvfio[i].kiumd_fd > STDERR_FILENO)
            kiumd_fds[valid++] = pvfio[i].kiumd_fd;
    }
    *count = valid;

    if (valid == 0) {
        free(kiumd_fds);
        return NULL;
    }
    return kiumd_fds;
 }
 #endif

int audio_smmu_helper_init()
{
    int rc = EOK;
    int i;
#ifdef AR_SUBPROCESS
    int * kiumd_fds = NULL;
    int count = 0;
#endif

    for (i = 0; i < DEVICE_NUM_MAX; i++)
    {
        rc = plat_vfio_device_init(dev_name[i], &pvfio[i]);
        if (rc < 0)
        {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU, "audio smmu vfio init failed for device : %s", dev_name[i]);
            goto exit;
        }
        AUDIO_BASE_LOG(BASE_LOG_DEBUG, MODULE_ASMMU,"audio smmu vfio init is successful for device : %s", dev_name[i]);
    }
#ifdef AR_SUBPROCESS
    /* audio_utils is linked by ar-osal, so it cannot use the ar-osal API here. */
    const char *non_cold_boot_env_val = getenv("AR_NON_COLD_BOOT");
    bool is_non_cold_boot = (non_cold_boot_env_val != NULL &&
                             strcmp(non_cold_boot_env_val, "1") == 0);
    if (is_non_cold_boot) {
        AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_ASMMU,
                       "Non-cold boot detected via AR_NON_COLD_BOOT");
        rc = ar_server_add_to_msg_q(
            OPCODE_DESTROY_CLIENTS, 0, NULL, 0, 0);
        if (rc != 0) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU,
                           "OPCODE_DESTROY_CLIENTS enqueue failed rc=%d", rc);
        } else {
            AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_ASMMU,
                           "OPCODE_DESTROY_CLIENTS enqueued before SEND_KIUMD");
        }
        rc = EOK;
    } else {
        AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_ASMMU,
                       "Cold boot detected; skipping OPCODE_DESTROY_CLIENTS");
    }

    for (int attempt = 0; attempt <= 5; attempt++) {
        kiumd_fds = audio_smmu_get_kiumd_fds(&count);
        if (!kiumd_fds)
            break;

        int add_rc = ar_server_add_to_msg_q(OPCODE_SEND_KIUMD, 0, kiumd_fds, count, 0);
        if (add_rc != 0) {
            /* The queue takes ownership of kiumd_fds only on success. */
            free(kiumd_fds);
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU,
                           "SEND_KIUMD enqueue failed rc=%d", add_rc);
            break;
        }

        rc = ar_server_wait_ack(OPCODE_SEND_KIUMD, 0);

        if (rc == 0) {
            AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_ASMMU,
                           "SEND_KIUMD_ACK received successfully on attempt %d",
                           attempt + 1);
            break;
        }

        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU,
                       "SEND_KIUMD_ACK failed on attempt %d: %d",
                       attempt + 1, rc);
        if ((rc != -EIO && rc != -ETIMEDOUT) || attempt == 5)
            break;
    }
    rc = EOK;
#endif

exit:
    return rc;
}

audio_smmu_helper_t* audio_smmu_helper_create(void)
{
    int rc = EOK;

    asmmu = (audio_smmu_helper_t*) malloc(sizeof(audio_smmu_helper_t));
    if (asmmu == NULL)
    {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU, "malloc for asmmu failed");
        return asmmu;
    }
    memset(asmmu, 0, sizeof(audio_smmu_helper_t));

    /* set sid to 1, for normal audio (adsp) usecases to work fine.
     * For ams usecase, this config will be overridden from csd2 ams with
     * its own smmu helper context
     */
    asmmu->sid = DEFAULT_ADSP_SID;
    asmmu->dsp_type = ADSP;
#ifdef AR_SUBPROCESS
    asmmu->dmabuf_token = 0;
#endif

exit :
    return asmmu;
}

void* audio_smmu_helper_map(audio_smmu_helper_t* h)
{
    void* da;

    if (!h)
        return NULL;

    // Note: the result of this mapping operation should be 32-bits
    da = vfio_dma_buf_map(&pvfio[h->dsp_type], &h->smmu_ctx);
    if (h->smmu_ctx.dma_addr ==  NULL) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU, "dma buffer mapping failed with ret = %d", da);
        da = NULL;
    } else {
        da = (void* )( h->smmu_ctx.dma_addr | ((uint64_t)(h->sid) << 32));
        AUDIO_BASE_LOG(BASE_LOG_DEBUG, MODULE_ASMMU, "Mapped heap fd %u to smmu ctx with DA %p", h->smmu_ctx.dmabuf_fd, da);
#ifdef AR_SUBPROCESS
        h->dmabuf_token = ar_smmu_alloc_dmabuf_token();
        if (h->dmabuf_token == 0) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU, "No DMA-BUF token available for fd %u", h->smmu_ctx.dmabuf_fd);
        } else {
            ar_server_add_to_msg_q(
                OPCODE_SEND_DMABUF, h->dmabuf_token, NULL, 0, h->smmu_ctx.dmabuf_fd);
            AUDIO_BASE_LOG(BASE_LOG_DEBUG, MODULE_ASMMU, "SEND_DMABUF enqueued dmabuf_token %llu fd %u",
                           (unsigned long long)h->dmabuf_token, h->smmu_ctx.dmabuf_fd);
        }
#endif
    }

    return da;
}

int audio_smmu_helper_unmap(audio_smmu_helper_t* h)
{
    int rc = EOK;

    if (!h)
        return -1;

#ifdef AR_SUBPROCESS
    if (h->dmabuf_token != 0) {
        uint64_t dmabuf_token = h->dmabuf_token;
        ar_server_add_to_msg_q(
            OPCODE_FREE_DMABUF, dmabuf_token, NULL, 0, 0);
        /* A child timeout must not prevent the VFIO unmap from proceeding. */
        int ack_rc = ar_server_wait_ack(OPCODE_FREE_DMABUF, dmabuf_token);
        if (ack_rc != 0) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU,
                           "FREE_DMABUF_ACK not received for dmabuf_token %llu, proceeding anyway",
                           (unsigned long long)dmabuf_token);
        }
        h->dmabuf_token = 0;
    }
#endif

    rc = vfio_dma_buf_unmap(&pvfio[h->dsp_type], &h->smmu_ctx);
    if (rc)
       AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU, "Unmapped heap fd %u to smmu ctx failed with rc = %d",
                                                     h->smmu_ctx.dmabuf_fd, rc);

    return rc;
}

void audio_smmu_helper_destroy(audio_smmu_helper_t* h)
{
    if (!h)
        return;

    free(h);
    h = NULL;
}

int audio_smmu_helper_deinit()
{
    int rc = EOK;
    int i;

    for (i = 0; i < DEVICE_NUM_MAX; i++)
    {
        rc = plat_vfio_device_deinit(&pvfio[i]);
        if (rc < 0)
        {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_ASMMU,"audio smmu vfio deinit failed for device : %s", dev_name[i]);
            goto exit;
        }
        AUDIO_BASE_LOG(BASE_LOG_DEBUG, MODULE_ASMMU,"audio smmu vfio deinit is successful for device : %s", dev_name[i]);
    }

exit:
    return rc;
}

