/**
 * @file src/io/api/datagram.c
 * @brief Public datagram send/receive wrappers.
 *
 * @details
 * Datagram APIs use the same user-facing model as the stream APIs: unmanaged
 * callers delegate to platform socket calls, while managed tasks use
 * nonblocking operations and park when I/O must wait for readiness.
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

#include "io/runtime_io_api_internal.h"

#include <limits.h>
#if LLAM_PLATFORM_POSIX
#include <poll.h>
#endif

#ifndef POLLIN
#define POLLIN 0x0001
#endif
#ifndef POLLOUT
#define POLLOUT 0x0004
#endif

static size_t llam_datagram_owned_count_max(void) {
#if LLAM_PLATFORM_DARWIN
    return (size_t)INT_MAX;
#elif LLAM_RUNTIME_BACKEND_LINUX
    return (size_t)UINT_MAX;
#elif LLAM_RUNTIME_BACKEND_WINDOWS
    return (size_t)INT_MAX;
#else
#ifdef SSIZE_MAX
    return (size_t)SSIZE_MAX;
#else
    return SIZE_MAX >> 1U;
#endif
#endif
}

static int llam_datagram_validate_addr_pair(const struct sockaddr *addr, const socklen_t *addrlen) {
    if ((addr == NULL) != (addrlen == NULL)) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static ssize_t llam_platform_recvfrom_fd(llam_fd_t fd,
                                         void *buf,
                                         size_t count,
                                         int flags,
                                         struct sockaddr *src_addr,
                                         socklen_t *addrlen) {
    if (buf == NULL && count != 0U) {
        errno = EINVAL;
        return -1;
    }
    if (llam_datagram_validate_addr_pair(src_addr, addrlen) != 0) {
        return -1;
    }
#if LLAM_RUNTIME_BACKEND_WINDOWS
    if (count > (size_t)INT_MAX) {
        errno = EINVAL;
        return -1;
    }
    {
        int native_len = addrlen != NULL ? (int)*addrlen : 0;
        int rc = recvfrom(fd,
                          (char *)buf,
                          (int)count,
                          flags,
                          src_addr,
                          addrlen != NULL ? &native_len : NULL);

        if (rc < 0) {
            errno = llam_windows_wsa_error_to_errno(WSAGetLastError());
            return -1;
        }
        if (addrlen != NULL) {
            *addrlen = (socklen_t)native_len;
        }
        return (ssize_t)rc;
    }
#else
    return recvfrom(fd, buf, count, flags, src_addr, addrlen);
#endif
}

static ssize_t llam_platform_sendto_fd(llam_fd_t fd,
                                       const void *buf,
                                       size_t count,
                                       int flags,
                                       const struct sockaddr *dst_addr,
                                       socklen_t addrlen) {
    if (buf == NULL && count != 0U) {
        errno = EINVAL;
        return -1;
    }
    if (dst_addr == NULL && addrlen != 0U) {
        errno = EINVAL;
        return -1;
    }
#if LLAM_RUNTIME_BACKEND_WINDOWS
    if (count > (size_t)INT_MAX || addrlen > (socklen_t)INT_MAX) {
        errno = EINVAL;
        return -1;
    }
    {
        int rc = dst_addr != NULL
                     ? sendto(fd, (const char *)buf, (int)count, flags, dst_addr, (int)addrlen)
                     : send(fd, (const char *)buf, (int)count, flags);

        if (rc < 0) {
            errno = llam_windows_wsa_error_to_errno(WSAGetLastError());
            return -1;
        }
        return (ssize_t)rc;
    }
#else
    if (dst_addr != NULL) {
        return sendto(fd, buf, count, flags, dst_addr, addrlen);
    }
    return send(fd, buf, count, flags);
#endif
}

static int llam_datagram_prepare_managed(int *flags) {
    (void)flags;
#if LLAM_RUNTIME_BACKEND_WINDOWS
    return 0; /* Each attempt establishes mode at the close boundary. */
#elif defined(MSG_DONTWAIT)
    *flags |= MSG_DONTWAIT;
    return 0;
#else
    errno = ENOTSUP;
    return -1;
#endif
}

