/*
 * httpclient.h —— http-client 模块的对外接口
 *
 * 七个函数。前三个对应一次 HTTP GET 的三个阶段，接下来三个是其中的步骤被
 * 单独暴露出来的形态（2026-12-06 两个、2026-12-10 一个、2026-12-12 一个）：
 *
 *   域名解析   http_host_to_ip       主机名 -> 点分十进制 IPv4 字符串（A 记录）
 *   连接建立   http_create_socket    建一条到 ip:80 的 TCP 连接，切成非阻塞
 *   请求与应答 http_send_request     发一个 GET，把应答字节原样收回
 *   拼请求     http_build_request    host + resource -> 请求字节（带长度上界）
 *   写满一个   http_send_all         (buf, len) -> 全部写进描述符（短写续写）
 *   收应答     http_collect_response 描述符 -> 应答字节 + 长度
 *   设非阻塞   http_set_nonblock     描述符 -> 原有标志 | O_NONBLOCK
 *
 * 为什么后四个要单独存在：`http_send_request` 要连真实网络才有输入，用例控制不了
 * 它收到什么、发出什么。把"拼"、"写"、"收"各自变成一个步骤之后，请求字节可以
 * 与手写字面量逐字节比对，写出与收尾行为可以用回环对端喂定长字节来断言——都不
 * 需要外网。`http_send_all`（2026-12-12）还多一层：它的靶子要一个"接收窗口小到
 * 一次写不完"的对端，那只有独立的入口才能构造。
 *
 * 为什么 2026-12-10 又多一个：`fcntl(fd, F_SETFL, O_NONBLOCK)` 的错法是"覆盖整个
 * 标志字"，而覆盖与按位或在"刚建的 socket"上得到的标志字一模一样——没有观测面。
 * 提成独立函数之后，用例可以把一个**已经带着 O_APPEND** 的普通文件交进来，检查
 * 别的位有没有被抹掉（tests/test_flags.c）。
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
 * 接口为什么这么薄：2026-12-05 那一天只做"拆"，不做"改"。报文拼接与应答收集
 * 当时都还在 `http_send_request` 内部（分别是一行 `sprintf` 和一个 `while` 循环）。
 * 2026-12-06 把它们各自提成函数，于是"请求拼得对不对"与"应答收得对不对"第一次
 * 有了能被用例断言的入口；README 第 8 节是 16 条已知缺陷，下面每个函数各标注它
 * 牵涉哪几条。
 *
 * 调用约定四条，全部是对当前实现的描述，不是设计目标：
 *
 *   - 失败表示不统一。`http_host_to_ip` 用 `NULL`，`http_create_socket` 用 `-1`，
 *     `http_build_request` 与 `http_collect_response` 用 `-1` 加一份明确的出参，
 *     `http_send_all` 用 `-1` 加 `errno`（它没有出参要清）；
 *     而 `http_send_request` **失败时也返回指针**（现在失败是 NULL，成功也仍可能
 *     是一块内容为空的缓冲区），因为它的返回值同时承担"缓冲区"与"应答字节"两个
 *     角色，调用方只看返回值分不清"对端什么都没回"和"发送失败"。
 *   - `http_send_request` 返回的那块堆内存由调用方 `free`；描述符在本函数内部关闭，
 *     失败路径同样关闭（第 10 条，2026-12-08 关闭）。
 *   - 三个解析/发送函数都不可重入。`http_host_to_ip` 依赖 `gethostbyname` 与
 *     `inet_ntoa` 的静态缓冲区（第 14 条）：同一线程里连着调两次，第一次拿到的
 *     字符串会被第二次覆盖；跨线程并发调用则连缓冲区本身都没有保护。
 *     `http_build_request`、`http_send_all` 与 `http_collect_response` 不碰任何
 *     静态存储，可重入。
 */

#ifndef HTTPCLIENT_H
#define HTTPCLIENT_H

#include <stddef.h>

