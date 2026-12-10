/**
 * @file src/core/lifecycle/init.c
 * @brief Runtime initialization, option parsing, worker/node allocation, and environment policy setup.
 *
 * @details
 * Runtime initialization builds one runtime instance in a strict order:
 *  - parse caller options and environment overrides,
 *  - discover the allowed CPU set and optional SQPOLL reservation,
 *  - allocate shards, per-shard synchronization objects, stacks, and contexts,
 *  - allocate I/O nodes and start their watcher/worker threads when supported,
 *  - initialize runtime-local task, blocking, and overflow infrastructure,
 *  - install diagnostics/signal handling, and finally start the controller.
 *
 * Failure handling is intentionally centralized through ::llam_runtime_shutdown
 * once partially initialized runtime resources exist. Early failures before
 * those resources are published clean up their local allocations directly.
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
#include "llam/managed.h"

#include <assert.h>

#if defined(LLAM_ENABLE_TEST_HOOKS)
/* Static zero initialization is also accepted by MSVC's C11 atomic implementation. */
static atomic_bool g_llam_runtime_test_fail_after_stack_cache_prewarm;
static atomic_bool g_llam_runtime_test_fail_ctrl_thread_start;
static _Thread_local void (*g_llam_runtime_test_before_prepare)(llam_runtime_t *, void *);
static _Thread_local void *g_llam_runtime_test_before_prepare_arg;

void llam_runtime_test_before_managed_prepare(void (*hook)(llam_runtime_t *, void *), void *arg) {
    g_llam_runtime_test_before_prepare = hook;
    g_llam_runtime_test_before_prepare_arg = arg;
}

void llam_runtime_test_fail_after_stack_cache_prewarm(void) {
    atomic_store_explicit(&g_llam_runtime_test_fail_after_stack_cache_prewarm,
                          true,
                          memory_order_release);
}

void llam_runtime_test_fail_ctrl_thread_start(void) {
    atomic_store_explicit(&g_llam_runtime_test_fail_ctrl_thread_start,
                          true, memory_order_release);
}
#endif

/**
 * @brief Initialize per-shard diagnostic counters after runtime storage reset.
 *
 * Metrics are updated by scheduler, I/O, watchdog, and user-facing diagnostic
 * paths.  Keep them atomic so live stats/dumps are race-free, but initialize
 * every field explicitly because runtime startup byte-clears the object.
 *
 * @param metrics Metrics block embedded in a shard.
 */
static void llam_metrics_init(llam_metrics_t *metrics) {
    unsigned i;

    if (metrics == NULL) {
        return;
    }

    atomic_init(&metrics->ctx_switches, 0U);
    atomic_init(&metrics->yields, 0U);
    atomic_init(&metrics->parks, 0U);
    atomic_init(&metrics->wakes, 0U);
    atomic_init(&metrics->timeout_wakes, 0U);
    atomic_init(&metrics->cancel_wakes, 0U);
    atomic_init(&metrics->sleeps, 0U);
    atomic_init(&metrics->joins, 0U);
    atomic_init(&metrics->steals, 0U);
    atomic_init(&metrics->migrations, 0U);
    atomic_init(&metrics->blocking_calls, 0U);
    atomic_init(&metrics->blocking_completions, 0U);
    atomic_init(&metrics->io_submits, 0U);
    atomic_init(&metrics->io_completions, 0U);
    atomic_init(&metrics->io_completion_latency_ns, 0U);
    atomic_init(&metrics->io_completion_samples, 0U);
    atomic_init(&metrics->io_fallbacks, 0U);
    atomic_init(&metrics->hot_enqueues, 0U);
    atomic_init(&metrics->norm_enqueues, 0U);
    atomic_init(&metrics->inject_enqueues, 0U);
    atomic_init(&metrics->wake_latency_ns, 0U);
    atomic_init(&metrics->wake_samples, 0U);
    atomic_init(&metrics->autotune_wake_latency_samples, 0U);
    for (i = 0U; i < LLAM_AUTOTUNE_WAKE_LATENCY_BUCKETS; ++i) {
        atomic_init(&metrics->autotune_wake_latency_buckets[i], 0U);
    }
    atomic_init(&metrics->idle_polls, 0U);
    atomic_init(&metrics->idle_spin_loops, 0U);
    atomic_init(&metrics->idle_spin_hits, 0U);
    atomic_init(&metrics->idle_spin_fallbacks, 0U);
    atomic_init(&metrics->idle_spin_ns, 0U);
    atomic_init(&metrics->watchdog_hits, 0U);
    atomic_init(&metrics->long_no_safepoint, 0U);
    atomic_init(&metrics->preempt_requests, 0U);
    atomic_init(&metrics->preempt_yields, 0U);
    atomic_init(&metrics->preempt_suppressed, 0U);
    atomic_init(&metrics->preempt_signals, 0U);
    atomic_init(&metrics->yield_direct_attempts, 0U);
    atomic_init(&metrics->yield_direct_fast_hits, 0U);
    atomic_init(&metrics->yield_direct_locked_hits, 0U);
    atomic_init(&metrics->yield_direct_fail_context, 0U);
    atomic_init(&metrics->yield_direct_fail_policy, 0U);
    atomic_init(&metrics->yield_direct_fail_budget, 0U);
    atomic_init(&metrics->yield_direct_fail_no_work, 0U);
    atomic_init(&metrics->yield_direct_fail_self, 0U);
    atomic_init(&metrics->yield_direct_fail_push, 0U);
    atomic_init(&metrics->wake_handoff_attempts, 0U);
    atomic_init(&metrics->wake_handoff_hits, 0U);
    atomic_init(&metrics->wake_handoff_fail_context, 0U);
    atomic_init(&metrics->wake_handoff_fail_policy, 0U);
    atomic_init(&metrics->wake_handoff_fail_budget, 0U);
    atomic_init(&metrics->wake_handoff_fail_race, 0U);
    atomic_init(&metrics->opaque_compensations, 0U);
    atomic_init(&metrics->deadlock_suspicions, 0U);
    atomic_init(&metrics->queue_overflows, 0U);
    atomic_init(&metrics->slice_budget_ns, 0U);
    atomic_init(&metrics->max_run_ns, 0U);
    atomic_init(&metrics->slice_overruns, 0U);
    atomic_init(&metrics->total_run_ns, 0U);
    atomic_init(&metrics->opaque_block_ns, 0U);
    atomic_init(&metrics->opaque_block_samples, 0U);
    atomic_init(&metrics->opaque_block_max_ns, 0U);
    atomic_init(&metrics->opaque_enter_wait_ns, 0U);
    atomic_init(&metrics->opaque_enter_wait_samples, 0U);
    atomic_init(&metrics->opaque_enter_wait_max_ns, 0U);
    atomic_init(&metrics->opaque_leave_wait_ns, 0U);
    atomic_init(&metrics->opaque_leave_wait_samples, 0U);
    atomic_init(&metrics->opaque_leave_wait_max_ns, 0U);
    atomic_init(&metrics->opaque_redirect_activations, 0U);
    atomic_init(&metrics->foreign_p_detaches, 0U);
    atomic_init(&metrics->foreign_p_reacquires, 0U);
    atomic_init(&metrics->relief_worker_activations, 0U);
    atomic_init(&metrics->relief_deferred_unsafe, 0U);
    atomic_init(&metrics->relief_deferred_unknown, 0U);
    atomic_init(&metrics->relief_deferred_stale_ticket, 0U);
    atomic_init(&metrics->relief_deferred_unannounced, 0U);
    atomic_init(&metrics->async_preempt_requests, 0U);
    atomic_init(&metrics->async_preempt_captures, 0U);
    atomic_init(&metrics->async_preempt_resumes, 0U);
    atomic_init(&metrics->async_preempt_deferred_unsafe, 0U);
    atomic_init(&metrics->async_preempt_deferred_stale, 0U);
    atomic_init(&metrics->async_preempt_collisions, 0U);
    atomic_init(&metrics->async_preempt_context_bytes, 0U);
    atomic_init(&metrics->async_preempt_max_ack_latency_ns, 0U);
    for (i = 0U; i <= LLAM_WAIT_TIMEOUT; ++i) {
        atomic_init(&metrics->wake_reason_hist[i], 0U);
    }
}

/* Only an explicit initialization rollback may destroy unpublished storage.
 * Loader callbacks on the initializing thread must obey public lifetime gates. */
static _Thread_local llam_runtime_t *g_llam_init_cleanup_runtime;

bool llam_runtime_init_cleanup_here(const llam_runtime_t *runtime) {
    return g_llam_init_cleanup_runtime == runtime;
}

static void llam_runtime_abort_init(llam_runtime_t *runtime) {
    int saved_errno = errno;
    llam_runtime_t *previous = g_llam_init_cleanup_runtime;
    g_llam_init_cleanup_runtime = runtime;
    llam_runtime_shutdown_rt(runtime);
    g_llam_init_cleanup_runtime = previous;
    errno = saved_errno;
}

/**
 * @brief Tear down a registered partially-initialized runtime and preserve errno.
 *
 * @details
 * After ::llam_runtime_register_handle succeeds, initialization may have already
 * acquired process/backend resources such as Winsock on Windows.  Failure paths
 * from that point must use normal runtime shutdown instead of open-coding
 * unregister+memset, otherwise backend-specific cleanup can be skipped.  The
 * original initialization error is restored after cleanup because teardown may
 * call system APIs that touch @c errno.
 */
static int llam_runtime_init_fail_registered(llam_runtime_t *rt, int error_code) {
    if (error_code == 0) {
        error_code = EINVAL;
    }
    errno = error_code;
    llam_runtime_abort_init(rt);
    errno = error_code;
    return -1;
}

