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

// SerializedExecutor 可以理解成建在 ThreadPool 之上的“逐用户单行道”（也常叫 strand）。
//
// 线程池只保证多个任务能并行，不能保证同一个用户连续发来的命令按顺序完成：
// create 先入队、join 后入队时，两个 worker 仍可能同时执行，后一个甚至先改完状态。
// 本类给每个 user_id 建一条 FIFO 队列，并用 is_running 保证这个用户在任意时刻最多
// 只有一个任务进入线程池。前一个任务真正结束后才调度下一个，因此同一用户严格串行；
// 不同用户拥有不同队列，仍然可以被线程池的不同 worker 并行处理。
//
// 服务端只把已认证请求交给这里；未认证时还没有稳定 user_id，直接交给 ThreadPool。
class SerializedExecutor {
public:
    // 这里只保存 ThreadPool 的引用，不拥有线程池。构造顺序和析构顺序必须保证 pool
    // 覆盖本对象的完整生命周期；server.cpp 里 ThreadPool 先构造、后析构，正好满足。
    explicit SerializedExecutor(ThreadPool& pool) : pool_(pool), stop_(false), in_flight_(0) {}

    // 把任务追加到 user_id 自己的 FIFO 队列，并尝试让某条当前空闲的用户队列开跑。
    //
    // std::bind 把 f 和参数保存成稍后可无参调用的对象；和 ThreadPool::enqueue 一样，
    // 普通参数会被衰减后按值保存，需要引用语义时调用者必须显式 std::ref 并保证寿命。
    // 当前捕获、std::function 和两个队列之间会产生若干次任务闭包复制；这个实现优先
    // 保持调度逻辑简单，任务量不大，暂时不为减少几次拷贝引入更复杂的所有权设计。
    template<class F, class... Args>
    void submit(int user_id, F&& f, Args&&... args) {
        auto task = std::bind(std::forward<F>(f), std::forward<Args>(args)...);

        // 真正进入 ThreadPool 的不是原始 task，而是这个带“完成回调”的 wrapped：
        // 原任务结束后，它先放行同一用户的下一项，再更新全局在途计数。
        // 因而调用方不需要自己记得通知调度器，所有任务都遵循同一完成协议。
        auto wrapped = [this, user_id, task]() {
            // 任务不能让异常逃出：否则后两步不会执行，is_running 会永远保持 true，
            // in_flight_ 也不会归零，shutdown 会一直等待；异常继续逃到 ThreadPool 的
            // worker 入口还会触发 std::terminate。当前 handle_packet 在最外层捕获
            // std::exception，今后若提交其他类型任务，也要由任务自身满足这个约定。
            task();

            // 必须先完成最后一次对 executor 内部状态的访问，再递减 in_flight_。
            // on_task_done 会拿 mtx_、改 is_running、访问 user_queues_ 并可能安排下一项。
            on_task_done(user_id);

            // 这是 wrapped 最后一次触碰 *this。shutdown 观察到计数归零后，调用方就可
            // 让 SerializedExecutor 析构；若把递减放在 on_task_done 前面，就可能出现
            // shutdown 已返回并销毁对象，worker 随后仍回来访问 mtx_ 的 use-after-free。
            in_flight_.fetch_sub(1);
        };

        {
            // mtx_ 同时保护 unordered_map、每条 queue 和 is_running。
            // operator[] 首次遇到 user_id 时会创建一条默认队列，之后该用户一直复用它。
            std::lock_guard<std::mutex> lock(mtx_);
            user_queues_[user_id].queue.push(wrapped);
        }

        // 入队时已经放开 mtx_，再经 try_schedule 统一拿锁进入调度逻辑，避免 submit
        // 自己持锁时调用一个也要持锁的函数而自锁死。
        try_schedule();
    }

    // 只阻止后续任务进入 ThreadPool，不等待已入池任务结束，也不清空各用户队列。
    // 当前服务器的退出路径使用更完整的 shutdown()；单独的 stop() 没有在主流程调用。
    void stop() { stop_ = true; }

