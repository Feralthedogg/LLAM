/**
 * @file tests/test_connect_io.c
 * @brief Runtime-aware connect tests for direct, managed, and invalid paths.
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

#include "llam/runtime.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/time.h>
#endif

typedef struct connect_state {
    int listener_fd;
    struct sockaddr_storage addr;
    socklen_t addrlen;
    atomic_uint failures;
    int first_errno;
    char first_case[96];
} connect_state_t;

typedef struct invalid_connect_state {
    atomic_uint failures;
    int observed_errno;
} invalid_connect_state_t;

typedef struct invalid_accept_state {
    int listener_fd;
    atomic_uint failures;
    int observed_errno;
} invalid_accept_state_t;

typedef struct datagram_state {
    int recv_fd;
    int send_fd;
    struct sockaddr_storage recv_addr;
    socklen_t recv_addrlen;
    atomic_uint failures;
    int first_errno;
    char first_case[96];
} datagram_state_t;

typedef struct datagram_race_state {
    int recv_fd;
    int send_fd;
    struct sockaddr_storage recv_addr;
    socklen_t recv_addrlen;
    struct sockaddr_storage send_addr;
    socklen_t send_addrlen;
    atomic_uint receivers_started;
    atomic_uint receivers_done;
    atomic_uint payload_mask;
    atomic_uint observer_ticks;
    atomic_uint failures;
    int first_errno;
    char first_case[96];
} datagram_race_state_t;

typedef struct datagram_race_receiver_arg {
    datagram_race_state_t *state;
    unsigned index;
} datagram_race_receiver_arg_t;

#if defined(__APPLE__)
typedef struct accept_reuse_state {
    int listener_fd;
    struct sockaddr_storage addr;
    socklen_t addrlen;
    int client_fds[8];
    int first_accepted_fd;
    int second_accept_fd;
    atomic_uint accept_started;
    atomic_uint failures;
    int first_errno;
    char first_case[96];
} accept_reuse_state_t;

typedef struct accept_reuse_client_arg {
    accept_reuse_state_t *state;
    unsigned index;
} accept_reuse_client_arg_t;
#endif

static int test_fail(const char *message) {
    fprintf(stderr, "[test_connect_io] %s\n", message);
    return 1;
}

static int test_fail_errno(const char *message) {
    fprintf(stderr, "[test_connect_io] %s: errno=%d (%s)\n", message, errno, strerror(errno));
    return 1;
}

static void close_if_valid(int *fd) {
    if (fd != NULL && *fd >= 0) {
        (void)close(*fd);
        *fd = -1;
    }
}

static void task_fail(connect_state_t *state, const char *where, int err) {
    if (atomic_fetch_add_explicit(&state->failures, 1U, memory_order_relaxed) == 0U) {
        state->first_errno = err;
        (void)snprintf(state->first_case, sizeof(state->first_case), "%s", where);
    }
}

static void datagram_fail(datagram_state_t *state, const char *where, int err) {
    if (atomic_fetch_add_explicit(&state->failures, 1U, memory_order_relaxed) == 0U) {
        state->first_errno = err;
        (void)snprintf(state->first_case, sizeof(state->first_case), "%s", where);
    }
}

static void datagram_race_fail(datagram_race_state_t *state, const char *where, int err) {
    if (atomic_fetch_add_explicit(&state->failures, 1U, memory_order_relaxed) == 0U) {
        state->first_errno = err;
        (void)snprintf(state->first_case, sizeof(state->first_case), "%s", where);
    }
}

#if defined(__APPLE__)
static void accept_reuse_fail(accept_reuse_state_t *state, const char *where, int err) {
    if (atomic_fetch_add_explicit(&state->failures, 1U, memory_order_relaxed) == 0U) {
        state->first_errno = err;
        (void)snprintf(state->first_case, sizeof(state->first_case), "%s", where);
    }
}
#endif

static int make_loopback_listener(int *listener_out, struct sockaddr_storage *addr_out, socklen_t *addrlen_out) {
    struct sockaddr_in addr;
    socklen_t len = (socklen_t)sizeof(addr);
    int fd;
    int one = 1;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, (socklen_t)sizeof(one));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0U);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (const struct sockaddr *)(const void *)&addr, (socklen_t)sizeof(addr)) != 0 ||
        listen(fd, 32) != 0 ||
        getsockname(fd, (struct sockaddr *)(void *)&addr, &len) != 0) {
        close_if_valid(&fd);
        return -1;
    }

    memset(addr_out, 0, sizeof(*addr_out));
    memcpy(addr_out, &addr, sizeof(addr));
    *addrlen_out = len;
    *listener_out = fd;
    return 0;
}

static int make_loopback_udp_socket(int *fd_out, struct sockaddr_storage *addr_out, socklen_t *addrlen_out) {
    struct sockaddr_in addr;
    socklen_t len = (socklen_t)sizeof(addr);
    int fd;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0U);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (const struct sockaddr *)(const void *)&addr, (socklen_t)sizeof(addr)) != 0 ||
        getsockname(fd, (struct sockaddr *)(void *)&addr, &len) != 0) {
        close_if_valid(&fd);
        return -1;
    }
    memset(addr_out, 0, sizeof(*addr_out));
    memcpy(addr_out, &addr, sizeof(addr));
    *addrlen_out = len;
    *fd_out = fd;
    return 0;
}

static int write_all_llam(int fd, const char *data, size_t len) {
    size_t offset = 0U;

    while (offset < len) {
        ssize_t written = llam_write(fd, data + offset, len - offset);

        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (written == 0) {
            errno = EPIPE;
            return -1;
        }
        offset += (size_t)written;
    }
    return 0;
}

static int read_exact_llam(int fd, char *data, size_t len) {
    size_t offset = 0U;

    while (offset < len) {
        ssize_t bytes = llam_read(fd, data + offset, len - offset);

        if (bytes < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (bytes == 0) {
            errno = ECONNRESET;
            return -1;
        }
        offset += (size_t)bytes;
    }
    return 0;
}

static void accept_echo_task(void *arg) {
    connect_state_t *state = arg;
    char buf[4];
    int fd;

    fd = llam_accept(state->listener_fd, NULL, NULL);
    if (fd < 0) {
        task_fail(state, "llam_accept", errno);
        return;
    }
    if (read_exact_llam(fd, buf, sizeof(buf)) != 0) {
        task_fail(state, "accept read_exact", errno);
        close_if_valid(&fd);
        return;
    }
    if (memcmp(buf, "ping", sizeof(buf)) != 0) {
        task_fail(state, "accept payload mismatch", EPROTO);
        close_if_valid(&fd);
        return;
    }
    if (write_all_llam(fd, "pong", 4U) != 0) {
        task_fail(state, "accept write_all", errno);
        close_if_valid(&fd);
        return;
    }
    close_if_valid(&fd);
}

static void connect_echo_task(void *arg) {
    connect_state_t *state = arg;
    char buf[4];
    int fd;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        task_fail(state, "client socket", errno);
        return;
    }
    if (llam_connect(fd, (const struct sockaddr *)(const void *)&state->addr, state->addrlen) != 0) {
        task_fail(state, "llam_connect", errno);
        close_if_valid(&fd);
        return;
    }
    if (write_all_llam(fd, "ping", 4U) != 0) {
        task_fail(state, "connect write_all", errno);
        close_if_valid(&fd);
        return;
    }
    if (read_exact_llam(fd, buf, sizeof(buf)) != 0) {
        task_fail(state, "connect read_exact", errno);
        close_if_valid(&fd);
        return;
    }
    if (memcmp(buf, "pong", sizeof(buf)) != 0) {
        task_fail(state, "connect payload mismatch", EPROTO);
    }
    close_if_valid(&fd);
}

static void invalid_connect_task(void *arg) {
    invalid_connect_state_t *state = arg;
    struct sockaddr_in addr;
    int fd;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        state->observed_errno = errno;
        atomic_fetch_add_explicit(&state->failures, 1U, memory_order_relaxed);
        return;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(9U);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    errno = 0;
    if (llam_connect(fd, (const struct sockaddr *)(const void *)&addr, 1U) != -1 || errno == 0) {
        state->observed_errno = errno;
        atomic_fetch_add_explicit(&state->failures, 1U, memory_order_relaxed);
    }
    close_if_valid(&fd);
}

static void invalid_accept_task(void *arg) {
    invalid_accept_state_t *state = arg;
    struct sockaddr_storage addr;
    socklen_t addrlen = (socklen_t)sizeof(addr);

    errno = 0;
    if (!LLAM_FD_IS_INVALID(llam_accept(state->listener_fd, NULL, &addrlen)) ||
        errno != EINVAL) {
        state->observed_errno = errno;
        atomic_fetch_add_explicit(&state->failures, 1U, memory_order_relaxed);
        return;
    }

    errno = 0;
    if (!LLAM_FD_IS_INVALID(llam_accept(state->listener_fd, (struct sockaddr *)(void *)&addr, NULL)) ||
        errno != EINVAL) {
        state->observed_errno = errno;
        atomic_fetch_add_explicit(&state->failures, 1U, memory_order_relaxed);
    }
}

#if defined(__APPLE__)
static void accept_reuse_first_task(void *arg) {
    accept_reuse_state_t *state = arg;
    int fd;

    atomic_store_explicit(&state->accept_started, 1U, memory_order_release);
    fd = llam_accept(state->listener_fd, NULL, NULL);
    if (fd < 0) {
        accept_reuse_fail(state, "first llam_accept", errno);
        return;
    }
    state->first_accepted_fd = fd;
}

static void accept_reuse_client_task(void *arg) {
    accept_reuse_client_arg_t *client = arg;
    accept_reuse_state_t *state = client->state;
    int fd;

    while (atomic_load_explicit(&state->accept_started, memory_order_acquire) == 0U) {
        llam_yield();
    }

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        accept_reuse_fail(state, "reuse client socket", errno);
        return;
    }
    if (llam_connect(fd, (const struct sockaddr *)(const void *)&state->addr, state->addrlen) != 0) {
        int saved_errno = errno;

        close_if_valid(&fd);
        accept_reuse_fail(state, "reuse client connect", saved_errno);
        return;
    }
    state->client_fds[client->index] = fd;
}

static void accept_reuse_second_task(void *arg) {
    accept_reuse_state_t *state = arg;
    int fd;

    fd = llam_accept(state->listener_fd, NULL, NULL);
    if (fd >= 0) {
        state->second_accept_fd = fd;
        /*
         * No client ever connects to the replacement listener in this phase.
         * Success means the accept watch leaked a ready fd from the old listener.
         */
        accept_reuse_fail(state, "replacement listener accepted stale fd", EPROTO);
        return;
    }
    if (errno != ECANCELED) {
        accept_reuse_fail(state, "replacement accept unexpected errno", errno);
    }
}

