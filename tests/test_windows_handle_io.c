/**
 * @file tests/test_windows_handle_io.c
 * @brief Native Windows HANDLE I/O smoke test.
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

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#if !LLAM_PLATFORM_WINDOWS
int main(void) {
    puts("[test_windows_handle_io] skipped");
    return 0;
}
#else

#include "../src/io/windows/runtime_io_watch_windows_internal.h"

#include <windows.h>

typedef struct windows_handle_state {
    llam_handle_t pipe_reader;
    llam_handle_t pipe_writer;
    llam_handle_t event_handle;
    atomic_uint failures;
    atomic_uint reader_done;
    atomic_uint writer_done;
    atomic_uint poller_done;
    atomic_uint signaler_done;
    int first_errno;
    char first_case[96];
} windows_handle_state_t;

static int fail_errno(const char *message) {
    fprintf(stderr, "[test_windows_handle_io] %s: errno=%d (%s)\n", message, errno, strerror(errno));
    return 1;
}

static int winerr_to_errno(DWORD error_code) {
    switch (error_code) {
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_HANDLE:
        return EINVAL;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return ENOMEM;
    case ERROR_OPERATION_ABORTED:
        return ECANCELED;
    case ERROR_BROKEN_PIPE:
    case ERROR_PIPE_NOT_CONNECTED:
        return EPIPE;
    default:
        return EIO;
    }
}

static void task_fail(windows_handle_state_t *state, const char *where, int err) {
    if (atomic_fetch_add_explicit(&state->failures, 1U, memory_order_relaxed) == 0U) {
        state->first_errno = err;
        (void)snprintf(state->first_case, sizeof(state->first_case), "%s", where);
    }
}

static int setup_pipe(windows_handle_state_t *state) {
    char name[128];
    HANDLE reader;
    HANDLE writer;

    (void)snprintf(name, sizeof(name), "\\\\.\\pipe\\llam-handle-%lu", (unsigned long)GetCurrentProcessId());
    reader = CreateNamedPipeA(name,
                              PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
                              PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                              1,
                              4096,
                              4096,
                              0,
                              NULL);
    if (reader == INVALID_HANDLE_VALUE) {
        errno = winerr_to_errno(GetLastError());
        return -1;
    }
    writer = CreateFileA(name,
                         GENERIC_WRITE,
                         0,
                         NULL,
                         OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                         NULL);
    if (writer == INVALID_HANDLE_VALUE) {
        DWORD error_code = GetLastError();

        CloseHandle(reader);
        errno = winerr_to_errno(error_code);
        return -1;
    }
    if (!ConnectNamedPipe(reader, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
        DWORD error_code = GetLastError();

        CloseHandle(writer);
        CloseHandle(reader);
        errno = winerr_to_errno(error_code);
        return -1;
    }
    state->pipe_reader = (llam_handle_t)reader;
    state->pipe_writer = (llam_handle_t)writer;
    return 0;
}

static void reader_task(void *arg) {
    windows_handle_state_t *state = arg;
    char buf[4];

    if (llam_read_handle(state->pipe_reader, buf, sizeof(buf)) != (ssize_t)sizeof(buf) ||
        memcmp(buf, "ping", sizeof(buf)) != 0) {
        task_fail(state, "llam_read_handle named pipe", errno != 0 ? errno : EIO);
        return;
    }
    atomic_fetch_add_explicit(&state->reader_done, 1U, memory_order_relaxed);
}

static void writer_task(void *arg) {
    windows_handle_state_t *state = arg;

    if (llam_write_handle(state->pipe_writer, "ping", 4U) != 4) {
        task_fail(state, "llam_write_handle named pipe", errno != 0 ? errno : EIO);
        return;
    }
    atomic_fetch_add_explicit(&state->writer_done, 1U, memory_order_relaxed);
}

static void poller_task(void *arg) {
    windows_handle_state_t *state = arg;
    short revents = 0;

    if (llam_poll_handle(state->event_handle, POLLIN, 5000, &revents) != 1 || (revents & POLLIN) == 0) {
        task_fail(state, "llam_poll_handle event", errno != 0 ? errno : EIO);
        return;
    }
    atomic_fetch_add_explicit(&state->poller_done, 1U, memory_order_relaxed);
}

static void signaler_task(void *arg) {
    windows_handle_state_t *state = arg;

    /*
     * Keep the signal later than the 10 ms cancellation slice used by the
     * blocking HANDLE fallback.  This catches regressions where a finite
     * llam_poll_handle timeout reports the first slice timeout as the whole
     * caller timeout.
     */
    if (llam_sleep_ns(100000000ULL) != 0) {
        task_fail(state, "llam_sleep_ns before SetEvent", errno != 0 ? errno : EIO);
        return;
    }
    if (!SetEvent((HANDLE)state->event_handle)) {
        task_fail(state, "SetEvent", winerr_to_errno(GetLastError()));
        return;
    }
    atomic_fetch_add_explicit(&state->signaler_done, 1U, memory_order_relaxed);
}