/**
 * @brief Initialize a shard trace ring after calloc-backed shard allocation.
 *
 * Trace events are atomic because trace producers can be peer wake paths, I/O
 * completions, watchdogs, or the shard owner itself.  Initialize them
 * explicitly instead of relying on the representation of zeroed atomics.
 *
 * @param shard Shard whose diagnostic trace ring should be reset.
 */
static void llam_trace_ring_init(llam_shard_t *shard) {
    unsigned i;

    if (shard == NULL) {
        return;
    }
    atomic_init(&shard->trace_head, 0U);
    for (i = 0U; i < LLAM_TRACE_RING_CAP; ++i) {
        atomic_init(&shard->trace_ring[i].sequence, 0U);
        atomic_init(&shard->trace_ring[i].ts_ns, 0U);
        atomic_init(&shard->trace_ring[i].task_id, 0U);
        atomic_init(&shard->trace_ring[i].parent_id, 0U);
        atomic_init(&shard->trace_ring[i].kind, 0U);
        atomic_init(&shard->trace_ring[i].from_state, 0U);
        atomic_init(&shard->trace_ring[i].to_state, 0U);
        atomic_init(&shard->trace_ring[i].reason, 0U);
    }
}

/**
 * @brief Resolve the runtime profile from @c LLAM_RUNTIME_PROFILE.
 *
 * The profile controls default safety/performance policy, such as safepoint
 * frequency and preemption polling. Unknown profile names are ignored so callers
 * can safely provide a compiled fallback.
 *
 * @param fallback Profile to use when the environment variable is unset or
 *                 contains an unrecognized value.
 *
 * @return The selected runtime profile.
 */
static llam_runtime_profile_t llam_runtime_profile_from_env(llam_runtime_profile_t fallback) {
    const char *env = llam_env_get("LLAM_RUNTIME_PROFILE");

    if (env == NULL || env[0] == '\0') {
        return fallback;
    }
    if (strcmp(env, "release-fast") == 0 || strcmp(env, "fast") == 0 || strcmp(env, "release") == 0) {
        return LLAM_RUNTIME_PROFILE_RELEASE_FAST;
    }
    if (strcmp(env, "debug-safe") == 0 || strcmp(env, "debug") == 0 || strcmp(env, "safe") == 0) {
        return LLAM_RUNTIME_PROFILE_DEBUG_SAFE;
    }
    if (strcmp(env, "io-latency") == 0 || strcmp(env, "latency-io") == 0 || strcmp(env, "poll") == 0) {
        return LLAM_RUNTIME_PROFILE_IO_LATENCY;
    }
    if (strcmp(env, "balanced") == 0 || strcmp(env, "default") == 0) {
        return LLAM_RUNTIME_PROFILE_BALANCED;
    }
    return fallback;
}

/** @brief Return true when @p profile is a supported public runtime profile. */
static bool llam_public_runtime_profile_valid(uint32_t profile) {
    return profile == (uint32_t)LLAM_RUNTIME_PROFILE_BALANCED ||
           profile == (uint32_t)LLAM_RUNTIME_PROFILE_RELEASE_FAST ||
           profile == (uint32_t)LLAM_RUNTIME_PROFILE_DEBUG_SAFE ||
           profile == (uint32_t)LLAM_RUNTIME_PROFILE_IO_LATENCY;
}

/**
 * @brief Return true when an ABI prefix contains a complete runtime option field.
 *
 * Runtime initialization accepts size-aware options from dynamic loaders and
 * FFI bindings.  Only whole fields are meaningful; partial fixed-width fields
 * must leave the initialized defaults intact.
 */
#define LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(prefix_size, field) \
    ((prefix_size) >= offsetof(llam_runtime_opts_t, field) + sizeof(((llam_runtime_opts_t *)0)->field))

/**
 * @brief Read a boolean-like runtime environment variable.
 *
 * Conventional true/false tokens are accepted. Unknown text preserves the
 * supplied default so misspelled values do not silently enable experimental
 * paths.
 *
 * @param name          Environment variable name.
 * @param default_value Value returned when @p name is unset or empty.
 *
 * @return 0 or 1.
 */
static unsigned llam_runtime_env_flag(const char *name, unsigned default_value) {
    return llam_env_flag(name, default_value) != 0U ? 1U : 0U;
}

/**
 * @brief Read and clamp an unsigned runtime environment variable.
 *
 * Invalid input leaves the compiled default intact. Valid values greater than
 * @p max_value are clamped so diagnostics knobs cannot accidentally create
 * pathological polling or sampling intervals.
 *
 * @param name          Environment variable name.
 * @param default_value Value returned for missing or invalid input.
 * @param max_value     Inclusive upper bound for parsed values.
 *
 * @return Parsed and clamped value.
 */
static unsigned llam_runtime_env_u32(const char *name, unsigned default_value, unsigned max_value) {
    const char *env = llam_env_get(name);
    char *end = NULL;
    unsigned long parsed;

    if (env == NULL || env[0] == '\0') {
        return default_value;
    }
    if (llam_ascii_is_space((unsigned char)env[0]) || env[0] == '-' || env[0] == '+') {
        return default_value;
    }
    errno = 0;
    parsed = strtoul(env, &end, 10);
    if (errno != 0 || end == env || *end != '\0') {
        return default_value;
    }
    if (parsed > (unsigned long)max_value) {
        parsed = (unsigned long)max_value;
    }
    return (unsigned)parsed;
}

/**
 * @brief Read and clamp an unsigned 64-bit runtime environment variable.
 */
static uint64_t llam_runtime_env_u64(const char *name, uint64_t default_value, uint64_t max_value) {
    const char *env = llam_env_get(name);
    char *end = NULL;
    unsigned long long parsed;

    if (env == NULL || env[0] == '\0') {
        return default_value;
    }
    if (llam_ascii_is_space((unsigned char)env[0]) || env[0] == '-' || env[0] == '+') {
        return default_value;
    }
    errno = 0;
    parsed = strtoull(env, &end, 10);
    if (errno != 0 || end == env || *end != '\0') {
        return default_value;
    }
    if ((uint64_t)parsed > max_value) {
        parsed = (unsigned long long)max_value;
    }
    return (uint64_t)parsed;
}

/**
 * @brief Parse the automatic preemption policy from an environment override.
 */
static unsigned llam_runtime_preempt_mode_from_env(unsigned default_mode) {
    const char *env = llam_env_get("LLAM_PREEMPT_MODE");

    if (env == NULL || env[0] == '\0') {
        return default_mode;
    }
    if (llam_env_flag_value(env, 1U) == 0U || strcmp(env, "disabled") == 0) {
        return LLAM_PREEMPT_OFF;
    }
    if (strcmp(env, "1") == 0 || strcmp(env, "cooperative") == 0 || strcmp(env, "coop") == 0) {
        return LLAM_PREEMPT_COOPERATIVE;
    }
    if (strcmp(env, "3") == 0 || strcmp(env, "strict") == 0 || strcmp(env, "debug") == 0) {
        return LLAM_PREEMPT_STRICT;
    }
    if (strcmp(env, "2") == 0 || strcmp(env, "auto") == 0 || strcmp(env, "pressure") == 0) {
        return LLAM_PREEMPT_AUTO;
    }
    return default_mode;
}

/**
 * @brief Validate a public preemption mode value.
 */
static bool llam_public_preempt_mode_valid(uint32_t mode) {
    return mode == LLAM_PREEMPT_OFF ||
           mode == LLAM_PREEMPT_COOPERATIVE ||
           mode == LLAM_PREEMPT_AUTO ||
           mode == LLAM_PREEMPT_STRICT;
}

/**
 * @brief Find a CPU id inside a discovered CPU list.
 *
 * @param cpus       CPU id array.
 * @param count      Number of entries in @p cpus.
 * @param target_cpu CPU id to locate.
 *
 * @return Zero-based index on success, or -1 when not found.
 */
static int llam_find_cpu_index(const unsigned *cpus, unsigned count, unsigned target_cpu) {
    unsigned i;

    if (cpus == NULL) {
        return -1;
    }
    for (i = 0; i < count; ++i) {
        if (cpus[i] == target_cpu) {
            return (int)i;
        }
    }
    return -1;
}

/**
 * @brief Reserve a CPU for io_uring SQPOLL when the runtime is configured for it.
 *
 * SQPOLL runs a kernel submission thread. Keeping scheduler workers off that CPU
 * prevents the kernel SQ thread and a user scheduler worker from fighting over
 * the same core. If the caller does not choose a CPU explicitly, the last
 * discovered allowed CPU is reserved.
 *
 * @param rt             Runtime being initialized.
 * @param cpus_inout     In/out pointer to the allowed CPU list. Replaced with a
 *                       filtered allocation when a CPU is reserved.
 * @param observed_inout In/out count for @p cpus_inout.
 *
 * @return 0 on success.
 * @return -1 with @c errno set on invalid arguments, allocation failure, or an
 *         explicit SQPOLL CPU outside the allowed CPU set.
 */
