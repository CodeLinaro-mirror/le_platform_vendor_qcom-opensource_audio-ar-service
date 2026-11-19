/*=========================================================================

  @file ar_qlf_diag.c

  @brief AR 2.0 QLF (Qualcomm Logging Framework) diagnostic wrapper.

  Implements QLF client initialization, postmortem triggering, the QLF
  command-thread callback, and the ring-buffer dump utility for the
  AR 2.0 audio service.

  All code is conditionally compiled under ENABLE_QLF.

==========================================================================*/

/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifdef ENABLE_QLF

#include "audio_log_util.h"
#include <syslog.h>
#include "ar_qlf_diag.h"
#include "qlf_client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <stdatomic.h>
#include <syslog.h>
#include <unistd.h>
#include <pthread.h>
#include <fcntl.h>
#include <dirent.h>
#include <sched.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/syscall.h>

#include "qlf_client.h"
#include "ar_qlf_diag.h"
#include "audio_log_util.h"

/* =========================================================================
 * Internal constants
 * ========================================================================= */

/** QLF client mode: 0 = userspace daemon. */
#define AR_QLF_CLIENT_MODE          (0)

/** Initial verbosity level passed to QLF_Init.
 *  Can be overridden at build time via CMake:
 *    cmake -DENABLE_QLF=1 -DAR_QLF_VERBOSITY_LEVEL_OVERRIDE=LOG_ERR .
 */
#ifdef AR_QLF_VERBOSITY_LEVEL_OVERRIDE
#define AR_QLF_VERBOSITY_LEVEL  AR_QLF_VERBOSITY_LEVEL_OVERRIDE
#else
#define AR_QLF_VERBOSITY_LEVEL  LOG_DEBUG
#endif /* AR_QLF_VERBOSITY_LEVEL_OVERRIDE */

/** Enable ring buffer at initialization (1 = enabled). */
#define AR_QLF_RINGBUFFER_ENABLE    (1)

/**
 * Reply status value meaning "callback completed without error".
 * Populated in send_reply->reply_status on every return path.
 */
#define AR_QLF_REPLY_STATUS_OK      (0)

/**
 * Reply status value meaning "callback encountered an error".
 * Populated in send_reply->reply_status on error return paths.
 */
#define AR_QLF_REPLY_STATUS_ERR     (1)

/** Output filename for the ARM performance/diagnostic snapshot. */
#define AR_QLF_ARM_DUMP_FILE            "/ar_qlf_arm_perf.txt"

/**
 * Maximum path storage for a QLF log directory plus the ARM dump filename.
 * QLF_CLIENT_MAX_LOGDIR_PATH_LENGTH includes the log-directory terminator.
 */
#define AR_QLF_ARM_DUMP_PATH_LENGTH \
    (QLF_CLIENT_MAX_LOGDIR_PATH_LENGTH + sizeof(AR_QLF_ARM_DUMP_FILE))

/** Max length for a short filename or thread-name buffer. */
#define AR_QLF_ARM_MAX_FILE_NAME_LEN    32

/** Max length for a procfs path (e.g. /proc/<pid>/task/<tid>/comm). */
#define AR_QLF_ARM_MAX_PATH_NAME_LEN    64

/** Serializes concurrent postmortem calls against the ARM dump file. */
static pthread_mutex_t ar_qlf_arm_dump_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * Published only after QLF_Init() succeeds and /var/log is available for
 * postmortem output.  AGM uses ar_qlf_is_ready() before entering QLF.
 */
static atomic_bool ar_qlf_ready = ATOMIC_VAR_INIT(false);

bool ar_qlf_is_ready(void)
{
    return atomic_load(&ar_qlf_ready);
}

void ar_qlf_set_ready(bool ready)
{
    atomic_store(&ar_qlf_ready, ready);
}

/* =========================================================================
 * Forward declarations for internal (static) functions
 * ========================================================================= */

static QLF_ErrorCode ar_qlf_event_callback(QLFClient_Resp_t *recv_resp,
                                            QLFClient_Reply_t *send_reply);

static int32_t ar_qlf_handle_postmortem(const QLFClient_Resp_t *recv_resp,
                                        QLFClient_Reply_t *send_reply);

