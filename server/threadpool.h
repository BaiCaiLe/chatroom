#ifndef THREAD_POOL_H
#define THREAD_POOL_H

#include <thread>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <utility>   // std::forward：把调用者传入参数原本的左值/右值属性继续交给 std::bind

// ThreadPool 是整个服务端共用的“工人集合”。
//
// Reactor 主线程只负责 accept、epoll、收包、发包和关闭 socket，不直接做登录、查库、
// 房间操作等可能耗时的业务。它把完整 JSON 包装成任务放进本类的 tasks 队列，
// 构造函数启动的多个 worker 再从队列中取任务执行。这样某次数据库操作慢一点，
// 不会让主线程连其他客户端的网络事件也一起停止处理。
//
// 这里解决的是“最多有 numThreads 个任务并行执行”，本身不保证同一用户的任务顺序：
// tasks 虽然按 FIFO 出队，但先出队的任务完全可能比后出队的任务更晚执行完。
// 已登录用户需要的逐用户顺序，由外层 SerializedExecutor 负责；未认证任务直接入池，
// 客户端必须等登录回执后再发业务命令。
class ThreadPool {
public:
    // 创建 numThreads 个常驻 worker。构造完成后，这些线程已经进入等待任务的循环；
    // ThreadPool 对象本身必须活得比所有 worker 和所有提交给它的任务都久。
    explicit ThreadPool(int numThreads);

    // 发出停机通知，处理完已经排队的任务，然后 join 所有 worker。
    // 析构返回时保证没有 worker 仍在访问本对象的队列、锁或条件变量。
    ~ThreadPool();

    // 把“任意可调用对象 + 任意参数”变成一个不带参数的 void() 任务并入队。
    // 例如 enqueue(handle_packet, fd, conn_id, j) 最终得到的 task，worker 只需 task()。
    //
    // std::bind 默认会把函数和参数衰减后存进自己的闭包：普通实参通常是值拷贝，
    // 所以调用者离开当前作用域后任务仍可执行；若确实要按引用保存，调用方必须显式
    // 使用 std::ref，并自己保证被引用对象一直活到任务执行结束。
    //
    // 本函数可由多个生产者并发调用。mtx 只保护很短的“把任务放进队列”动作，
    // notify_one 放在解锁之后：被唤醒的 worker 可以马上取得同一把锁，而不用先醒来
    // 又阻塞一次。每次只新增一个任务，所以唤醒一个 worker 就够了。
    template<class F, class... Args>
    void enqueue(F&& f, Args&&... args) {
        std::function<void()> task = std::bind(std::forward<F>(f), std::forward<Args>(args)...);
        {
            std::unique_lock<std::mutex> lock(mtx);
            tasks.emplace(std::move(task));
        }
        condition.notify_one();
    }

    // std::thread、mutex 和 condition_variable 都代表唯一的运行中资源，不能安全地
    // “复制一份线程池”；显式删除拷贝操作，也能防止编译器给出含糊难懂的报错。
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

private:
    // worker 线程对象。必须在析构函数返回前逐个 join，否则仍可 join 的 std::thread
    // 自己析构时会直接调用 std::terminate。
    std::vector<std::thread> threads;

    // 所有等待执行的任务。队列保证取出顺序是 FIFO，但不保证并发任务的完成顺序。
    std::queue<std::function<void()>> tasks;

    // tasks 和 stop 共用这一把锁：worker 醒来后能在同一个临界区里同时判断
    // “有没有任务”和“是否停机”，不会看到两份互相矛盾的状态。
    std::mutex mtx;

    // 队列为空时让 worker 睡眠，不用 while 空转占满 CPU；enqueue 唤醒一个，
    // 析构函数则唤醒全部，让每个 worker 都有机会观察 stop 并退出。
    std::condition_variable condition;

    // 停机标志，只在持有 mtx 时读写，因此不需要 atomic。
    // stop=true 不是“立即丢弃任务”：worker 会继续排空 tasks，队列空了才退出。
    bool stop;
};

#endif // THREAD_POOL_H
