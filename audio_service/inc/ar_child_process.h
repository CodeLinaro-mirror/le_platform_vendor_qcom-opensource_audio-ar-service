/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

/**
 * @file ar_child_process.h
 * @brief Interfaces and data structures for AR child process IPC and management.
 *
 * This header defines the types, constants, and APIs used to coordinate
 * communication between the AR audio service and its child processes
 * (Guardian and SubProcess). It includes:
 *   - Socket and timing configuration for the child IPC mechanism.
 *   - Structures describing child roles, client and pair state, KIUMD
 *     FD tracking, and the unified IPC message format.
 *   - The main child process entry point @ref ar_child_process().
 *   - Helper utilities such as non-blocking FD configuration and debug
 *     logging of open file descriptors.
 *
 * The corresponding implementation handles:
 *   - Accepting and tracking client connections.
 *   - Pairing Guardian/SubProcess instances.
 *   - Sending and receiving control messages and file descriptors.
 *   - Managing message queues and client lifecycle.
 */

#ifndef __AR_CHILD_PROCESS_H
#define __AR_CHILD_PROCESS_H
#ifndef __QNX__
#define _GNU_SOURCE
#endif

/* Portable across Linux and QNX. */
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <sys/types.h>
#include <semaphore.h>
#include <time.h>

#ifndef __QNX__
/* Linux-only IPC/process primitives: AF_UNIX socket, SCM_RIGHTS, fork/wait,
 * pidfd (via syscall), eventfd, and the /proc/self/fd debug helper. */
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <dirent.h>            // /proc/self/fd debug helper (allfd)
#endif /* __QNX__ */

#include "audio_log_util.h"
#include "ar_util_list.h"
#include "audio_smmu_helper.h"

