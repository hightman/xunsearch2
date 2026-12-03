#pragma once
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <vector>
#include <functional>
#include <cstddef>
namespace xs {
class Pool {
    std::mutex mutex_;
    std::condition_variable changed_;
    struct Task {
        std::function<void()> call;
        std::size_t bytes;
    };
    std::deque<Task> tasks_;
    std::vector<std::thread> threads_;
    std::size_t bytes_ = 0, capacity_;
    std::size_t running_ = 0;
    bool stopping_ = false;
    inline static thread_local unsigned thread_index_ = 0;

  public:
    Pool(int threads, int capacity) : capacity_(capacity) {
        try {
            for (int i = 0; i < threads; ++i)
                threads_.emplace_back([this, i] {
                    thread_index_ = static_cast<unsigned>(i);
                    while (true) {
                        Task task;
                        {
                            std::unique_lock<std::mutex> lock(mutex_);
                            changed_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
                            if (tasks_.empty())
                                return;
                            task = std::move(tasks_.front());
                            tasks_.pop_front();
                            bytes_ -= task.bytes;
                            ++running_;
                        }
                        task.call();
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            --running_;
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
        if (stopping_ || tasks_.size() >= capacity_ || bytes_ + bytes > 16 * 1024 * 1024)
            return false;
        tasks_.push_back({std::move(call), bytes});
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
    bool idle() {
        std::lock_guard<std::mutex> lock(mutex_);
        return tasks_.empty() && running_ == 0;
    }
};
} // namespace xs
