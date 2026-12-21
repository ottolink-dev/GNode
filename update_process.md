# Graph Update Process

GNode supports three update execution modes depending on whether evaluation is synchronous, deferred/debounced on a background thread, or parallelized across independent DAG branches.

---

## 1. Sequential Update (`Graph::update`)

In sequential mode, `Graph::update()` executes synchronously on the calling thread:

1. **Validation & Ordering**: Validates requested node IDs and computes a topological order (`topological_sort` for full updates, or `get_nodes_to_update` for selective updates). Cycle checking is informational in sequential mode (`has_cycle()`); cyclic nodes are omitted by Kahn's algorithm without throwing.
2. **Sequential Evaluation**: Iterates through the sorted nodes one by one, checking any active parent cancellation predicate (from `ExecuteOptions::is_cancelled`) and `cancel_update_callback(nid)` before each `node->update()`.
3. **Completion**: Calls `post_update()` once all scheduled nodes complete (when a non-empty selective plan ran, or after a full update).

![Sequential Update](diagrams/sequential_update.svg)

*(Source: [sequential_update.mmd](diagrams/sequential_update.mmd))*

---

## 2. Deferred Update with `GraphWorker`

`GraphWorker` (`GNode/include/gnode/graph_worker.hpp`, `GNode/src/graph_worker.cpp`) orchestrates non-blocking, debounced background updates:

1. **Request & Coalescing**: `GraphWorker::request(graph, node_ids)` validates that `graph` is managed by `std::shared_ptr`, acquires `callback_state->mutex`, coalesces dirty node IDs into the pending `Job` for that graph, and sets `cancelled = true` if that graph is currently mid-pass.
2. **Pre-Compute Snapshot**: On the caller thread, `start_next()` plans nodes with cycle checking (`plan_update_nodes(..., throw_on_cycle=true)`) and calls `on_pre_async_compute()` on all planned nodes (rolling back snapshots if any hook throws) before spawning the coordinator `std::thread`.
3. **Background Execution & Resumption**: The coordinator thread runs `graph->execute_parallel(planned, options)` using a persistent `ThreadPool` owned by `GraphWorker` and explicit `ExecuteOptions` (it does not mutate `graph->cancel_update_callback`). When it finishes (or is cancelled), it posts `end_pass()` back to the caller thread via `post_to_caller`:
   - **Error**: Drops only the failing graph's queued jobs and invokes `failed(error)`.
   - **Preempted / Cancelled**: Calls `on_async_compute_cancelled()` on unstarted nodes and re-queues them with any newly requested nodes at the back of the queue for fair multi-graph scheduling.
   - **Completed**: Fires `graph->update_finished()`.
4. **Synchronous Flush**: `GraphWorker::finish()` stops background work and drains remaining queued jobs synchronously using an RAII-guarded `finish_depth` counter under `flush_mutex`, cleaning up snapshots and dropping remaining jobs for a failing graph if an exception occurs.

> **Note:** `GraphWorker` already executes updates via `Graph::execute_parallel` (parallel DAG branch execution), so it provides both fire-and-forget scheduling (`GraphWorker::request()`) and parallel execution out of the box. Do not mix `Graph::update_async()` with `GraphWorker` on the same `Graph`—`update_async()` is a standalone `std::future<void>` wrapper around `execute_parallel` (whose destructor blocks) and bypasses `GraphWorker`'s synchronization and cancellation. Use `set_enabled()`, `set_post_to_caller()`, and `set_thread_setup()` when modifying static hooks concurrently.

![Deferred Update with GraphWorker](diagrams/deferred_update_graph_worker.svg)

*(Source: [deferred_update_graph_worker.mmd](diagrams/deferred_update_graph_worker.mmd))*

---

## 3. Async Update with Parallel Graph Branch Execution (`Graph::execute_parallel`)

`Graph::execute_parallel(dirty_node_ids, options)` (`GNode/src/graph.cpp`) parallelizes independent DAG branches using either a caller-supplied persistent `ThreadPool` or a temporary `ThreadPool` (`GNode/include/gnode/thread_pool.hpp`):

1. **Deduplication, Cycle Check & Dense In-Degree Graph**: Deduplicates `dirty_node_ids`, maps nodes to dense indices `0..N-1`, builds adjacency and initial in-degrees in a single pass over `links`, and verifies acyclicity via Kahn's algorithm (throwing `std::runtime_error` on cycles).
2. **Root Scheduling**: All nodes with `in_degree == 0` are enqueued immediately via `ThreadPool::try_enqueue_detached()` while tracking `active_tasks`.
3. **Dynamic Fan-Out / Fan-In**: When a node finishes `node->update()`, it atomically decrements `in_degree[dw_idx]` for each downstream dirty node. Whichever upstream branch decrements `in_degree` from `1` to `0` enqueues `dw_idx`.
4. **Cancellation & Error Handling**:
   - Before executing or enqueuing, `cancelled.load()`, `options.is_cancelled` (also propagated into nested `SubGraphNode` sequential updates via a thread-local scoped predicate), and `options.cancel_callback` / `cancel_update_callback` are checked.
   - If any node or scheduler step throws, the first exception is captured, `cancelled` is set to `true`, execution waits until `active_tasks == 0`, any temporary pool is joined, and the exception is rethrown.

> **Note:** During parallel updates, `graph_progress_event` callbacks execute on worker threads while the event mutex is held. Subscribers must be thread-safe and non-blocking.

![Async Parallel Update](diagrams/async_parallel_update.svg)

*(Source: [async_parallel_update.mmd](diagrams/async_parallel_update.mmd))*
