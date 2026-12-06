/**
 * @file src/core/sched/safepoint.c
 * @brief Cooperative safepoint and preemption accounting helpers.
 *
 * @details
 * Managed tasks call safepoints from long-running loops and runtime wait paths.
 * A safepoint records liveness for the watchdog, optionally samples stack
 * usage, drains allocator remote frees, honors forced-yield testing policy, and
 * responds to async preemption requests.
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
#include "managed_scheduler.h"

static bool llam_preempt_ready_pressure(const llam_shard_t *shard) {
    llam_runtime_t *rt = shard->runtime;

    /* The wake hint can stay set after dispatch. Check the work it signals. */
    return atomic_load_explicit(&shard->processor.inject_depth, memory_order_acquire) != 0U ||
           llam_norm_queue_depth(shard) != 0U ||
           llam_async_preempt_ready_depth(shard) != 0U ||
           llam_managed_foreign_return_pending(rt) ||
           llam_runtime_overflow_depth(rt) != 0U ||
           atomic_load_explicit(&rt->block_pending, memory_order_acquire) != 0U ||
           atomic_load_explicit(&shard->merge_pause_requested, memory_order_acquire) != 0U ||
           atomic_load_explicit(&rt->stop_requested, memory_order_acquire) ||
           atomic_load_explicit(&rt->shutdown_requested, memory_order_acquire);
}

static bool llam_preempt_local_pressure_locked(const llam_shard_t *shard, uint64_t now_ns) {
    const llam_timer_node_t *timer = shard->processor.timers;

    return shard->processor.hot_q.depth != 0U ||
           (timer != NULL && timer->deadline_ns <= now_ns);
}

bool llam_shard_preempt_pressure_locked(const llam_shard_t *shard, uint64_t now_ns) {
    return llam_preempt_ready_pressure(shard) ||
           llam_preempt_local_pressure_locked(shard, now_ns);
}

static bool llam_safepoint_preempt_pressure(llam_shard_t *shard, uint64_t now_ns) {
    bool pressure;

    if (llam_preempt_ready_pressure(shard)) {
        return true;
    }
    /* The next clock sample can retry a contended queue without blocking G. */
    if (pthread_mutex_trylock(&shard->lock) != 0) {
        return false;
    }
    pressure = llam_preempt_local_pressure_locked(shard, now_ns);
    pthread_mutex_unlock(&shard->lock);
    return pressure;
}

/**
 * @brief Check whether an over-budget task should yield at this safepoint.
 *
 * The automatic path is deliberately pressure-aware in normal mode.  A CPU
 * loop that polls frequently should not pay extra yields when no runnable work,
 * due timers, or injected wakeups are waiting behind it.  Strict mode is reserved
 * for tests and diagnostics and therefore bypasses the pressure gate.
 */
static bool llam_safepoint_should_auto_preempt(llam_runtime_t *rt,
                                               llam_shard_t *shard,
                                               llam_task_t *task,
                                               uint64_t now_ns) {
    uint64_t quantum_ns;
    uint64_t elapsed_ns;

    if (rt == NULL ||
        shard == NULL ||
        task == NULL ||
        now_ns == 0U ||
        rt->preempt_mode < LLAM_PREEMPT_AUTO ||
        task->last_started_ns == 0U ||
        now_ns <= task->last_started_ns) {
        return false;
    }

    quantum_ns = rt->preempt_quantum_ns != 0U
                     ? rt->preempt_quantum_ns
                     : llam_slice_ns((llam_task_class_t)atomic_load_explicit(&task->task_class, memory_order_acquire));
    elapsed_ns = now_ns - task->last_started_ns;
    if (rt->preempt_mode != LLAM_PREEMPT_STRICT && quantum_ns <= UINT64_MAX / 2U) {
        quantum_ns *= 2U;
    }
    if (elapsed_ns <= quantum_ns) {
        return false;
    }
    if (rt->preempt_mode == LLAM_PREEMPT_STRICT) {
        return true;
    }

    if (llam_safepoint_preempt_pressure(shard, now_ns)) {
        return true;
    }

    shard->metrics.preempt_suppressed += 1U;
    return false;
}