typedef struct cross_runtime_close_handle_state {
    llam_handle_t handle;
    int rc;
    int err;
} cross_runtime_close_handle_state_t;

typedef struct pending_handle_cancel_state {
    windows_handle_state_t pipe;
    llam_cancel_token_t *token;
    atomic_uint canceller_done;
} pending_handle_cancel_state_t;

typedef struct pending_handle_close_state {
    windows_handle_state_t pipe;
    atomic_uint closer_done;
    int close_rc;
    int close_errno;
} pending_handle_close_state_t;

static void cross_runtime_close_handle_task(void *arg) {
    cross_runtime_close_handle_state_t *state = arg;

    if (state == NULL) {
        return;
    }
    state->rc = llam_close_handle(state->handle);
    state->err = errno;
}

static void pending_handle_cancel_reader_task(void *arg) {
    pending_handle_cancel_state_t *state = arg;
    char buf[4];
    ssize_t nread;

    nread = llam_read_handle(state->pipe.pipe_reader, buf, sizeof(buf));
    if (nread != -1 || errno != ECANCELED) {
        task_fail(&state->pipe,
                  "pending llam_read_handle did not cancel",
                  nread == -1 && errno != 0 ? errno : EIO);
        return;
    }
    atomic_fetch_add_explicit(&state->pipe.reader_done, 1U, memory_order_relaxed);
}

static void pending_handle_cancel_trigger_task(void *arg) {
    pending_handle_cancel_state_t *state = arg;

    /*
     * Let the reader publish an overlapped ReadFile first.  The exact race still
     * remains valid if the cancel wins early: pre-cancelled waits must also fail
     * with ECANCELED rather than parking forever.
     */
    if (llam_sleep_ns(100000000ULL) != 0) {
        task_fail(&state->pipe, "sleep before pending handle cancel", errno != 0 ? errno : EIO);
        return;
    }
    if (llam_cancel_token_cancel(state->token) != 0) {
        task_fail(&state->pipe, "cancel pending handle read", errno != 0 ? errno : EIO);
        return;
    }
    atomic_fetch_add_explicit(&state->canceller_done, 1U, memory_order_relaxed);
}

static void pending_handle_close_reader_task(void *arg) {
    pending_handle_close_state_t *state = arg;
    char buf[4];
    ssize_t nread;

    nread = llam_read_handle(state->pipe.pipe_reader, buf, sizeof(buf));
    if (nread != -1 || errno != ECANCELED) {
        task_fail(&state->pipe,
                  "pending llam_read_handle did not retire on close",
                  nread == -1 && errno != 0 ? errno : EIO);
        return;
    }
    atomic_fetch_add_explicit(&state->pipe.reader_done, 1U, memory_order_relaxed);
}

