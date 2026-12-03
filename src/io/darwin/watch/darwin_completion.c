/**
 * @file src/io/darwin/watch/darwin_completion.c
 * @brief Darwin/kqueue completion helpers and request finalization.
 *
 * @details
 * Darwin readiness events often require a follow-up nonblocking syscall to
 * produce the final read/write/accept result. This file translates kqueue events
 * into request results, manages copied owned-buffer payloads, and wakes parked
 * tasks through the common reinjection path.
 *
 * @copyright Copyright 2026 Feralthedogg
 *
 * @par License
 * SPDX-License-Identifier: Apache-2.0
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 * See LICENSE.
 */

#include "io/darwin/runtime_io_watch_darwin_internal.h"
#include <sys/ioctl.h>

/** @brief Convert a kevent filter/flags pair into poll-style revents. */
short llam_darwin_poll_revents(const struct kevent *event) {
    short revents = 0;

    if (event->filter == EVFILT_READ) {
        revents |= POLLIN;
    } else if (event->filter == EVFILT_WRITE) {
        revents |= POLLOUT;
    }
    if ((event->flags & EV_EOF) != 0U) {
        revents |= POLLHUP;
    }
    if ((event->flags & EV_ERROR) != 0U) {
        revents |= POLLERR;
    }
    return revents;
}

/**
 * @brief Complete one Darwin I/O request and wake its task.
 *
 * @param node              Node that observed the completion.
 * @param req               Completed request.
 * @param res               Result value, or negative errno.
 * @param decrement_pending Whether pending_ops should be decremented.
 */
void llam_io_complete_req(llam_node_t *node, llam_io_req_t *req, int res, bool decrement_pending) {
    llam_io_abort_reason_t abort_reason;
    llam_runtime_t *rt;
    llam_wait_reason_t wake_reason = LLAM_WAIT_IO;
    unsigned inflight_owner = UINT_MAX;
    unsigned completion_owner = UINT_MAX;
    unsigned wait_mode;

    if (!llam_io_completion_begin(node, req, decrement_pending)) {
        return;
    }
    rt = req->owner_runtime;
    wait_mode = atomic_load_explicit(&req->wait_mode, memory_order_acquire);
    if (wait_mode == LLAM_IO_WAIT_MODE_INFLIGHT) {
        /*
         * Balance the in-flight owner counter established by submission.  The
         * exchanged owner is also the authoritative completion target because
         * dynamic shard rehome can update req->owner_shard concurrently after
         * transferring this atomic owner.
         */
        inflight_owner = atomic_exchange_explicit(&req->inflight_owner_shard, UINT_MAX, memory_order_acq_rel);
        if (inflight_owner < rt->active_shards) {
            llam_shard_note_inflight_io_waiter(rt, inflight_owner, -1);
            completion_owner = inflight_owner;
        }
    } else {
        atomic_store_explicit(&req->inflight_owner_shard, UINT_MAX, memory_order_release);
        completion_owner = atomic_load_explicit(&req->owner_shard,
                                                memory_order_acquire);
    }
    abort_reason = (llam_io_abort_reason_t)atomic_exchange(&req->abort_reason, LLAM_IO_ABORT_NONE);
    atomic_store(&req->wait_mode, LLAM_IO_WAIT_MODE_NONE);
    if (atomic_load_explicit(&req->cancel_queued, memory_order_acquire) != 0U) {
        /*
         * A real kevent can win the race against a queued cancel control.  Drop
         * that stale control before waking the task; after reinjection the task
         * may release the request storage, and the later control pass must not
         * dereference it.
         */
        pthread_mutex_lock(&node->watch_lock);
        (void)llam_drop_node_control_locked(node, LLAM_IO_CONTROL_REQ_CANCEL, req);
        pthread_mutex_unlock(&node->watch_lock);
    }
    atomic_store(&req->cancel_queued, 0U);
    req->poll_watch = NULL;
    req->accept_watch = NULL;
    req->recv_watch = NULL;

    if (res >= 0) {
        req->result = req->kind == LLAM_IO_KIND_POLL ? (res != 0 ? 1 : 0) : res;
        req->error_code = 0;
        req->poll_revents = req->kind == LLAM_IO_KIND_POLL ? (short)res : 0;
        if (req->owned_buffer != NULL && req->kind == LLAM_IO_KIND_READ) {
            req->owned_buffer->size = (size_t)res;
        }
    } else if (res == -ECANCELED && abort_reason != LLAM_IO_ABORT_NONE) {
        llam_io_set_abort_result(req, abort_reason);
        wake_reason = llam_io_abort_wait_reason(abort_reason);
    } else {
        req->result = -1;
        req->error_code = -res;
        req->poll_revents = 0;
    }

    if (completion_owner < rt->active_shards) {
        llam_shard_t *shard = &rt->shards[completion_owner];
        uint64_t now_ns = llam_now_ns();

        pthread_mutex_lock(&shard->lock);
        if (wake_reason == LLAM_WAIT_CANCEL) {
            shard->metrics.cancel_wakes += 1U;
        } else if (wake_reason == LLAM_WAIT_TIMEOUT) {
            shard->metrics.timeout_wakes += 1U;
        }
        if (now_ns >= req->submit_ts_ns) {
            shard->metrics.io_completion_latency_ns += now_ns - req->submit_ts_ns;
            shard->metrics.io_completion_samples += 1U;
        }
        pthread_mutex_unlock(&shard->lock);
    }

    llam_reinject_task_on_shard(rt,
                              req->task,
                              completion_owner,
                              true,
                              LLAM_TRACE_IO_COMPLETE,
                              wake_reason);
}