static void accept_reuse_stop_task(void *arg) {
    (void)arg;

    (void)llam_sleep_ns(20000000ULL);
    (void)llam_runtime_request_stop();
}
#endif

static int test_invalid_direct_connect(void) {
    struct sockaddr_in addr;
    int fd;

    errno = 0;
    if (llam_connect(-1, NULL, 0U) != -1 || errno != EINVAL) {
        return test_fail("llam_connect(NULL) did not fail with EINVAL");
    }

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return test_fail_errno("invalid-direct socket failed");
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(9U);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    errno = 0;
    if (llam_connect(fd, (const struct sockaddr *)(const void *)&addr, 1U) != -1 || errno == 0) {
        close_if_valid(&fd);
        return test_fail("llam_connect invalid addrlen unexpectedly succeeded");
    }
    close_if_valid(&fd);
    return 0;
}

static int test_invalid_direct_accept_address_pair(void) {
    struct sockaddr_storage addr;
    socklen_t addrlen = 0U;
    socklen_t peer_len = (socklen_t)sizeof(addr);
    int listener = -1;
    int client = -1;
    int accepted = -1;

    if (make_loopback_listener(&listener, &addr, &addrlen) != 0) {
        return test_fail_errno("invalid-direct accept listener setup failed");
    }
    client = socket(AF_INET, SOCK_STREAM, 0);
    if (client < 0) {
        close_if_valid(&listener);
        return test_fail_errno("invalid-direct accept client socket failed");
    }
    if (connect(client, (const struct sockaddr *)(const void *)&addr, addrlen) != 0) {
        close_if_valid(&client);
        close_if_valid(&listener);
        return test_fail_errno("invalid-direct accept client connect failed");
    }

    errno = 0;
    if (!LLAM_FD_IS_INVALID(llam_accept(listener, NULL, &peer_len)) ||
        errno != EINVAL) {
        close_if_valid(&client);
        close_if_valid(&listener);
        return test_fail("llam_accept(NULL, addrlen) did not fail with EINVAL");
    }

    errno = 0;
    if (!LLAM_FD_IS_INVALID(llam_accept(listener, (struct sockaddr *)(void *)&addr, NULL)) ||
        errno != EINVAL) {
        close_if_valid(&client);
        close_if_valid(&listener);
        return test_fail("llam_accept(addr, NULL) did not fail with EINVAL");
    }

    /*
     * The invalid calls must be rejected before accept(2), otherwise a malformed
     * FFI call can consume a pending connection while reporting success.
     */
    accepted = accept(listener, NULL, NULL);
    if (accepted < 0) {
        close_if_valid(&client);
        close_if_valid(&listener);
        return test_fail_errno("invalid-direct accept guard consumed pending connection");
    }

    close_if_valid(&accepted);
    close_if_valid(&client);
    close_if_valid(&listener);
    return 0;
}

