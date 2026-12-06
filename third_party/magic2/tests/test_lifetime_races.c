/* Copyright 2026 Feralthedogg. SPDX-License-Identifier: MIT. */
/* Deterministic graph and CPU executor admission/destroy races. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#define MAGIC2_TESTING
#define MAGIC2_IMPLEMENTATION
#include "../magic2.h"

#include <assert.h>
#include <stdio.h>

#if defined(_WIN32)
typedef HANDLE race_thread;
typedef volatile LONG race_atomic;
static uint32_t race_load(race_atomic *value) {
    return (uint32_t)InterlockedCompareExchange(value, 0, 0);
}
static void race_store(race_atomic *value, uint32_t next) {
    (void)InterlockedExchange(value, (LONG)next);
}
#elif defined(__cplusplus)
#include <atomic>
#include <pthread.h>
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>
typedef pthread_t race_thread;
typedef std::atomic<uint32_t> race_atomic;
static uint32_t race_load(race_atomic *value) {
    return value->load(std::memory_order_acquire);
}
static void race_store(race_atomic *value, uint32_t next) {
    value->store(next, std::memory_order_release);
}
#else
#include <stdatomic.h>
#include <pthread.h>
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>
typedef pthread_t race_thread;
typedef _Atomic uint32_t race_atomic;
static uint32_t race_load(race_atomic *value) {
    return atomic_load_explicit(value, memory_order_acquire);
}
static void race_store(race_atomic *value, uint32_t next) {
    atomic_store_explicit(value, next, memory_order_release);
}
#endif

#if defined(__cplusplus)
#define RACE_STATE_INIT {}
#else
#define RACE_STATE_INIT {0}
#endif

typedef struct race_state {
    race_atomic entered;
    race_atomic proceed;
    uint32_t stage;
    magic2_graph *graph;
    magic2_cpu_executor *executor;
    int result;
} race_state;

static void race_yield(void) {
#if defined(_WIN32)
    Sleep(0u);
#else
    (void)sched_yield();
#endif
}

static void race_pause(uint32_t stage, void *opaque) {
    race_state *state = (race_state *)opaque;
    if (stage != state->stage) return;
    race_store(&state->entered, 1u);
    while (race_load(&state->proceed) == 0u)
        race_yield();
}

static void race_work(race_state *state) {
    if (state->stage == MAGIC2_INTERNAL_LIFETIME_TEST_GRAPH) {
        magic2_graph_info info = MAGIC2_GRAPH_INFO_INIT;
        magic2_dispatch_request request = MAGIC2_REQUEST_INIT;
        request.operation = MAGIC2_OP_GRAPH_QUERY;
        request.args.graph_graph_query.graph = state->graph;
        request.args.graph_graph_query.info = &info;
        state->result = magic2(&request);
    } else {
        magic2_cpu_ticket *ticket = NULL;
        state->result = magic2_cpu_plan_submit(
            NULL, state->executor, NULL, 0u, NULL, 0u, &ticket);
        assert(ticket == NULL);
    }
}

#if defined(_WIN32)
static DWORD WINAPI race_thread_main(LPVOID opaque) {
    race_work((race_state *)opaque);
    return 0u;
}
static void race_start(race_thread *thread, race_state *state) {
    *thread = CreateThread(NULL, 0u, race_thread_main, state, 0u, NULL);
    assert(*thread != NULL);
}
static void race_join(race_thread thread) {
    assert(WaitForSingleObject(thread, INFINITE) == WAIT_OBJECT_0);
    assert(CloseHandle(thread) != 0);
}
#else
static void *race_thread_main(void *opaque) {
    race_work((race_state *)opaque);
    return NULL;
}
static void race_start(race_thread *thread, race_state *state) {
    assert(pthread_create(thread, NULL, race_thread_main, state) == 0);
}
static void race_join(race_thread thread) {
    assert(pthread_join(thread, NULL) == 0);
}
#endif

static void race_wait_for_entry(race_state *state) {
    uint32_t attempts;
    for (attempts = 0u; attempts < UINT32_C(10000000); ++attempts) {
        if (race_load(&state->entered) != 0u) return;
        race_yield();
    }
    assert(!"admission hook did not run");
}

static int graph_destroy(magic2_graph **graph) {
    magic2_dispatch_request request = MAGIC2_REQUEST_INIT;
    request.operation = MAGIC2_OP_GRAPH_DESTROY;
    request.args.graph_graph_destroy.graph = graph;
    request.args.graph_graph_destroy.policy = MAGIC2_DESTROY_TRY;
    return magic2(&request);
}

static magic2_graph *graph_create(void) {
    magic2_graph_config config = MAGIC2_GRAPH_CONFIG_INIT;
    magic2_dispatch_request request = MAGIC2_REQUEST_INIT;
    magic2_graph *graph = NULL;
    config.maximum_nodes = 1u;
    config.maximum_values = 1u;
    config.maximum_ports = 1u;
    config.async_execution_capacity = 1u;
    request.operation = MAGIC2_OP_GRAPH_CREATE;
    request.args.graph_graph_create.config = &config;
    request.args.graph_graph_create.out_graph = &graph;
    assert(magic2(&request) == MAGIC2_OK);
    return graph;
}

static void test_graph_destroy_race(void) {
    race_state state = RACE_STATE_INIT;
    race_thread thread;
    magic2_graph *graph = graph_create();
    magic2_graph *owner = graph;
    magic2_graph_info info = MAGIC2_GRAPH_INFO_INIT;
    magic2_dispatch_request request = MAGIC2_REQUEST_INIT;
    state.stage = MAGIC2_INTERNAL_LIFETIME_TEST_GRAPH;
    state.graph = graph;
    magic2_internal_lifetime_test_user = &state;
    magic2_internal_lifetime_test_hook = race_pause;
    race_start(&thread, &state);
    race_wait_for_entry(&state);
    assert(graph_destroy(&owner) == MAGIC2_EBUSY);
    assert(owner == graph);
    race_store(&state.proceed, 1u);
    race_join(thread);
    assert(state.result == MAGIC2_OK);
    magic2_internal_lifetime_test_hook = NULL;
    magic2_internal_lifetime_test_user = NULL;
    assert(graph_destroy(&owner) == MAGIC2_OK);
    assert(owner == NULL);
    request.operation = MAGIC2_OP_GRAPH_QUERY;
    request.args.graph_graph_query.graph = graph;
    request.args.graph_graph_query.info = &info;
    assert(magic2(&request) == MAGIC2_ESTATE);
    assert(graph_destroy(&graph) == MAGIC2_ESTATE);
}

static void test_graph_fork_detach(void) {
#if !defined(_WIN32)
    magic2_graph *graph = graph_create();
    pid_t child;
    int status = 0;
    magic2_internal_lock32(&magic2_internal_lifetime_lock);
    child = fork();
    if (child != 0)
        magic2_internal_unlock32(&magic2_internal_lifetime_lock);
    assert(child >= 0);
    if (child == 0) {
        magic2_graph *inherited = graph;
        if (graph_destroy(&inherited) != MAGIC2_OK || inherited != NULL)
            _exit(1);
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(graph_destroy(&graph) == MAGIC2_OK);
#endif
}

static void test_executor_destroy_race(void) {
    magic2_cpu_executor_config config = MAGIC2_CPU_EXECUTOR_CONFIG_INIT;
    magic2_cpu_executor_info info = MAGIC2_CPU_EXECUTOR_INFO_INIT;
    magic2_cpu_executor *executor = NULL;
    magic2_cpu_executor *owner;
    race_state state = RACE_STATE_INIT;
    race_thread thread;
    config.max_workers = 1u;
    assert(magic2_cpu_executor_create(&config, &executor) == MAGIC2_OK);
    owner = executor;
    state.stage = MAGIC2_INTERNAL_LIFETIME_TEST_CPU_SUBMIT;
    state.executor = executor;
    magic2_internal_lifetime_test_user = &state;
    magic2_internal_lifetime_test_hook = race_pause;
    race_start(&thread, &state);
    race_wait_for_entry(&state);
    assert(magic2_cpu_executor_destroy(&owner) == MAGIC2_EBUSY);
    assert(owner == executor);
    race_store(&state.proceed, 1u);
    race_join(thread);
    assert(state.result == MAGIC2_ESTATE);
    magic2_internal_lifetime_test_hook = NULL;
    magic2_internal_lifetime_test_user = NULL;
    assert(magic2_cpu_executor_get_info(executor, &info) == MAGIC2_OK);
    assert(magic2_cpu_executor_destroy(&owner) == MAGIC2_OK);
    assert(owner == NULL);
    assert(magic2_cpu_executor_get_info(executor, &info) == MAGIC2_ESTATE);
    assert(magic2_cpu_executor_destroy(&executor) == MAGIC2_ESTATE);
}

int main(void) {
    test_graph_destroy_race();
    test_graph_fork_detach();
    test_executor_destroy_race();
    puts("magic2 lifetime race checks passed");
    return 0;
}
