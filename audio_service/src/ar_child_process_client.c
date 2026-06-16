/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#include "ar_child_process.h"

/* Linux SubProcess/Guardian client implementation. It connects to audio_service
 * over AF_UNIX sockets, receives file descriptors via SCM_RIGHTS, and monitors
 * the service process for recovery. */
#ifndef __QNX__

static pid_t service_pid = -1;
typedef struct ar_child_dmabuf_fd {
    uint64_t token;
    int fd;
    struct ar_child_dmabuf_fd *next;
} ar_child_dmabuf_fd_t;
static ar_child_dmabuf_fd_t *ar_dmabuf_fds;
static int* kiumd_fds = NULL;                 // Pointer to store the kiumd_fds info
static int32_t kiumd_fds_count = 0;          // Number of fds currently stored in kiumd_fds

/**
 * @brief Connect to the ar audio service over a UNIX domain socket.
 *
 * This function creates an abstract AF_UNIX socket and connects to the
 * ar audio service identified by SOCKET_NAME. It also sends the initial
 * client information (role and pair_id) to the service and stores the
 * peer PID in the global service_pid variable using SO_PEERCRED.
 *
 * @param[in] role   Null-terminated string indicating the process role
 *                   ("SubProcess" or "Guardian").
 * @param[in] pair_id Identifier used to associate the two peer processes.
 *
 * @return On success, returns the connected socket file descriptor (>= 0).
 *         On failure, returns a negative value and may terminate the process.
 */
static int32_t ar_child_connect_to_service(const char * const role, int64_t pair_id) {
    struct sockaddr_un addr = {0};
    ar_child_t msg = {0};

    int32_t sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    LOG_MSGI(role, "socket fd: %d", sock);
    if(sock < 0)
        LOG_MSGE(role, "Unable to create socket, errno %s", strerror(errno));

    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0'; // abstract socket
    int ret = snprintf(&addr.sun_path[1], sizeof(addr.sun_path) - 1, "%s", SOCKET_NAME);
    if (ret < 0 || ret >= (int)(sizeof(addr.sun_path) - 1)) {
        LOG_MSGE(role, "Socket name too long or snprintf failed");
        close(sock);
        exit(-1);
    }

    while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        usleep(CLIENT_RECONNECT_WAIT_TIME); // Retry after a while
    }

    struct ucred cred = {0};
    socklen_t len = sizeof(cred);
    if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &cred, &len) == -1) {
        LOG_MSGE(role, "getsockopt failed with errno %s", strerror(errno));
        // Pass through
    } else {
        LOG_MSGI(role,"Peer PID = %d, UID = %d, GID = %d", cred.pid, cred.uid, cred.gid);
        service_pid = cred.pid;
    }

    if(!strcmp(role, "SubProcess")){
        msg.role = SUBPROCESS;
    } else{
        msg.role = GUARDIAN;
    }
    msg.type = IPC_MSG_REGISTRATION;
    msg.pair_id = pair_id;

    if(send(sock, &msg, sizeof(ar_child_t), 0) == -1){
        LOG_MSGE(role,"Failed to send client info %s", strerror(errno));
    }

    return sock;
}

/**
 * @brief Close an array of received file descriptors.
 *
 * Closes each descriptor in @p fds when it is greater than STDERR_FILENO.
 * This avoids closing stdin/stdout/stderr and performs best-effort cleanup.
 *
 * @param[in] fds  Pointer to an array of file descriptors.
 * @param[in] nfds Number of descriptors in @p fds.
 */
static void ar_child_close_fds(int *fds, int32_t nfds)
{
    for (int32_t i = 0; i < nfds; i++) {
        if (fds[i] > STDERR_FILENO) {
            close(fds[i]);
        }
    }
}

