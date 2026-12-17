# thread-pool

固定大小的 C11 线程池，支持 FIFO 任务队列、优雅停机、有界队列与带截止时间的等待。

## 功能

- 固定数量工作线程，FIFO 任务队列
- 有界队列：提交方可阻塞等待空位，或带绝对截止时间
- 优雅停机：`destroy` 等待已提交任务执行完
- 屏障：`wait` / `wait_until` 等待队列与执行中任务清空
- 队列深度、运行中任务数、完成数、背压与超时计数等查询接口

## 目录结构

```text
thread-pool/
├── include/threadpool.h     公开接口
├── src/threadpool.c         实现
├── src/main.c               命令行示例与基准
├── tests/test_threadpool.c  单元测试
├── tests/check_cli.sh       命令行检查
├── tests/stress_waiter_destroy.c  并发压力检查
├── tests/bench_threadpool.c 基准
├── notes/                   实现说明与示例代码
└── Makefile
```

## 接口

`include/threadpool.h` 提供不透明句柄 `threadpool`：

- 创建与销毁：`threadpool_create` / `threadpool_create_bounded` / `threadpool_destroy`
- 提交：`threadpool_submit` / `threadpool_submit_wait` / `threadpool_submit_wait_until`
- 等待：`threadpool_wait` / `threadpool_wait_until` / `threadpool_deadline_after`
- 查询：`threadpool_queued` / `threadpool_running` / `threadpool_completed` /
  `threadpool_submitted` / `threadpool_thread_count` / `threadpool_capacity` /
  `threadpool_backpressure` / `threadpool_timeouts` / `threadpool_wait_timeouts` /
  `threadpool_waiters`
- 错误信息：`threadpool_status_string`

## 快速开始

```c
#include "threadpool.h"

static void task(void *arg)
{
    (void)arg;
}

int main(void)
{
    threadpool *pool = NULL;
    if (threadpool_create(4, &pool) != TPOOL_OK) {
        return 1;
    }
    threadpool_submit(pool, task, NULL);
    threadpool_wait(pool);
    threadpool_destroy(pool);
    return 0;
}
```

## 设计要点

- 任务队列为 FIFO；工作线程从队列取任务后不持锁执行。
- 有界队列的容量只限制排队任务数，不限制正在执行的任务数。
- `destroy` 会停止接收新任务，并等待已排队与执行中的任务完成。
- 查询接口均为 `const`，可在任务提交过程中读取队列、完成数等指标。

## 构建

```bash
make            # 构建 libthreadpool.a 与 bin/threadpool
make test       # 单元测试
make check      # 命令行检查
make bench      # 基准
make stress     # 并发压力检查（含看门狗自检）
make sanitize   # ASan + UBSan
make tsan       # ThreadSanitizer
make clean
```

## 用法

```bash
./bin/threadpool <命令> [选项]

run      [-t 线程数] [-n 任务数] [-w 每任务忙等毫秒]
bounded  [-t 线程数] [-c 队列上限] [-n 任务数] [-w 毫秒]
timeout  [-c 队列上限] [-w 占住线程毫秒] [-m 超时毫秒]
drain    [-t 线程数] [-n 任务数] [-w 毫秒] [-m 毫秒]
spawn    [-n 任务数] [-w 每任务忙等毫秒]
help
```

## 说明

- 任务函数与参数由调用方管理；任务节点由线程池释放。
- `threadpool_destroy` 会等待已提交任务完成；`threadpool_wait` 不可由池内工作线程调用。
- TSan 运行需要关闭 ASLR（`setarch $(uname -m) -R`）。