/* 把主机名解析成点分十进制 IPv4 字符串，例如 "example.com" -> "1.2.3.4"。 */
/*
 * 实现是 `gethostbyname` + `inet_ntoa`：前者是 gethostbyname(3) 意义上的
 * "按名字查 IPv4 地址"，只认 A 记录；后者把 32 位地址写成 "a.b.c.d"。
 *
 * 返回：成功时指向**静态存储**的字符串，下一次调用任何 gethostbyname / inet_ntoa
 * 都会覆盖它；解析失败返回 NULL，hostname 为 NULL 也返回 NULL（2026-12-07 起，
 * 不再把 NULL 交给 gethostbyname）。
 *
 * 缺陷：只取 h_addr_list[0]，多地址的主机名不会回退到第二个（第 15 条），
 * 也不看 h_addrtype 是否为 AF_INET。第 2 条（NULL 一路传到 inet_addr）2026-12-07
 * 已关闭——三个入口各自在解引用之前拦住，见 README 第 7 节。
 */
char *http_host_to_ip(const char *hostname);

/*
 * 建一条到 ip:80 的 TCP 连接，成功后把文件状态标志设成 O_NONBLOCK 并返回描述符。
 * 成功时描述符归调用方，由调用方 `close`；失败时函数内部已经关过，调用方不必管。
 *
 * 形参没有 const，是照搬原文的签名：函数体只读它（`inet_addr` 的形参本就是
 * const char *）。改 const 与"换成 inet_pton"是同一批工作，还没做。
 *
 * ip 为 NULL 时返回 -1（2026-12-07 起）。这是第 2 条的解引用点：POSIX 对 `inet_addr`
 * 的规定是形参为"标准点分十进制形式的字符串"，NULL 连字符串都不是。
 *
 * 失败一律返回 -1 并保留 `errno`（2026-12-08 起，第 1 条与第 10 条的一半）：`socket()`
 * 失败时不再把 -1 交给 `connect`，`connect()` 失败时描述符在这里关掉——关之前存一次
 * `errno`、关之后写回，因为 POSIX 允许 `close` 失败时改写它。2026-12-10 起，
 * "切成非阻塞"这一步失败也走同一个出口（关描述符、保留 `errno`）。
 *
 * 缺陷：connect 是阻塞的，没有超时（第 9 条）。第 6 条（`fcntl` 覆盖标志字与不检查
 * 返回值）2026-12-10 已关闭，改法见下面的 `http_set_nonblock`。
 */
int http_create_socket(char *ip);

/*
 * 把描述符的文件状态标志设成"它原有的标志 | O_NONBLOCK"。成功返回 0；
 * 失败返回 -1 并保留 `errno`（`fcntl` 的 F_GETFL / F_SETFL 失败时置位）。
 *
 * 为什么不直接 `fcntl(fd, F_SETFL, O_NONBLOCK)`：POSIX 规定 F_SETFL 是把文件状态
 * 标志**设为**第三个参数的值，不是按位或——那样的调用会把此前生效的 O_ASYNC、
 * O_DIRECT 等位一并清掉。本函数先 F_GETFL 取回现有的标志字，按位或上 O_NONBLOCK
 * 再写回，于是"别的位"与调用之前的取值无关，不会被抹掉（第 6 条，2026-12-10）。
 *
 * 对任何描述符都成立：socket 上 O_NONBLOCK 真正生效；普通文件上内核接受该标志但
 * 读写行为不变（普通文件的 `read` 不会返回 EAGAIN）。因此它既被 `http_create_socket`
 * 使用，也能被用例拿普通文件验证"原有标志位有没有丢"——那是这一条唯一能断言的差别
 * （tests/test_flags.c）。
 */
int http_set_nonblock(int fd);

/*
 * 把 buf 里的 len 个字节全部写进 fd：短写就接着写，直到写完或预算耗尽。
 * 成功返回 0；失败返回 -1 并保留 `errno`（2026-12-12，第 11 条）。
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
 * 缺陷：没有屏蔽 `SIGPIPE`。对端已经关闭时 `send` 会先投递 `SIGPIPE`，默认动作
 * 是终止进程，本函数根本走不到返回 -1（第 17 条，2026-12-12 新记，未修）。
 */