static int llam_runtime_reserve_sqpoll_cpu(llam_runtime_t *rt, unsigned **cpus_inout, unsigned *observed_inout) {
    unsigned *cpus;
    unsigned observed;
    unsigned reserved_cpu;
    int reserved_index;
    unsigned *filtered;
    unsigned src;
    unsigned dst = 0U;

    if (rt == NULL || cpus_inout == NULL || observed_inout == NULL) {
        errno = EINVAL;
        return -1;
    }

    if (rt->experimental_sqpoll_requested == 0U || rt->experimental_shard_rings != 0U) {
        return 0;
    }

    cpus = *cpus_inout;
    observed = *observed_inout;
    if (observed <= 1U) {
        rt->sqpoll_cpu_reserved = 0U;
        return 0;
    }

    if (rt->sqpoll_cpu >= 0) {
        reserved_cpu = (unsigned)rt->sqpoll_cpu;
        reserved_index = llam_find_cpu_index(cpus, observed, reserved_cpu);
        if (reserved_index < 0) {
            errno = EINVAL;
            return -1;
        }
    } else {
        reserved_index = (int)(observed - 1U);
        reserved_cpu = cpus[reserved_index];
        rt->sqpoll_cpu = (int)reserved_cpu;
    }

    filtered = calloc(observed - 1U, sizeof(*filtered));
    if (filtered == NULL) {
        errno = ENOMEM;
        return -1;
    }

    for (src = 0; src < observed; ++src) {
        if ((int)src == reserved_index) {
            continue;
        }
        filtered[dst++] = cpus[src];
    }

    free(cpus);
    *cpus_inout = filtered;
    *observed_inout = observed - 1U;
    rt->sqpoll_cpu_reserved = 1U;
    return 0;
}

/* Caller owns the lifecycle gate and all unpublished runtime storage. */
static int llam_runtime_finish_init(llam_runtime_t *rt) {
    int rc;
#if defined(LLAM_ENABLE_TEST_HOOKS)
    if (atomic_exchange_explicit(&g_llam_runtime_test_fail_ctrl_thread_start,
                                 false, memory_order_acq_rel)) {
        errno = EAGAIN;
        return -1;
    }
#endif
    rc = pthread_create(&rt->ctrl_thread, NULL, llam_ctrl_worker_main, rt);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    rt->ctrl_thread_started = true;
    atomic_store_explicit(&rt->initialized, true, memory_order_release);
    return 0;
}

/**
 * @brief Initialize one LLAM runtime instance.
 *
 * Each runtime instance may be initialized only once at a time. This function
 * consumes caller options, applies environment overrides, allocates scheduler
 * shards and I/O nodes, starts runtime-owned background workers, and references
 * process diagnostics shared by peer runtimes. The final @c initialized flag is
 * published only after all required subsystems are ready.
 *
 * @param opts Optional runtime options. Passing @c NULL uses non-deterministic
 *             balanced defaults with environment overrides still honored.
 * @param opts_size Size of the caller's option struct when @p opts is non-NULL.
 *
 * @return 0 on success.
 * @return -1 with @c errno set on invalid state, CPU discovery failure,
 *         allocation failure, pthread failure, I/O setup failure, or signal
 *         handler installation failure.
 *
 * @see llam_runtime_shutdown
 * @see llam_run
 */
static int llam_runtime_init_ex_rt_unlocked(llam_runtime_t *rt,
                                            const llam_runtime_opts_t *opts,
                                            size_t opts_size,
                                            bool heap_allocated,
                                            llam_execution_lease_mode_t lease_mode,
                                            size_t managed_worker_count,
                                            unsigned compatibility_processors,
                                            const llam_preempt_opts_t *managed_opts) {
    llam_runtime_opts_t raw_opts;
    llam_runtime_opts_t opts_storage;
    unsigned i;
    unsigned observed;
    unsigned observed_total;
    unsigned initial_online_shards;
    unsigned locality_nodes = 0U;
    unsigned *cpus = NULL;
    unsigned *locality_node_ids;
    unsigned *io_node_ids = NULL;
    size_t slice_size;
    size_t mapping_size;
    const char *light_safepoint_env;
    const char *spawn_fanout_env;
    const char *task_list_eager_env;
    unsigned cheap_safepoint_default;
    unsigned task_list_eager_default;
    size_t opts_copy_size;
    uint64_t experimental_flags;
    unsigned timer_heap_prewarm;
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64
    unsigned windows_unsafe_skip_scheduler_simd;
    unsigned windows_unsafe_skip_task_simd;
#endif
#if LLAM_ARCH_AARCH64
    unsigned aarch64_unsafe_skip_scheduler_simd;
#endif
    int rc;

    if (rt == NULL) {
        errno = EINVAL;
        return -1;
    }

    if (opts != NULL) {
        /*
         * Inbound options are ABI-prefix structs.  Copy only the caller's known
         * prefix into a full local object, then read each field behind a
         * prefix-size guard so old bindings can initialize a newer library.
         */
        if (opts_size == 0U) {
            errno = EINVAL;
            return -1;
        }
        memset(&raw_opts, 0, sizeof(raw_opts));
        opts_copy_size = opts_size < sizeof(raw_opts) ? opts_size : sizeof(raw_opts);
        memcpy(&raw_opts, opts, opts_copy_size);

        memset(&opts_storage, 0, sizeof(opts_storage));
        opts_storage.deterministic = 0U;
        opts_storage.sqpoll_cpu = -1;
        opts_storage.profile = LLAM_RUNTIME_PROFILE_BALANCED;
        opts_storage.preempt_mode = LLAM_PREEMPT_AUTO;
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, deterministic)) {
            opts_storage.deterministic = raw_opts.deterministic;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, forced_yield_every)) {
            opts_storage.forced_yield_every = raw_opts.forced_yield_every;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, experimental_flags)) {
            opts_storage.experimental_flags = raw_opts.experimental_flags;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, idle_spin_ns)) {
            opts_storage.idle_spin_ns = raw_opts.idle_spin_ns;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, idle_spin_max_iters)) {
            opts_storage.idle_spin_max_iters = raw_opts.idle_spin_max_iters;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, sqpoll_cpu)) {
            opts_storage.sqpoll_cpu = raw_opts.sqpoll_cpu;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, profile)) {
            opts_storage.profile = raw_opts.profile;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, reserved0)) {
            opts_storage.reserved0 = raw_opts.reserved0;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, preempt_mode)) {
            opts_storage.preempt_mode = raw_opts.preempt_mode;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, preempt_poll_period)) {
            opts_storage.preempt_poll_period = raw_opts.preempt_poll_period;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, preempt_quantum_ns)) {
            opts_storage.preempt_quantum_ns = raw_opts.preempt_quantum_ns;
        }
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, worker_count))
            opts_storage.worker_count = raw_opts.worker_count;
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, blocking_worker_count))
            opts_storage.blocking_worker_count = raw_opts.blocking_worker_count;
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, max_tasks))
            opts_storage.max_tasks = raw_opts.max_tasks;
        if (LLAM_RUNTIME_OPTS_PREFIX_HAS_FIELD(opts_size, max_blocking_jobs))
            opts_storage.max_blocking_jobs = raw_opts.max_blocking_jobs;
        opts = &opts_storage;
        if (opts->blocking_worker_count > 1024U ||
            (opts->deterministic != 0U && opts->worker_count > 1U)) {
            errno = EINVAL;
            return -1;
        }
        if (!llam_public_runtime_profile_valid(opts->profile)) {
            errno = EINVAL;
            return -1;
        }
        if (!llam_public_preempt_mode_valid(opts->preempt_mode)) {
            errno = EINVAL;
            return -1;
        }
    }

    if (atomic_load_explicit(&rt->initialized, memory_order_acquire) ||
        llam_runtime_check_handle(rt) == 0) {
        errno = EBUSY;
        return -1;
    }

    memset(rt, 0, sizeof(*rt));
    rt->execution_lease_mode = lease_mode;
    rt->managed_policy_pools = managed_opts != NULL || compatibility_processors != 0U;
    rt->compatibility_processor_count = compatibility_processors;
    atomic_init(&rt->async_preempt_enabled, 0U);
    llam_preempt_capabilities_init(rt);
    if (llam_runtime_register_handle(rt, heap_allocated) != 0) {
        return -1;
    }
    g_llam_tls_shard = NULL;
    g_llam_tls_worker = NULL;
    g_llam_tls_processor = NULL;
    g_llam_tls_task = NULL;
    g_llam_tls_scheduler_ctx = NULL;
    rt->init_thread = pthread_self();
#if defined(__linux__)
    if (pthread_getaffinity_np(rt->init_thread, sizeof(rt->init_thread_affinity), &rt->init_thread_affinity) == 0) {
        rt->init_thread_affinity_valid = true;
    }
#endif
#if LLAM_RUNTIME_BACKEND_WINDOWS
    {
        WSADATA wsa_data;
        int wsa_rc = WSAStartup(MAKEWORD(2, 2), &wsa_data);

        if (wsa_rc != 0) {
            errno = llam_windows_wsa_error_to_errno(wsa_rc);
            llam_runtime_unregister_handle(rt);
            memset(rt, 0, sizeof(*rt));
            return -1;
        }
        rt->winsock_started = true;
    }
