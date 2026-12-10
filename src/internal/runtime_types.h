/**
 * @file src/internal/runtime_types.h
 * @brief Internal runtime type definitions for tasks, queues, waiters, I/O objects, and scheduler state.
 *
 * @details
 * This header defines the private data model shared by the scheduler, I/O
 * engine, synchronization primitives, allocator, watchdog, and diagnostics.
 * Most structures are intentionally visible to internal translation units so hot
 * paths can avoid indirection. Public users must include @c llam/runtime.h
 * instead; none of these layouts are ABI-stable.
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

#ifndef LLAM_RUNTIME_TYPES_H
#define LLAM_RUNTIME_TYPES_H

#include "runtime_watch_index.h"

#include "llam_internal.h"
#include "runtime_platform.h"

#define LLAM_WAIT_RESOLVER_CLOSED_BIT (UINT_MAX - (UINT_MAX >> 1U))
#define LLAM_WAIT_RESOLVER_REF_MASK (UINT_MAX >> 1U)

#include <errno.h>
#include <limits.h>
#if LLAM_RUNTIME_BACKEND_WINDOWS
#include "runtime_windows_compat.h"
#include <mswsock.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#endif
#if !LLAM_RUNTIME_BACKEND_WINDOWS
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#endif
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#include "runtime_mix.h"
#include "runtime_public_slot.h"

#if LLAM_RUNTIME_BACKEND_WINDOWS
/**
 * @brief Runtime-local Windows socket nonblocking cache capacity.
 *
 * @details
 * The cache is intentionally scoped to a runtime object, not process-global,
 * because true multi-runtime execution must not let one runtime's direct-I/O
 * fast path trust socket state observed by another runtime.
 */
#define LLAM_WINDOWS_NONBLOCK_CACHE_CAP 4096U
#endif

#ifdef __linux__
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#include <liburing.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#else
/** @brief Non-Linux placeholder used so I/O node layout compiles without liburing. */
struct io_uring {
    int unused;
};

/** @brief Non-Linux placeholder for Linux provided-buffer ring state. */
struct io_uring_buf_ring {
    int unused;
};

/**
 * @brief Non-Linux no-op stand-in for liburing cleanup.
 *
 * @param ring Placeholder ring pointer.
 */
static inline void io_uring_queue_exit(struct io_uring *ring) {
    (void)ring;
}
#endif

#if defined(__linux__)
/** @brief CPU set representation used by affinity and NUMA discovery on Linux. */
typedef cpu_set_t llam_cpu_set_t;
#else
/** @brief Placeholder CPU set on platforms without Linux @c cpu_set_t. */
typedef struct llam_cpu_set {
    unsigned placeholder;
} llam_cpu_set_t;
#endif

#ifndef MAP_STACK
/** @brief Some Unix platforms do not define MAP_STACK; zero keeps mmap portable. */
#define MAP_STACK 0
#endif

#ifndef MAP_ANONYMOUS
#ifdef MAP_ANON
/** @brief Compatibility alias for Unix SDKs that expose only MAP_ANON. */
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

/** Trace events retained per shard for diagnostics. */
#define LLAM_TRACE_RING_CAP 512U
/** Alignment used to separate contended atomics from neighboring fields. */
#define LLAM_CACHELINE_BYTES 64U
/** Backend I/O submission/completion ring depth. */
#define LLAM_IO_RING_DEPTH 256U
/** Maximum remote-inject tasks drained in one scheduler pass. */
#define LLAM_INJECT_DRAIN_BUDGET 32U
/** Watchdog tick interval in nanoseconds. */
#define LLAM_WATCHDOG_INTERVAL_NS 1000000ULL
/** Kernel wait timeout used by idle I/O polling loops. */
#define LLAM_IDLE_POLL_TIMEOUT_MS 10
/** Per-thread alternate signal stack size used for fault diagnostics. */
#define LLAM_ALTSTACK_BYTES (64U * 1024U)
/** Bounded queue capacity for cross-shard injected work. */
#define LLAM_INJECT_QUEUE_CAP 1024U
/** Bounded queue capacity for latency-critical runnable work. */
#define LLAM_HOT_QUEUE_CAP 1024U
/** Bounded normal queue capacity; must remain a power of two. */
#define LLAM_NORM_QUEUE_CAP 4096U
/** Number of task objects allocated per task slab. */
#define LLAM_TASK_SLAB_COUNT 16U
/** Number of wait nodes allocated per wait-node slab. */
#define LLAM_WAIT_NODE_SLAB_COUNT 64U
/** Number of timer nodes allocated per timer-node slab. */
#define LLAM_TIMER_NODE_SLAB_COUNT 64U
/** Number of I/O requests allocated per request slab. */
#define LLAM_IO_REQ_SLAB_COUNT 64U
/** Normal number of I/O buffer wrappers allocated per slab. */
#define LLAM_IO_BUFFER_SLAB_COUNT 16U
/** Experimental huge-allocation I/O buffer wrapper slab width. */
#define LLAM_IO_BUFFER_HUGE_SLAB_COUNT 512U
/** Maximum inline payload size and backend provided-buffer slice size. */
#define LLAM_IO_BUFFER_INLINE_BYTES 4096U
/** Provided-buffer ring entries per Linux I/O node. */
#define LLAM_IO_RECV_BUF_RING_ENTRIES 128U
/** Blocking-job objects allocated per runtime-wide slab. */
#define LLAM_BLOCK_JOB_SLAB_COUNT 64U
/** Signal used internally to request task preemption. */
#define LLAM_PREEMPT_SIGNAL SIGUSR1
/** Consecutive watchdog observations before a deadlock suspicion is recorded. */
#define LLAM_DEADLOCK_SUSPECT_STREAK 4U
/** Consecutive pressure observations needed to scale dynamic workers up. */
#define LLAM_DYNAMIC_SCALE_UP_STREAK 2U
/** Consecutive idle observations needed to scale dynamic workers down. */
#define LLAM_DYNAMIC_SCALE_DOWN_STREAK 12U
/** Cooldown ticks after changing dynamic worker online count. */
#define LLAM_DYNAMIC_SCALE_COOLDOWN_TICKS 4U
/** Power-of-two buckets used by the watchdog-local runnable latency sketch. */
#define LLAM_AUTOTUNE_WAKE_LATENCY_BUCKETS 48U
/** Default power-of-two downsampling period for watchdog-local autotune telemetry. */
#define LLAM_AUTOTUNE_DEFAULT_SAMPLE_PERIOD 64U
/** Internal alias for a pinned task flag. */
#define LLAM_TASK_FLAG_PINNED LLAM_SPAWN_F_PINNED
/** Internal alias for no-preempt task flag. */
#define LLAM_TASK_FLAG_NO_PREEMPT LLAM_SPAWN_F_NO_PREEMPT
/** Internal alias for runtime/system task flag. */
#define LLAM_TASK_FLAG_SYS_TASK LLAM_SPAWN_F_SYS_TASK
/** Internal alias for latency-critical task flag. */
#define LLAM_TASK_FLAG_LATENCY_CRITICAL LLAM_SPAWN_F_LATENCY_CRITICAL

_Static_assert((LLAM_NORM_QUEUE_CAP & (LLAM_NORM_QUEUE_CAP - 1U)) == 0U, "LLAM_NORM_QUEUE_CAP must be a power of two");

/** @brief Private runtime object type. */
typedef struct llam_runtime llam_runtime_t;
/** @brief Scheduler worker/shard state type. */
typedef struct llam_shard llam_shard_t;
/** @brief Embedded processor identity cell associated with one shard. */
typedef struct llam_processor llam_processor_t;
/** @brief Embedded primary/helper worker identity slot. */
typedef struct llam_worker llam_worker_t;
/** @brief Platform I/O node state type. */
typedef struct llam_node llam_node_t;
/** @brief Metadata entry describing a cached stack mapping. */
typedef struct llam_stack_cache_entry llam_stack_cache_entry_t;
/** @brief Per-task task-local storage entry. */
typedef struct llam_task_local_entry llam_task_local_entry_t;
typedef struct llam_managed_catalog llam_managed_catalog_t;
struct llam_capsule_pool;
/** @brief Active multi-channel select wait owned by a parked task. */
typedef struct llam_channel_select_state llam_channel_select_state_t;
/** @brief Synchronization wait node shared by wait/wake handshakes. */
typedef struct llam_wait_node llam_wait_node_t;

/** @brief Simple FIFO task queue used for hot, inject, overflow, and blocking queues. */
typedef struct llam_queue {
    llam_task_t *head;
    llam_task_t *tail;
    unsigned depth;
} llam_queue_t;

/** @brief Chase-Lev style bounded deque used by the optional lock-free normal queue. */
typedef struct llam_cldeque {
    _Alignas(LLAM_CACHELINE_BYTES) _Atomic size_t top;
    _Alignas(LLAM_CACHELINE_BYTES) _Atomic size_t bottom;
    _Alignas(LLAM_CACHELINE_BYTES) _Atomic(llam_task_t *) buffer[LLAM_NORM_QUEUE_CAP];
} llam_cldeque_t;

/** @brief Compact scheduler trace event stored in a per-shard ring buffer. */
typedef struct llam_trace_event {
    atomic_uint_fast64_t sequence;
    atomic_uint_fast64_t ts_ns;
    atomic_uint_fast64_t task_id;
    atomic_uint_fast64_t parent_id;
    atomic_uint kind;
    atomic_uint from_state;
    atomic_uint to_state;
    atomic_uint reason;
} llam_trace_event_t;

typedef struct llam_trace_snapshot {
    uint64_t ts_ns;
    uint64_t task_id;
    uint64_t parent_id;
    unsigned kind;
    unsigned from_state;
    unsigned to_state;
    unsigned reason;
} llam_trace_snapshot_t;

/** @brief Metadata for a cached stack mapping and its usable stack range. */
struct llam_stack_cache_entry {
    void *mapping;
    size_t mapping_size;
    void *stack_base;
    size_t stack_size;
    llam_stack_cache_entry_t *next;
    bool heap_allocated;
};

/** @brief Backing allocation tracked for allocator teardown. */
typedef struct llam_alloc_chunk {
    void *storage;
    size_t bytes;
    unsigned item_kind;
    unsigned item_count;
    bool mmapped;
    bool external_task_span;
    struct llam_alloc_chunk *next;
    struct llam_alloc_chunk **prev_link;
    /* Host-task spans use these fields under the allocation owner's lock. */
    llam_task_t *task_free;
    struct llam_alloc_chunk *pool_next;
    struct llam_alloc_chunk *pool_prev;
    unsigned task_live;
    unsigned pool_state;
} llam_alloc_chunk_t;

/** @brief Allocation chunk kinds that require specialized cleanup. */
enum {
    LLAM_ALLOC_CHUNK_GENERIC = 0,
    LLAM_ALLOC_CHUNK_TASK = 1,
};

