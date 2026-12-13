/* ============================================================
 * tcpserver.c —— tcp-server 模块的实现
 *
 * 来源：D:\8. TCP服务器\tcp_server.c（课程示例，155 行）
 * 入库：2026-11-25（第 1 阶段第 3 天，单文件程序）
 * 拆库：2026-12-13（第 2 阶段 tcp-server 窗口第 1 天）
 *
 * 拆分只做了三件事：
 *
 *   1. 把 main 的 for 循环体里那五段系统调用各自搬成一个函数，
 *      函数体逐行沿用原文，返回值就是系统调用的返回值。
 *   2. printf 留在驱动（src/main.c）：库不写 stdout 是与 dns-client
 *      2026-11-29 同一条规矩。它同时说明白一件事——"读到多少字节"是库的
 *      事实，"怎么打印"是调用方的选择。**这不是修第 7 条**：`printf("%s")`
 *      仍然依赖 NUL、`tcp_server_read` 仍然不补 NUL，缺陷原样留在驱动里。
 *   3. 一个宏 TCP_SERVER_PTHREAD 仍然管住 pthread 分支，那段代码留在驱动，
 *      不参与构建（缺陷 19~21 在那段里，见 README 第 8 节）。
 *
 * 缺陷一条都没修。README 第 8 节 21 条的编号与措辞全部有效，只是其中
 * 第 3、4、10 条现在落在这个文件的某个 return 上，第 1、2、6、7、17 条
 * 落在驱动的循环体里。
 *
 * 这个文件没有 <stdio.h>：`nm -u bin/libtcpserver.a` 里不该出现 printf。
 * ============================================================ */

#include "tcpserver.h"

#include <string.h>			/* memset */

#include <sys/socket.h>		/* socket / bind / listen / accept / recv */
#include <unistd.h>			/* close */
#include <netinet/in.h>		/* struct sockaddr_in / INADDR_ANY */
#include <arpa/inet.h>		/* htons */
#include <sys/epoll.h>		/* epoll_create / epoll_ctl / EPOLLIN / EPOLLET */

/* 原文这里没有 feature test macro，入库时实测过三种组合都是零警告：
 * 用到的 socket / bind / listen / accept / recv / close / htons / epoll_*
 * 在 glibc 2.35 的头文件里都是无条件声明，不受 __USE_MISC 控制。
 * 拆库没有引入新的接口，所以这条结论照旧，Makefile 里也不加宏。 */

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

	/* 返回值不检查，原样往下传（第 3 条）：accept 失败时这里是 -1，
	 * 下面那次 epoll_ctl 会拿 -1 去 ADD，返回 EBADF，而返回值又被丢掉。 */
	clientfd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);

	/* 注册失败不报告（第 4 条）。events 掩码是 EPOLLIN | EPOLLET，
	 * 与入库态逐位相同；tests/test_loop.c 用 epoll_wait 把这个掩码读回来验。 */
	(void)tcp_server_epoll_add(epfd, clientfd, EPOLLIN | EPOLLET);

	return clientfd;
}

int tcp_server_read(int fd, char *buf, size_t cap) {

	/* cap 由调用方给，本函数不截断也不补 NUL。返回值的域是
	 * [-1, cap]，落在 int 里，这个转换不改变结果（第 3 阶段改 API 时再看）。 */
	return (int)recv(fd, buf, cap, 0);
}

int tcp_server_close(int fd, int epfd) {

	struct epoll_event ev;
	int rc;

	/* 先 close，再 DEL：顺序与原文相同，第 5 条没有修。 */
	(void)close(fd);

	ev.events = EPOLLIN;
	ev.data.fd = fd;
	rc = epoll_ctl(epfd, EPOLL_CTL_DEL, fd, &ev);

	/* 上面那次 close 成功之后，这个 fd 号已经不在集合里，DEL 以 EBADF 失败；
	 * 若这个号已经被下一个 accept 复用，DEL 删掉的是**新连接**的注册。
	 * 两种情况都返回 rc，调用方可以看到，但驱动不看它。 */
	return rc;
}
