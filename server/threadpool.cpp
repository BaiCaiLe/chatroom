#include "threadpool.h"

// 构造函数：启动 numThreads 个工作线程
ThreadPool::ThreadPool(int numThreads) : stop(false) {
    for (int i = 0; i < numThreads; ++i) {
        threads.emplace_back([this] {
            while (true) {
                std::unique_lock<std::mutex> lock(mtx);
                // 等待条件：队列非空 或 需要停止
                condition.wait(lock, [this] {
                    return !tasks.empty() || stop;
                });

                // 如果停止且队列为空，则线程退出
                if (stop && tasks.empty()) {
                    return;
                }

                // 取出任务并执行（移动语义，避免拷贝）
                std::function<void()> task = std::move(tasks.front());
                tasks.pop();

                // 解锁，让其他线程可以继续取任务
                lock.unlock();

                // 执行任务（此时不持有锁，提高并发性）
                task();
            }
        });
    }
}

// 析构函数：停止所有线程并回收资源
ThreadPool::~ThreadPool() {
    {
        std::unique_lock<std::mutex> lock(mtx);
        stop = true;          // 设置停止标志
    }
    condition.notify_all();   // 唤醒所有等待的线程

    // 等待所有线程结束
    for (auto& t : threads) {
        if (t.joinable()) {
            t.join();
        }
    }
}