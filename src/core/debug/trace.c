/**
 * @file src/core/debug/trace.c
 * @brief Per-worker trace-ring recording for debug and fault analysis.
 *
 * @details
 * Each shard owns a fixed-size trace ring. Runtime hot paths append compact
 * transition events when tracing is enabled, and fault/diagnostic code can read
 * recent entries without allocating memory.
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

#define LLAM_TRACE_BUSY (UINT64_C(1) << 63U)

static llam_trace_event_t *trace_slot(llam_shard_t *shard, uint64_t sequence) {
    return &shard->trace_ring[(sequence - 1U) % LLAM_TRACE_RING_CAP];
}

/**
 * @brief Append a task transition event to a shard trace ring.
 *
 * @param shard  Shard whose ring receives the event.
 * @param task   Task associated with the event, or NULL for shard-level events.
 * @param parent Running task that admitted this task, or NULL for other events.
 * @param kind   Event kind.
 * @param from   Previous task state.
 * @param to     New task state.
 * @param reason Wait/block reason associated with the transition.
 */
static void record_transition(llam_shard_t *shard,
                              llam_task_t *task,
                              llam_task_t *parent,
                              llam_trace_kind_t kind,
                              llam_task_state_id_t from,
                              llam_task_state_id_t to,
                              llam_wait_reason_t reason) {
    if (LLAM_LIKELY(shard == NULL || shard->runtime == NULL || shard->runtime->trace_events_enabled == 0U)) {
        return;
    }

    const uint64_t sequence = atomic_fetch_add_explicit(&shard->trace_head, 1U, memory_order_relaxed) + 1U;
    llam_trace_event_t *event = trace_slot(shard, sequence);
    uint_fast64_t previous = atomic_load_explicit(&event->sequence, memory_order_relaxed);
    // A delayed writer may race with a later lap. A contended slot becomes a
    // gap. Never wait here or replace a record from a newer sequence.
    if (sequence >= LLAM_TRACE_BUSY || previous >= sequence ||
        !atomic_compare_exchange_strong_explicit(&event->sequence, &previous,
                                                 sequence | LLAM_TRACE_BUSY,
                                                 memory_order_acquire, memory_order_relaxed)) {
        return;
    }
    atomic_store_explicit(&event->ts_ns, llam_now_ns(), memory_order_relaxed);
    atomic_store_explicit(&event->task_id, task != NULL ? task->id : 0U, memory_order_relaxed);
    atomic_store_explicit(&event->parent_id,
                          parent != NULL && parent->owner_runtime == shard->runtime ? parent->id : 0U,
                          memory_order_relaxed);
    atomic_store_explicit(&event->from_state, (unsigned)from, memory_order_relaxed);
    atomic_store_explicit(&event->to_state, (unsigned)to, memory_order_relaxed);
    atomic_store_explicit(&event->reason, (unsigned)reason, memory_order_relaxed);
    atomic_store_explicit(&event->kind, (unsigned)kind, memory_order_relaxed);
    atomic_store_explicit(&event->sequence, sequence, memory_order_release);
}

void llam_trace_shard(llam_shard_t *shard, llam_task_t *task, llam_trace_kind_t kind,
                      llam_task_state_id_t from, llam_task_state_id_t to, llam_wait_reason_t reason) {
    record_transition(shard, task, NULL, kind, from, to, reason);
}

void llam_trace_spawn(llam_shard_t *shard, llam_task_t *task, llam_task_t *parent) {
    record_transition(shard, task, parent, LLAM_TRACE_STATE,
                      LLAM_TASK_STATE_NEW, LLAM_TASK_STATE_RUNNABLE, LLAM_WAIT_NONE);
}

