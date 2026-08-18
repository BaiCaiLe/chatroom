#ifndef SERIALIZED_EXECUTOR_H
#define SERIALIZED_EXECUTOR_H

#include <unordered_map>
#include <queue>
#include <mutex>
#include <functional>
#include <atomic>
#include "threadpool.h"

class SerializedExecutor {
public:
    explicit SerializedExecutor(ThreadPool& pool) : pool_(pool), stop_(false) {}

    template<class F, class... Args>
    void submit(int user_id, F&& f, Args&&... args) {
        auto task = std::bind(std::forward<F>(f), std::forward<Args>(args)...);
        auto wrapped = [this, user_id, task]() {
            task();
            on_task_done(user_id);
        };

        {
            std::lock_guard<std::mutex> lock(mtx_);
            user_queues_[user_id].queue.push(wrapped);
        }
        try_schedule();
    }

    void stop() { stop_ = true; }

private:
    void on_task_done(int user_id) {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            auto it = user_queues_.find(user_id);
            if (it != user_queues_.end()) {
                it->second.is_running = false;
            }
        }
        try_schedule();
    }

    void try_schedule() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_) return;

        for (auto& pair : user_queues_) {
            auto& utq = pair.second;
            if (!utq.is_running && !utq.queue.empty()) {
                auto task = std::move(utq.queue.front());
                utq.queue.pop();
                utq.is_running = true;
                pool_.enqueue(task);
                return;
            }
        }
    }

    struct UserTaskQueue {
        std::queue<std::function<void()>> queue;
        bool is_running = false;
    };

    ThreadPool& pool_;
    std::mutex mtx_;
    std::unordered_map<int, UserTaskQueue> user_queues_;
    std::atomic<bool> stop_;
};

#endif // SERIALIZED_EXECUTOR_H