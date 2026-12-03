/**
 * @file src/core/base/errno.c
 * @brief Task-local errno preservation around LLAM fiber context switches.
 *
 * @details
 * POSIX @c errno is thread-local, but LLAM tasks are fiber-local logical
 * execution contexts that may resume on different scheduler workers.  The
 * scheduler therefore treats @c errno as task state at context-switch
 * boundaries: task-to-scheduler switches snapshot it, and scheduler-to-task
 * switches restore it before user code resumes.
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

#include "runtime_internal.h"
#if LLAM_ASAN_FIBERS
#include <sanitizer/common_interface_defs.h>
#elif LLAM_TSAN_FIBERS
#include <sanitizer/tsan_interface.h>
#endif
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
#include "windows_async_lifetime.h"
#endif
#if defined(LLAM_ENABLE_TEST_HOOKS) && LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64
#include "windows_async_probe.h"
#endif

/* noinline is also required under LTO: the native TLS address must be resolved
 * in this new activation, after any migration of the caller's C frame. */
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
LLAM_NO_SANITIZE_THREAD void llam_thread_errno_store(int value) {
    errno = value;
}

/* Resolve errno in a fresh activation after an opaque LLAM call may migrate
 * its caller. libc's const errno-address accessor must not be hoisted across it. */
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
LLAM_NO_SANITIZE_THREAD int llam_thread_errno_load_current(void) {
    return errno;
}

/**
 * @brief Snapshot the current thread-local @c errno into a managed task.
 *
 * @param task Task whose logical errno state should be updated.
 */
void llam_task_save_errno(llam_task_t *task) {
    if (task != NULL) {
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
        if (task->async_preempt_task != NULL) {
            task->windows_async_saved_last_error = GetLastError();
        }
#endif
        task->saved_errno = llam_thread_errno_load();
    }
}

/**
 * @brief Restore a managed task's logical @c errno into the current worker.
 *
 * @param task Task whose logical errno state should become thread-local state.
 */
void llam_task_restore_errno(const llam_task_t *task) {
    llam_thread_errno_store(task != NULL ? task->saved_errno : 0);
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    if (task != NULL && task->async_preempt_task != NULL) {
        SetLastError(task->windows_async_saved_last_error);
    }
#endif
}

#if LLAM_SANITIZER_FIBERS
bool llam_sanitizer_fiber_task(const llam_task_t *task) {
    const llam_runtime_t *runtime = task->owner_runtime;
    return runtime != NULL && runtime->managed_catalog != NULL &&
        (llam_managed_catalog_policy(runtime) == LLAM_PREEMPT_POLICY_COOPERATIVE ||
         atomic_load_explicit(&runtime->async_preempt_enabled, memory_order_acquire) != 0U);
}
#endif

#if LLAM_ASAN_FIBERS
typedef enum llam_asan_switch_source {
    LLAM_ASAN_SWITCH_IDLE,
    LLAM_ASAN_SWITCH_FROM_SCHEDULER,
    LLAM_ASAN_SWITCH_FROM_TASK
} llam_asan_switch_source_t;

typedef struct llam_asan_native_stack {
    const void *bottom;
    size_t size;
    void *fake_stack;
    llam_asan_switch_source_t switch_source;
} llam_asan_native_stack_t;

static _Thread_local llam_asan_native_stack_t g_asan_stack;

/* Resolve native TLS in this new frame because G can arrive on a different M. */
__attribute__((noinline)) LLAM_NO_FIBER_SANITIZER void llam_asan_fiber_enter_task(llam_task_t *task) {
    switch (g_asan_stack.switch_source) {
        case LLAM_ASAN_SWITCH_IDLE:
            return;
        case LLAM_ASAN_SWITCH_FROM_SCHEDULER:
            __sanitizer_finish_switch_fiber(task->asan_fake_stack, &g_asan_stack.bottom, &g_asan_stack.size);
            break;
        case LLAM_ASAN_SWITCH_FROM_TASK:
            __sanitizer_finish_switch_fiber(task->asan_fake_stack, NULL, NULL);
            break;
    }
    g_asan_stack.switch_source = LLAM_ASAN_SWITCH_IDLE;
}

static LLAM_NO_FIBER_SANITIZER void llam_asan_fiber_start(llam_task_t *current, llam_task_t *next) {
    void **save = &g_asan_stack.fake_stack;
    if (current != NULL) {
        save = &current->asan_fake_stack;
        if (atomic_load_explicit(&current->state, memory_order_relaxed) == LLAM_TASK_STATE_DEAD) {
            current->asan_fake_stack = NULL;
            save = NULL; /* Compiler-rt destroys a finished G's fake stack. */
        }
    }
    const void *bottom = next == NULL ? g_asan_stack.bottom : next->stack_base;
    size_t size = next == NULL ? g_asan_stack.size : next->stack_size;
    g_asan_stack.switch_source = current == NULL ? LLAM_ASAN_SWITCH_FROM_SCHEDULER : LLAM_ASAN_SWITCH_FROM_TASK;
    __sanitizer_start_switch_fiber(save, bottom, size);
}

