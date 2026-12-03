/*
 * Copyright 2026 Feralthedogg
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

typedef struct llam_process_call {
    const char *path;
    char *const *argv;
    llam_process_capture_t capture;
    llam_process_result_t result;
    bool collect;
    int error;
} llam_process_call_t;

typedef struct llam_process_stream {
    unsigned char *data;
    size_t capacity;
    uint64_t *used;
    uint32_t truncated;
} llam_process_stream_t;

static void llam_process_copy_bytes(const llam_process_stream_t *stream,
                                     const unsigned char *bytes, size_t count,
                                     uint32_t *flags) {
    size_t remaining = stream->capacity - (size_t)*stream->used;
    size_t copied = count < remaining ? count : remaining;
    if (copied != 0U) {
        memcpy(stream->data + *stream->used, bytes, copied);
        *stream->used += copied;
    }
    if (copied < count) *flags |= stream->truncated;
}

static void llam_process_streams(llam_process_call_t *call, llam_process_stream_t streams[2]) {
    streams[0] = (llam_process_stream_t){call->capture.stdout_data, call->capture.stdout_capacity,
        &call->result.stdout_size, LLAM_PROCESS_STDOUT_TRUNCATED};
    streams[1] = (llam_process_stream_t){call->capture.stderr_data, call->capture.stderr_capacity,
        &call->result.stderr_size, LLAM_PROCESS_STDERR_TRUNCATED};
}

#if LLAM_PLATFORM_POSIX
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>

#if LLAM_PLATFORM_DARWIN
#include <crt_externs.h>
#else
extern char **environ;
#endif

static pthread_mutex_t g_llam_process_spawn_lock = PTHREAD_MUTEX_INITIALIZER;

static void llam_process_close_pipe(int *fd) {
    if (*fd >= 0) {
        (void)close(*fd);
        *fd = -1;
    }
}

static int llam_process_prepare_pipe_fd(int *fd) {
    if (*fd <= STDERR_FILENO) {
        int copy = fcntl(*fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (copy < 0) return errno;
        llam_process_close_pipe(fd);
        *fd = copy;
        return 0;
    }
    return fcntl(*fd, F_SETFD, FD_CLOEXEC) == 0 ? 0 : errno;
}

static int llam_process_capture_pipe(int pipe_fd[2]) {
#if LLAM_PLATFORM_LINUX
    if (pipe2(pipe_fd, O_CLOEXEC) != 0) return errno;
#else
    if (pipe(pipe_fd) != 0) return errno;
#endif
    for (size_t i = 0; i < 2; ++i) {
        int error = llam_process_prepare_pipe_fd(&pipe_fd[i]);
        if (error != 0) return error;
    }
    int flags = fcntl(pipe_fd[0], F_GETFL, 0);
    if (flags < 0 || fcntl(pipe_fd[0], F_SETFL, flags | O_NONBLOCK) != 0) return errno;
    return 0;
}

static int llam_process_capture_action(posix_spawn_file_actions_t *actions, int pipe_fd[2], int target) {
    int error = llam_process_capture_pipe(pipe_fd);
    if (error == 0) error = posix_spawn_file_actions_adddup2(actions, pipe_fd[1], target);
    if (error == 0) error = posix_spawn_file_actions_addclose(actions, pipe_fd[0]);
    if (error == 0) error = posix_spawn_file_actions_addclose(actions, pipe_fd[1]);
    return error;
}

static int llam_process_spawn(const llam_process_call_t *call, pid_t *child, int pipes[2][2]) {
    posix_spawn_file_actions_t actions;
    bool actions_initialized = false;
    int error = 0;
    /* Darwin lacks atomic close-on-exec pipe creation. Serialize these LLAM
     * spawn operations through descriptor setup and child creation. */
    pthread_mutex_lock(&g_llam_process_spawn_lock);
    if (call->collect) {
        error = posix_spawn_file_actions_init(&actions);
        actions_initialized = error == 0;
        if (error == 0) error = llam_process_capture_action(&actions, pipes[0], STDOUT_FILENO);
        if (error == 0) error = llam_process_capture_action(&actions, pipes[1], STDERR_FILENO);
    }
    if (error == 0) {
#if LLAM_PLATFORM_DARWIN
        char **environment = *_NSGetEnviron();
#else
        char **environment = environ;
#endif
        error = posix_spawn(child, call->path, call->collect ? &actions : NULL, NULL,
                            call->argv, environment);
    }
    if (actions_initialized) posix_spawn_file_actions_destroy(&actions);
    for (size_t i = 0; i < 2; ++i) {
        llam_process_close_pipe(&pipes[i][1]);
        if (error != 0) llam_process_close_pipe(&pipes[i][0]);
    }
    pthread_mutex_unlock(&g_llam_process_spawn_lock);
    return error;
}

