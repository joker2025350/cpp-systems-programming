# cpp-systems-programming

一组面向 Linux 的 C11 系统编程模块：并发原语、线程池、网络客户端与服务端、数据处理工具。每个模块都有自己的构建目标、测试与文档。

## 特性

- 小型、职责单一的 C11 模块，提供静态库（`lib*.a`）与轻量命令行驱动
- 公共接口位于 `include/`，实现位于 `src/`，测试位于 `tests/`
- 每个模块有独立的 Makefile，提供 `test`、`check`、`sanitize`、`tsan`、`bench` 等目标
- 测试不依赖外网：使用固定输入、回环套接字与故障注入

## 模块

| 模块 | 说明 | 接口 |
|---|---|---|
| [`concurrent-lock`](src/concurrent-lock) | 共享计数器的多种实现：互斥锁、自旋锁、原子内建、x86 汇编与自适应锁，附线程与线程池两种驱动基准。 | `counter.h` |
| [`thread-pool`](src/thread-pool) | 固定大小线程池，FIFO 任务队列，支持优雅停机以及可选的背压与截止时间提交。 | `threadpool.h` |
| [`mysql-client`](src/mysql-client) | 轻量 MySQL 客户端库，支持缓冲与流式查询、参数绑定、预编译语句和 BLOB 辅助接口。 | `mysqlclient.h` |
| [`contact-list`](src/contact-list) | 基于双向链表与动态哈希索引的通讯录，文本格式可往返读写。 | `contacts.h` |
| [`word-count`](src/word-count) | 流式行数、单词数与字节数统计，附带基于 `thread-pool` 的并行驱动。 | `wordcount.h` |
| [`dns-client`](src/dns-client) | 基于 UDP 的 DNS 查询客户端，手写报文编码与应答解析。 | `dnsclient.h` |
| [`http-client`](src/http-client) | HTTP/1.1 GET 客户端，手写请求构造与应答收集。 | `httpclient.h` |
| [`tcp-server`](src/tcp-server) | 单线程 epoll 边缘触发 TCP 服务端。 | `tcpserver.h` |
| [`epoll-server`](src/epoll-server) | 多端口 epoll 服务端及其压测客户端（两个独立程序）。 | — |

大多数模块构建为静态库（`lib*.a`），命令行驱动只链接该库；`epoll-server` 目前仍是两个单文件程序。

## 目录结构

```text
.
├── src/          各模块源码、测试与 Makefile
├── docs/         跨模块设计说明与配图
├── Makefile      构建所有模块
├── CHANGELOG.md  按模块记录的版本级变更
└── LICENSE
```

## 快速开始

```bash
git clone https://github.com/joker2025350/cpp-systems-programming.git
cd cpp-systems-programming

make            # 构建所有模块
make test       # 运行测试
```

`mysql-client` 依赖 `libmysqlclient-dev`，未安装时可跳过该模块：

```bash
make SKIP=mysql-client
```

也可以单独构建某个模块（`cd src/word-count && make && make test`）。各模块 Makefile 还提供 `check`、`sanitize`、`tsan`、`bench` 等目标。

## 环境要求

- Linux 与支持 C11 的编译器（gcc 或 clang）
- pthread
- `libmysqlclient-dev`（仅 `mysql-client` 需要）
- x86 架构（仅 `concurrent-lock` 的汇编实现需要）

## 文档

各模块目录下的 `README.md` 提供功能介绍、接口说明、示例、构建方式与使用限制。`CHANGELOG.md` 记录版本级主要变更。

## 许可证

[MIT](LICENSE)