    // Reactor 停止派发新请求后调用：禁止继续调度，并等待所有“已经送进 ThreadPool”
    // 的 wrapped 执行完。这样本对象析构时，不会还有 worker 持着 this 访问成员。
    //
    // 注意这不是“排空所有 user_queues_”：同一用户若还有任务排在正在运行任务后面，
    // stop_=true 后 on_task_done 不会再调度它们，退出时会直接丢弃。服务器把 shutdown
    // 放在停止网络事件循环之后，语义就是完成已开跑工作、不在停机阶段启动新业务。
    // 调用方也必须保证 shutdown 开始后不再并发 submit；否则新任务只会留在队列里。
    void shutdown() {
        stop_ = true;
        while (in_flight_.load() > 0) {
            // 这里只在进程退出时执行；用 1ms 短睡轮询，避免纯 while 空转占满一个核。
            // 它不是 condition_variable 式的精确唤醒，但停机路径简单、频率也很低。
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

private:
    // 某个用户当前那项 wrapped 执行完后调用。
    // 先把该用户标记为空闲，再在同一个锁区间内调度下一项，保证没有两个完成线程
    // 同时观察到 is_running=false 并把同一用户的两项任务一起送进线程池。
    void on_task_done(int user_id) {
        std::lock_guard<std::mutex> lock(mtx_);
        auto it = user_queues_.find(user_id);
        if (it != user_queues_.end()) {
            it->second.is_running = false;
        }
        schedule_locked();
    }

    // submit 的无锁入口：取得全局调度锁后转入唯一的实际调度实现。
    void try_schedule() {
        std::lock_guard<std::mutex> lock(mtx_);
        schedule_locked();
    }

    // 必须在持有 mtx_ 时调用。
    // 一次调用最多安排一个任务：submit 每新增一项会调用一次，已调度任务完成时也会
    // 再调用一次，因此调度机会会随“新任务”和“旧任务完成”持续产生；无需在这里
    // 一次扫完所有队列。unordered_map 没有固定遍历顺序，所以不同用户之间不承诺
    // 谁先被挑中，唯一的顺序保证只存在于同一个 user_id 的 queue 内。
    void schedule_locked() {
        if (stop_) return;

        for (auto& pair : user_queues_) {
            auto& utq = pair.second;

            // is_running 在任务刚“送进池”时就设为 true，而不是等 worker 真正开始执行。
            // 即使线程池正忙、该任务还在 ThreadPool::tasks 中排队，也不能再送同用户的
            // 下一项，否则两项可能被两个 worker 一起取走，逐用户串行保证就失效了。
            if (!utq.is_running && !utq.queue.empty()) {
                auto task = std::move(utq.queue.front());
                utq.queue.pop();
                utq.is_running = true;

                // 必须在 pool_.enqueue 之前先计数。若任务入池后立刻被空闲 worker 执行，
                // 它可能很快完成并递减；先加一保证计数不会短暂为零，让 shutdown 误判。
                // 这次调用形成锁顺序 executor.mtx_ → ThreadPool.mtx；worker 在执行任务前
                // 已释放 ThreadPool.mtx，所以反方向不会同时持锁，当前设计不会锁顺序倒置。
                in_flight_.fetch_add(1);
                pool_.enqueue(task);
                return;
            }
        }
    }

    // 每个用户一份状态：queue 保存尚未送入线程池的任务；is_running=true 表示该用户
    // 已经有且只有一个任务在 ThreadPool 队列中等待或正在 worker 上执行。
    struct UserTaskQueue {
        std::queue<std::function<void()>> queue;
        bool is_running = false;
    };

    // 非拥有引用：真正的线程和底层公共任务队列都属于外部 ThreadPool。
    ThreadPool& pool_;

    // 保护 user_queues_ 以及每个 UserTaskQueue 的 queue / is_running。
    std::mutex mtx_;

    // 已见过的 user_id → 独立串行队列。当前实现不删除空条目，所以占用量随本次
    // 进程生命周期内见过的不同用户数增长，而不是随消息数增长。
    std::unordered_map<int, UserTaskQueue> user_queues_;

    // atomic 是因为 stop()/shutdown() 在主线程写，而 worker 会在 schedule_locked 读。
    std::atomic<bool> stop_;

    // 已经送进 ThreadPool、但 wrapped 尚未执行到最后一步的任务数；不包含仍停留在
    // UserTaskQueue.queue 里的任务。shutdown 只需据此判断还有没有 worker 会访问 *this。
    std::atomic<int> in_flight_;
};

#endif // SERIALIZED_EXECUTOR_H
