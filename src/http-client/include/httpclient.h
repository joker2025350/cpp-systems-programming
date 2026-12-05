/*
 * httpclient.h —— http-client 模块的对外接口
 *
 * 三个函数，对应一次 HTTP GET 的三个阶段：
 *
 *   域名解析   http_host_to_ip     主机名 -> 点分十进制 IPv4 字符串（A 记录）
 *   连接建立   http_create_socket  建一条到 ip:80 的 TCP 连接，切成非阻塞
 *   请求与应答 http_send_request   发一个 GET，把应答字节原样收回
 *
 * 2026-12-05 从单文件程序拆出。三个函数体一行未改（逐行沿用 2026-11-24 入库的那份，
 * 原始素材 D:\7. http客户端请求\code\httprequest.c），只做了三件与行为无关的事：
 *
 *   1. 链接属性从 static 改成外部链接，函数体与签名照搬；
 *   2. `host_to_ip` 改名 `http_host_to_ip`。C 只有一层全局命名空间，外部符号必须
 *      带模块前缀——留着 `host_to_ip` 这种通用名，与任何别处的同名函数在链接期
 *      冲突，而报错点会落在调用方，不在本模块；
 *   3. `main` 搬到 `src/main.c`，只链接 `libhttpclient.a`。驱动不重复编译模块源码，
 *      于是"库能被独立链接"每构建一次就被验证一次。
 *
 * 接口为什么这么薄：这一天只做"拆"，不做"改"。报文拼接与应答收集此刻都还在
 * `http_send_request` 内部（分别是一行 `sprintf` 和一个 `while` 循环），中间没有
 * 可单独调用的入口，所以**请求字节与收尾行为仍然无法离线断言**。把它们各自暴露成
 * 函数是 2026-12-06 的事，见 README 第 9 节；README 第 8 节是 15 条已知缺陷，
 * 下面每个函数各标注它牵涉哪几条。
 *
 * 调用约定三条，全部是对当前实现的描述，不是设计目标：
 *
 *   - 失败表示不统一。`http_host_to_ip` 用 `NULL`，`http_create_socket` 用 `-1`；
 *     而 `http_send_request` **失败时也返回一块指针**（可能为 NULL），因为它的
 *     返回值同时承担"缓冲区"与"应答字节"两个角色，调用方无从判断成功与否。
 *   - `http_send_request` 返回的那块堆内存由调用方 `free`；socket 从不关闭，
 *     每次调用泄漏一个描述符（第 10 条）。
 *   - 三个函数都不可重入。`http_host_to_ip` 依赖 `gethostbyname` 与 `inet_ntoa`
 *     的静态缓冲区（第 14 条）：同一线程里连着调两次，第一次拿到的字符串会被
 *     第二次覆盖；跨线程并发调用则连缓冲区本身都没有保护。
 */

#ifndef HTTPCLIENT_H
#define HTTPCLIENT_H

/* 把主机名解析成点分十进制 IPv4 字符串，例如 "example.com" -> "1.2.3.4"。 */
/*
 * 实现是 `gethostbyname` + `inet_ntoa`：前者是 gethostbyname(3) 意义上的
 * "按名字查 IPv4 地址"，只认 A 记录；后者把 32 位地址写成 "a.b.c.d"。
 *
 * 返回：成功时指向**静态存储**的字符串，下一次调用任何 gethostbyname / inet_ntoa
 * 都会覆盖它；解析失败返回 NULL。
 *
 * 缺陷：返回 NULL 时调用方不做检查，直接把 NULL 传给 http_create_socket，
 * 落到 inet_addr(NULL) 上崩溃（第 2 条，已实测）。另外只取 h_addr_list[0]，
 * 多地址的主机名不会回退到第二个（第 15 条），也不看 h_addrtype 是否为 AF_INET。
 */
char *http_host_to_ip(const char *hostname);

/*
 * 建一条到 ip:80 的 TCP 连接，成功后把文件状态标志设成 O_NONBLOCK 并返回描述符。
 *
 * 形参没有 const，是照搬原文的签名：函数体只读它（`inet_addr` 的形参本就是
 * const char *）。改 const 属于接下来"换成 inet_pton"那一步，单独做。
 *
 * 缺陷：socket() 的返回值不检查，失败时 -1 被当描述符继续用（第 1 条）；
 * connect() 失败的分支不关描述符（第 10 条）；connect 是阻塞的，没有超时（第 9 条）；
 * fcntl 用 F_SETFL 覆盖整个标志字而不是先 F_GETFL 再按位或（第 6 条）。
 */
int http_create_socket(char *ip);

/*
 * 向 hostname:80 发一个 GET resource 请求，把应答字节原样收进一块堆内存返回。
 *
 * 拼出来的请求（逐字节）：
 *     GET <resource> HTTP/1.1\r\nHost: <hostname>\r\nConnection: close\r\n\r\n
 * 应答不做任何解析：状态行、头部、chunked 编码一概不处理（第 13 条）。
 *
 * 返回：调用方负责 free。失败时也返回指针，见文件头"调用约定"第一条。
 *
 * 缺陷：sprintf 拼请求没有长度上界，两个 %s 直接来自命令行（第 3 条）；
 * recv 返回 -1 时仍走"追加"分支，realloc(p, 0) 返回 NULL 之后 strncat 写它
 * （第 4 条，已实测崩）；初值 malloc(sizeof(int)) 与"存空字符串"的用途不匹配
 * （第 5 条）；send 的返回值不检查，短写会丢字节（第 11 条）；select 的 timeval
 * 与 fd_set 在循环里不重建（第 7、8 条）。
 */
char *http_send_request(const char *hostname, const char *resource);

#endif /* HTTPCLIENT_H */