/**
 * @brief Extract and validate SCM_RIGHTS file descriptors from a control message.
 *
 * Validates @p msgh/@p cmsg and extracts SCM_RIGHTS descriptors from the
 * control message. Each received fd is range-checked and validated by fstat().
 *
 * Count handling with @p expected_nfds:
 *   - nfds > expected_nfds: rejected (-EPROTO).
 *   - nfds < expected_nfds and MSG_CTRUNC is not set: rejected (-EPROTO).
 *   - nfds < expected_nfds and MSG_CTRUNC is set:
 *       * nfds == 0: rejected (-EPROTO), meaning all fds were truncated.
 *       * nfds > 0: accepted as partial/truncated input.
 *
 * Examples:
 *   - expected_nfds=3, nfds=3: accepted.
 *   - expected_nfds=3, nfds=2 with MSG_CTRUNC: accepted (partial).
 *   - expected_nfds=3, nfds=2 without MSG_CTRUNC: rejected.
 *   - expected_nfds=3, nfds=0 with MSG_CTRUNC: rejected (all truncated).
 *
 * Ownership behavior:
 *   - @p out_fds must be NULL on entry. For OPCODE_SEND_KIUMD callers,
 *     any previously stored fds must be closed and freed before calling
 *     so the new set is always accepted rather than discarded.
 *   - On success, this function allocates @p out_fds and copies validated fds.
 *   - If @p out_fds is already set (unexpected), newly imported fds are closed
 *     and the function returns -EAGAIN as a safety guard.
 *   - On failure after extraction, received fds are closed in error path.
 *   - Validation of @p expected_nfds/@p out_fds is intentionally done after
 *     parsing received fd metadata so imported fds can still be closed on error.
 *
 * @param[in]  role          String used for logging to identify caller role.
 * @param[in]  cmsg          Pointer to the first control message header.
 * @param[in]  msgh          Pointer to the received message header (must not be NULL).
 * @param[in,out] out_fds    Pointer to an fd-array pointer. Must be NULL on
 *                           entry. This function allocates memory for it.
 * @param[in]  expected_nfds Required descriptor count for this opcode.
 *
 * @return Number of validated descriptors on success.
 * @return Negative errno value on validation/extraction failure.
 */
static int32_t ar_child_extract_validate_fds(const char * const role, struct cmsghdr * cmsg, struct msghdr * msgh, int **out_fds, int32_t expected_nfds)
{
    static long max_fd = 0;
    if (max_fd == 0)
        max_fd = sysconf(_SC_OPEN_MAX);
    int32_t ret = -EPROTO;
    int *received_fds = NULL;
    int nfds = 0;

    if (msgh == NULL) {
        LOG_MSGE(role, "Invalid msgh");
        return -EINVAL;
    }

    bool cmsg_truncated = (msgh->msg_flags & MSG_CTRUNC) != 0;

    if (NULL == cmsg || msgh->msg_controllen <= 0) {
        LOG_MSGE(role, "No control message found.");
        return -ENOMSG;
    }

    if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
        LOG_MSGE(role, "Control message type incorrect.");
        return -ENOMSG;
    }

    if (cmsg->cmsg_len < CMSG_LEN(sizeof(int)) || cmsg->cmsg_len > msgh->msg_controllen) {
        LOG_MSGE(role, "Control message size unmatch");
        return -ENOMSG;
    }

    nfds = (int)((cmsg->cmsg_len - CMSG_LEN(0))/sizeof(int));
    received_fds = (int *)CMSG_DATA(cmsg);

    /* After extracting nfds/received_fds, all error paths must close received_fds. */
    if (expected_nfds <= 0 || out_fds == NULL) {
        LOG_MSGE(role, "Invalid Param");
        ret = -EINVAL;
        goto err;
    }

    if (nfds > expected_nfds) {
        LOG_MSGE(role, "Unexpected fd count %d exceeds expected %d.", nfds, expected_nfds);
        ret = -EPROTO;
        goto err;
    }

    if (nfds < expected_nfds) {
        if (!cmsg_truncated) {
            LOG_MSGE(role, "Unexpected short fd count %d without MSG_CTRUNC, expected %d.",
                     nfds, expected_nfds);
            ret = -EPROTO;
            goto err;
        }

        if (nfds == 0) {
            LOG_MSGE(role, "Control message truncated (MSG_CTRUNC), all fds truncated (0/%d).",
                     expected_nfds);
            ret = -EPROTO;
            goto err;
        } else {
            LOG_MSGE(role, "Control message truncated (MSG_CTRUNC), received %d/%d fds.",
                     nfds, expected_nfds);
        }
        // We accept this case and pass through
    }

    // Validate all fds
    for(int32_t i = 0; i < nfds; i++) {
        if(received_fds[i] <= STDERR_FILENO  || (max_fd > 0 && received_fds[i] >= max_fd)) {
            LOG_MSGE(role, "Invalid fd %d received", received_fds[i]);
            ret = -EBADF;
            goto err;
        }
        struct stat st;
        if(fstat(received_fds[i], &st) != 0) {
            LOG_MSGE(role, "fstat failed for fd %d: %s", received_fds[i], strerror(errno));
            ret = -EBADF;
            goto err;
        }
    }

    if (*out_fds != NULL) {
        LOG_MSGE(role, "FDs already stored; closing newly received FDs and keeping existing set.");
        ret = -EAGAIN;
        goto err;
    }

    *out_fds = malloc(nfds * sizeof(int));
    if (*out_fds == NULL) {
        LOG_MSGE(role, "Unable to allocate memory for fd array");
        ret = -ENOMEM;
        goto err;
    }

    memcpy(*out_fds, received_fds, nfds * sizeof(int));

    return nfds;

