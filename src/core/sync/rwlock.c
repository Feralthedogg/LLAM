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
#include "core/task/structured_internal.h"

/* The registry pins the object through each operation. The short gate
 * protects mode and holder transitions; condition waits release the gate. */
typedef struct llam_rwlock_reader {
    uint64_t runtime_id;
    uint64_t task_id;
    struct llam_rwlock_reader *next;
} llam_rwlock_reader_t;

struct llam_rwlock {
    llam_structured_object_t object;
    llam_mutex_t *gate;
    llam_cond_t *changed;
    llam_rwlock_reader_t *readers;
    uint64_t writer_runtime_id;
    uint64_t writer_id;
    size_t waiting_writers;
};

static void llam_rwlock_destroy_gate(llam_rwlock_t *lock) {
    if (lock->changed != NULL && llam_cond_destroy(lock->changed) != 0) abort();
    if (lock->gate != NULL && llam_mutex_destroy(lock->gate) != 0) abort();
}

static void llam_rwlock_dispose(llam_structured_object_t *object) {
    llam_rwlock_t *lock = (llam_rwlock_t *)object;
    int error = errno;
    llam_rwlock_destroy_gate(lock);
    free(lock);
    errno = error;
}

static llam_rwlock_t *llam_rwlock_create_owned(llam_runtime_t *owner, bool explicit_owner) {
    llam_rwlock_t *lock = calloc(1U, sizeof(*lock));
    if (lock == NULL) return NULL;

    llam_structured_init(&lock->object, LLAM_PUBLIC_HANDLE_FAMILY_RWLOCK, owner, llam_rwlock_dispose);
    lock->gate = explicit_owner ? llam_runtime_mutex_create(owner) : llam_mutex_create();
    if (lock->gate != NULL) {
        lock->changed = explicit_owner ? llam_runtime_cond_create(owner) : llam_cond_create();
    }
    if (lock->changed != NULL) {
        pthread_mutex_lock(&g_llam_structured_lock);
        int rc = llam_structured_publish_locked(&lock->object);
        pthread_mutex_unlock(&g_llam_structured_lock);
        if (rc == 0) return llam_structured_handle(&lock->object);
    }
    int error = errno;
    llam_rwlock_destroy_gate(lock);
    free(lock);
    errno = error;
    return NULL;
}

llam_rwlock_t *llam_rwlock_create(void) {
    LLAM_NATIVE_API_GUARD(NULL);
    return llam_rwlock_create_owned(llam_runtime_owner_for_new_object(), false);
}

llam_rwlock_t *llam_runtime_rwlock_create(llam_runtime_t *runtime) {
    LLAM_NATIVE_API_GUARD(NULL);
    llam_runtime_t *owner;
    if (llam_runtime_begin_object_creation(runtime, &owner) != 0) return NULL;
    llam_rwlock_t *lock = llam_rwlock_create_owned(owner, true);
    int error = errno;
    llam_runtime_end_public_op(owner);
    errno = error;
    return lock;
}

static llam_rwlock_reader_t **llam_rwlock_reader_link(llam_rwlock_t *lock, const llam_task_t *task) {
    llam_rwlock_reader_t **link = &lock->readers;
    while (*link != NULL && ((*link)->task_id != task->id ||
           (*link)->runtime_id != task->owner_runtime->runtime_id)) {
        link = &(*link)->next;
    }
    return link;
}

static bool llam_rwlock_is_writer(const llam_rwlock_t *lock, const llam_task_t *task) {
    return lock->writer_id == task->id && lock->writer_runtime_id == task->owner_runtime->runtime_id;
}

static bool llam_rwlock_busy(const llam_rwlock_t *lock, bool write) {
    return lock->writer_id != 0U || (write ? lock->readers != NULL : lock->waiting_writers != 0U);
}

static int llam_rwlock_wait(llam_rwlock_t *lock, bool write, bool deadline, uint64_t until) {
    if (write) lock->waiting_writers += 1U;
    int rc = 0;
    while (llam_rwlock_busy(lock, write)) {
        rc = deadline ? llam_cond_wait_until(lock->changed, lock->gate, until)
                      : llam_cond_wait(lock->changed, lock->gate);
        if (rc != 0) break;
    }
    if (write) {
        lock->waiting_writers -= 1U;
        if (rc != 0 && lock->waiting_writers == 0U) {
            int error = errno;
            (void)llam_cond_broadcast(lock->changed);
            errno = error;
        }
    }
    return rc;
}