/** @brief Deferred I/O control operation sent to an I/O node. */
typedef struct llam_io_control_op llam_io_control_op_t;
/** @brief Shared poll readiness watch for an fd identity. */
typedef struct llam_poll_watch llam_poll_watch_t;
/** @brief Shared accept watch for a listener fd. */
typedef struct llam_accept_watch llam_accept_watch_t;
/** @brief Buffered accepted fd entry. */
typedef struct llam_accept_ready llam_accept_ready_t;
/** @brief Shared recv/read readiness watch for an fd identity. */
typedef struct llam_recv_watch llam_recv_watch_t;
/** @brief Buffered receive completion entry. */
typedef struct llam_recv_ready llam_recv_ready_t;

/** @brief Per-shard counters collected into public runtime stats and diagnostics. */
typedef struct llam_metrics {
    atomic_uint_fast64_t ctx_switches;
    atomic_uint_fast64_t yields;
    atomic_uint_fast64_t parks;
    atomic_uint_fast64_t wakes;
    atomic_uint_fast64_t timeout_wakes;
    atomic_uint_fast64_t cancel_wakes;
    atomic_uint_fast64_t sleeps;
    atomic_uint_fast64_t joins;
    atomic_uint_fast64_t steals;
    atomic_uint_fast64_t migrations;
    atomic_uint_fast64_t blocking_calls;
    atomic_uint_fast64_t blocking_completions;
    atomic_uint_fast64_t io_submits;
    atomic_uint_fast64_t io_completions;
    atomic_uint_fast64_t io_completion_latency_ns;
    atomic_uint_fast64_t io_completion_samples;
    atomic_uint_fast64_t io_fallbacks;
    atomic_uint_fast64_t hot_enqueues;
    atomic_uint_fast64_t norm_enqueues;
    atomic_uint_fast64_t inject_enqueues;
    atomic_uint_fast64_t wake_latency_ns;
    atomic_uint_fast64_t wake_samples;
    atomic_uint_fast64_t autotune_wake_latency_samples;
    atomic_uint_fast64_t autotune_wake_latency_buckets[LLAM_AUTOTUNE_WAKE_LATENCY_BUCKETS];
    atomic_uint_fast64_t idle_polls;
    atomic_uint_fast64_t idle_spin_loops;
    atomic_uint_fast64_t idle_spin_hits;
    atomic_uint_fast64_t idle_spin_fallbacks;
    atomic_uint_fast64_t idle_spin_ns;
    atomic_uint_fast64_t watchdog_hits;
    atomic_uint_fast64_t long_no_safepoint;
    atomic_uint_fast64_t preempt_requests;
    atomic_uint_fast64_t preempt_yields;
    atomic_uint_fast64_t preempt_suppressed;
    atomic_uint_fast64_t preempt_signals;
    atomic_uint_fast64_t yield_direct_attempts;
    atomic_uint_fast64_t yield_direct_fast_hits;
    atomic_uint_fast64_t yield_direct_locked_hits;
    atomic_uint_fast64_t yield_direct_fail_context;
    atomic_uint_fast64_t yield_direct_fail_policy;
    atomic_uint_fast64_t yield_direct_fail_budget;
    atomic_uint_fast64_t yield_direct_fail_no_work;
    atomic_uint_fast64_t yield_direct_fail_self;
    atomic_uint_fast64_t yield_direct_fail_push;
    atomic_uint_fast64_t wake_handoff_attempts;
    atomic_uint_fast64_t wake_handoff_hits;
    atomic_uint_fast64_t wake_handoff_fail_context;
    atomic_uint_fast64_t wake_handoff_fail_policy;
    atomic_uint_fast64_t wake_handoff_fail_budget;
    atomic_uint_fast64_t wake_handoff_fail_race;
    atomic_uint_fast64_t opaque_compensations;
    atomic_uint_fast64_t deadlock_suspicions;
    atomic_uint_fast64_t queue_overflows;
    atomic_uint_fast64_t slice_budget_ns;
    atomic_uint_fast64_t max_run_ns;
    atomic_uint_fast64_t slice_overruns;
    atomic_uint_fast64_t total_run_ns;
    atomic_uint_fast64_t opaque_block_ns;
    atomic_uint_fast64_t opaque_block_samples;
    atomic_uint_fast64_t opaque_block_max_ns;
    atomic_uint_fast64_t opaque_enter_wait_ns;
    atomic_uint_fast64_t opaque_enter_wait_samples;
    atomic_uint_fast64_t opaque_enter_wait_max_ns;
    atomic_uint_fast64_t opaque_leave_wait_ns;
    atomic_uint_fast64_t opaque_leave_wait_samples;
    atomic_uint_fast64_t opaque_leave_wait_max_ns;
    atomic_uint_fast64_t opaque_redirect_activations;
    atomic_uint_fast64_t foreign_p_detaches;
    atomic_uint_fast64_t foreign_p_reacquires;
    atomic_uint_fast64_t relief_worker_activations;
    atomic_uint_fast64_t relief_deferred_unsafe;
    atomic_uint_fast64_t relief_deferred_unknown;
    atomic_uint_fast64_t relief_deferred_stale_ticket;
    atomic_uint_fast64_t relief_deferred_unannounced;
    atomic_uint_fast64_t async_preempt_requests;
    atomic_uint_fast64_t async_preempt_captures;
    atomic_uint_fast64_t async_preempt_resumes;
    atomic_uint_fast64_t async_preempt_deferred_unsafe;
    atomic_uint_fast64_t async_preempt_deferred_stale;
    atomic_uint_fast64_t async_preempt_collisions;
    atomic_uint_fast64_t async_preempt_context_bytes;
    atomic_uint_fast64_t async_preempt_max_ack_latency_ns;
    atomic_uint_fast64_t wake_reason_hist[LLAM_WAIT_TIMEOUT + 1U];
} llam_metrics_t;

/** @brief Internal auto-tune mode selected by environment/configuration. */
typedef enum llam_autotune_internal_mode {
    LLAM_AUTOTUNE_INTERNAL_OFF = 0,
    LLAM_AUTOTUNE_INTERNAL_OBSERVE = 1,
    LLAM_AUTOTUNE_INTERNAL_ON = 2,
    LLAM_AUTOTUNE_INTERNAL_FROZEN = 3,
} llam_autotune_internal_mode_t;

/** @brief Internal auto-tune controller phase. */
typedef enum llam_autotune_internal_phase {
    LLAM_AUTOTUNE_INTERNAL_PHASE_OFF = 0,
    LLAM_AUTOTUNE_INTERNAL_PHASE_WARMUP = 1,
    LLAM_AUTOTUNE_INTERNAL_PHASE_HOLD = 2,
    LLAM_AUTOTUNE_INTERNAL_PHASE_PROBE = 3,
    LLAM_AUTOTUNE_INTERNAL_PHASE_EVALUATE = 4,
    LLAM_AUTOTUNE_INTERNAL_PHASE_BACKOFF = 5,
    LLAM_AUTOTUNE_INTERNAL_PHASE_SUSPENDED = 6,
} llam_autotune_internal_phase_t;

enum {
    LLAM_AUTOTUNE_INTERNAL_DOMAIN_WORKERS = UINT64_C(1) << 0,
    LLAM_AUTOTUNE_INTERNAL_DOMAIN_IDLE = UINT64_C(1) << 1,
    LLAM_AUTOTUNE_INTERNAL_DOMAIN_HANDOFF = UINT64_C(1) << 2,
    LLAM_AUTOTUNE_INTERNAL_DOMAIN_PREEMPT = UINT64_C(1) << 3,
    LLAM_AUTOTUNE_INTERNAL_DOMAIN_IO = UINT64_C(1) << 4,
};

enum {
    LLAM_AUTOTUNE_INTERNAL_REASON_NONE = 0,
    LLAM_AUTOTUNE_INTERNAL_REASON_IDLE_SPIN = UINT64_C(1) << 0,
    LLAM_AUTOTUNE_INTERNAL_REASON_HANDOFF = UINT64_C(1) << 1,
    LLAM_AUTOTUNE_INTERNAL_REASON_QUEUE_OVERFLOW = UINT64_C(1) << 2,
    LLAM_AUTOTUNE_INTERNAL_REASON_DYNAMIC_WORKERS = UINT64_C(1) << 3,
    LLAM_AUTOTUNE_INTERNAL_REASON_WAKE_LATENCY = UINT64_C(1) << 4,
};

#define LLAM_AUTOTUNE_DEFAULT_DECISION_INTERVAL_NS (100ULL * 1000ULL * 1000ULL)
#define LLAM_AUTOTUNE_DEFAULT_MIN_HOLD_NS (500ULL * 1000ULL * 1000ULL)
#define LLAM_AUTOTUNE_HANDOFF_MIN_HIT_PPM 950000ULL
#define LLAM_AUTOTUNE_HANDOFF_PROBE_MIN_GAIN_PPM 10000ULL
#define LLAM_AUTOTUNE_HANDOFF_PROBE_MIN_ATTEMPTS 32ULL
#define LLAM_AUTOTUNE_HANDOFF_PROBE_MIN_HITS 16ULL

/**
 * @brief Runtime-local online auto-tune governor state.
 *
 * The watchdog owns the control loop. Fields read by diagnostics are atomic so
 * JSON/state dumps can observe live runtimes without racing the controller.
 * The @c previous_* counters are watchdog-private window cursors.
 */
typedef struct llam_autotune_control {
    atomic_uint mode;
    atomic_uint phase;
    atomic_uint_fast64_t supported_domains;
    atomic_uint_fast64_t active_domains;
    atomic_uint_fast64_t suspended_domains;
    atomic_uint_fast64_t policy_epoch;
    atomic_uint_fast64_t decisions;
    atomic_uint_fast64_t commits;
    atomic_uint_fast64_t rollbacks;
    atomic_uint_fast64_t guardrail_trips;
    atomic_uint_fast64_t decision_interval_ns;
    atomic_uint_fast64_t min_hold_ns;
    atomic_uint_fast64_t target_wake_p99_ns;
    atomic_uint_fast64_t next_decision_ns;
    atomic_uint_fast64_t last_decision_ns;
    atomic_uint_fast64_t last_change_ns;
    atomic_uint_fast64_t last_reason_mask;
    atomic_uint target_online_workers;
    atomic_uint_fast64_t sampled_yield_handoff_attempts;
    atomic_uint_fast64_t sampled_yield_handoff_hits;
    atomic_uint_fast64_t sampled_yield_handoff_fail_policy;
    atomic_uint_fast64_t sampled_yield_handoff_fail_no_work;
    atomic_uint_fast64_t sampled_yield_handoff_fail_push;
    atomic_uint_fast64_t sampled_wake_handoff_attempts;
    atomic_uint_fast64_t sampled_wake_handoff_hits;
    atomic_uint_fast64_t sampled_wake_handoff_fail_policy;
    atomic_uint_fast64_t sampled_wake_handoff_fail_race;
    atomic_uint_fast64_t sampled_wake_latency_samples;
    atomic_uint_fast64_t sampled_wake_latency_p50_ns;
    atomic_uint_fast64_t sampled_wake_latency_p99_ns;
    atomic_uint_fast64_t sampled_idle_spin_hits;
    atomic_uint_fast64_t sampled_idle_spin_fallbacks;
    atomic_uint_fast64_t sampled_idle_spin_ns;
    atomic_uint_fast64_t sampled_queue_overflows;
    uint64_t previous_yield_handoff_attempts;
    uint64_t previous_yield_handoff_hits;
    uint64_t previous_yield_handoff_fail_policy;
    uint64_t previous_yield_handoff_fail_budget;
    uint64_t previous_yield_handoff_fail_no_work;
    uint64_t previous_yield_handoff_fail_push;
    uint64_t previous_wake_handoff_attempts;
    uint64_t previous_wake_handoff_hits;
    uint64_t previous_wake_handoff_fail_policy;
    uint64_t previous_wake_handoff_fail_budget;
    uint64_t previous_wake_handoff_fail_race;
    uint64_t previous_wake_latency_samples;
    uint64_t previous_wake_latency_buckets[LLAM_AUTOTUNE_WAKE_LATENCY_BUCKETS];
    uint64_t previous_idle_spin_hits;
    uint64_t previous_idle_spin_fallbacks;
    uint64_t previous_idle_spin_ns;
    uint64_t previous_queue_overflows;
    uint64_t handoff_probe_baseline_hit_ppm;
    uint64_t handoff_probe_attempts;
    uint64_t handoff_probe_hits;
    unsigned handoff_probe_previous_budget;
    unsigned handoff_probe_budget;
    bool has_previous_sample;
} llam_autotune_control_t;