static int llam_process_wait(pid_t child, llam_process_result_t *result) {
    int status;
    for (;;) {
        if (waitpid(child, &status, 0) < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        if (WIFEXITED(status)) {
            result->kind = LLAM_PROCESS_EXITED;
            result->code = WEXITSTATUS(status);
            return 0;
        }
        if (WIFSIGNALED(status)) {
            result->kind = LLAM_PROCESS_SIGNALED;
            result->code = WTERMSIG(status);
            return 0;
        }
    }
}

static int llam_process_read_stream(int *fd, const llam_process_stream_t *stream, uint32_t *flags) {
    unsigned char bytes[4096];
    ssize_t received = read(*fd, bytes, sizeof(bytes));
    if (received == 0) {
        llam_process_close_pipe(fd);
        return 0;
    }
    if (received < 0) {
        return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ? 0 : errno;
    }
    llam_process_copy_bytes(stream, bytes, (size_t)received, flags);
    return 0;
}

static int llam_process_collect(llam_process_call_t *call, int pipes[2][2]) {
    struct pollfd watch[2] = {
        {.fd = pipes[0][0], .events = POLLIN},
        {.fd = pipes[1][0], .events = POLLIN}
    };
    llam_process_stream_t streams[2];
    llam_process_streams(call, streams);
    int error = 0;
    while (error == 0 && (watch[0].fd >= 0 || watch[1].fd >= 0)) {
        if (poll(watch, 2U, -1) < 0) {
            if (errno == EINTR) continue;
            error = errno;
            break;
        }
        for (size_t i = 0; i < 2 && error == 0; ++i) {
            if (watch[i].revents == 0) continue;
            error = llam_process_read_stream(&watch[i].fd, &streams[i], &call->result.flags);
        }
    }
    for (size_t i = 0; i < 2; ++i) llam_process_close_pipe(&watch[i].fd);
    return error;
}

static void *llam_process_run(void *argument) {
    llam_process_call_t *call = argument;
    int pipes[2][2] = {{-1, -1}, {-1, -1}};
    pid_t child;
    call->error = llam_process_spawn(call, &child, pipes);
    if (call->error == 0) {
        if (call->collect) call->error = llam_process_collect(call, pipes);
        int wait_error = llam_process_wait(child, &call->result);
        if (call->error == 0) call->error = wait_error;
    }
    return NULL;
}
#elif LLAM_PLATFORM_WINDOWS

#define LLAM_WINDOWS_CMDLINE_CAP 32767U

typedef struct llam_windows_command {
    char *data;
    size_t length;
} llam_windows_command_t;

static bool llam_windows_command_append(llam_windows_command_t *command, char ch) {
    if (command->length >= LLAM_WINDOWS_CMDLINE_CAP - 1U) return false;
    command->data[command->length++] = ch;
    return true;
}

/* Quote for the usual Windows C argv parser. Runs of backslashes are doubled
 * only before a closing quote or an escaped literal quote. */
static bool llam_windows_quote_argument(llam_windows_command_t *command, const char *argument) {
    if (!llam_windows_command_append(command, '"')) return false;
    for (;;) {
        size_t slashes = 0;
        while (*argument == '\\') {
            if (++slashes >= LLAM_WINDOWS_CMDLINE_CAP) return false;
            ++argument;
        }
        if (*argument == '"' || *argument == '\0') slashes *= 2U;
        while (slashes > 0U) {
            if (!llam_windows_command_append(command, '\\')) return false;
            --slashes;
        }
        if (*argument == '\0') break;
        if (*argument == '"' && !llam_windows_command_append(command, '\\')) return false;
        if (!llam_windows_command_append(command, *argument++)) return false;
    }
    return llam_windows_command_append(command, '"');
}

static char *llam_windows_process_command(char *const argv[]) {
    llam_windows_command_t command = {.data = malloc(LLAM_WINDOWS_CMDLINE_CAP)};
    if (command.data == NULL) return NULL;
    for (size_t i = 0; argv[i] != NULL; ++i) {
        if ((i != 0U && !llam_windows_command_append(&command, ' ')) ||
            !llam_windows_quote_argument(&command, argv[i])) {
            free(command.data);
            errno = E2BIG;
            return NULL;
        }
    }
    command.data[command.length] = '\0';
    return command.data;
}

typedef struct llam_windows_child {
    HANDLE reader[2];
    HANDLE inherited[3];
    PROCESS_INFORMATION process;
    STARTUPINFOEXA startup;
    bool attribute_list_ready;
} llam_windows_child_t;

static void llam_windows_process_close(HANDLE *handle) {
    if (*handle != NULL && *handle != INVALID_HANDLE_VALUE) (void)CloseHandle(*handle);
    *handle = NULL;
}

static int llam_windows_process_error(void) {
    return llam_windows_system_error_to_errno(GetLastError());
}

static int llam_windows_process_stdin(HANDLE *input) {
    HANDLE parent = GetStdHandle(STD_INPUT_HANDLE);
    if (parent != NULL && parent != INVALID_HANDLE_VALUE) {
        HANDLE current = GetCurrentProcess();
        return DuplicateHandle(current, parent, current, input, 0U, TRUE, DUPLICATE_SAME_ACCESS)
            ? 0 : llam_windows_process_error();
    }
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security), .bInheritHandle = TRUE};
    *input = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    return *input != INVALID_HANDLE_VALUE ? 0 : llam_windows_process_error();
}

