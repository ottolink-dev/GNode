#include <chrono>
#include <future>
#include <gtest/gtest.h>
#include <mutex>
#include <set>
#include <thread>

#include "gnode/logger.hpp"
#include "gnode/thread_pool.hpp"
#include "nodes.hpp"

// A node that sleeps to simulate work and records thread IDs
class SleepAdd : public gnode::Node
{
public:
  int             delay_ms = 0;
  std::thread::id last_thread_id;

  SleepAdd(int delay_ms = 10) : gnode::Node("SleepAdd"), delay_ms(delay_ms)
  {
    add_port<float>(gnode::PortType::IN, "a");
    add_port<float>(gnode::PortType::IN, "b");
    add_port<float>(gnode::PortType::OUT, "a + b");
  }

  void compute() override
  {
    last_thread_id = std::this_thread::get_id();

    if (delay_ms > 0)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }

    auto *a = get_value_ref<float>("a");
    auto *b = get_value_ref<float>("b");
    auto *out = get_value_ref<float>("a + b");

    if (a && b) *out = *a + *b;
  }
};

TEST(ParallelGraphUpdate, DiamondConvergenceAndSpeedup)
{
  // Graph structure:
  //         v1 (10)       v2 (20)       v3 (30)
  //            \         /     \         /
  //             b1 (add)         b2 (add)
  //                 \           /
  //                 converge (add)
  gnode::Graph g;

  auto v1 = g.add_node<Value>(10.f);
  auto v2 = g.add_node<Value>(20.f);
  auto v3 = g.add_node<Value>(30.f);

  auto b1 = g.add_node<SleepAdd>(40);
  auto b2 = g.add_node<SleepAdd>(40);

  auto conv = g.add_node<SleepAdd>(0);

  g.new_link(v1, "value", b1, "a");
  g.new_link(v2, "value", b1, "b");

  g.new_link(v2, "value", b2, "a");
  g.new_link(v3, "value", b2, "b");

  g.new_link(b1, "a + b", conv, "a");
  g.new_link(b2, "a + b", conv, "b");

  std::future<void> fut = g.update_async(4);
  fut.get();

  // b1 output = 10 + 20 = 30
  // b2 output = 20 + 30 = 50
  // conv output = 30 + 50 = 80
  auto *res_node = g.get_node_ref_by_id<SleepAdd>(conv);
  ASSERT_NE(res_node, nullptr);
  float *result = res_node->get_value_ref<float>("a + b");
  ASSERT_NE(result, nullptr);
  EXPECT_FLOAT_EQ(*result, 80.f);

  auto *node_b1 = g.get_node_ref_by_id<SleepAdd>(b1);
  auto *node_b2 = g.get_node_ref_by_id<SleepAdd>(b2);
  ASSERT_NE(node_b1, nullptr);
  ASSERT_NE(node_b2, nullptr);
  EXPECT_NE(node_b1->last_thread_id, std::thread::id{});
  EXPECT_NE(node_b2->last_thread_id, std::thread::id{});
}

TEST(ParallelGraphUpdate, AsyncFutureBasic)
{
  gnode::Graph g;

  auto v1 = g.add_node<Value>(5.f);
  auto v2 = g.add_node<Value>(7.f);
  auto add = g.add_node<Add>();

  g.new_link(v1, "value", add, "a");
  g.new_link(v2, "value", add, "b");

  std::future<void> fut = g.update_async();
  fut.get();

  auto *add_node = g.get_node_ref_by_id<Add>(add);
  ASSERT_NE(add_node, nullptr);
  float *res = add_node->get_value_ref<float>("a + b");
  ASSERT_NE(res, nullptr);
  EXPECT_FLOAT_EQ(*res, 12.f);
}

TEST(ParallelGraphUpdate, SelectiveNodesUpdate)
{
  gnode::Graph g;

  auto v1 = g.add_node<Value>(1.f);
  auto v2 = g.add_node<Value>(2.f);
  auto add1 = g.add_node<Add>();
  auto add2 = g.add_node<Add>();

  g.new_link(v1, "value", add1, "a");
  g.new_link(v2, "value", add1, "b");
  g.new_link(add1, "a + b", add2, "a");
  g.new_link(v2, "value", add2, "b");

  g.update();

  // Now change v1 and update asynchronously only from v1 downstream
  g.get_node_ref_by_id<Value>(v1)->set_value<float>("value", 10.f);

  std::future<void> fut = g.update_async(v1);
  fut.get();

  auto *node = g.get_node_ref_by_id<Add>(add2);
  ASSERT_NE(node, nullptr);
  float *res = node->get_value_ref<float>("a + b");
  ASSERT_NE(res, nullptr);
  // (10 + 2) + 2 = 14
  EXPECT_FLOAT_EQ(*res, 14.f);
}

