#ifndef TCPSERVER_H
#define TCPSERVER_H

/* size_t：tcp_server_read 的容量形参用。调用方拿 sizeof(buffer) 直接传进来，
 * 与 recv 的第三个形参同类型，中间不会有一次隐式窄化。 */
#include <stddef.h>

/* uint32_t：事件掩码用。struct epoll_event 的 events 成员就是 uint32_t
 * （<sys/epoll.h>），用同一个类型接住，避免在 32 位平台上 unsigned long
 * 与 uint32_t 宽度不同的那次转换。 */
#include <stdint.h>

/* 一次 recv 的上限，也是驱动里栈上中转缓冲区的大小（1024 字节）。
 * 循环取到空，65536 字节分成 64 段取完。它限制的是"每段多长"。 */
#define TCP_SERVER_BUFFER_SIZE	1024

/* epoll_wait 单次最多返回多少个事件。**它不是连接数上限**——真实上限是
 * 很容易被读成同一件事。 */
#define TCP_SERVER_EPOLL_EVENTS	1024

/* listen 的第二个参数：已完成三次握手、等待 accept 取走的连接队列长度。
 * Linux 上实际取 min(backlog, net.core.somaxconn)（listen(2) 的 NOTES 一节）。
  */
#define TCP_SERVER_BACKLOG	5

/* tcp_server_drain 的返回值。它不是一个系统调用的原值，所以必须在此定义：
 *
 *   TCP_SERVER_EOF    对端发了 FIN（recv 返回 0）。这一侧的读方向结束，
 *                     但写方向仍然可用（RFC 9293 §3.5 允许半关闭）。
 *   TCP_SERVER_AGAIN  接收缓冲区已经空了（recv 返回 EAGAIN）。这不是错误，
 *                     连接可以继续用：下一次数据到达时会再有一次事件。
 *   -1                真错误（ECONNRESET / ENOTCONN 等），errno 由 recv 置好、
 *                     本函数不改写。EINTR 不算错误，内部重试。
 *
 * 为什么 EOF 取 0：它要与 recv 的返回值语义对齐（0 = FIN），这样调用方
 * 从 tcp_server_read 换到 tcp_server_drain 时，"0 是断开"这条判断不用改。
 * AGAIN 取 1 是因为在"非阻塞 + 读到空"这个语境里它才是正常结束，
 * 但 0 已经被 EOF 占用。 */
#define TCP_SERVER_EOF		0
#define TCP_SERVER_AGAIN	1

/* 收到一段字节时的交付方式。drain 每从内核取出一段就同步调用一次，
 * 交出去了，调用方不需要（也不允许）保存这个指针。
 *
 * 用回调而不是"返回整个缓冲区"的原因：一次状态变化对应的字节数可能超过
 * 缓冲区是把问题推给上游；流式交付则与容量无关。
 *
 * len > 0 恒成立（drain 不会用 0 长度调用它），buf 不以 NUL 结尾。 */
typedef void (*tcp_server_sink)(void *ctx, const char *buf, size_t len);

/* 建立一个 AF_INET / SOCK_STREAM 的 socket。返回 fd，失败返回 -1。
 * 原始行为搬到这里，没有替调用方加检查。 */
int tcp_server_socket(void);

/* 把 fd 绑定到 INADDR_ANY 的 port 端口（主机序入参）。返回 bind 的结果，失败 -1。
 *
 * port 是 int 而不是 uint16_t，这是刻意保留的：htons 的原型要 uint16_t，
 * 传进来 70000 会被静默截成 4464，传 -1 会被截成 65535，两者都不报错
 * 截断、看起来"修好了"，实际只是把同一个截断挪到了调用处。 */
int tcp_server_bind_any(int fd, int port);

/* listen。返回 listen 的结果，失败 -1。 */
int tcp_server_listen(int fd, int backlog);

/*
 * 只被内核检查"是否大于 0"，不再决定内部表的大小。返回 epfd，失败 -1。 */
int tcp_server_epoll_create(void);

/* 把 fd 以 events 掩码加入 epoll 实例。返回 epoll_ctl 的结果。
 * 失败时 fd 没有进集合，此后永远收不到事件——原代码不看这个返回值，
  */
int tcp_server_epoll_add(int epfd, int fd, uint32_t events);