static void pending_handle_close_trigger_task(void *arg) {
    pending_handle_close_state_t *state = arg;

    if (llam_sleep_ns(100000000ULL) != 0) {
        task_fail(&state->pipe, "sleep before pending handle close", errno != 0 ? errno : EIO);
        return;
    }
    state->close_rc = llam_close_handle(state->pipe.pipe_reader);
    state->close_errno = errno;
    if (state->close_rc != 0) {
        task_fail(&state->pipe,
                  "close pending handle read",
                  state->close_errno != 0 ? state->close_errno : EIO);
        return;
    }
    atomic_fetch_add_explicit(&state->closer_done, 1U, memory_order_relaxed);
}

static bool runtime_assoc_contains_handle(llam_runtime_t *runtime, llam_handle_t handle) {
    uintptr_t key = (uintptr_t)handle;

    if (runtime == NULL || runtime->nodes == NULL) {
        return false;
    }
    for (unsigned i = 0U; i < runtime->active_nodes; ++i) {
        llam_node_t *node = &runtime->nodes[i];
        llam_windows_fd_assoc_t *assoc;
        bool found = false;

        pthread_mutex_lock(&node->windows_assoc_lock);
        assoc = (llam_windows_fd_assoc_t *)node->windows_fd_assoc_head;
        while (assoc != NULL) {
            if ((uintptr_t)assoc->fd == key) {
                found = true;
                break;
            }
            assoc = assoc->next;
        }
        pthread_mutex_unlock(&node->windows_assoc_lock);
        if (found) {
            return true;
        }
    }
    return false;
}

static int test_managed_close_handle_purges_peer_runtime_assoc(void) {
    windows_handle_state_t pipe_state;
    cross_runtime_close_handle_state_t close_state;
    llam_runtime_t *closer_runtime = NULL;
    llam_runtime_t *assoc_runtime = NULL;
    llam_task_t *closer_task = NULL;
    llam_runtime_opts_t opts;
    int failed = 0;

    memset(&pipe_state, 0, sizeof(pipe_state));
    pipe_state.pipe_reader = LLAM_INVALID_HANDLE;
    pipe_state.pipe_writer = LLAM_INVALID_HANDLE;
    pipe_state.event_handle = LLAM_INVALID_HANDLE;
    memset(&close_state, 0, sizeof(close_state));
    close_state.handle = LLAM_INVALID_HANDLE;
    close_state.rc = -1;

    if (llam_runtime_opts_init(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE) != 0) {
        return fail_errno("cross-runtime close handle opts init failed");
    }
    opts.profile = LLAM_RUNTIME_PROFILE_RELEASE_FAST;
    if (llam_runtime_create_compat(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE, &closer_runtime) != 0 ||
        llam_runtime_create_compat(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE, &assoc_runtime) != 0) {
        failed = fail_errno("cross-runtime close handle runtime create failed");
        goto cleanup;
    }
    if (assoc_runtime == NULL || assoc_runtime->nodes == NULL || assoc_runtime->active_nodes == 0U) {
        fprintf(stderr, "[test_windows_handle_io] cross-runtime assoc runtime has no IOCP node\n");
        failed = 1;
        goto cleanup;
    }
    if (setup_pipe(&pipe_state) != 0) {
        failed = fail_errno("cross-runtime close handle pipe setup failed");
        goto cleanup;
    }
    if (llam_windows_associate_handle(&assoc_runtime->nodes[0], pipe_state.pipe_reader) != 0) {
        failed = fail_errno("cross-runtime close handle associate failed");
        goto cleanup;
    }
    if (!runtime_assoc_contains_handle(assoc_runtime, pipe_state.pipe_reader)) {
        fprintf(stderr, "[test_windows_handle_io] cross-runtime associate did not publish metadata\n");
        failed = 1;
        goto cleanup;
    }

    /*
     * HANDLE values are process-global.  A managed task in one runtime can
     * close an embedder-owned HANDLE while another runtime has idle IOCP
     * association metadata for that value.  close-boundary cleanup must scan
     * every live runtime before Windows can recycle the HANDLE value.
     */
    close_state.handle = pipe_state.pipe_reader;
    closer_task = llam_runtime_spawn_ex(closer_runtime,
                                        cross_runtime_close_handle_task,
                                        &close_state,
                                        NULL,
                                        0U);
    if (closer_task == NULL ||
        llam_runtime_run_handle(closer_runtime) != 0 ||
        llam_join(closer_task) != 0) {
        failed = fail_errno("cross-runtime close handle task failed");
        closer_task = NULL;
        goto cleanup;
    }
    closer_task = NULL;
    pipe_state.pipe_reader = LLAM_INVALID_HANDLE;
    if (close_state.rc != 0) {
        errno = close_state.err;
        failed = fail_errno("cross-runtime llam_close_handle failed");
        goto cleanup;
    }
    if (runtime_assoc_contains_handle(assoc_runtime, close_state.handle)) {
        fprintf(stderr,
                "[test_windows_handle_io] cross-runtime close left stale HANDLE association\n");
        failed = 1;
        goto cleanup;
    }

cleanup:
    if (closer_task != NULL) {
        (void)llam_join(closer_task);
    }
    if (!LLAM_HANDLE_IS_INVALID(pipe_state.pipe_reader)) {
        CloseHandle((HANDLE)pipe_state.pipe_reader);
    }
    if (!LLAM_HANDLE_IS_INVALID(pipe_state.pipe_writer)) {
        CloseHandle((HANDLE)pipe_state.pipe_writer);
    }
    llam_runtime_destroy(assoc_runtime);
    llam_runtime_destroy(closer_runtime);
    return failed;
}

