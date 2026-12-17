# epoll-server

多端口监听的 epoll 服务端及其多连接压测客户端。

## 功能

- 服务端在 `port..port+99` 共 100 个端口上建立监听 socket，注册到同一个 epoll 实例
- 监听 fd 使用水平触发，接受的连接切换为非阻塞并以边缘触发注册
- 客户端在同一端口范围轮转建立连接并发送问候数据

## 目录结构

```text
epoll-server/
├── src/tcp_server.c             服务端实现与 main
├── src/mul_port_client_epoll.c  压测客户端实现与 main
├── tests/smoke.sh               命令行行为检查
└── Makefile                     构建两个可执行文件
```

## 构建

```bash
make            # 构建 bin/epoll-server 与 bin/mul-port-client
make test       # 离线行为检查
make sanitize   # ASan + UBSan
make clean
```

## 用法

```bash
./bin/epoll-server 9000                 # 监听 9000..9099
./bin/mul-port-client 127.0.0.1 9000    # 连接 9000..9099
```

## 设计要点

- 服务端先用 `listen` 建立 100 个监听 socket，再统一注册到同一个 epoll 实例；事件来源通过扫描监听 fd 数组区分。
- 监听 fd 使用水平触发，接受的连接切换为非阻塞并以边缘触发注册。
- 客户端在 `port..port+99` 上轮转连接并发送一行固定问候；两端端口范围必须一致。

## 说明

- 当前为两个单文件程序，尚未抽离为公共库接口。
- Linux 环境，依赖 epoll；客户端端口范围与服务端一致。