/** @brief Logical I/O operation kind. */
typedef enum llam_io_kind {
    LLAM_IO_KIND_READ = 0,
    LLAM_IO_KIND_WRITE = 1,
    LLAM_IO_KIND_ACCEPT = 2,
    LLAM_IO_KIND_POLL = 3,
    LLAM_IO_KIND_CONNECT = 4,
    LLAM_IO_KIND_HANDLE_READ = 5,
    LLAM_IO_KIND_HANDLE_WRITE = 6,
    LLAM_IO_KIND_PREAD = 7,
    LLAM_IO_KIND_PWRITE = 8,
    LLAM_IO_KIND_HANDLE_PREAD = 9,
    LLAM_IO_KIND_HANDLE_PWRITE = 10,
} llam_io_kind_t;

/** @brief Current ownership/wait state for an I/O request. */
typedef enum llam_io_wait_mode {
    LLAM_IO_WAIT_MODE_NONE = 0,
    LLAM_IO_WAIT_MODE_SUBMIT_QUEUE = 1,
    LLAM_IO_WAIT_MODE_INFLIGHT = 2,
    LLAM_IO_WAIT_MODE_POLL_WATCH = 3,
    LLAM_IO_WAIT_MODE_ACCEPT_WATCH = 4,
    LLAM_IO_WAIT_MODE_RECV_WATCH = 5,
} llam_io_wait_mode_t;

/** @brief Result of resolving a request across every submit queue. */
typedef enum llam_io_submit_detach_result {
    LLAM_IO_SUBMIT_DETACH_OWNER_CHANGED = 0,
    LLAM_IO_SUBMIT_DETACH_REMOVED = 1,
    LLAM_IO_SUBMIT_DETACH_NOT_FOUND = 2,
} llam_io_submit_detach_result_t;

/** @brief Reason an I/O request was aborted before normal completion. */
typedef enum llam_io_abort_reason {
    LLAM_IO_ABORT_NONE = 0,
    LLAM_IO_ABORT_CANCEL = 1,
    LLAM_IO_ABORT_TIMEOUT = 2,
    LLAM_IO_ABORT_ERROR = 3,
} llam_io_abort_reason_t;

/** @brief State machine for runtime-wide blocking jobs. */
typedef enum llam_block_job_state {
    LLAM_BLOCK_JOB_QUEUED = 0,
    LLAM_BLOCK_JOB_RUNNING = 1,
    LLAM_BLOCK_JOB_FINISHED = 2,
    LLAM_BLOCK_JOB_ABORTED = 3,
} llam_block_job_state_t;

/**
 * @brief Blocking jobs bridge cooperative tasks and OS-level blocking work.  The task
 * parks while a helper thread runs fn(arg), then the scheduler wakes the task
 * once state reaches FINISHED or ABORTED.
 */
typedef struct llam_block_job {
    llam_blocking_fn fn;
    void *arg;
    void (*detached_complete)(void *, int);
    _Atomic(void *) result;
    atomic_int error_code;
    llam_task_t *task;
    llam_wait_node_t *wait_node;
    atomic_uint state;
    bool holds_task_ref;
    bool async_slot_reserved;
    struct llam_block_job *next;
} llam_block_job_t;

/**
 * @brief One logical I/O operation.  Requests are allocated per shard but may become
 * attached to a platform I/O node while inflight.  The wait_mode and
 * abort_reason atomics are the cross-thread handshake used by cancellation,
 * timeout, migration, and completion paths.
 */
typedef struct llam_io_req {
    llam_runtime_t *owner_runtime;
    llam_io_kind_t kind;
    llam_fd_t fd;
    llam_handle_t handle;
    void *buf;
    size_t count;
    uint64_t offset;
    struct sockaddr *addr;
    socklen_t *addrlen;
    socklen_t addr_len;
    llam_fd_t fd_result;
    ssize_t result;
    int error_code;
    short poll_events;
    short poll_revents;
    int timeout_ms;
    int recv_flags;
    llam_task_t *task;
    struct llam_io_req *next;
    struct llam_io_req *alloc_next;
    llam_poll_watch_t *poll_watch;
    llam_accept_watch_t *accept_watch;
    llam_recv_watch_t *recv_watch;
    llam_io_buffer_t *owned_buffer;
    /* Dynamic rehome publishes the scheduler shard read by completion paths. */
    atomic_uint owner_shard;
    unsigned alloc_owner_shard;
    /*
     * Current backend-node owner. Submit evacuation rewrites this while
     * cancellation and diagnostics resolve ownership without the migration
     * locks, so publication must be atomic.
     */
    atomic_uint attached_node_index;
    atomic_uint inflight_owner_shard;
    uint64_t submit_ts_ns;
    uint64_t deadline_ns;
    unsigned short provided_bid;
    void *platform_data;
    atomic_uint wait_mode;
    atomic_uint abort_reason;
    /* Unique nonzero identity for this activation of recyclable request storage. */
    atomic_uint_fast64_t operation_generation;
    /* API, returned-event, and cancel-control owners share one publication count. */
    atomic_uint lifetime_refs;
    atomic_uint cancel_queued;
    atomic_uint cancel_submitted;
    atomic_uint free_after_cancel;
    atomic_uint backend_event_refs;
    atomic_uint release_after_event;
#if defined(LLAM_ENABLE_TEST_HOOKS) && LLAM_PLATFORM_WINDOWS
    /* Benchmark-only completion sink for a request with no managed G waiter. */
    atomic_uint *windows_test_completion_flag;
#endif
    bool use_recv_op;
    bool use_provided_buffer;
} llam_io_req_t;

/**
 * @brief Generic wait-list node used by mutexes, condition variables, channels, and
 * timed waits.  The value/scalar fields let higher-level primitives return a
 * small payload without allocating a separate completion object.
 */
typedef struct llam_wait_node {
    llam_runtime_t *owner_runtime;
    llam_task_t *task;
    struct llam_wait_node *next;
    struct llam_wait_node *alloc_next;
    void *value;
    llam_channel_select_state_t *select_state;
    int error_code;
    uint32_t select_kind;
    intptr_t scalar_value;
    unsigned owner_shard;
    atomic_uint wake_armed;
    atomic_uint wake_completed;
    atomic_uint wake_queued;
    bool uninterruptible;
} llam_wait_node_t;

/** @brief FIFO waiter queue guarded by the owning primitive's lock. */
typedef struct llam_wait_queue {
    llam_wait_node_t *head;
    llam_wait_node_t *tail;
    unsigned depth;
} llam_wait_queue_t;

/** @brief Parked state for a task waiting on multiple channel operations. */
struct llam_channel_select_state {
    llam_runtime_t *owner_runtime;
    llam_select_op_t *ops;
    llam_wait_node_t **nodes;
    llam_channel_t **channels;
    llam_channel_t **op_channels;
    size_t op_count;
    size_t channel_count;
    size_t selected_index;
    void *selected_value;
    int error_code;
    atomic_uint completed;
    atomic_uint wake_armed;
    atomic_uint wake_queued;
    /* Timers pin this stack-backed state until their final callback access. */
    atomic_uint timer_refs;
};

/** @brief Lifecycle of a task's explicit M-bound foreign detach token. */
typedef enum llam_foreign_token_state {
    LLAM_FOREIGN_TOKEN_INACTIVE = 0,
    LLAM_FOREIGN_TOKEN_ACTIVE = 1,
    LLAM_FOREIGN_TOKEN_RETURNING = 2
} llam_foreign_token_state_t;

/** @brief P handoff mechanism used by one explicit foreign detach. */
typedef enum llam_foreign_token_mode {
    LLAM_FOREIGN_TOKEN_MODE_NONE = 0,
    LLAM_FOREIGN_TOKEN_MODE_HELPER = 1,
    LLAM_FOREIGN_TOKEN_MODE_REDIRECT = 2
} llam_foreign_token_mode_t;

/**
 * @brief Generation-bearing identity for one G held on a foreign M stack.
 *
 * Fields are published and validated under the shard lock pair. The token is
 * not an execution lease: the legacy lease and P ticket remain authoritative.
 */
typedef struct llam_foreign_token {
    llam_worker_t *worker;
    llam_processor_t *processor;
    llam_task_t *task;
    uint64_t generation;
    uint64_t worker_incarnation;
    uint64_t worker_run_generation;
    uint64_t task_run_generation;
    uint64_t lease_projection_epoch;
    uint64_t p_generation;
    uint64_t transfer_sequence;
    llam_foreign_token_state_t state;
    llam_foreign_token_mode_t mode;
} llam_foreign_token_t;

/** @brief Control messages processed by an I/O node thread. */
typedef enum llam_io_control_kind {
    LLAM_IO_CONTROL_POLL_ACTIVATE = 1,     /**< Activate a poll watch in the backend. */
    LLAM_IO_CONTROL_POLL_DEACTIVATE = 2,   /**< Deactivate a poll watch in the backend. */
    LLAM_IO_CONTROL_ACCEPT_ACTIVATE = 3,   /**< Activate an accept watch in the backend. */
    LLAM_IO_CONTROL_ACCEPT_DEACTIVATE = 4, /**< Deactivate an accept watch in the backend. */
    LLAM_IO_CONTROL_RECV_ACTIVATE = 5,     /**< Activate a receive watch in the backend. */
    LLAM_IO_CONTROL_RECV_DEACTIVATE = 6,   /**< Deactivate a receive watch in the backend. */
    LLAM_IO_CONTROL_REQ_CANCEL = 7,        /**< Cancel a specific in-flight request. */
} llam_io_control_kind_t;