static int32_t ar_qlf_monit_arm(const char *event_name, const char *dump_dir_path);
static int32_t ar_qlf_arm_snapshot(const char *dump_dir_path);

/* =========================================================================
 * QLF startup worker
 * ========================================================================= */

/* Parent directory must be accessible before the first postmortem trigger. */
#define AR_QLF_CLIENT_PARENT_DIR    "/var/log"
/* Retry configuration: 50 × 300 ms = 15 s. */
#define AR_QLF_DIR_RETRIES          50
#define AR_QLF_RETRY_WAIT_US        300000

static void *ar_qlf_init_thread(void *args)
{
    int rc = 0;
    int stat_rc = -1;
    uint32_t retry = 0;
    struct stat st = {0};

    (void)args;

    rc = ar_qlf_init();
    if (0 != rc) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_init_thread: ar_qlf_init failed rc=%d, QLF disabled", rc);
        goto exit;
    }

    /* Wait for /var/log to be accessible before the first postmortem dump. */
    while ((stat_rc = stat(AR_QLF_CLIENT_PARENT_DIR, &st)) == -1
           && retry < AR_QLF_DIR_RETRIES) {
        usleep(AR_QLF_RETRY_WAIT_US);
        retry++;
    }

    if (stat_rc == -1) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_init_thread: %s not accessible after %u retries (%s)",
            AR_QLF_CLIENT_PARENT_DIR, retry, strerror(errno));
        goto exit;
    }

    if (retry > 0) {
        AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
            "ar_qlf_init_thread: %s accessible after %u retries",
            AR_QLF_CLIENT_PARENT_DIR, retry);
    }

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
        "ar_qlf_init_thread: boot-up health-check, /var/log ready after %u retries",
        retry);

    ar_qlf_set_ready(true);

    rc = ar_qlf_trigger_postmortem(AR_AUDIO_SERVICE_BOOT_UP_EVENT);
    if (0 != rc) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_init_thread: ar_qlf_trigger_postmortem(AR_AUDIO_SERVICE_BOOT_UP_EVENT) failed rc=%d", rc);
    }

exit:
    return (void *)(intptr_t)rc;
}

void ar_qlf_startup(void)
{
    pthread_attr_t attr;
    pthread_t qlf_tid;
    int rc = 0;

    rc = pthread_attr_init(&attr);
    if (0 != rc) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_startup: pthread_attr_init failed rc=%d", rc);
        return;
    }

    rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (0 == rc) {
        rc = pthread_create(&qlf_tid, &attr, ar_qlf_init_thread, NULL);
    }
    if (0 != rc) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_startup: failed to create QLF init thread rc=%d", rc);
    }

    pthread_attr_destroy(&attr);
}

/* =========================================================================
 * ar_qlf_init
 * ========================================================================= */

int32_t ar_qlf_init(void)
{
    QLFConfig_t config_handle;
    QLF_ErrorCode qlf_rc = QLF_EOK;
    int32_t rc = 0;

    memset(&config_handle, 0, sizeof(config_handle));

    config_handle.cli_name                 = AR_QLF_CLIENT_NAME;
    config_handle.cli_mode                 = (QLF_Client_Mode)AR_QLF_CLIENT_MODE;
    config_handle.proposed_verbosity_level = AR_QLF_VERBOSITY_LEVEL;
    config_handle.control_ringbuffer       = (QLF_Control_RingBuffer)AR_QLF_RINGBUFFER_ENABLE;
    config_handle.resp_cb                  = ar_qlf_event_callback;

    /*
     * NOTE: QLF_Init() internally registers signal(SIGALRM, QLF_Signal_Handler)
     * as a callback-timeout watchdog.
     */
    qlf_rc = QLF_Init(&config_handle);
    if (QLF_EOK != qlf_rc) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_init: QLF_Init failed rc=%d (%s)",
            qlf_rc, QLF_GetErrorMessage(qlf_rc));
        rc = -EINVAL;
        goto exit;
    }

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
        "ar_qlf_init: QLF_Init success, client=\"%s\"", AR_QLF_CLIENT_NAME);

exit:
    return rc;
}