static int test_host_close_handle_purges_peer_runtime_assoc(void) {
    windows_handle_state_t pipe_state;
    llam_runtime_t *assoc_runtime = NULL;
    llam_runtime_opts_t opts;
    llam_handle_t closed_handle = LLAM_INVALID_HANDLE;
    llam_windows_fd_assoc_t *pinned_assoc = NULL;
    int failed = 0;

    memset(&pipe_state, 0, sizeof(pipe_state));
    pipe_state.pipe_reader = LLAM_INVALID_HANDLE;
    pipe_state.pipe_writer = LLAM_INVALID_HANDLE;
    pipe_state.event_handle = LLAM_INVALID_HANDLE;

    if (llam_runtime_opts_init(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE) != 0) {
        return fail_errno("host close handle opts init failed");
    }
    opts.profile = LLAM_RUNTIME_PROFILE_RELEASE_FAST;
    if (llam_runtime_create_compat(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE, &assoc_runtime) != 0) {
        failed = fail_errno("host close handle runtime create failed");
        goto cleanup;
    }
    if (assoc_runtime == NULL || assoc_runtime->nodes == NULL || assoc_runtime->active_nodes == 0U) {
        fprintf(stderr, "[test_windows_handle_io] host close assoc runtime has no IOCP node\n");
        failed = 1;
        goto cleanup;
    }
    if (setup_pipe(&pipe_state) != 0) {
        failed = fail_errno("host close handle pipe setup failed");
        goto cleanup;
    }
    if (llam_windows_associate_handle(&assoc_runtime->nodes[0], pipe_state.pipe_reader) != 0) {
        failed = fail_errno("host close handle associate failed");
        goto cleanup;
    }
    if (!runtime_assoc_contains_handle(assoc_runtime, pipe_state.pipe_reader)) {
        fprintf(stderr, "[test_windows_handle_io] host close associate did not publish metadata\n");
        failed = 1;
        goto cleanup;
    }
    pinned_assoc = llam_windows_fd_assoc_pin(&assoc_runtime->nodes[0],
                                             (uintptr_t)pipe_state.pipe_reader);
    if (pinned_assoc == NULL || pinned_assoc->inflight_ops != 1U || pinned_assoc->closing) {
        failed = fail_errno("host close association generation pin failed");
        goto cleanup;
    }

    /*
     * Embedders can close HANDLEs from unmanaged host threads.  That path must
     * purge all runtime-owned IOCP association metadata before the kernel can
     * recycle the HANDLE value into an unrelated object.
     */
    closed_handle = pipe_state.pipe_reader;
    if (llam_close_handle(closed_handle) != 0) {
        failed = fail_errno("host llam_close_handle failed");
        goto cleanup;
    }
    pipe_state.pipe_reader = LLAM_INVALID_HANDLE;
    if (runtime_assoc_contains_handle(assoc_runtime, closed_handle)) {
        fprintf(stderr, "[test_windows_handle_io] host close left stale HANDLE association\n");
        failed = 1;
        goto cleanup;
    }
    if (!pinned_assoc->closing || pinned_assoc->inflight_ops != 1U) {
        fprintf(stderr,
                "[test_windows_handle_io] close did not retain and mark the pinned association generation\n");
        failed = 1;
        goto cleanup;
    }
    llam_windows_fd_assoc_unpin(&assoc_runtime->nodes[0], pinned_assoc);
    pinned_assoc = NULL;

cleanup:
    if (pinned_assoc != NULL) {
        llam_windows_fd_assoc_unpin(&assoc_runtime->nodes[0], pinned_assoc);
    }
    if (!LLAM_HANDLE_IS_INVALID(pipe_state.pipe_reader)) {
        CloseHandle((HANDLE)pipe_state.pipe_reader);
    }
    if (!LLAM_HANDLE_IS_INVALID(pipe_state.pipe_writer)) {
        CloseHandle((HANDLE)pipe_state.pipe_writer);
    }
    llam_runtime_destroy(assoc_runtime);
    return failed;
}