TEST(ParallelGraphUpdate, Cancellation)
{
  gnode::Graph g;

  auto v1 = g.add_node<Value>(1.f);
  auto v2 = g.add_node<Value>(2.f);
  auto add1 = g.add_node<Add>();
  auto add2 = g.add_node<Add>();

  g.new_link(v1, "value", add1, "a");
  g.new_link(v2, "value", add1, "b");
  g.new_link(add1, "a + b", add2, "a");
  g.new_link(v2, "value", add2, "b");

  // Cancel whenever add1 is about to run
  g.cancel_update_callback = [&add1](const std::string &nid)
  { return nid == add1; };

  std::future<void> fut = g.update_async();
  fut.get();

  auto *node_add1 = g.get_node_ref_by_id<Add>(add1);
  auto *node_add2 = g.get_node_ref_by_id<Add>(add2);

  // add1 and add2 should not have completed
  float *res1 = node_add1->get_value_ref<float>("a + b");
  float *res2 = node_add2->get_value_ref<float>("a + b");

  EXPECT_FLOAT_EQ(*res1, 0.f);
  EXPECT_FLOAT_EQ(*res2, 0.f);
}

TEST(ParallelGraphUpdate, CancellationWithConcurrentDownstreamScheduling)
{
  // Graph structure:
  // Branch 1: v1 -> a1 -> a2
  // Branch 2: v2 -> cancel_node
  // Run on 2 threads. While Branch 2 cancels, Branch 1 finishes a1 and
  // schedules a2 concurrently.
  for (int iter = 0; iter < 20; ++iter)
  {
    gnode::Graph g;

    auto v1 = g.add_node<Value>(1.f);
    auto v2 = g.add_node<Value>(2.f);
    auto a1 = g.add_node<SleepAdd>(2);
    auto a2 = g.add_node<Add>();
    auto cancel_node = g.add_node<SleepAdd>(0);

    g.new_link(v1, "value", a1, "a");
    g.new_link(v1, "value", a1, "b");
    g.new_link(a1, "a + b", a2, "a");
    g.new_link(v1, "value", a2, "b");

    g.new_link(v2, "value", cancel_node, "a");
    g.new_link(v2, "value", cancel_node, "b");

    // Cancel when cancel_node is about to run
    g.cancel_update_callback = [&cancel_node](const std::string &nid)
    { return nid == cancel_node; };

    std::future<void> fut = g.update_async(2);
    fut.get();
  }
}

class ThrowingNode : public gnode::Node
{
public:
  ThrowingNode() : gnode::Node("ThrowingNode")
  {
    this->add_port<float>(gnode::PortType::OUT, "out");
  }

  void compute() override
  {
    throw std::runtime_error("Node computational failure");
  }
};

TEST(ParallelGraphUpdate, ExceptionPropagation)
{
  gnode::Graph g;

  auto v1 = g.add_node<Value>(1.f);
  auto th = g.add_node<ThrowingNode>();
  auto add = g.add_node<Add>();

  g.new_link(v1, "value", add, "a");
  g.new_link(th, "out", add, "b");

  std::future<void> fut = g.update_async();
  EXPECT_THROW(fut.get(), std::runtime_error);
}

class DelayedThrowingNode : public gnode::Node
{
public:
  int                                 delay_ms = 0;
  std::shared_ptr<std::promise<void>> compute_started;

  DelayedThrowingNode(
      int                                 delay_ms = 10,
      std::shared_ptr<std::promise<void>> compute_started = nullptr)
      : gnode::Node("DelayedThrowingNode"),
        delay_ms(delay_ms),
        compute_started(std::move(compute_started))
  {
    this->add_port<float>(gnode::PortType::OUT, "out");
  }

  void compute() override
  {
    if (this->compute_started)
    {
      this->compute_started->set_value();
    }

    if (this->delay_ms > 0)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(this->delay_ms));
    }

    throw std::runtime_error("Delayed computational failure");
  }
};