#endif

    errno = 0;
    observed = llam_count_allowed_cpus(&cpus);
    if (observed == 0U) {
        int saved_errno = errno != 0 ? errno : ENODEV;

        if (errno == 0) {
            errno = ENODEV;
        }
        return llam_runtime_init_fail_registered(rt, saved_errno);
    }
    observed_total = observed;

    /*
     * From this point on, runtime policy is resolved once and stored on the
     * runtime object. Hot paths read these plain fields instead of re-checking
     * environment variables or caller option structs.
     */
    experimental_flags = opts != NULL ? opts->experimental_flags : 0U;
    rt->deterministic = opts != NULL ? (opts->deterministic != 0U) : 0U;
    rt->forced_yield_every = opts != NULL ? opts->forced_yield_every : 0U;
    rt->experimental_shard_rings =
        (experimental_flags & LLAM_RUNTIME_EXPERIMENTAL_F_WORKER_RINGS) != 0U ? 1U : 0U;
    rt->experimental_shard_rings_multishot =
        (experimental_flags & LLAM_RUNTIME_EXPERIMENTAL_F_WORKER_RINGS_MULTISHOT) != 0U ? 1U : 0U;
    rt->experimental_dynamic_shards =
        (experimental_flags & LLAM_RUNTIME_EXPERIMENTAL_F_DYNAMIC_WORKERS) != 0U ? 1U : 0U;
    rt->experimental_lockfree_normq =
        (experimental_flags & LLAM_RUNTIME_EXPERIMENTAL_F_LOCKFREE_NORMQ) != 0U ? 1U : 0U;
    rt->experimental_huge_alloc_requested =
        (experimental_flags & LLAM_RUNTIME_EXPERIMENTAL_F_HUGE_ALLOC) != 0U ? 1U : 0U;
    rt->idle_spin_ns = opts != NULL ? opts->idle_spin_ns : 0U;
    rt->idle_spin_max_iters = opts != NULL ? opts->idle_spin_max_iters : 0U;
    rt->experimental_sqpoll_requested =
        (experimental_flags & LLAM_RUNTIME_EXPERIMENTAL_F_SQPOLL) != 0U ? 1U : 0U;
    rt->sqpoll_cpu = opts != NULL ? opts->sqpoll_cpu : -1;
    rt->profile =
        llam_runtime_profile_from_env(opts != NULL ? (llam_runtime_profile_t)opts->profile : LLAM_RUNTIME_PROFILE_BALANCED);
    rt->preempt_mode = llam_runtime_preempt_mode_from_env(opts != NULL ? opts->preempt_mode : LLAM_PREEMPT_AUTO);
    rt->async_preempt_signal = 0;
    rt->async_preempt_ranges = NULL;
    rt->async_preempt_range_count = 0U;
    rt->async_preempt_range_capacity = 0U;
#if defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT) && \
    ((defined(__linux__) && defined(__x86_64__)) || (LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64) || LLAM_ASYNC_CONTEXT_SHARED)
    rt->async_preempt_control = NULL;
#endif
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    rt->windows_async_range_generation = 0U;
#endif
    rt->preempt_quantum_ns = opts != NULL ? opts->preempt_quantum_ns : 0U;
    rt->preempt_quantum_ns =
        llam_runtime_env_u64("LLAM_PREEMPT_QUANTUM_NS", rt->preempt_quantum_ns, 1000000000ULL);
    light_safepoint_env = llam_env_get("LLAM_DIAG_LIGHT_SAFEPOINT");
    rt->trace_events_enabled = llam_runtime_env_flag("LLAM_TRACE_EVENTS", 0U);
    rt->wake_latency_metrics_enabled = llam_runtime_env_flag("LLAM_WAKE_LATENCY_METRICS", 0U);
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64
    windows_unsafe_skip_scheduler_simd = llam_runtime_env_flag("LLAM_WINDOWS_UNSAFE_SKIP_SCHEDULER_SIMD", 0U);
    windows_unsafe_skip_task_simd = llam_runtime_env_flag("LLAM_WINDOWS_UNSAFE_SKIP_TASK_SIMD", 0U);
    rt->windows_unsafe_skip_task_simd = windows_unsafe_skip_task_simd;
#endif
#if LLAM_ARCH_AARCH64
    aarch64_unsafe_skip_scheduler_simd =
        llam_runtime_env_flag("LLAM_AARCH64_UNSAFE_SKIP_SCHEDULER_SIMD", 0U) ||
        llam_runtime_env_flag("LLAM_ARM64_UNSAFE_SKIP_SCHEDULER_SIMD", 0U);
#endif
    rt->stack_sampling_enabled =
        llam_runtime_env_flag("LLAM_STACK_SAMPLING", 0U) ||
        (light_safepoint_env != NULL &&
         light_safepoint_env[0] != '\0' &&
         llam_env_flag_value(light_safepoint_env, 1U) == 0U) ||
        llam_runtime_env_flag("LLAM_STRICT_SAFEPOINT", 0U);
    rt->run_timing_enabled =
        llam_runtime_env_flag("LLAM_RUN_TIMING", 0U) ||
        rt->stack_sampling_enabled != 0U;
    task_list_eager_default = rt->profile == LLAM_RUNTIME_PROFILE_DEBUG_SAFE ? 1U : 0U;
    task_list_eager_env = llam_env_get("LLAM_TASK_LIST_EAGER");
    if (task_list_eager_env != NULL && task_list_eager_env[0] != '\0') {
        rt->task_list_eager = llam_env_flag_value(task_list_eager_env, task_list_eager_default) != 0U ? 1U : 0U;
    } else {
        rt->task_list_eager = task_list_eager_default;
    }
    rt->direct_handoff_stats_enabled = llam_runtime_env_flag("LLAM_DIRECT_HANDOFF_STATS", 0U);
    rt->direct_handoff_stats_sample_mask = 0U;
    rt->autotune_wake_latency_sample_mask = 0U;
#if LLAM_RUNTIME_BACKEND_WINDOWS
    rt->direct_handoff_burst = llam_runtime_env_u32("LLAM_YIELD_DIRECT_HANDOFF_BURST", 64U, 65535U);
#elif LLAM_RUNTIME_BACKEND_LINUX || LLAM_RUNTIME_BACKEND_KQUEUE
    rt->direct_handoff_burst = llam_runtime_env_u32("LLAM_YIELD_DIRECT_HANDOFF_BURST", 64U, 65535U);
#else
    rt->direct_handoff_burst = llam_runtime_env_u32("LLAM_YIELD_DIRECT_HANDOFF_BURST", 0U, 65535U);
#endif
    atomic_init(&rt->direct_handoff_budget, rt->direct_handoff_burst);
#if defined(__APPLE__)
    /*
     * Darwin sleep fanout benefits from direct handoff while timers are armed,
     * but the bounded burst above still returns to the scheduler frequently
     * enough to fire near-deadline timers.
     */
    rt->direct_handoff_allow_timers =
        llam_runtime_env_flag("LLAM_YIELD_DIRECT_HANDOFF_ALLOW_TIMERS",
                            rt->profile == LLAM_RUNTIME_PROFILE_DEBUG_SAFE ? 0U : 1U);
#else
    rt->direct_handoff_allow_timers =
        llam_runtime_env_flag("LLAM_YIELD_DIRECT_HANDOFF_ALLOW_TIMERS", 0U);
#endif
    cheap_safepoint_default = llam_runtime_env_flag("LLAM_STRICT_SAFEPOINT", 0U) != 0U ? 0U : 1U;
    if (light_safepoint_env != NULL && light_safepoint_env[0] != '\0') {
        rt->cheap_safepoint = llam_env_flag_value(light_safepoint_env, cheap_safepoint_default) != 0U ? 1U : 0U;
    } else {
        rt->cheap_safepoint = cheap_safepoint_default;
    }
    rt->safepoint_clock_period = rt->profile == LLAM_RUNTIME_PROFILE_RELEASE_FAST ? 128U : 32U;
    if (rt->profile == LLAM_RUNTIME_PROFILE_IO_LATENCY) {
        rt->safepoint_clock_period = 64U;
    }
    if (rt->profile == LLAM_RUNTIME_PROFILE_DEBUG_SAFE) {
        rt->safepoint_clock_period = 1U;
    }
    rt->safepoint_clock_period =
        llam_runtime_env_u32("LLAM_SAFEPOINT_CLOCK_PERIOD", rt->safepoint_clock_period, 4096U);
#if LLAM_RUNTIME_BACKEND_WINDOWS
    rt->preempt_poll_period = rt->profile == LLAM_RUNTIME_PROFILE_IO_LATENCY ? 16U : 32U;
#elif defined(__APPLE__)
    rt->preempt_poll_period = rt->profile == LLAM_RUNTIME_PROFILE_RELEASE_FAST ? 16U : 8U;
    if (rt->profile == LLAM_RUNTIME_PROFILE_IO_LATENCY) {
        rt->preempt_poll_period = 16U;
    }
#else
    rt->preempt_poll_period = rt->profile == LLAM_RUNTIME_PROFILE_RELEASE_FAST ? 4U : 1U;
    if (rt->profile == LLAM_RUNTIME_PROFILE_IO_LATENCY) {
        rt->preempt_poll_period = 4U;
    }