static void init_handle_state(windows_handle_state_t *state) {
    memset(state, 0, sizeof(*state));
    state->pipe_reader = LLAM_INVALID_HANDLE;
    state->pipe_writer = LLAM_INVALID_HANDLE;
    state->event_handle = LLAM_INVALID_HANDLE;
    atomic_init(&state->failures, 0U);
    atomic_init(&state->reader_done, 0U);
    atomic_init(&state->writer_done, 0U);
    atomic_init(&state->poller_done, 0U);
    atomic_init(&state->signaler_done, 0U);
}

static int test_pending_handle_read_cancel(void) {
    pending_handle_cancel_state_t state;
    llam_runtime_opts_t opts;
    llam_spawn_opts_t spawn_opts;
    llam_task_t *reader = NULL;
    llam_task_t *canceller = NULL;
    int failed = 0;

    memset(&state, 0, sizeof(state));
    init_handle_state(&state.pipe);
    atomic_init(&state.canceller_done, 0U);

    if (setup_pipe(&state.pipe) != 0) {
        return fail_errno("pending cancel pipe setup failed");
    }
    state.token = llam_cancel_token_create();
    if (state.token == NULL ||
        llam_runtime_opts_init(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE) != 0 ||
        llam_spawn_opts_init(&spawn_opts, LLAM_SPAWN_OPTS_CURRENT_SIZE) != 0) {
        failed = fail_errno("pending cancel init failed");
        goto cleanup;
    }
    opts.profile = LLAM_RUNTIME_PROFILE_RELEASE_FAST;
    spawn_opts.cancel_token = state.token;
    if (llam_runtime_init_compat_ex(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE) != 0) {
        failed = fail_errno("pending cancel runtime init failed");
        goto cleanup;
    }

    reader = llam_spawn(pending_handle_cancel_reader_task, &state, &spawn_opts);
    canceller = llam_spawn(pending_handle_cancel_trigger_task, &state, NULL);
    if (reader == NULL || canceller == NULL) {
        failed = fail_errno("pending cancel spawn failed");
        if (reader != NULL) {
            (void)llam_detach(reader);
            reader = NULL;
        }
        if (canceller != NULL) {
            (void)llam_detach(canceller);
            canceller = NULL;
        }
        goto shutdown;
    }
    if (llam_run() != 0) {
        failed = fail_errno("pending cancel runtime run failed");
        if (reader != NULL) {
            (void)llam_detach(reader);
            reader = NULL;
        }
        if (canceller != NULL) {
            (void)llam_detach(canceller);
            canceller = NULL;
        }
        goto shutdown;
    }
    if (llam_join(reader) != 0) {
        failed = fail_errno("pending cancel join failed");
        (void)llam_detach(reader);
        reader = NULL;
        goto shutdown;
    }
    reader = NULL;
    if (llam_join(canceller) != 0) {
        failed = fail_errno("pending cancel join failed");
        (void)llam_detach(canceller);
        canceller = NULL;
        goto shutdown;
    }
    canceller = NULL;
    if (atomic_load_explicit(&state.pipe.failures, memory_order_relaxed) != 0U) {
        fprintf(stderr,
                "[test_windows_handle_io] pending cancel failed at %s errno=%d\n",
                state.pipe.first_case,
                state.pipe.first_errno);
        failed = 1;
    } else if (atomic_load_explicit(&state.pipe.reader_done, memory_order_relaxed) != 1U ||
               atomic_load_explicit(&state.canceller_done, memory_order_relaxed) != 1U) {
        fprintf(stderr, "[test_windows_handle_io] pending cancel missing completion\n");
        failed = 1;
    }

shutdown:
    if (reader != NULL) {
        (void)llam_join(reader);
    }
    if (canceller != NULL) {
        (void)llam_join(canceller);
    }
    if (state.token != NULL && reader == NULL && canceller == NULL) {
        if (llam_cancel_token_destroy(state.token) != 0) {
            failed = fail_errno("pending cancel token destroy failed");
        } else {
            state.token = NULL;
        }
    }
    llam_runtime_shutdown();
cleanup:
    if (state.token != NULL && llam_cancel_token_destroy(state.token) != 0) {
        failed = fail_errno("pending cancel token destroy failed");
    }
    if (!LLAM_HANDLE_IS_INVALID(state.pipe.pipe_writer)) {
        CloseHandle((HANDLE)state.pipe.pipe_writer);
    }
    if (!LLAM_HANDLE_IS_INVALID(state.pipe.pipe_reader)) {
        CloseHandle((HANDLE)state.pipe.pipe_reader);
    }
    return failed;
}