TEST(ParallelGraphUpdate, CancellationFollowedByFailureInRunningNode)
{
  // Graph structure:
  // Branch 1: v1 -> DelayedThrowingNode (starts running, signals started,
  // sleeps, throws) Branch 2: v2 -> cancel_node (waits for DelayedThrowingNode
  // to start, then cancels) Ensure that even though cancellation happens while
  // DelayedThrowingNode is already running, the exception from
  // DelayedThrowingNode is reliably captured and rethrown after pool workers
  // are joined.
  for (int iter = 0; iter < 10; ++iter)
  {
    gnode::Graph g;

    auto compute_started = std::make_shared<std::promise<void>>();
    std::shared_future<void> started_fut = compute_started->get_future()
                                               .share();

    auto v1 = g.add_node<Value>(1.f);
    auto th = g.add_node<DelayedThrowingNode>(10, compute_started);
    auto cancel_node = g.add_node<SleepAdd>(0);

    g.new_link(v1, "value", cancel_node, "a");
    g.new_link(v1, "value", cancel_node, "b");

    g.cancel_update_callback =
        [&cancel_node, started_fut](const std::string &nid)
    {
      if (nid == cancel_node)
      {
        started_fut.wait();
        return true;
      }

      return false;
    };

    std::future<void> fut = g.update_async(2);
    EXPECT_THROW(fut.get(), std::runtime_error);
  }
}

class LifecycleNode : public gnode::Node
{
public:
  std::atomic<bool> pre_computed = false;
  std::atomic<bool> computed = false;

  LifecycleNode() : gnode::Node("LifecycleNode")
  {
    this->add_port<float>(gnode::PortType::OUT, "out");
  }

  void on_pre_async_compute() override { this->pre_computed = true; }

  void compute() override
  {
    this->computed = true;
    auto *out = get_value_ref<float>("out");
    if (out) *out = 42.f;
  }
};

TEST(ParallelGraphUpdate, GraphWorkerExecution)
{
  auto g = std::make_shared<gnode::Graph>("worker_test_graph");
  auto nid = g->add_node<LifecycleNode>();

  gnode::GraphWorker worker;
  std::atomic<bool>  finished = false;
  g->update_finished = [&finished]() { finished = true; };

  bool requested = worker.request(*g);
  EXPECT_TRUE(requested);

  worker.finish();

  auto *node = g->get_node_ref_by_id<LifecycleNode>(nid);
  ASSERT_NE(node, nullptr);
  EXPECT_TRUE(node->pre_computed.load());
  EXPECT_TRUE(node->computed.load());
  EXPECT_TRUE(finished.load());
}

TEST(ParallelGraphUpdate, GraphWorkerRapidCoalescing)
{
  auto g = std::make_shared<gnode::Graph>("coalesce_graph");
  auto nid = g->add_node<LifecycleNode>();

  gnode::GraphWorker worker;
  std::atomic<int>   finish_count = 0;
  g->update_finished = [&finish_count]() { ++finish_count; };

  for (int i = 0; i < 100; ++i)
  {
    std::vector<std::string> ids = {nid};
    EXPECT_TRUE(worker.request(*g, &ids));
  }

  worker.finish();

  auto *node = g->get_node_ref_by_id<LifecycleNode>(nid);
  ASSERT_NE(node, nullptr);
  EXPECT_TRUE(node->computed.load());
  EXPECT_GE(finish_count.load(), 1);
}

TEST(ParallelGraphUpdate, GraphWorkerDestroyUnderLoad)
{
  auto g = std::make_shared<gnode::Graph>("destroy_under_load_graph");
  g->add_node<LifecycleNode>();

  {
    gnode::GraphWorker worker;
    for (int i = 0; i < 10; ++i)
      worker.request(*g);
    // Destroy worker immediately while requests/passes may be in flight
  }

  SUCCEED();
}