err:
    if (received_fds && nfds > 0) {
        ar_child_close_fds(received_fds, nfds);
    }
    return ret;
}

/**
 * @brief Receive and handle a message from the ar audio service.
 *
 * This function uses recvmsg() to receive a message payload plus optional
 * SCM_RIGHTS control data from the service. Based on the opcode in the
 * payload, it handles:
 *   - OPCODE_SEND_KIUMD: store KIUMD file descriptors in kiumd_fds and send
 *     OPCODE_SEND_KIUMD_ACK to the service (ack_success indicates store result).
 *   - OPCODE_SEND_DMABUF: receive one DMA-BUF FD via SCM_RIGHTS and store it
 *     by dmabuf_token.
 *
 * Note: for both OPCODE_SEND_KIUMD and OPCODE_SEND_DMABUF, SCM_RIGHTS FDs are
 * extracted before any other validation. The kernel transfers them into this
 * process on recvmsg() and they must be closed on all error paths to avoid
 * leaking file descriptors.
 *   - OPCODE_FREE_DMABUF: close the stored FD for the given dmabuf_token,
 *     then always sends an OPCODE_FREE_DMABUF_ACK back to the service,
 *     even if the dmabuf_token is not found in the list. Skipping the ACK
 *     when the dmabuf_token is not found would cause ar_server_wait_ack()
 *     to timeout, adding CHILD_ACK_TIMEOUT_NS per child to every
 *     stream close operation.
 *   - OPCODE_KEEP_ALIVE: log keep-alive messages.
 *   - OPCODE_CLIENTS_MAX / OPCODE_DESTROY_CLIENTS: terminate the process.
 *
 * @param[in] role String used for logging to identify the caller role.
 * @param[in] sock Connected socket file descriptor to the service.
 *
 * @return 0 on success.
 * @return EPIPE if the peer disconnects (caller may attempt reconnect).
 * @return A positive errno value on recvmsg() or processing failure.
 */
