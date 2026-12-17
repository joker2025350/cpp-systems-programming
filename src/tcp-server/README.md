# tcp-server

单线程的 epoll 边缘触发 TCP 服务端，提供可复用的网络封装库与命令行驱动。

## 功能

- 监听 fd 使用水平触发，已接受的连接切换为非阻塞并以 `EPOLLIN | EPOLLET` 注册
- 每次读事件循环 `recv` 到 `EAGAIN`，分段回调交付数据
- 区分对端关闭（EOF）、暂时读空（`AGAIN`）与真实错误
- 处理 `epoll_wait` 错误与 `EPOLLERR` / `EPOLLHUP`
- `accept` 与 `close` 的失败路径保留 `errno` 并清理描述符

## 目录结构

```text
tcp-server/
├── include/tcpserver.h     公开接口
├── src/tcpserver.c         实现
├── src/main.c              命令行驱动
├── tests/test_api.c        接口与监听链路检查
├── tests/test_loop.c       回环连接检查
├── tests/smoke.sh          命令行行为检查
└── Makefile
```

## 接口

`include/tcpserver.h` 提供：

- `tcp_server_socket` / `tcp_server_bind_any` / `tcp_server_listen`
- `tcp_server_epoll_create` / `tcp_server_epoll_add`
- `tcp_server_accept` / `tcp_server_read` / `tcp_server_drain`
- `tcp_server_set_nonblock` / `tcp_server_close`

常量：`TCP_SERVER_BUFFER_SIZE`、`TCP_SERVER_EPOLL_EVENTS`、`TCP_SERVER_BACKLOG`、
`TCP_SERVER_EOF`、`TCP_SERVER_AGAIN`；回调类型 `tcp_server_sink`。

## 快速开始

```c
#include "tcpserver.h"
#include <stdio.h>
#include <sys/epoll.h>

int main(void)
{
    int lfd = tcp_server_socket();
    if (tcp_server_bind_any(lfd, 9000) < 0) return 1;
    if (tcp_server_listen(lfd, TCP_SERVER_BACKLOG) < 0) return 1;

    int epfd = tcp_server_epoll_create();
    if (tcp_server_epoll_add(epfd, lfd, EPOLLIN) < 0) return 1;
    /* 在事件循环中 accept，并把返回的连接交给 tcp_server_drain */
    return 0;
}
```

## 设计要点

- 监听 fd 使用水平触发，避免同一批连接事件被只报告一次；已接受的连接使用 `EPOLLIN | EPOLLET` 并在 `accept` 内切换非阻塞。
- `tcp_server_drain` 循环读取到 `EAGAIN`，每段数据交给同一回调后立即返回，不在连接上缓存半包。
- `tcp_server_accept` 失败时保留 `errno`；已接受的 fd 若注册失败会被关闭。
- `tcp_server_close` 先从 epoll 集合删除再关闭，避免关闭后的 fd 号被复用时误删新连接。

## 构建

```bash
make            # 构建 libtcpserver.a 与 bin/tcp-server
make test       # 接口与回环测试
make check      # 命令行行为检查
make sanitize   # ASan + UBSan
make clean
```

## 用法

```bash
./bin/tcp-server 9000
```

监听 `INADDR_ANY:9000`，每收到一段数据按长度打印到标准输出。

## 说明

- 仅支持 Linux / epoll；服务端为单线程。
- 每个连接不保存额外状态，适合作为基础事件循环组件使用。
- 退出码：参数错误 255、绑定失败 2、监听失败 3、epoll 注册失败 4、
  `epoll_wait` 失败 5。