static int test_direct_connect_success(void) {
    struct sockaddr_storage addr;
    socklen_t addrlen = 0U;
    int listener = -1;
    int client = -1;
    int accepted = -1;

    if (make_loopback_listener(&listener, &addr, &addrlen) != 0) {
        return test_fail_errno("direct listener setup failed");
    }
    client = socket(AF_INET, SOCK_STREAM, 0);
    if (client < 0) {
        close_if_valid(&listener);
        return test_fail_errno("direct client socket failed");
    }
    if (llam_connect(client, (const struct sockaddr *)(const void *)&addr, addrlen) != 0) {
        close_if_valid(&client);
        close_if_valid(&listener);
        return test_fail_errno("direct llam_connect failed");
    }
    accepted = accept(listener, NULL, NULL);
    if (accepted < 0) {
        close_if_valid(&client);
        close_if_valid(&listener);
        return test_fail_errno("direct accept failed");
    }
    close_if_valid(&accepted);
    close_if_valid(&client);
    close_if_valid(&listener);
    return 0;
}

static int test_managed_connect_success_and_invalid(void) {
    connect_state_t state;
    invalid_connect_state_t invalid_state;
    invalid_accept_state_t invalid_accept;
    llam_runtime_opts_t opts;
    llam_task_t *accept_task;
    llam_task_t *connect_task;
    llam_task_t *invalid_task;
    llam_task_t *invalid_accept_task_handle;
    int rc = 0;

    memset(&state, 0, sizeof(state));
    memset(&invalid_state, 0, sizeof(invalid_state));
    memset(&invalid_accept, 0, sizeof(invalid_accept));
    state.listener_fd = -1;
    invalid_accept.listener_fd = -1;
    atomic_init(&state.failures, 0U);
    atomic_init(&invalid_state.failures, 0U);
    atomic_init(&invalid_accept.failures, 0U);

    if (make_loopback_listener(&state.listener_fd, &state.addr, &state.addrlen) != 0) {
        return test_fail_errno("managed listener setup failed");
    }
    invalid_accept.listener_fd = state.listener_fd;

    memset(&opts, 0, sizeof(opts));
    opts.deterministic = 1U;
    opts.forced_yield_every = 1U;
    opts.experimental_flags = LLAM_RUNTIME_EXPERIMENTAL_F_LOCKFREE_NORMQ;
    if (llam_runtime_init_compat(&opts) != 0) {
        close_if_valid(&state.listener_fd);
        return test_fail_errno("llam_runtime_init_compat failed");
    }

    accept_task = llam_spawn(accept_echo_task, &state, NULL);
    connect_task = llam_spawn(connect_echo_task, &state, NULL);
    invalid_task = llam_spawn(invalid_connect_task, &invalid_state, NULL);
    invalid_accept_task_handle = llam_spawn(invalid_accept_task, &invalid_accept, NULL);
    if (accept_task == NULL || connect_task == NULL || invalid_task == NULL ||
        invalid_accept_task_handle == NULL) {
        rc = test_fail_errno("llam_spawn failed");
    } else if (llam_run() != 0) {
        rc = test_fail_errno("llam_run failed");
    }

    llam_runtime_shutdown();
    close_if_valid(&state.listener_fd);

    if (rc != 0) {
        return rc;
    }
    if (atomic_load_explicit(&state.failures, memory_order_relaxed) != 0U) {
        fprintf(stderr,
                "[test_connect_io] managed connect case failed at %s errno=%d (%s)\n",
                state.first_case,
                state.first_errno,
                strerror(state.first_errno));
        return 1;
    }
    if (atomic_load_explicit(&invalid_state.failures, memory_order_relaxed) != 0U) {
        fprintf(stderr,
                "[test_connect_io] managed invalid connect expectation failed errno=%d (%s)\n",
                invalid_state.observed_errno,
                strerror(invalid_state.observed_errno));
        return 1;
    }
    if (atomic_load_explicit(&invalid_accept.failures, memory_order_relaxed) != 0U) {
        fprintf(stderr,
                "[test_connect_io] managed invalid accept expectation failed errno=%d (%s)\n",
                invalid_accept.observed_errno,
                strerror(invalid_accept.observed_errno));
        return 1;
    }
    return 0;
}