static int test_pending_handle_read_close(void) {
    pending_handle_close_state_t state;
    llam_runtime_opts_t opts;
    llam_task_t *reader = NULL;
    llam_task_t *closer = NULL;
    int failed = 0;

    memset(&state, 0, sizeof(state));
    init_handle_state(&state.pipe);
    atomic_init(&state.closer_done, 0U);
    state.close_rc = -1;

    if (setup_pipe(&state.pipe) != 0) {
        return fail_errno("pending close pipe setup failed");
    }
    if (llam_runtime_opts_init(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE) != 0) {
        failed = fail_errno("pending close opts init failed");
        goto cleanup;
    }
    opts.profile = LLAM_RUNTIME_PROFILE_RELEASE_FAST;
    if (llam_runtime_init_compat_ex(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE) != 0) {
        failed = fail_errno("pending close runtime init failed");
        goto cleanup;
    }

    reader = llam_spawn(pending_handle_close_reader_task, &state, NULL);
    closer = llam_spawn(pending_handle_close_trigger_task, &state, NULL);
    if (reader == NULL || closer == NULL || llam_run() != 0) {
        failed = fail_errno("pending close run failed");
        goto shutdown;
    }
    if (llam_join(reader) != 0 || llam_join(closer) != 0) {
        failed = fail_errno("pending close join failed");
        goto shutdown;
    }
    reader = NULL;
    closer = NULL;
    if (atomic_load_explicit(&state.pipe.failures, memory_order_relaxed) != 0U) {
        fprintf(stderr,
                "[test_windows_handle_io] pending close failed at %s errno=%d\n",
                state.pipe.first_case,
                state.pipe.first_errno);
        failed = 1;
    } else if (atomic_load_explicit(&state.pipe.reader_done, memory_order_relaxed) != 1U ||
               atomic_load_explicit(&state.closer_done, memory_order_relaxed) != 1U) {
        fprintf(stderr, "[test_windows_handle_io] pending close missing completion\n");
        failed = 1;
    }

shutdown:
    if (reader != NULL) {
        (void)llam_join(reader);
    }
    if (closer != NULL) {
        (void)llam_join(closer);
    }
    if (state.close_rc == 0) {
        state.pipe.pipe_reader = LLAM_INVALID_HANDLE;
    }
    llam_runtime_shutdown();
cleanup:
    if (!LLAM_HANDLE_IS_INVALID(state.pipe.pipe_writer)) {
        CloseHandle((HANDLE)state.pipe.pipe_writer);
    }
    if (!LLAM_HANDLE_IS_INVALID(state.pipe.pipe_reader)) {
        CloseHandle((HANDLE)state.pipe.pipe_reader);
    }
    return failed;
}