#if LLAM_RUNTIME_BACKEND_WINDOWS
static int llam_windows_datagram_begin(llam_fd_t fd) {
    llam_fd_watch_lifecycle_lock();
    /* Do not trust the optional stream cache for a recycled native SOCKET. */
    int rc = llam_windows_ensure_socket_nonblocking(fd, false);
    if (rc > 0) return 0;
    int error = rc == 0 ? ENOTSOCK : errno;
    llam_fd_watch_lifecycle_unlock();
    errno = error;
    return -1;
}
#endif

static ssize_t llam_datagram_send_attempt(llam_fd_t fd,
                                          const void *buf,
                                          size_t count,
                                          int flags,
                                          const struct sockaddr *dst_addr,
                                          socklen_t addrlen) {
#if LLAM_RUNTIME_BACKEND_KQUEUE
    llam_darwin_fd_mode_t mode;
    if (llam_darwin_fd_begin(fd, true, &mode) <= 0) {
        return -1;
    }
    ssize_t result = llam_platform_sendto_fd(fd, buf, count, flags, dst_addr, addrlen);
    llam_darwin_fd_end(fd, &mode);
    return result;
#elif LLAM_RUNTIME_BACKEND_WINDOWS
    if (llam_windows_datagram_begin(fd) != 0) return -1;
    ssize_t result = llam_platform_sendto_fd(fd, buf, count, flags, dst_addr, addrlen);
    llam_fd_watch_lifecycle_unlock();
    return result;
#else
    return llam_platform_sendto_fd(fd, buf, count, flags, dst_addr, addrlen);
#endif
}

static ssize_t llam_datagram_recv_nonblocking(llam_fd_t fd, void *buf, size_t count, int flags,
                                              struct sockaddr *addr, socklen_t *addrlen) {
#if LLAM_RUNTIME_BACKEND_WINDOWS
    if (llam_windows_datagram_begin(fd) != 0) return -1;
    ssize_t result = llam_platform_recvfrom_fd(fd, buf, count, flags, addr, addrlen);
    llam_fd_watch_lifecycle_unlock();
    return result;
#else
    return llam_platform_recvfrom_fd(fd, buf, count, flags, addr, addrlen);
#endif
}

/* Keep the caller's address output intact across errors and retries. */
static ssize_t llam_datagram_recv_attempt(llam_fd_t fd,
                                          void *buf,
                                          size_t count,
                                          int flags,
                                          struct sockaddr *src_addr,
                                          socklen_t *addrlen) {
    if (src_addr == NULL) {
        return llam_datagram_recv_nonblocking(fd, buf, count, flags, NULL, NULL);
    }
    struct sockaddr_storage address = {0};
    size_t capacity = (size_t)*addrlen;
    socklen_t length = (socklen_t)(capacity < sizeof(address) ? capacity : sizeof(address));
    ssize_t result = llam_datagram_recv_nonblocking(fd, buf, count, flags,
                                                    (struct sockaddr *)&address, &length);
    if (result >= 0) {
        size_t copy = (size_t)length < capacity ? (size_t)length : capacity;
        if (copy > sizeof(address)) {
            copy = sizeof(address);
        }
        memcpy(src_addr, &address, copy);
        *addrlen = length;
    }
    return result;
}

static int llam_datagram_wait(llam_fd_t fd, short events) {
    llam_task_safepoint();
    llam_task_t *task = g_llam_tls_task;
    if (atomic_load_explicit(&task->owner_runtime->stop_requested, memory_order_acquire) ||
        llam_task_cancel_token_is_cancelled(task)) {
        errno = ECANCELED;
        return -1;
    }
    uint64_t deadline = llam_task_request_deadline(task);
    if (deadline != 0U && llam_deadline_passed(deadline)) {
        errno = ETIMEDOUT;
        return -1;
    }
    short revents = 0;
    if (llam_poll_fd(fd, events, -1, &revents) < 0) return -1;
    if ((revents & POLLNVAL) == 0) return 0;
    errno = EBADF;
    return -1;
}

