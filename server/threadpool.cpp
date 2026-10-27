#include "threadpool.h"

// 构造函数建立固定数量的 worker，每个 worker 都执行同一套“等待 → 取任务 → 执行”循环。
// 线程数固定意味着服务端不会因为短时间涌入很多包就无限创建线程；多出来的工作只会在
// tasks 里排队，进程的线程数量和切换成本都有明确上限。
ThreadPool::ThreadPool(int numThreads) : stop(false) {
    for (int i = 0; i < numThreads; ++i) {
        threads.emplace_back([this] {
            while (true) {
                // unique_lock 与 lock_guard 的区别是它允许后面显式 unlock；
                // condition_variable::wait 也要求传 unique_lock，因为等待过程必须完成：
                //   1. 原子地释放 mtx 并睡眠；
                //   2. 被唤醒后先重新拿到 mtx，再返回。
                // “原子地释放并等待”避免生产者刚入队并通知、worker 却还没真正睡下，
                // 从而错过通知后永远睡着的 lost wake-up 问题。
                std::unique_lock<std::mutex> lock(mtx);

                // 条件变量允许“伪唤醒”：即使没人 notify，wait 也可能返回；另外多个
                // worker 被唤醒后，先拿到锁的线程也可能已经取走唯一任务。
                // 带 predicate 的 wait 等价于在循环里反复检查条件，只有“有任务”或
                // “开始停机”至少一项成立才真正往下走，所以两种情况都不会错误出队。
                condition.wait(lock, [this] {
                    return !tasks.empty() || stop;
                });

                // stop 与队列为空必须同时成立才退出。
                // 若析构时队列里还有旧任务，worker 会继续向下取走一个；执行结束后
                // 回到循环，直到最后一个旧任务也处理完，才从这里 return。
                if (stop && tasks.empty()) {
                    return;
                }

                // 此处仍持有 mtx，因此只有一个 worker 能读取 front 并 pop，
                // 同一个任务不会被两个线程重复执行。std::move 把任务闭包转交给局部变量，
                // 避免无意义地再复制一份可能携带 JSON 等参数的 std::function。
                std::function<void()> task = std::move(tasks.front());
                tasks.pop();

                // 真正执行任务前必须放锁。否则整段登录、查库、房间操作期间其他 worker
                // 都无法取下一个任务，四线程会退化成单线程；更严重的是，如果任务内部
                // 又间接调用 enqueue，它会在同一线程里再次申请 mtx，造成自锁死。
                lock.unlock();

                // 从这里开始不持有线程池的锁，各 worker 可并行执行不同任务。
                // 任务有责任在自己内部处理异常：若异常一直逃出这个线程入口，C++ 会
                // 调用 std::terminate 结束整个进程。当前网络任务由 handle_packet 最外层
                // 捕获 std::exception；以后添加其他任务时也必须遵守同一约定。
                task();
            }
        });
    }
}

// 析构采用“停止接单阶段已经结束 → 排空旧任务 → 回收线程”的有序停机方式。
// 调用者必须保证析构开始后不会再并发 enqueue；析构与成员函数并发本来就是对象
// 生命周期错误，本类不会尝试为已开始销毁的对象提供额外兼容。
ThreadPool::~ThreadPool() {
    {
        // stop 必须和任务队列使用同一把锁修改。这样 worker 在 wait 返回并持锁检查时，
        // 看到的一定是完整的停机状态，而不是与析构线程发生数据竞争。
        std::unique_lock<std::mutex> lock(mtx);
        stop = true;
    }

    // 必须唤醒全部 worker：此时可能没有任何任务，若只唤醒一个，其余线程还会永远
    // 睡在 wait 里，下面 join 它们就永远等不到。通知放在解锁后，醒来的线程可直接
    // 竞争 mtx 并判断“队列空且 stop=true”，不必被析构线程手里的锁再挡一次。
    condition.notify_all();

    // join 是“等待这个 worker 的线程函数 return”。排队任务已全部处理完后，所有
    // worker 都会从 stop && tasks.empty() 分支退出；逐个 join 之后，线程池的成员
    // 才可以安全按普通对象的逆序析构。
    for (auto& t : threads) {
        if (t.joinable()) {
            t.join();
        }
    }
}