/* =========================================================================
 * ar_qlf_trigger_postmortem
 * ========================================================================= */

int32_t ar_qlf_trigger_postmortem(const char *event_name)
{
    QLF_Trigger_Postmortem_Event_t postmortem_evt;
    QLF_ErrorCode qlf_rc = QLF_EOK;
    int32_t rc = 0;

    if (NULL == event_name) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_trigger_postmortem: event_name is NULL");
        rc = -EINVAL;
        goto exit;
    }

    if (!ar_qlf_is_ready()) {
        AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
            "ar_qlf_trigger_postmortem: QLF diagnostics are not ready, "
            "skipping event \"%s\"", event_name);
        rc = -EAGAIN;
        goto exit;
    }

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
        "ar_qlf_trigger_postmortem: triggering event \"%s\"", event_name);

    postmortem_evt.event_name = event_name;

    qlf_rc = QLF_TriggerPostMortem(&postmortem_evt);
    if (QLF_EOK != qlf_rc) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_trigger_postmortem: QLF_TriggerPostMortem failed "
            "event=\"%s\" rc=%d (%s)",
            event_name, qlf_rc, QLF_GetErrorMessage(qlf_rc));
        rc = -EIO;
        goto exit;
    }

exit:
    return rc;
}

/* =========================================================================
 * ar_qlf_event_callback  (static — invoked by QLF command thread)
 * ========================================================================= */

/**
 * @brief QLF command-thread callback for the AR 2.0 audio service.
 *
 * Invoked by the QLF client library's internal command thread when a command
 * arrives from the QLF driver.  The command that must be handled is:
 *
 *   DCMD_QLF_CMD_TRIGGER_POSTMORTEM — QLF requests a postmortem dump.
 *     recv_resp->resp_info.trigger_postmortem.event_name  : event that fired.
 *     recv_resp->resp_info.trigger_postmortem.log_dir     : directory in which
 *       to write SW driver-specific log files.  The QLF client library writes
 *       ringbuffer.txt there automatically; this callback writes the ARM
 *       snapshot (ar_qlf_arm_perf.txt).
 *
 * @param[in]  recv_resp   Response from the QLF client command thread.
 * @param[out] send_reply  Reply structure populated by this callback.
 * @return QLF_EOK on success, appropriate QLF_ErrorCode on failure.
 */
static QLF_ErrorCode ar_qlf_event_callback(QLFClient_Resp_t *recv_resp,
                                            QLFClient_Reply_t *send_reply)
{
    QLF_ErrorCode ret = QLF_EOK;

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
        "ar_qlf_event_callback: entered");

    /* Always set a safe default in send_reply before any dispatch so that
     * early-return error paths cannot leave reply_status uninitialized.
     */
    if (NULL != send_reply) {
        send_reply->reply_info.callback_reply.future_use = 0;
        send_reply->reply_status = AR_QLF_REPLY_STATUS_ERR;
    }

    if (NULL == recv_resp) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_event_callback: recv_resp is NULL");
        ret = QLF_ERROR_NULL_POINTER;
        goto exit;
    }

    if (IS_UNKNOWN_CMD(recv_resp->resp_type)) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_event_callback: unknown resp_type=%d",
            (int)recv_resp->resp_type);
        ret = QLF_ERROR_UNKNOWN_CMD_TYPE;
        goto exit;
    }

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
        "ar_qlf_event_callback: resp_type=%d", (int)recv_resp->resp_type);

    switch (recv_resp->resp_type) {
        case DCMD_QLF_CMD_TRIGGER_POSTMORTEM:
            AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                "ar_qlf_event_callback: DCMD_QLF_CMD_TRIGGER_POSTMORTEM");
            ret = (QLF_ErrorCode)ar_qlf_handle_postmortem(recv_resp, send_reply);
            break;

        default:
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                "ar_qlf_event_callback: unhandled resp_type=%d",
                (int)recv_resp->resp_type);
            ret = QLF_ERROR_UNKNOWN_CMD_TYPE;
            break;
    }

    /*
     * Normalize any non-QLF (errno-style negative) return from the handlers.
     * The QLF command thread expects a QLF_ErrorCode.  Any non-zero value that
     * is not a valid QLF_ErrorCode enum is mapped to QLF_ERROR_UNKNOWN
     */
    if ((QLF_EOK != ret) && (ret < QLF_ERROR_UNKNOWN_CMD_TYPE)) {
        ret = QLF_ERROR_UNKNOWN;
    }