static int32_t ar_child_handle_msg(const char * const role, int32_t sock) {
    struct msghdr msgh = {0};
    msg_t receive_msg= {0};
    // Msg payload
    struct iovec iov = {
        .iov_base = (void *)&receive_msg,
        .iov_len  = sizeof(receive_msg),
    };

    msgh.msg_iov = &iov;
    msgh.msg_iovlen = 1;

    // Control message
    char cmsgbuf[CMSG_SPACE(MAX_RECEIVED_FDS * sizeof(int))];
    msgh.msg_control = cmsgbuf;
    msgh.msg_controllen = sizeof(cmsgbuf);

    ssize_t n = recvmsg(sock, &msgh, 0);
    if (n < 0) {
        LOG_MSGE(role, "recvmsg failed: %s", strerror(errno));
        return errno;
    }else if (n == 0){
        LOG_MSGE(role, "Service with pid : %d disconnected", service_pid);
        return EPIPE;
    }

    switch (receive_msg.opcode) {
        case OPCODE_SEND_KIUMD:
            {
                LOG_MSGI(role, "Received OPCODE_SEND_KIUMD");

                struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msgh);
                bool kiumd_store_success = false;

                /* Always release any previously stored KIUMD fds before
                 * accepting the new set. This ensures stale fds are never retained.
                 * Use kiumd_fds_count (not receive_msg.kiumd_counts) since the new
                 * message may carry a different count than the stored set.
                 */
                if (kiumd_fds != NULL) {
                    LOG_MSGI(role, "Releasing existing KIUMD fds before accepting new set.");
                    ar_child_close_fds(kiumd_fds, kiumd_fds_count);
                    free(kiumd_fds);
                    kiumd_fds = NULL;
                    kiumd_fds_count = 0;
                }

                int32_t nfds = ar_child_extract_validate_fds(role, cmsg, &msgh, &kiumd_fds,
                                                              receive_msg.kiumd_counts);
                if (nfds < 0) {
                    LOG_MSGE(role, "Failed to extract/store KIUMD fds: %d", nfds);
                    // pass through
                } else {
                    kiumd_fds_count = nfds;
                    for(int32_t i = 0; i < nfds; i++){
                        LOG_MSGI(role, "kiumd fd %d", kiumd_fds[i]);
                        //allfd(role, kiumd_fds[i]);
                    }
                    kiumd_store_success = true;
                }

                msg_t ack = {0};
                ack.type   = IPC_MSG_ACK;
                ack.opcode = OPCODE_SEND_KIUMD_ACK;
                ack.ack_success = kiumd_store_success;
                ack.kiumd_round = receive_msg.kiumd_round;
                if (send(sock, &ack, sizeof(ack), 0) == -1) {
                    LOG_MSGE(role, "Failed to send SEND_KIUMD_ACK: %s", strerror(errno));
                } else {
                    LOG_MSGI(role, "Sent SEND_KIUMD_ACK (success=%s)",
                             kiumd_store_success ? "true" : "false");
                }
                break;
            }
        case OPCODE_SEND_DMABUF:
            {
                LOG_MSGI(role, "Received OPCODE_SEND_DMABUF:");

                struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msgh);
                int *fds = NULL;
                int rc = 0;
                int32_t nfds = ar_child_extract_validate_fds(role, cmsg, &msgh, &fds, 1);

                if (nfds < 0) {
                    LOG_MSGE(role, "Failed to extract/store DMABUF fd, rc=%d", nfds);
                    return -nfds; /* ar_child_extract_validate_fds returns -errno; negate to positive */
                }

                if (nfds != 1) {
                    LOG_MSGE(role, "Insufficient dmabuf fds %d, expected 1.", nfds);
                    rc = EPROTO;
                    ar_child_close_fds(fds, nfds);
                    goto dmabuf_cleanup;
                }

                if (receive_msg.dmabuf_token == 0) {
                    LOG_MSGE(role, "Invalid dmabuf_token for SEND_DMABUF.");
                    rc = EINVAL;
                    ar_child_close_fds(fds, nfds);
                    goto dmabuf_cleanup;
                }

                ar_child_dmabuf_fd_t *entry = malloc(sizeof(*entry));
                if (entry == NULL) {
                    rc = ENOMEM;
                    ar_child_close_fds(fds, nfds);
                    goto dmabuf_cleanup;
                }
                entry->token = receive_msg.dmabuf_token;
                entry->fd = fds[0];
                entry->next = ar_dmabuf_fds;
                ar_dmabuf_fds = entry;

                LOG_MSGI(role, "dmabuf_token %llu, fd %d.",
                         (unsigned long long)receive_msg.dmabuf_token, fds[0]);

dmabuf_cleanup:
                free(fds);
                return rc;
            }
        case OPCODE_FREE_DMABUF:
            {
                LOG_MSGI(role, "Received OPCODE_FREE_DMABUF with dmabuf_token %llu.",
                         (unsigned long long)receive_msg.dmabuf_token);
                ar_child_dmabuf_fd_t **link = &ar_dmabuf_fds;
                while (*link && (*link)->token != receive_msg.dmabuf_token)
                    link = &(*link)->next;
                ar_child_dmabuf_fd_t *entry = *link;
                bool found = (entry != NULL);
                if (entry) {
                    *link = entry->next;
                    close(entry->fd);
                    free(entry);
                }
                if (!found) {
                    LOG_MSGE(role, "dmabuf_token %llu not found while processing FREE_DMABUF,"
                             " sending ACK anyway to unblock service",
                             (unsigned long long)receive_msg.dmabuf_token);
                }

                /* Always ACK so the service's bounded wait can complete. */
                msg_t ack = {0};
                ack.type        = IPC_MSG_ACK;
                ack.opcode      = OPCODE_FREE_DMABUF_ACK;
                ack.ack_success = true;
                ack.dmabuf_token = receive_msg.dmabuf_token;
                if (send(sock, &ack, sizeof(ack), 0) == -1) {
                    LOG_MSGE(role, "Failed to send FREE_DMABUF_ACK for dmabuf_token %llu: %s",
                             (unsigned long long)receive_msg.dmabuf_token, strerror(errno));
                } else {
                    LOG_MSGI(role, "Sent FREE_DMABUF_ACK for dmabuf_token %llu (found=%s)",
                             (unsigned long long)receive_msg.dmabuf_token, found ? "true" : "false");
                }
                break;
            }
        case OPCODE_KEEP_ALIVE:
            {
                static int count = 0;
                LOG_MSGI(role, "Received OPCODE_KEEP_ALIVE %d", count++);
                break;
            }
        case OPCODE_CLIENTS_MAX:
            {
                LOG_MSGI(role, "Received OPCODE_CLIENTS_MAX");
                exit(0);
            }
        case OPCODE_DESTROY_CLIENTS:
            {
                LOG_MSGI(role, "Received OPCODE_DESTROY_CLIENTS, process exits");
                exit(0);
            }
        default:
            {
                LOG_MSGE(role, "Received unknown opcode");
                break;
            }
    }

    return 0;
}