#endif
    if (rt->profile == LLAM_RUNTIME_PROFILE_DEBUG_SAFE) {
        rt->preempt_poll_period = 1U;
    }
    if (opts != NULL && opts->preempt_poll_period != 0U) {
        rt->preempt_poll_period = opts->preempt_poll_period > 4096U ? 4096U : opts->preempt_poll_period;
    }
    rt->preempt_poll_period = llam_runtime_env_u32("LLAM_PREEMPT_POLL_PERIOD", rt->preempt_poll_period, 4096U);
    if (rt->preempt_mode == LLAM_PREEMPT_OFF) {
        rt->preempt_poll_period = 0U;
    } else if (rt->preempt_mode == LLAM_PREEMPT_STRICT) {
        rt->preempt_poll_period = 1U;
        rt->safepoint_clock_period = 1U;
    }
    rt->wake_handoff_enabled =
        llam_runtime_env_flag("LLAM_WAKE_HANDOFF",
                            rt->profile == LLAM_RUNTIME_PROFILE_DEBUG_SAFE ? 0U : 1U);
    rt->channel_local_handoff_enabled =
        llam_runtime_env_flag("LLAM_CHANNEL_LOCAL_HANDOFF", rt->wake_handoff_enabled);
    rt->channel_safepoint_interval =
        rt->profile == LLAM_RUNTIME_PROFILE_DEBUG_SAFE
            ? 1U
            : (rt->profile == LLAM_RUNTIME_PROFILE_RELEASE_FAST ? 64U : 32U);
    if (rt->profile == LLAM_RUNTIME_PROFILE_IO_LATENCY) {
        rt->channel_safepoint_interval = 32U;
    }
    rt->channel_safepoint_interval =
        llam_runtime_env_u32("LLAM_CHANNEL_SAFEPOINT_INTERVAL", rt->channel_safepoint_interval, 65536U);
    if (rt->channel_safepoint_interval == 0U) {
        rt->channel_safepoint_interval = 1U;
    }
    timer_heap_prewarm = rt->profile == LLAM_RUNTIME_PROFILE_RELEASE_FAST
                             ? 1024U
                             : (rt->profile == LLAM_RUNTIME_PROFILE_DEBUG_SAFE ? 0U : 512U);
    timer_heap_prewarm = llam_runtime_env_u32("LLAM_TIMER_HEAP_PREWARM", timer_heap_prewarm, 1048576U);
    /*
     * Some experimental policies are mutually exclusive because they assume a
     * specific ownership model for workers or kernel submission threads.  Resolve
     * those conflicts during init so backends see a single coherent policy.
     */
    if (rt->experimental_shard_rings != 0U) {
        rt->experimental_sqpoll_requested = 0U;
    }
    if (rt->deterministic != 0U || observed < 2U ||
        (observed == 2U && lease_mode != LLAM_EXECUTION_LEASE_REGISTERED)) {
        rt->experimental_dynamic_shards = 0U;
    }
    if (llam_runtime_reserve_sqpoll_cpu(rt, &cpus, &observed) != 0) {
        int saved_errno = errno;

        free(cpus);
        return llam_runtime_init_fail_registered(rt, saved_errno);
    }
    rt->observed_shards = observed_total;
    if (opts != NULL && opts->worker_count > observed) {
        free(cpus);
        return llam_runtime_init_fail_registered(rt, EINVAL);
    }
    rt->portable_processor_count = opts != NULL && opts->worker_count != 0U
                                      ? opts->worker_count
                                      : (rt->deterministic != 0U ? 1U : observed);
    rt->max_tasks = opts != NULL ? opts->max_tasks : 0U;
    rt->max_blocking_jobs = opts != NULL ? opts->max_blocking_jobs : 0U;
    atomic_init(&rt->admitted_tasks, 0U);
    atomic_init(&rt->draining, false);
    if (compatibility_processors > UINT_MAX - rt->portable_processor_count) {
        free(cpus);
        return llam_runtime_init_fail_registered(rt, EOVERFLOW);
    }
    rt->active_shards = rt->portable_processor_count + compatibility_processors;
#if LLAM_RUNTIME_BACKEND_WINDOWS
    rt->direct_handoff_live_limit =
        llam_runtime_env_u32("LLAM_YIELD_DIRECT_HANDOFF_LIVE_LIMIT",
                            rt->active_shards <= 2U ? 0U : 16U,
                            1048576U);
#else
    rt->direct_handoff_live_limit =
        llam_runtime_env_u32("LLAM_YIELD_DIRECT_HANDOFF_LIVE_LIMIT", 0U, 1048576U);
#endif
#if LLAM_RUNTIME_BACKEND_WINDOWS
    /* Windows needs earlier kicks to avoid lock-free fanout starvation. */
    rt->spawn_fanout_wake_interval =
        rt->profile == LLAM_RUNTIME_PROFILE_DEBUG_SAFE ? 0U : 128U;
    rt->spawn_fanout_adaptive = llam_runtime_env_flag("LLAM_SPAWN_FANOUT_ADAPTIVE", 0U);
#else
    rt->spawn_fanout_wake_interval = 0U;
    rt->spawn_fanout_adaptive = llam_runtime_env_flag("LLAM_SPAWN_FANOUT_ADAPTIVE", 0U);