#ifdef __cplusplus
extern "C" {
#endif

#define node_to_item(node, container, member) \
    (container *) (((char *)(node)) - offsetof(container, member))

/* -------------------------------------------------------------------------
 * IPC configuration constants
 * ------------------------------------------------------------------------- */
#define SOCKET_NAME                      "ar_child_process_ipc"      // Path of abstract socket.
#define MSG_SIZE                         256
#define MAX_CLIENTS                      4                            // Max clients can be accepted by server.
#define RESERVE_FDS                      1                            // Reserve index 0 for server fd
#define MAX_POLLFDS                      (MAX_CLIENTS + RESERVE_FDS)  // Total fds we perform polling.
#define MAX_PAIRS                        (MAX_CLIENTS >> 1)           // Max pairs = Max client / 2.
#define MAX_RECEIVED_FDS                 (8)                          // Max number of fds to receive from client
#define MAX_RETRYS                       5                            // Max retries
#define CLIENT_RECONNECT_WAIT_TIME       (20 * 1000)                  // Wait time before next connection to service.
#define SERVICE_TERMINATE_WAIT_TIME      (20 * 1000)                  // Wait time to check Service termination
#define MAX_CLIENT_CONNECT_WAIT_TIME_NS  (20 * 1000 * 1000)           // Wait time to reach MAX_CLIENT connection in nano second. 20ms

#define LOG_MSGE(role, msg, ... ) AUDIO_BASE_LOG(BASE_LOG_ERROR, MODULE_AUDIO_SERVICE, "[%s] PID=%d PPID=%d: " msg, role, getpid(), getppid(), ##__VA_ARGS__);
#define LOG_MSGI(role, msg, ... ) AUDIO_BASE_LOG(BASE_LOG_INFO, MODULE_AUDIO_SERVICE, "[%s] PID=%d PPID=%d: " msg, role, getpid(), getppid(), ##__VA_ARGS__);
#define LOG_MSGD(role, msg, ... ) AUDIO_BASE_LOG(BASE_LOG_DEBUG, MODULE_AUDIO_SERVICE, "[%s] PID=%d PPID=%d: " msg, role, getpid(), getppid(), ##__VA_ARGS__);

/**
 * @brief Monitor information for a peer child process.
 *
 * Used by the monitor thread to wait for a target process to exit and
 * signal this event via an eventfd.
 */
typedef struct ar_child_monitor_process{
    int32_t efd;          /**< Eventfd used to signal peer termination. */
    const char * role;    /**< String identifying the role for logging. */
    pid_t target_pid;     /**< PID of the peer process being monitored. */
} ar_child_monitor_process_t;

/**
 * @brief Child process role enumeration.
 *
 * Indicates whether a client process is acting as the Guardian or the
 * SubProcess. CHILD_PROCESS_COUNT is used as a size/count marker.
 */
typedef enum ar_child_type{
    GUARDIAN   = 0,  /**< Guardian process. */
    SUBPROCESS,      /**< SubProcess. */
    CHILD_PROCESS_COUNT, /**< Number of child roles. */
} ar_child_type_t;

/**
 * @brief IPC message type discriminator.
 *
 * The first field of every message sent over the child IPC socket.
 * The server reads exactly sizeof(ipc_msg_type_t) first, inspects the type,
 * then reads the remainder of the message into the correct struct.
 */
typedef enum ipc_msg_type {
    IPC_MSG_REGISTRATION = 0,  /**< ar_child_t: child registration on connect. */
    IPC_MSG_ACK,               /**< msg_t: ACK from client back to server. */
} ipc_msg_type_t;

/**
 * @brief Minimal information sent by a child on connection.
 *
 * Contains the child role and the pair ID used to associate a
 * SubProcess/Guardian pair.
 */
typedef struct ar_child{
    ipc_msg_type_t   type;   /**< Message type discriminator; always IPC_MSG_REGISTRATION. */
    ar_child_type_t  role;   /**< Role of this child process. */
    int64_t          pair_id;/**< Pair identifier for grouping processes. */
} ar_child_t;

/**
 * @brief Destroy information for identifying an old pair to be destroyed.
 *
 * Stores the pair_id and index of the pair considered the "oldest"
 * when sending a DESTROY_CLIENTS opcode.
 */
typedef struct ar_destroy{
    int64_t    pair_id;  /**< Pair ID of the oldest pair. */
    char       idx;      /**< Index into pairs[] for the oldest pair. */
} ar_destroy_t;

// Forward declare
typedef struct ar_pair_info ar_pair_info_t;

/**
 * @brief Per-client state tracked by the service.
 *
 * Holds the registration info, socket FD, PID, and a pointer to the
 * associated pair record.
 */
typedef struct ar_client_info{
    ar_child_t      client; /**< Child registration info (role/pair_id). */
    int32_t          fd;     /**< Socket file descriptor for the client. */
    pid_t            pid;    /**< PID of the client process. */
    ar_pair_info_t  *pair;   /**< Pointer to associated ar_pair_info_t. */
} ar_client_info_t;

/**
 * @brief Pair information for a Guardian/SubProcess pair.
 *
 * Tracks the pair ID and the PIDs/FIDs of both roles. The indices in
 * child_pids/child_fds correspond to ar_child_type_t values:
 *   - index 0: GUARDIAN
 *   - index 1: SUBPROCESS
 */
typedef struct ar_pair_info{
    int64_t     pair_id;                             /**< Pair identifier. */
    pid_t       child_pids[CHILD_PROCESS_COUNT];     /**< Child PIDs by role. */
    int32_t     child_fds[CHILD_PROCESS_COUNT];      /**< Child socket FDs by role. */
    /* Cannot add pointer to ar_client_info_t since clients might be
     * cleared and we would lose tracking.
     */
} ar_pair_info_t;

/**
 * @brief Unified message structure used between service and child processes.
 *
 * This message type is used by the server message queue and IPC paths
 * to carry opcodes, dmabuf_token for DMA-BUF tracking, dmabuf_fd for FD
 * transfer on SEND, and optional KIUMD file-descriptor arrays.
 *
 * Linux-only: on QNX the server-queue transport is replaced by the resmgr +
 * MsgSend substrate, and the name `msg_t`
 * collides with the QNX <sys/types.h> typedef, so this struct is compiled out.
 */
#ifndef __QNX__
typedef struct msg{
    ipc_msg_type_t              type;         /**< Message type discriminator; IPC_MSG_ACK when client replies. */
    ar_child_process_opcodes_t  opcode;       /**< Operation code for the message. */
    uint64_t                    dmabuf_token; /**< Unique mapping token; echoed in FREE ACK. Zero when unused. */
    int32_t                     dmabuf_fd;    /**< DMABUF FD; only meaningful for OPCODE_SEND_DMABUF, ignored for all other opcodes. */
    uint32_t                    kiumd_round;  /**< SEND_KIUMD round id set by the service; echoed in OPCODE_SEND_KIUMD_ACK. */
    int *                       kiumd_fds;    /**< Pointer to an array of KIUMD FDs (optional). Linux/VFIO only. */
    int                         kiumd_counts; /**< Number of FDs in @ref kiumd_fds. Linux/VFIO only. */
    bool                        ack_success;  /**< ACK success flag; only meaningful for OPCODE_SEND_KIUMD_ACK. */
    ar_list_node_t              list_node;    /**< List node for queue linkage. */
} msg_t;
#endif /* !__QNX__ */

/**
 * @brief Main entry point for a child process role.
 *
 * Initializes and runs the child logic for the specified role
 * ("SubProcess" or "Guardian"), establishes IPC with the service,
 * and enters the message handling loop.
 *
 * @param[in] role    Null-terminated string indicating the child role.
 * @param[in] pair_id Pair identifier used to associate with a peer process.
 */
void ar_child_process(const char * const role, int64_t pair_id);

/**
 * @brief Set a file descriptor to non-blocking mode.
 *
 * Uses fcntl() to retrieve the current flags for @p fd and sets the
 * O_NONBLOCK flag.
 *
 * @param[in] fd File descriptor to modify.
 *
 * @return 0 on success, or -1 on error with errno set accordingly.
 */
static int32_t make_nonblocking(int32_t fd) {
    int32_t flags = fcntl(fd, F_GETFL, 0);
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

#ifndef __QNX__
/**
 * @brief Debug helper: log information about a specific open file descriptor.
 *
 * Iterates through /proc/self/fd and logs the target of the requested
 * file descriptor when found. Linux-only (QNX has no /proc/self/fd).
 *
 * @param[in] role String used for logging to identify the caller role.
 * @param[in] fd   File descriptor to look up and log.
 *
 * @return 0 on success, non-zero on error opening /proc/self/fd.
 */
static int32_t allfd(const char * const role, int fd){
    DIR *dir = opendir("/proc/self/fd");
    if (!dir) {
        perror("opendir");
        return 1;
    }

    struct dirent *entry;
    char path[128];
    char target[128];

    LOG_MSGE(role,"Open file descriptors:");
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        snprintf(path, sizeof(path), "/proc/self/fd/%s", entry->d_name);
        ssize_t len = readlink(path, target, sizeof(target) - 1);
        if (len != -1) {
            target[len] = '\0';
            if(fd == atoi(entry->d_name)) {
                LOG_MSGE(role, "FD %s -> %s", entry->d_name, target);
                break;
            }
        } else {
            perror("readlink");
        }
    }

    closedir(dir);
    return 0;
}
#endif /* !__QNX__ */

/**
 * @brief Timeout in nanoseconds for waiting on a child ACK (FREE_DMABUF or SEND_KIUMD).
 *
 * Each child gets its own full window per ar_server_wait_ack() call. On expiry,
 * the caller proceeds anyway to avoid deadlock (FREE_DMABUF) or retries within
 * audio_smmu_helper_init() (SEND_KIUMD).
 */
#define CHILD_ACK_TIMEOUT_NS             (20 * 1000 * 1000)

/**
 * @brief Block until both SubProcess and Guardian ACK a previously enqueued
 *        FREE_DMABUF or SEND_KIUMD message.
 *
 * Both opcodes are broadcast to all children, so this function always waits
 * for CHILD_PROCESS_COUNT ACKs. See ar_child_process_server.c for full
 * semantics, timeout behaviour, and drain accounting.
 *
 * @param[in] opcode     OPCODE_FREE_DMABUF or OPCODE_SEND_KIUMD.
 * @param[in] dmabuf_token  Unique DMA-BUF mapping token; used only for OPCODE_FREE_DMABUF.
 *                          Pass 0 for OPCODE_SEND_KIUMD.
 *
 * @return  0 on success (all ACKs received within timeout).
 * @return -EIO if all SEND_KIUMD ACKs received but one or more report failure.
 * @return -ETIMEDOUT if any child did not ACK within its timeout window.
 * @return -EINVAL if opcode is unsupported or a FREE_DMABUF token is zero.
 */
int ar_server_wait_ack(ar_child_process_opcodes_t opcode, uint64_t dmabuf_token);
#ifdef __cplusplus
}
#endif /*__cplusplus*/

#endif /* __AR_CHILD_PROCESS_H */