#if defined(__APPLE__)
typedef struct blocking_send_case {
    int fd;
    int error;
    uint64_t elapsed_ns;
} blocking_send_case_t;

static void blocking_send_task(void *argument) {
    static const char bytes[65536] = {0};
    blocking_send_case_t *test = argument;
    const uint64_t start = llam_now_ns();
    const uint64_t deadline = start + UINT64_C(100000000);
    size_t sent = 0U;
    while (sent < 8U * 1024U * 1024U) {
        ssize_t result = llam_write_until(test->fd, bytes, sizeof(bytes), deadline);
        if (result <= 0) {
            test->error = result < 0 ? errno : 0;
            test->elapsed_ns = llam_now_ns() - start;
            return;
        }
        sent += (size_t)result;
    }
}

static int test_managed_blocking_send_deadline(void) {
    int listener = -1, peer = -1, failed = 1;
    blocking_send_case_t test = {.fd = -1};
    struct sockaddr_storage address;
    socklen_t length;
    const int small_buffer = 4096;
    const struct timeval watchdog = {.tv_sec = 1};
    if (make_loopback_listener(&listener, &address, &length) != 0) goto done;
    test.fd = socket(AF_INET, SOCK_STREAM, 0);
    if (test.fd < 0 ||
        setsockopt(test.fd, SOL_SOCKET, SO_SNDBUF, &small_buffer, sizeof(small_buffer)) != 0 ||
        setsockopt(test.fd, SOL_SOCKET, SO_SNDTIMEO, &watchdog, sizeof(watchdog)) != 0 ||
        connect(test.fd, (struct sockaddr *)&address, length) != 0) goto done;
    peer = accept(listener, NULL, NULL);
    if (peer < 0) goto done;
    const int initial_flags = fcntl(test.fd, F_GETFL, 0);
    if (initial_flags < 0 || (initial_flags & O_NONBLOCK) != 0) goto done;

    llam_runtime_opts_t options = {.deterministic = 1U};
    if (llam_runtime_init_compat(&options) != 0) goto done;
    if (llam_spawn(blocking_send_task, &test, NULL) != NULL && llam_run() == 0) {
        int final_flags = fcntl(test.fd, F_GETFL, 0);
        if (test.error == ETIMEDOUT && test.elapsed_ns < UINT64_C(750000000) &&
            final_flags >= 0 && (final_flags & O_NONBLOCK) == 0) {
            failed = 0;
        } else {
            fprintf(stderr, "[test_connect_io] TCP send errno=%d elapsed=%llu ns flags=%x->%x\n",
                    test.error, (unsigned long long)test.elapsed_ns, initial_flags, final_flags);
        }
    }
    llam_runtime_shutdown();
done:
    close_if_valid(&peer);
    close_if_valid(&test.fd);
    close_if_valid(&listener);
    return failed ? test_fail("blocking TCP send missed its deadline or changed descriptor flags") : 0;
}
#endif

static void datagram_receiver_task(void *arg) {
    datagram_state_t *state = arg;
    llam_io_buffer_t *buffer = NULL;
    struct sockaddr_storage peer_addr;
    socklen_t peer_len = (socklen_t)sizeof(peer_addr);
    ssize_t nread;
    const char *data;
    char scalar[8];

    memset(&peer_addr, 0, sizeof(peer_addr));
    nread = llam_recvfrom_owned(state->recv_fd,
                                64U,
                                0,
                                (struct sockaddr *)(void *)&peer_addr,
                                &peer_len,
                                &buffer);
    if (nread != 4 || buffer == NULL) {
        datagram_fail(state, "llam_recvfrom_owned", nread < 0 ? errno : EINVAL);
        return;
    }
    data = llam_io_buffer_data(buffer);
    if (data == NULL ||
        llam_io_buffer_size(buffer) != 4U ||
        memcmp(data, "ping", 4U) != 0 ||
        peer_len == 0U) {
        datagram_fail(state, "recvfrom owned payload/source", errno != 0 ? errno : EINVAL);
        llam_io_buffer_release(buffer);
        return;
    }
    llam_io_buffer_release(buffer);

    memset(scalar, 0, sizeof(scalar));
    memset(&peer_addr, 0, sizeof(peer_addr));
    peer_len = (socklen_t)sizeof(peer_addr);
    nread = llam_recvfrom(state->recv_fd,
                          scalar,
                          sizeof(scalar),
                          MSG_PEEK,
                          (struct sockaddr *)(void *)&peer_addr,
                          &peer_len);
    if (nread != 4 || memcmp(scalar, "peek", 4U) != 0 || peer_len == 0U) {
        datagram_fail(state, "llam_recvfrom MSG_PEEK", nread < 0 ? errno : EPROTO);
        return;
    }
    memset(scalar, 0, sizeof(scalar));
    peer_len = (socklen_t)sizeof(peer_addr);
    nread = llam_recvfrom(state->recv_fd,
                          scalar,
                          sizeof(scalar),
                          0,
                          (struct sockaddr *)(void *)&peer_addr,
                          &peer_len);
    if (nread != 4 || memcmp(scalar, "peek", 4U) != 0 || peer_len == 0U) {
        datagram_fail(state, "llam_recvfrom after MSG_PEEK", nread < 0 ? errno : EPROTO);
        return;
    }
    peer_len = (socklen_t)sizeof(peer_addr);
    nread = llam_recvfrom(state->recv_fd,
                          scalar,
                          sizeof(scalar),
                          0,
                          (struct sockaddr *)(void *)&peer_addr,
                          &peer_len);
    if (nread != 0 || peer_len == 0U) {
        datagram_fail(state, "llam_recvfrom zero datagram", nread < 0 ? errno : EPROTO);
    }
}

