#ifndef HTTPCLIENT_H
#define HTTPCLIENT_H

#include <stddef.h>

/* 把主机名解析成点分十进制 IPv4 字符串，例如 "example.com" -> "1.2.3.4"。 */
/*
 * 实现是 `gethostbyname` + `inet_ntoa`：前者是 gethostbyname(3) 意义上的
 * "按名字查 IPv4 地址"，只认 A 记录；后者把 32 位地址写成 "a.b.c.d"。
 *
 * 返回：成功时指向**静态存储**的字符串，下一次调用任何 gethostbyname / inet_ntoa
 * 不再把 NULL 交给 gethostbyname）。
 *
 */
char *http_host_to_ip(const char *hostname);

/*
 * 建一条到 ip:80 的 TCP 连接，成功后把文件状态标志设成 O_NONBLOCK 并返回描述符。
 * 成功时描述符归调用方，由调用方 `close`；失败时函数内部已经关过，调用方不必管。
 *
 * const char *）。改 const 与"换成 inet_pton"是同一批工作，还没做。
 *
 * 的规定是形参为"标准点分十进制形式的字符串"，NULL 连字符串都不是。
 *
 * "切成非阻塞"这一步失败也走同一个出口（关描述符、保留 `errno`）。
 *
 */
int http_create_socket(char *ip);

/*
 * 把描述符的文件状态标志设成"它原有的标志 | O_NONBLOCK"。成功返回 0；
 * 失败返回 -1 并保留 `errno`（`fcntl` 的 F_GETFL / F_SETFL 失败时置位）。
 *
 * 为什么不直接 `fcntl(fd, F_SETFL, O_NONBLOCK)`：POSIX 规定 F_SETFL 是把文件状态
 * 标志**设为**第三个参数的值，不是按位或——那样的调用会把此前生效的 O_ASYNC、
 * O_DIRECT 等位一并清掉。本函数先 F_GETFL 取回现有的标志字，按位或上 O_NONBLOCK
 *
 * 对任何描述符都成立：socket 上 O_NONBLOCK 真正生效；普通文件上内核接受该标志但
 * 读写行为不变（普通文件的 `read` 不会返回 EAGAIN）。因此它既被 `http_create_socket`
 * 使用，也能被用例拿普通文件验证"原有标志位有没有丢"——那是这一条唯一能断言的差别
 * （tests/test_flags.c）。
 */
int http_set_nonblock(int fd);

/*
 * 把 buf 里的 len 个字节全部写进 fd：短写就接着写，直到写完或预算耗尽。
 *
 * **为什么需要它。** POSIX 对 `send` 的规定是成功时返回实际写出的字节数，允许
 * **短写**——返回 0 到 len 之间的任意值。原来那一行只调一次 `send` 且丢掉返回值，
 * 写出多少算多少，剩下的字节无声消失，对端收到的是半个请求行或残缺的头部。
 * `send` 只保证"写进内核缓冲"，不保证"对端收到"，更不保证"一次写完"。
 *
 * **短写之后为什么要等。** `http_create_socket` 交出来的描述符是 `O_NONBLOCK` 的，
 * 缓冲满时 `send` 不阻塞，而是返回 -1 并置 `EAGAIN`；本函数用 `select` 等它可写
 * 再续写。等的是"内核腾出空间"，与"对端收到了"隔着一段网络，两件事不能混。
 *
 * **timeout_ms 是整次调用的上限**，不是每一轮的上限：要写的字节数在入口处已知，
 * 总时长可以也应该有上界。`<= 0` 表示不设上限（只在 `select` 里无限等可写）。
 * 这一点与下面的 `http_collect_response` 不同——那边的 5 秒管的是"相邻两次数据
 * 之间最长等多久"，整次调用没有上界，因为对端可能是一个很慢的流。
 *
 * 失败原因三种：`send` 的非 `EAGAIN` 错误（ECONNRESET / EBADF 等）、`select` 的
 * 真出错（EBADF / EINVAL / ENOMEM），都原样保留 `errno`；预算耗尽时置
 * `ETIMEDOUT`——这不是哪个系统调用给的码，`send` 本身没有超时概念（设
 * `SO_SNDTIMEO` 时 Linux 报的是 `EAGAIN`），"我等够了"必须由本函数自己表达。
 * `EINTR` 不算失败：POSIX 允许阻塞接口被信号打断并返回 -1，本函数重来一次，
 * 且**不重置预算**（预算按墙上时钟算，信号不延长它）。
 *
 */