static LLAM_NO_FIBER_SANITIZER void llam_asan_scheduler_finish(llam_task_t *task) {
    /* A native redirect lands directly on M. The signal or Mach capture did
     * not execute compiler-rt, so complete the switch here on M's stack. */
    if (g_asan_stack.switch_source == LLAM_ASAN_SWITCH_IDLE)
        llam_asan_fiber_start(task, NULL);
    __sanitizer_finish_switch_fiber(g_asan_stack.fake_stack, NULL, NULL);
    g_asan_stack.switch_source = LLAM_ASAN_SWITCH_IDLE;
}

static LLAM_NO_FIBER_SANITIZER void llam_sanitizer_fiber_switch(llam_ctx_t *from, const llam_ctx_t *to,
                                                               llam_task_t *current, llam_task_t *next) {
    llam_asan_fiber_start(current, next);
    llam_ctx_switch(from, to);
    if (current != NULL) {
        llam_asan_fiber_enter_task(current);
    } else {
        llam_asan_scheduler_finish(next);
    }
}

LLAM_NO_FIBER_SANITIZER void llam_sanitizer_async_dispatch(llam_task_t *task, bool restore) {
    if (!llam_sanitizer_fiber_task(task)) return;
    llam_asan_fiber_start(NULL, task);
    /* A saved machine PC can resume inside any admitted instruction, with
     * no task-side landing function. The uninstrumented gate completes the
     * switch before allowing any instrumentation on the resumed stack. */
    if (restore) llam_asan_fiber_enter_task(task);
}

LLAM_NO_FIBER_SANITIZER void llam_sanitizer_async_arrival(llam_task_t *task) {
    if (llam_sanitizer_fiber_task(task)) llam_asan_scheduler_finish(task);
}
#elif LLAM_TSAN_FIBERS
static _Thread_local void *g_tsan_scheduler_fiber;

static LLAM_NO_FIBER_SANITIZER void llam_tsan_return_to_scheduler(void) {
    if (__tsan_get_current_fiber() != g_tsan_scheduler_fiber)
        __tsan_switch_to_fiber(g_tsan_scheduler_fiber, 0U);
}

static LLAM_NO_FIBER_SANITIZER void llam_tsan_fiber_switch(llam_task_t *current, llam_task_t *next) {
    if (current == NULL) g_tsan_scheduler_fiber = __tsan_get_current_fiber();
    if (next != NULL && next->tsan_fiber == NULL) next->tsan_fiber = __tsan_create_fiber(0U);
    void *fiber = next != NULL ? next->tsan_fiber : g_tsan_scheduler_fiber;
    /* Control transfers on the same native thread. The switch orders the
     * outgoing context's stores before the incoming context accesses them. */
    __tsan_switch_to_fiber(fiber, 0U);
}

static LLAM_NO_FIBER_SANITIZER void llam_sanitizer_fiber_switch(llam_ctx_t *from, const llam_ctx_t *to,
                                                               llam_task_t *current, llam_task_t *next) {
    llam_tsan_fiber_switch(current, next);
    llam_ctx_switch(from, to);
    /* An initial dispatch can return through the x86-64 capture trampoline
     * without a cooperative switch. Restore M's logical fiber at this seam
     * before any instrumented scheduler frame reads or reclaims the task. */
    if (current == NULL) llam_tsan_return_to_scheduler();
}

LLAM_NO_FIBER_SANITIZER void llam_sanitizer_async_dispatch(llam_task_t *task, bool restore) {
    (void)restore;
    if (llam_sanitizer_fiber_task(task)) llam_tsan_fiber_switch(NULL, task);
}

LLAM_NO_FIBER_SANITIZER void llam_sanitizer_async_arrival(llam_task_t *task) {
    if (task->tsan_fiber != NULL) llam_tsan_return_to_scheduler();
}

void llam_tsan_fiber_reclaim(llam_task_t *task) {
    void *fiber = task->tsan_fiber;
    if (fiber == NULL) return;
    if (__tsan_get_current_fiber() == fiber) abort();
    task->tsan_fiber = NULL;
    __tsan_destroy_fiber(fiber);
}
#endif

#if LLAM_SANITIZER_FIBERS
void llam_sanitizer_fiber_switch_tasks(llam_task_t *from, llam_task_t *to) {
    llam_sanitizer_fiber_switch(&from->ctx, &to->ctx, from, to);
}
#endif

/**
 * @brief Switch from a running task back to its scheduler context.
 *
 * @param task          Running task being parked, yielded, or exited.
 * @param scheduler_ctx Scheduler context to resume.
 */
void llam_switch_task_to_scheduler(llam_task_t *task, llam_ctx_t *scheduler_ctx) {
    if (task == NULL || scheduler_ctx == NULL) {
        abort();
    }

    llam_task_save_errno(task);
#if LLAM_SANITIZER_FIBERS
    if (llam_sanitizer_fiber_task(task)) llam_sanitizer_fiber_switch(&task->ctx, scheduler_ctx, task, NULL);
    else
#endif
    llam_ctx_switch(&task->ctx, scheduler_ctx);
    llam_task_restore_errno(task);
}