#endif
    spawn_fanout_env = llam_env_get("LLAM_SPAWN_FANOUT_WAKE_INTERVAL");
    rt->spawn_fanout_wake_interval_forced =
        spawn_fanout_env != NULL && spawn_fanout_env[0] != '\0' ? 1U : 0U;
    rt->spawn_fanout_wake_interval =
        llam_runtime_env_u32("LLAM_SPAWN_FANOUT_WAKE_INTERVAL", rt->spawn_fanout_wake_interval, 65535U);
    initial_online_shards = rt->active_shards;
    rt->dynamic_online_floor = rt->portable_processor_count;
    if (rt->experimental_dynamic_shards != 0U) {
        unsigned floor_basis = (rt->sqpoll_cpu_reserved != 0U && rt->observed_shards > rt->active_shards)
                                   ? rt->observed_shards
                                   : rt->portable_processor_count;

        if (lease_mode == LLAM_EXECUTION_LEASE_REGISTERED) {
            rt->dynamic_online_floor = floor_basis / 2U + floor_basis % 2U;
        } else if (floor_basis > 8U) {
            rt->dynamic_online_floor = llam_max_unsigned(4U, floor_basis / 2U);
        } else if (floor_basis > 4U) {
            rt->dynamic_online_floor = 4U;
        } else {
            rt->dynamic_online_floor = rt->portable_processor_count;
        }
        if (rt->dynamic_online_floor > rt->portable_processor_count) {
            rt->dynamic_online_floor = rt->portable_processor_count;
        }
        initial_online_shards = rt->dynamic_online_floor + rt->compatibility_processor_count;
    }
    rt->dynamic_online_floor += rt->compatibility_processor_count;
    atomic_store(&rt->online_shards, initial_online_shards);
    atomic_store(&rt->online_shards_min, initial_online_shards);
    atomic_store(&rt->online_shards_max, initial_online_shards);
    atomic_store(&rt->steal_pause_active, 0U);
    atomic_store(&rt->steal_pause_request_sequence, 0U);
    atomic_store(&rt->live_tasks, 0U);
    atomic_store(&rt->live_task_shards, 0U);
    atomic_store(&rt->active_io_waiters, 0U);
    atomic_store(&rt->deferred_fatal_pending, 0U);
    atomic_store_explicit(&rt->next_spawn_shard, 0U, memory_order_relaxed);
    rt->allowed_cpus = cpus;
    (void)llam_detect_xsave_support(rt);
    slice_size = LLAM_ALTSTACK_BYTES;
    if (slice_size < (size_t)SIGSTKSZ) {
        slice_size = (size_t)SIGSTKSZ;
    }
    if (slice_size > SIZE_MAX / 2U) {
        return llam_runtime_init_fail_registered(rt, ENOMEM);
    }
    mapping_size = slice_size * 2U;

    rt->shards = calloc(rt->active_shards, sizeof(*rt->shards));
    if (rt->shards == NULL) {
        /*
         * rt->allowed_cpus was already published for partial-init cleanup.
         * Let shutdown consume it exactly once; freeing @c cpus directly here
         * leaves a dangling runtime pointer and makes caller cleanup double-free.
         */
        llam_runtime_abort_init(rt);
        errno = ENOMEM;
        return -1;
    }
    /*
     * Shutdown always walks the full published shard array. Prime every P
     * wake descriptor before any later allocation can fail; otherwise
     * untouched calloc-backed entries look like fd 0 and partial-init cleanup
     * can close the caller's stdin.
     */
    for (i = 0; i < rt->active_shards; ++i) {
        llam_processor_t *processor = &rt->shards[i].processor;

        processor->event_fd = -1;
        processor->owner_record.owner_m = NULL;
        processor->owner_record.worker_incarnation = 0U;
        processor->owner_record.lease_projection_epoch = 0U;
        processor->owner_record.p_generation = 0U;
        processor->owner_record.lease_state = LLAM_LEASE_REDIRECTED_NO_EXECUTOR;
        processor->owner_record.state = LLAM_PROCESSOR_OWNER_FREE;
        atomic_init(&processor->online, 0U);
        atomic_init(&processor->event_pending, 0U);
    }

    if (llam_worker_registry_init(rt, managed_worker_count) != 0) {
        int saved_errno = errno;
        llam_runtime_abort_init(rt);
        errno = saved_errno;
        return -1;
    }

    locality_node_ids = calloc(rt->active_shards, sizeof(*locality_node_ids));
    if (locality_node_ids == NULL) {
        /*
         * The runtime is already registered and owns rt->allowed_cpus/shards.
         * Reuse normal partial-init teardown so the live handle registry cannot
         * retain a pointer to zeroed storage.
         */
        llam_runtime_abort_init(rt);
        errno = ENOMEM;
        return -1;
    }
    if (rt->experimental_shard_rings != 0U) {
        io_node_ids = calloc(rt->active_shards, sizeof(*io_node_ids));
        if (io_node_ids == NULL) {
            free(locality_node_ids);
            llam_runtime_abort_init(rt);
            errno = ENOMEM;
            return -1;
        }
    }

    for (i = 0; i < rt->active_shards; ++i) {
        unsigned kernel_node_id = llam_detect_cpu_node(rt->allowed_cpus[i % observed]);
        unsigned node_index = llam_find_or_add_node_id(locality_node_ids, &locality_nodes, rt->active_shards, kernel_node_id);

        rt->shards[i].runtime = rt;
        rt->shards[i].id = i;
        rt->shards[i].processor.runtime = rt;
        rt->shards[i].processor.compat_shard = &rt->shards[i];
        rt->shards[i].processor.id = i;
        rt->shards[i].processor.cpu_id = rt->allowed_cpus[i % observed];
        rt->shards[i].processor.node_index = node_index;
        rt->shards[i].processor.io_node_index =
            rt->experimental_shard_rings != 0U ? i : node_index;
        rt->shards[i].primary_worker.compat_shard = &rt->shards[i];
        rt->shards[i].primary_worker.associated_processor = &rt->shards[i].processor;
        rt->shards[i].primary_worker.role = i < rt->portable_processor_count
            ? LLAM_WORKER_ROLE_PRIMARY : LLAM_WORKER_ROLE_LEGACY_COMPAT;
        atomic_init(&rt->shards[i].primary_worker.managed_reservation, 0U);
        atomic_init(&rt->shards[i].primary_worker.managed_slot_used, false);
        atomic_init(&rt->shards[i].primary_worker.managed_slot_closing, false);
        atomic_init(&rt->shards[i].primary_worker.incarnation, 0U);
        memset(&rt->shards[i].primary_worker.native_thread,
               0,
               sizeof(rt->shards[i].primary_worker.native_thread));
        atomic_init(&rt->shards[i].primary_worker.native_thread_live, false);
        atomic_init(&rt->shards[i].primary_worker.binding_incarnation, 0U);
        atomic_init(&rt->shards[i].primary_worker.lease_reacquire_pending, false);
        atomic_init(&rt->shards[i].primary_worker.active_g, NULL);
        atomic_init(&rt->shards[i].primary_worker.current_p, NULL);
        atomic_init(&rt->shards[i].primary_worker.execution_state,
                    LLAM_WORKER_EXEC_IDLE);
        atomic_init(&rt->shards[i].primary_worker.runtime_critical_depth, 0U);
        atomic_init(&rt->shards[i].primary_worker.preempt_disable_depth, 0U);
        llam_native_domain_worker_init(&rt->shards[i].primary_worker);
        atomic_init(&rt->shards[i].primary_worker.run_generation, 0U);
        atomic_init(&rt->shards[i].primary_worker.async_preempt_state, 0U);
        rt->shards[i].primary_worker.async_preempt_control = NULL;
        atomic_init(&rt->shards[i].primary_worker.async_preempt_ticket_lease_epoch, 0U);
        atomic_init(&rt->shards[i].primary_worker.async_preempt_ticket_generation, 0U);
        rt->shards[i].primary_worker.foreign_token_generation = 0U;
        memset(&rt->shards[i].primary_worker.foreign_token,
               0,
               sizeof(rt->shards[i].primary_worker.foreign_token));
        atomic_init(&rt->shards[i].primary_worker.last_run_started_ns, 0U);
        atomic_init(&rt->shards[i].primary_worker.last_safepoint_ns, 0U);
        atomic_init(&rt->shards[i].primary_worker.last_idle_wake_ns, 0U);
        rt->shards[i].opaque_helper_worker.compat_shard = &rt->shards[i];
        rt->shards[i].opaque_helper_worker.associated_processor = &rt->shards[i].processor;
        rt->shards[i].opaque_helper_worker.role = LLAM_WORKER_ROLE_OPAQUE_HELPER;
        atomic_init(&rt->shards[i].opaque_helper_worker.managed_reservation, 0U);
        atomic_init(&rt->shards[i].opaque_helper_worker.managed_slot_used, false);
        atomic_init(&rt->shards[i].opaque_helper_worker.managed_slot_closing, false);
        atomic_init(&rt->shards[i].opaque_helper_worker.incarnation, 0U);
        memset(&rt->shards[i].opaque_helper_worker.native_thread,
               0,
               sizeof(rt->shards[i].opaque_helper_worker.native_thread));
        atomic_init(&rt->shards[i].opaque_helper_worker.native_thread_live, false);
        atomic_init(&rt->shards[i].opaque_helper_worker.binding_incarnation, 0U);
        atomic_init(&rt->shards[i].opaque_helper_worker.lease_reacquire_pending, false);
        atomic_init(&rt->shards[i].opaque_helper_worker.active_g, NULL);
        atomic_init(&rt->shards[i].opaque_helper_worker.current_p, NULL);
        atomic_init(&rt->shards[i].opaque_helper_worker.execution_state,
                    LLAM_WORKER_EXEC_IDLE);
        atomic_init(&rt->shards[i].opaque_helper_worker.runtime_critical_depth, 0U);
        atomic_init(&rt->shards[i].opaque_helper_worker.preempt_disable_depth, 0U);
        llam_native_domain_worker_init(&rt->shards[i].opaque_helper_worker);
        atomic_init(&rt->shards[i].opaque_helper_worker.run_generation, 0U);
        atomic_init(&rt->shards[i].opaque_helper_worker.async_preempt_state, 0U);
        rt->shards[i].opaque_helper_worker.async_preempt_control = NULL;
        atomic_init(&rt->shards[i].opaque_helper_worker.async_preempt_ticket_lease_epoch, 0U);
        atomic_init(&rt->shards[i].opaque_helper_worker.async_preempt_ticket_generation, 0U);
        rt->shards[i].opaque_helper_worker.foreign_token_generation = 0U;
        memset(&rt->shards[i].opaque_helper_worker.foreign_token,
               0,
               sizeof(rt->shards[i].opaque_helper_worker.foreign_token));
        atomic_init(&rt->shards[i].opaque_helper_worker.last_run_started_ns, 0U);
        atomic_init(&rt->shards[i].opaque_helper_worker.last_safepoint_ns, 0U);
        atomic_init(&rt->shards[i].opaque_helper_worker.last_idle_wake_ns, 0U);
        atomic_init(&rt->shards[i].opaque_helper_exit_ack, false);
        llam_legacy_lease_init(&rt->shards[i]);
        llam_metrics_init(&rt->shards[i].metrics);
        llam_trace_ring_init(&rt->shards[i]);
        atomic_store_explicit(&rt->shards[i].processor.online,
                              (i < initial_online_shards - rt->compatibility_processor_count ||
                               i >= rt->portable_processor_count) ? 1U : 0U,
                              memory_order_relaxed);
        atomic_init(&rt->shards[i].inflight_io_waiters, 0U);
        atomic_init(&rt->shards[i].merge_pause_requested, 0U);
        atomic_init(&rt->shards[i].merge_pause_ack, 0U);
        atomic_init(&rt->shards[i].merge_pause_request_sequence, 0U);
        atomic_init(&rt->shards[i].merge_pause_ack_sequence, 0U);
        atomic_init(&rt->shards[i].merge_pause_ack_lease_epoch, 0U);
        atomic_init(&rt->shards[i].merge_pause_ack_worker_incarnation, 0U);
        atomic_init(&rt->shards[i].steal_pause_ack, 0U);
        atomic_init(&rt->shards[i].steal_pause_request_sequence, 0U);
        atomic_init(&rt->shards[i].steal_pause_ack_sequence, 0U);
        atomic_init(&rt->shards[i].steal_pause_ack_lease_epoch, 0U);
        atomic_init(&rt->shards[i].steal_pause_ack_worker_incarnation, 0U);
        atomic_init(&rt->shards[i].live_tasks, 0U);
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
        rt->shards[i].windows_async_retire_head = NULL;
        atomic_init(&rt->shards[i].windows_async_retire_count, 0U);
        atomic_init(&rt->shards[i].windows_async_execution_debt, 0U);
        rt->shards[i].windows_async_finalizer_head = NULL;
        atomic_init(&rt->shards[i].windows_async_finalizer_count, 0U);
#endif
        llam_cldeque_init(&rt->shards[i].processor.norm_cldeque);
        atomic_init(&rt->shards[i].processor.inject_depth, 0U);
        atomic_init(&rt->shards[i].processor.norm_depth, 0U);
        atomic_init(&rt->shards[i].processor.timer_count, 0U);
        atomic_init(&rt->shards[i].processor.timer_callbacks_active, 0U);
        if (timer_heap_prewarm > 0U) {
            rt->shards[i].processor.timer_heap =
                calloc(timer_heap_prewarm,
                       sizeof(*rt->shards[i].processor.timer_heap));
            if (rt->shards[i].processor.timer_heap == NULL) {
                free(io_node_ids);
                free(locality_node_ids);
                errno = ENOMEM;
                llam_runtime_abort_init(rt);
                return -1;
            }
            rt->shards[i].processor.timer_heap_cap = timer_heap_prewarm;
        }
        atomic_init(&rt->shards[i].opaque_helper_active_hint, 0U);
#if defined(__linux__)
        atomic_init(&rt->shards[i].opaque_helper_opaque_wait, 0U);
#endif
        rt->shards[i].opaque_redirect_target_id = UINT_MAX;
#if LLAM_RUNTIME_BACKEND_LINUX || LLAM_PLATFORM_WINDOWS || LLAM_RUNTIME_BACKEND_KQUEUE
        atomic_init(&rt->shards[i].opaque_wake_seq, 0U);
#endif
        if (io_node_ids != NULL) {
            io_node_ids[i] = kernel_node_id;
        }
        rt->shards[i].processor.event_fd = llam_wake_handle_create();
        if (rt->shards[i].processor.event_fd < 0) {
            free(io_node_ids);
            free(locality_node_ids);
            llam_runtime_abort_init(rt);
            return -1;
        }
        rc = pthread_mutex_init(&rt->shards[i].lock, NULL);
        if (rc != 0) {
            free(io_node_ids);
            free(locality_node_ids);
            errno = rc;
            llam_runtime_abort_init(rt);
            return -1;
        }
        rt->shards[i].lock_initialized = true;
        rc = pthread_mutex_init(&rt->shards[i].processor.stack_cache_lock, NULL);
        if (rc != 0) {
            free(io_node_ids);
            free(locality_node_ids);
            errno = rc;
            llam_runtime_abort_init(rt);
            return -1;
        }
        rt->shards[i].processor.stack_cache_lock_initialized = true;
        rc = pthread_mutex_init(&rt->shards[i].opaque_lock, NULL);
        if (rc != 0) {
            free(io_node_ids);
            free(locality_node_ids);
            errno = rc;
            llam_runtime_abort_init(rt);
            return -1;
        }
        rt->shards[i].opaque_lock_initialized = true;
        rc = pthread_cond_init(&rt->shards[i].opaque_cv, NULL);
        if (rc != 0) {
            free(io_node_ids);
            free(locality_node_ids);
            errno = rc;
            llam_runtime_abort_init(rt);
            return -1;
        }
        rt->shards[i].opaque_cv_initialized = true;
        if (llam_opaque_wake_init(&rt->shards[i]) != 0) {
            free(io_node_ids);
            free(locality_node_ids);
            llam_runtime_abort_init(rt);
            return -1;
        }
        {
            void *mapping = mmap(NULL,
                                 mapping_size,
                                 PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS,
                                 -1,
                                 0);
            uintptr_t mapping_base;
            uintptr_t mapping_end;
            uintptr_t primary_end;
            uintptr_t helper_base;
            uintptr_t helper_end;

            if (mapping == MAP_FAILED) {
                mapping = NULL;
                free(io_node_ids);
                free(locality_node_ids);
                llam_runtime_abort_init(rt);
                return -1;
            }
            mapping_base = (uintptr_t)mapping;
            if (mapping_base > UINTPTR_MAX - mapping_size ||
                mapping_base > UINTPTR_MAX - slice_size) {
                (void)munmap(mapping, mapping_size);
                free(io_node_ids);
                free(locality_node_ids);
                return llam_runtime_init_fail_registered(rt, ENOMEM);
            }
            mapping_end = mapping_base + mapping_size;
            helper_base = mapping_base + slice_size;
            primary_end = helper_base;
            if (helper_base > UINTPTR_MAX - slice_size) {
                (void)munmap(mapping, mapping_size);
                free(io_node_ids);
                free(locality_node_ids);
                return llam_runtime_init_fail_registered(rt, ENOMEM);
            }
            helper_end = helper_base + slice_size;
            if (mapping_end < mapping_base ||
                helper_base < mapping_base || helper_base > mapping_end ||
                primary_end < mapping_base || primary_end > mapping_end ||
                helper_end < helper_base || helper_end > mapping_end ||
                primary_end > helper_base) {
                (void)munmap(mapping, mapping_size);
                free(io_node_ids);
                free(locality_node_ids);
                return llam_runtime_init_fail_registered(rt, ENOMEM);
            }
            assert(primary_end <= mapping_end);
            assert(helper_end <= mapping_end);
            assert(primary_end <= helper_base);
            assert(mapping_base <= mapping_end);

            rt->shards[i].signal_stack_mapping = mapping;
            rt->shards[i].signal_stack_mapping_size = mapping_size;
            rt->shards[i].primary_worker.signal_stack = (void *)mapping_base;
            rt->shards[i].primary_worker.signal_stack_size = slice_size;
            rt->shards[i].opaque_helper_worker.signal_stack = (void *)helper_base;
            rt->shards[i].opaque_helper_worker.signal_stack_size = slice_size;
        }
        rt->shards[i].primary_worker.previous_sigaltstack.ss_flags = SS_DISABLE;
        rt->shards[i].opaque_helper_worker.previous_sigaltstack.ss_flags = SS_DISABLE;
        if (llam_allocator_init(&rt->shards[i].processor.allocator) != 0) {
            free(io_node_ids);
            free(locality_node_ids);
            llam_runtime_abort_init(rt);
            return -1;
        }
        if (llam_ctx_init_fp_state(&rt->shards[i].scheduler_ctx, rt) != 0 ||
            llam_ctx_init_fp_state(&rt->shards[i].opaque_scheduler_ctx, rt) != 0) {
            free(io_node_ids);
            free(locality_node_ids);
            llam_runtime_abort_init(rt);
            return -1;
        }
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64
        if (windows_unsafe_skip_scheduler_simd != 0U) {
            /*
             * Opt-in ceiling mode: task contexts still preserve XMM6-XMM15, but
             * scheduler contexts skip their own SIMD save/restore. This is not
             * the default because Windows x64 treats XMM6-XMM15 as callee-saved.
             */
            rt->shards[i].scheduler_ctx.simd_flags =
                LLAM_CTX_SIMD_F_SKIP_SAVE | LLAM_CTX_SIMD_F_SKIP_RESTORE;
            rt->shards[i].opaque_scheduler_ctx.simd_flags =
                LLAM_CTX_SIMD_F_SKIP_SAVE | LLAM_CTX_SIMD_F_SKIP_RESTORE;
        }
#endif
#if LLAM_ARCH_AARCH64
        if (aarch64_unsafe_skip_scheduler_simd != 0U) {
            /*
             * Opt-in ceiling mode: task contexts still preserve d8-d15 and
             * FPCR/FPSR, but scheduler contexts skip their own SIMD path.
             */
            rt->shards[i].scheduler_ctx.simd_flags =
                LLAM_CTX_SIMD_F_SKIP_SAVE | LLAM_CTX_SIMD_F_SKIP_RESTORE;
            rt->shards[i].opaque_scheduler_ctx.simd_flags =
                LLAM_CTX_SIMD_F_SKIP_SAVE | LLAM_CTX_SIMD_F_SKIP_RESTORE;
        }
#endif
    }
    llam_runtime_prewarm_task_allocators(rt);

    rt->active_nodes = rt->experimental_shard_rings != 0U ? rt->active_shards : locality_nodes;
    llam_autotune_init(rt);

    rt->kernel_node_ids = calloc(rt->active_nodes, sizeof(*rt->kernel_node_ids));
    if (rt->kernel_node_ids == NULL) {
        free(io_node_ids);
        free(locality_node_ids);
        llam_runtime_abort_init(rt);
        errno = ENOMEM;
        return -1;
    }
    rt->nodes = calloc(rt->active_nodes, sizeof(*rt->nodes));
    if (rt->nodes == NULL) {
        free(io_node_ids);
        free(locality_node_ids);
        llam_runtime_abort_init(rt);
        errno = ENOMEM;
        return -1;
    }
    /*
     * As with shards, node shutdown scans the entire published node array even
     * when init fails mid-loop. Preload invalid wake descriptors for untouched
     * nodes so cleanup cannot close fd 0.
     */
    for (i = 0; i < rt->active_nodes; ++i) {
        rt->nodes[i].event_fd = -1;
    }

    {
        const unsigned *node_ids =
            rt->experimental_shard_rings != 0U ? io_node_ids : locality_node_ids;

        if (node_ids == NULL) {
            free(io_node_ids);
            free(locality_node_ids);
            llam_runtime_abort_init(rt);
            errno = ENOMEM;
            return -1;
        }
        memcpy(rt->kernel_node_ids, node_ids, rt->active_nodes * sizeof(*node_ids));
    }
    free(io_node_ids);
    free(locality_node_ids);

    for (i = 0; i < rt->active_nodes; ++i) {
        rt->nodes[i].runtime = rt;
        rt->nodes[i].index = i;
        rt->nodes[i].kernel_node_id = rt->kernel_node_ids[i];
        rt->nodes[i].sqpoll_enabled = false;
        rt->nodes[i].sqpoll_cpu = UINT_MAX;
        atomic_init(&rt->nodes[i].submit_batches, 0U);
        atomic_init(&rt->nodes[i].submit_entries, 0U);
        atomic_init(&rt->nodes[i].submit_calls, 0U);
        atomic_init(&rt->nodes[i].submit_syscalls, 0U);
        atomic_init(&rt->nodes[i].windows_cancel_controls, 0U);
        atomic_init(&rt->nodes[i].windows_cancel_success, 0U);
        atomic_init(&rt->nodes[i].windows_cancel_failures, 0U);
        atomic_init(&rt->nodes[i].windows_cancel_not_found, 0U);
        atomic_init(&rt->nodes[i].max_submit_batch, 0U);
        atomic_init(&rt->nodes[i].last_cq_depth, 0U);
        atomic_init(&rt->nodes[i].max_cq_depth, 0U);
        atomic_init(&rt->nodes[i].unsupported_ops, 0U);
        atomic_init(&rt->nodes[i].provided_buf_acquires, 0U);
        atomic_init(&rt->nodes[i].provided_buf_returns, 0U);
        rt->nodes[i].event_fd = llam_wake_handle_create();
        if (rt->nodes[i].event_fd < 0) {
            llam_runtime_abort_init(rt);
            return -1;
        }
        rc = pthread_mutex_init(&rt->nodes[i].submit_lock, NULL);
        if (rc != 0) {
            errno = rc;
            llam_runtime_abort_init(rt);
            return -1;
        }
        rt->nodes[i].submit_lock_initialized = true;
        rc = pthread_mutex_init(&rt->nodes[i].windows_assoc_lock, NULL);
        if (rc != 0) {
            errno = rc;
            llam_runtime_abort_init(rt);
            return -1;
        }
        rt->nodes[i].windows_assoc_lock_initialized = true;
        rc = pthread_mutex_init(&rt->nodes[i].watch_lock, NULL);
        if (rc != 0) {
            errno = rc;
            llam_runtime_abort_init(rt);
            return -1;
        }
        rt->nodes[i].watch_lock_initialized = true;
        rc = pthread_mutex_init(&rt->nodes[i].recv_buf_lock, NULL);
        if (rc != 0) {
            errno = rc;
            llam_runtime_abort_init(rt);
            return -1;
        }
        rt->nodes[i].recv_buf_lock_initialized = true;
        if (llam_node_init_ring(rt, &rt->nodes[i]) == 0) {
            rt->nodes[i].ring_ready = true;
            llam_probe_ring_support(&rt->nodes[i]);
            (void)llam_node_setup_recv_buf_ring(&rt->nodes[i]);
            if (rt->experimental_shard_rings != 0U && rt->experimental_shard_rings_multishot == 0U) {
                rt->nodes[i].supports_multishot_recv = false;
                rt->nodes[i].supports_multishot_accept = false;
                rt->nodes[i].supports_multishot_poll = false;
            }
            if (pthread_create(&rt->nodes[i].thread, NULL, llam_io_worker_main, &rt->nodes[i]) == 0) {
                rt->nodes[i].thread_started = true;
            } else {
                io_uring_queue_exit(&rt->nodes[i].ring);
                rt->nodes[i].ring_ready = false;
            }
        }
    }

    rc = pthread_mutex_init(&rt->task_list_lock, NULL);
    if (rc != 0) {
        errno = rc;
        llam_runtime_abort_init(rt);
        return -1;
    }
    rt->task_list_lock_initialized = true;
    rc = pthread_mutex_init(&rt->stack_cache_lock, NULL);
    if (rc != 0) {
        errno = rc;
        llam_runtime_abort_init(rt);
        return -1;
    }
    rt->stack_cache_lock_initialized = true;
    llam_runtime_prewarm_stack_cache(rt);
