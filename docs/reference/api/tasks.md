# Tasks

Spawn, join, and detach tasks, and manage their groups and task-local values. A
task handle is consumed by one successful join or one detach.

## Tasks

| API | Purpose |
| --- | --- |
| `llam_spawn_opts_init` | Fill spawn options with ABI-safe defaults. |
| `llam_runtime_spawn_ex` | Spawn into an explicit runtime handle. |
| `llam_spawn_ex` | Spawn into the selected current/default runtime with explicit option size. |
| `llam_spawn` | Convenience spawn wrapper. |
| `llam_join` | Wait indefinitely and consume a task handle on success. |
| `llam_join_until` | Wait until an absolute deadline. A timeout leaves the handle joinable. |
| `llam_detach` | Consume a task handle without joining. |
| `llam_yield` | Cooperatively yield the current managed task. |
| `llam_task_safepoint` | Mark progress in CPU-bound loops. |
| `LLAM_PREEMPT_POLL` | Public hot-loop safepoint macro. |
| `LLAM_PREEMPT_POLL_EVERY` | Safepoint macro for counted loops. Arguments are evaluated once. |
| `llam_task_set_class` | Change the current task scheduler class. |

In automatic mode, a task that polls beyond its time budget gives the scheduler
a turn for runnable peers, returning foreign calls, and timers that have
reached their deadline.

A managed worker releases its processor after an empty scheduling round.
Repeated empty rounds use a bounded polling delay of up to 400 µs. Pending
timers, foreign returns, native restores, and shutdown use the short retry.

## Task results

| API | Purpose |
| --- | --- |
| `llam_task_set_result` | Publish an application value and error at completion. |
| `llam_join_result` | Wait, copy the result, and consume a normal handle. An unsuccessful join leaves output untouched. |
| `llam_join_result_until` | Same, until an absolute deadline. A timeout leaves the handle joinable. |
| `llam_task_get_result` | Peek after completion, including at a borrowed group child. |

## Task groups

| API | Purpose |
| --- | --- |
| `llam_task_group_create` | Legacy group: explicit child tokens override group cancellation. |
| `llam_task_group_create_ex` / `llam_runtime_task_group_create_ex` | Opt in to `LLAM_TASK_GROUP_F_LINK_CANCEL`: group OR explicit token. |
| `llam_task_group_spawn_ex` | Spawn a grouped child with explicit option size. |
| `llam_task_group_spawn_result_ex` | Return the spawn error number directly and provide the borrowed child handle through an output pointer. |
| `llam_task_group_spawn` | Convenience grouped spawn wrapper. |
| `llam_task_group_cancel` | Cancel the group source; external tokens themselves are never cancelled. |
| `llam_task_group_join` | Join all grouped children. |
| `llam_task_group_join_until` | Join grouped children until an absolute deadline. |
| `llam_task_group_drain` | Seal admission and wait for actual child/native retirement while deferring caller cancellation and deadlines, including during runtime stop. |
| `llam_task_group_destroy` | Destroy a group after child work is drained or cancelled. |

## Task-local storage

| API | Purpose |
| --- | --- |
| `llam_task_local_key_create` | Allocate a task-local storage key. |
| `llam_task_local_key_delete` | Delete a task-local storage key. |
| `llam_task_local_get` | Read the current task's value for a key. |
| `llam_task_local_set` | Set or clear the current task's value for a key. |
| `llam_task_local_set_owned` | Install a value at an empty key, with a nonblocking cleanup that runs at task exit. |
| `llam_task_local_take_result` | Remove a value and transfer its ownership without running cleanup. |
| `LLAM_TASK_LOCAL_INVALID_KEY` | Invalid key sentinel. |

## Development: borrowed group drain

ABI 2.6 adds `llam_task_group_drain` for structured scopes whose children borrow
parent storage. It seals admission (`EPIPE` on subsequent spawns), includes spawn
reservations already accepted, parks managed callers and consumes all child
handles only after actual execution retirement. Caller cancellation and request
deadlines are deferred and restored; existing children continue cleanup during
runtime stop. Ordinary group join retains its interruptible, reusable contract.

There is deliberately no timed borrowed drain. Only a zero return authorizes
releasing borrowed captures/stacks. A fatal runtime error does not establish
quiescence: retain storage or terminate rather than unwinding it as though cleanup
succeeded. Invalid/stale handles, wrong owners, a child draining its own group,
and missing host runners are diagnosed. A host drain does not drive the scheduler.
The owned [scope deadline API](scopes.md) is suitable when ownership can remain
outstanding after timeout; it does not establish a borrowed lexical lifetime.
