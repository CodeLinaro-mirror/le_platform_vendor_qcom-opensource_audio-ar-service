/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#include "ar_child_process.h"
#include "ar_osal_error.h"

/* Linux server implementation for SubProcess/Guardian IPC. It uses AF_UNIX
 * sockets, SCM_RIGHTS file-descriptor passing, and forked child processes. */
#ifndef __QNX__

/* 39 bytes for " for dmabuf_token " + a uint64_t decimal value and '\0'. */
#define CHILD_ACK_CTX_SIZE  40

typedef struct ar_pending_free_ack {
    uint64_t token;
    sem_t ack_sem;
    struct ar_pending_free_ack *next;
} ar_pending_free_ack_t;

static pthread_mutex_t s_pending_free_mutex = PTHREAD_MUTEX_INITIALIZER;
static ar_pending_free_ack_t *s_pending_free_head;

/**
 * @brief Find the pending FREE_DMABUF ACK entry for a token.
 *
 * Caller must hold @ref s_pending_free_mutex.
 *
 * @param[in] token  DMA-BUF mapping token.
 * @return Matching entry, or NULL if none is pending.
 */
static ar_pending_free_ack_t *ar_server_find_pending_free(uint64_t token)
{
    ar_pending_free_ack_t *pending = s_pending_free_head;
    while (pending != NULL && pending->token != token)
        pending = pending->next;
    return pending;
}

/**
 * @brief Unlink a pending FREE_DMABUF ACK entry from s_pending_free_head.
 *
 * Caller must hold @ref s_pending_free_mutex. Does not free the entry;
 * ar_server_wait_ack() frees it after the wait.
 *
 * @param[in] pending Entry to unlink. Must be on the list.
 */
static void ar_server_remove_pending_free(ar_pending_free_ack_t *pending)
{
    ar_pending_free_ack_t **entry = &s_pending_free_head;
    while (*entry != NULL && *entry != pending)
        entry = &(*entry)->next;
    if (*entry == pending)
        *entry = pending->next;
}

static pthread_mutex_t msg_q_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t msg_q_cond  = PTHREAD_COND_INITIALIZER;
/* A lock to protect the server_fds and server_fds_counts that will be acccessed
 * by both msg_q worker thread and server listening thread
 */
static pthread_mutex_t server_mutex = PTHREAD_MUTEX_INITIALIZER;
/* A condition variable to signal when we have MAX_CLIENTS connected.
*/
static pthread_cond_t server_cond = PTHREAD_COND_INITIALIZER;
static struct pollfd server_fds[MAX_POLLFDS] = {0};            // Array of fds for polling
static uint32_t server_fds_counts = RESERVE_FDS;               // Start from index 1; index 0 is reserved for the server socket.
/* Number of clients that have completed registration (sent their ar_child_t
 * message). Used by ar_server_wait_for_clients() for DESTROY_CLIENTS to ensure
 * destroy.idx is fully populated before DESTROY is sent. Protected by server_mutex;
 * incremented in the registration path, decremented in ar_server_client_cleanup().
 */
static uint32_t registered_count = 0;

/* pairs[] and destroy are written only by ar_server_accept_client_connections()
 * (registration path) and read only by msg_q_worker_thread() (DESTROY path).
 * These two threads do not run concurrently on the same pair slot — registration
 * completes before the worker acts on the pair — so no lock is needed.
 */
static ar_pair_info_t pairs[MAX_PAIRS] = {0};                         // An array that stores the ar_pair_info_t
static ar_destroy_t destroy = {.pair_id = INT64_MAX, .idx = 0};       // Stores oldest pair_id with index and pair_count. Used when detroying clients
static ar_list_t msg_q_head;                                           // linked list + FIFO

/* Pending SEND_KIUMD ACK semaphore.
 * One sem_post() is expected per child (SubProcess + Guardian).
 */
static sem_t s_pending_kiumd;
/* Count of SEND_KIUMD ACKs that reported ack_success=false. */
static volatile int s_kiumd_ack_failures = 0;
/* Current SEND_KIUMD round id. Only ACKs echoing this value are counted. */
static uint32_t s_kiumd_round = 0;

/* Drain all pending counts from a semaphore non-blockingly.
 * Returns the number of counts consumed.
 */
static int sem_drain(sem_t *sem)
{
    int n = 0;
    while (sem_trywait(sem) == 0)
        n++;
    return n;
}

/**
 * @brief Wait until at least @p target_count clients are connected and
 *        snapshot their file descriptors.
 *
 * Blocks under @ref server_mutex on @ref server_cond until
 * server_fds_counts reaches @p target_count, retrying
 * up to MAX_RETRYS times with a MAX_CLIENT_CONNECT_WAIT_TIME_NS window each.
 * retry is only decremented on a genuine ETIMEDOUT, not on a registration
 * signal, so the full budget is reserved for periods where no client
 * connects at all.
 *
 * On success the connected client FDs are snapshotted into @p out_fds and
 * the count is written to @p out_fds_count, all while still holding
 * server_mutex, eliminating a second lock/unlock cycle in the caller.
 *
 * Must be called WITHOUT server_mutex held; acquires and releases it
 * internally.
 *
 * @param[in]  target_count   The required value before returning success. Callers
 *                            should pass:
 *                            - RESERVE_FDS + CHILD_PROCESS_COUNT  to wait for
 *                              one SubProcess/Guardian pair (broadcast opcodes).
 *                            - MAX_POLLFDS  to wait for all pairs
 *                              (OPCODE_DESTROY_CLIENTS). In this case the function
 *                              waits on registered_count >= MAX_CLIENTS instead of
 *                              server_fds_counts, ensuring destroy.idx is fully
 *                              populated before the caller proceeds.
 * @param[out] out_fds        Array of at least MAX_CLIENTS ints to receive the
 *                            snapshotted FDs. Only populated on success.
 * @param[out] out_fds_count  Set to the number of valid entries in @p out_fds.
 *                            Only populated on success.
 *
 * @return true  if the wait condition was met within the budget.
 * @return false if retries were exhausted before enough clients connected/registered.
 */
