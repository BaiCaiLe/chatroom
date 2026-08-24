#ifndef SERIALIZED_EXECUTOR_H
#define SERIALIZED_EXECUTOR_H

#include <unordered_map>
#include <queue>
#include <mutex>
#include <functional>
#include <atomic>
#include <chrono>
#include <thread>
#include "threadpool.h"

class SerializedExecutor {
public:
    explicit SerializedExecutor(ThreadPool& pool) : pool_(pool), stop_(false), in_flight_(0) {}

    template<class F, class... Args>
    void submit(int user_id, F&& f, Args&&... args) {
        auto task = std::bind(std::forward<F>(f), std::forward<Args>(args)...);
        auto wrapped = [this, user_id, task]() {
            task();
            on_task_done(user_id);
            // 递减放在最后：此后本 lambda 不再触碰 executor 任何状态，
            // shutdown() 看到 in_flight_ 归零即可安全析构
            in_flight_.fetch_sub(1);
        };

        {
            std::lock_guard<std::mutex> lock(mtx_);
            user_queues_[user_id].queue.push(wrapped);
        }
        try_schedule();
    }

    void stop() { stop_ = true; }

    // 退出前调用：等待所有已入池任务执行完毕，避免析构时
    // 仍有 worker 线程在访问 user_queues_（TSan 报警点）
    void shutdown() {
        stop_ = true;
        while (in_flight_.load() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

private:
    void on_task_done(int user_id) {
        std::lock_guard<std::mutex> lock(mtx_);
        auto it = user_queues_.find(user_id);
        if (it != user_queues_.end()) {
            it->second.is_running = false;
        }
        schedule_locked();
    }

    void try_schedule() {
        std::lock_guard<std::mutex> lock(mtx_);
        schedule_locked();
    }

    // 调度必须在持 mtx_ 时调用：保证"取任务+入池"与 shutdown 的观察互斥
    void schedule_locked() {
        if (stop_) return;

        for (auto& pair : user_queues_) {
            auto& utq = pair.second;
            if (!utq.is_running && !utq.queue.empty()) {
                auto task = std::move(utq.queue.front());
                utq.queue.pop();
                utq.is_running = true;
                in_flight_.fetch_add(1);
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
    std::atomic<int> in_flight_;   // 已入池未完成的任务数（含正在执行的）
};

#endif // SERIALIZED_EXECUTOR_H