#if defined(LLAM_ENABLE_TEST_HOOKS)
    if (atomic_exchange_explicit(&g_llam_runtime_test_fail_after_stack_cache_prewarm,
                                 false,
                                 memory_order_acq_rel)) {
        return llam_runtime_init_fail_registered(rt, ENOMEM);
    }
#endif

    rc = pthread_mutex_init(&rt->block_lock, NULL);
    if (rc != 0) {
        errno = rc;
        llam_runtime_abort_init(rt);
        return -1;
    }
    rt->block_lock_initialized = true;
    rc = pthread_cond_init(&rt->block_cv, NULL);
    if (rc != 0) {
        errno = rc;
        llam_runtime_abort_init(rt);
        return -1;
    }
    rt->block_cv_initialized = true;
    atomic_store(&rt->block_job_free, NULL);
    atomic_store(&rt->block_wake_seq, 0U);

    rc = pthread_mutex_init(&rt->overflow_lock, NULL);
    if (rc != 0) {
        errno = rc;
        llam_runtime_abort_init(rt);
        return -1;
    }
    rt->overflow_lock_initialized = true;
    atomic_store(&rt->overflow_depth, 0U);

#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    rc = pthread_mutex_init(&rt->windows_async_config_lock, NULL);
    if (rc != 0) {
        errno = rc;
        llam_runtime_abort_init(rt);
        return -1;
    }
    rt->windows_async_config_lock_initialized = true;
    rt->windows_async_host_spawn_admits = 0U;
