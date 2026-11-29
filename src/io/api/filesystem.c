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

#if LLAM_PLATFORM_POSIX
#include <dirent.h>
#include <sys/file.h>
#include <sys/stat.h>
#endif

typedef enum llam_fs_op {
    LLAM_FS_SYNC,
    LLAM_FS_SYNC_DIRECTORY,
    LLAM_FS_RENAME,
    LLAM_FS_UNLINK,
    LLAM_FS_MKDIR,
    LLAM_FS_TRUNCATE,
    LLAM_FS_LOCK,
    LLAM_FS_READDIR
} llam_fs_op_t;

typedef struct llam_fs_call {
    llam_fs_op_t operation;
    llam_handle_t handle;
    const char *path;
    const char *destination;
    uint64_t length;
    uint32_t flags;
    char *names;
    size_t capacity;
    size_t used;
    int error;
    bool finished;
} llam_fs_call_t;

/* Pack complete names only. Report the total size even after filling the
 * caller's buffer so callers can retry with more space. */
static int llam_fs_append_name(llam_fs_call_t *call, const char *name) {
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return 0;
    size_t bytes = strlen(name) + 1U;
    if (bytes > SIZE_MAX - call->used) return EOVERFLOW;
    size_t next = call->used + bytes;
    if (next <= call->capacity) memcpy(call->names + call->used, name, bytes);
    call->used = next;
    return 0;
}

#if LLAM_PLATFORM_POSIX
static int llam_fs_posix_readdir(llam_fs_call_t *call) {
    DIR *directory = opendir(call->path);
    if (directory == NULL) return errno;

    int error = 0;
    while (error == 0) {
        errno = 0;
        const struct dirent *entry = readdir(directory);
        if (entry == NULL) {
            error = errno;
            break;
        }
        error = llam_fs_append_name(call, entry->d_name);
    }
    if (closedir(directory) != 0 && error == 0) error = errno;
    return error;
}

static int llam_fs_posix_sync_directory(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    if (fd < 0) return errno;
    int error = fsync(fd) == 0 ? 0 : errno;
    if (close(fd) != 0 && error == 0) error = errno;
    return error;
}

static int llam_fs_posix_lock(const llam_fs_call_t *call) {
    uint32_t mode = call->flags & ~LLAM_FLOCK_NONBLOCK;
    int operation = mode == LLAM_FLOCK_SHARED ? LOCK_SH :
                    (mode == LLAM_FLOCK_EXCLUSIVE ? LOCK_EX : LOCK_UN);
    if ((call->flags & LLAM_FLOCK_NONBLOCK) != 0U) operation |= LOCK_NB;
    return flock((int)call->handle, operation);
}

static int llam_fs_execute(llam_fs_call_t *call) {
    int rc;
    do {
        switch (call->operation) {
        case LLAM_FS_SYNC: rc = fsync((int)call->handle); break;
        case LLAM_FS_SYNC_DIRECTORY: return llam_fs_posix_sync_directory(call->path);
        case LLAM_FS_RENAME: rc = rename(call->path, call->destination); break;
        case LLAM_FS_UNLINK: rc = unlink(call->path); break;
        case LLAM_FS_MKDIR: rc = mkdir(call->path, (mode_t)call->flags); break;
        case LLAM_FS_TRUNCATE: rc = ftruncate((int)call->handle, (off_t)call->length); break;
        case LLAM_FS_LOCK: rc = llam_fs_posix_lock(call); break;
        case LLAM_FS_READDIR: return llam_fs_posix_readdir(call);
        default: return EINVAL;
        }
    } while (rc != 0 && errno == EINTR);
    return rc == 0 ? 0 : errno;
}
#elif LLAM_PLATFORM_WINDOWS
static int llam_fs_windows_error(void) {
    return llam_windows_system_error_to_errno(GetLastError());
}

static HANDLE llam_fs_find_directory(const char *path, WIN32_FIND_DATAA *entry) {
    size_t length = strlen(path);
    if (length > SIZE_MAX - 3U) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return INVALID_HANDLE_VALUE;
    }
    char *pattern = malloc(length + 3U);
    if (pattern == NULL) {
        SetLastError(ERROR_OUTOFMEMORY);
        return INVALID_HANDLE_VALUE;
    }
    memcpy(pattern, path, length);
    memcpy(pattern + length, "\\*", 3U);
    HANDLE search = FindFirstFileA(pattern, entry);
    DWORD error = GetLastError();
    free(pattern);
    SetLastError(error);
    return search;
}

