/*
 * test_api.c —— 拆库之后的接口与监听链路检查（2026-12-13 建立）
 *
 * 拆库那天能离线断言的只有两类事实：拆分是否真的发生了（签名、常量、
 * "驱动能不能只靠 libtcpserver.a 链接起来"），以及不碰网络的那半条链路
 * ——建 socket、绑端口、listen、往 epoll 集合里加一项。这三步的每一个结果
 * 都能用 getsockopt / getsockname 这类"读回来再看"的方式核对，不需要对端。
 *
 * 编译期就已经完成的两件事，不占检查项：
 *   - 签名契约：八个函数各取进一个显式写出完整类型的函数指针里，形参个数、
 *     类型、返回类型任一处漂移都直接编译错误。
 *   - 头文件自足与独立链接：本文件只 #include "tcpserver.h"，链接的只有
 *     libtcpserver.a，不编译任何模块源码。头文件漏一个 include 就编不过；
 *     库里缺一个符号就链接失败。
 *
 * 检查项里有三条不是在"期望的行为"，而是在钉**当前**的行为，等对应缺陷
 * 修掉时必须改写而不是照抄：
 *   - 端口 70000 被静默截成 4464（第 14 条：htons 的形参是 uint16_t）；
 *   - 对 -1 调 bind 得到 EBADF 而不是在库这一层被拦下（第 10 条：socket 的
 *     返回值不检查，-1 被当成描述符继续用）；
 *   - 同一个 fd 重复 ADD 得到 EEXIST（第 4 条：epoll_ctl 的返回值从来没有人看，
 *     这里只证明它确实会给一个值）。
 *
 * 不检查的：accept 之后的读写、连接关闭、ET 的丢数据。它们要一对真实连接，
 * 在 tests/test_loop.c；"一次写 16384 字节只剩 14336"那条路径只有驱动看得见
 * （库这一层的 read 是单次 recv，没有"事件"这个概念），由 check 与 README 第 5 节
 * 的实测记录承担。
 *
 * 用法：./bin/test_api
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 */

#include "tcpserver.h"

#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/epoll.h>

static int total;
static int bad;

static void check(const char *what, int ok) {

	total++;
	if (ok) {
		(void)printf("ok    %s\n", what);
	} else {
		(void)printf("FAIL  %s\n", what);
		bad++;
	}
}

/* 读回 socket 的类型。未经 getsockopt 确认的 fd 只能说"是个非负整数"，
 * 说不了"是个 TCP socket"——而后者才是本模块的前提。 */
static int sock_type(int fd) {

	int type = -1;
	socklen_t len = (socklen_t)sizeof(type);

	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) < 0) return -2;
	return type;
}

/* 读回绑定后的本地端口（主机序）。bind 成功只说明内核接受了这组参数，
 * 它到底绑在哪个端口，只有 getsockname 说得清——这对"端口 0"和
 * "端口 70000 被截断"两条都是必须的观测面。 */
static int local_port(int fd) {

	struct sockaddr_in addr;
	socklen_t len = (socklen_t)sizeof(addr);

	if (getsockname(fd, (struct sockaddr *)&addr, &len) < 0) return -1;
	return (int)ntohs(addr.sin_port);
}