/* 接受一个连接，切成非阻塞，并按 EPOLLIN | EPOLLET 注册进 epfd。
 *
 *   >= 0  新连接的 fd，已带 O_NONBLOCK，已在 epfd 里按 EPOLLIN | EPOLLET 注册。
 *   -1    失败，errno 说明是哪一步：
 *           · accept 自身失败——EMFILE / ENFILE（进程或系统的描述符耗尽）、
 *             ECONNABORTED（握手中被对端复位）、EINTR（被信号打断）、
 *             EBADF / EINVAL（监听 fd 无效）。此时没有新 fd，也什么都没注册；
 *           · accept 成功但 set_nonblock 或 epoll_ctl(ADD) 失败——errno 是
 *             fcntl 或 epoll_ctl 的原因（EINVAL、ENOMEM、ENOSPC、EBADF...）。
 *             此时库已经把刚 accept 到的 fd 关掉，不会漏描述符、也不会留下
 *             "没注册的连接"。调用方在 EMFILE / ENFILE 上应该退避而不是立刻
 *             重试：监听 fd 仍处于可读状态，马上重试会 100% 占满 CPU。 */
int tcp_server_accept(int listen_fd, int epfd);

/* 从 fd 读一次，最多 cap 字节，返回 recv 的原值：>0 是读到的字节数，
 * 0 是对端发了 FIN，-1 是出错（看 errno；EAGAIN 表示"暂时没数据"，
 * 对非阻塞 fd 是常态而不是错误）。
 *
 * 本函数不追加终止符，buffer 的内容就是内核交给你的那些字节。
 * 库不做这件事是因为"补 NUL"属于调用方的输出格式，不属于传输。
  */
int tcp_server_read(int fd, char *buf, size_t cap);

/* 读到接收缓冲区空为止，每段字节同步交给 sink。
 *
 * TCP_SERVER_EOF / TCP_SERVER_AGAIN / -1，含义见上面两个宏的注释。
 * EINTR 在内部重试，不交给调用方——POSIX 的 signal(7) 把 EINTR 定义为
 * "被信号打断，重试即可"，对一次读循环来说它不是状态。
 *
 * buf/cap 是内部取数的缓冲区，容量与"一次读多少字节"无关：65536 字节会
 * 被分成 cap 大小的若干段逐段交付。cap 必须 > 0，否则返回 -1 并置 EINVAL。
 * sink 可以传 NULL（只累计字节数，便于用例断言），此时 *total 仍会被填。
 * total 可以为 NULL。*total 是本次调用交付的总字节数，不含任何一次 0 或 -1。
 *
 * 本函数要求 fd 是非阻塞的。在阻塞 fd 上它会在"已经没有数据"那一刻挂住——
 * 这也是 tcp_server_accept 要切 O_NONBLOCK 的原因。 */
int tcp_server_drain(int fd, char *buf, size_t cap,
                     tcp_server_sink sink, void *ctx, size_t *total);

/* 给 fd 加上 O_NONBLOCK，保留标志字里已有的其它位。
 *
 * 用 F_GETFL 读出当前标志、按位或上 O_NONBLOCK、再 F_SETFL 写回，而不是
 * 直接 F_SETFL(fd, O_NONBLOCK)：后一种写法会把 O_APPEND / O_ASYNC 之类的位
 * 是同一个坑。
 *
 * 返回 0 表示 fd 此刻是非阻塞的（包括本来就是），-1 表示失败，errno 由
 * fcntl 置好、本函数不改写。 */
int tcp_server_set_nonblock(int fd);

/* 先从 epoll 集合里删掉 fd，再关闭它。
 *
 * DEL，DEL 打在已关闭的号上必然 EBADF；而且 POSIX close() 之后该 fd 号立即
 * 可被复用，若下一个 accept 拿到同一个号，DEL 删掉的是新连接的注册。
 * epoll(7) 的 Q6 说明 close 自己也会把 fd 从集合中移除，所以"只 close"也
 * 安全；保留显式 DEL 是为了让"从集合移除失败"能被报告出来。
 *
 * 返回值：0 = 已从集合删除且已关闭；-1 = 至少一步失败，errno 是失败那一步
 * 的原因（DEL 的 ENOENT = 这个 fd 本来就没注册过、EBADF = fd 或 epfd 无效；
 * close 的 EINTR / EIO...）。**DEL 失败时仍然会 close**，不会因为集合操作
 * 失败就把描述符漏掉。 */
int tcp_server_close(int fd, int epfd);

#endif /* TCPSERVER_H */