static void datagram_sender_task(void *arg) {
    datagram_state_t *state = arg;
    ssize_t nwritten;

    /*
     * Give the receiver a chance to park on readiness so the test exercises the
     * managed poll + recvfrom path rather than only an immediately-ready socket.
     */
    (void)llam_sleep_ns(1000000ULL);
    nwritten = llam_sendto(state->send_fd,
                           "ping",
                           4U,
                           0,
                           (const struct sockaddr *)(const void *)&state->recv_addr,
                           state->recv_addrlen);
    if (nwritten != 4) {
        datagram_fail(state, "llam_sendto", nwritten < 0 ? errno : EINVAL);
        return;
    }
    nwritten = llam_sendto(state->send_fd,
                           "peek",
                           4U,
                           0,
                           (const struct sockaddr *)(const void *)&state->recv_addr,
                           state->recv_addrlen);
    if (nwritten != 4) {
        datagram_fail(state, "llam_sendto peek", nwritten < 0 ? errno : EINVAL);
        return;
    }
    nwritten = llam_sendto(state->send_fd,
                           "",
                           0U,
                           0,
                           (const struct sockaddr *)(const void *)&state->recv_addr,
                           state->recv_addrlen);
    if (nwritten != 0) {
        datagram_fail(state, "llam_sendto zero datagram", nwritten < 0 ? errno : EINVAL);
    }
}

static int test_managed_datagram_send_recv(void) {
    datagram_state_t state;
    llam_runtime_opts_t opts;
    int recv_flags;
    int send_flags;
    int rc = 0;

    memset(&state, 0, sizeof(state));
    memset(&opts, 0, sizeof(opts));
    state.recv_fd = -1;
    state.send_fd = -1;
    atomic_init(&state.failures, 0U);
    if (make_loopback_udp_socket(&state.recv_fd, &state.recv_addr, &state.recv_addrlen) != 0) {
        return test_fail_errno("datagram recv socket setup failed");
    }
    state.send_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (state.send_fd < 0) {
        close_if_valid(&state.recv_fd);
        return test_fail_errno("datagram send socket setup failed");
    }
    recv_flags = fcntl(state.recv_fd, F_GETFL, 0);
    send_flags = fcntl(state.send_fd, F_GETFL, 0);
    if (recv_flags < 0 || send_flags < 0) {
        close_if_valid(&state.recv_fd);
        close_if_valid(&state.send_fd);
        return test_fail_errno("datagram socket flags failed");
    }
    opts.deterministic = 1U;
    opts.forced_yield_every = 1U;
    opts.experimental_flags = LLAM_RUNTIME_EXPERIMENTAL_F_LOCKFREE_NORMQ;
    if (llam_runtime_init_compat(&opts) != 0) {
        close_if_valid(&state.recv_fd);
        close_if_valid(&state.send_fd);
        return test_fail_errno("datagram runtime init failed");
    }
    if (llam_spawn(datagram_receiver_task, &state, NULL) == NULL ||
        llam_spawn(datagram_sender_task, &state, NULL) == NULL) {
        rc = test_fail_errno("datagram task spawn failed");
    } else if (llam_run() != 0) {
        rc = test_fail_errno("datagram runtime run failed");
    }
    llam_runtime_shutdown();
    if (fcntl(state.recv_fd, F_GETFL, 0) != recv_flags ||
        fcntl(state.send_fd, F_GETFL, 0) != send_flags) {
        rc = test_fail("managed datagram changed shared socket mode");
    }
    close_if_valid(&state.recv_fd);
    close_if_valid(&state.send_fd);
    if (rc != 0) {
        return rc;
    }
    if (atomic_load_explicit(&state.failures, memory_order_relaxed) != 0U) {
        fprintf(stderr,
                "[test_connect_io] datagram failed at %s errno=%d (%s)\n",
                state.first_case,
                state.first_errno,
                strerror(state.first_errno));
        return 1;
    }
    return 0;
}

static void datagram_race_receiver_task(void *arg) {
    datagram_race_receiver_arg_t *receiver = arg;
    datagram_race_state_t *state = receiver->state;
    struct sockaddr_storage peer;
    const struct sockaddr_in *actual;
    const struct sockaddr_in *expected;
    socklen_t peer_len = (socklen_t)sizeof(peer);
    char payload[4];
    ssize_t nread;
    unsigned bit = 0U;

    (void)receiver->index;
    atomic_fetch_add_explicit(&state->receivers_started, 1U, memory_order_release);
    memset(&peer, 0xA5, sizeof(peer));
    nread = llam_recvfrom(state->recv_fd,
                          payload,
                          sizeof(payload),
                          0,
                          (struct sockaddr *)(void *)&peer,
                          &peer_len);
    if (nread != 4) {
        datagram_race_fail(state, "shared recvfrom result", nread < 0 ? errno : EPROTO);
        goto done;
    }
    if (memcmp(payload, "bait", 4U) == 0) {
        bit = 1U;
    } else if (memcmp(payload, "save", 4U) == 0) {
        bit = 2U;
    } else {
        datagram_race_fail(state, "shared recvfrom payload", EPROTO);
        goto done;
    }
    actual = (const struct sockaddr_in *)(const void *)&peer;
    expected = (const struct sockaddr_in *)(const void *)&state->send_addr;
    if (peer_len != (socklen_t)sizeof(*actual) ||
        actual->sin_family != AF_INET ||
        actual->sin_port != expected->sin_port ||
        actual->sin_addr.s_addr != expected->sin_addr.s_addr) {
        datagram_race_fail(state, "shared recvfrom source", EPROTO);
        goto done;
    }
    if ((atomic_fetch_or_explicit(&state->payload_mask, bit, memory_order_relaxed) & bit) != 0U) {
        datagram_race_fail(state, "shared recvfrom duplicate payload", EPROTO);
    }

done:
    atomic_fetch_add_explicit(&state->receivers_done, 1U, memory_order_release);
}