/**
 * @brief Monitor a peer process and signal on its termination.
 *
 * This thread function opens a pidfd for the target process and blocks on
 * poll() until the process exits. When a POLLIN event is observed on the
 * pidfd, an event is written to monitor->efd to notify the main loop.
 *
 * @param[in] arg Pointer to an ar_child_monitor_process_t structure
 *                describing the target process and eventfd.
 *
 * @return (void *)0 on successful detection of peer exit.
 * @return (void *)-1 on pidfd_open() failure.
 * @return NULL on generic error.
 */
static void* ar_child_monitor_pair_process(void* arg) {
    int32_t ret = 0, pidfd = 0;
    struct pollfd pfd = {0};
    ar_child_monitor_process_t* monitor = NULL;

    pthread_setname_np(pthread_self(), "ar_monitor");
    if(NULL == arg) {
        LOG_MSGE("SubProcess/Guardian", "Invalid argument");
        return NULL;
    }

    monitor = (ar_child_monitor_process_t *)arg;

    monitor->role = monitor->role ? monitor->role : "SubProcess/Guardian";

    LOG_MSGI(monitor->role, "Monitoring pair process. target_pid %d", monitor->target_pid);

    pidfd = (int)syscall(434/*SYS_pidfd_open*/, monitor->target_pid, 0);
    if (-1 == pidfd) {
        LOG_MSGE(monitor->role, "pidfd_open() fails, errno: %s", strerror(errno));
        return (void*)-1;
    }

    pfd.fd = pidfd;
    pfd.events = POLLIN;

    do {
        ret = poll(&pfd, 1, -1); // blocks until SubProcess exits
    } while (ret == -1 && (errno == EINTR || errno == EAGAIN));

    if (ret > 0 && (pfd.revents & POLLIN)) {
        LOG_MSGI(monitor->role, "Pair Process crashed.");

        eventfd_write(monitor->efd, 1);
        return (void*)0;
    }

    LOG_MSGE(monitor->role, "poll failed with errno: %s.", strerror(errno));

    return NULL;
}