static bool ar_server_wait_for_clients(uint32_t target_count,
                                        int      out_fds[MAX_CLIENTS],
                                        uint32_t *out_fds_count)
{
    /* Client connection is a two-stage process:
     *   1. Connect (accept): raw socket accepted, server_fds_counts incremented.
     *   2. Register: client sends ar_child_t, pairs[]/destroy updated,
     *      registered_count incremented.
     *
     * For DESTROY, wait on registered_count (full registration) rather than
     * server_fds_counts (raw accept) so that pairs[]/destroy.idx are guaranteed
     * populated before the caller sends DESTROY. For all other opcodes,
     * server_fds_counts is sufficient — we just need a pair to be connected.
     */
    int retry = MAX_RETRYS;
    bool connected = false;
    pthread_mutex_lock(&server_mutex);
    while (retry > 0) {
        connected = (target_count == MAX_POLLFDS)
                    ? (registered_count >= MAX_CLIENTS)
                    : (server_fds_counts >= target_count);
        if (connected)
            break;
        struct timespec now = {0}, ts = {0};
        clock_gettime(CLOCK_REALTIME, &now);
        ts.tv_sec  = now.tv_sec;
        ts.tv_nsec = now.tv_nsec + MAX_CLIENT_CONNECT_WAIT_TIME_NS;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec  += 1;
            ts.tv_nsec -= 1000000000L;
        }
        if (pthread_cond_timedwait(&server_cond, &server_mutex, &ts) == ETIMEDOUT) {
            retry--;
            LOG_MSGE("Service", "Timeout waiting for clients, retry count remaining %d.", retry);
        }
    }

    if (connected) {
        for (uint32_t i = RESERVE_FDS; i < server_fds_counts; i++)
            out_fds[i - RESERVE_FDS] = server_fds[i].fd;
        *out_fds_count = server_fds_counts - RESERVE_FDS;
    }
    pthread_mutex_unlock(&server_mutex);
    return connected;
}


/**
 * @brief Allocate and populate a SCM_RIGHTS control message buffer.
 *
 * Allocates a heap buffer of CMSG_SPACE(@p fds_size) bytes, populates the
 * cmsghdr with SOL_SOCKET/SCM_RIGHTS, copies @p fds into the data area, and
 * attaches the buffer to @p msgh->msg_control and @p msgh->msg_controllen.
 *
 * On failure the buffer is freed internally and @p msgh is left unchanged.
 *
 * @param[in]     role     String used for logging to identify the caller.
 * @param[in,out] msgh     Message header to attach the control buffer to.
 * @param[in]     fds      Array of file descriptors to transfer via SCM_RIGHTS.
 * @param[in]     fds_size Total byte size of @p fds (nfds * sizeof(int)).
 *
 * @return Heap-allocated control message buffer on success; caller must free.
 * @return NULL on allocation failure or if CMSG_FIRSTHDR returns NULL.
 */
static char *ar_build_scm_rights(const char * const role, struct msghdr *msgh,
                                   const int *fds, size_t fds_size)
{
    size_t cmsgbuf_len = CMSG_SPACE(fds_size);
    char *cmsgbuf = calloc(1, cmsgbuf_len);
    if (cmsgbuf == NULL) {
        LOG_MSGE(role, "Failed to allocate control msg buffer");
        return NULL;
    }
    msgh->msg_control    = cmsgbuf;
    msgh->msg_controllen = cmsgbuf_len;

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(msgh);
    if (cmsg == NULL) {
        LOG_MSGE(role, "Invalid cmsg");
        free(cmsgbuf);
        return NULL;
    }
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type  = SCM_RIGHTS;
    cmsg->cmsg_len   = CMSG_LEN(fds_size);
    memcpy(CMSG_DATA(cmsg), fds, fds_size);
    return cmsgbuf;
}

/**
 * @brief Send a message to a child client over a UNIX domain socket.
 *
 * Prepares a msghdr with the given @p send_msg as payload and optionally
 * attaches file descriptors via SCM_RIGHTS for:
 *   - OPCODE_SEND_DMABUF: single DMA-BUF FD (msg->dmabuf_fd).
 *   - OPCODE_SEND_KIUMD:  KIUMD FDs from msg->kiumd_fds.
 *
 * Validation rules before send:
 *   - All transferred FDs must be greater than STDERR_FILENO.
 *   - For OPCODE_SEND_KIUMD, @p send_msg->kiumd_counts must be > 0 and less
 *     then MAX_RECEIVED_FDS. @p send_msg->kiumd_fds must be non-NULL.
 *   - If validation fails, this function logs and returns without sending.
 *
 * On error, logs and returns without throwing.
 *
 * @param[in] role     String used for logging to identify the caller ("Service").
 * @param[in] sock     Connected client socket file descriptor.
 * @param[in] send_msg Pointer to the message to send; must not be NULL.
 */