int http_send_all(int fd, const void *buf, size_t len, int timeout_ms);

/*
 * 把一次 GET 的请求字节写进 out。不碰 socket、不碰网络、不分配内存。
 *
 *     GET <resource> HTTP/1.1\r\n
 *     Host: <hostname>\r\n
 *     Connection: close\r\n
 *     \r\n
 *     \r\n              ← 格式串 "%s\r\n" 碰上自带 \r\n 的宏，多一个空行
 *
 * cap 是 out 的容量，单位字节，**含结尾的 NUL**。返回写出的字节数（不含 NUL）；
 * 装不下返回 -1，并且一个字节都不往 out 里写——这样调用方可以先拿一个小缓冲区
 * 试探长度，失败后 out 里的旧内容也不会被半截请求污染。
 *
 * 为什么形参里有 cap：原来那行 `sprintf` 写的是 4096 字节的栈数组，两个 %s 直接
 * 来自命令行，超长就按 C11 6.5.2.1p2 是未定义行为，实际表现是覆盖同一栈帧里的
 *
 * 前提条件：hostname 与 resource 都是以 NUL 结尾的有效字符串（可以为空串）。
 * 传 NULL 返回 -1，但这不是"上游没检查"的替代品——本函数与名字解析之间隔着
 */
int http_build_request(const char *hostname, const char *resource,
                       char *out, size_t cap);

/*
 * 从 fd 读到对端关闭为止，把收到的字节拼成以 NUL 结尾的字符串。
 *
 * （对端关闭，请求里的 Connection: close 保证了它一定会发生）与 `select` 等满 5 秒
 * （空闲超时）都返回 0，区别只在已经收到的字节数上；`select` 出错返回 -1。
 * 所以它**不解析应答**：没有状态行、没有头部、不认 Content-Length、不认 chunked
 *
 * 5 秒的含义是**相邻两次数据之间**最长等多久（空闲超时），不是整次调用的总预算：
 *
 * 成功返回 0，*out_buf 指向调用方要 `free` 的缓冲区，*out_len 是字节数
 * 失败返回 -1，*out_buf 置 NULL、*out_len 置 0。
 *
 * 失败、`select` 返回 -1 且 `errno != EINTR`（EBADF / EINVAL / ENOMEM），此时
 * `errno` 由本函数保留，已经收到的前缀被丢弃——"读到一半出错"不伪装成"读完了"。
 * **EINTR 不算失败**：POSIX 允许 `select` 被信号处理函数打断并返回 -1，含义是
 * "数据状态没有变化"，本函数重来一轮，且这次打断不消耗空闲预算（信号不是数据）。
 * 代价是信号不断时总时长同样没有上界。
 *
 */
int http_collect_response(int fd, char **out_buf, size_t *out_len);

/*
 * 向 hostname:80 发一个 GET resource 请求，把应答字节原样收进一块堆内存返回。
 *
 * 现在是四步的组合：`http_host_to_ip` → `http_create_socket` →
 * `http_build_request` + `http_send_all` → `http_collect_response`。拼、写、收的
 * 逻辑都不再在这个函数里，"发一个请求"因此没有第一手的行为可断言——它的价值只在
 * 于把这四步串起来，用例要断言的东西在另外四个函数上。
 *
 *
 * 写入阶段的上限是 5 秒（`SEND_TIMEOUT_MS`），整次调用因此有了一个上界；
 */
char *http_send_request(const char *hostname, const char *resource);

#endif /* HTTPCLIENT_H */