TEST(ParallelGraphUpdate, GraphWorkerMultiGraphSelectiveCancel)
{
  auto g_a = std::make_shared<gnode::Graph>("graph_a");
  auto nid_a = g_a->add_node<LifecycleNode>();

  auto g_b = std::make_shared<gnode::Graph>("graph_b");
  auto nid_b = g_b->add_node<LifecycleNode>();

  gnode::GraphWorker worker;
  std::atomic<bool>  b_finished = false;
  g_b->update_finished = [&b_finished]() { b_finished = true; };

  worker.request(*g_a);
  worker.request(*g_b);
  worker.cancel(g_a.get());
  worker.finish();

  auto *node_a = g_a->get_node_ref_by_id<LifecycleNode>(nid_a);
  auto *node_b = g_b->get_node_ref_by_id<LifecycleNode>(nid_b);
  ASSERT_NE(node_a, nullptr);
  ASSERT_NE(node_b, nullptr);
  EXPECT_FALSE(node_a->computed.load());
  EXPECT_TRUE(node_b->computed.load());
  EXPECT_TRUE(b_finished.load());
}

class ThrowingWorkerNode : public gnode::Node
{
public:
  ThrowingWorkerNode() : gnode::Node("ThrowingWorkerNode") {}
  void compute() override { throw std::runtime_error("worker_node_boom"); }
};

TEST(ParallelGraphUpdate, GraphWorkerExceptionInStartNext)
{
  auto g_bad = std::make_shared<gnode::Graph>("bad_graph");
  g_bad->add_node<ThrowingWorkerNode>();

  auto g_good = std::make_shared<gnode::Graph>("good_graph");
  auto nid_good = g_good->add_node<LifecycleNode>();

  gnode::GraphWorker worker;
  std::atomic<int>   fail_count = 0;
  worker.failed = [&fail_count](std::exception_ptr err)
  {
    if (err) ++fail_count;
  };

  worker.request(*g_bad);
  worker.request(*g_good);
  worker.finish();

  EXPECT_EQ(fail_count.load(), 1);

  auto *node_good = g_good->get_node_ref_by_id<LifecycleNode>(nid_good);
  ASSERT_NE(node_good, nullptr);
  EXPECT_TRUE(node_good->computed.load());
}

TEST(ParallelGraphUpdate, GraphWorkerExceptionInFinish)
{
  auto g_bad = std::make_shared<gnode::Graph>("bad_finish_graph");
  g_bad->add_node<ThrowingWorkerNode>();

  gnode::GraphWorker worker;
  std::atomic<int>   fail_count = 0;
  worker.failed = [&fail_count](std::exception_ptr err)
  {
    if (err) ++fail_count;
  };

  worker.request(*g_bad);
  worker.finish();
  EXPECT_EQ(fail_count.load(), 1);

  // Worker must remain usable after an exception in finish()
  auto g_good = std::make_shared<gnode::Graph>("after_finish_err_graph");
  auto nid_good = g_good->add_node<LifecycleNode>();
  worker.request(*g_good);
  worker.finish();

  auto *node_good = g_good->get_node_ref_by_id<LifecycleNode>(nid_good);
  ASSERT_NE(node_good, nullptr);
  EXPECT_TRUE(node_good->computed.load());
}

TEST(ParallelGraphUpdate, GraphWorkerHoldAndResume)
{
  auto g = std::make_shared<gnode::Graph>("hold_resume_graph");
  auto nid = g->add_node<LifecycleNode>();

  gnode::GraphWorker worker;
  std::atomic<bool>  held_true_seen = false;
  std::atomic<bool>  held_false_seen = false;
  worker.held_changed = [&](bool is_held)
  {
    if (is_held)
      held_true_seen = true;
    else
      held_false_seen = true;
  };

  worker.request(*g);
  EXPECT_TRUE(worker.hold());
  EXPECT_TRUE(held_true_seen.load());
  worker.request(*g);
  EXPECT_TRUE(held_false_seen.load());
  worker.finish();

  auto *node = g->get_node_ref_by_id<LifecycleNode>(nid);
  ASSERT_NE(node, nullptr);
  EXPECT_TRUE(node->computed.load());
}

TEST(ParallelGraphUpdate, ThreadPoolDetachedEnqueue)
{
  constexpr int    k_tasks = 1000;
  std::atomic<int> counter = 0;

  {
    gnode::ThreadPool pool(4);
    for (int i = 0; i < k_tasks; ++i)
      pool.enqueue_detached([&counter]() { ++counter; });
    pool.stop_and_join();
  }

  EXPECT_EQ(counter.load(), k_tasks);
}

TEST(ParallelGraphUpdate, MissingNodeIdInDirtyList)
{
  auto g = std::make_shared<gnode::Graph>("missing_nid_graph");
  auto nid = g->add_node<LifecycleNode>();

  EXPECT_THROW(g->update({nid, "non_existent_id"}), std::runtime_error);
}