/** @brief Intrusive I/O control queue node. */
struct llam_io_control_op {
    llam_io_control_kind_t kind;
    void *target;
    llam_task_t *task_ref;
    bool holds_request_ref;
    bool holds_task_ref;
#if LLAM_RUNTIME_BACKEND_LINUX
    /* Linux keeps encoded user_data owners here until CQE or ring teardown. */
    bool linux_backend_tracked;
#endif
    llam_io_control_op_t *next;
#if LLAM_RUNTIME_BACKEND_LINUX
    llam_io_control_op_t *linux_backend_next;
#endif
};

/** @brief Completed accept results buffered by a watch until a task consumes them. */
struct llam_accept_ready {
    llam_fd_t fd;
    llam_accept_ready_t *next;
};

#define LLAM_WATCH_READY_DEPTH_MAX 64U
#define LLAM_RECV_WATCH_READY_BYTES_MAX (1024U * 1024U)

/**
 * @brief Completed recv/read readiness buffered by a watch.  Linux may use provided
 * buffers; portable paths can fall back to copy_data when ownership must cross
 * node boundaries safely.
 */
struct llam_recv_ready {
    size_t size;
    unsigned short bid;
    unsigned node_index;
    size_t copy_capacity;
    unsigned char *copy_data;
    bool has_buffer;
    llam_recv_ready_t *next;
};

/**
 * @brief Readiness watch shared by poll waiters for the same fd identity.  Device and
 * inode are tracked so fd reuse does not accidentally satisfy stale waiters.
 */
struct llam_poll_watch {
    llam_fd_t fd;
    dev_t st_dev;
    ino_t st_ino;
    short events;
    short sticky_revents;
    unsigned migrate_target_node_index;
    unsigned lifetime_refs;
    unsigned backend_refs;
    bool accepts_waiters;
    bool live_transferred;
    bool retired;
    bool destroy_pending;
    bool active;
    bool activating;
    bool deactivate_queued;
    llam_io_req_t *wait_head;
    llam_io_req_t *wait_tail;
    llam_poll_watch_t *next;
    llam_watch_index_entry_t index_entry;
};

/**
 * @brief Accept watch with listener identity, ready accepted sockets, and waiters.
 *
 * Device/inode plus local socket address protect against listener fd reuse.
 * Some socket implementations expose weak fstat identity, so the bound address
 * is part of the key for accept watches.
 */
struct llam_accept_watch {
    llam_fd_t fd;
    dev_t st_dev;
    ino_t st_ino;
    struct sockaddr_storage local_addr;
    socklen_t local_addrlen;
    bool has_local_addr;
    unsigned migrate_target_node_index;
    unsigned lifetime_refs;
    unsigned backend_refs;
    bool accepts_waiters;
    bool live_transferred;
    bool retired;
    bool destroy_pending;
    bool active;
    bool activating;
    bool deactivate_queued;
    unsigned ready_depth;
    llam_io_req_t *wait_head;
    llam_io_req_t *wait_tail;
    llam_accept_ready_t *ready_head;
    llam_accept_ready_t *ready_tail;
    llam_accept_watch_t *next;
    llam_watch_index_entry_t index_entry;
};

/** @brief Receive watch with ready-buffer ownership and waiter tracking. */
struct llam_recv_watch {
    llam_fd_t fd;
    dev_t st_dev;
    ino_t st_ino;
    unsigned migrate_target_node_index;
    unsigned lifetime_refs;
    unsigned backend_refs;
    bool accepts_waiters;
    bool live_transferred;
    bool retired;
    bool destroy_pending;
    bool active;
    bool activating;
    bool deactivate_queued;
    unsigned ready_depth;
    size_t ready_bytes;
    llam_io_req_t *wait_head;
    llam_io_req_t *wait_tail;
    llam_recv_ready_t *ready_head;
    llam_recv_ready_t *ready_tail;
    llam_recv_watch_t *next;
    llam_watch_index_entry_t index_entry;
};

/** @brief Timer heap node embedded in tasks when possible and allocated otherwise. */
typedef struct llam_timer_node {
    llam_runtime_t *owner_runtime;
    llam_task_t *task;
    llam_channel_select_state_t *select_state;
    _Atomic size_t *wait_lifetime_ops;
    uint64_t deadline_ns;
    uint64_t wait_generation;
    struct llam_timer_node *next;
    struct llam_timer_node *alloc_next;
    size_t heap_index;
    unsigned owner_shard;
    bool holds_task_ref;
} llam_timer_node_t;

/**
 * @brief Per-processor allocator with remote-free queues. Objects are usually
 * returned to the processor that allocated them; cross-processor frees are batched through
 * lock-free remote lists and drained at safe points.
 */
typedef struct llam_allocator {
    pthread_mutex_t lock;
    bool lock_initialized;
    llam_alloc_chunk_t *chunks;
    llam_task_t *task_free;
    llam_task_t *task_external_free;
    /* Compatibility head above mirrors the selected span's free list. */
    llam_alloc_chunk_t *task_external_partial;
    llam_alloc_chunk_t *task_external_empty;
    llam_alloc_chunk_t *task_external_empty_tail;
    llam_alloc_chunk_t *task_external_retired;
    llam_alloc_chunk_t *task_external_retired_tail;
    unsigned task_external_empty_count;
    unsigned task_external_next_count;
    unsigned task_external_max_count;
    size_t task_external_dense_bytes;
    atomic_uint task_external_retire_pending;
    llam_wait_node_t *wait_free;
    llam_timer_node_t *timer_free;
    llam_io_req_t *io_req_free;
    llam_io_buffer_t *io_buffer_free;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint remote_free_pending;
    _Alignas(LLAM_CACHELINE_BYTES) _Atomic(llam_task_t *) task_remote_free;
    _Alignas(LLAM_CACHELINE_BYTES) _Atomic(llam_wait_node_t *) wait_remote_free;
    _Alignas(LLAM_CACHELINE_BYTES) _Atomic(llam_timer_node_t *) timer_remote_free;
    _Alignas(LLAM_CACHELINE_BYTES) _Atomic(llam_io_req_t *) io_req_remote_free;
    _Alignas(LLAM_CACHELINE_BYTES) _Atomic(llam_io_buffer_t *) io_buffer_remote_free;
    atomic_uint_fast64_t local_epoch;
    uint64_t task_allocs;
    /* Owner-local and host-control task caches are updated under different
     * synchronization domains, so their reuse/free counters stay split. */
    uint64_t task_reuses;
    uint64_t task_external_reuses;
    uint64_t task_frees;
    uint64_t task_external_frees;
    uint64_t task_remote_frees;
    uint64_t task_remote_drains;
    uint64_t wait_allocs;
    uint64_t wait_reuses;
    uint64_t wait_frees;
    uint64_t wait_remote_frees;
    uint64_t wait_remote_drains;
    uint64_t timer_allocs;
    uint64_t timer_reuses;
    uint64_t timer_frees;
    uint64_t timer_remote_frees;
    uint64_t timer_remote_drains;
    uint64_t io_req_allocs;
    uint64_t io_req_reuses;
    uint64_t io_req_frees;
    uint64_t io_req_remote_frees;
    uint64_t io_req_remote_drains;
    uint64_t io_buffer_allocs;
    uint64_t io_buffer_reuses;
    uint64_t io_buffer_frees;
    uint64_t io_buffer_remote_frees;
    uint64_t io_buffer_remote_drains;
    uint64_t lock_acquires;
    uint64_t lock_contentions;
    uint64_t slab_grows;
    uint64_t slab_grow_failures;
    uint64_t task_remote_burst_max;
    uint64_t wait_remote_burst_max;
    uint64_t timer_remote_burst_max;
    uint64_t io_req_remote_burst_max;
    uint64_t io_buffer_remote_burst_max;
} llam_allocator_t;

/** @brief Owned I/O buffer with an optional, allocation-sized inline payload. */
struct llam_io_buffer {
    llam_runtime_t *owner_runtime;
    struct llam_io_buffer *alloc_next;
    struct llam_io_buffer *public_registry_next;
    size_t public_handle_slot;
    uint32_t public_handle_generation;
    _Atomic size_t public_active_ops;
    unsigned alloc_owner_shard;
    unsigned provided_node_index;
    size_t size;
    size_t capacity;
    unsigned char *data;
    size_t alignment;
    bool external_storage;
    bool aligned_storage;
    bool detached_wrapper;
    bool provided_storage;
    unsigned short provided_bid;
    /* Immutable backing capacity, independent of a transferred/provided payload. */
    size_t inline_capacity;
    /* Inline bytes follow the header in the same allocation. Keep an explicit
     * pointer so this private layout also builds with MSVC's strict warnings. */
    _Alignas(16) unsigned char *inline_data;
};

/* A G can observe its task token, an optional group token and one I/O scope.
 * Registration links belong to the G; delivery keeps its scan pin until the
 * release flag permits reuse, avoiding allocation and detached-list ABA. */
#define LLAM_CANCEL_SOURCE_COUNT 3U
typedef struct llam_cancel_registration {
    llam_task_t *task;
    struct llam_cancel_registration *next;
    struct llam_cancel_registration *prev;
    uint64_t wait_generation;
    bool registered;                 /* Source token lock. */
    atomic_bool delivering;
} llam_cancel_registration_t;

typedef struct llam_cancel_lock_set {
    llam_cancel_token_t *tokens[LLAM_CANCEL_SOURCE_COUNT];
    unsigned count;
} llam_cancel_lock_set_t;

/** @brief Shared cancellation state. Waiter links are protected by lock. */
struct llam_cancel_token {
    llam_runtime_t *owner_runtime;
    struct llam_cancel_token *registry_next;
    size_t public_handle_slot;
    uint32_t public_handle_generation;
    pthread_mutex_t lock;
    atomic_bool cancelled;
    unsigned refcount;
    _Atomic size_t active_ops;
    llam_cancel_registration_t *waiters;
};

#define LLAM_MUTEX_OWNER_ABANDONED UINTPTR_MAX

/** @brief Runtime-aware mutex: owner is atomic for the fast path, waiters are lock protected. */
struct llam_mutex {
    llam_runtime_t *owner_runtime;
    struct llam_mutex *registry_next;
    size_t public_handle_slot;
    uint32_t public_handle_generation;
    _Atomic size_t active_ops;
    atomic_uintptr_t owner;
    struct llam_mutex *owned_next;
    struct llam_mutex **owned_prev_link;
    pthread_mutex_t lock;
    llam_wait_queue_t waiters;
};

/** @brief Runtime-aware condition variable with a FIFO waiter queue. */
struct llam_cond {
    llam_runtime_t *owner_runtime;
    struct llam_cond *registry_next;
    size_t public_handle_slot;
    uint32_t public_handle_generation;
    _Atomic size_t active_ops;
    pthread_mutex_t lock;
    llam_wait_queue_t waiters;
    /*
     * A signal/broadcast removes waiters from waiters before the task returns
     * from llam_cond_wait(). Keep destroy from freeing the cond while those
     * wake results are still being consumed by resumed waiters.
     */
    atomic_uint inflight_waiters;
};