static void datagram_race_sender_task(void *arg) {
    datagram_race_state_t *state = arg;

    while (atomic_load_explicit(&state->receivers_started, memory_order_acquire) != 2U) {
        llam_yield();
    }
    if (llam_sendto(state->send_fd,
                    "bait",
                    4U,
                    0,
                    (const struct sockaddr *)(const void *)&state->recv_addr,
                    state->recv_addrlen) != 4) {
        datagram_race_fail(state, "shared sendto bait", errno);
        (void)llam_runtime_request_stop();
        return;
    }
    while (atomic_load_explicit(&state->receivers_done, memory_order_acquire) == 0U) {
        llam_yield();
    }
    if (llam_sendto(state->send_fd,
                    "save",
                    4U,
                    0,
                    (const struct sockaddr *)(const void *)&state->recv_addr,
                    state->recv_addrlen) != 4) {
        datagram_race_fail(state, "shared sendto rescue", errno);
        (void)llam_runtime_request_stop();
    }
}

static void datagram_race_observer_task(void *arg) {
    datagram_race_state_t *state = arg;

    while (atomic_load_explicit(&state->receivers_done, memory_order_acquire) != 2U) {
        atomic_fetch_add_explicit(&state->observer_ticks, 1U, memory_order_relaxed);
        llam_yield();
    }
}

static int test_managed_datagram_shared_readiness_retry(void) {
    datagram_race_state_t state;
    datagram_race_receiver_arg_t receiver_args[2];
    llam_runtime_opts_t opts;
    int recv_flags;
    int send_flags;
    int rc = 0;

    memset(&state, 0, sizeof(state));
    memset(&opts, 0, sizeof(opts));
    state.recv_fd = -1;
    state.send_fd = -1;
    atomic_init(&state.receivers_started, 0U);
    atomic_init(&state.receivers_done, 0U);
    atomic_init(&state.payload_mask, 0U);
    atomic_init(&state.observer_ticks, 0U);
    atomic_init(&state.failures, 0U);
    if (make_loopback_udp_socket(&state.recv_fd, &state.recv_addr, &state.recv_addrlen) != 0 ||
        make_loopback_udp_socket(&state.send_fd, &state.send_addr, &state.send_addrlen) != 0) {
        rc = test_fail_errno("shared datagram socket setup failed");
        goto cleanup;
    }
    recv_flags = fcntl(state.recv_fd, F_GETFL, 0);
    send_flags = fcntl(state.send_fd, F_GETFL, 0);
    if (recv_flags < 0 || send_flags < 0) {
        rc = test_fail_errno("shared datagram flags failed");
        goto cleanup;
    }
    opts.deterministic = 1U;
    opts.forced_yield_every = 1U;
    opts.experimental_flags = LLAM_RUNTIME_EXPERIMENTAL_F_LOCKFREE_NORMQ;
    if (llam_runtime_init_compat(&opts) != 0) {
        rc = test_fail_errno("shared datagram runtime init failed");
        goto cleanup;
    }
    for (unsigned i = 0U; i < 2U; ++i) {
        receiver_args[i].state = &state;
        receiver_args[i].index = i;
        if (llam_spawn(datagram_race_receiver_task, &receiver_args[i], NULL) == NULL) {
            rc = test_fail_errno("shared datagram receiver spawn failed");
            break;
        }
    }
    if (rc == 0 &&
        (llam_spawn(datagram_race_sender_task, &state, NULL) == NULL ||
         llam_spawn(datagram_race_observer_task, &state, NULL) == NULL)) {
        rc = test_fail_errno("shared datagram support task spawn failed");
    }
    if (rc == 0 && llam_run() != 0) {
        rc = test_fail_errno("shared datagram runtime run failed");
    }
    llam_runtime_shutdown();
    if (rc == 0 &&
        (atomic_load_explicit(&state.failures, memory_order_relaxed) != 0U ||
         atomic_load_explicit(&state.receivers_done, memory_order_relaxed) != 2U ||
         atomic_load_explicit(&state.payload_mask, memory_order_relaxed) != 3U ||
         atomic_load_explicit(&state.observer_ticks, memory_order_relaxed) == 0U ||
         fcntl(state.recv_fd, F_GETFL, 0) != recv_flags ||
         fcntl(state.send_fd, F_GETFL, 0) != send_flags)) {
        fprintf(stderr,
                "[test_connect_io] shared datagram failed at %s errno=%d done=%u mask=%u ticks=%u\n",
                state.first_case,
                state.first_errno,
                atomic_load_explicit(&state.receivers_done, memory_order_relaxed),
                atomic_load_explicit(&state.payload_mask, memory_order_relaxed),
                atomic_load_explicit(&state.observer_ticks, memory_order_relaxed));
        rc = 1;
    }

cleanup:
    close_if_valid(&state.recv_fd);
    close_if_valid(&state.send_fd);
    return rc;
}