static int llam_fs_windows_readdir(llam_fs_call_t *call) {
    WIN32_FIND_DATAA entry;
    HANDLE search = llam_fs_find_directory(call->path, &entry);
    if (search == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) {
            DWORD attributes = GetFileAttributesA(call->path);
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) return 0;
        }
        return llam_windows_system_error_to_errno(error);
    }
    int error;
    do {
        error = llam_fs_append_name(call, entry.cFileName);
    } while (error == 0 && FindNextFileA(search, &entry));
    if (error == 0 && GetLastError() != ERROR_NO_MORE_FILES) error = llam_fs_windows_error();
    if (!FindClose(search) && error == 0) error = llam_fs_windows_error();
    return error;
}

static int llam_fs_windows_sync_directory(const char *path) {
    HANDLE directory = CreateFileA(path, GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (directory == INVALID_HANDLE_VALUE) return llam_fs_windows_error();
    BY_HANDLE_FILE_INFORMATION info;
    int error = 0;
    if (!GetFileInformationByHandle(directory, &info)) error = llam_fs_windows_error();
    else if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U) error = ENOTDIR;
    else if (!FlushFileBuffers(directory)) error = llam_fs_windows_error();
    if (!CloseHandle(directory) && error == 0) error = llam_fs_windows_error();
    return error;
}

static int llam_fs_windows_lock(const llam_fs_call_t *call) {
    const DWORD range_high = INT32_MAX;
    HANDLE handle = (HANDLE)call->handle;
    HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (event == NULL) return llam_fs_windows_error();
    OVERLAPPED operation = {0};
    /* Signal the event without enqueuing a packet on an associated IOCP. */
    operation.hEvent = (HANDLE)((uintptr_t)event | 1U);
    uint32_t mode = call->flags & ~LLAM_FLOCK_NONBLOCK;
    DWORD flags = mode == LLAM_FLOCK_EXCLUSIVE ? LOCKFILE_EXCLUSIVE_LOCK : 0U;
    if ((call->flags & LLAM_FLOCK_NONBLOCK) != 0U) flags |= LOCKFILE_FAIL_IMMEDIATELY;
    BOOL ok = mode == LLAM_FLOCK_UNLOCK
        ? UnlockFileEx(handle, 0U, MAXDWORD, range_high, &operation)
        : LockFileEx(handle, flags, 0U, MAXDWORD, range_high, &operation);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    if (error == ERROR_IO_PENDING) {
        DWORD transferred;
        error = GetOverlappedResult(handle, &operation, &transferred, TRUE)
            ? ERROR_SUCCESS : GetLastError();
    }
    (void)CloseHandle(event);
    if (error == ERROR_SUCCESS) return 0;
    if (error == ERROR_LOCK_VIOLATION) return EWOULDBLOCK;
    return llam_windows_system_error_to_errno(error);
}

static int llam_fs_execute(llam_fs_call_t *call) {
    BOOL ok;
    HANDLE handle = (HANDLE)call->handle;
    switch (call->operation) {
    case LLAM_FS_SYNC: ok = FlushFileBuffers(handle); break;
    case LLAM_FS_SYNC_DIRECTORY: return llam_fs_windows_sync_directory(call->path);
    case LLAM_FS_RENAME: ok = MoveFileExA(call->path, call->destination, MOVEFILE_REPLACE_EXISTING); break;
    case LLAM_FS_UNLINK: ok = DeleteFileA(call->path); break;
    case LLAM_FS_MKDIR: ok = CreateDirectoryA(call->path, NULL); break;
    case LLAM_FS_TRUNCATE: {
        FILE_END_OF_FILE_INFO info;
        info.EndOfFile.QuadPart = (LONGLONG)call->length;
        ok = SetFileInformationByHandle(handle, FileEndOfFileInfo, &info, sizeof(info));
        break;
    }
    case LLAM_FS_READDIR: return llam_fs_windows_readdir(call);
    case LLAM_FS_LOCK: return llam_fs_windows_lock(call);
    default: return EINVAL;
    }
    return ok ? 0 : llam_fs_windows_error();
}
#endif

