# word-count

流式的行数、单词数、字节数统计库，以及基于 `thread-pool` 的并行命令行工具。

## 功能

- 流式计数：`wc_counter` 可逐步喂入缓冲区，不要求整份文件在内存中
- 单文件、内存缓冲区、`FILE *` 统计接口
- 并行模式 `-j N`：大文件按分隔符对齐切分，小文件整份为一个任务，统一队列按任务大小降序提交
- 切分时按分隔符对齐，并通过 fd 配额避免 `RLIMIT_NOFILE` 不足时打开文件失败
- 并行与顺序模式输出逐字节一致

## 目录结构

```text
word-count/
├── include/wordcount.h     公开接口
├── src/wordcount.c         实现
├── src/main.c              命令行工具与并行调度
├── tests/                  单元测试与一致性检查
└── Makefile
```

## 接口

`include/wordcount.h` 提供 `wc_stat`、`wc_counter` 与以下函数：

- 流式：`wc_counter_reset` / `wc_counter_update` / `wc_counter_get`
- 整体：`wc_count_buffer` / `wc_count_stream` / `wc_count_file`
- 分段：`wc_align_chunk` / `wc_count_fd_range`
- 状态说明：`wc_status_string`

## 快速开始

```c
#include "wordcount.h"

wc_stat st;
if (wc_count_file("words.txt", &st) == WC_OK) {
    printf("%lu %lu %lu\n", st.lines, st.words, st.bytes);
}
```

流式输入：

```c
wc_counter c;
wc_counter_reset(&c);
wc_counter_update(&c, chunk, chunk_len);
wc_counter_get(&c, &st);
```

命令行示例：

```bash
./bin/word-count file.txt
./bin/word-count -j 4 logs/*.log
./bin/word-count -j 8 huge.log
```

## 设计要点

- 计数器只保留「上一个字节是否为单词字符」与累计值，可任意切块送入。
- 并行模式下，普通文件且大小 ≥ 2 MiB 时按分隔符对齐切分；切点落在词中时向后寻找分隔符。
- 所有任务进入同一个队列并按任务大小降序提交，输出按命令行参数顺序打印，与顺序模式一致。
- 分片打开的文件描述符数量受 `RLIMIT_NOFILE` 推导的配额限制，超出时退化为整文件任务。

## 构建

```bash
make            # 构建 libwordcount.a 与 bin/word-count
make test       # 单元测试
make check      # 与系统 wc、切分与 fd 限制等端到端检查
make bench      # 基准
make sanitize   # ASan + UBSan
make tsan       # ThreadSanitizer（需要 ../thread-pool）
make clean
```

## 用法

```bash
./bin/word-count [-j JOBS] [FILE...]

./bin/word-count file.txt
./bin/word-count -j 4 logs/*.log
./bin/word-count -j 8 huge.log
cat a.txt | ./bin/word-count
```

没有 `FILE` 参数时读标准输入；多个文件时末尾输出一行 `total`。

## 说明

- 仅普通文件且大小不小于 2 MiB、`-j >= 2` 时会切分单个文件；其余情况按文件粒度并行或顺序执行。
- 只有命令行驱动依赖 `thread-pool`，`libwordcount.a` 本身不依赖线程库。
