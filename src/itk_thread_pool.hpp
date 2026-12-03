#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace itk {

// Lightweight persistent C++17 worker thread pool for parallel_for workloads.
// Safe against nested calls (nested parallel_for executes inline on the calling thread)
// and fully exception-safe (propagates the first thrown exception after joining all workers).
class ThreadPool {
public:
    static ThreadPool& instance() {
        static ThreadPool pool;
        return pool;
    }

    size_t num_threads() const { return workers_.size() + 1u; }

    template <typename Fn>
    void parallel_for(size_t begin, size_t end, Fn&& fn, size_t min_chunk = 1) {
        if (end <= begin) return;
        const size_t total = end - begin;
        const size_t max_workers = workers_.size();
        if (max_workers == 0 || total <= min_chunk || is_worker_thread()) {
            for (size_t i = begin; i < end; ++i) fn(i);
            return;
        }

        // Only one top-level parallel_for dispatches to workers at a time; concurrent callers run inline.
        std::unique_lock<std::mutex> dispatch_lock(dispatch_mtx_, std::try_to_lock);
        if (!dispatch_lock.owns_lock()) {
            for (size_t i = begin; i < end; ++i) fn(i);
            return;
        }

        const size_t num_tasks = (std::min)(max_workers + 1u, (total + min_chunk - 1u) / min_chunk);
        if (num_tasks <= 1u) {
            for (size_t i = begin; i < end; ++i) fn(i);
            return;
        }

        std::atomic<size_t> next_idx(begin);
        const size_t chunk = (std::max)(min_chunk, (total + num_tasks * 4u - 1u) / (num_tasks * 4u));
        const size_t workers_to_wake = num_tasks - 1u;

        std::mutex ex_mtx;
        std::exception_ptr first_ex = nullptr;

        std::function<void()> task = [&]() {
            try {
                for (;;) {
                    const size_t start = next_idx.fetch_add(chunk, std::memory_order_relaxed);
                    if (start >= end) break;
                    const size_t stop = (std::min)(start + chunk, end);
                    for (size_t i = start; i < stop; ++i) {
                        fn(i);
                    }
                }
            } catch (...) {
                next_idx.store(end, std::memory_order_relaxed);
                std::lock_guard<std::mutex> ex_lk(ex_mtx);
                if (!first_ex) {
                    first_ex = std::current_exception();
                }
            }
        };

        {
            std::lock_guard<std::mutex> lk(mtx_);
            current_task_ = &task;
            pending_workers_.store(workers_to_wake, std::memory_order_release);
            active_slots_.store(workers_to_wake, std::memory_order_release);
            ++generation_;
        }
        cv_work_.notify_all();

        // Calling thread participates directly as worker 0 (exception-safe via task's catch block)
        task();

        // Always wait until all awakened worker threads finish before destroying stack state
        {
            std::unique_lock<std::mutex> lk(mtx_);
            cv_done_.wait(lk, [&]() { return pending_workers_.load(std::memory_order_acquire) == 0u; });
            current_task_ = nullptr;
        }

        if (first_ex) {
            std::rethrow_exception(first_ex);
        }
    }

private:
    ThreadPool() {
        unsigned int hc = std::thread::hardware_concurrency();
        if (hc < 2u) hc = 2u;
        if (hc > 16u) hc = 16u;
        const size_t n_workers = static_cast<size_t>(hc - 1u);
        workers_.reserve(n_workers);
        for (size_t i = 0; i < n_workers; ++i) {
            workers_.emplace_back([this]() { worker_loop(); });
        }
    }

    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
            ++generation_;
        }
        cv_work_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    static bool& is_worker_thread() {
        thread_local bool flag = false;
        return flag;
    }

    void worker_loop() {
        is_worker_thread() = true;
        uint64_t seen_gen = 0;
        for (;;) {
            std::function<void()>* task_ptr = nullptr;
            bool claimed = false;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_work_.wait(lk, [&]() { return stop_ || generation_ != seen_gen; });
                if (stop_) return;
                seen_gen = generation_;
                if (current_task_ != nullptr) {
                    size_t slots = active_slots_.load(std::memory_order_relaxed);
                    while (slots > 0u) {
                        if (active_slots_.compare_exchange_weak(slots, slots - 1u, std::memory_order_acq_rel)) {
                            claimed = true;
                            task_ptr = current_task_;
                            break;
                        }
                    }
                }
            }
            if (claimed && task_ptr) {
                try {
                    (*task_ptr)();
                } catch (...) {
                    // Already captured inside task; guard against unexpected noexcept violation
                }
                if (pending_workers_.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                    std::lock_guard<std::mutex> lk(mtx_);
                    cv_done_.notify_one();
                }
            }
        }
    }

    std::vector<std::thread> workers_;
    std::mutex dispatch_mtx_;
    std::mutex mtx_;
    std::condition_variable cv_work_;
    std::condition_variable cv_done_;
    std::function<void()>* current_task_ = nullptr;
    std::atomic<size_t> pending_workers_{0};
    std::atomic<size_t> active_slots_{0};
    uint64_t generation_ = 0;
    bool stop_ = false;
};

} // namespace itk