static void *llam_fs_run(void *arg) {
    llam_fs_call_t *call = arg;
    call->error = llam_fs_execute(call);
    call->finished = true;
    return NULL;
}

static int llam_fs_submit(llam_fs_call_t *call) {
    void *ignored;
    if (llam_call_blocking_result(llam_fs_run, call, &ignored) != 0) return -1;
    if (call->error == 0) return 0;
    errno = call->error;
    return -1;
}

static int llam_fs_path_operation(llam_fs_op_t op, const char *path, const char *destination, uint32_t flags) {
    if (path == NULL || path[0] == '\0' ||
        (op == LLAM_FS_RENAME && (destination == NULL || destination[0] == '\0'))) {
        errno = EINVAL;
        return -1;
    }
    llam_fs_call_t call = {.operation = op, .path = path, .destination = destination, .flags = flags};
    return llam_fs_submit(&call);
}

int llam_fsync_async(llam_handle_t handle) {
    LLAM_NATIVE_API_GUARD(-1);
    llam_fs_call_t call = {.operation = LLAM_FS_SYNC, .handle = handle};
    return llam_fs_submit(&call);
}

int llam_sync_dir_async(const char *path) {
    LLAM_NATIVE_API_GUARD(-1);
    return llam_fs_path_operation(LLAM_FS_SYNC_DIRECTORY, path, NULL, 0U);
}

int llam_rename_async(const char *source, const char *destination) {
    LLAM_NATIVE_API_GUARD(-1);
    return llam_fs_path_operation(LLAM_FS_RENAME, source, destination, 0U);
}

int llam_unlink_async(const char *path) {
    LLAM_NATIVE_API_GUARD(-1);
    return llam_fs_path_operation(LLAM_FS_UNLINK, path, NULL, 0U);
}

int llam_mkdir_async(const char *path, uint32_t mode) {
    LLAM_NATIVE_API_GUARD(-1);
    return llam_fs_path_operation(LLAM_FS_MKDIR, path, NULL, mode);
}

int llam_ftruncate_async(llam_handle_t handle, uint64_t length) {
    LLAM_NATIVE_API_GUARD(-1);
    if (length > INT64_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    llam_fs_call_t call = {.operation = LLAM_FS_TRUNCATE, .handle = handle, .length = length};
    return llam_fs_submit(&call);
}

int llam_flock_async(llam_handle_t handle, uint32_t flags) {
    LLAM_NATIVE_API_GUARD(-1);
    uint32_t mode = flags & ~LLAM_FLOCK_NONBLOCK;
    if (mode != LLAM_FLOCK_SHARED && mode != LLAM_FLOCK_EXCLUSIVE && mode != LLAM_FLOCK_UNLOCK) {
        errno = EINVAL;
        return -1;
    }
    bool retry = g_llam_tls_task != NULL && (flags & LLAM_FLOCK_NONBLOCK) == 0U && mode != LLAM_FLOCK_UNLOCK;
    llam_fs_call_t call = {.operation = LLAM_FS_LOCK, .handle = handle,
                          .flags = retry ? flags | LLAM_FLOCK_NONBLOCK : flags};
    for (;;) {
        call.finished = false;
        int rc = llam_fs_submit(&call);
        /* A completed acquisition or release owns the result even if its
         * wait was cancelled. A caller must know whether it owns the lock. */
        if (call.finished && call.error == 0) return 0;
        if (rc == 0 || !retry || (errno != EWOULDBLOCK && errno != EAGAIN)) return rc;
        if (llam_sleep_ns(1000000U) != 0) return -1;
    }
}

int llam_readdir_async(const char *path, char *names, size_t capacity, size_t *required) {
    LLAM_NATIVE_API_GUARD(-1);
    if (required == NULL) { errno = EINVAL; return -1; }
    *required = 0U;
    if (path == NULL || path[0] == '\0' || (names == NULL && capacity != 0U)) {
        errno = EINVAL;
        return -1;
    }
    llam_fs_call_t call = {.operation = LLAM_FS_READDIR, .path = path, .names = names, .capacity = capacity};
    if (llam_fs_submit(&call) != 0) return -1;
    *required = call.used;
    if (call.used <= capacity) return 0;
    errno = ERANGE;
    return -1;
}
