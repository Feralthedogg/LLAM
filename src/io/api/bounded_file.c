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

#include <sys/stat.h>

/* Byte-oriented read/write already allow partial transfers. Bound each copy
 * and worker allocation regardless of the caller's total request size. */
#define LLAM_BOUNDED_FILE_CHUNK (64U * 1024U)

typedef struct llam_bounded_file_job {
    llam_channel_t *completion;
    atomic_uint refs;
    atomic_bool abandoned;
    atomic_bool done;
    int fd;
    bool writing;
    size_t count;
    ssize_t result;
    int error;
    unsigned char bytes[];
} llam_bounded_file_job_t;

static void llam_bounded_file_release(llam_bounded_file_job_t *job) {
    if (atomic_fetch_sub_explicit(&job->refs, 1U, memory_order_acq_rel) != 1U) return;
    int error = errno;
    if (job->fd >= 0) (void)close(job->fd);
    if (job->completion != NULL) (void)llam_channel_destroy(job->completion);
    free(job);
    errno = error;
}

static llam_bounded_file_job_t *llam_bounded_file_prepare(int fd, const void *data,
                                                           size_t count, bool writing) {
    size_t chunk = count < LLAM_BOUNDED_FILE_CHUNK ? count : LLAM_BOUNDED_FILE_CHUNK;
    llam_bounded_file_job_t *job = calloc(1U, sizeof(*job) + chunk);
    if (job == NULL) return NULL;
    atomic_init(&job->refs, 1U);
    atomic_init(&job->abandoned, false);
    atomic_init(&job->done, false);
    llam_fd_watch_lifecycle_lock();
    job->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    llam_fd_watch_lifecycle_unlock();
    if (job->fd >= 0) {
        job->completion = llam_channel_create(1U);
    }
    if (job->completion == NULL) {
        llam_bounded_file_release(job);
        return NULL;
    }
    job->writing = writing;
    job->count = chunk;
    if (writing && chunk != 0U) memcpy(job->bytes, data, chunk);
    return job;
}

static void *llam_bounded_file_run(void *argument) {
    llam_bounded_file_job_t *job = argument;
    struct stat status;
    int inspected = fstat(job->fd, &status);
    if (inspected != 0 || !S_ISREG(status.st_mode)) {
        job->result = -1;
        job->error = inspected != 0 ? errno : ENOTSUP;
        return NULL;
    }
    do {
        if (atomic_load_explicit(&job->abandoned, memory_order_acquire)) {
            job->result = -1;
            job->error = ECANCELED;
            return NULL;
        }
        job->result = job->writing ? write(job->fd, job->bytes, job->count)
                                   : read(job->fd, job->bytes, job->count);
    } while (job->result < 0 && errno == EINTR);
    job->error = job->result < 0 ? errno : 0;
    return NULL;
}

static void llam_bounded_file_complete(void *argument, int error) {
    llam_bounded_file_job_t *job = argument;
    if (error != 0) {
        job->result = -1;
        job->error = error;
    }
    (void)close(job->fd);
    job->fd = -1;
    /* Publish result and private bytes before waking (or racing) the waiter. */
    atomic_store_explicit(&job->done, true, memory_order_release);
    (void)llam_channel_close(job->completion);
    llam_bounded_file_release(job);
}

ssize_t llam_bounded_file_transfer(int fd, void *buf, size_t count, bool writing) {
    llam_bounded_file_job_t *job = llam_bounded_file_prepare(fd, buf, count, writing);
    if (job == NULL) return -1;

    atomic_store_explicit(&job->refs, 2U, memory_order_relaxed);
    if (llam_blocking_submit_detached(g_llam_tls_task->owner_runtime, llam_bounded_file_run,
                                      job, llam_bounded_file_complete) != 0) {
        llam_bounded_file_release(job);
        llam_bounded_file_release(job);
        return -1;
    }

    void *ignored;
    (void)llam_channel_recv_result(job->completion, &ignored);
    ssize_t result = -1;
    if (atomic_load_explicit(&job->done, memory_order_acquire)) {
        result = job->result;
        if (!writing && result > 0) memcpy(buf, job->bytes, (size_t)result);
        if (result < 0) errno = job->error;
    } else {
        /* An unstarted job can skip its syscall. A running one still owns
         * its duplicate descriptor and copy until the kernel releases them. */
        atomic_store_explicit(&job->abandoned, true, memory_order_release);
    }
    llam_bounded_file_release(job);
    return result;
}

#endif