exit:
    return ret;
}

/* =========================================================================
 * ar_qlf_handle_postmortem  (static)
 * ========================================================================= */

/**
 * @brief Handle a DCMD_QLF_CMD_TRIGGER_POSTMORTEM command.
 *
 * Filters on event_name: only known AR 2.0 events trigger the dump.
 * Unknown events are logged as an error and return AR_QLF_INVALID_EVENT
 *
 * Known events:
 *   AR_AUDIO_SERVICE_BOOT_UP_EVENT — service startup health-check
 *   AR_CONTROLLER_DX_EVENT         — controller-side diagnostic crossover
 *
 * @param[in]  recv_resp   QLF response containing event_name and log_dir.
 * @param[out] send_reply  reply_status set to OK on success, ERR on failure.
 * @return 0 on success, negative error code if the dump failed.
 */
static int32_t ar_qlf_handle_postmortem(const QLFClient_Resp_t *recv_resp,
                                        QLFClient_Reply_t *send_reply)
{
    const char *log_dir    = NULL;
    const char *event_name = NULL;
    int32_t rc = 0;

    if (NULL == recv_resp || NULL == send_reply) {
        rc = -EINVAL;
        goto exit;
    }

    event_name = recv_resp->resp_info.trigger_postmortem.event_name;
    log_dir    = recv_resp->resp_info.trigger_postmortem.log_dir;

    if (NULL == event_name || NULL == log_dir) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_handle_postmortem: NULL event_name or log_dir");
        rc = -EINVAL;
        goto exit;
    }

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
        "ar_qlf_handle_postmortem: event=\"%s\" log_dir=\"%s\"",
        event_name, log_dir);

    if (strcmp(event_name, AR_AUDIO_SERVICE_BOOT_UP_EVENT) == 0 ||
        strcmp(event_name, AR_CONTROLLER_DX_EVENT) == 0) {

        /* ARM snapshot — PID/TID/sched/rusage/threads/memory breakdown.
         * AR 2.0 implements only the ARM path; DSP shmem is not implemented yet.
         */
        int32_t arm_rc = ar_qlf_monit_arm(event_name, log_dir);
        if (0 != arm_rc) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                "ar_qlf_handle_postmortem: ar_qlf_monit_arm failed rc=%d",
                arm_rc);
            if (0 == rc)
                rc = arm_rc;
        }

        AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
            "ar_qlf_handle_postmortem: PostMortem procedure completed");
    } else {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_handle_postmortem: unknown event \"%s\"", event_name);
        rc = -EINVAL;
    }

exit:
    if (NULL != send_reply) {
        send_reply->reply_status =
            (0 == rc) ? AR_QLF_REPLY_STATUS_OK : AR_QLF_REPLY_STATUS_ERR;
    }
    return rc;
}

/* =========================================================================
 * ARM snapshot helpers
 * Only the ARM path is implemented for AR 2.0
 * ========================================================================= */

/**
 * @brief Return the Linux kernel TID of the calling thread.
 */
static long ar_qlf_get_tid(void)
{
    return (long)syscall(SYS_gettid);
}

/**
 * @brief Map a POSIX scheduling policy integer to a human-readable string.
 *
 */
static const char *ar_qlf_get_policy_name(int policy)
{
    switch (policy) {
        case SCHED_FIFO:  return "SCHED FIFO";
        case SCHED_RR:    return "SCHED Round Robin";
        case SCHED_OTHER: return "SCHED Other";
        default:          return "Unknown";
    }
}

/**
 * @brief Read the process name from /proc/self/comm into proc_name.
 *
 */
