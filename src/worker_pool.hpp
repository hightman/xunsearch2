#pragma once
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <vector>
#include <functional>
#include <cstddef>
#include <array>
#include <chrono>
#include <cstdint>
#include <algorithm>
namespace xs {
class Pool {
  public:
    static constexpr std::array<std::uint64_t, 15> timing_limits_us{
        100,    500,    1000,   2000,    5000,    10000,    25000,     50000,
        100000, 250000, 500000, 1000000, 5000000, 30000000, UINT64_MAX};
    struct Timing {
        std::uint64_t count = 0, total_us = 0, max_us = 0;
        std::array<std::uint64_t, timing_limits_us.size()> buckets{};
        void record(std::uint64_t us) {
            ++count;
            total_us += us;
            max_us = std::max(max_us, us);
            ++buckets[std::lower_bound(timing_limits_us.begin(), timing_limits_us.end(), us) -
                      timing_limits_us.begin()];
        }
    };
    struct Snapshot {
        std::uint64_t queued = 0, running = 0, bytes = 0, accepted = 0, completed = 0, rejected = 0,
                      threads = 0, capacity = 0;
        Timing wait, execution;
    };

  private:
    static std::uint64_t now_us() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    std::mutex mutex_;
    std::condition_variable changed_;
    struct Task {
        std::function<void()> call;
        std::size_t bytes;
        std::uint64_t submitted_us;
    };
    std::deque<Task> tasks_;
    std::vector<std::thread> threads_;
    std::size_t bytes_ = 0, capacity_;
    std::size_t running_ = 0;
    bool stopping_ = false;
    std::uint64_t accepted_ = 0, completed_ = 0, rejected_ = 0;
    Timing wait_, execution_;
    inline static thread_local unsigned thread_index_ = 0;

  public:
    Pool(int threads, int capacity) : capacity_(capacity) {
        try {
            for (int i = 0; i < threads; ++i)
                threads_.emplace_back([this, i] {
                    thread_index_ = static_cast<unsigned>(i);
                    while (true) {
                        Task task;
                        std::uint64_t began;
                        {
                            std::unique_lock<std::mutex> lock(mutex_);
                            changed_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
                            if (tasks_.empty())
                                return;
                            task = std::move(tasks_.front());
                            tasks_.pop_front();
                            bytes_ -= task.bytes;
                            ++running_;
                            began = now_us();
                            wait_.record(began - task.submitted_us);
                        }
                        task.call();
                        const auto elapsed = now_us() - began;
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            --running_;
                            ++completed_;
                            execution_.record(elapsed);
                        }
                    }
                });
        } catch (...) {
            stop();
            for (auto &t : threads_)
                t.join();
            throw;
        }
    }
    ~Pool() { join(); }
    static unsigned thread_index() { return thread_index_; }
    void join() {
        stop();
        for (auto &t : threads_)
            if (t.joinable())
                t.join();
    }
    bool submit(std::function<void()> call, std::size_t bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || tasks_.size() >= capacity_ || bytes_ + bytes > 16 * 1024 * 1024) {
            ++rejected_;
            return false;
        }
        tasks_.push_back({std::move(call), bytes, now_us()});
        ++accepted_;
        bytes_ += bytes;
        changed_.notify_one();
        return true;
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
    }
    Snapshot snapshot() {
        std::lock_guard<std::mutex> lock(mutex_);
        return {tasks_.size(), running_,        bytes_,    accepted_, completed_,
                rejected_,     threads_.size(), capacity_, wait_,     execution_};
    }
    bool idle() {
        std::lock_guard<std::mutex> lock(mutex_);
        return tasks_.empty() && running_ == 0;
    }
};
} // namespace xs