static void ar_server_send_msg(const char * const role, int32_t sock, msg_t* send_msg) {
    //!TODO: Did not consider peer connection disconnected case
    struct msghdr msgh = {.msg_control = NULL, .msg_controllen = 0};
    char *cmsgbuf = NULL;

    if(NULL == send_msg){
        LOG_MSGI(role, "Invalid Parameters");
        return;
    }

    // Msg payload
    struct iovec iov = {
        .iov_base = (void *)send_msg,
        .iov_len  = sizeof(*send_msg),
    };

    msgh.msg_iov = &iov;
    msgh.msg_iovlen = 1;

    LOG_MSGI(role, "Sending opcode %d", send_msg->opcode);

    if(send_msg->opcode == OPCODE_SEND_DMABUF){
        int dmabuf_fd = send_msg->dmabuf_fd;
        if (dmabuf_fd <= STDERR_FILENO) {
            LOG_MSGE(role, "Invalid dmabuf_fd %d, cannot be smaller than %d", dmabuf_fd, STDERR_FILENO + 1);
            return;
        }

        cmsgbuf = ar_build_scm_rights(role, &msgh, &dmabuf_fd, sizeof(dmabuf_fd));
        if (cmsgbuf == NULL)
            return;

        LOG_MSGI(role, "with dmabuf_fd %d dmabuf_token %llu", dmabuf_fd,
                 (unsigned long long)send_msg->dmabuf_token);
    } else if(send_msg->opcode == OPCODE_SEND_KIUMD){
        if (send_msg->kiumd_counts <= 0 || send_msg->kiumd_counts > MAX_RECEIVED_FDS) {
            LOG_MSGE(role, "Invalid kiumd_counts %d, valid range is 1..%d",
                     send_msg->kiumd_counts, MAX_RECEIVED_FDS);
            return;
        }
        if (send_msg->kiumd_fds == NULL) {
            LOG_MSGE(role, "Invalid kiumd_fds NULL with kiumd_counts %d", send_msg->kiumd_counts);
            return;
        }

        for(int i = 0; i < send_msg->kiumd_counts; i++){
            if(send_msg->kiumd_fds[i] <= STDERR_FILENO){
                LOG_MSGE(role, "Invalid fd %d, cannot be smaller than %d", send_msg->kiumd_fds[i], STDERR_FILENO + 1);
                return;
            }
            LOG_MSGI(role,"with kiumd fd %d", send_msg->kiumd_fds[i]);
        }

        size_t size = (size_t)send_msg->kiumd_counts * sizeof(int);
        cmsgbuf = ar_build_scm_rights(role, &msgh, send_msg->kiumd_fds, size);
        if (cmsgbuf == NULL)
            return;
    }

    // If peer connect is closed, it will just return error
    if (sendmsg(sock, &msgh, 0) < 0) {
        LOG_MSGE(role, "Send error %s on sock %d", strerror(errno), sock);
    }

    free(cmsgbuf);
    return;
}

/**
 * @brief Cleanup a disconnected client and maintain the server_fds/client arrays.
 *
 * Closes the client's socket, updates its pair info (marking the
 * SubProcess/Guardian slot as dead if the process no longer exists),
 * and, if both roles in the pair are gone, clears the pair record.
 *
 * The function also compacts the server_fds and clients arrays by moving
 * the last active entry into the removed slot and clearing the last slot.
 *
 * @param[in,out] clients    Array of ar_client_info_t entries parallel to server_fds.
 * @param[in]     client_idx Index in server_fds/clients corresponding to the client.
 */
static void ar_server_client_cleanup(ar_client_info_t* clients, char client_idx){
    ar_pair_info_t* pair = NULL;
    ar_child_type_t role = 0;

    if(NULL == clients || NULL == server_fds){
        LOG_MSGE("Service", "Invalid argument");
        close(server_fds[client_idx].fd);
        server_fds[client_idx].fd = -1;
        return;
    }

    if(server_fds[client_idx].fd == -1){
        LOG_MSGE("Service", "client fd already closed");
        return;
    }

    // Need to close socket first before actual clean up
    close(server_fds[client_idx].fd);
    server_fds[client_idx].fd = -1;

    pair = clients[client_idx].pair;
    role = clients[client_idx].client.role;

    if (pair != NULL) {
        /* Check whether client is dead.
         * !TODO: not working properly here, Couldn't detect process termination ontime. adding usleep will cause other issue
         * usleep(100 * 1000);
         *
         */
        if (kill(clients[client_idx].pid, 0) == -1 && errno == ESRCH) {
            LOG_MSGI("Service", "*************************Client %d with pid %d Died.", client_idx - RESERVE_FDS, pair->child_pids[role]);
            pair->child_pids[role] = -1;
        }

        // If a pair of subProcess/Guardian disconnected, need to perform clean up
        if(pair->child_pids[GUARDIAN] == -1 && pair->child_pids[SUBPROCESS] == -1){
            memset(pair, 0, sizeof(ar_pair_info_t));
            /*
             * With current design we are spawning another pair of Subprocess/Guardian upon service restart. The remaining pair will
             * receive DESTROY msg from service and exit.
             * We should not support spawning new SubProcess/Guardian once the pair process dies. This is conflict with current design.
             *
             * We should support such feature when we only have one pair of Subprocess/Guardian upon cold boot and never exit.
             * But this will introduce extra clean up.
             */
        }

        registered_count--;
    }

    // Move last active entry.
    server_fds[client_idx] = server_fds[server_fds_counts - 1];
    clients[client_idx] = clients[server_fds_counts - 1];
    // Clean the last active entry.
    memset(server_fds + server_fds_counts - 1, 0, sizeof(struct pollfd));
    memset(clients + server_fds_counts - 1, 0, sizeof(ar_client_info_t));

    server_fds_counts--;

    return;
}

/**
 * @brief Accept and manage incoming client connections and registrations.
 *
 * This thread function:
 *   - Creates and binds an abstract AF_UNIX server socket at SOCKET_NAME.
 *   - Listens for incoming connections and accepts them in non-blocking mode.
 *   - Tracks connected clients in the global server_fds[] and a local
 *     clients[] array.
 *   - Receives messages from clients using a two-step dispatch: first recvs
 *     sizeof(ipc_msg_type_t) to determine the message type, then recvs the
 *     remainder into the correct struct (ar_child_t for IPC_MSG_REGISTRATION,
 *     msg_t for IPC_MSG_ACK).
 *   - On IPC_MSG_REGISTRATION: assigns clients to pairs[] entries and
 *     maintains per-pair PID/FD information.
 *   - On IPC_MSG_ACK with OPCODE_FREE_DMABUF_ACK: finds the pending record by
 *     dmabuf_token and posts its semaphore.
 *   - On IPC_MSG_ACK with OPCODE_SEND_KIUMD_ACK: calls sem_post() on
 *     s_pending_kiumd.
 *   - Cleans up clients on disconnect or errors using ar_server_client_cleanup().
 *
 * The function runs an infinite poll() loop and normally does not return.
 *
 * @param[in] args Unused (reserved for future use).
 *
 * @return (void *)-1 on unrecoverable setup error (e.g. socket/bind failure).
 *         Does not return during normal operation.
 */