static int test_managed_accept_watch_rejects_reused_listener_fd(void) {
#if defined(__APPLE__)
    accept_reuse_state_t state;
    accept_reuse_client_arg_t client_args[8];
    llam_runtime_opts_t opts;
    llam_task_t *first_accept_task;
    llam_task_t *client_tasks[8];
    llam_task_t *second_accept_task;
    llam_task_t *stop_task;
    int old_listener_fd;
    int rc = 0;

    memset(&state, 0, sizeof(state));
    state.listener_fd = -1;
    state.first_accepted_fd = -1;
    state.second_accept_fd = -1;
    for (size_t i = 0U; i < sizeof(state.client_fds) / sizeof(state.client_fds[0]); ++i) {
        state.client_fds[i] = -1;
    }
    atomic_init(&state.accept_started, 0U);
    atomic_init(&state.failures, 0U);

    memset(&opts, 0, sizeof(opts));
    opts.deterministic = 1U;
    opts.forced_yield_every = 1U;
    opts.experimental_flags = LLAM_RUNTIME_EXPERIMENTAL_F_LOCKFREE_NORMQ;
    if (llam_runtime_init_compat(&opts) != 0) {
        return test_fail_errno("accept-reuse runtime init failed");
    }

    if (make_loopback_listener(&state.listener_fd, &state.addr, &state.addrlen) != 0) {
        rc = test_fail_errno("accept-reuse listener setup failed");
        goto done;
    }
    old_listener_fd = state.listener_fd;

    first_accept_task = llam_spawn(accept_reuse_first_task, &state, NULL);
    if (first_accept_task == NULL) {
        rc = test_fail_errno("accept-reuse first accept spawn failed");
        goto done;
    }
    for (size_t i = 0U; i < sizeof(client_tasks) / sizeof(client_tasks[0]); ++i) {
        client_args[i].state = &state;
        client_args[i].index = (unsigned)i;
        client_tasks[i] = llam_spawn(accept_reuse_client_task, &client_args[i], NULL);
        if (client_tasks[i] == NULL) {
            rc = test_fail_errno("accept-reuse client spawn failed");
            goto done;
        }
    }
    if (llam_run() != 0) {
        rc = test_fail_errno("accept-reuse first run failed");
        goto done;
    }
    if (atomic_load_explicit(&state.failures, memory_order_relaxed) != 0U) {
        rc = test_fail("accept-reuse setup phase failed");
        goto done;
    }

    /*
     * Keep every old accepted/client fd open, close only the listener, then open a
     * new listener.  The kernel should reuse the just-freed listener fd; if LLAM's
     * accept watch is keyed only by fd number, the next managed accept can consume
     * a buffered connection from the old listener without any new client.
     */
    close_if_valid(&state.listener_fd);
    if (make_loopback_listener(&state.listener_fd, &state.addr, &state.addrlen) != 0) {
        rc = test_fail_errno("accept-reuse replacement listener setup failed");
        goto done;
    }
    if (state.listener_fd != old_listener_fd) {
        rc = test_fail("accept-reuse replacement listener did not reuse fd");
        goto done;
    }

    atomic_store_explicit(&state.accept_started, 0U, memory_order_release);
    second_accept_task = llam_spawn(accept_reuse_second_task, &state, NULL);
    stop_task = llam_spawn(accept_reuse_stop_task, NULL, NULL);
    if (second_accept_task == NULL || stop_task == NULL) {
        rc = test_fail_errno("accept-reuse second phase spawn failed");
        goto done;
    }
    if (llam_run() != 0) {
        rc = test_fail_errno("accept-reuse second run failed");
        goto done;
    }
    if (atomic_load_explicit(&state.failures, memory_order_relaxed) != 0U) {
        fprintf(stderr,
                "[test_connect_io] accept-reuse failed at %s errno=%d (%s)\n",
                state.first_case,
                state.first_errno,
                strerror(state.first_errno));
        rc = 1;
    }

done:
    llam_runtime_shutdown();
    close_if_valid(&state.second_accept_fd);
    close_if_valid(&state.first_accepted_fd);
    close_if_valid(&state.listener_fd);
    for (size_t i = 0U; i < sizeof(state.client_fds) / sizeof(state.client_fds[0]); ++i) {
        close_if_valid(&state.client_fds[i]);
    }
    return rc;
#else
    return 0;
#endif
}

typedef struct file_api_test {
    char source[128];
    char destination[128];
    char subdir[128];
    const char *directory;
    int result;
} file_api_test_t;

static int test_file_data(const char *path) {
    llam_handle_t file;
    if (llam_open_async(path, O_CREAT | O_EXCL | O_RDWR, 0600U, &file) != 0) return -1;
    char data[4] = {0};
    uint64_t deadline = llam_now_ns() + 1000000000U;
    int result = -1;
    if (llam_write_until((llam_fd_t)file, "data", 4U, deadline) == 4 &&
        llam_ftruncate_async(file, 2U) == 0 &&
        llam_fsync_async(file) == 0 &&
        llam_flock_async(file, LLAM_FLOCK_EXCLUSIVE | LLAM_FLOCK_NONBLOCK) == 0 &&
        llam_flock_async(file, LLAM_FLOCK_UNLOCK) == 0 &&
        lseek((int)file, 0, SEEK_SET) == 0 &&
        llam_read_until((llam_fd_t)file, data, sizeof(data), deadline) == 2 &&
        memcmp(data, "da", 2U) == 0) {
        result = 0;
    }
    if (llam_close_handle(file) != 0) result = -1;
    return result;
}