int main(void) {

	int fd;
	int fd2;
	int fd3;
	int nfd;
	int epfd;
	int port;
	int rc;

	/* 签名契约：编译期检查，不占检查项。八个函数一个不少。 */
	int (*f_socket)(void) = tcp_server_socket;
	int (*f_bind)(int, int) = tcp_server_bind_any;
	int (*f_listen)(int, int) = tcp_server_listen;
	int (*f_epcreate)(void) = tcp_server_epoll_create;
	int (*f_epadd)(int, int, uint32_t) = tcp_server_epoll_add;
	int (*f_accept)(int, int) = tcp_server_accept;
	int (*f_read)(int, char *, size_t) = tcp_server_read;
	int (*f_close)(int, int) = tcp_server_close;

	(void)f_socket; (void)f_bind; (void)f_listen; (void)f_epcreate;
	(void)f_epadd; (void)f_accept; (void)f_read; (void)f_close;

	/* 三个常量是接口的一部分：驱动拿它们定栈上缓冲区与事件数组的大小。
	 * 单独钉住是因为 1024 这个数在 README 第 8 节第 1、16 条里各指一件事
	 * （单次读上限、epoll_wait 单次返回上限），改错一个会静默改变量纲。 */
	check("TCP_SERVER_BUFFER_SIZE 是 1024", TCP_SERVER_BUFFER_SIZE == 1024);
	check("TCP_SERVER_EPOLL_EVENTS 是 1024", TCP_SERVER_EPOLL_EVENTS == 1024);
	check("TCP_SERVER_BACKLOG 是 5", TCP_SERVER_BACKLOG == 5);

	/* --- 建 socket、绑端口、listen --- */

	fd = tcp_server_socket();
	check("tcp_server_socket 返回非负 fd", fd >= 0);
	check("返回的 fd 是 SOCK_STREAM", sock_type(fd) == SOCK_STREAM);

	check("tcp_server_bind_any(fd, 0) 返回 0", tcp_server_bind_any(fd, 0) == 0);
	port = local_port(fd);
	check("端口 0 由内核分配（1..65535）", port >= 1 && port <= 65535);

	check("tcp_server_listen 返回 0", tcp_server_listen(fd, TCP_SERVER_BACKLOG) == 0);
	check("listen 之后本地端口不变", local_port(fd) == port);

	/* 同一个端口绑第二次：内核拒绝。这不是模块的缺陷，是"绑端口"这件事
	 * 的既有语义，也是第 12 条（backlog）之外唯一需要两台监听器的场景。 */
	fd2 = tcp_server_socket();
	errno = 0;
	rc = tcp_server_bind_any(fd2, port);
	check("重复绑定同一端口返回 -1", rc == -1);
	check("重复绑定时 errno 是 EADDRINUSE", errno == EADDRINUSE);
	(void)close(fd2);

	/* 第 14 条：htons 的形参是 uint16_t，70000 被截成 4464，bind 照样成功。
	 * 这条断言钉的是"静默截断"这个现状。修法（校验 1..65535 并返回错误）
	 * 落地时，这两项要改成正面对照：70000 → -1 且 errno EINVAL。 */
	fd3 = tcp_server_socket();
	errno = 0;
	rc = tcp_server_bind_any(fd3, 70000);
	check("第 14 条：70000 绑成功（被截断）", rc == 0);
	check("第 14 条：实际绑在 4464（70000 - 65536）", local_port(fd3) == 4464);
	(void)close(fd3);

	/* 第 10 条：socket 失败时返回 -1，这个 -1 被当成描述符继续传给 bind，
	 * 于是失败原因变成 EBADF。库这一层不拦，正是原文的样子。 */
	errno = 0;
	rc = tcp_server_bind_any(-1, 0);
	check("第 10 条：bind(-1) 返回 -1", rc == -1);
	check("第 10 条：errno 是 EBADF 而不是 EMFILE", errno == EBADF);

	/* listen 在非 socket 的描述符上必须有可读的失败，而不是顺手崩掉。 */
	nfd = open("/dev/null", O_RDONLY);
	errno = 0;
	rc = tcp_server_listen(nfd, TCP_SERVER_BACKLOG);
	check("listen 在普通文件上返回 -1", rc == -1);
	check("其 errno 是 ENOTSOCK", errno == ENOTSOCK);
	(void)close(nfd);

	/* --- epoll 实例与注册 --- */

	epfd = tcp_server_epoll_create();
	check("tcp_server_epoll_create 返回非负 fd", epfd >= 0);

	check("tcp_server_epoll_add(监听 fd) 返回 0", tcp_server_epoll_add(epfd, fd, EPOLLIN) == 0);

	errno = 0;
	rc = tcp_server_epoll_add(epfd, fd, EPOLLIN);
	check("同一个 fd 重复 ADD 返回 -1", rc == -1);
	check("重复 ADD 的 errno 是 EEXIST", errno == EEXIST);

	errno = 0;
	rc = tcp_server_epoll_add(epfd, -1, EPOLLIN);
	check("ADD(-1) 返回 -1", rc == -1);
	check("ADD(-1) 的 errno 是 EBADF", errno == EBADF);

	(void)close(epfd);
	(void)close(fd);

	(void)printf("\n检查项 %d，失败 %d\n", total, bad);
	return bad != 0;
}