static void *ar_server_accept_client_connections(void *args){
    int32_t server_sock = 0, ret = 0;
    struct sockaddr_un addr = {0};
    ar_child_t msg = {0};
    msg_t ack_msg = {0};
    ar_client_info_t clients[MAX_POLLFDS] = {0}; // Keep the same as server_fds for easier calculation


    LOG_MSGI("Service", "Listening for connections");
    pthread_setname_np(pthread_self(), "ar_connect");

    server_sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_sock < 0) {
        ret = -errno;
        LOG_MSGE("Service", "Error creating socket %s: error:%s", SOCKET_NAME, strerror(errno));
        return (void*)-1;
    }

    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0'; // abstract socket

    ret = snprintf(&addr.sun_path[1], sizeof(addr.sun_path) - 1, "%s", SOCKET_NAME);
    if (ret < 0 || ret >= (int)sizeof(addr.sun_path)) {
        LOG_MSGE("Service", "snprintf failed %s: error:%s", SOCKET_NAME, strerror(errno));
        return (void*)-1;
    }

    make_nonblocking(server_sock);

    ret = bind(server_sock, (struct sockaddr*)&addr, (socklen_t)sizeof(struct sockaddr_un));
    if (ret < 0) {
        LOG_MSGE("Service", "error:%s: bind failed %s", strerror(errno), addr.sun_path);
        goto close;
    }

    ret = listen(server_sock, MAX_CLIENTS);
    if (ret < 0){
        LOG_MSGE("Service", "error:%s: listen failed %s", strerror(errno), addr.sun_path);
    }

    // Setup poll for service socket
    server_fds[0].fd = server_sock;
    server_fds[0].events = POLLIN;

    while (1) {
        int32_t ready = poll(server_fds, server_fds_counts, -1);
        if (ready < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            LOG_MSGE("Service", "error:%s: poll failed %s", strerror(errno), addr.sun_path);
            break;
        }

        // we are accepting clients
        // Check service socket for new connections
        if (server_fds[0].revents & POLLIN) {
            while (1) {
                socklen_t addrlen = sizeof(addr); // reset for each accept
                int32_t client_sock = accept(server_sock, (struct sockaddr *)&addr, (socklen_t *)&addrlen);
                if(client_sock < 0){
                    if (errno == EAGAIN || errno == EWOULDBLOCK){
                        LOG_MSGI("Service", "No more socket connection");
                        break;
                    }
                    if (errno == EINTR){
                        LOG_MSGI("Service", "Retry accepting new clients");
                        continue;
                    }
                    LOG_MSGE("Service", "accept failed: %s", strerror(errno));
                    break;
                }
                if (server_fds_counts >= MAX_POLLFDS) {
                    msg_t msg = {.opcode = OPCODE_CLIENTS_MAX};
                    ar_server_send_msg("Service", client_sock, &msg); // Tell the client that there are too many connections
                    close(client_sock);
                    LOG_MSGE("Service", "Too many clients, connection refused.");
                    continue;
                }
                make_nonblocking(client_sock);

                struct ucred cred = {0};
                socklen_t len = sizeof(struct ucred);
                if (getsockopt(client_sock, SOL_SOCKET, SO_PEERCRED, &cred, &len) == -1) {
                    LOG_MSGE("Service", "error with getsockopt : fd=%d errno: %s", client_sock, strerror(errno));
                    close(client_sock);
                    continue;
                }
                pthread_mutex_lock(&server_mutex);
                server_fds[server_fds_counts].fd = client_sock;
                server_fds[server_fds_counts].events = POLLIN;

                clients[server_fds_counts].pid = cred.pid;
                clients[server_fds_counts].fd = client_sock;

                LOG_MSGI("Service", "New client connected: idx = %d fd = %d pid %d.", server_fds_counts, client_sock, cred.pid);
                server_fds_counts++;
                if(server_fds_counts == MAX_POLLFDS){
                    LOG_MSGI("Service", "Reached max clients capacity %d", MAX_CLIENTS);
                }
                pthread_mutex_unlock(&server_mutex);
            }
        }

        /* Check client sockets */
        for (uint32_t i = RESERVE_FDS; i < server_fds_counts; i++) {
            if (server_fds[i].revents & POLLIN) {
                while(1){
                    /* Step 1: recv the common header to determine message type.
                     * Both ar_child_t and msg_t start with ipc_msg_type_t as their
                     * first field, so this is always safe regardless of which
                     * struct the client sent.
                     */
                    ipc_msg_type_t type = 0;
                    ssize_t n = recv(server_fds[i].fd, &type, sizeof(ipc_msg_type_t), MSG_WAITALL);
                    if (n > 0) {
                        if (type == IPC_MSG_ACK) {
                            /* Step 2a: recv the remainder of msg_t */
                            size_t expected_ack = sizeof(msg_t) - sizeof(ipc_msg_type_t);
                            ssize_t m = recv(server_fds[i].fd, (char*)&ack_msg + sizeof(ipc_msg_type_t),
                                             expected_ack, MSG_WAITALL);
                            if (m != (ssize_t)expected_ack) {
                                if (m < 0) {
                                    LOG_MSGE("Service", "Failed to recv ACK body: %s", strerror(errno));
                                } else {
                                    LOG_MSGE("Service", "Partial ACK body received: %zd/%zu bytes", m, expected_ack);
                                }
                                continue;
                            }
                            ack_msg.type = type;
                            if (ack_msg.opcode == OPCODE_FREE_DMABUF_ACK) {
                                uint64_t token = ack_msg.dmabuf_token;
                                pthread_mutex_lock(&s_pending_free_mutex);
                                ar_pending_free_ack_t *pending = ar_server_find_pending_free(token);
                                if (pending != NULL) {
                                    sem_post(&pending->ack_sem);
                                    LOG_MSGD("Service", "Received FREE_DMABUF_ACK for dmabuf_token %llu",
                                             (unsigned long long)token);
                                } else {
                                    LOG_MSGE("Service", "Ignoring unknown/late FREE_DMABUF_ACK for token %llu",
                                             (unsigned long long)token);
                                }
                                pthread_mutex_unlock(&s_pending_free_mutex);
                            } else if (ack_msg.opcode == OPCODE_SEND_KIUMD_ACK) {
                                if (ack_msg.kiumd_round != __atomic_load_n(&s_kiumd_round, __ATOMIC_SEQ_CST)) {
                                    LOG_MSGI("Service", "Ignoring stale SEND_KIUMD_ACK for round %u",
                                             ack_msg.kiumd_round);
                                    continue;
                                }
                                LOG_MSGD("Service", "Received OPCODE_SEND_KIUMD_ACK (success=%s)",
                                         ack_msg.ack_success ? "true" : "false");
                                if (!ack_msg.ack_success) {
                                    __atomic_fetch_add(&s_kiumd_ack_failures, 1, __ATOMIC_SEQ_CST);
                                }
                                sem_post(&s_pending_kiumd);
                            } else {
                                LOG_MSGE("Service", "Received unexpected ACK opcode %d", ack_msg.opcode);
                            }
                            continue;
                        } else if (type == IPC_MSG_REGISTRATION) {
                            /* Step 2b: recv the remainder of ar_child_t */
                            size_t expected_reg = sizeof(ar_child_t) - sizeof(ipc_msg_type_t);
                            ssize_t m = recv(server_fds[i].fd, (char*)&msg + sizeof(ipc_msg_type_t),
                                             expected_reg, MSG_WAITALL);
                            if (m != (ssize_t)expected_reg) {
                                if (m < 0) {
                                    LOG_MSGE("Service", "Failed to recv registration body: %s", strerror(errno));
                                } else {
                                    LOG_MSGE("Service", "Partial registration body received: %zd/%zu bytes", m, expected_reg);
                                }
                                continue;
                            }
                            msg.type = type;
                            memcpy(clients + i, &msg, sizeof(ar_child_t));

                            ar_child_type_t role = clients[i].client.role;
                            int64_t pair_id = clients[i].client.pair_id;
                            char    idx = 0;

                            LOG_MSGI("Service", "Client %d has role %s, pair_id %ld, pid %d, sock fd %d", i - RESERVE_FDS,
                                    role?"SubProcess":"Guardian",
                                    pair_id,
                                    clients[i].pid,
                                    clients[i].fd);

                            if(MAX_PAIRS <= 2){
                                /* Simple hack to avoid using for loop */
                                idx = clients[i].client.pair_id % MAX_PAIRS; // Take the mod to make sure pair_index is either 0 or 1.
                                                                             // If idx already occupied by another pair of subProcess/Guardian, take the other index.
                                if(pairs[idx].pair_id != 0 && pairs[idx].pair_id != pair_id){
                                    idx ^= 1; // Toggle the index
                                }
                            }else{
                                /* Support more then 2 pairs */
                                for(; idx < MAX_PAIRS; idx++){
                                    if(pairs[idx].pair_id == 0 || pairs[idx].pair_id == pair_id){
                                        // Find the unoccupied index
                                        break;
                                    }
                                }
                            }
                            // Let client point to the pair and populate the pair buffer.
                            clients[i].pair = pairs + idx;

                            pairs[idx].pair_id = pair_id;
                            pairs[idx].child_pids[role] = clients[i].pid;
                            pairs[idx].child_fds[role] = clients[i].fd;
                            // Store the pair with oldest timeStamp
                            if(pair_id < destroy.pair_id){
                                destroy.pair_id = pair_id;
                                destroy.idx = idx;
                            }
                            /* Increment registered_count and signal after pairs[]/destroy
                             * are fully updated. DESTROY waits on registered_count so it
                             * only fires once destroy.idx is correct for all clients.
                             */
                            pthread_mutex_lock(&server_mutex);
                            registered_count++;
                            pthread_cond_signal(&server_cond);
                            pthread_mutex_unlock(&server_mutex);

                            continue;
                        } else {
                            LOG_MSGE("Service", "Received unknown IPC message type %d", type);
                            continue;
                        }
                        /* end of message type dispatch */
                    } else if (n == 0){
                        LOG_MSGI("Service", "Client %d with fd %d pid %d disconnected, perform clean up", i - RESERVE_FDS, server_fds[i].fd, clients[i].pid);

                        pthread_mutex_lock(&server_mutex);
                        ar_server_client_cleanup(clients, i);

                        i--; // Stay on same index for next iteration
                        pthread_mutex_unlock(&server_mutex);
                        break;
                    }
                    else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            LOG_MSGE("Service", "No more data, continue with next client");
                            break;
                        }
                        else if (errno == EINTR){ // Interrupted; try again
                            LOG_MSGE("Service", "Interrupted, retry with client %d", i - RESERVE_FDS);
                            continue;
                        }
                        else{
                            LOG_MSGE("Service", "Error with recv error %s", strerror(errno));
                            break;
                        }
                    }
                }

                //Handle POLLHUP/POLLERR only if we did not have POLLIN
                continue;
            }

            if (server_fds[i].revents & (POLLHUP | POLLERR)) {

                int32_t soerr = 0;
                socklen_t len = sizeof(soerr);
                if (getsockopt(server_fds[i].fd, SOL_SOCKET, SO_ERROR, &soerr, &len) == 0 && soerr != 0) {
                    LOG_MSGE("Service", "Client %d Received POLLERR soerr %s.", i - RESERVE_FDS, strerror(soerr));
                }
                LOG_MSGE("Service", "Client %d Received POLLHUP|POLLERR, perform clean up.", i - RESERVE_FDS);

                pthread_mutex_lock(&server_mutex);
                ar_server_client_cleanup(clients, i);

                i--; // Stay on same index for next iteration
                pthread_mutex_unlock(&server_mutex);
            }
        }
    }

    // Should never reach here
    for (uint32_t i = 0; i < server_fds_counts; ++i)
        close(server_fds[i].fd);

