/* ============================================================
 * tcpserver.c —— tcp-server 模块的实现
 *
 * 来源：D:\8. TCP服务器\tcp_server.c（课程示例，155 行）
 * 入库：2026-11-25（第 1 阶段第 3 天，单文件程序）
 * 拆库：2026-12-13（第 2 阶段 tcp-server 窗口第 1 天）
 * 修缺陷：2026-12-14（窗口第 2 天，第 1、2、6、7、17 条）
 * 修缺陷：2026-12-15（窗口第 3 天，第 3、4、5 条）
 *
 * 2026-12-15 修的是三个"出错路径没有人看"的口子：
 *   第 3 条：accept 失败（典型是 EMFILE / ENFILE 描述符耗尽）时原代码把 -1
 *           继续交给下面两步，errno 被后一步覆盖成 EBADF，失败原因丢失；
 *           现在 accept 一失败就返回 -1，errno 原样保留。
 *   第 4 条：set_nonblock 与 epoll_add 的返回值原先是 (void) 吞掉的。现在两步
 *           任一失败都会关掉刚 accept 出来的 fd（不留泄漏）、保留失败那一步的
 *           errno、返回 -1；close 里 DEL 的返回值同样检查。
 *   第 5 条：close 与 epoll_ctl(DEL) 换序——先 DEL 再 close。原顺序下 DEL 打在
 *           已经关掉的号上必然 EBADF；更要紧的是 POSIX close() 之后该号立即可
 *           被复用，若下一个 accept 拿到同一个号，DEL 删掉的是新连接的注册。
 *   剩下 16 条原样，编号不重排。
 *
 * 拆库只做了三件事：
 *
 *   1. 把 main 的 for 循环体里那五段系统调用各自搬成一个函数，
 *      函数体逐行沿用原文，返回值就是系统调用的返回值。
 *   2. printf 留在驱动（src/main.c）：库不写 stdout 是与 dns-client
 *      2026-11-29 同一条规矩。它同时说明白一件事——"读到多少字节"是库的
 *      事实，"怎么打印"是调用方的选择。
 *   3. 一个宏 TCP_SERVER_PTHREAD 仍然管住 pthread 分支，那段代码留在驱动，
 *      不参与构建（缺陷 19~21 在那段里，见 README 第 8 节）。
 *
 * 2026-12-14 修的是第 1、2、6、7、17 条，它们是一件事的五个面：
 *   ET 注册了却没有读到 EAGAIN（第 1 条），前提是非阻塞 fd（第 2 条），
 *   而循环里必须分清 EAGAIN / EINTR / 真错误（第 6 条），一次状态变化
 *   对应的字节可能跨很多段、超过任何固定缓冲区（第 17 条）；
 *   一旦循环起来，驱动原来那行 printf("%s") 的"缓冲区恰好有个 0"就必然
 *   失效（第 7 条），所以按长度输出是这次修法的组成部分，不是顺手改。
 *   剩下 16 条原样，编号不重排。
 *
 * 这个文件没有 <stdio.h>：`nm -u bin/libtcpserver.a` 里不该出现 printf。
 * ============================================================ */

#include "tcpserver.h"

#include <string.h>			/* memset */
#include <errno.h>			/* EINTR / EAGAIN / EWOULDBLOCK / EINVAL */
#include <fcntl.h>			/* fcntl / F_GETFL / F_SETFL / O_NONBLOCK */

#include <sys/socket.h>		/* socket / bind / listen / accept / recv */
#include <unistd.h>			/* close */
#include <netinet/in.h>		/* struct sockaddr_in / INADDR_ANY */
#include <arpa/inet.h>		/* htons */
#include <sys/epoll.h>		/* epoll_create / epoll_ctl / EPOLLIN / EPOLLET */

/* 原文这里没有 feature test macro，入库时实测过三种组合都是零警告：
 * 用到的 socket / bind / listen / accept / recv / close / htons / epoll_*
 * 在 glibc 2.35 的头文件里都是无条件声明，不受 __USE_MISC 控制。
 * 2026-12-14 新增的 fcntl / F_GETFL / F_SETFL / O_NONBLOCK 同样在
 * <fcntl.h> 里无条件声明，不引入新的宏需求——Makefile 仍然零宏。 */

int tcp_server_socket(void) {

	return socket(AF_INET, SOCK_STREAM, 0);
}

int tcp_server_bind_any(int fd, int port) {

	struct sockaddr_in addr;

	memset(&addr, 0, sizeof(struct sockaddr_in));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);	/* 截断，第 14 条 */
	addr.sin_addr.s_addr = INADDR_ANY;

	return bind(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(struct sockaddr_in));
}

int tcp_server_listen(int fd, int backlog) {

	return listen(fd, backlog);
}

int tcp_server_epoll_create(void) {

	return epoll_create(1);
}