static int test_process_capture(void) {
    char executable[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, executable, (DWORD)sizeof(executable));
    if (length == 0U || length >= sizeof(executable)) return -1;
    char payload[] = "value \" quoted \\";
    char *const argv[] = {executable, (char *)"--process-child", payload, NULL};
    char stdout_data[sizeof(payload) - 1U];
    char stderr_data[2];
    llam_process_capture_t capture = {stdout_data, sizeof(stdout_data), stderr_data, sizeof(stderr_data)};
    llam_process_result_t info;
    if (llam_process_output_async(executable, argv, &capture, sizeof(capture), &info, sizeof(info)) != 0)
        return -1;
    if (info.kind != LLAM_PROCESS_EXITED || info.code != 7 ||
        info.stdout_size != sizeof(stdout_data) || info.stderr_size != sizeof(stderr_data) ||
        info.flags != LLAM_PROCESS_STDERR_TRUNCATED ||
        memcmp(stdout_data, payload, sizeof(stdout_data)) != 0 ||
        memcmp(stderr_data, "err", sizeof(stderr_data)) != 0) {
        errno = EIO;
        return -1;
    }
    return 0;
}

typedef struct bounded_file_state {
    llam_handle_t handle;
    int error;
} bounded_file_state_t;

static void bounded_file_task(void *arg) {
    bounded_file_state_t *state = arg;
    llam_wait_opts_t wait = {.deadline_ns = llam_now_ns() + 5000000000ULL};
    const char payload[] = "bounded";
    char received[sizeof(payload)] = {0};

    if (llam_write_handle_ex(state->handle, payload, sizeof(payload), &wait, sizeof(wait)) !=
        (ssize_t)sizeof(payload)) {
        state->error = errno != 0 ? errno : EIO;
        return;
    }
    llam_wait_opts_t expired = {.deadline_ns = llam_now_ns()};
    if (llam_read_handle_ex(state->handle, received, sizeof(received), &expired, sizeof(expired)) != -1 ||
        errno != ETIMEDOUT || received[0] != '\0') {
        state->error = EIO;
        return;
    }
    if (llam_read_handle_ex(state->handle, received, sizeof(received), &wait, sizeof(wait)) !=
        (ssize_t)sizeof(received) || memcmp(received, payload, sizeof(payload)) != 0) {
        state->error = errno != 0 ? errno : EIO;
    }
}