/** @brief Bounded pointer channel with separate sender and receiver wait queues. */
struct llam_channel {
    llam_runtime_t *owner_runtime;
    struct llam_channel *registry_next;
    size_t public_handle_slot;
    uint32_t public_handle_generation;
    _Atomic size_t active_ops;
    pthread_mutex_t lock;
    void **buffer;
    struct llam_channel *cache_next;
    size_t capacity;
    size_t ring_capacity;
    size_t mask;
    size_t head;
    size_t tail;
    size_t count;
    atomic_uint inflight_waiters;
    bool closed;
    llam_wait_queue_t send_waiters;
    llam_wait_queue_t recv_waiters;
};

/**
 * @brief Task object owned by the runtime allocator.  A task carries its fiber
 * context, stack allocation, scheduler links, wait state, optional active I/O
 * request, optional blocking job, and diagnostic timing counters.
 */
struct llam_task {
    llam_runtime_t *owner_runtime;
    struct llam_task *registry_next;
    uint64_t id;
    size_t public_handle_slot;
    atomic_uint public_handle_generation;
    _Atomic size_t active_ops;
    /*
     * The scheduler owns most task state transitions, but wake producers,
     * watchdog/debug, timeout, and dynamic-rehome paths can sample or rewrite
     * wait diagnostics concurrently. Keep the externally sampled state fields
     * atomic so those control paths stay race-free without taking every hot
     * scheduler-path lock.
     */
    atomic_uint state;
    atomic_uint wait_reason;
    atomic_uint_fast64_t run_generation;
    unsigned flags;
    /* Atomic locality hint, updated when parked ownership is rehomed. */
    atomic_uint home_shard;
    unsigned live_shard;
    atomic_uint last_shard;
    atomic_uint parked_shard;
    /* Heap-lock owner for active_timer; UINT_MAX means detached/no active heap. */
    atomic_uint active_timer_heap_shard;
    atomic_uint task_class;
    atomic_uint base_task_class;
    llam_mutex_t *owned_mutexes;
    uint64_t deadline_ns;
    llam_cancel_token_t *cancel_token;
    llam_cancel_token_t *group_cancel_token; /* Retained, immutable after spawn. */
    llam_cancel_token_t *operation_cancel_token; /* G-owned, stable through callback completion. */
    uint64_t operation_deadline_ns;
    uint64_t request_deadline_ns; /* Immutable spawn budget; deadline_ns belongs to the active timer. */
    bool io_scope_active;
    /* Non-NULL means the task handle is borrowed and only this group may join it. */
    llam_task_group_t *owning_group;
    bool group_retirement_pending;
    /* Scope execution owns this completion reference until final task retirement. */
    llam_future_t *scope_completion;
    llam_task_fn entry;
    void *arg;
    llam_managed_catalog_t *managed_catalog;
    uint32_t managed_execution_class;
    llam_worker_t *managed_execution_worker;
    llam_local_executor_t *local_executor;
    bool local_executor_retired;
    uint64_t managed_execution_generation;
    _Alignas(16) llam_ctx_t ctx;
    _Atomic(llam_worker_t *) managed_dispatch_owner;
#if defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT) && \
    ((defined(__linux__) && defined(__x86_64__)) || (LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64) || LLAM_ASYNC_CONTEXT_SHARED)
    /* Persistent async capsules belong to this G, not a worker landing stack. */
    void *async_preempt_task;
#endif
    void *stack_mapping;
    size_t mapping_size;
    void *stack_base;
    size_t stack_size;
    llam_stack_cache_entry_t stack_cache_entry;
    pthread_mutex_t lock;
    bool lock_initialized;
    atomic_uint task_listed;
    atomic_uint scan_refs;
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    /* Scheduler-owned terminal G: neither the allocator nor controller owns this link. */
    llam_task_t *windows_async_retire_next;
    bool windows_async_retire_queued;
    atomic_uint windows_async_execution_owed;
    unsigned windows_async_debt_owner;
    uint64_t windows_async_debt_run;
    DWORD windows_async_saved_last_error;
    unsigned windows_async_internal_yield_depth;
    /* Exclusive reclaim claim, retained until the scheduler finalizes it. */
    llam_task_t *windows_async_finalizer_next;
    bool windows_async_finalizer_queued;
    unsigned windows_async_finalizer_owner;
#endif
    llam_task_t *all_next;
    llam_task_t *all_prev;
    llam_task_t *alloc_next;
    llam_task_t *queue_next;
    llam_task_t *queue_prev;
    llam_task_t *join_waiters;
    unsigned join_waiter_count;
    atomic_uint join_waiter_hint;
    _Atomic(llam_task_t *) join_target;
    llam_task_t *wait_next;
    llam_cancel_registration_t cancel_links[LLAM_CANCEL_SOURCE_COUNT];
    llam_wait_node_t embedded_wait_node;
    /*
     * Wait ownership is mutated by the scheduler thread that parked the task
     * and can be sampled or cleared by runtime-stop, timeout, cancellation, and
     * diagnostics on other OS threads. The pointed-to wait queues still own
     * their concrete mutation under their own locks; these atomics only publish
     * the current owner without creating TSan-visible metadata races.
     */
    _Atomic(llam_wait_node_t *) active_wait_node;
    _Atomic(llam_wait_queue_t *) active_wait_queue;
    _Atomic(pthread_mutex_t *) active_wait_queue_lock;
    _Atomic(llam_channel_select_state_t *) active_select_state;
    _Atomic(void *) active_wait_lifetime_ops;
    /*
     * The high bit closes wait-owner publication; the remaining bits count
     * cancellation resolvers that may still hold raw owner pointers.  A close
     * prevents new resolver claims and drains old claims before recyclable wait
     * state is cleared or returned to an allocator.
     */
    atomic_uint wait_resolver_state;
    atomic_uint_fast64_t wait_generation;
    llam_io_req_t embedded_io_req;
    _Atomic(llam_io_req_t *) active_io_req;
    /* Operation generation published with active_io_req to reject address ABA. */
    atomic_uint_fast64_t active_io_generation;
    _Atomic(llam_block_job_t *) active_block_job;
    llam_task_result_t application_result; /* Published by completed release. */
    llam_task_local_entry_t *task_locals;
    bool handoff_sample_current;
    unsigned enqueue_hot;
    unsigned alloc_owner_shard;
    bool admission_counted;
    bool alloc_external_pool;
    uint64_t last_runnable_ns;
    uint64_t last_yield_ns;
    uint64_t last_started_ns;
    uint64_t last_run_ns;
    uint64_t total_run_ns;
    uint64_t opaque_block_started_ns;
    uint64_t last_opaque_block_ns;
    uint64_t max_opaque_block_ns;
    uint64_t opaque_block_count;
    void *blocking_result;
    int saved_errno;
#if LLAM_ASAN_FIBERS
    void *asan_fake_stack;
#elif LLAM_TSAN_FIBERS
    void *tsan_fiber;
#endif
    int blocking_errno;
    /*
     * Wake errors can be published by timer/cancel/blocking helper threads while
     * the task itself consumes them or diagnostics samples live task state.
     */
    atomic_int wake_error_code;
    atomic_uint opaque_blocking_depth;
    bool opaque_uses_helper;
    bool opaque_uses_redirect;
    unsigned safepoint_tick;
    unsigned preempt_poll_tick;
    _Atomic size_t last_stack_used;
    _Atomic size_t stack_high_water;
    llam_timer_node_t embedded_timer_node;
    llam_timer_node_t *active_timer;
    atomic_uint preempt_requested;
    /* Only internal cleanup waits alter this G-local policy; tokens stay set. */
    atomic_uint cleanup_wait_depth;
    atomic_uint borrowed_drain_depth;
    atomic_uint completed;
    atomic_uint reclaim_ready;
    atomic_uint reclaim_claimed;
    atomic_uint join_claimed;
    atomic_uint detached;
    unsigned join_waiter_count_at_exit;
    unsigned forced_yield_budget;
    /* Immutable backing span for host-pool tasks; NULL for managed slabs. */
    llam_alloc_chunk_t *alloc_span;
    /* Allocation-registry unlink only; protected by its registry mutex. */
    struct llam_task **registry_prev_link;
    /* Owned by this G's C frames, including after a cooperative M migration. */
    unsigned io_handoff_depth;
};

/** @brief Intrusive task-local storage value linked from its owning task. */
struct llam_task_local_entry {
    llam_task_local_entry_t *next;
    llam_task_local_key_t key;
    void *value;
    llam_task_cleanup_fn cleanup;
};

/** @brief Structured-concurrency group that owns a set of child task handles. */
struct llam_task_group {
    llam_runtime_t *owner_runtime;
    pthread_mutex_t lock;
    struct llam_task_group *registry_next;
    llam_cancel_token_t *cancel_token;
    llam_task_t **tasks;
    size_t count;
    size_t capacity;
    size_t active_spawns;
    size_t pending_retirements;
    _Atomic size_t lifetime_refs;
    llam_channel_t *drain_event;
    bool sealed;
    bool drain_signalled;
    _Atomic size_t active_ops;
    size_t public_handle_slot;
    uint32_t public_handle_generation;
    uint32_t flags;
    bool joining;
    bool lock_initialized;
};

/** @brief Legacy and registered native worker roles. */
typedef enum llam_worker_role {
    LLAM_WORKER_ROLE_PRIMARY = 1,
    LLAM_WORKER_ROLE_OPAQUE_HELPER = 2,
    LLAM_WORKER_ROLE_MANAGED = 3,
    LLAM_WORKER_ROLE_NATIVE_AFFINE = 4,
    LLAM_WORKER_ROLE_LEGACY_COMPAT = 5,
} llam_worker_role_t;

/** @brief One immutable execution-authority protocol for a runtime run. */
typedef enum llam_execution_lease_mode {
    LLAM_EXECUTION_LEASE_LEGACY = 0,
    LLAM_EXECUTION_LEASE_REGISTERED = 1
} llam_execution_lease_mode_t;

/** @brief M execution state used by cooperative detach and relief checks. */
typedef enum llam_worker_exec_state {
    LLAM_WORKER_EXEC_IDLE = 0,
    LLAM_WORKER_EXEC_SCHEDULER = 1,
    LLAM_WORKER_EXEC_MANAGED_SAFE = 2,
    LLAM_WORKER_EXEC_RUNTIME_UNSAFE = 3,
    LLAM_WORKER_EXEC_FOREIGN = 4,
    LLAM_WORKER_EXEC_STOPPING = 5
} llam_worker_exec_state_t;