int tcp_server_epoll_add(int epfd, int fd, uint32_t events) {

	struct epoll_event ev;

	ev.events = events;
	ev.data.fd = fd;

	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

int tcp_server_accept(int listen_fd, int epfd) {

	struct sockaddr_in client_addr;
	socklen_t client_len;
	int clientfd;

	memset(&client_addr, 0, sizeof(struct sockaddr_in));
	client_len = (socklen_t)sizeof(client_addr);

	/* 第 3 条：accept 失败先返回 -1，errno 原样保留（POSIX accept()：
	 * EMFILE / ENFILE 是描述符耗尽，ECONNABORTED 是握手中被对端复位，
	 * EINTR 是信号打断，EBADF / EINVAL 是调用方的错）。不能拿这个 -1 去
	 * 走下面两步——那会把 errno 覆盖成 EBADF，调用方再也分不出 EMFILE。 */
	clientfd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
	if (clientfd < 0) return -1;

	/* 第 2 条：ET 注册的前提是非阻塞 fd——"一次事件读到 EAGAIN"这条约束
	 * 在阻塞 fd 上做不到，最后那次读会永久挂住（epoll(7) 的
	 * "Level-triggered and edge-triggered" 一节）。切在注册之前：注册之后
	 * 若第一次事件立刻到达，读的那一侧必须已经是非阻塞的。
	 * 第 4 条：失败必须报告，并且把刚 accept 到的 fd 关掉——否则每失败一次
	 * 就漏一个描述符，而 EMFILE 恰恰就是描述符不够用的时候。 */
	if (tcp_server_set_nonblock(clientfd) < 0) {
		int saved = errno;

		(void)close(clientfd);
		errno = saved;
		return -1;
	}

	/* 第 4 条：注册失败（ENOMEM、ENOSPC —— 内核 max_user_watches 到顶）
	 * 时 fd 没有进集合，从此收不到事件，"活着但不被服务"。同样关掉 fd、
	 * 保留 epoll_ctl 的 errno 后返回 -1。events 掩码是 EPOLLIN | EPOLLET，
	 * 与入库态逐位相同；tests/test_loop.c 用行为对照验这个掩码的效果。 */
	if (tcp_server_epoll_add(epfd, clientfd, EPOLLIN | EPOLLET) < 0) {
		int saved = errno;

		(void)close(clientfd);
		errno = saved;
		return -1;
	}

	return clientfd;
}

int tcp_server_read(int fd, char *buf, size_t cap) {

	/* cap 由调用方给，本函数不截断也不补 NUL。返回值的域是
	 * [-1, cap]，落在 int 里，这个转换不改变结果（第 3 阶段改 API 时再看）。 */
	return (int)recv(fd, buf, cap, 0);
}

int tcp_server_drain(int fd, char *buf, size_t cap,
                     tcp_server_sink sink, void *ctx, size_t *total) {

	size_t got = 0;
	int rc;

	/* cap 是内部取数的缓冲区容量，不是"这次最多读多少字节"。给 0 会让
	 * recv 立刻返回 0 并被当成 FIN，所以这里必须挡住。 */
	if (cap == 0 || buf == NULL) {
		errno = EINVAL;
		if (total != NULL) *total = 0;
		return -1;
	}

	for (;;) {

		ssize_t n = recv(fd, buf, cap, 0);

		if (n > 0) {
			got += (size_t)n;
			/* 交付完这一段才去取下一段：buf 会在下一次 recv 时被覆盖，
			 * 所以 sink 拿到的是"这一段"，不是一个可以留存的缓冲区。 */
			if (sink != NULL) sink(ctx, buf, (size_t)n);
			continue;
		}

		if (n == 0) {			/* 对端 FIN（POSIX recv() 的返回值语义） */
			rc = TCP_SERVER_EOF;
			break;
		}

		/* n < 0。EINTR 不是状态而是被打断（signal(7)），重试即可；
		 * EAGAIN 表示"此刻没有更多数据"，对非阻塞 fd 是正常结束。 */
		if (errno == EINTR) continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			rc = TCP_SERVER_AGAIN;
			break;
		}
		rc = -1;
		break;
	}

	if (total != NULL) *total = got;
	return rc;
}

int tcp_server_set_nonblock(int fd) {

	int flags;

	flags = fcntl(fd, F_GETFL);
	if (flags < 0) return -1;

	/* 按位或，不是覆盖：F_SETFL(fd, O_NONBLOCK) 会把标志字里已有的
	 * O_APPEND / O_ASYNC 等位一并清掉。README 第 8 节第 2 条。 */
	if ((flags & O_NONBLOCK) != 0) return 0;
	if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
	return 0;
}

int tcp_server_close(int fd, int epfd) {

	struct epoll_event ev;
	int rc;

	ev.events = EPOLLIN;
	ev.data.fd = fd;
	rc = epoll_ctl(epfd, EPOLL_CTL_DEL, fd, &ev);

	/* 第 5 条：先 DEL 再 close。epoll(7) 的 Q6 说明 close 会把 fd 从所有
	 * epoll 集合里移除，所以旧顺序（先 close 再 DEL）的 DEL 必然以 EBADF
	 * 失败；更实际的是 POSIX close() 之后这个号立即可被复用，若下一个
	 * accept 正好拿到同一个号，那次 DEL 删掉的是新连接的注册。
	 *
	 * 第 4 条：DEL 的返回值要检查。DEL 失败（典型是 ENOENT：这个 fd 本来就没
	 * 注册过；或 EBADF：fd 或 epfd 无效）时 fd 仍然要 close，不能因为集合
	 * 操作失败就漏掉描述符。两步都失败时报 DEL 的原因（第一处失效点）。
	 * 返回值：0 = 已从集合移除且已关闭；-1 = 至少一步失败，errno 是失败的
	 * 那一步的 errno；无论返回值如何，只要 close 本身没失败，fd 就已关闭。 */
	{
		int del_err = errno;
		int close_rc = close(fd);

		if (rc < 0) {
			errno = del_err;
			return -1;
		}
		if (close_rc < 0) return -1;
		return 0;
	}
}