static int llam_windows_process_attributes(llam_windows_child_t *child) {
    SIZE_T bytes = 0;
    (void)InitializeProcThreadAttributeList(NULL, 1U, 0U, &bytes);
    if (bytes == 0U) return llam_windows_process_error();
    child->startup.lpAttributeList = malloc(bytes);
    if (child->startup.lpAttributeList == NULL) return ENOMEM;
    if (!InitializeProcThreadAttributeList(child->startup.lpAttributeList, 1U, 0U, &bytes))
        return llam_windows_process_error();
    child->attribute_list_ready = true;
    if (!UpdateProcThreadAttribute(child->startup.lpAttributeList, 0U, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  child->inherited, sizeof(child->inherited), NULL, NULL))
        return llam_windows_process_error();
    return 0;
}

static int llam_windows_process_prepare_capture(llam_windows_child_t *child) {
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security), .bInheritHandle = TRUE};
    for (size_t i = 0; i < 2; ++i) {
        if (!CreatePipe(&child->reader[i], &child->inherited[i + 1U], &security, 0U) ||
            !SetHandleInformation(child->reader[i], HANDLE_FLAG_INHERIT, 0U))
            return llam_windows_process_error();
    }
    int error = llam_windows_process_stdin(&child->inherited[0]);
    if (error != 0) return error;
    child->startup.StartupInfo.cb = sizeof(child->startup);
    child->startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    child->startup.StartupInfo.hStdInput = child->inherited[0];
    child->startup.StartupInfo.hStdOutput = child->inherited[1];
    child->startup.StartupInfo.hStdError = child->inherited[2];
    return llam_windows_process_attributes(child);
}

static int llam_windows_process_spawn(llam_process_call_t *call, llam_windows_child_t *child) {
    char *command = llam_windows_process_command(call->argv);
    if (command == NULL) return errno;
    child->startup.StartupInfo.cb = sizeof(child->startup.StartupInfo);
    int error = call->collect ? llam_windows_process_prepare_capture(child) : 0;
    DWORD flags = call->collect ? EXTENDED_STARTUPINFO_PRESENT : 0U;
    if (error == 0 && !CreateProcessA(call->path, command, NULL, NULL, call->collect,
                                        flags, NULL, NULL, &child->startup.StartupInfo, &child->process))
        error = llam_windows_process_error();
    free(command);
    if (child->attribute_list_ready) DeleteProcThreadAttributeList(child->startup.lpAttributeList);
    free(child->startup.lpAttributeList);
    for (size_t i = 0; i < 3; ++i) llam_windows_process_close(&child->inherited[i]);
    llam_windows_process_close(&child->process.hThread);
    return error;
}