ssize_t llam_recvfrom(llam_fd_t fd,
                      void *buf,
                      size_t count,
                      int flags,
                      struct sockaddr *src_addr,
                      socklen_t *addrlen) {
    LLAM_NATIVE_API_GUARD(-1);

    if ((buf == NULL && count != 0U) ||
        llam_datagram_validate_addr_pair(src_addr, addrlen) != 0) {
        errno = EINVAL;
        return -1;
    }
#if LLAM_RUNTIME_BACKEND_WINDOWS
    if (count > (size_t)INT_MAX || (addrlen != NULL && (uintmax_t)*addrlen > INT_MAX)) {
        errno = EINVAL;
        return -1;
    }
#endif
    llam_task_safepoint();
    if (g_llam_tls_task == NULL || g_llam_tls_shard == NULL) {
        return llam_platform_recvfrom_fd(fd, buf, count, flags, src_addr, addrlen);
    }
    if (llam_datagram_prepare_managed(&flags) != 0) {
        return -1;
    }
    for (;;) {
        ssize_t nread = llam_datagram_recv_attempt(fd, buf, count, flags, src_addr, addrlen);

        if (nread >= 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
            return nread;
        }
        if (errno != EINTR && llam_datagram_wait(fd, POLLIN) < 0) {
            return -1;
        }
    }
}

ssize_t llam_sendto(llam_fd_t fd,
                    const void *buf,
                    size_t count,
                    int flags,
                    const struct sockaddr *dst_addr,
                    socklen_t addrlen) {
    LLAM_NATIVE_API_GUARD(-1);

    if ((buf == NULL && count != 0U) || (dst_addr == NULL && addrlen != 0U)) {
        errno = EINVAL;
        return -1;
    }
#if LLAM_RUNTIME_BACKEND_WINDOWS
    if (count > (size_t)INT_MAX || (uintmax_t)addrlen > INT_MAX) {
        errno = EINVAL;
        return -1;
    }
#endif
    llam_task_safepoint();
    if (g_llam_tls_task == NULL || g_llam_tls_shard == NULL) {
        return llam_platform_sendto_fd(fd, buf, count, flags, dst_addr, addrlen);
    }
    if (llam_datagram_prepare_managed(&flags) != 0) {
        return -1;
    }
    for (;;) {
        ssize_t nwritten = llam_datagram_send_attempt(fd, buf, count, flags, dst_addr, addrlen);

        if (nwritten >= 0) {
            llam_maybe_handoff_after_socket_write(fd, (size_t)nwritten, true);
            return nwritten;
        }
        if (errno == EINTR) {
            continue;
        }
        if ((errno != EAGAIN && errno != EWOULDBLOCK) ||
            llam_datagram_wait(fd, POLLOUT) < 0) {
            return -1;
        }
    }
}

ssize_t llam_recvfrom_owned(llam_fd_t fd,
                            size_t max_count,
                            int flags,
                            struct sockaddr *src_addr,
                            socklen_t *addrlen,
                            llam_io_buffer_t **out) {
    if (LLAM_UNLIKELY(llam_native_domain_blocked())) {
        if (out != NULL) *out = NULL;
        errno = ENOTSUP;
        return -1;
    }

    llam_io_buffer_t *buffer;
    llam_io_buffer_t *public_handle;
    ssize_t nread;
    int saved_errno;

    if (out == NULL) {
        errno = EINVAL;
        return -1;
    }
    *out = NULL;
    if (llam_datagram_validate_addr_pair(src_addr, addrlen) != 0) {
        return -1;
    }
    if (max_count > llam_datagram_owned_count_max()) {
        errno = EINVAL;
        return -1;
    }
    if (max_count == 0U) {
        return 0;
    }
    buffer = llam_io_buffer_alloc_detached(max_count, 0U, 0U);
    if (buffer == NULL) {
        return -1;
    }
    nread = llam_recvfrom(fd, buffer->data, max_count, flags, src_addr, addrlen);
    if (nread <= 0) {
        saved_errno = errno;
        llam_io_buffer_release_raw(buffer);
        if (nread < 0) {
            errno = saved_errno;
        }
        return nread;
    }
    buffer->size = (size_t)nread;
    public_handle = llam_io_buffer_public_handle(buffer);
    if (public_handle == NULL) {
        llam_io_buffer_release_raw(buffer);
        errno = ENOMEM;
        return -1;
    }
    *out = public_handle;
    return nread;
}
