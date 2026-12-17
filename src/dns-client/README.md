# dns-client

基于 UDP 的 DNS 查询客户端，手写 DNS 报文构造与应答解析，并提供 C 库与命令行工具。

## 功能

- 构造 DNS 查询报文：头部、问题段与完整请求
- 解析应答：A 记录与 CNAME 链，支持压缩指针
- 解析边界检查：截断报文与非法压缩指针返回错误，不越界读取
- 查询参数化：目标地址、端口与超时可配置；校验事务 ID 与问题段后采纳应答
- 事务 ID 来自 `getrandom(2)`（失败时回退 `/dev/urandom`）
- 按 RFC 2181 §8 处理最高位为 1 的 TTL

## 目录结构

```text
dns-client/
├── include/dnsclient.h     公开接口
├── src/dnsclient.c         实现
├── src/main.c              命令行工具
├── testdata/               固定的应答字节样本
├── tests/                  报文、解析与回环查询测试
└── Makefile
```

## 接口

`include/dnsclient.h` 提供：

- 报文构造：`dns_create_header` / `dns_create_question` / `dns_build_request`
- 应答解析：`dns_parse_response` / `dns_items_free`
- 查询：`dns_client_query` / `dns_client_commit`

## 快速开始

```c
#include "dnsclient.h"

struct dns_item *items = NULL;
int count = 0;
int rc = dns_client_commit("example.com", &items, &count);
if (rc >= 0) {
    for (int i = 0; i < count; i++) {
        printf("%s -> %s (ttl %u)\n", items[i].domain, items[i].ip, items[i].ttl);
    }
    dns_items_free(items, count);
}
```

指定服务器与超时：

```c
rc = dns_client_query("example.com", "8.8.8.8", 53, 1500, &items, &count);
```

## 设计要点

- 请求与解析分离：`dns_build_request` 构造报文，`dns_parse_response` 只解析调用方给出的完整字节串。
- 解析器全程使用显式长度检查；压缩指针只能指向当前位置之前的数据。
- 查询总时间预算由调用方传入，超时返回 `DNS_ERR_TIMEOUT`；不匹配的应答会被丢弃并继续等待。
- 返回的 A 记录数组与字符串由 `dns_items_free` 释放。

## 构建

```bash
make            # 构建 libdnsclient.a 与 bin/dns-client
make test       # 报文构造、应答解析、回环查询测试（不依赖外网）
make check      # 命令行行为检查
make bench      # 查询耗时基准
make sanitize   # ASan + UBSan + LSan
make clean
```

## 用法

```bash
./bin/dns-client www.example.com
```

命令行使用默认服务器（`114.114.114.114:53`，超时 2000 ms）；库接口可指定服务器、端口与超时。

## 说明

- 仅支持 UDP 查询和 A / CNAME 应答，不处理 TCP 回退与 DNSSEC。
- 应答必须通过事务 ID 与问题段匹配检查，不匹配的报文会被丢弃并继续等待。
