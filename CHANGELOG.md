# 更新记录

按模块记录主要变更。

## concurrent-lock

- 1.2.0 — 六种计数器实现（`raw`、`mutex`、`spin`、`atomic`、`asm`、`adaptive`）；
  线程驱动与 `thread-pool` 池驱动基准；自适应自旋阈值扫描。

## thread-pool

- 1.4.0 — 固定大小线程池与 FIFO 队列；有界队列、阻塞提交与绝对截止时间；
  带截止时间的屏障等待；带看门狗与自检的压力检查。

## contact-list

- 1.4.0 — 双向链表与动态哈希索引（扩容/缩容）、可复现种子哈希、
  按字节序排序与原子文件保存。

## word-count

- 1.1.0 — 流式行/词/字节统计；基于 `thread-pool` 的 `-j` 并行驱动；
  按分隔符对齐切分与基于 `RLIMIT_NOFILE` 的文件描述符配额。

## mysql-client

- 缓冲与流式查询、类型化参数绑定、可复用语句对象、BLOB 与文件辅助接口、
  MySQL 错误号与 SQLSTATE 访问。

## dns-client

- 公共头文件与静态库；带边界检查的应答解析；可配置服务器、端口与超时；
  按事务 ID 与问题段匹配应答；`getrandom(2)` 事务 ID；RFC 2181 §8 TTL 处理。

## http-client

- 公共头文件与静态库；带容量限制的请求构造；非阻塞套接字与空闲超时；
  带截止时间的短写循环；原始应答收集。

## tcp-server

- 公共头文件与静态库；边缘触发 epoll 连接；读到 `EAGAIN` 的 drain 回调；
  接受的 fd 自动切换非阻塞；`accept` 与 `close` 的错误处理约定；
  `EPOLLERR` / `EPOLLHUP` 处理。

## epoll-server

- 多端口 epoll 服务端与压测客户端，两个独立的单文件程序。