int http_send_all(int fd, const void *buf, size_t len, int timeout_ms);

/*
 * 把一次 GET 的请求字节写进 out。不碰 socket、不碰网络、不分配内存。
 *
 * 写出来的字节（逐字节，2026-12-05 回环抓包核对过，12-06 起由用例钉住）：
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
 * `sockfd` / `fdread` / `tv`（第 3 条，入库时已记录）。有了上界，"超长"变成
 * 一个可断言的返回值，缺陷 3 随之关闭。
 *
 * 前提条件：hostname 与 resource 都是以 NUL 结尾的有效字符串（可以为空串）。
 * 传 NULL 返回 -1，但这不是"上游没检查"的替代品——本函数与名字解析之间隔着
 * `http_send_request`，那一层自己也要拦（第 2 条，2026-12-07 已关闭）。
 */
int http_build_request(const char *hostname, const char *resource,
                       char *out, size_t cap);

/*
 * 从 fd 读到对端关闭为止，把收到的字节拼成以 NUL 结尾的字符串。
 *
 * 结束条件三个，返回码把三者分开（2026-12-11 起，第 16 条关闭）：`recv` 返回 0
 * （对端关闭，请求里的 Connection: close 保证了它一定会发生）与 `select` 等满 5 秒
 * （空闲超时）都返回 0，区别只在已经收到的字节数上；`select` 出错返回 -1。
 * 所以它**不解析应答**：没有状态行、没有头部、不认 Content-Length、不认 chunked
 * （第 13 条）。
 *
 * 5 秒的含义是**相邻两次数据之间**最长等多久（空闲超时），不是整次调用的总预算：
 * 2026-12-10 起 timeval 每轮重建，对端只要在 5 秒内再送一个字节，就一直收下去，
 * 于是整次调用的时长没有上界。2026-12-10 之前那份 timeval 被 Linux 改成"剩余时间"
 * 之后继续复用，几轮下来归零，退化成纯轮询（第 7 条）。
 *
 * 成功返回 0，*out_buf 指向调用方要 `free` 的缓冲区，*out_len 是字节数
 * （实现取的是 strlen，所以应答正文里出现 \0 会让长度偏短，同一批的第 13 条）。
 * 失败返回 -1，*out_buf 置 NULL、*out_len 置 0。
 *
 * 失败有四种来源：初始分配失败、`recv` 返回 -1（ECONNRESET 等）、追加时 realloc
 * 失败、`select` 返回 -1 且 `errno != EINTR`（EBADF / EINVAL / ENOMEM），此时
 * `errno` 由本函数保留，已经收到的前缀被丢弃——"读到一半出错"不伪装成"读完了"。
 * **EINTR 不算失败**：POSIX 允许 `select` 被信号处理函数打断并返回 -1，含义是
 * "数据状态没有变化"，本函数重来一轮，且这次打断不消耗空闲预算（信号不是数据）。
 * 代价是信号不断时总时长同样没有上界。
 *
 * 缺陷（照旧留在实现里，逐条修）：收应答是 O(n²)，每轮 strlen + strncat 都从头
 * 扫一遍已收的字节（README 第 6 节）。第 7、8 条（timeval 复用、fd_set 不重建）
 * 2026-12-10 已关闭，第 16 条（`select` 的 -1 与 0 不区分）2026-12-11 已关闭。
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
 * 返回：调用方负责 free；失败返回 NULL。名字解析失败（第 2 条）、连接建立失败
 * （第 1 条，2026-12-08 关闭）、拼请求装不下（第 3 条）、写出失败或超预算
 * （第 11 条，2026-12-12 关闭）都在这里表达成 NULL。描述符在返回之前关闭，
 * 成功与失败都一样（第 10 条，2026-12-08 关闭）。
 *
 * 写入阶段的上限是 5 秒（`SEND_TIMEOUT_MS`），整次调用因此有了一个上界；
 * `connect` 仍然没有超时（第 9 条），那一段按 TCP 的重传表退避。
 */
char *http_send_request(const char *hostname, const char *resource);

#endif /* HTTPCLIENT_H */