static void ar_qlf_get_proc_name(char *proc_name, size_t len)
{
    int fd = open("/proc/self/comm", O_RDONLY);
    if (fd == -1) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_get_proc_name: open /proc/self/comm failed errno=%d", errno);
        (void)strlcpy(proc_name, "UnknownProcess", len);
        return;
    }
    ssize_t n = read(fd, proc_name, len - 1U);
    (void)close(fd);
    if (n <= 0) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_get_proc_name: read failed errno=%d", errno);
        (void)strlcpy(proc_name, "UnknownProcess", len);
        return;
    }
    proc_name[n] = '\0';
    /* Strip trailing CR/LF that /proc/self/comm includes. */
    proc_name[strcspn(proc_name, "\r\n")] = '\0';
}

/**
 * @brief Dump memory stats.
 *
 *
 * @param pid   Process ID whose stat to read.
 * @param file  Open FILE* to write into (append mode expected by caller).
 * @return 0 on success, negative errno-style code on failure.
 */
static int32_t ar_qlf_dump_memory_breakdown(pid_t pid, FILE *file)
{
    char proc_path[AR_QLF_ARM_MAX_PATH_NAME_LEN];
    FILE *proc_file = NULL;
    size_t page_size_kb = 0;
    unsigned long total_vm = 0, rss = 0, shared = 0;
    unsigned long text = 0, lib = 0, data = 0, dirty = 0;
    int32_t rc = 0;

    if (NULL == file) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_dump_memory_breakdown: NULL file");
        return -EINVAL;
    }

    (void)snprintf(proc_path, sizeof(proc_path), "/proc/%d/statm", pid);

    proc_file = fopen(proc_path, "r");
    if (NULL == proc_file) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_dump_memory_breakdown: fopen %s failed errno=%d",
            proc_path, errno);
        return -errno;
    }

    page_size_kb = (size_t)getpagesize() / 1024U;

    if (fscanf(proc_file, "%lu %lu %lu %lu %lu %lu %lu",
               &total_vm, &rss, &shared, &text, &lib, &data, &dirty) != 7) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_dump_memory_breakdown: failed to parse %s", proc_path);
        rc = -EIO;
        goto exit;
    }

    (void)fprintf(file, "  Memory Breakdown (in KB):\n");
    (void)fprintf(file,
        "    Total VM: %lu, RSS: %lu, Shared: %lu\n",
        total_vm * page_size_kb, rss * page_size_kb, shared * page_size_kb);
    (void)fprintf(file,
        "    Text (Code): %lu, Lib: %lu, Data+Stack: %lu, Dirty Pages: %lu\n",
        text * page_size_kb, lib * page_size_kb,
        data * page_size_kb, dirty * page_size_kb);

exit:
    (void)fclose(proc_file);
    return rc;
}

/**
 * @brief Enumerate threads info
 * @param pid   Process whose task directory to scan.
 * @param file  Open FILE* to write into.
 * @return 0 on success, negative errno-style code if any thread failed.
 */