typedef struct occupied_file_pool {
    atomic_bool entered;
    atomic_bool release;
    int result;
} occupied_file_pool_t;

static void *occupy_file_pool(void *arg) {
    occupied_file_pool_t *pool = arg;
    atomic_store_explicit(&pool->entered, true, memory_order_release);
    const struct timespec interval = {.tv_nsec = 1000000L};
    while (!atomic_load_explicit(&pool->release, memory_order_acquire)) {
        nanosleep(&interval, NULL);
    }
    return NULL;
}

static void file_pool_task(void *arg) {
    occupied_file_pool_t *pool = arg;
    void *ignored;
    pool->result = llam_call_blocking_result(occupy_file_pool, pool, &ignored);
}

static int test_file_deadline(const char *path) {
    llam_handle_t file;
    if (llam_open_async(path, O_RDWR, 0U, &file) != 0) return -1;
    occupied_file_pool_t pool = {0};
    llam_task_t *holder = llam_spawn(file_pool_task, &pool, NULL);
    int result = -1;
    if (holder != NULL) {
        uint64_t enter_by = llam_now_ns() + 1000000000U;
        while (!atomic_load_explicit(&pool.entered, memory_order_acquire) && llam_now_ns() < enter_by)
            llam_yield();
        if (atomic_load_explicit(&pool.entered, memory_order_acquire) &&
            llam_write_until((llam_fd_t)file, "skip", 4U, llam_now_ns() + 10000000U) == -1 &&
            errno == ETIMEDOUT) {
            result = 0;
        }
        atomic_store_explicit(&pool.release, true, memory_order_release);
        if (llam_join(holder) != 0 || pool.result != 0) result = -1;
        /* With one blocking worker this stat is ordered after the timed-out
         * request. An abandoned queued write must not extend the file. */
        llam_file_stat_t stat;
        if (llam_stat_path_ex(path, &stat, sizeof(stat)) != 0 || stat.size != 2U) result = -1;
    }
    if (llam_close_handle(file) != 0) result = -1;
    return result;
}

static int test_directory_operations(file_api_test_t *test) {
    char names[32] = {0};
    size_t required = 0U;
    if (llam_mkdir_async(test->subdir, 0700U) != 0 ||
        llam_rename_async(test->source, test->destination) != 0 ||
        llam_readdir_async(test->directory, NULL, 0U, &required) != -1 ||
        errno != ERANGE || required != sizeof("child") + sizeof("final") ||
        llam_readdir_async(test->directory, names, sizeof(names), &required) != 0 ||
        required != sizeof("child") + sizeof("final") ||
        llam_unlink_async(test->destination) != 0) {
        return -1;
    }
    return memcmp(names, "child\0final", required) == 0 ||
           memcmp(names, "final\0child", required) == 0 ? 0 : -1;
}

static int test_process_capture(void) {
    char *const argv[] = {(char *)"sh", (char *)"-c",
        (char *)"printf output; printf errors >&2; exit 7", NULL};
    char output[6];
    char errors[3];
    llam_process_capture_t capture = {output, sizeof(output), errors, sizeof(errors)};
    llam_process_result_t status;
    if (llam_process_output_async("/bin/sh", argv, &capture, sizeof(capture), &status, sizeof(status)) != 0)
        return -1;
    return status.kind == LLAM_PROCESS_EXITED && status.code == 7 &&
           status.stdout_size == sizeof(output) && status.stderr_size == sizeof(errors) &&
           status.flags == LLAM_PROCESS_STDERR_TRUNCATED &&
           memcmp(output, "output", sizeof(output)) == 0 && memcmp(errors, "err", sizeof(errors)) == 0
           ? 0 : -1;
}

static void file_api_task(void *arg) {
    file_api_test_t *test = arg;
    if (test_file_data(test->source) != 0 ||
        test_file_deadline(test->source) != 0 ||
        test_directory_operations(test) != 0 ||
        test_process_capture() != 0) test->result = -1;
}

static int test_posix_offloaded_io(void) {
    char directory[] = "./llam-fs-XXXXXX";
    if (mkdtemp(directory) == NULL) return -1;
    file_api_test_t test = {.directory = directory, .result = -1};
    (void)snprintf(test.source, sizeof(test.source), "%s/source", directory);
    (void)snprintf(test.destination, sizeof(test.destination), "%s/final", directory);
    (void)snprintf(test.subdir, sizeof(test.subdir), "%s/child", directory);
    llam_runtime_opts_t opts = {.deterministic = 1U, .blocking_worker_count = 1U};
    if (llam_runtime_init_compat(&opts) == 0) {
        llam_task_t *task = llam_spawn(file_api_task, &test, NULL);
        if (task != NULL) {
            test.result = 0;
            if (llam_run() != 0 || llam_join(task) != 0) test.result = -1;
        }
        llam_runtime_shutdown();
    }
    (void)unlink(test.source);
    (void)unlink(test.destination);
    (void)rmdir(test.subdir);
    (void)rmdir(directory);
    return test.result == 0 ? 0 : test_fail("POSIX filesystem or subprocess operation failed");
}

int main(void) {
#if defined(__APPLE__)
    if (test_managed_blocking_send_deadline() != 0) return 1;
#endif
    if (test_invalid_direct_connect() != 0 ||
        test_invalid_direct_accept_address_pair() != 0 ||
        test_direct_connect_success() != 0 ||
        test_posix_offloaded_io() != 0 ||
        test_managed_connect_success_and_invalid() != 0 ||
        test_managed_datagram_send_recv() != 0 ||
        test_managed_datagram_shared_readiness_retry() != 0 ||
        test_managed_accept_watch_rejects_reused_listener_fd() != 0) {
        return 1;
    }
    printf("[test_connect_io] ok\n");
    return 0;
}