close:
    close(server_sock);
    return (void*)-1;
}

/**
 * @brief Worker thread processing the server message queue.
 *
 * This thread takes @ref msg_q_mutex to inspect msg_q_head and waits on
 * @ref msg_q_cond when the queue is empty. It releases the mutex while it
 * processes a message and re-takes it to remove the node. For each message
 * at the head of msg_q_head it:
 *   - Calls ar_server_wait_for_clients() to block until the required number
 *     of clients are connected, retrying up to MAX_RETRYS times with a
 *     MAX_CLIENT_CONNECT_WAIT_TIME_NS window each.
 *     OPCODE_DESTROY_CLIENTS waits for MAX_POLLFDS (all pairs); all other
 *     opcodes wait for RESERVE_FDS + CHILD_PROCESS_COUNT (one pair).
 *   - For OPCODE_DESTROY_CLIENTS, if retries are exhausted, DESTROY is skipped
 *     to protect the only surviving pair. Otherwise sends DESTROY to the oldest
 *     pair (smallest pair_id, tracked in @ref destroy) and resets @ref destroy.
 *   - For all other opcodes, if retries are exhausted the message is left at
 *     the head of the queue (not removed) and the worker retries it at once.
 *     The queue is not empty, so the empty-queue wait is skipped and the
 *     worker polls ar_server_wait_for_clients() again.
 *     Otherwise broadcasts to all connected clients using ar_server_send_msg().
 *   - Only removes the node and frees the message after successful processing.
 *
 * This function loops forever and does not return.
 *
 * @param[in] arg Unused (reserved for future use).
 *
 * @return Never returns under normal operation.
 */