static int32_t ar_qlf_dump_threads(pid_t pid, FILE *file)
{
    char proc_task_path[AR_QLF_ARM_MAX_PATH_NAME_LEN];
    DIR *proc_dir = NULL;
    struct dirent *entry = NULL;
    int32_t rc = 0;

    if (NULL == file) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_dump_threads: NULL file");
        return -EINVAL;
    }

    (void)snprintf(proc_task_path, sizeof(proc_task_path),
                   "/proc/%d/task", pid);

    proc_dir = opendir(proc_task_path);
    if (NULL == proc_dir) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_dump_threads: opendir %s failed errno=%d",
            proc_task_path, errno);
        return -errno;
    }

    (void)fprintf(file,
        "Associated Threads for ar_audio_service PID %d:\n", pid);

    while ((entry = readdir(proc_dir)) != NULL) {
        if ('.' == entry->d_name[0])
            continue;

        pid_t tid = (pid_t)atoi(entry->d_name);
        char comm_path[AR_QLF_ARM_MAX_PATH_NAME_LEN] = {0};
        char thread_name[AR_QLF_ARM_MAX_FILE_NAME_LEN] = {0};
        FILE *comm_file = NULL;
        int policy = 0;
        struct sched_param param = {0};
        int nice_val = -100;

        int ret = snprintf(comm_path, sizeof(comm_path),
                           "%s/%s/comm", proc_task_path, entry->d_name);
        if (ret < 0 || (size_t)ret >= sizeof(comm_path)) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                "ar_qlf_dump_threads: comm_path truncated for TID %s",
                entry->d_name);
            rc = -ENAMETOOLONG;
            continue;
        }

        comm_file = fopen(comm_path, "r");
        if (NULL == comm_file) {
            if (ENOENT == errno) {
                /* Thread exited between readdir() and fopen() on its comm
                 * file; a benign race under /proc, not a real failure. */
                AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
                    "ar_qlf_dump_threads: TID %s exited before comm could be "
                    "read, skipping", entry->d_name);
            } else {
                AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                    "ar_qlf_dump_threads: fopen %s failed errno=%d",
                    comm_path, errno);
                rc = -errno;
            }
            continue;
        }

        if (NULL == fgets(thread_name, sizeof(thread_name), comm_file)) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                "ar_qlf_dump_threads: fgets comm failed errno=%d", errno);
            (void)fclose(comm_file);
            rc = -EIO;
            continue;
        }
        (void)fclose(comm_file);

        thread_name[strcspn(thread_name, "\r\n")] = '\0';

        /* Scheduling policy */
        policy = sched_getscheduler(tid);
        if (-1 == policy) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                "ar_qlf_dump_threads: sched_getscheduler TID=%d failed errno=%d",
                tid, errno);
        }

        if (-1 == sched_getparam(tid, &param)) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                "ar_qlf_dump_threads: sched_getparam TID=%d failed errno=%d",
                tid, errno);
            param.sched_priority = -1;
        }

        /* Nice value — reset errno first so we can distinguish "not found"
         * from "nice == -1" which is a valid return.
         */
        errno = 0;
        nice_val = getpriority(PRIO_PROCESS, (id_t)tid);
        if (0 != errno) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                "ar_qlf_dump_threads: getpriority TID=%d failed errno=%d",
                tid, errno);
            nice_val = -100;
        }

        (void)fprintf(file,
            "  TID: %s, Name: %s\n", entry->d_name, thread_name);
        (void)fprintf(file,
            "    Policy: %s (%d), Priority: %d\n",
            ar_qlf_get_policy_name(policy), policy, param.sched_priority);
        (void)fprintf(file,
            "    Nice Value: %d\n", nice_val);
    }

    (void)closedir(proc_dir);
    return rc;
}

/**
 * @brief Capture a full ARM process/thread performance snapshot to a file.

 * @param dump_dir_path  Directory path (from QLF) where to write the file.
 * @return 0 on success, negative errno-style code on failure.
 */