TEST(ParallelGraphUpdate, GraphWorkerStressRequestStopFinish)
{
  auto g = std::make_shared<gnode::Graph>("stress_worker_graph");
  auto n1 = g->add_node<LifecycleNode>();
  auto n2 = g->add_node<LifecycleNode>();

  gnode::GraphWorker worker;

  for (int i = 0; i < 50; ++i)
  {
    std::vector<std::string> ids = {n1};
    worker.request(*g, &ids);
    if (i % 5 == 0) worker.stop();
    if (i % 7 == 0) worker.hold();
  }

  worker.request(*g);
  worker.finish();

  auto *node2 = g->get_node_ref_by_id<LifecycleNode>(n2);
  ASSERT_NE(node2, nullptr);
  EXPECT_TRUE(node2->computed.load());
}

namespace
{
class ScopedPostHook
{
public:
  explicit ScopedPostHook(std::function<void(std::function<void()>)> hook)
      : previous(gnode::GraphWorker::post_to_caller)
  {
    gnode::GraphWorker::set_post_to_caller(std::move(hook));
  }

  ~ScopedPostHook()
  {
    gnode::GraphWorker::set_post_to_caller(std::move(this->previous));
  }

  ScopedPostHook(const ScopedPostHook &) = delete;
  ScopedPostHook &operator=(const ScopedPostHook &) = delete;

private:
  std::function<void(std::function<void()>)> previous;
};

class GateNode : public gnode::Node
{
public:
  std::shared_ptr<std::promise<void>> started;
  std::shared_future<void>            release;
  std::atomic<bool>                   ran = false;

  GateNode(std::shared_ptr<std::promise<void>> started = nullptr,
           std::shared_future<void>            release = {})
      : gnode::Node("GateNode"),
        started(std::move(started)),
        release(std::move(release))
  {
    this->add_port<float>(gnode::PortType::IN, "in");
    this->add_port<float>(gnode::PortType::OUT, "out");
  }

  void compute() override
  {
    if (this->started) this->started->set_value();
    if (this->release.valid()) this->release.wait();

    this->ran = true;
    auto *in = this->get_value_ref<float>("in");
    auto *out = this->get_value_ref<float>("out");
    *out = in ? (*in + 1.f) : 1.f;
  }
};

class PostingNode : public gnode::Node
{
public:
  gnode::GraphWorker *p_worker;
  std::atomic<bool>  *p_posted_ran;

  PostingNode(gnode::GraphWorker *p_worker, std::atomic<bool> *p_posted_ran)
      : gnode::Node("PostingNode"),
        p_worker(p_worker),
        p_posted_ran(p_posted_ran)
  {
    this->add_port<float>(gnode::PortType::OUT, "out");
  }

  void compute() override
  {
    this->p_worker->post([flag = this->p_posted_ran]() { *flag = true; });
  }
};
} // namespace

TEST(ParallelGraphUpdate, PostedCallbacksAreDiscardedAfterDestruction)
{
  std::vector<std::function<void()>> callbacks;
  bool                               called = false;
  {
    ScopedPostHook     hook([&callbacks](std::function<void()> callback)
                        { callbacks.push_back(std::move(callback)); });
    gnode::GraphWorker worker;
    worker.post([&called]() { called = true; });
  }
  ASSERT_EQ(callbacks.size(), 1u);
  callbacks.front()();
  EXPECT_FALSE(called);
}

TEST(ParallelGraphUpdate, DestructionWaitsForRunningPostedCallback)
{
  std::vector<std::function<void()>> callbacks;
  auto               worker = std::make_unique<gnode::GraphWorker>();
  std::promise<void> entered, release, destroying;
  auto               released = release.get_future().share();
  {
    ScopedPostHook hook([&callbacks](std::function<void()> callback)
                        { callbacks.push_back(std::move(callback)); });
    worker->post(
        [&entered, released]()
        {
          entered.set_value();
          released.wait();
        });
  }
  ASSERT_EQ(callbacks.size(), 1u);
  auto callback = std::async(std::launch::async, std::move(callbacks.front()));
  entered.get_future().wait();
  auto destruction = std::async(
      std::launch::async,
      [worker = std::move(worker), &destroying]() mutable
      {
        destroying.set_value();
        worker.reset();
      });
  destroying.get_future().wait();
  EXPECT_EQ(destruction.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout);
  release.set_value();
  callback.get();
  destruction.get();
}

