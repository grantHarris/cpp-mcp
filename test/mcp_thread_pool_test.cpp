#include "mcp_thread_pool.h"
#include <gtest/gtest.h>

namespace {
using namespace std::chrono_literals;
using mcp::thread_pool;

// Tasks that hold their threads until release(). Make it before the pool that runs them.
class held_tasks {
  public:
    ~held_tasks() { release(); }
    void add(thread_pool &pool) {
        pool.enqueue([this] {
            ++running;
            open_.wait_for(10s); // so a failed test ends too
        });
    }
    void release() {
        if (!released_) gate_.set_value();
        released_ = true;
    }
    bool wait_for_running(int wanted) const { return wait_until([&] { return running == wanted; }); }
    template <class F> static bool wait_until(F done) {
        for (int i = 0; i < 1000 && !done(); ++i) std::this_thread::sleep_for(5ms);
        return done();
    }
    std::atomic<int> running{0};

  private:
    std::promise<void> gate_;
    const std::shared_future<void> open_ = gate_.get_future().share();
    bool released_ = false;
};

TEST(ThreadPool, StartsAThreadOnlyForATask) {
    thread_pool pool(8);
    EXPECT_EQ(0u, pool.size());
    EXPECT_EQ(7, pool.enqueue([] { return 7; }).get());
    EXPECT_EQ(1u, pool.size());
}

TEST(ThreadPool, UsesAFreeThreadAgain) {
    thread_pool pool(8);
    for (int i = 0; i < 50; ++i) {
        pool.enqueue([] {}).get();
        pool.wait_idle(); // the future is ready a moment before the thread is free
    }
    EXPECT_EQ(1u, pool.size());
}

TEST(ThreadPool, GrowsToItsLimitAndThenTasksWait) {
    held_tasks held;
    thread_pool pool(3);
    for (int i = 0; i < 5; ++i) held.add(pool);
    ASSERT_TRUE(held.wait_for_running(3));
    EXPECT_EQ(3u, pool.size());
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(3, held.running);
    held.release();
    pool.wait_idle();
    EXPECT_EQ(5, held.running);
}

TEST(ThreadPool, AnIdleThreadEndsAndTheNextTaskStartsOne) {
    held_tasks held;
    thread_pool pool(4, 0, 20ms);
    for (int i = 0; i < 4; ++i) held.add(pool);
    ASSERT_TRUE(held.wait_for_running(4));
    held.release();
    EXPECT_TRUE(held_tasks::wait_until([&] { return pool.size() == 0; }));
    EXPECT_EQ(7, pool.enqueue([] { return 7; }).get());
}

TEST(ThreadPool, NoTaskIsLostWhileThreadsEnd) {
    thread_pool pool(4, 0, 1ms);
    for (int i = 0; i < 400; ++i) {
        auto done = pool.enqueue([] {});
        if (i % 4 == 0) std::this_thread::sleep_for(1ms);
        // Here and not in the destructor, which wakes each thread.
        ASSERT_EQ(std::future_status::ready, done.wait_for(5s)) << i;
    }
}

TEST(ThreadPool, TheDestructorRunsWhatIsQueued) {
    std::atomic<int> done{0};
    {
        thread_pool pool(1);
        for (int i = 0; i < 20; ++i) pool.enqueue([&] { ++done; });
    }
    EXPECT_EQ(20, done);
}

TEST(ThreadPool, AFullQueueRefusesATask) {
    held_tasks held;
    thread_pool pool(1, 1);
    held.add(pool);
    ASSERT_TRUE(held.wait_for_running(1));
    held.add(pool);
    EXPECT_THROW(held.add(pool), std::runtime_error);
    held.release();
}
} // namespace
