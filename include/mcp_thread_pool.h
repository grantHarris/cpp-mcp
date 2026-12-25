/**
 * @file mcp_thread_pool.h
 * @brief A thread pool that starts its threads on demand
 */

#ifndef MCP_THREAD_POOL_H
#define MCP_THREAD_POOL_H

#include <chrono>
#include <list>
#include <memory>
#include <queue>
#include <stdexcept>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <future>
#include <type_traits>

namespace mcp {

/**
 * Threads on demand. A task starts a thread when none is free, up to a limit; a thread that finds no
 * task for `idle_timeout` ends. So a pool with a high limit costs nothing while it has no work.
 */
class thread_pool {
public:
    /**
     * @brief Constructor
     * @param max_threads Most threads at a time
     * @param max_queued_tasks Maximum queued tasks (0 = unlimited)
     * @param idle_timeout How long a thread waits for a task before it ends
     */
    explicit thread_pool(unsigned int max_threads = std::thread::hardware_concurrency(),
                         size_t max_queued_tasks = 0,
                         std::chrono::milliseconds idle_timeout = std::chrono::seconds(10))
        : max_threads_(max_threads > 0 ? max_threads : 1),
          max_queued_tasks_(max_queued_tasks),
          idle_timeout_(idle_timeout) {}

    /**
     * @brief Destructor. Runs the queued tasks, then joins the threads.
     */
    ~thread_pool() {
        std::list<std::thread> threads;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            stop_ = true; // from here on, no thread touches the lists
            threads.splice(threads.end(), workers_);
            threads.splice(threads.end(), ended_);
        }
        condition_.notify_all();
        for (std::thread& worker : threads) {
            worker.join();
        }
    }

    thread_pool(const thread_pool&) = delete;
    thread_pool& operator=(const thread_pool&) = delete;

    /** The number of threads now. */
    size_t size() const {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        return workers_.size();
    }

    // Wait for all accepted tasks, including queued tasks, to finish. Callers
    // must first stop submitting work and must not be one of this pool's workers.
    void wait_idle() {
        std::unique_lock<std::mutex> lock(queue_mutex_);
        idle_condition_.wait(lock, [this] {
            return tasks_.empty() && active_tasks_ == 0;
        });
    }
    
    /**
     * @brief Submit task to thread pool
     * @param f Task function
     * @param args Task parameters
     * @return Task future
     */
    template<class F, class... Args>
    auto enqueue(F&& f, Args&&... args) -> std::future<typename std::invoke_result<F, Args...>::type> {
        using return_type = typename std::invoke_result<F, Args...>::type;
        
        auto task = std::make_shared<std::packaged_task<return_type()>>(
            std::bind(std::forward<F>(f), std::forward<Args>(args)...)
        );
        
        std::future<return_type> result = task->get_future();
        
        std::list<std::thread> ended;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            
            if (stop_) {
                throw std::runtime_error("Thread pool stopped, cannot add task");
            }

            if (max_queued_tasks_ > 0 && tasks_.size() >= max_queued_tasks_) {
                throw std::runtime_error("Thread pool queue full");
            }
            
            // A free thread that has not woken yet still counts as free, so compare it with all
            // the tasks that wait.
            if (tasks_.size() + 1 > free_threads_ && workers_.size() < max_threads_) {
                start_thread();
            }
            tasks_.emplace([task]() { (*task)(); });
            ended.swap(ended_);
        }
        
        condition_.notify_one();
        for (std::thread& worker : ended) {
            worker.join(); // it has left its loop
        }
        return result;
    }
    
private:
    // With queue_mutex_ held. Throws only when the pool has no thread at all.
    void start_thread() {
        const auto self = workers_.emplace(workers_.end());
        try {
            *self = std::thread([this, self] { run(self); });
        } catch (...) { // no thread to have, or no memory for it
            workers_.erase(self);
            if (workers_.empty()) {
                throw;
            }
        }
    }

    void run(std::list<std::thread>::iterator self) {
        std::unique_lock<std::mutex> lock(queue_mutex_);
        while (true) {
            ++free_threads_;
            const bool woken = condition_.wait_for(lock, idle_timeout_, [this] {
                return stop_ || !tasks_.empty();
            });
            --free_threads_;
            if (!woken) {
                // A thread cannot join itself, so each joins the ones that ended before it, and
                // the next task or the destructor joins the last.
                std::list<std::thread> earlier;
                earlier.swap(ended_);
                ended_.splice(ended_.end(), workers_, self);
                lock.unlock();
                for (std::thread& worker : earlier) {
                    worker.join();
                }
                return;
            }
            if (tasks_.empty()) {
                return; // stopped
            }

            std::function<void()> task = std::move(tasks_.front());
            tasks_.pop();
            ++active_tasks_;
            lock.unlock();
            task();
            // Destroy the captures before reporting idle: wait_idle()
            // callers free state those captures may reference.
            task = nullptr;
            lock.lock();
            --active_tasks_;
            if (tasks_.empty() && active_tasks_ == 0) {
                idle_condition_.notify_all();
            }
        }
    }

    const size_t max_threads_;
    const size_t max_queued_tasks_;
    const std::chrono::milliseconds idle_timeout_;

    mutable std::mutex queue_mutex_; // guards all below
    std::condition_variable condition_;
    std::condition_variable idle_condition_;
    std::list<std::thread> workers_;
    std::list<std::thread> ended_; // left the pool, not joined yet
    std::queue<std::function<void()>> tasks_;
    size_t free_threads_ = 0;
    size_t active_tasks_ = 0;
    bool stop_ = false;
};

} // namespace mcp

#endif // MCP_THREAD_POOL_H
