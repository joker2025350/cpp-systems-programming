# concurrent-lock

共享计数器的多种实现与基准工具，用于比较不同同步策略在相同负载下的吞吐与正确性。

## 功能

- 六种计数器实现：`raw`（无同步）、`mutex`、`spin`（自旋锁）、`atomic`（`__atomic` 内建）、`asm`（x86 内联汇编）、`adaptive`（有界自旋后阻塞）
- 两种驱动方式：驱动自带线程，或把任务提交给 `thread-pool`
- 命令行基准、演示与自旋阈值扫描

## 目录结构

```text
concurrent-lock/
├── include/counter.h      公开接口
├── src/counter.c          实现
├── src/main.c             命令行驱动与基准
├── tests/test_counter.c   单元测试
├── tests/check_pool.sh    池驱动端到端检查
└── Makefile
```

## 接口

`include/counter.h` 提供不透明句柄 `counter` 与以下函数：

- `counter_create` / `counter_destroy`
- `counter_add` / `counter_get`
- `counter_kind_name` / `counter_kind_supported` / `counter_kind_is_atomic`
- `counter_adaptive_spins` / `counter_status_string`

## 快速开始

```c
#include "counter.h"

counter *c = NULL;
if (counter_create(COUNTER_KIND_ATOMIC, 0, &c) == COUNTER_OK) {
    counter_add(c, 1);
    long long value = counter_get(c);
    (void)value;
    counter_destroy(c);
}
```

命令行示例：

```bash
./bin/counter -k all -t 10 -n 1000000         # 六种实现吞吐对比
./bin/counter -k raw -t 10 -n 200 -s          # 演示丢更新
./bin/counter -k atomic -p -t 8 -n 1000 -b 64 # 池驱动，每任务自增 64 次
```

## 设计要点

- `counter` 是不透明句柄；`counter_get` 接受 `const counter *`。
- `raw` 故意不加同步，用于演示数据竞争，不能用于真实计数；`asm` 仅支持 x86。
- `adaptive` 先自旋有限次数再转入阻塞锁，自旋阈值可用 `make bench-spins` 扫描。

## 构建

```bash
make              # 构建 libcounter.a 与 bin/counter
make test         # 单元测试
make check        # 池驱动端到端检查（需要 ../thread-pool）
make bench        # 六种实现的吞吐对比
make bench-spins  # adaptive 自旋阈值扫描
make demo         # 高竞争与加 sleep 的对照
make sanitize     # ASan + UBSan
make tsan         # ThreadSanitizer（跳过 raw）
make clean
```

## 用法

```bash
./bin/counter -k all -t 10 -n 1000000       # 六种实现吞吐对比
./bin/counter -k raw -t 10 -n 200 -s        # 演示丢更新
./bin/counter -k atomic -p -t 8 -n 1000 -b 64  # 池驱动，每任务自增 64 次
./bin/counter -h
```

## 说明

- Linux 环境，C11；`asm` 实现仅支持 x86。
- `sanitize` / `tsan` 使用独立输出目录；TSan 需要关闭 ASLR（`setarch $(uname -m) -R`）。