/** @brief Why the fail-closed relief gate rejected a candidate M. */
typedef enum llam_relief_defer_reason {
    LLAM_RELIEF_DEFER_NONE = 0,
    LLAM_RELIEF_DEFER_NO_TASK = 1,
    LLAM_RELIEF_DEFER_RUNTIME_CRITICAL = 2,
    LLAM_RELIEF_DEFER_PREEMPT_DISABLED = 3,
    LLAM_RELIEF_DEFER_UNSAFE_STATE = 4,
    LLAM_RELIEF_DEFER_UNKNOWN_STATE = 5,
    LLAM_RELIEF_DEFER_STALE_P_TICKET = 6
} llam_relief_defer_reason_t;

/** @brief Legacy execution-lease state owned by one scheduler shard. */
typedef enum llam_legacy_lease_state {
    LLAM_LEASE_PRIMARY_OWNED = 1,
    LLAM_LEASE_TRANSFER_TO_HELPER = 2,
    LLAM_LEASE_HELPER_OWNED = 3,
    LLAM_LEASE_TRANSFER_TO_PRIMARY = 4,
    LLAM_LEASE_REDIRECTED_NO_EXECUTOR = 5,
    LLAM_LEASE_STOPPING = 6,
    LLAM_LEASE_REGISTERED_FREE = 7,
    LLAM_LEASE_REGISTERED_OWNED = 8
} llam_legacy_lease_state_t;

/**
 * @brief Embedded coordinator for the legacy primary/helper execution lease.
 *
 * All fields are plain because the containing shard's @c opaque_lock is the
 * handoff/lease lock.  Callers that need a cross-thread observation must hold
 * that lock before reading this record.
 */
typedef struct llam_legacy_lease {
    llam_worker_t *owner;
    uint64_t owner_incarnation;
    uint64_t epoch;
    llam_worker_t *return_worker;
    uint64_t return_incarnation;
    uint64_t transfer_sequence;
    uint64_t handback_ack_sequence;
    llam_legacy_lease_state_t state;
} llam_legacy_lease_t;

/** @brief Versioned owner state for the private processor (P) projection. */
typedef enum llam_processor_owner_state {
    LLAM_PROCESSOR_OWNER_FREE = 0,
    LLAM_PROCESSOR_OWNER_OWNED = 1,
    LLAM_PROCESSOR_OWNER_TRANSFERRING = 2,
    LLAM_PROCESSOR_OWNER_STOPPING = 3
} llam_processor_owner_state_t;

/**
 * @brief Generation-checked M/P ownership projection.
 *
 * The record is protected by the compatibility shard's existing @c lock, the
 * first P payload lock. The lease state and epoch identify which Phase 1A
 * publication this record projects; the P generation versions changes to
 * that projection. The lease remains the execution-publication authority.
 */
typedef struct llam_processor_owner_record {
    llam_worker_t *owner_m;
    uint64_t worker_incarnation;
    uint64_t lease_projection_epoch;
    uint64_t p_generation;
    llam_legacy_lease_state_t lease_state;
    llam_processor_owner_state_t state;
} llam_processor_owner_record_t;

/**
 * @brief Non-owning, processor-bound ticket for one operational lease owner.
 *
 * This tuple pins neither the worker nor its processor/runtime storage. The
 * caller must otherwise keep that storage alive and revalidate the ticket at
 * every operation boundary before using P-owned resources.
 */
typedef struct llam_processor_owner_ticket {
    const llam_processor_t *processor;
    llam_worker_t *owner_m;
    uint64_t worker_incarnation;
    uint64_t lease_projection_epoch;
    uint64_t p_generation;
    llam_legacy_lease_state_t lease_state;
    llam_processor_owner_state_t state;
} llam_processor_owner_ticket_t;

/** @brief Distinct authorization modes for bounded P queue operations. */
typedef enum llam_processor_queue_access_mode {
    LLAM_PROCESSOR_QUEUE_ACCESS_NONE = 0,
    LLAM_PROCESSOR_QUEUE_ACCESS_EXECUTION = 1,
    LLAM_PROCESSOR_QUEUE_ACCESS_STOPPING_DRAIN = 2,
    LLAM_PROCESSOR_QUEUE_ACCESS_REDIRECT_RELEASE = 3
} llam_processor_queue_access_mode_t;

/**
 * @brief Non-owning authority snapshot for one bounded P queue operation.
 *
 * EXECUTION is derived from an ordinary live P ticket. STOPPING_DRAIN is a
 * separate, restricted shutdown capability, and REDIRECT_RELEASE authorizes
 * only evacuation by the lease return claimant. None of these snapshots pins
 * runtime, processor, or worker lifetime.
 */
typedef struct llam_processor_queue_access {
    const llam_processor_t *processor;
    llam_worker_t *actor_m;
    uint64_t actor_incarnation;
    llam_worker_t *projected_owner_m;
    uint64_t projected_worker_incarnation;
    uint64_t lease_projection_epoch;
    uint64_t p_generation;
    llam_legacy_lease_state_t lease_state;
    llam_processor_owner_state_t owner_state;
    llam_processor_queue_access_mode_t mode;
} llam_processor_queue_access_t;

/** @brief Immutable half-open code interval eligible for experimental capture. */
typedef struct llam_async_preempt_range {
    uintptr_t begin;
    uintptr_t end;
} llam_async_preempt_range_t;

typedef enum llam_preempt_backend_flag {
    LLAM_PREEMPT_BACKEND_COOPERATIVE = UINT32_C(1) << 0U,
    LLAM_PREEMPT_BACKEND_ASYNC_CONTEXT = UINT32_C(1) << 1U,
    LLAM_PREEMPT_BACKEND_METADATA_V1 = UINT32_C(1) << 2U
} llam_preempt_backend_flag_t;

typedef enum llam_preempt_async_state {
    LLAM_PREEMPT_ASYNC_UNAVAILABLE = 0,
    LLAM_PREEMPT_ASYNC_DISABLED = 1,
    LLAM_PREEMPT_ASYNC_RANGES_READY = 2,
    LLAM_PREEMPT_ASYNC_ACTIVE = 3,
    LLAM_PREEMPT_ASYNC_PREPARED = 4
} llam_preempt_async_state_t;

typedef enum llam_preempt_failure_reason {
    LLAM_PREEMPT_FAILURE_NONE = 0,
    LLAM_PREEMPT_FAILURE_BUILD_DISABLED = 1,
    LLAM_PREEMPT_FAILURE_UNSUPPORTED_PLATFORM = 2,
    LLAM_PREEMPT_FAILURE_COOPERATIVE_MODE = 3,
    LLAM_PREEMPT_FAILURE_NO_SAFE_RANGES = 4,
    LLAM_PREEMPT_FAILURE_SINGLE_SHARD_REQUIRED = 5,
    LLAM_PREEMPT_FAILURE_DETERMINISTIC_REQUIRED = 6,
    LLAM_PREEMPT_FAILURE_HELPER_ACTIVE = 7,
    LLAM_PREEMPT_FAILURE_SIGNAL_CONFLICT = 8,
    LLAM_PREEMPT_FAILURE_CONTEXT_UNSUPPORTED = 9,
    LLAM_PREEMPT_FAILURE_CONTEXT_ALLOCATION = 10,
    LLAM_PREEMPT_FAILURE_CAPTURE_SLOT_BUSY = 11,
    LLAM_PREEMPT_FAILURE_SIGNAL_FRAME_UNSUPPORTED = 12,
    LLAM_PREEMPT_FAILURE_WORKER_START = 13,
    LLAM_PREEMPT_FAILURE_DYNAMIC_UNSUPPORTED = 14,
    LLAM_PREEMPT_FAILURE_INVALID_CONFIG = 15
} llam_preempt_failure_reason_t;

typedef enum llam_preempt_effective_policy {
    LLAM_PREEMPT_EFFECTIVE_OFF = 0,
    LLAM_PREEMPT_EFFECTIVE_COOPERATIVE = 1,
    LLAM_PREEMPT_EFFECTIVE_HYBRID = 2
} llam_preempt_effective_policy_t;

/**
 * @brief Private backend capability/fallback record; not part of the public ABI.
 */
typedef struct llam_preempt_capability_record {
    uint32_t compiled_backends;
    atomic_uint async_state;
    atomic_uint failure_reason;
    atomic_uint_fast64_t registered_safe_ranges;
} llam_preempt_capability_record_t;

/**
 * @brief Processor resource cell associated with one scheduler shard.
 *
 * The compatibility identity fields remain the stable link to the legacy
 * shard. Topology, ordinary scheduler wake state, runnable queues, normal-lane
 * depth/fairness, active timer heap, allocator, and processor-local stack
 * caches live in this cell. I/O-node backends, task registry, metrics, trace,
 * and the Phase 1A lease remain on their existing owners.
 */
struct llam_processor {
    llam_runtime_t *runtime;
    llam_shard_t *compat_shard;
    unsigned id;
    llam_processor_owner_record_t owner_record;
    unsigned cpu_id;
    unsigned node_index;
    unsigned io_node_index;
    atomic_uint online;
    int event_fd;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint event_pending;
    llam_queue_t inject_q;
    atomic_uint inject_depth;
    llam_queue_t hot_q;
    llam_queue_t norm_q;
    llam_cldeque_t norm_cldeque;
    atomic_uint norm_depth;
    unsigned hot_streak;
    unsigned direct_handoff_streak;
    unsigned autotune_handoff_sample_seq;
    unsigned autotune_wake_latency_sample_countdown;
    bool autotune_handoff_sample_current;
    llam_timer_node_t *timers;
    llam_timer_node_t **timer_heap;
    size_t timer_heap_len;
    size_t timer_heap_cap;
    atomic_uint timer_count;
    atomic_uint timer_callbacks_active;
    llam_allocator_t allocator;
    bool stack_cache_lock_initialized;
    llam_stack_cache_entry_t *stack_cache_default;
    llam_stack_cache_entry_t *stack_cache_large;
    llam_stack_cache_entry_t *stack_cache_huge;
    llam_stack_cache_entry_t *stack_cache_entry_free;
    unsigned stack_cache_default_count;
    unsigned stack_cache_large_count;
    unsigned stack_cache_huge_count;
    pthread_mutex_t stack_cache_lock;
};

/**
 * @brief Registered M identity and execution-publication slot.
 *
 * Incarnation changes whenever the owning native scheduler entry starts.
 * Execution publication, current-P publication, run generations, M state, and
 * one explicit foreign token are local to this worker. P-owned queues/timers/
 * allocator/cache live on its current processor. The compatibility home stays
 * stable across P loans; legacy metrics remain on that home shard.
 */