static int llam_windows_process_pipe_error(HANDLE *reader, DWORD error) {
    if (error != ERROR_BROKEN_PIPE && error != ERROR_NO_DATA)
        return llam_windows_system_error_to_errno(error);
    llam_windows_process_close(reader);
    return 0;
}

static int llam_windows_process_read(HANDLE *reader, const llam_process_stream_t *stream,
                                       uint32_t *flags, bool *progress) {
    DWORD available;
    if (!PeekNamedPipe(*reader, NULL, 0U, NULL, &available, NULL))
        return llam_windows_process_pipe_error(reader, GetLastError());
    if (available == 0U) return 0;
    unsigned char bytes[4096];
    DWORD received;
    DWORD count = available < sizeof(bytes) ? available : (DWORD)sizeof(bytes);
    if (!ReadFile(*reader, bytes, count, &received, NULL))
        return llam_windows_process_pipe_error(reader, GetLastError());
    llam_process_copy_bytes(stream, bytes, received, flags);
    *progress = true;
    return 0;
}

static int llam_windows_process_collect(llam_process_call_t *call, llam_windows_child_t *child) {
    llam_process_stream_t streams[2];
    llam_process_streams(call, streams);
    while (child->reader[0] != NULL || child->reader[1] != NULL) {
        bool progress = false;
        for (size_t i = 0; i < 2; ++i) {
            if (child->reader[i] == NULL) continue;
            int error = llam_windows_process_read(&child->reader[i], &streams[i], &call->result.flags, &progress);
            if (error != 0) return error;
        }
        if (!progress) Sleep(1U);
    }
    return 0;
}

static void *llam_process_run(void *argument) {
    llam_process_call_t *call = argument;
    llam_windows_child_t child = {0};
    call->error = llam_windows_process_spawn(call, &child);
    if (call->error == 0 && call->collect) call->error = llam_windows_process_collect(call, &child);
    for (size_t i = 0; i < 2; ++i) llam_windows_process_close(&child.reader[i]);
    if (child.process.hProcess != NULL) {
        DWORD code;
        if (WaitForSingleObject(child.process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(child.process.hProcess, &code)) {
            call->result.kind = LLAM_PROCESS_EXITED;
            call->result.code = (int32_t)code;
        } else if (call->error == 0) {
            call->error = llam_windows_process_error();
        }
        llam_windows_process_close(&child.process.hProcess);
    }
    return NULL;
}
#endif

int llam_process_output_async(const char *path, char *const argv[],
                               const llam_process_capture_t *capture, size_t capture_size,
                               llam_process_result_t *out, size_t out_size) {
    LLAM_NATIVE_API_GUARD(-1);
    if (out == NULL || out_size == 0U) { errno = EINVAL; return -1; }
    size_t copy_size = out_size < sizeof(*out) ? out_size : sizeof(*out);
    memset(out, 0, copy_size);
    if (path == NULL || path[0] == '\0' || argv == NULL || argv[0] == NULL ||
        (capture != NULL && capture_size < LLAM_PROCESS_CAPTURE_CURRENT_SIZE)) {
        errno = EINVAL;
        return -1;
    }
#if LLAM_PLATFORM_POSIX || LLAM_PLATFORM_WINDOWS
    llam_process_call_t call = {.path = path, .argv = argv, .collect = capture != NULL};
    if (capture != NULL) {
        memcpy(&call.capture, capture, LLAM_PROCESS_CAPTURE_CURRENT_SIZE);
        if ((call.capture.stdout_data == NULL && call.capture.stdout_capacity != 0U) ||
            (call.capture.stderr_data == NULL && call.capture.stderr_capacity != 0U)) {
            errno = EINVAL;
            return -1;
        }
    }
    void *ignored;
    if (llam_call_blocking_result(llam_process_run, &call, &ignored) != 0) return -1;
    if (call.error == 0) {
        memcpy(out, &call.result, copy_size);
        return 0;
    }
    errno = call.error;
#else
    errno = ENOTSUP;
#endif
    return -1;
}

int llam_process_status_async(const char *path, char *const argv[],
                               llam_process_result_t *out, size_t out_size) {
    LLAM_NATIVE_API_GUARD(-1);
    return llam_process_output_async(path, argv, NULL, 0U, out, out_size);
}