static int test_bounded_regular_file(void) {
    char temp_dir[MAX_PATH];
    char path[MAX_PATH];
    DWORD dir_size = GetTempPathA(MAX_PATH, temp_dir);
    llam_runtime_opts_t options = {.deterministic = 1U};
    llam_runtime_t *runtime = NULL;
    int result = 1;

    if (dir_size == 0 || dir_size >= MAX_PATH || GetTempFileNameA(temp_dir, "llm", 0, path) == 0) {
        errno = EIO;
        return fail_errno("bounded HANDLE temporary path");
    }
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE,
                              NULL);
    if (file == INVALID_HANDLE_VALUE) {
        errno = winerr_to_errno(GetLastError());
        DeleteFileA(path);
        return fail_errno("bounded HANDLE file open");
    }
    bounded_file_state_t state = {.handle = (llam_handle_t)file};
    if (llam_runtime_create_compat(&options, sizeof(options), &runtime) == 0) {
        llam_task_t *task = llam_runtime_spawn_ex(runtime, bounded_file_task, &state, NULL, 0U);
        if (task != NULL && llam_runtime_run_handle(runtime) == 0 && llam_join(task) == 0) {
            result = state.error == 0 ? 0 : 1;
            errno = state.error;
        }
    }
    if (result != 0) fail_errno("bounded overlapped regular-file I/O");
    llam_runtime_destroy(runtime);
    CloseHandle(file);
    return result;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--process-child") == 0) {
        fputs(argv[2], stdout);
        fputs("err", stderr);
        return 7;
    }
    if (test_process_capture() != 0) return fail_errno("process output");
    if (test_bounded_regular_file() != 0) return 1;
    windows_handle_state_t state;
    llam_runtime_opts_t opts;
    llam_task_t *reader;
    llam_task_t *writer;
    llam_task_t *poller;
    llam_task_t *signaler;
    int failed = 0;

    init_handle_state(&state);

    if (test_host_close_handle_purges_peer_runtime_assoc() != 0 ||
        test_managed_close_handle_purges_peer_runtime_assoc() != 0 ||
        test_pending_handle_read_close() != 0 ||
        test_pending_handle_read_cancel() != 0) {
        return 1;
    }

    if (setup_pipe(&state) != 0) {
        return fail_errno("setup_pipe failed");
    }
    state.event_handle = (llam_handle_t)CreateEventA(NULL, TRUE, FALSE, NULL);
    if (LLAM_HANDLE_IS_INVALID(state.event_handle)) {
        failed = fail_errno("CreateEventA failed");
        goto cleanup;
    }
    if (llam_runtime_opts_init(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE) != 0) {
        failed = fail_errno("llam_runtime_opts_init failed");
        goto cleanup;
    }
    opts.profile = LLAM_RUNTIME_PROFILE_RELEASE_FAST;
    if (llam_runtime_init_compat_ex(&opts, LLAM_RUNTIME_OPTS_CURRENT_SIZE) != 0) {
        failed = fail_errno("llam_runtime_init_compat_ex failed");
        goto cleanup;
    }

    reader = llam_spawn(reader_task, &state, NULL);
    writer = llam_spawn(writer_task, &state, NULL);
    poller = llam_spawn(poller_task, &state, NULL);
    signaler = llam_spawn(signaler_task, &state, NULL);
    if (reader == NULL || writer == NULL || poller == NULL || signaler == NULL) {
        failed = fail_errno("llam_spawn failed");
        goto shutdown;
    }
    if (llam_run() != 0) {
        failed = fail_errno("llam_run failed");
        goto shutdown;
    }
    if (llam_join(reader) != 0 || llam_join(writer) != 0 ||
        llam_join(poller) != 0 || llam_join(signaler) != 0) {
        failed = fail_errno("llam_join failed");
        goto shutdown;
    }
    if (atomic_load_explicit(&state.failures, memory_order_relaxed) != 0U) {
        fprintf(stderr,
                "[test_windows_handle_io] task failed at %s errno=%d\n",
                state.first_case,
                state.first_errno);
        failed = 1;
    } else if (atomic_load_explicit(&state.reader_done, memory_order_relaxed) != 1U ||
               atomic_load_explicit(&state.writer_done, memory_order_relaxed) != 1U ||
               atomic_load_explicit(&state.poller_done, memory_order_relaxed) != 1U ||
               atomic_load_explicit(&state.signaler_done, memory_order_relaxed) != 1U) {
        fprintf(stderr, "[test_windows_handle_io] missing completion\n");
        failed = 1;
    }

shutdown:
    llam_runtime_shutdown();
cleanup:
    if (!LLAM_HANDLE_IS_INVALID(state.event_handle)) {
        CloseHandle((HANDLE)state.event_handle);
    }
    if (!LLAM_HANDLE_IS_INVALID(state.pipe_writer)) {
        CloseHandle((HANDLE)state.pipe_writer);
    }
    if (!LLAM_HANDLE_IS_INVALID(state.pipe_reader)) {
        CloseHandle((HANDLE)state.pipe_reader);
    }
    if (failed == 0) {
        puts("[test_windows_handle_io] ok");
    }
    return failed;
}
#endif