struct llam_worker {
    /* Immutable membership; slots and their storage live until runtime teardown. */
    llam_runtime_t *registry_runtime;
    size_t registry_slot;
    llam_shard_t *compat_shard;
    llam_processor_t *associated_processor;
    llam_worker_role_t role;
    atomic_uint_fast64_t incarnation;
    /* Native binding metadata uses the immutable home shard's lease lock. */
    pthread_t native_thread;
    atomic_bool native_thread_live;
    atomic_uint_fast64_t binding_incarnation;
    /* Set while a live primary binding waits for a merge pause boundary. */
    atomic_bool lease_reacquire_pending;
    /* Worker-local G and P publications; the lease remains their authority. */
    _Atomic(llam_task_t *) active_g;
    _Atomic(llam_processor_t *) current_p;
    atomic_uint execution_state;
    atomic_uint runtime_critical_depth;
    atomic_uint preempt_disable_depth;
    /* Native entry thunks revoke public G/P authority through nested callbacks. */
    atomic_uint_fast64_t managed_reservation;
    atomic_bool managed_slot_used;
    atomic_bool managed_slot_closing;
    _Atomic(llam_local_executor_t *) local_executor;
    atomic_uint native_domain_depth;
    unsigned native_domain_slot;
    unsigned preempt_region_depth; /* Native-M-local; never read by capture controllers. */
    llam_task_t *preempt_region_task;
    uint64_t preempt_region_generation;
    atomic_uint_fast64_t run_generation;
    atomic_uintptr_t async_preempt_state;
    /* Backend routing cache, published before native enable and cleared after
     * all Ms join. This pointer grants no execution or native authority. */
    void *async_preempt_control;
    /* Lock-free advisory mirror for signal-time validation of the P ticket. */
    atomic_uint_fast64_t async_preempt_ticket_lease_epoch;
    atomic_uint_fast64_t async_preempt_ticket_generation;
    uint64_t foreign_token_generation;
    llam_foreign_token_t foreign_token;
    atomic_uint_fast64_t last_run_started_ns;
    atomic_uint_fast64_t last_safepoint_ns;
    atomic_uint_fast64_t last_idle_wake_ns;
    void *signal_stack;
    size_t signal_stack_size;
    stack_t previous_sigaltstack;
    bool sigaltstack_installed;
    uint64_t signal_stack_incarnation;
};

/**
 * @brief Scheduler shard and compatibility composition root. The embedded
 * processor owns topology, ordinary scheduler wake state, queues, timers,
 * allocator, and processor-local stack caches. The shard retains worker and
 * lease lifecycle, task registry, metrics, and opaque-blocking compensation.
 */
struct llam_shard {
    llam_runtime_t *runtime;
    unsigned id;
    llam_processor_t processor;
    llam_worker_t primary_worker;
    llam_worker_t opaque_helper_worker;
    llam_legacy_lease_t legacy_lease;
    atomic_uint inflight_io_waiters;
    atomic_uint merge_pause_requested;
    atomic_uint merge_pause_ack;
    /* Versioned merge-pause publication; all values are monotonic generations. */
    atomic_uint_fast64_t merge_pause_request_sequence;
    atomic_uint_fast64_t merge_pause_ack_sequence;
    atomic_uint_fast64_t merge_pause_ack_lease_epoch;
    atomic_uint_fast64_t merge_pause_ack_worker_incarnation;
    atomic_uint steal_pause_ack;
    /* Runtime-wide steal pauses use a per-shard ACK tuple for each request. */
    atomic_uint_fast64_t steal_pause_request_sequence;
    atomic_uint_fast64_t steal_pause_ack_sequence;
    atomic_uint_fast64_t steal_pause_ack_lease_epoch;
    atomic_uint_fast64_t steal_pause_ack_worker_incarnation;
    bool thread_started;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_mutex_t opaque_lock;
    pthread_cond_t opaque_cv;
    bool lock_initialized;
    bool opaque_lock_initialized;
    bool opaque_cv_initialized;
#if LLAM_RUNTIME_BACKEND_LINUX || LLAM_PLATFORM_WINDOWS || LLAM_RUNTIME_BACKEND_KQUEUE
    atomic_uint opaque_wake_seq;
#endif
#if defined(__APPLE__)
    semaphore_t opaque_sem;
    bool opaque_sem_initialized;
#endif
    pthread_t opaque_helper_thread;
    pthread_t primary_thread;
    void *signal_stack_mapping;
    size_t signal_stack_mapping_size;
    bool opaque_helper_thread_started;
    atomic_bool opaque_helper_exit_ack;
    bool opaque_helper_ready;
    bool opaque_helper_active;
    atomic_uint opaque_helper_active_hint;
#if defined(__linux__)
    atomic_uint opaque_helper_opaque_wait;
#endif
    bool opaque_helper_stop;
    bool opaque_helper_failed;
    bool opaque_redirect_active;
    unsigned opaque_redirect_target_id;
    unsigned opaque_compensation_depth;
    unsigned opaque_compensation_depth_peak;
    unsigned opaque_redirect_depth;
    unsigned opaque_redirect_depth_peak;
    llam_task_t *all_tasks;
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    llam_task_t *windows_async_retire_head;
    atomic_uint windows_async_retire_count;
    atomic_uint windows_async_execution_debt;
    llam_task_t *windows_async_finalizer_head;
    atomic_uint windows_async_finalizer_count;
#endif
    _Alignas(16) llam_ctx_t scheduler_ctx;
    _Alignas(16) llam_ctx_t opaque_scheduler_ctx;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint live_tasks;
    uint64_t next_task_seq;
    llam_metrics_t metrics;
    llam_trace_event_t trace_ring[LLAM_TRACE_RING_CAP];
    atomic_uint_fast64_t trace_head;
};

/**
 * @brief I/O node.  Nodes own the platform event backend (io_uring on Linux, kqueue
 * state on Darwin) plus watch tables and submission/control queues.  Shards
 * submit requests to nodes, and nodes complete requests back to task owners.
 */
struct llam_node {
    llam_runtime_t *runtime;
    unsigned index;
    unsigned kernel_node_id;
    bool ring_ready;
    bool thread_started;
    bool supports_read;
    bool supports_recv;
    bool supports_write;
    bool supports_accept;
    bool supports_connect;
    bool supports_poll;
    bool supports_multishot_recv;
    bool supports_multishot_accept;
    bool supports_multishot_poll;
    bool supports_provided_buffers;
    bool cq_eventfd_registered;
    bool mach_wake_enabled;
    pthread_t thread;
    int event_fd;
    uint32_t mach_wake_port;
    uint32_t mach_wake_pset;
    void *windows_iocp_handle;
    void *windows_fd_assoc_head;
    void *windows_io_op_free;
    void *windows_accept_socket_free;
#if LLAM_RUNTIME_BACKEND_WINDOWS
    LPFN_ACCEPTEX windows_acceptex;
    LPFN_CONNECTEX windows_connectex;
#else
    void *windows_acceptex;
    void *windows_connectex;
#endif
    unsigned windows_completion_batch;
    unsigned windows_use_skip_completion_on_success;
    unsigned windows_io_op_free_count;
    unsigned windows_io_op_free_max;
    unsigned windows_accept_socket_free_count;
    unsigned windows_accept_socket_free_max;
    unsigned windows_accept_prepost;
    unsigned windows_poll_timeout_ms;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint event_pending;
    pthread_mutex_t submit_lock;
    pthread_mutex_t windows_assoc_lock;
    pthread_mutex_t watch_lock;
    pthread_mutex_t recv_buf_lock;
    bool submit_lock_initialized;
    bool windows_assoc_lock_initialized;
    bool watch_lock_initialized;
    bool recv_buf_lock_initialized;
    llam_io_req_t *submit_head;
    llam_io_req_t *submit_tail;
    llam_io_control_op_t *control_head;
    llam_io_control_op_t *control_tail;
#if LLAM_RUNTIME_BACKEND_LINUX
    llam_io_control_op_t *linux_backend_control_head;
    llam_io_control_op_t *linux_backend_control_tail;
#endif
    llam_poll_watch_t *poll_watches;
    llam_accept_watch_t *accept_watches;
    llam_recv_watch_t *recv_watches;
    llam_watch_index_t poll_watch_index;
    llam_watch_index_t accept_watch_index;
    llam_watch_index_t recv_watch_index;
    llam_poll_watch_t *retired_poll_watches;
    llam_accept_watch_t *retired_accept_watches;
    llam_recv_watch_t *retired_recv_watches;
    struct io_uring ring;
    struct io_uring_buf_ring *recv_buf_ring;
    unsigned char *recv_buf_storage;
    unsigned recv_buf_entries;
    unsigned recv_buf_mask;
    int recv_buf_group;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint pending_ops;
    bool sqpoll_enabled;
#if LLAM_RUNTIME_BACKEND_LINUX
    bool linux_submit_retry;
    bool linux_submit_terminal;
    int (*linux_submit_override)(struct llam_node *node,
                                 unsigned expected,
                                 void *arg);
    void *linux_submit_override_arg;
#endif
    unsigned sqpoll_cpu;
    atomic_uint_fast64_t submit_batches;
    atomic_uint_fast64_t submit_entries;
    atomic_uint_fast64_t submit_calls;
    atomic_uint_fast64_t submit_syscalls;
    atomic_uint_fast64_t windows_cancel_controls;
    atomic_uint_fast64_t windows_cancel_success;
    atomic_uint_fast64_t windows_cancel_failures;
    atomic_uint_fast64_t windows_cancel_not_found;
    atomic_uint_fast64_t windows_immediate_completions;
    atomic_uint_fast64_t windows_skip_completion_handles;
    atomic_uint_fast64_t windows_skip_completion_failures;
    atomic_uint max_submit_batch;
    atomic_uint last_cq_depth;
    atomic_uint max_cq_depth;
    atomic_uint_fast64_t unsupported_ops;
    atomic_uint_fast64_t provided_buf_acquires;
    atomic_uint_fast64_t provided_buf_returns;
};

/**
 * @brief Runtime instance state.
 *
 * Each explicit runtime owns its shards, I/O nodes, helper threads, task lists,
 * overflow queues, caches, and blocking pool until destruction. Process-wide
 * signal and affinity hooks are coordinated separately so peer runtimes do not
 * inherit or tear down each other's scheduler state.
 */
