# http-client

手写 HTTP/1.1 请求并取回原始应答的 C 库与命令行工具。

## 功能

- 构造 HTTP/1.1 GET 请求：请求行、`Host`、`Connection: close`
- 解析域名并建立 TCP 连接
- 响应收集：支持非阻塞 fd、`select` 等待与空闲超时
- 写请求循环处理短写与 `EAGAIN`，使用整次调用的时间预算
- 按容量构造请求，缓冲区不足时返回错误且不留下半截内容

## 目录结构

```text
http-client/
├── include/httpclient.h    公开接口
├── src/httpclient.c        实现
├── src/main.c              命令行工具
├── tests/                  请求字节、套接字、超时与写循环测试
└── Makefile
```

## 接口

`include/httpclient.h` 提供：

- `http_host_to_ip` / `http_create_socket`
- `http_set_nonblock`
- `http_send_all`
- `http_build_request` / `http_collect_response`
- `http_send_request`

## 快速开始

```c
#include "httpclient.h"
#include <stdio.h>
#include <stdlib.h>

char *response = http_send_request("example.com", "/");
if (response != NULL) {
    fputs(response, stdout);
    free(response);
}
```

或直接使用命令行：

```bash
./bin/http-client example.com /
```

## 设计要点

- `http_build_request` 接收输出缓冲区容量，缓冲区不足时返回 -1 且不修改缓冲区。
- `http_send_all` 在一次调用内使用统一时间预算，处理短写与 `EAGAIN`。
- `http_collect_response` 将连接切换为非阻塞并用 `select` 等待；等待超时是空闲超时，不是整次调用预算。
- `http_host_to_ip` 返回静态缓冲区中的字符串，不可重入；多线程场景应避免并发调用。

## 构建

```bash
make            # 构建 libhttpclient.a 与 bin/http-client
make test       # 单元测试（不依赖外网）
make check      # 命令行行为检查
make bench      # 基准
make sanitize   # ASan + UBSan
make clean
```

## 用法

```bash
./bin/http-client <host> <path>
./bin/http-client example.com /
```

## 说明

- 仅实现 HTTP/1.1 GET，不解析响应头与响应体，返回答复的原始字节。
- 不支持 HTTPS。
- `http_collect_response` 依赖对端在响应结束后关闭连接（`Connection: close`）。