/**
 * @brief Switch from a scheduler worker into a runnable task.
 *
 * @param scheduler_ctx Current scheduler context to save.
 * @param task          Runnable task context to resume.
 */
void llam_switch_scheduler_to_task(llam_ctx_t *scheduler_ctx, llam_task_t *task) {
    int scheduler_errno;
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    bool windows_async_enabled;
    DWORD scheduler_last_error = 0U;
#endif

    if (scheduler_ctx == NULL || task == NULL) {
        abort();
    }

#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && \
    defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT) && defined(LLAM_ENABLE_TEST_HOOKS)
    llam_windows_async_lifetime_test_scheduler_error(task, true);
#endif
    scheduler_errno = llam_thread_errno_load();
#if LLAM_SANITIZER_FIBERS
    if (llam_sanitizer_fiber_task(task) &&
        atomic_load_explicit(&task->owner_runtime->async_preempt_enabled, memory_order_acquire) == 0U) {
        llam_task_restore_errno(task);
        llam_sanitizer_fiber_switch(scheduler_ctx, &task->ctx, NULL, task);
        llam_thread_errno_store(scheduler_errno);
        return;
    }
#endif
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    windows_async_enabled =
        atomic_load_explicit(&task->owner_runtime->async_preempt_enabled,
                             memory_order_acquire) != 0U;
    if (windows_async_enabled) {
        scheduler_last_error = GetLastError();
    }
#endif
#if defined(LLAM_ENABLE_TEST_HOOKS) && LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64
    llam_windows_async_probe_record_scheduler_errno(task, scheduler_errno);
#endif
#if defined(__linux__) && defined(__x86_64__) && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    llam_async_preempt_save_scheduler_state();
#endif
#if !LLAM_ASYNC_CONTEXT_SHARED
    llam_task_restore_errno(task);
#endif
#if defined(__linux__) && defined(__x86_64__) && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    if (!llam_async_preempt_resume_task(scheduler_ctx, task)) {
#if LLAM_SANITIZER_FIBERS
        if (llam_sanitizer_fiber_task(task))
            llam_sanitizer_fiber_switch(scheduler_ctx, &task->ctx, NULL, task);
        else
#endif
        llam_ctx_switch(scheduler_ctx, &task->ctx);
    }
#elif LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    if (!llam_windows_async_lifetime_resume_task(scheduler_ctx, task)) {
#if defined(LLAM_ENABLE_TEST_HOOKS)
        if (!llam_windows_async_probe_resume(scheduler_ctx, task)) {
            llam_ctx_switch(scheduler_ctx, &task->ctx);
        }
#else
        llam_ctx_switch(scheduler_ctx, &task->ctx);
#endif
    }
    /* The first return seam must consume G-local state before scheduler restore. */
    (void)llam_windows_async_lifetime_arrival(task);
#if defined(LLAM_ENABLE_TEST_HOOKS)
    llam_windows_async_probe_arrival(task);
#endif
#elif LLAM_ASYNC_CONTEXT_SHARED
    llam_async_shared_switch_scheduler_to_task(scheduler_ctx, task, scheduler_errno);
#elif defined(LLAM_ENABLE_TEST_HOOKS) && LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64
    if (!llam_windows_async_probe_resume(scheduler_ctx, task)) {
        llam_ctx_switch(scheduler_ctx, &task->ctx);
    }
    /* The remote bridge leaves target-local errno/LastError intact until here. */
    llam_windows_async_probe_arrival(task);
#else
    llam_ctx_switch(scheduler_ctx, &task->ctx);
#endif
    llam_thread_errno_store(scheduler_errno);
#if LLAM_ASYNC_CONTEXT_SHARED && defined(LLAM_ENABLE_TEST_HOOKS)
    llam_async_shared_test_scheduler_error(task, scheduler_errno);
#endif
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    if (windows_async_enabled) {
        SetLastError(scheduler_last_error);
    }
#endif
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && \
    defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT) && defined(LLAM_ENABLE_TEST_HOOKS)
    llam_windows_async_lifetime_test_scheduler_error(task, false);
#endif
}

/**
 * @brief Switch directly from one running task fiber to another task fiber.
 *
 * @param from Currently running task whose context is saved.
 * @param to   Runnable task whose context is restored.
 */
void llam_switch_task_to_task(llam_task_t *from, llam_task_t *to) {
    if (from == NULL || to == NULL) {
        abort();
    }

    llam_task_save_errno(from);
    llam_task_restore_errno(to);
#if LLAM_SANITIZER_FIBERS
    if (llam_sanitizer_fiber_task(from)) llam_sanitizer_fiber_switch_tasks(from, to);
    else
#endif
    llam_ctx_switch(&from->ctx, &to->ctx);
    llam_task_restore_errno(from);
}