struct llam_runtime {
    llam_runtime_t *registry_next;
    uint64_t runtime_id;
    uint64_t public_handle_secret;
    bool heap_allocated;
    atomic_bool destroy_claimed;
    _Atomic size_t active_ops;
    atomic_bool initialized;
    atomic_bool exec_started;
    atomic_bool draining; /* Persistent closing gate; ordinary stop remains reusable. */
    _Atomic uint64_t admitted_tasks;
    uint64_t max_tasks;
    uint64_t max_blocking_jobs;
    unsigned observed_shards;
    unsigned active_shards;
    atomic_uint online_shards;
    atomic_uint online_shards_min;
    atomic_uint online_shards_max;
    unsigned dynamic_online_floor;
    unsigned active_nodes;
    unsigned deterministic;
    unsigned forced_yield_every;
    unsigned experimental_shard_rings;
    unsigned experimental_shard_rings_multishot;
    unsigned experimental_dynamic_shards;
    unsigned experimental_lockfree_normq;
    unsigned experimental_huge_alloc_requested;
    unsigned experimental_huge_alloc_active;
    unsigned experimental_sqpoll_requested;
    unsigned experimental_sqpoll_active;
    llam_runtime_profile_t profile;
    unsigned sqpoll_cpu_reserved;
    int sqpoll_cpu;
    bool xsave_enabled;
    /* Process-global x86 FP switch globals stay published until this ref drops. */
    bool fp_globals_retained;
    bool winsock_started;
    unsigned windows_unsafe_skip_task_simd;
#if LLAM_RUNTIME_BACKEND_WINDOWS
    _Atomic(uintptr_t) windows_nonblock_cache[LLAM_WINDOWS_NONBLOCK_CACHE_CAP];
#endif
    uint64_t xsave_mask;
    size_t xsave_area_size;
    size_t xsave_area_alloc_size;
    uint64_t idle_spin_ns;
    unsigned idle_spin_max_iters;
    atomic_uint next_spawn_shard;
    unsigned block_worker_count;
    unsigned block_threads_started;
    pthread_t init_thread;
    llam_cpu_set_t init_thread_affinity;
    bool init_thread_affinity_valid;
    unsigned *allowed_cpus;
    unsigned *kernel_node_ids;
    llam_shard_t *shards;
    /* Constructed before native threads start; never resized during execution. */
    llam_execution_lease_mode_t execution_lease_mode;
    llam_managed_catalog_t *managed_catalog;
    /* Structured lock protects appends; teardown takes this after workers join. */
    llam_future_t *scope_retirements;
    const struct llam_managed_scheduler_ops *managed_scheduler_ops;
    void *managed_scheduler_data;
    llam_worker_t **worker_slots;
    size_t worker_slot_count;
    llam_worker_t *managed_workers;
    size_t managed_worker_count;
    /* Accepted foreign callbacks waiting to resume on a fresh P. Advisory
     * pressure only; their per-M tokens retain the actual G/native lifetime. */
    atomic_uint managed_foreign_returns_pending;
    struct llam_capsule_pool *managed_capsule_pool; /* Native-enabled publication gate. */
    unsigned portable_processor_count;
    unsigned compatibility_processor_count;
    bool managed_policy_pools;
    llam_node_t *nodes;
    pthread_t *block_threads;
    pthread_t ctrl_thread;
    bool ctrl_thread_started;
    bool task_list_lock_initialized;
    bool stack_cache_lock_initialized;
    bool block_lock_initialized;
    bool overflow_lock_initialized;
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    bool windows_async_config_lock_initialized;
    pthread_mutex_t windows_async_config_lock;
    unsigned windows_async_host_spawn_admits;
#endif
    pthread_mutex_t task_list_lock;
    pthread_mutex_t stack_cache_lock;
    llam_task_t *all_tasks;
    llam_stack_cache_entry_t *stack_cache_default;
    llam_stack_cache_entry_t *stack_cache_large;
    llam_stack_cache_entry_t *stack_cache_huge;
    llam_stack_cache_entry_t *stack_cache_entry_free;
    unsigned stack_cache_default_count;
    unsigned stack_cache_large_count;
    unsigned stack_cache_huge_count;
    /* Fallback counts include both tiers; warm entries are popped first. */
    llam_stack_cache_entry_t *stack_cache_cold[3];
    unsigned stack_cache_warm_count[3];
    pthread_mutex_t block_lock;
    pthread_cond_t block_cv;
    pthread_mutex_t overflow_lock;
    llam_queue_t overflow_q;
    llam_block_job_t *block_head;
    llam_block_job_t *block_tail;
    llam_alloc_chunk_t *block_job_chunks;
    _Alignas(LLAM_CACHELINE_BYTES) _Atomic(llam_block_job_t *) block_job_free;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint block_wake_seq;
    struct sigaction previous_preempt_action;
    struct sigaction previous_segv_action;
    bool preempt_signal_installed;
    bool segv_signal_installed;
    bool block_cv_initialized;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint block_pending;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint block_active;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint block_active_peak;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint live_tasks;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint live_task_shards;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint active_io_waiters;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint next_task_id;
    _Alignas(LLAM_CACHELINE_BYTES) atomic_uint overflow_depth;
    atomic_uint_fast64_t global_epoch;
    atomic_bool stop_requested;
    atomic_bool shutdown_requested;
    atomic_int fatal_errno;
    atomic_uint deferred_fatal_pending;
    uint64_t deadlock_progress_snapshot;
    unsigned deadlock_probe_streak;
    unsigned dynamic_scale_up_streak;
    unsigned dynamic_scale_down_streak;
    unsigned dynamic_scale_cooldown;
    unsigned trace_events_enabled;
    unsigned wake_latency_metrics_enabled;
    unsigned autotune_wake_latency_enabled;
    unsigned autotune_wake_latency_sample_mask;
    unsigned run_timing_enabled;
    unsigned stack_sampling_enabled;
    unsigned task_list_eager;
    unsigned direct_handoff_stats_enabled;
    unsigned direct_handoff_stats_sample_mask;
    unsigned direct_handoff_burst;
    atomic_uint direct_handoff_budget;
    unsigned direct_handoff_live_limit;
    unsigned direct_handoff_allow_timers;
    unsigned wake_handoff_enabled;
    unsigned cheap_safepoint;
    unsigned safepoint_clock_period;
    unsigned preempt_mode;
    unsigned preempt_poll_period;
    uint64_t preempt_quantum_ns;
    llam_preempt_capability_record_t preempt_capability;
    atomic_uint async_preempt_enabled;
    int async_preempt_signal;
    llam_async_preempt_range_t *async_preempt_ranges;
    size_t async_preempt_range_count;
    size_t async_preempt_range_capacity;
#if defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT) && \
    ((defined(__linux__) && defined(__x86_64__)) || (LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64) || LLAM_ASYNC_CONTEXT_SHARED)
    /* Private all-worker preparation, admission and run-generation record. */
    void *async_preempt_control;
#endif
#if LLAM_PLATFORM_WINDOWS && LLAM_ARCH_X86_64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
    uint64_t windows_async_range_generation;
#endif
    unsigned spawn_fanout_wake_interval;
    unsigned spawn_fanout_wake_interval_forced;
    unsigned spawn_fanout_adaptive;
    unsigned channel_local_handoff_enabled;
    unsigned channel_safepoint_interval;
    llam_autotune_control_t autotune;
    atomic_uint steal_pause_active;
    atomic_uint_fast64_t steal_pause_request_sequence;
};


static inline unsigned llam_runtime_direct_handoff_budget(const llam_runtime_t *rt) {
    return rt != NULL ? atomic_load_explicit(&rt->direct_handoff_budget, memory_order_relaxed) : 0U;
}

static inline bool llam_runtime_runnable_latency_enabled(const llam_runtime_t *rt) {
    return rt != NULL &&
           (rt->wake_latency_metrics_enabled != 0U ||
            rt->autotune_wake_latency_enabled != 0U);
}

static inline bool llam_autotune_sample_countdown(unsigned *countdown, unsigned mask) {
    unsigned remaining;

    if (mask == 0U) {
        return true;
    }
    remaining = *countdown;
    if (remaining == 0U) {
        *countdown = mask;
        return true;
    }
    *countdown = remaining - 1U;
    return false;
}

static inline unsigned llam_autotune_sample_xorshift(unsigned state, unsigned seed) {
    if (state == 0U) {
        state = 0x9E3779B9U ^ (seed * 0x85EBCA6BU);
        if (state == 0U) {
            state = 0x9E3779B9U;
        }
    }
    state ^= state << 13U;
    state ^= state >> 17U;
    state ^= state << 5U;
    return state;
}

static inline bool llam_runtime_should_record_handoff_stats(llam_shard_t *shard) {
    unsigned mask;
    unsigned state;

    if (shard == NULL ||
        shard->runtime == NULL ||
        shard->runtime->direct_handoff_stats_enabled == 0U) {
        return false;
    }
    mask = shard->runtime->direct_handoff_stats_sample_mask;
    if (mask == 0U) {
        return true;
    }
    state = llam_autotune_sample_xorshift(shard->processor.autotune_handoff_sample_seq, shard->id + 1U);
    shard->processor.autotune_handoff_sample_seq = state;
    return (state & mask) == 0U;
}

static inline bool llam_runtime_should_stamp_runnable_latency(llam_shard_t *shard) {
    unsigned mask;

    if (shard == NULL || shard->runtime == NULL) {
        return false;
    }
    if (shard->runtime->wake_latency_metrics_enabled != 0U) {
        return true;
    }
    if (shard->runtime->autotune_wake_latency_enabled == 0U) {
        return false;
    }
    mask = shard->runtime->autotune_wake_latency_sample_mask;
    return llam_autotune_sample_countdown(&shard->processor.autotune_wake_latency_sample_countdown, mask);
}

static inline unsigned llam_autotune_wake_latency_bucket_index(uint64_t latency_ns) {
    unsigned bucket = 0U;
    uint64_t upper_ns = 1U;

    while (bucket + 1U < LLAM_AUTOTUNE_WAKE_LATENCY_BUCKETS &&
           latency_ns > upper_ns) {
        upper_ns <<= 1U;
        ++bucket;
    }
    return bucket;
}

static inline void llam_runtime_record_autotune_wake_latency(llam_shard_t *shard,
                                                             uint64_t latency_ns) {
    unsigned bucket;

    if (shard == NULL ||
        shard->runtime == NULL ||
        shard->runtime->autotune_wake_latency_enabled == 0U) {
        return;
    }
    bucket = llam_autotune_wake_latency_bucket_index(latency_ns);
    atomic_fetch_add_explicit(&shard->metrics.autotune_wake_latency_samples, 1U, memory_order_relaxed);
    atomic_fetch_add_explicit(&shard->metrics.autotune_wake_latency_buckets[bucket], 1U, memory_order_relaxed);
}

static inline uint64_t llam_runtime_dispatch_now_ns(const llam_task_t *task,
                                                    uint64_t reusable_now_ns) {
    if (task == NULL || task->last_runnable_ns == 0U || reusable_now_ns != 0U) {
        return reusable_now_ns;
    }
    return llam_now_ns();
}

static inline void llam_runtime_record_dispatch_latency(llam_shard_t *shard,
                                                        llam_task_t *task,
                                                        uint64_t now_ns) {
    uint64_t last_runnable_ns;
    uint64_t latency_ns;

    if (shard == NULL || task == NULL || now_ns == 0U) {
        return;
    }
    last_runnable_ns = task->last_runnable_ns;
    if (last_runnable_ns == 0U || now_ns < last_runnable_ns) {
        task->last_runnable_ns = 0U;
        return;
    }
    latency_ns = now_ns - last_runnable_ns;
    if (shard->runtime != NULL && shard->runtime->wake_latency_metrics_enabled != 0U) {
        atomic_fetch_add_explicit(&shard->metrics.wake_latency_ns, latency_ns, memory_order_relaxed);
        atomic_fetch_add_explicit(&shard->metrics.wake_samples, 1U, memory_order_relaxed);
    }
    llam_runtime_record_autotune_wake_latency(shard, latency_ns);
    task->last_runnable_ns = 0U;
}


#endif