static int32_t ar_qlf_arm_snapshot(const char *dump_dir_path)
{
    char arm_dump_path[AR_QLF_ARM_DUMP_PATH_LENGTH] = {0};
    char proc_name[AR_QLF_ARM_MAX_FILE_NAME_LEN] = {0};
    char timestamp[AR_QLF_ARM_MAX_FILE_NAME_LEN] = {0};
    FILE *file = NULL;
    struct stat st = {0};
    struct rusage ru = {0};
    struct sched_param param = {0};
    pid_t pid = 0, ppid = 0;
    uid_t uid = 0;
    long tid = 0;
    time_t now = 0;
    int policy = 0;
    const char *policy_name = NULL;
    int32_t rc = 0;

    if (NULL == dump_dir_path || -1 == stat(dump_dir_path, &st)) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_arm_snapshot: invalid dump_dir_path");
        return -EINVAL;
    }

    now = time(NULL);
    now = (now == (time_t)-1) ? (time_t)0 : now;
    (void)strftime(timestamp, sizeof(timestamp),
                   "%Y-%m-%d %H:%M:%S", localtime(&now));

    pid  = getpid();
    tid  = ar_qlf_get_tid();
    ppid = getppid();
    uid  = getuid();

    ar_qlf_get_proc_name(proc_name, sizeof(proc_name));

    /* Build output path: <dump_dir>/ar_qlf_arm_perf.txt */
    int snp = snprintf(arm_dump_path, sizeof(arm_dump_path),
                       "%s%s", dump_dir_path, AR_QLF_ARM_DUMP_FILE);
    if (snp < 0 || (size_t)snp >= sizeof(arm_dump_path)) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_arm_snapshot: arm_dump_path truncated");
        return -ENAMETOOLONG;
    }

    /* Scheduling info for the current (postmortem callback) thread */
    errno = 0;
    policy = sched_getscheduler(0);
    if (-1 == policy) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_arm_snapshot: sched_getscheduler failed errno=%d", errno);
    }

    if (-1 == sched_getparam(0, &param)) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_arm_snapshot: sched_getparam failed errno=%d", errno);
        param.sched_priority = -1;
    }

    policy_name = ar_qlf_get_policy_name(policy);

    /* Resource usage: CPU time + memory + I/O across all threads */
    if (-1 == getrusage(RUSAGE_SELF, &ru)) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_arm_snapshot: getrusage failed errno=%d", errno);
    }

    (void)pthread_mutex_lock(&ar_qlf_arm_dump_mutex);

    /* Append mode — multiple postmortem events accumulate in one file. */
    file = fopen(arm_dump_path, "a");
    if (NULL == file) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_arm_snapshot: fopen \"%s\" failed errno=%d",
            arm_dump_path, errno);
        (void)pthread_mutex_unlock(&ar_qlf_arm_dump_mutex);
        return -errno;
    }

    (void)fprintf(file, " Event captured at [%s]\n", timestamp);
    (void)fprintf(file,
        "  PID: %d, PPID: %d, Current TID: %ld, UID: %d, Process Name: %s\n",
        pid, ppid, tid, (int)uid, proc_name);
    (void)fprintf(file,
        "  Scheduling Policy (Current Thread): %s (%d), Priority: %d\n",
        policy_name, policy, param.sched_priority);
    (void)fprintf(file,
        "  CPU User: %ld.%06ld s, System: %ld.%06ld s, Max RSS: %ld KB\n",
        ru.ru_utime.tv_sec, ru.ru_utime.tv_usec,
        ru.ru_stime.tv_sec, ru.ru_stime.tv_usec,
        ru.ru_maxrss);
    (void)fprintf(file,
        "  Minor Page Faults: %ld, Major Page Faults: %ld,"
        " Input Blocks: %ld, Output Blocks: %ld\n",
        ru.ru_minflt, ru.ru_majflt, ru.ru_inblock, ru.ru_oublock);

    /* Per-thread dump */
    int32_t thr_rc = ar_qlf_dump_threads(pid, file);
    if (0 != thr_rc) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_arm_snapshot: ar_qlf_dump_threads failed rc=%d", thr_rc);
        rc = thr_rc;
    }

    /* Memory breakdown */
    int32_t mem_rc = ar_qlf_dump_memory_breakdown(pid, file);
    if (0 != mem_rc) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_arm_snapshot: ar_qlf_dump_memory_breakdown failed rc=%d",
            mem_rc);
        rc = mem_rc;
    }

    (void)fprintf(file, "\n");
    (void)fclose(file);

    (void)pthread_mutex_unlock(&ar_qlf_arm_dump_mutex);

    AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE,
        "ar_qlf_arm_snapshot: wrote \"%s\"", arm_dump_path);

    return rc;
}

/**
 * @brief Entry point for the ARM diagnostic path.
 *
 * @param event_name     Event name string from QLF.
 * @param dump_dir_path  Directory path for output files.
 * @return 0 on success, negative error code on failure.
 */
static int32_t ar_qlf_monit_arm(const char *event_name,
                                 const char *dump_dir_path)
{
    int32_t rc = 0;

    if (NULL == event_name || NULL == dump_dir_path) {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_monit_arm: invalid args");
        return -EINVAL;
    }

    if (strcmp(event_name, AR_AUDIO_SERVICE_BOOT_UP_EVENT) == 0 ||
        strcmp(event_name, AR_CONTROLLER_DX_EVENT) == 0) {

        rc = ar_qlf_arm_snapshot(dump_dir_path);
        if (0 != rc) {
            AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
                "ar_qlf_monit_arm: ar_qlf_arm_snapshot failed rc=%d", rc);
        }
    } else {
        AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE,
            "ar_qlf_monit_arm: unknown event \"%s\"", event_name);
        rc = -EINVAL;
    }

    return rc;
}

#endif /* ENABLE_QLF */
