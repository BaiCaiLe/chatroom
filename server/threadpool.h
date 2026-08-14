#ifndef THREAD_POOL_H
#define THREAD_POOL_H

#include <thread>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <utility>   // for std::forward

class ThreadPool {
public:
    // 构造函数：创建 numThreads 个工作线程
    explicit ThreadPool(int numThreads);
    
    // 析构函数：通知所有线程停止，并等待它们退出
    ~ThreadPool();

    // 提交任务（万能模板，支持任意可调用对象和参数）
    template<class F, class... Args>
    void enqueue(F&& f, Args&&... args) {
        // 将函数和参数绑定成一个无参的可调用对象
        std::function<void()> task = std::bind(std::forward<F>(f), std::forward<Args>(args)...);
        {
            std::unique_lock<std::mutex> lock(mtx);
            tasks.emplace(std::move(task));
        }
        condition.notify_one(); // 唤醒一个工作线程
    }

    // 禁止拷贝和赋值（线程池不应该被复制）
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

private:
    std::vector<std::thread> threads;          // 工作线程集合
    std::queue<std::function<void()>> tasks;   // 任务队列
    std::mutex mtx;                            // 保护队列的互斥锁
    std::condition_variable condition;         // 用于线程同步的条件变量
    bool stop;                                 // 是否停止线程池
};

#endif // THREAD_POOL_H