static void* msg_q_worker_thread(void* arg){
    LOG_MSGE("Service", "Started msg_q worker thread");

    pthread_setname_np(pthread_self(), "ar_child_msg_q");

    pthread_mutex_lock(&msg_q_mutex);
    while(1){
        /* Wait until there is a message to process. */
        while (ar_list_is_empty(&msg_q_head)) {
            pthread_cond_wait(&msg_q_cond, &msg_q_mutex);
        }

        ar_list_node_t *node = ar_list_get_head(&msg_q_head);
        msg_t * msg = node_to_item(node, msg_t, list_node);
        /* Do NOT remove the node yet - only remove it after successful
         * processing. On failure (no clients), we leave it at the head
         * and retry it through ar_server_wait_for_clients() on the next pass.
         */
        pthread_mutex_unlock(&msg_q_mutex);

        // Process msg
        int32_t opcode = msg->opcode;
        int client_fds[MAX_CLIENTS] = {0};
        uint32_t fds_count = 0;

        if(opcode == OPCODE_DESTROY_CLIENTS){
            /* By the time DESTROY is sent by the service, both pairs
             * (old and new) should be connected to the server.
             * Send DESTROY only to the pair with the smaller pair_id
             * (earlier timestamp), indicating the old pair.
             *
             * Wait for MAX_POLLFDS clients via ar_server_wait_for_clients().
             * If retries are exhausted and both pairs are still not connected,
             * skip DESTROY to avoid killing the only surviving pair.
             *
             * This can happen when SubProcess/Guardian were killed
             * together with the Service, leaving no old pair to reconnect.
             */
            if (!ar_server_wait_for_clients(MAX_POLLFDS, client_fds, &fds_count)) {
                LOG_MSGE("Service", "Less than %d clients connected, skip destroy.", CHILD_PROCESS_COUNT);
            } else {
                LOG_MSGI("Service", "Sending DESTROY to pair_id %ld: Guardian pid %d, SubProcess pid %d",
                         destroy.pair_id,
                         pairs[destroy.idx].child_pids[GUARDIAN],
                         pairs[destroy.idx].child_pids[SUBPROCESS]);
                ar_server_send_msg("Service", pairs[destroy.idx].child_fds[GUARDIAN], msg);
                ar_server_send_msg("Service", pairs[destroy.idx].child_fds[SUBPROCESS], msg);
                memset(pairs + destroy.idx, 0, sizeof(ar_pair_info_t));
                /* Reset destroy so the next DESTROY cycle correctly finds
                 * the oldest pair. Without this, destroy.pair_id retains
                 * the previous value and destroy.idx points to a zeroed
                 * slot, causing the next DESTROY to send to fd 0 (stdin).
                 *
                 * This is defense code, there won't be another DESTROY send
                 * to client in the reset of the service life cycle.
                 */
                destroy.pair_id = INT64_MAX;
                destroy.idx     = 0;
            }
        } else {
            /* For all other opcodes, wait for a full pair (SubProcess +
             * Guardian = CHILD_PROCESS_COUNT) to be connected before
             * broadcasting. Since clients always come in pairs, sending
             * to only one would leave the other without the message.
             * If retries are exhausted, leave the message at the head; the
             * worker retries it at once (polling, see the continue below).
             */
            if (!ar_server_wait_for_clients(RESERVE_FDS + CHILD_PROCESS_COUNT, client_fds, &fds_count)) {
                LOG_MSGE("Service", "No full client pair connected, retrying opcode %d.", opcode);
                pthread_mutex_lock(&msg_q_mutex);
                /* msg is still at the head. Re-acquire the mutex and loop;
                 * the queue is not empty, so the worker calls
                 * ar_server_wait_for_clients() again immediately (polling
                 * retry, up to MAX_RETRYS x MAX_CLIENT_CONNECT_WAIT_TIME_NS
                 * per pass) until a full pair is connected.
                 */
                continue;
            } else {
                for(uint32_t i = 0; i < fds_count; i++)
                    ar_server_send_msg("Service", client_fds[i], msg);
            }
        }
        /* Remove the node only after successful processing.
         * Queue mutation must hold msg_q_mutex because producers
         * concurrently append to msg_q_head.
         */
        pthread_mutex_lock(&msg_q_mutex);
        ar_list_delete(&msg_q_head, node);
        if(msg->kiumd_fds)
            free(msg->kiumd_fds);
        free(msg);
    }

    return NULL;
}