bool llam_trace_snapshot(llam_shard_t *shard, uint64_t sequence, llam_trace_snapshot_t *out) {
    if (sequence == 0U || sequence >= LLAM_TRACE_BUSY) {
        return false;
    }
    llam_trace_event_t *event = trace_slot(shard, sequence);
    uint_fast64_t expected = sequence;
    if (!atomic_compare_exchange_strong_explicit(&event->sequence, &expected,
                                                 sequence | LLAM_TRACE_BUSY,
                                                 memory_order_acquire, memory_order_relaxed)) {
        return false;
    }
    *out = (llam_trace_snapshot_t){
        .ts_ns = atomic_load_explicit(&event->ts_ns, memory_order_relaxed),
        .task_id = atomic_load_explicit(&event->task_id, memory_order_relaxed),
        .parent_id = atomic_load_explicit(&event->parent_id, memory_order_relaxed),
        .kind = atomic_load_explicit(&event->kind, memory_order_relaxed),
        .from_state = atomic_load_explicit(&event->from_state, memory_order_relaxed),
        .to_state = atomic_load_explicit(&event->to_state, memory_order_relaxed),
        .reason = atomic_load_explicit(&event->reason, memory_order_relaxed),
    };
    atomic_store_explicit(&event->sequence, sequence, memory_order_release);
    return true;
}

static int write_shard_trace(llam_shard_t *shard, int fd) {
    const uint64_t head = atomic_load_explicit(&shard->trace_head, memory_order_acquire);
    const uint64_t retained = head > LLAM_TRACE_RING_CAP ? LLAM_TRACE_RING_CAP : head;
    uint64_t dropped = head - retained;
    for (uint64_t index = 0; index < retained; ++index) {
        const uint64_t sequence = head - retained + index + 1U;
        llam_trace_snapshot_t snapshot;
        if (!llam_trace_snapshot(shard, sequence, &snapshot)) {
            ++dropped;
            continue;
        }
        if (dprintf(fd, "{\"type\":\"event\",\"shard\":%u,\"seq\":%llu,"
                        "\"time_ns\":%llu,\"task\":%llu,\"parent\":%llu,\"kind\":\"%s\","
                        "\"from\":\"%s\",\"to\":\"%s\",\"reason\":\"%s\"}\n",
                    shard->id, (unsigned long long)sequence,
                    (unsigned long long)snapshot.ts_ns, (unsigned long long)snapshot.task_id,
                    (unsigned long long)snapshot.parent_id,
                    llam_trace_kind_name((llam_trace_kind_t)snapshot.kind),
                    llam_state_name_from_id((llam_task_state_id_t)snapshot.from_state),
                    llam_state_name_from_id((llam_task_state_id_t)snapshot.to_state),
                    llam_wait_reason_name((llam_wait_reason_t)snapshot.reason)) < 0) {
            return -1;
        }
    }
    return dprintf(fd, "{\"type\":\"shard\",\"shard\":%u,\"head\":%llu,\"dropped\":%llu}\n",
                   shard->id, (unsigned long long)head, (unsigned long long)dropped) < 0 ? -1 : 0;
}

static int write_runtime_trace(llam_runtime_t *runtime, int fd) {
    if (runtime->trace_events_enabled == 0U) {
        errno = ENOTSUP;
        return -1;
    }
    if (dprintf(fd, "{\"type\":\"trace\",\"schema\":2,\"runtime\":%llu,\"shards\":%u}\n",
                (unsigned long long)runtime->runtime_id, runtime->active_shards) < 0) {
        return -1;
    }
    for (unsigned i = 0; i < runtime->active_shards; ++i) {
        if (write_shard_trace(&runtime->shards[i], fd) != 0) {
            return -1;
        }
    }
    return 0;
}

int llam_runtime_write_trace_json_handle(llam_runtime_t *runtime, int fd) {
    LLAM_NATIVE_API_GUARD(-1);
    llam_runtime_t *pinned = NULL;
    if (runtime == NULL || fd < 0) {
        errno = EINVAL;
        return -1;
    }
    if (llam_runtime_begin_public_op(runtime, &pinned) != 0) {
        return -1;
    }
    int result = write_runtime_trace(pinned, fd);
    int saved_errno = errno;
    llam_runtime_end_public_op(pinned);
    errno = saved_errno;
    return result;
}