/**
 * @brief Reconnect to the ar audio service after a disconnect.
 *
 * This function verifies whether the service process has terminated using
 * the global service_pid, closes the existing socket, and then
 * re-establishes a new connection.
 *
 * @param[in]     role   String used for logging to identify the caller role.
 * @param[in]     pair_id Identifier used to associate the peer processes.
 * @param[in,out] sock   Pointer to the current service socket descriptor;
 *                       updated with the new descriptor on success.
 */
static void ar_child_reconnect_service(const char * const role, int64_t pair_id, int32_t * sock){

    // Double check whether service is terminated with service_pid.
    usleep(SERVICE_TERMINATE_WAIT_TIME);
    if (kill(service_pid, 0) == -1 && errno == ESRCH) {
        LOG_MSGI(role, "Service Died.");
    }
    LOG_MSGI(role, "Trying to reconnect to service");

    close(*sock);
    *sock = ar_child_connect_to_service(role, pair_id);
    LOG_MSGI(role, "Reconnected to service");

}

/**
 * @brief Wait for responses from the service and peer monitor events.
 *
 * This function runs the main event loop for the child process. It polls
 * on the service socket and an eventfd:
 *   - On POLLIN for the service socket, it calls ar_child_handle_msg().
 *     If EPIPE is returned, it attempts to reconnect to the service.
 *   - On POLLHUP/POLLERR for the service socket, it also triggers a
 *     reconnect.
 *   - On poll() EINTR/EAGAIN, it retries the poll (recoverable signals).
 *   - On POLLIN for the eventfd, it treats this as a peer crash signal
 *     and exits the loop.
 *
 * On exit, the function closes both the service socket and the eventfd.
 *
 * @param[in] role    String used for logging to identify the caller role.
 * @param[in] pair_id Identifier used to associate the peer processes.
 * @param[in] poll_fd Array of two pollfd structures:
 *                    poll_fd[0] for the service socket,
 *                    poll_fd[1] for the eventfd.
 */
static void ar_child_wait_service_response(const char * const role, int64_t pair_id, struct pollfd* poll_fd)
{

    while (1) {
        int32_t ready = poll(poll_fd, 2, -1);
        if (ready < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            LOG_MSGE(role, "error:%s: poll failed", strerror(errno));
            break;
        }

        if (poll_fd[0].revents & POLLIN) {
            int32_t ret = 0;
            ret = ar_child_handle_msg(role, poll_fd[0].fd);
            /* Client disconnected with service.
             * 1. Service is terminated.
             * 2. Socket to Service disconnected.
             * Trying to reconnect.
             */
            if(ret == EPIPE){
                ar_child_reconnect_service(role, pair_id, &poll_fd[0].fd);
                continue;
            }
        }

        if (poll_fd[0].revents & (POLLHUP | POLLERR)) {
            // Client disconnected with service
            ar_child_reconnect_service(role, pair_id, &poll_fd[0].fd);
            continue;
        }

        if (poll_fd[1].fd > 0 && poll_fd[1].revents & POLLIN){
            // Indicate Pair Process crashed
            LOG_MSGI(role, "Received eventfd");
            eventfd_t cnt = 0;
            // Skip Error check since we don't care.
            eventfd_read(poll_fd[1].fd, &cnt);
            break;
        }
    }
    // Close the socket connection
    close(poll_fd[0].fd);
    // Close eventfd
    close(poll_fd[1].fd);

    return;
}