/**
 * @brief Block until both SubProcess and Guardian ACK a previously enqueued
 *        FREE_DMABUF or SEND_KIUMD message.
 *
 * Both opcodes are broadcast to all connected children (SubProcess + Guardian),
 * so this function always waits for CHILD_PROCESS_COUNT ACKs before returning.
 *
 * **FREE_DMABUF**: both children receive a duplicate fd via SCM_RIGHTS and must
 * close their copy before the underlying dmabuf can be fully released. There is
 * no per-ACK success flag; any timeout is logged and the function returns
 * -ETIMEDOUT so the caller can proceed and avoid deadlock.
 *
 * **SEND_KIUMD**: children store KIUMD fds and reply with ack_success=true/false.
 * If all ACKs arrive in time but one or more report failure, -EIO is returned so
 * the caller (audio_smmu_helper_init()) can retry immediately, up to MAX_RETRYS times.
 *
 * SEND_KIUMD reuses its semaphore across calls; each FREE_DMABUF token has
 * its own semaphore, which is destroyed after that token's wait.
 *
 * Each of the CHILD_PROCESS_COUNT waits gets its own full timeout window so a
 * slow first ACK does not consume the second child's budget. On timeout, the
 * loop continues rather than breaking, ensuring every child's ACK slot is waited
 * on and the semaphore count is clean for the next cycle.
 *
 * A final sem_trywait() drain catches ACKs that arrive after their timeout window
 * but before the function returns.
 *
 * Drain scenario accounting (CHILD_PROCESS_COUNT = 2):
 *   Both on time:              acks_received=2, drained=0  → success
 *   One on time, one late:     acks_received=1, drained=1  → -ETIMEDOUT
 *   Both late:                 acks_received=0, drained=2  → -ETIMEDOUT
 *   One crashed, one on time:  acks_received=1, drained=0  → -ETIMEDOUT
 *   Both crashed:              acks_received=0, drained=0  → -ETIMEDOUT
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
int ar_server_wait_ack(ar_child_process_opcodes_t opcode, uint64_t dmabuf_token)
{
    sem_t *sem;
    ar_pending_free_ack_t *pending = NULL;
    const char *opcode_name;
    char ctx[CHILD_ACK_CTX_SIZE] = "";

    if (opcode == OPCODE_SEND_KIUMD) {
        sem = &s_pending_kiumd;
        opcode_name = "SEND_KIUMD";
    } else if (opcode == OPCODE_FREE_DMABUF) {
        if (dmabuf_token == 0) {
            LOG_MSGE("Service", "wait_ack: zero dmabuf_token");
            return -EINVAL;
        }
        pthread_mutex_lock(&s_pending_free_mutex);
        pending = ar_server_find_pending_free(dmabuf_token);
        pthread_mutex_unlock(&s_pending_free_mutex);
        if (pending == NULL) {
            LOG_MSGE("Service", "wait_ack: no pending FREE for token %llu",
                     (unsigned long long)dmabuf_token);
            return -EINVAL;
        }
        sem = &pending->ack_sem;
        opcode_name = "FREE_DMABUF";
        snprintf(ctx, sizeof(ctx), " for dmabuf_token %llu",
                 (unsigned long long)dmabuf_token);
    } else {
        LOG_MSGE("Service", "wait_ack: unsupported opcode %d", opcode);
        return -EINVAL;
    }
    /* Wait for one ACK per child (SubProcess + Guardian = CHILD_PROCESS_COUNT).
     * Each iteration gets a fresh timeout so a slow first ACK does not eat into
     * the budget of the second. On timeout, timed_out is set but the loop
     * continues rather than breaking, so every child's ACK slot is waited on
     * and the semaphore count is clean for the next cycle.
     */
    int acks_received = 0;
    bool timed_out = false;
    for (int n = 0; n < CHILD_PROCESS_COUNT; n++) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += CHILD_ACK_TIMEOUT_NS;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec  += 1;
            ts.tv_nsec -= 1000000000L;
        }

        int rc = sem_timedwait(sem, &ts);
        if (rc != 0) {
            LOG_MSGE("Service", "Timeout waiting for %s_ACK %d/%d%s",
                     opcode_name, n + 1, CHILD_PROCESS_COUNT, ctx);
            timed_out = true;
            /* Do NOT break - continue waiting for remaining children so their
             * ACKs are consumed here and do not corrupt the semaphore count
             * for the next cycle.
             */
            continue;
        }
        acks_received++;
        LOG_MSGI("Service", "Received %s_ACK %d/%d%s",
                 opcode_name, n + 1, CHILD_PROCESS_COUNT, ctx);
    }

    /* Drain and remove this token while excluding concurrent ACK lookup/post. */
    int drained = 0;
    if (opcode == OPCODE_FREE_DMABUF) {
        pthread_mutex_lock(&s_pending_free_mutex);
        drained = sem_drain(sem);
        ar_server_remove_pending_free(pending);
        pthread_mutex_unlock(&s_pending_free_mutex);
        sem_destroy(&pending->ack_sem);
        free(pending);
    } else {
        drained = sem_drain(sem);
    }
    if (drained > 0) {
        LOG_MSGI("Service", "Drained %d late %s_ACK(s)%s", drained, opcode_name, ctx);
    }
    /* SEND_KIUMD only: collect and reset the per-round failure counter. */
    int failures = 0;
    if (opcode == OPCODE_SEND_KIUMD) {
        failures = __atomic_exchange_n(&s_kiumd_ack_failures, 0, __ATOMIC_SEQ_CST);
    }

    if (timed_out) {
        LOG_MSGE("Service", "Received %d/%d %s_ACKs on time%s (%d total including late, %d failure ACKs), proceeding anyway",
                 acks_received, CHILD_PROCESS_COUNT, opcode_name, ctx,
                 acks_received + drained, failures);
        return -ETIMEDOUT;
    }

    if (failures > 0) {
        LOG_MSGE("Service", "Received all %s_ACKs%s but %d reported failure",
                 opcode_name, ctx, failures);
        return -EIO;
    }

    LOG_MSGI("Service", "All %d %s_ACKs received%s", CHILD_PROCESS_COUNT, opcode_name, ctx);
    return 0;
}

/*
 * Drain stale ACKs before enqueuing a new SEND_KIUMD round. Its semaphore is
 * shared across rounds; FREE_DMABUF uses a fresh semaphore for each token.
 */
static void ar_server_reset_ack_state(ar_child_process_opcodes_t opcode)
{
    if (opcode == OPCODE_SEND_KIUMD) {
        int drained = sem_drain(&s_pending_kiumd);
        if (drained > 0) {
            LOG_MSGI("Service", "Reset SEND_KIUMD ACK state: drained %d stale/late ACK(s) from previous round(s)", drained);
        }
        __atomic_store_n(&s_kiumd_ack_failures, 0, __ATOMIC_SEQ_CST);
    }
}