/**
 * @brief Execute a cooperative task safepoint.
 *
 * Safe points are no-ops outside managed task context.
 */
void llam_task_safepoint(void) {
    LLAM_NATIVE_API_GUARD();

    llam_shard_t *shard = g_llam_tls_shard;
    llam_task_t *task = g_llam_tls_task;
    llam_worker_t *worker = g_llam_tls_worker;
    llam_runtime_t *rt;
    uint64_t now_ns = 0U;

    if (shard == NULL || task == NULL) {
        return;
    }
    rt = shard->runtime;
    if (rt == NULL) {
        return;
    }
    if (!llam_worker_has_safe_managed_g(worker, &shard->processor, task)) {
        if (worker != NULL &&
            (atomic_load_explicit(&worker->runtime_critical_depth,
                                  memory_order_acquire) != 0U ||
             atomic_load_explicit(&worker->preempt_disable_depth,
                                  memory_order_acquire) != 0U ||
             atomic_load_explicit(&worker->execution_state,
                                  memory_order_acquire) ==
                 LLAM_WORKER_EXEC_RUNTIME_UNSAFE)) {
            shard->metrics.preempt_suppressed += 1U;
        }
        return;
    }

    if (rt->cheap_safepoint == 0U) {
        // Full safepoints do all diagnostic/reclamation work every time.
        llam_task_sample_live_stack(task);
        now_ns = llam_now_ns();
        atomic_store_explicit(&g_llam_tls_worker->last_safepoint_ns,
                              now_ns,
                              memory_order_release);
        llam_allocator_quiescent(shard);
    } else {
        unsigned clock_period = rt->safepoint_clock_period;

        // Cheap safepoints avoid the clock and allocator work on most calls,
        // trading watchdog precision for lower hot-loop overhead.
        task->safepoint_tick += 1U;
        if (task->safepoint_tick >= clock_period) {
            task->safepoint_tick = 0U;
            now_ns = llam_now_ns();
            atomic_store_explicit(&g_llam_tls_worker->last_safepoint_ns,
                                  now_ns,
                                  memory_order_release);
        }
    }

    if ((task->flags & LLAM_TASK_FLAG_NO_PREEMPT) != 0U) {
        return;
    }

    if (rt->forced_yield_every > 0U) {
        // Test/diagnostic knob: make cooperative scheduling deterministic by
        // forcing periodic yields even without explicit user yields.
        if (task->forced_yield_budget == 0U) {
            task->forced_yield_budget = rt->forced_yield_every;
        }
        task->forced_yield_budget -= 1U;
        if (task->forced_yield_budget == 0U) {
            task->forced_yield_budget = rt->forced_yield_every;
            llam_yield_internal();
            return;
        }
    }

    if (llam_safepoint_should_auto_preempt(rt, shard, task, now_ns)) {
        shard->metrics.preempt_requests += 1U;
        shard->metrics.preempt_yields += 1U;
        llam_yield_internal();
        return;
    }

    if (rt->preempt_mode == LLAM_PREEMPT_OFF) {
        return;
    }

    if (rt->cheap_safepoint != 0U) {
        unsigned preempt_period = rt->preempt_poll_period;

        if (preempt_period > 1U) {
            task->preempt_poll_tick += 1U;
            if (task->preempt_poll_tick < preempt_period) {
                return;
            }
            task->preempt_poll_tick = 0U;
        }
    }

    if (atomic_load_explicit(&task->preempt_requested, memory_order_relaxed) != 0U &&
        atomic_exchange_explicit(&task->preempt_requested, 0U, memory_order_acq_rel) != 0U) {
        // Consume one preempt request and yield exactly once for this safepoint.
        shard->metrics.preempt_yields += 1U;
        llam_yield_internal();
    }
}