TEST(ParallelGraphUpdate, GraphWorkerFinishAfterPreemptedChain)
{
  auto g = std::make_shared<gnode::Graph>("preempted_chain");

  auto a_started = std::make_shared<std::promise<void>>();
  auto a_release = std::make_shared<std::promise<void>>();
  auto a_started_fut = a_started->get_future();
  auto a_release_fut = a_release->get_future().share();

  auto id_a = g->add_node<GateNode>(a_started, a_release_fut);
  auto id_b = g->add_node<GateNode>();
  auto id_c = g->add_node<GateNode>();

  g->new_link(id_a, "out", id_b, "in");
  g->new_link(id_b, "out", id_c, "in");

  std::vector<std::function<void()>> posted;
  std::mutex                         posted_mutex;
  ScopedPostHook                     hook(
      [&posted, &posted_mutex](std::function<void()> cb)
      {
        std::lock_guard<std::mutex> lock(posted_mutex);
        posted.push_back(std::move(cb));
      });

  gnode::GraphWorker       worker;
  std::vector<std::string> ids = {id_a};
  ASSERT_TRUE(worker.request(*g, &ids));

  // Execute start_next() on caller thread
  ASSERT_EQ(posted.size(), 1u);
  auto start_cb = std::move(posted.front());
  posted.clear();
  start_cb();

  // Wait until A is running, then hold so B and C are left unstarted
  a_started_fut.wait();
  ASSERT_TRUE(worker.hold());
  a_release->set_value();

  // Finish must compute the remaining B and C nodes instead of dropping them
  worker.finish();

  auto *node_b = g->get_node_ref_by_id<GateNode>(id_b);
  auto *node_c = g->get_node_ref_by_id<GateNode>(id_c);
  ASSERT_NE(node_b, nullptr);
  ASSERT_NE(node_c, nullptr);
  EXPECT_TRUE(node_b->ran.load());
  EXPECT_TRUE(node_c->ran.load());
  EXPECT_FLOAT_EQ(*node_c->get_value_ref<float>("out"), 3.f);
}

TEST(ParallelGraphUpdate, GraphWorkerFinishExceptionIsolationAndFlush)
{
  auto g_bad = std::make_shared<gnode::Graph>("bad_finish_iso");
  g_bad->add_node<ThrowingWorkerNode>();

  std::atomic<bool>  posted_ran = false;
  gnode::GraphWorker worker;

  auto g_good = std::make_shared<gnode::Graph>("good_finish_iso");
  g_good->add_node<PostingNode>(&worker, &posted_ran);

  std::atomic<int> fail_count = 0;
  worker.failed = [&fail_count](std::exception_ptr err)
  {
    if (err) ++fail_count;
  };

  std::vector<std::function<void()>> deferred;
  ScopedPostHook                     hook([&deferred](std::function<void()> cb)
                      { deferred.push_back(std::move(cb)); });

  // Request bad twice (coalesced) and good once; nothing runs until finish()
  worker.request(*g_bad);
  worker.request(*g_bad);
  worker.request(*g_good);

  worker.finish();

  EXPECT_EQ(fail_count.load(), 1);
  // Callback posted by g_good must have flushed synchronously inside finish()
  EXPECT_TRUE(posted_ran.load());
}

TEST(ParallelGraphUpdate, GraphWorkerFinishResetsDepthOnPlanThrow)
{
  auto g_cycle = std::make_shared<gnode::Graph>("cycle_finish");
  auto id_a = g_cycle->add_node<Add>();
  g_cycle->new_link(id_a, "a + b", id_a, "a");

  std::vector<std::function<void()>> posted;
  ScopedPostHook                     hook([&posted](std::function<void()> cb)
                      { posted.push_back(std::move(cb)); });

  gnode::GraphWorker worker;
  worker.request(*g_cycle);

  EXPECT_THROW(worker.finish(), std::runtime_error);

  posted.clear();
  bool post_dispatched = false;
  worker.post([&post_dispatched]() { post_dispatched = true; });
  ASSERT_EQ(posted.size(), 1u);
  posted.front()();
  EXPECT_TRUE(post_dispatched);
}