static int llam_rwlock_enter(llam_rwlock_t *lock, bool write, bool try_only,
                              bool deadline, uint64_t until) {
    llam_task_t *task = g_llam_tls_task;
    if (llam_rwlock_is_writer(lock, task) || *llam_rwlock_reader_link(lock, task) != NULL) {
        errno = EDEADLK;
        return -1;
    }
    if (llam_rwlock_busy(lock, write)) {
        if (try_only) {
            errno = EBUSY;
            return -1;
        }
        if (llam_rwlock_wait(lock, write, deadline, until) != 0) return -1;
    }
    if (write) {
        lock->writer_id = task->id;
        lock->writer_runtime_id = task->owner_runtime->runtime_id;
    } else {
        llam_rwlock_reader_t *reader = malloc(sizeof(*reader));
        if (reader == NULL) return -1;
        reader->task_id = task->id;
        reader->runtime_id = task->owner_runtime->runtime_id;
        reader->next = lock->readers;
        lock->readers = reader;
    }
    return 0;
}

static int llam_rwlock_acquire(llam_rwlock_t *handle, bool write, bool try_only,
                                bool deadline, uint64_t until) {
    llam_structured_object_t *object;
    if (llam_structured_begin(handle, LLAM_PUBLIC_HANDLE_FAMILY_RWLOCK, &object) != 0) return -1;
    llam_rwlock_t *lock = (llam_rwlock_t *)object;
    int rc = try_only ? llam_mutex_trylock(lock->gate)
                      : llam_mutex_lock_impl(lock->gate, deadline, until, true);
    int error = errno;
    if (rc == 0) {
        rc = llam_rwlock_enter(lock, write, try_only, deadline, until);
        error = errno;
        if (llam_mutex_unlock(lock->gate) != 0) abort();
    }
    llam_structured_end(object);
    errno = error;
    return rc;
}

int llam_rwlock_read_lock(llam_rwlock_t *lock) {
    LLAM_NATIVE_API_GUARD(-1);

    return llam_rwlock_acquire(lock, false, false, false, 0U);
}

int llam_rwlock_read_until(llam_rwlock_t *lock, uint64_t deadline_ns) {
    LLAM_NATIVE_API_GUARD(-1);

    return llam_rwlock_acquire(lock, false, false, true, deadline_ns);
}

int llam_rwlock_try_read(llam_rwlock_t *lock) {
    LLAM_NATIVE_API_GUARD(-1);

    return llam_rwlock_acquire(lock, false, true, false, 0U);
}

int llam_rwlock_write_lock(llam_rwlock_t *lock) {
    LLAM_NATIVE_API_GUARD(-1);

    return llam_rwlock_acquire(lock, true, false, false, 0U);
}

int llam_rwlock_write_until(llam_rwlock_t *lock, uint64_t deadline_ns) {
    LLAM_NATIVE_API_GUARD(-1);

    return llam_rwlock_acquire(lock, true, false, true, deadline_ns);
}

int llam_rwlock_try_write(llam_rwlock_t *lock) {
    LLAM_NATIVE_API_GUARD(-1);

    return llam_rwlock_acquire(lock, true, true, false, 0U);
}

static int llam_rwlock_leave(llam_rwlock_t *lock) {
    llam_task_t *task = g_llam_tls_task;
    if (llam_rwlock_is_writer(lock, task)) {
        lock->writer_id = 0U;
        lock->writer_runtime_id = 0U;
    } else {
        llam_rwlock_reader_t **link = llam_rwlock_reader_link(lock, task);
        if (*link == NULL) {
            errno = EPERM;
            return -1;
        }
        llam_rwlock_reader_t *reader = *link;
        *link = reader->next;
        free(reader);
        if (lock->readers != NULL) return 0;
    }
    (void)llam_cond_broadcast(lock->changed);
    return 0;
}

int llam_rwlock_unlock(llam_rwlock_t *handle) {
    LLAM_NATIVE_API_GUARD(-1);
    llam_structured_object_t *object;
    if (llam_structured_begin(handle, LLAM_PUBLIC_HANDLE_FAMILY_RWLOCK, &object) != 0) return -1;
    llam_rwlock_t *lock = (llam_rwlock_t *)object;
    /* Releasing an existing acquisition must work after cancellation. */
    int rc = llam_mutex_lock_impl(lock->gate, false, 0U, false);
    int error = errno;
    if (rc == 0) {
        rc = llam_rwlock_leave(lock);
        error = errno;
        if (llam_mutex_unlock(lock->gate) != 0) abort();
    }
    llam_structured_end(object);
    errno = error;
    return rc;
}

int llam_rwlock_destroy(llam_rwlock_t *handle) {
    LLAM_NATIVE_API_GUARD(-1);
    llam_structured_object_t *object;
    if (llam_structured_begin(handle, LLAM_PUBLIC_HANDLE_FAMILY_RWLOCK, &object) != 0) return -1;
    llam_rwlock_t *lock = (llam_rwlock_t *)object;
    int rc = -1;
    pthread_mutex_lock(&g_llam_structured_lock);
    /* Our sole pin excludes every state reader and writer of the gate. */
    if (object->public_ops != 1U || llam_rwlock_busy(lock, true)) errno = EBUSY;
    else rc = llam_structured_consume_locked(object);
    pthread_mutex_unlock(&g_llam_structured_lock);
    int error = errno;
    llam_structured_end(object);
    errno = error;
    return rc;
}