/** @brief Drain deferred accept completions outside watch locks. */
void llam_darwin_complete_accept_completions(llam_node_t *node, llam_darwin_accept_completion_t *head) {
    while (head != NULL) {
        llam_darwin_accept_completion_t *next = head->next;

        llam_io_complete_req(node, head->req, head->result, false);
        free(head);
        head = next;
    }
}

/*
 * The socket mode belongs to the underlying socket, including dup aliases.
 * Guard mode inspection, any temporary change, the syscall, and restoration
 * together, including against LLAM's close/reuse boundary. Always release
 * before taking a watch lock or waiting for readiness.
 */

static int llam_darwin_socket_mode(int fd, int nonblocking) {
    int rc;
    do {
        rc = ioctl(fd, FIONBIO, &nonblocking);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

/* Returns 1 with a prepared scope, 0 for a declined non-socket, -1 on error. */
int llam_darwin_fd_begin(int fd, bool socket_only, llam_darwin_fd_mode_t *mode) {
    int type;
    socklen_t length = sizeof(type);
    int saved_errno = errno;

    *mode = (llam_darwin_fd_mode_t){0};
    llam_fd_watch_lifecycle_lock();
    mode->socket = getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) == 0;
    if (!mode->socket) {
        int probe_error = errno;
        llam_fd_watch_lifecycle_unlock();
        errno = probe_error;
        if (errno != ENOTSOCK) {
            return -1;
        }
        if (socket_only) {
            return 0;
        }
        errno = saved_errno;
    }
    mode->saved_flags = fcntl(fd, F_GETFL, 0);
    if (mode->saved_flags >= 0) {
        if ((mode->saved_flags & O_NONBLOCK) != 0) {
            return 1;
        }
        int rc = mode->socket ? llam_darwin_socket_mode(fd, 1)
                              : fcntl(fd, F_SETFL, mode->saved_flags | O_NONBLOCK);
        if (rc == 0) {
            mode->restore = true;
            return 1;
        }
    }
    llam_darwin_fd_end(fd, mode);
    return -1;
}

void llam_darwin_fd_end(int fd, const llam_darwin_fd_mode_t *mode) {
    int saved_errno = errno;
    if (mode->restore) {
        if (mode->socket) {
            /* Restore only O_NONBLOCK. The socket can record other status
             * flags as a result of the I/O itself. */
            (void)llam_darwin_socket_mode(fd, 0);
        } else {
            (void)fcntl(fd, F_SETFL, mode->saved_flags);
        }
    }
    if (mode->socket) {
        llam_fd_watch_lifecycle_unlock();
    }
    errno = saved_errno;
}

/**
 * @brief Assign bytes to an owned-buffer request result.
 *
 * @param req            Request with an owned buffer.
 * @param data           Source bytes when copying.
 * @param size           Valid byte count.
 * @param owned_data     Optional heap buffer whose ownership should transfer.
 * @param owned_capacity Capacity of @p owned_data.
 * @return true on success.
 */
bool llam_darwin_assign_owned_buffer(llam_io_req_t *req,
                                          const unsigned char *data,
                                          size_t size,
                                          unsigned char *owned_data,
                                          size_t owned_capacity) {
    llam_io_buffer_t *buffer;

    if (req == NULL || req->owned_buffer == NULL) {
        return false;
    }
    buffer = req->owned_buffer;
    if (buffer->external_storage && buffer->data != NULL) {
        free(buffer->data);
        buffer->external_storage = false;
    }
    buffer->provided_storage = false;
    buffer->provided_bid = 0U;
    if (owned_data != NULL) {
        // The caller already allocated/copied payload memory; transfer it into
        // the public owned-buffer wrapper.
        buffer->data = owned_data;
        buffer->capacity = owned_capacity;
        buffer->external_storage = true;
    } else if (size <= buffer->inline_capacity) {
        if (size > 0U && data != NULL) {
            memcpy(buffer->inline_data, data, size);
        }
        buffer->data = buffer->inline_data;
        buffer->capacity = buffer->inline_capacity;
        buffer->external_storage = false;
    } else {
        buffer->data = malloc(size);
        if (buffer->data == NULL) {
            buffer->data = buffer->inline_data;
            buffer->capacity = buffer->inline_capacity;
            buffer->external_storage = false;
            return false;
        }
        memcpy(buffer->data, data, size);
        buffer->capacity = size;
        buffer->external_storage = true;
    }
    buffer->size = size;
    return true;
}

static ssize_t llam_darwin_req_nonblocking_call(const llam_io_req_t *req) {
    switch (req->kind) {
    case LLAM_IO_KIND_READ:
        return req->use_recv_op ? recv(req->fd, req->buf, req->count, req->recv_flags)
                                : read(req->fd, req->buf, req->count);
    case LLAM_IO_KIND_WRITE:
        return write(req->fd, req->buf, req->count);
    case LLAM_IO_KIND_ACCEPT:
        return accept(req->fd, req->addr, req->addrlen);
    case LLAM_IO_KIND_CONNECT:
        return connect(req->fd, req->addr, req->addr_len);
    default:
        errno = EOPNOTSUPP;
        return -1;
    }
}

/* One syscall attempt; no socket mode is held across a readiness wait. */
ssize_t llam_darwin_io_attempt(const llam_io_req_t *req) {
    llam_darwin_fd_mode_t mode;
    if (llam_darwin_fd_begin(req->fd, false, &mode) < 0) {
        return -1;
    }
    ssize_t result = llam_darwin_req_nonblocking_call(req);
    llam_darwin_fd_end(req->fd, &mode);
    return result;
}

/**
 * @brief Complete a Darwin request or ask kqueue to rearm it.
 * @return 1 completed, 0 would block, -1 hard error.
 */
int llam_darwin_try_req_syscall(llam_io_req_t *req, int *result_out) {
    ssize_t result;

    if (req == NULL || result_out == NULL) {
        errno = EINVAL;
        return -1;
    }
    do {
        result = llam_darwin_io_attempt(req);
    } while (result < 0 && errno == EINTR);

    if (result >= 0) {
        *result_out = (int)result;
        return 1;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK ||
        (req->kind == LLAM_IO_KIND_CONNECT && (errno == EINPROGRESS || errno == EALREADY))) {
        return 0;
    }
    if (req->kind == LLAM_IO_KIND_CONNECT && errno == EISCONN) {
        *result_out = 0;
        return 1;
    }
    *result_out = -errno;
    return -1;
}