/**
 * @brief Entry point for the ar child process role (SubProcess or Guardian).
 *
 * This function sets up the subprocess/guardian pair, establishes the
 * connection to the ar audio service, spawns a monitor thread to watch
 * the peer process, and enters the main response loop. On certain opcodes
 * and conditions, it may restart or transition roles by recursively
 * invoking ar_child_process().
 *
 * For the "SubProcess" role, this function forks a "Guardian" process
 * that monitors it, and vice versa.
 *
 * @param[in] role    Null-terminated string specifying the role
 *                    ("SubProcess" or "Guardian").
 * @param[in] pair_id Identifier used to associate the paired processes.
 */
void ar_child_process(const char * const role, int64_t pair_id) {
    int32_t sock = 0, efd = 0;
    pthread_t monitor_thread = {0};
    struct pollfd poll_fd[2] = {0};
    ar_child_monitor_process_t monitor = {0};
    pid_t guardian_pid = 0;

    if(NULL == role){
        LOG_MSGE("SubProcess/Guardian", "Invalid parameter");
        return;
    }

    if(pair_id <= 0){
        LOG_MSGE(role, "Invalid pair_id: %ld", pair_id);
        return;
    }

    LOG_MSGI(role, "Started with pair_id %ld", pair_id);
    if(!strcmp(role, "SubProcess")){
        guardian_pid = fork();
        if (guardian_pid == -1) {
            LOG_MSGE(role, "fork() failed: %s", strerror(errno));
            exit(1);
        }
        if (guardian_pid == 0) {
            // Create new session, detach from terminal
            if(setsid() == -1) {
                LOG_MSGE("Guardian", "setsid() failed: %s", strerror(errno));
                exit(1);
            }
            signal(SIGHUP, SIG_IGN);
            ar_child_process("Guardian", pair_id);
            exit(0);
        }
    }

    if(!strcmp(role, "SubProcess")){
        /* For SubProcess */
        pthread_setname_np(pthread_self(), "ar_subprocess");
        monitor.target_pid = guardian_pid;
    }
    else{
        /* For Guardian */
        pthread_setname_np(pthread_self(), "ar_guardian");
        monitor.target_pid = getppid();
    }

    efd = eventfd(0, EFD_NONBLOCK);
    if (efd == -1) {
        LOG_MSGE(role, "Failed to create eventfd");
        return;
    }

    sock = ar_child_connect_to_service(role, pair_id);
    LOG_MSGI(role, "Connected to ar_audio_service");

    monitor.efd = efd;
    monitor.role = role;

    pthread_create(&monitor_thread, NULL, ar_child_monitor_pair_process, (void*)&monitor);

    // Setup poll for client socket
    poll_fd[0].fd = sock;
    poll_fd[0].events = POLLIN;

    // Setup poll for event fd
    poll_fd[1].fd = efd;
    poll_fd[1].events = POLLIN;

    ar_child_wait_service_response(role, pair_id, poll_fd);

    pthread_join(monitor_thread, NULL);

    if(!strcmp(role, "SubProcess")){
        LOG_MSGI(role, "Restarting subprocess");
    }
    else
        LOG_MSGI(role, "Transitioning to subprocess");

    /* After fork, child will get a copy of the parent's address space.
     * All info before crash is preserved.
     *
     * we will eventually receive signal to quit the process
     */
    ar_child_process("SubProcess", pair_id);
}

#endif /* !__QNX__ */