#endif

    rt->block_worker_count = rt->active_shards < 4U ? rt->active_shards : 4U;
#if !defined(__linux__)
    rt->block_worker_count = rt->active_shards;
#endif
    if (rt->block_worker_count == 0U) {
        rt->block_worker_count = 1U;
    }
#if !defined(__linux__)
    if (rt->block_worker_count < 2U) {
        rt->block_worker_count = 2U;
    }
#endif
    if (opts != NULL && opts->blocking_worker_count != 0U)
        rt->block_worker_count = opts->blocking_worker_count;
    rt->block_threads = calloc(rt->block_worker_count, sizeof(*rt->block_threads));
    if (rt->block_threads == NULL) {
        llam_runtime_abort_init(rt);
        errno = ENOMEM;
        return -1;
    }

    for (i = 0; i < rt->block_worker_count; ++i) {
        rc = pthread_create(&rt->block_threads[i], NULL, llam_block_worker_main, rt);
        if (rc != 0) {
            errno = rc;
            llam_runtime_abort_init(rt);
            return -1;
        }
        // pthread_create does not promise to leave the output slot untouched on
        // failure, so shutdown must only join threads after confirmed starts.
        rt->block_threads_started = i + 1U;
    }

    if (llam_install_process_signal_handlers(rt) != 0) {
        llam_runtime_abort_init(rt);
        return -1;
    }

    /* Managed initialization remains unpublished while loader images are
     * inspected. The serialized wrapper completes that phase without holding
     * the process lifecycle lock across native loader operations. */
    if (managed_opts != NULL) return 0;
    rc = llam_runtime_finish_init(rt);
    if (rc != 0) llam_runtime_abort_init(rt);
    return rc;
}

static int llam_runtime_init_configured_rt(llam_runtime_t *rt,
                                           const llam_runtime_opts_t *opts,
                                           size_t opts_size,
                                           bool heap_allocated,
                                           llam_execution_lease_mode_t lease_mode,
                                           size_t managed_worker_count,
                                           unsigned compatibility_processors,
                                           const llam_preempt_opts_t *managed_opts) {
    LLAM_NATIVE_API_GUARD(-1);
    llam_shard_t *saved_tls_shard = g_llam_tls_shard;
    llam_worker_t *saved_tls_worker = g_llam_tls_worker;
    llam_processor_t *saved_tls_processor = g_llam_tls_processor;
    llam_task_t *saved_tls_task = g_llam_tls_task;
    llam_ctx_t *saved_tls_scheduler_ctx = g_llam_tls_scheduler_ctx;
    int rc;

    /*
     * initialized is only published after every subsystem is ready.  The
     * process-default wrapper preserves the historical non-reentrant EBUSY
     * contract, while heap-backed explicit runtimes wait for the short global
     * construction gate so two independent handles can both be created safely.
     */
    if (heap_allocated) {
        llam_runtime_lifecycle_lock();
    } else if (llam_runtime_lifecycle_trylock() != 0) {
        return -1;
    }
    rc = llam_runtime_init_ex_rt_unlocked(rt, opts, opts_size, heap_allocated,
                                         lease_mode, managed_worker_count, compatibility_processors, managed_opts);
    llam_runtime_lifecycle_unlock();
    if (rc == 0 && managed_opts != NULL) {
        /* Native image callbacks may create peer runtimes. Keep both loader
         * operations and catalog retirement outside the lifecycle gate.
         * initialized stays false, so public operations/destroy cannot enter. */
#if defined(LLAM_ENABLE_TEST_HOOKS)
        void (*hook)(llam_runtime_t *, void *) = g_llam_runtime_test_before_prepare;
        void *hook_arg = g_llam_runtime_test_before_prepare_arg;
        g_llam_runtime_test_before_prepare = NULL;
        g_llam_runtime_test_before_prepare_arg = NULL;
        if (hook != NULL) hook(rt, hook_arg);
#endif
        rc = llam_managed_catalog_prepare(rt, managed_opts);
        if (rc == 0) {
            llam_runtime_lifecycle_lock();
            rc = llam_runtime_finish_init(rt);
            llam_runtime_lifecycle_unlock();
        }
        if (rc != 0) llam_runtime_abort_init(rt);
    }

    /*
     * The init body clears TLS while constructing a runtime so partial-init
     * cleanup can use host-side teardown paths.  If an embedder creates an
     * explicit runtime from an existing LLAM task, restore that task context
     * before returning; otherwise a successful create corrupts the caller's
     * managed execution frame.
     */
    if (saved_tls_task != NULL || saved_tls_scheduler_ctx != NULL ||
        saved_tls_worker != NULL || saved_tls_processor != NULL) {
        g_llam_tls_shard = saved_tls_shard;
        g_llam_tls_worker = saved_tls_worker;
        g_llam_tls_processor = saved_tls_processor;
        g_llam_tls_task = saved_tls_task;
        g_llam_tls_scheduler_ctx = saved_tls_scheduler_ctx;
    }
    return rc;
}

int llam_runtime_init_rt(llam_runtime_t *rt,
                         const llam_runtime_opts_t *opts,
                         size_t opts_size,
                         bool heap_allocated) {
    return llam_runtime_init_configured_rt(rt, opts, opts_size, heap_allocated,
                                           LLAM_EXECUTION_LEASE_LEGACY, 0U, 0U, NULL);
}

int llam_runtime_init_registered_rt(llam_runtime_t *rt,
                                    const llam_runtime_opts_t *opts,
                                    size_t opts_size,
                                    bool heap_allocated,
                                    size_t managed_worker_count) {
    return llam_runtime_init_configured_rt(rt, opts, opts_size, heap_allocated,
                                           LLAM_EXECUTION_LEASE_REGISTERED,
                                           managed_worker_count, 0U, NULL);
}

int llam_runtime_init_managed_rt(llam_runtime_t *rt,
                                 const llam_runtime_opts_t *opts,
                                 size_t opts_size, bool heap_allocated,
                                 const llam_preempt_opts_t *managed_opts) {
    if (managed_opts == NULL || managed_opts->native_affine_capacity > 1024U) {
        errno = EINVAL;
        return -1;
    }
    return llam_runtime_init_configured_rt(rt, opts, opts_size, heap_allocated,
                                           LLAM_EXECUTION_LEASE_REGISTERED,
                                           managed_opts->native_affine_capacity,
                                           managed_opts->policy == LLAM_PREEMPT_POLICY_ASYNC_REQUIRED ? 0U : 1U,
                                           managed_opts);
}

int llam_runtime_init_ex(const llam_runtime_opts_t *opts, size_t opts_size) {
    LLAM_NATIVE_API_GUARD(-1);
    if (g_llam_tls_task != NULL || g_llam_tls_scheduler_ctx != NULL) { errno = EBUSY; return -1; }
    llam_preempt_opts_t policy;
    if (llam_preempt_opts_init(&policy, sizeof(policy)) != 0) return -1;
    return llam_runtime_init_managed_rt(llam_runtime_default_storage(), opts, opts_size, false, &policy);
}

int llam_runtime_init(const llam_runtime_opts_t *opts) {
    LLAM_NATIVE_API_GUARD(-1);
    return llam_runtime_init_ex(opts, opts != NULL ? sizeof(*opts) : 0U);
}

int llam_runtime_init_compat_ex(const llam_runtime_opts_t *opts, size_t opts_size) {
    LLAM_NATIVE_API_GUARD(-1);
    return llam_runtime_init_rt(llam_runtime_default_storage(), opts, opts_size, false);
}

int llam_runtime_init_compat(const llam_runtime_opts_t *opts) {
    LLAM_NATIVE_API_GUARD(-1);
    return llam_runtime_init_compat_ex(opts, opts != NULL ? sizeof(*opts) : 0U);
}
