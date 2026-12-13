/*
 * tcpserver.h —— tcp-server 模块的对外接口
 *
 * 2026-12-13 从单文件程序拆出。拆分只动了函数的链接属性与文件位置：
 * 函数体逐行沿用 2026-11-25 入库的那份（原始素材 D:\8. TCP服务器\tcp_server.c），
 * 缺陷一条都没修，全部原样留在 README 第 8 节。
 *
 * 为什么现在才拆：入库时 accept、epoll_ctl、recv、close 全写在 main 的 for 循环体里，
 * 中间没有任何可单独调用的函数，于是"新连接该不该注册""这次读该不该读第二次"
 * 这两件事既没有入口也没有观测面。拆开之后它们各有返回值，可以对着回环上的一对
 * 真实连接逐条断言（tests/test_loop.c）。
 *
 * 接口的形状是"一层包装"，不是"一份契约"：
 * 八个函数都只把参数交给对应的系统调用，返回值就是系统调用的返回值，
 * errno 不被读取也不被改写。所以调用方拿到 -1 时，要知道是哪一步失败的，
 * 只能自己看 errno。这不是风格问题——它是 README 第 8 节第 3、4、10、11 条
 * 的根源：原代码把 -1 继续往下一步传，最后一个 perror 打印的是最后一步的名字。
 *
 * 术语（本文件里反复出现，先给定义）：
 *
 *   文件描述符（file descriptor，fd）：进程内一张表的下标，指向内核里一个
 *     "打开的文件描述"。对 socket 来说它就是一条连接的句柄。类型是 int。
 *   监听描述符（listen fd）：bind + listen 之后用来 accept 的那个 fd，本身不承载
 *     数据，只承载"等待握手队列"。
 *   epoll 实例（epoll instance）：epoll_create 返回的另一个 fd，内核对象里保存
 *     一张"我关心的 fd 及其事件掩码"的表。epoll_ctl 改这张表，epoll_wait 从这张表
 *     取就绪项。
 *   就绪（readiness）：某个 fd 上的某个操作此刻可以**不阻塞地**完成。对读是
 *     "接收缓冲区非空或已收到 FIN"，对写是"发送缓冲区有空间"。
 *   事件掩码（event mask）：注册时告诉内核"哪几类就绪要通知我"，EPOLLIN 是
 *     "可读"，EPOLLET 是"边缘触发"这个模式位本身（它不是事件，是模式）。
 *   边缘触发（edge-triggered，ET）：只在就绪状态由不成立变为成立的那一刻报告一次；
 *     之后状态持续成立也不再报告。对应的约束是"一次通知必须把数据读到底"，
 *     见 README 第 3 节与第 8 节第 1、2 条。
 */

#ifndef TCPSERVER_H
#define TCPSERVER_H

/* size_t：tcp_server_read 的容量形参用。调用方拿 sizeof(buffer) 直接传进来，
 * 与 recv 的第三个形参同类型，中间不会有一次隐式窄化。 */
#include <stddef.h>

/* uint32_t：事件掩码用。struct epoll_event 的 events 成员就是 uint32_t
 * （<sys/epoll.h>），用同一个类型接住，避免在 32 位平台上 unsigned long
 * 与 uint32_t 宽度不同的那次转换。 */
#include <stdint.h>

/* 一次 recv 的上限，也是驱动里栈上缓冲区的大小（1024 字节）。
 * 这个数就是 README 第 8 节第 1 条的量纲：一次事件最多取走 1024 字节。 */
#define TCP_SERVER_BUFFER_SIZE	1024

/* epoll_wait 单次最多返回多少个事件。**它不是连接数上限**——真实上限是
 * RLIMIT_NOFILE，见 README 第 8 节第 16 条。这两个数在源码里长得一样，
 * 很容易被读成同一件事。 */
#define TCP_SERVER_EPOLL_EVENTS	1024

/* listen 的第二个参数：已完成三次握手、等待 accept 取走的连接队列长度。
 * Linux 上实际取 min(backlog, net.core.somaxconn)（listen(2) 的 NOTES 一节）。
 * 取 5 与"百万并发"的标题矛盾，见 README 第 8 节第 12 条。 */
#define TCP_SERVER_BACKLOG	5

/* 建立一个 AF_INET / SOCK_STREAM 的 socket。返回 fd，失败返回 -1。
 * 返回值当前不做检查的那条缺陷在 README 第 8 节第 10 条——本函数只是把
 * 原始行为搬到这里，没有替调用方加检查。 */
int tcp_server_socket(void);

/* 把 fd 绑定到 INADDR_ANY 的 port 端口（主机序入参）。返回 bind 的结果，失败 -1。
 *
 * port 是 int 而不是 uint16_t，这是刻意保留的：htons 的原型要 uint16_t，
 * 传进来 70000 会被静默截成 4464，传 -1 会被截成 65535，两者都不报错
 * （README 第 8 节第 14 条）。改成 uint16_t 会让调用方的越界值在编译期就被
 * 截断、看起来"修好了"，实际只是把同一个截断挪到了调用处。 */
int tcp_server_bind_any(int fd, int port);

/* listen。返回 listen 的结果，失败 -1。 */
int tcp_server_listen(int fd, int backlog);

/* 建一个 epoll 实例。参数沿用原文的 1——自 Linux 2.6.8 起这个 size 提示
 * 只被内核检查"是否大于 0"，不再决定内部表的大小。返回 epfd，失败 -1。 */
int tcp_server_epoll_create(void);

/* 把 fd 以 events 掩码加入 epoll 实例。返回 epoll_ctl 的结果。
 * 失败时 fd 没有进集合，此后永远收不到事件——原代码不看这个返回值，
 * 见 README 第 8 节第 4 条。 */
int tcp_server_epoll_add(int epfd, int fd, uint32_t events);

/* 接受一个连接，并按 EPOLLIN | EPOLLET 注册进 epfd。返回**新连接的 fd**。
 *
 * 返回值只说 accept 的结果：注册失败被吞掉了（epoll_ctl 的返回值原来也没有人看，
 * README 第 8 节第 4 条），所以返回 -1 之后调用方无法区分"握手失败"和
 * "描述符耗尽"——后者 accept 返回 -1 并置 EMFILE。第 3 条修的时候这里要变成
 * 能表达两种失败。 */
int tcp_server_accept(int listen_fd, int epfd);

/* 从 fd 读一次，最多 cap 字节，返回 recv 的原值：>0 是读到的字节数，
 * 0 是对端发了 FIN，-1 是出错（看 errno；EAGAIN 表示"暂时没数据"，
 * 对非阻塞 fd 是常态而不是错误）。
 *
 * 本函数不追加终止符，buffer 的内容就是内核交给你的那些字节。
 * 库不做这件事是因为"补 NUL"属于调用方的输出格式，不属于传输。
 * 驱动的 printf("%s") 依赖 NUL，那条缺陷在 README 第 8 节第 7 条。 */
int tcp_server_read(int fd, char *buf, size_t cap);

/* 关掉 fd，再从 epoll 集合里删掉它。返回 epoll_ctl(DEL) 的结果。
 *
 * 顺序沿用原文：先 close，再 DEL。这个顺序是 README 第 8 节第 5 条——
 * close 已经把这个 fd 从所有 epoll 集合里移除了（epoll(7) 的 Q6），
 * 所以 DEL 必然以 EBADF 失败；而 POSIX close() 之后该 fd 号立即可被复用，
 * 若恰好被下一个 accept 拿到，DEL 删掉的就是新连接。 */
int tcp_server_close(int fd, int epfd);

#endif /* TCPSERVER_H */