TEST(ParallelGraphUpdate, GraphWorkerRejectsNonSharedGraph)
{
  gnode::Graph       stack_graph("stack_only");
  gnode::GraphWorker worker;

  EXPECT_THROW(worker.request(stack_graph), std::invalid_argument);
}

TEST(ParallelGraphUpdate, GraphWorkerCycleReportedViaFailed)
{
  auto g_cycle = std::make_shared<gnode::Graph>("cycle_worker");
  auto id_a = g_cycle->add_node<Add>();
  g_cycle->new_link(id_a, "a + b", id_a, "a");

  gnode::GraphWorker worker;
  std::atomic<bool>  failed_called = false;
  worker.failed = [&failed_called](std::exception_ptr err)
  {
    if (err) failed_called = true;
  };

  worker.request(*g_cycle);
  worker.finish();

  EXPECT_TRUE(failed_called.load());
}

TEST(ParallelGraphUpdate, GraphWorkerPreservesGraphCancelCallback)
{
  auto g = std::make_shared<gnode::Graph>("preserve_cancel_cb");
  g->add_node<LifecycleNode>();

  bool custom_called = false;
  g->cancel_update_callback = [&custom_called](const std::string &)
  {
    custom_called = true;
    return false;
  };

  gnode::GraphWorker worker;
  worker.request(*g);
  worker.finish();

  ASSERT_NE(g->cancel_update_callback, nullptr);
  EXPECT_FALSE(g->cancel_update_callback("x"));
  EXPECT_TRUE(custom_called);
}

TEST(ParallelGraphUpdate, GraphWorkerNestedSubGraphCancellation)
{
  auto child = std::make_shared<gnode::Graph>("cancel_child");
  auto n1_started = std::make_shared<std::promise<void>>();
  auto n1_release = std::make_shared<std::promise<void>>();
  auto n1_started_fut = n1_started->get_future();
  auto n1_release_fut = n1_release->get_future().share();

  auto id_1 = child->add_node<GateNode>(n1_started, n1_release_fut);
  auto id_2 = child->add_node<GateNode>();
  child->new_link(id_1, "out", id_2, "in");

  auto sg = std::make_shared<gnode::SubGraphNode>("sg", child);
  auto root = std::make_shared<gnode::Graph>("cancel_root");
  root->add_node(sg, "sg");

  std::vector<std::function<void()>> posted;
  std::mutex                         posted_mutex;
  ScopedPostHook                     hook(
      [&posted, &posted_mutex](std::function<void()> cb)
      {
        std::lock_guard<std::mutex> lock(posted_mutex);
        posted.push_back(std::move(cb));
      });

  gnode::GraphWorker worker;
  ASSERT_TRUE(worker.request(*root));

  ASSERT_EQ(posted.size(), 1u);
  auto start_cb = std::move(posted.front());
  posted.clear();
  start_cb();

  n1_started_fut.wait();
  ASSERT_TRUE(worker.hold());
  n1_release->set_value();

  worker.stop();

  auto *node_2 = child->get_node_ref_by_id<GateNode>(id_2);
  ASSERT_NE(node_2, nullptr);
  EXPECT_FALSE(node_2->ran.load());
}

TEST(ParallelGraphUpdate, SelectiveAsyncUpdateDetectsCycle)
{
  gnode::Graph g;
  auto         root = g.add_node<Value>(1.f);
  auto         a = g.add_node<Add>();
  auto         b = g.add_node<Add>();
  g.new_link(root, "value", a, "a");
  g.new_link(a, "a + b", b, "a");
  g.new_link(b, "a + b", a, "b");

  EXPECT_THROW(g.update_async(root).get(), std::runtime_error);
}

TEST(ParallelGraphUpdate, ThreadPoolTryEnqueueAfterStop)
{
  gnode::ThreadPool pool(2);
  pool.stop_and_join();

  EXPECT_FALSE(pool.try_enqueue_detached([]() {}));
  EXPECT_FALSE(pool.try_enqueue_detached({}));
}

TEST(ParallelGraphUpdate, ConcurrentLoggerInitialization)
{
  std::vector<std::thread> threads;
  threads.reserve(8);

  for (int i = 0; i < 8; ++i)
  {
    threads.emplace_back(
        []()
        {
          for (int j = 0; j < 20; ++j)
            gnode::Logger::log()->trace("concurrent log {}", j);
        });
  }

  for (auto &t : threads)
    t.join();

  SUCCEED();
}
