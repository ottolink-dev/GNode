/* Copyright (c) 2026 Otto Link. Distributed under the terms of the GNU General
 * Public License. The full license is in the file LICENSE, distributed with
 * this software. */

#include "gnode/graph_worker.hpp"
#include "gnode/graph.hpp"
#include "gnode/logger.hpp"
#include "gnode/node.hpp"

#include <algorithm>

namespace gnode
{

namespace
{
thread_local bool is_worker_thread = false;

void invoke_thread_setup(const std::function<void()> &setup_cb)
{
  if (!is_worker_thread)
  {
    is_worker_thread = true;
    if (setup_cb) setup_cb();
  }
}

void cancel_snapshots(Graph                          &graph,
                      const std::vector<std::string> &node_ids,
                      const std::set<std::string>    *p_started = nullptr)
{
  for (const auto &node_id : node_ids)
  {
    if (p_started && p_started->contains(node_id)) continue;

    if (auto *p_node = graph.get_node(node_id))
      p_node->on_async_compute_cancelled();
  }
}

void prepare_snapshots(Graph &graph, const std::vector<std::string> &planned)
{
  std::vector<std::string> prepared;
  prepared.reserve(planned.size());

  try
  {
    for (const auto &node_id : planned)
    {
      if (auto *p_node = graph.get_node(node_id))
      {
        p_node->on_pre_async_compute();
        prepared.push_back(node_id);
      }
    }
  }
  catch (...)
  {
    cancel_snapshots(graph, prepared);
    throw;
  }
}
} // namespace

GraphWorker::GraphWorker() = default;

GraphWorker::~GraphWorker()
{
  std::lock_guard<std::recursive_mutex> lock(this->callback_state->mutex);
  this->callback_state->alive = false;
  this->cancelled = true;

  if (this->thread.joinable()) this->thread.join();
  if (this->graph) this->graph->cancel_update_callback = nullptr;
}

void GraphWorker::set_enabled(std::function<bool()> callback)
{
  std::lock_guard<std::mutex> lock(hooks_mutex);
  enabled = std::move(callback);
}

void GraphWorker::set_post_to_caller(
    std::function<void(std::function<void()>)> callback)
{
  std::lock_guard<std::mutex> lock(hooks_mutex);
  post_to_caller = std::move(callback);
}

void GraphWorker::set_thread_setup(std::function<void()> callback)
{
  std::lock_guard<std::mutex> lock(hooks_mutex);
  thread_setup = std::move(callback);
}

bool GraphWorker::check_cancel(int pass, const std::string &node_id)
{
  std::function<void()> setup_cb;
  {
    std::lock_guard<std::mutex> lock(hooks_mutex);
    setup_cb = thread_setup;
  }

  invoke_thread_setup(setup_cb);

  if (pass != this->pass.load() || this->cancelled.load()) return true;

  {
    std::lock_guard<std::mutex> lock(this->started_mutex);
    this->started.insert(node_id);
  }

  return false;
}

void GraphWorker::cancel(const Graph *p_graph)
{
  std::lock_guard<std::recursive_mutex> lock(this->callback_state->mutex);

  Logger::log()->trace("GraphWorker::cancel: graph {}",
                       p_graph ? p_graph->get_id() : "all");

  this->stop();
  std::erase_if(this->jobs,
                [p_graph](const Job &job)
                { return !p_graph || job.graph.lock().get() == p_graph; });

  if (this->jobs.empty() && std::exchange(this->held, false) &&
      this->held_changed)
    this->held_changed(false);
}

void GraphWorker::end_pass()
{
  std::lock_guard<std::recursive_mutex> lock(this->callback_state->mutex);

  if (!this->thread.joinable()) return;

  this->thread.join();
  ++this->pass;

  auto graph = std::exchange(this->graph, nullptr);
  graph->cancel_update_callback = nullptr;

  std::set<std::string> left;

  for (const auto &node_id : this->planned)
  {
    if (!this->started.contains(node_id))
    {
      left.insert(node_id);
      if (auto *p_node = graph->get_node(node_id))
        p_node->on_async_compute_cancelled();
    }
  }

  Logger::log()->trace("GraphWorker::end_pass: pass {} finished ({} computed, "
                       "{} left, has_error={})",
                       this->pass - 1,
                       this->started.size(),
                       left.size(),
                       this->error != nullptr);

  auto job = this->find_job(*graph);

  if (this->error)
  {
    // only drop queued jobs for the failing graph; keep other graphs' jobs
    std::erase_if(this->jobs,
                  [&graph](const Job &j)
                  { return j.graph.lock().get() == graph.get(); });

    if (this->failed) this->failed(std::exchange(this->error, nullptr));
  }
  else if (!left.empty() || job != this->jobs.end())
  {
    Job resumed = job != this->jobs.end() ? std::move(*job)
                                          : Job{.graph = graph};

    if (job != this->jobs.end()) this->jobs.erase(job);

    if (!resumed.all) resumed.node_ids.insert(left.begin(), left.end());

    for (auto it = this->jobs.begin(); it != this->jobs.end();)
    {
      if (it->graph.lock() == graph)
      {
        if (it->all)
        {
          resumed.all = true;
          resumed.node_ids.clear();
        }
        else if (!resumed.all)
        {
          resumed.node_ids.insert(it->node_ids.begin(), it->node_ids.end());
        }

        it = this->jobs.erase(it);
      }
      else
      {
        ++it;
      }
    }

    this->jobs.push_front(std::move(resumed));
  }
  else if (graph->update_finished)
  {
    Logger::log()->trace(
        "GraphWorker::end_pass: update completely finished for graph '{}'",
        graph->get_id());
    graph->update_finished();
  }

  if (this->held && !this->jobs.empty() && this->held_changed)
    this->held_changed(true);

  this->cancelled = false;
}

void GraphWorker::finish()
{
  std::lock_guard<std::recursive_mutex> lock(this->callback_state->mutex);

  Logger::log()->trace("GraphWorker::finish: flushing {} queued jobs",
                       this->jobs.size());

  this->stop();

  struct FinishGuard
  {
    std::mutex &mutex;
    int        &depth;

    FinishGuard(std::mutex &mutex, int &depth) : mutex(mutex), depth(depth)
    {
      std::lock_guard<std::mutex> lock(this->mutex);
      ++this->depth;
    }

    ~FinishGuard()
    {
      std::lock_guard<std::mutex> lock(this->mutex);
      --this->depth;
    }
  };

  FinishGuard finish_guard(this->flush_mutex, this->finish_depth);

  while (true)
  {
    if (this->jobs.empty())
    {
      std::vector<std::function<void()>> callbacks;
      {
        std::lock_guard<std::mutex> flush_lock(this->flush_mutex);
        callbacks = std::move(this->flush_callbacks);
        this->flush_callbacks.clear();
      }

      if (callbacks.empty()) break;

      for (auto &callback : callbacks)
        callback();

      continue;
    }

    Job job = std::move(this->jobs.front());
    this->jobs.pop_front();

    auto graph = job.graph.lock();
    if (!graph) continue;

    std::vector<std::string> ids;
    if (job.all)
    {
      for (const auto &[node_id, _] : graph->get_nodes())
        ids.push_back(node_id);
    }
    else
    {
      for (const auto &node_id : job.node_ids)
        if (graph->get_node(node_id)) ids.push_back(node_id);
    }

    auto planned = job.all ? graph->topological_sort(ids)
                           : graph->get_nodes_to_update(ids);

    if (planned.empty())
    {
      if (graph->update_finished) graph->update_finished();
      continue;
    }

    prepare_snapshots(*graph, planned);

    {
      std::lock_guard<std::mutex> started_lock(this->started_mutex);
      this->started.clear();
    }

    std::function<void()> setup_cb;
    {
      std::lock_guard<std::mutex> hook_lock(hooks_mutex);
      setup_cb = thread_setup;
    }

    // Track started nodes and ensure thread setup runs on worker threads
    // during finish().
    graph->cancel_update_callback = [this, setup_cb](const std::string &node_id)
    {
      invoke_thread_setup(setup_cb);

      std::lock_guard<std::mutex> started_lock(this->started_mutex);
      this->started.insert(node_id);
      return false;
    };

    try
    {
      graph->execute_parallel(planned);
    }
    catch (...)
    {
      graph->cancel_update_callback = nullptr;

      {
        std::lock_guard<std::mutex> started_lock(this->started_mutex);
        cancel_snapshots(*graph, planned, &this->started);
      }

      // Drop remaining queued jobs for the failing graph, matching end_pass().
      std::erase_if(this->jobs,
                    [&graph](const Job &j)
                    { return j.graph.lock().get() == graph.get(); });

      if (this->failed)
      {
        this->failed(std::current_exception());
        continue;
      }

      if (this->jobs.empty() && std::exchange(this->held, false) &&
          this->held_changed)
        this->held_changed(false);

      throw;
    }

    graph->cancel_update_callback = nullptr;

    if (graph->update_finished) graph->update_finished();

    // Drain any callbacks posted during parallel execution (e.g. broadcast
    // updates)
    std::vector<std::function<void()>> callbacks;
    {
      std::lock_guard<std::mutex> flush_lock(this->flush_mutex);
      callbacks = std::move(this->flush_callbacks);
      this->flush_callbacks.clear();
    }

    for (auto &callback : callbacks)
      callback();
  }

  if (std::exchange(this->held, false) && this->held_changed)
    this->held_changed(false);
}

bool GraphWorker::hold()
{
  std::lock_guard<std::recursive_mutex> lock(this->callback_state->mutex);

  const bool busy = this->thread.joinable() || !this->jobs.empty();

  Logger::log()->trace("GraphWorker::hold: busy={}", busy);

  if (!busy) return false;

  this->held = true;

  if (this->thread.joinable())
    this->cancelled = true;
  else if (this->held_changed)
    this->held_changed(true);

  return true;
}

bool GraphWorker::in_worker_thread() { return is_worker_thread; }

std::deque<GraphWorker::Job>::iterator GraphWorker::find_job(const Graph &graph)
{
  return std::ranges::find_if(this->jobs,
                              [&graph](const Job &job)
                              { return job.graph.lock().get() == &graph; });
}

void GraphWorker::post(std::function<void()> fct)
{
  auto guarded = [state = this->callback_state, fct = std::move(fct)]()
  {
    std::lock_guard<std::recursive_mutex> lock(state->mutex);
    if (state->alive) fct();
  };

  {
    std::lock_guard<std::mutex> lock(this->flush_mutex);

    if (this->finish_depth > 0)
    {
      this->flush_callbacks.push_back(std::move(guarded));
      return;
    }
  }

  std::function<void(std::function<void()>)> poster;
  {
    std::lock_guard<std::mutex> lock(hooks_mutex);
    poster = post_to_caller;
  }

  if (poster)
    poster(std::move(guarded));
  else
    // Completion may be posted by the update thread itself, so it cannot
    // execute inline: end_pass() joins that thread.
    std::thread(std::move(guarded)).detach();
}

bool GraphWorker::request(Graph                          &graph,
                          const std::vector<std::string> *p_node_ids)
{
  std::lock_guard<std::recursive_mutex> lock(this->callback_state->mutex);

  std::function<bool()> enabled_cb;
  {
    std::lock_guard<std::mutex> hook_lock(hooks_mutex);
    enabled_cb = enabled;
  }

  if (!enabled_cb || !enabled_cb())
  {
    this->finish();
    return false;
  }

  auto job = this->find_job(graph);

  if (job == this->jobs.end())
    job = this->jobs.insert(job, Job{.graph = graph.weak_from_this()});

  if (!p_node_ids)
  {
    job->all = true;
    job->node_ids.clear();
  }
  else if (!job->all)
  {
    job->node_ids.insert(p_node_ids->begin(), p_node_ids->end());
  }

  Logger::log()->trace("GraphWorker::request: graph '{}' (all={}, {} nodes)",
                       graph.get_id(),
                       !p_node_ids,
                       p_node_ids ? p_node_ids->size() : 0);

  if (this->graph.get() == &graph) this->cancelled = true;

  if (std::exchange(this->held, false) && this->held_changed)
    this->held_changed(false);

  this->schedule_start_next();
  return true;
}

void GraphWorker::schedule_start_next()
{
  std::lock_guard<std::recursive_mutex> lock(this->callback_state->mutex);

  if (this->start_next_pending) return;

  this->start_next_pending = true;

  this->post([this]() { this->start_next(); });
}

void GraphWorker::start_next()
{
  std::lock_guard<std::recursive_mutex> lock(this->callback_state->mutex);

  this->start_next_pending = false;

  if (this->held) return;

  while (!this->thread.joinable() && !this->jobs.empty())
  {
    Job job = std::move(this->jobs.front());
    this->jobs.pop_front();

    auto graph = job.graph.lock();
    if (!graph) continue;

    std::vector<std::string> ids;
    for (const auto &[node_id, _] : graph->get_nodes())
      if (job.all || job.node_ids.contains(node_id)) ids.push_back(node_id);

    if (ids.empty())
    {
      if (graph->update_finished) graph->update_finished();
      continue;
    }

    auto planned = job.all ? graph->topological_sort(ids)
                           : graph->get_nodes_to_update(ids);

    if (planned.empty())
    {
      if (graph->update_finished) graph->update_finished();
      continue;
    }

    this->graph = graph;
    this->planned = std::move(planned);
    {
      std::lock_guard<std::mutex> started_lock(this->started_mutex);
      this->started.clear();
    }
    this->error = nullptr;
    const int pass = ++this->pass;

    // Snapshot planned nodes upfront on caller thread using virtual lifecycle
    // hook
    try
    {
      prepare_snapshots(*graph, this->planned);
    }
    catch (...)
    {
      this->graph = nullptr;
      this->planned.clear();
      throw;
    }

    Logger::log()->trace("GraphWorker::start_next: starting pass {} for graph "
                         "'{}' with {} planned nodes",
                         pass,
                         graph->get_id(),
                         this->planned.size());

    graph->cancel_update_callback = [this, pass](const std::string &node_id)
    { return this->check_cancel(pass, node_id); };

    this->thread = std::thread(
        [this, graph, dirty_ids = this->planned, pass]()
        {
          try
          {
            graph->execute_parallel(dirty_ids);
          }
          catch (...)
          {
            this->error = std::current_exception();
          }

          this->post(
              [this, pass]()
              {
                if (pass != this->pass) return;
                this->end_pass();
                this->start_next();
              });
        });
  }
}

void GraphWorker::stop()
{
  std::lock_guard<std::recursive_mutex> lock(this->callback_state->mutex);

  if (!this->thread.joinable()) return;

  Logger::log()->trace("GraphWorker::stop: stopping update thread");

  this->cancelled = true;
  this->end_pass();

  this->schedule_start_next();
}

} // namespace gnode