/**
 * @brief Enqueue a message to be sent to connected child processes.
 *
 * Allocates and initializes a msg_t from the provided parameters and
 * appends it to the tail of the global message queue (msg_q_head). A
 * worker thread will later dequeue and send it to clients.
 *
 * For OPCODE_SEND_KIUMD, @p kiumd_fds must point to a buffer of at least
 * @p kiumd_counts ints; ownership of this pointer is transferred to the
 * message queue and it will be freed by the worker thread. This function also
 * resets stale SEND_KIUMD ACK bookkeeping before enqueuing.
 *
 * @param[in] opcode       Operation code to send to clients.
 * @param[in] dmabuf_token Unique DMA-BUF mapping token; used for SEND/FREE_DMABUF.
 *                         Pass 0 for OPCODE_SEND_KIUMD.
 * @param[in] kiumd_fds    Pointer to array of KIUMD FDs (may be NULL if not used).
 * @param[in] kiumd_counts Number of KIUMD FDs in @p kiumd_fds.
 * @param[in] dmabuf_fd    DMABUF FD; transferred via SCM_RIGHTS on SEND_DMABUF, 0 otherwise.
 *
 * @retval AR_EOK          Message successfully enqueued.
 * @retval AR_ENORESOURCE  Memory allocation for the message failed.
 */
int ar_server_add_to_msg_q(ar_child_process_opcodes_t opcode, uint64_t dmabuf_token, int* kiumd_fds, int kiumd_counts, int32_t dmabuf_fd){
    if (opcode == OPCODE_SEND_KIUMD) {
        ar_server_reset_ack_state(opcode);
    }
    if (opcode == OPCODE_FREE_DMABUF && dmabuf_token == 0) {
        return AR_EBADPARAM;
    }

    msg_t *msg = malloc(sizeof(msg_t));
    if (!msg) {
        LOG_MSGE("Service", "Unable to allocate memory");
        return AR_ENORESOURCE;
    }
    memset(msg, 0, sizeof(msg_t));

    if (opcode == OPCODE_FREE_DMABUF) {
        ar_pending_free_ack_t *pending = calloc(1, sizeof(*pending));
        if (pending == NULL) {
            free(msg);
            return AR_ENORESOURCE;
        }
        if (sem_init(&pending->ack_sem, 0, 0) != 0) {
            free(pending);
            free(msg);
            return AR_ENORESOURCE;
        }
        pending->token = dmabuf_token;
        pthread_mutex_lock(&s_pending_free_mutex);
        pending->next = s_pending_free_head;
        s_pending_free_head = pending;
        pthread_mutex_unlock(&s_pending_free_mutex);
    }

    msg->opcode       = opcode;
    msg->dmabuf_token = dmabuf_token;
    msg->dmabuf_fd    = dmabuf_fd;
    msg->kiumd_fds    = kiumd_fds;
    msg->kiumd_counts = kiumd_counts;
    if (opcode == OPCODE_SEND_KIUMD) {
        msg->kiumd_round = __atomic_add_fetch(&s_kiumd_round, 1, __ATOMIC_SEQ_CST);
	}

    ar_list_init_node(&msg->list_node);
    pthread_mutex_lock(&msg_q_mutex);
    ar_list_add_tail(&msg_q_head, &msg->list_node);
    LOG_MSGD("Service", "[DEBUG] Enqueued opcode %d", opcode);
    pthread_cond_signal(&msg_q_cond);
    pthread_mutex_unlock(&msg_q_mutex);

    return AR_EOK;
}

/**
 * @brief Test helper thread that periodically enqueues KEEP_ALIVE messages.
 *
 * This function continuously sends batches of OPCODE_KEEP_ALIVE messages
 * to the message queue for stress/concurrency testing of the queue and
 * worker thread. Intended for development/debug; not typically enabled
 * in production.
 */
void test(void){

    pthread_setname_np(pthread_self(), "ar_keep_alive");
    int count = 0;
    while(1){
        for(int i = 0; i < 128; i++){
            // Send 128 at a time for concurrent testing.
            LOG_MSGI("Service", "Start sending alive message count %d", count++);
            ar_server_add_to_msg_q(OPCODE_KEEP_ALIVE, 0, NULL, 0, 0);
        }

        sleep(1);
    }
}

/**
 * @brief Start the child service infrastructure and initial SubProcess.
 *
 * This function:
 *   - Generates a unique @p pair_id based on CLOCK_MONOTONIC time.
 *   - Forks a SubProcess, which detaches into its own session and runs
 *     ar_child_process("SubProcess", pair_id).
 *   - In the parent (service) process, creates:
 *       - A thread to accept and manage client connections
 *         (ar_server_accept_client_connections()).
 *       - A message-queue worker thread (msg_q_worker_thread()).
 *     (An additional test thread can be created for KEEP_ALIVE testing.)
 *
 * The function returns immediately after starting the threads; it does not
 * block on their completion.
 */
void ar_start_child_service(void) {
    pthread_t accept_clients_thread;
    //pthread_t test_thread;
    pthread_t msg_q_thread;
    int32_t subprocess_pid = 0;
    struct timespec ts = {0};
    int64_t pair_id = 0;

    /* Must be called before any ar_server_add_to_msg_q(). AWE's msg_q_head is
     * a static list_declare and needs no runtime init; AR requires explicit
     * initialization here. */
    ar_list_init(&msg_q_head, NULL, NULL);
    sem_init(&s_pending_kiumd, 0, 0);

    /* Use precision nano second time for pair_id to avoid duplicate pair_id. */
    clock_gettime(CLOCK_MONOTONIC, &ts);
    pair_id = ((int64_t)ts.tv_sec * 1000000000LL) + (int64_t)ts.tv_nsec;
    LOG_MSGI("Service", "pair_id %ld", pair_id);

    subprocess_pid = fork();
    if (subprocess_pid == 0) {
        // Create new session, detach from terminal
        if(setsid() == -1) {
            LOG_MSGE("SubProcess", "setsid() failed: %s", strerror(errno));
            exit(1);
        }
        signal(SIGHUP, SIG_IGN);

        ar_child_process("SubProcess", pair_id);
        exit(0);
    }

    pthread_create(&accept_clients_thread, NULL, (void *)ar_server_accept_client_connections, NULL);

    pthread_create(&msg_q_thread, NULL, (void *)msg_q_worker_thread, NULL);

    //pthread_create(&test_thread, NULL, (void*)test, NULL);

    return;

}

#endif /* !__QNX__ */
