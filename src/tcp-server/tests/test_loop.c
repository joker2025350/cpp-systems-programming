/*
 * test_loop.c —— 回环上的一对真实连接（2026-12-13 建立）
 *
 * 拆库之后，"accept 之后发生了什么"第一次有观测面：监听 fd 由库建，客户端
 * 在同一个进程里直接 socket + connect，于是两端都在本地，connect 在 backlog
 * 里排着、accept 把它取走，顺序完全确定，不需要 fork，也不出网卡。
 *
 * 这里钉的是入库态的行为，不是期望的行为。凡属于已知缺陷的，都写明条号，
 * 修掉那条时这些断言要改写而不是照抄：
 *
 *   1. 单次读的上限（第 1 条）：写 4096 字节，一次 read 只给 1024，
 *      剩下的 3072 留在内核缓冲区；
 *   2. ET 的语义（第 1 条的机理）：同一份"就绪状态"只报一次。证明方法不是
 *      读注册掩码（见下），而是两个监听 fd 的对照——都挂着待 accept 的连接，
 *      水平触发的那只每次都报，边缘触发的那只报一次就沉默。而"沉默"不等于
 *      "没数据"：紧接着的 read 还能把剩下 3072 字节读回来；
 *   3. -1 一律当断开（第 6 条）：这一条的反面（EAGAIN 不是错误）要靠
 *      非阻塞 fd 才看得见，所以本文件把 sfd 手动切成 O_NONBLOCK 再读一次，
 *      断言库把 EAGAIN 原样交给调用方，没有替它决定"这是断开"；
 *   4. close 在 DEL 之前（第 5 条）：tcp_server_close 的返回值是 DEL 的结果，
 *      而 DEL 必然以 EBADF 失败；同时 fd 已不在 epoll 集合里（close 自己会移除）；
 *   5. accept 的失败原样下传（第 3 条）：监听 fd 关掉之后 accept 返回 -1 + EBADF，
 *      库不吞掉它，也不把它换成一个更有意义的状态。
 *
 * 一条被实测推翻的假设，记在这里免得再犯：**epoll_wait 的返回里没有 EPOLLET。**
 * 第一版用例去 epoll_wait 返回的 events.events 里找 EPOLLET 位，实测 FAIL——
 * 内核在返回时就绪位来自该 fd 的 poll 回调（EPOLLIN / EPOLLOUT / EPOLLERR /
 * EPOLLHUP 等），EPOLLET 是注册在 interest list 里的模式位，不随事件返回。
 * 也就是说"注册成 ET 了没有"这件事在 epoll_wait 这一侧**没有观测面**，
 * 只有行为（报几次）有。这条与 2026-12-12 记的"变异检验第一步是证明变异
 * 真的发生了"是同一类错误：断言写的是我以为的机制，不是可观测的事实。
 *
 * 不检查：真实驱动的端到端（起进程、发 16384 字节、数输出行数）。那要
 * 拿 stdbuf 抓 stdout 并按行数断言，属于 check 的范畴；当前 check 只跑
 * 与网络无关的命令行行为，理由见 tests/smoke.sh 文件头。
 *
 * 用法：./bin/test_loop
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 * 时长：约 0.1 秒（一次 100 毫秒的沉默期）。
 */

#include "tcpserver.h"

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/epoll.h>

struct pair {
	int lfd;		/* 监听 fd，库建 */
	int epfd;		/* epoll 实例，库建 */
	int sfd;		/* 服务端这一侧的连接，accept 返回的 */
	int cfd;		/* 客户端这一侧的连接，用例自己建 */
};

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

static int local_port(int fd) {

	struct sockaddr_in addr;
	socklen_t len = (socklen_t)sizeof(addr);

	if (getsockname(fd, (struct sockaddr *)&addr, &len) < 0) return -1;
	return (int)ntohs(addr.sin_port);
}

/* 一次 write 不保证写完（POSIX 只承诺"写了多少就是多少"），这里循环到写完。
 * 4096 字节在回环上通常一次就完，但用例不靠这个"通常"。 */
static int write_all(int fd, const char *buf, size_t len) {

	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		off += (size_t)n;
	}
	return 0;
}

/* 发起到回环某个端口的一次 connect。回环地址用 INADDR_LOOPBACK 常量 + htonl，
 * 不用 inet_pton：后者在 -std=c11 严格模式下要 feature test macro 才声明。 */
static int connect_loopback(int port) {

	struct sockaddr_in addr;
	int fd;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	if (connect(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) < 0) {
		(void)close(fd);
		return -1;
	}
	return fd;
}

/* 建 listen fd，端口由内核挑（0）。返回 0 表示成功，负数表示失败在第一步
 * （-1 socket / -2 bind / -3 listen 或 getsockname）。 */
static int make_listener(int *lfd, int *port) {

	int fd;

	fd = tcp_server_socket();
	if (fd < 0) return -1;
	if (tcp_server_bind_any(fd, 0) < 0) {
		(void)close(fd);
		return -2;
	}
	if (tcp_server_listen(fd, TCP_SERVER_BACKLOG) < 0) {
		(void)close(fd);
		return -3;
	}
	*port = local_port(fd);
	if (*port < 0) {
		(void)close(fd);
		return -3;
	}
	*lfd = fd;
	return 0;
}

/* 建一对已连接的 socket：监听的建立走库，连接的发起走用例自己。
 * 返回 0 表示成功，负数表示失败在第一步（-1 socket / -2 bind / -3 listen /
 * -4 epoll_create / -5 connect / -6 accept），失败时把 errno 留给调用方打。 */
static int pair_open(struct pair *p) {

	int port;
	int rc;

	p->lfd = -1;
	p->epfd = -1;
	p->sfd = -1;
	p->cfd = -1;

	rc = make_listener(&p->lfd, &port);
	if (rc != 0) return rc;

	p->epfd = tcp_server_epoll_create();
	if (p->epfd < 0) return -4;

	p->cfd = connect_loopback(port);
	if (p->cfd < 0) return -5;

	/* accept + 按 EPOLLIN | EPOLLET 注册都在这一次调用里。 */
	p->sfd = tcp_server_accept(p->lfd, p->epfd);
	if (p->sfd < 0) return -6;

	return 0;
}

static void pair_drop(struct pair *p) {

	if (p->cfd >= 0) (void)close(p->cfd);
	if (p->sfd >= 0) (void)close(p->sfd);
	if (p->lfd >= 0) (void)close(p->lfd);
	if (p->epfd >= 0) (void)close(p->epfd);
}

static void sleep_ms(long ms) {

	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
		/* 被信号打断就接着睡满剩下的时间 */
	}
}

int main(void) {

	struct pair p;
	struct epoll_event ev;
	char buf[4096];
	int n;
	int rc;
	int i;
	int events = 0;
	uint32_t mask = 0;
	int maskfd = -1;

	/* --- 一对连接与单次读的上限（第 1 条） --- */

	rc = pair_open(&p);
	check("回环上建立一对连接", rc == 0);
	if (rc != 0) {
		(void)printf("      建连失败在第 %d 步，errno = %d（%s）\n", -rc, errno,
		             strerror(errno));
		(void)printf("\n检查项 %d，失败 %d\n", total, bad);
		return 1;
	}

	check("accept 返回非负 fd", p.sfd >= 0);
	check("accept 返回的 fd 与监听 fd 不同", p.sfd != p.lfd);

	memset(buf, 'X', sizeof(buf));
	check("客户端写 4096 字节成功", write_all(p.cfd, buf, 4096) == 0);

	/* 把此刻所有就绪事件一次取完（内核可能因为分段到达报不止一次）。
	 * 取完这一步才能让后面"沉默期内不再来事件"有确定的起点。 */
	for (i = 0; i < 8; i++) {
		n = epoll_wait(p.epfd, &ev, 1, 0);
		if (n <= 0) break;
		if (events == 0) {
			mask = ev.events;
			maskfd = ev.data.fd;
		}
		events++;
	}

	check("epoll_wait 报告了就绪", events >= 1);
	check("事件掩码含 EPOLLIN", (mask & EPOLLIN) != 0);
	check("data.fd 就是 accept 返回的 fd", maskfd == p.sfd);

	/* 第 1 条：一次 read 只拿 1024，哪怕缓冲区里有 4096。 */
	n = tcp_server_read(p.sfd, buf, TCP_SERVER_BUFFER_SIZE);
	check("第 1 条：一次 read 返回 1024", n == 1024);
	check("第 1 条：读到的内容就是写进去的字节",
	      n == 1024 && buf[0] == 'X' && buf[1023] == 'X');

	/* 100 毫秒的沉默期：让任何还在路上的分段到达并触发它自己那一次。
	 * 之后还没有新事件，才说明"剩下的数据不会自己叫醒我"是确定的。 */
	sleep_ms(100);

	check("第 1 条：沉默期内 epoll_wait 返回 0", epoll_wait(p.epfd, &ev, 1, 0) == 0);

	/* 数据确实还在：接着读就能拿到剩下的 3072 字节。两条合起来才是
	 * "数据没丢在内核里，但没有事件通知我去取"这个完整事实。 */
	n = tcp_server_read(p.sfd, buf, sizeof(buf));
	check("第 1 条：缓冲区里仍剩 3072 字节", n == 3072);

	pair_drop(&p);

	/* --- 触发模式的对照：同一个就绪状态，LT 每次都报，ET 只报一次 ---
	 *
	 * 靶子用监听 fd 而不是连接 fd，因为它的就绪状态能"卡住"：有连接排在
	 * backlog 里没被 accept 取走，监听 fd 就一直可读。两只 fd 除了注册掩码
	 * 之外完全相同，所以差别只能来自掩码。 */

	{
		int l_lfd = -1, l_epfd = -1, l_cfd = -1, l_port = 0;
		int e_lfd = -1, e_epfd = -1, e_cfd = -1, e_port = 0;

		rc = make_listener(&l_lfd, &l_port);
		check("LT 对照的监听 fd 建立", rc == 0);
		if (rc == 0) {
			l_epfd = tcp_server_epoll_create();
			check("LT 对照的 epoll 实例建立", l_epfd >= 0);
			check("按 EPOLLIN（水平触发）注册成功",
			      tcp_server_epoll_add(l_epfd, l_lfd, EPOLLIN) == 0);
			l_cfd = connect_loopback(l_port);
			check("LT 对照的客户端 connect 成功", l_cfd >= 0);

			check("LT：第一次报告就绪", epoll_wait(l_epfd, &ev, 1, 0) == 1);
			check("LT：第二次仍然报告（连接还挂在 backlog 里）",
			      epoll_wait(l_epfd, &ev, 1, 0) == 1);
			check("LT：第三次仍然报告", epoll_wait(l_epfd, &ev, 1, 0) == 1);
		}

		rc = make_listener(&e_lfd, &e_port);
		check("ET 对照的监听 fd 建立", rc == 0);
		if (rc == 0) {
			e_epfd = tcp_server_epoll_create();
			check("ET 对照的 epoll 实例建立", e_epfd >= 0);
			check("按 EPOLLIN | EPOLLET（边缘触发）注册成功",
			      tcp_server_epoll_add(e_epfd, e_lfd, EPOLLIN | EPOLLET) == 0);
			e_cfd = connect_loopback(e_port);
			check("ET 对照的客户端 connect 成功", e_cfd >= 0);

			check("ET：第一次报告就绪", epoll_wait(e_epfd, &ev, 1, 0) == 1);
			/* 状态没有再次变化：连接还在，但没有新的就绪跃变，所以不报。
			 * 这正是"一次事件只读一次就丢数据"的成因（第 1 条）。 */
			check("ET：第二次不报告（状态没有再次变化）",
			      epoll_wait(e_epfd, &ev, 1, 0) == 0);
		}

		if (l_cfd >= 0) (void)close(l_cfd);
		if (e_cfd >= 0) (void)close(e_cfd);
		if (l_lfd >= 0) (void)close(l_lfd);
		if (e_lfd >= 0) (void)close(e_lfd);
		if (l_epfd >= 0) (void)close(l_epfd);
		if (e_epfd >= 0) (void)close(e_epfd);
	}

	/* --- FIN：read 返回 0 --- */

	rc = pair_open(&p);
	check("第二对连接建立", rc == 0);
	if (rc != 0) {
		(void)printf("      建连失败在第 %d 步，errno = %d（%s）\n", -rc, errno,
		             strerror(errno));
		(void)printf("\n检查项 %d，失败 %d\n", total, bad);
		return 1;
	}

	check("客户端 shutdown(SHUT_WR) 成功", shutdown(p.cfd, SHUT_WR) == 0);
	n = tcp_server_read(p.sfd, buf, TCP_SERVER_BUFFER_SIZE);
	check("对端 FIN 之后 read 返回 0", n == 0);

	pair_drop(&p);

	/* --- 非阻塞 fd 上无数据：EAGAIN 原样返回 --- */

	rc = pair_open(&p);
	check("第三对连接建立", rc == 0);
	if (rc != 0) {
		(void)printf("      建连失败在第 %d 步，errno = %d（%s）\n", -rc, errno,
		             strerror(errno));
		(void)printf("\n检查项 %d，失败 %d\n", total, bad);
		return 1;
	}

	/* 库不替调用方切非阻塞（第 2 条），用例自己切：这一步是"EAGAIN 会原样
	 * 交出来"这条断言的前提，不是模块的行为。 */
	rc = fcntl(p.sfd, F_GETFL);
	check("F_GETFL 成功", rc >= 0);
	check("F_SETFL 加上 O_NONBLOCK 成功",
	      fcntl(p.sfd, F_SETFL, rc | O_NONBLOCK) == 0);

	errno = 0;
	n = tcp_server_read(p.sfd, buf, TCP_SERVER_BUFFER_SIZE);
	check("第 6 条：非阻塞无数据时 read 返回 -1", n == -1);
	check("第 6 条：其 errno 是 EAGAIN（不是 0、不是断开）",
	      n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));

	pair_drop(&p);

	/* --- close 的次序：先 close 再 DEL（第 5 条） --- */

	rc = pair_open(&p);
	check("第四对连接建立", rc == 0);
	if (rc != 0) {
		(void)printf("      建连失败在第 %d 步，errno = %d（%s）\n", -rc, errno,
		             strerror(errno));
		(void)printf("\n检查项 %d，失败 %d\n", total, bad);
		return 1;
	}

	/* 记下这个号：close 之后 p.sfd 要置 -1（免得 pair_drop 再关一次别人的号），
	 * 而"这个号是否真的失效"还得拿原值去问。 */
	{
		int closed_fd = p.sfd;

		errno = 0;
		rc = tcp_server_close(p.sfd, p.epfd);
		check("第 5 条：tcp_server_close 返回 -1", rc == -1);
		check("第 5 条：其 errno 是 EBADF（DEL 打在已关闭的 fd 上）", errno == EBADF);
		p.sfd = -1;

		errno = 0;
		check("第 5 条：close 之后这个号确实无效", fcntl(closed_fd, F_GETFD) == -1);
		check("第 5 条：其 errno 是 EBADF", errno == EBADF);

		/* close 自己会把 fd 从所有 epoll 集合里移除（epoll(7) 的 Q6），所以
		 * DEL 是多余动作——这一项是它的机械证据：集合里已经没有这项。 */
		check("第 5 条：集合里不再有这项（close 已移除）",
		      epoll_wait(p.epfd, &ev, 1, 0) == 0);
	}

	/* --- accept 的失败原样下传（第 3 条） --- */

	{
		int closed_lfd = p.lfd;

		(void)close(p.lfd);
		p.lfd = -1;
		errno = 0;
		/* 传的是那个**已经关掉的号**，不是 -1：要测的是"accept 在失效的
		 * 描述符上失败并原样交出来"，不是"传 -1 会怎样"。 */
		rc = tcp_server_accept(closed_lfd, p.epfd);
		check("第 3 条：监听 fd 关闭后 accept 返回 -1", rc == -1);
		check("第 3 条：其 errno 是 EBADF", errno == EBADF);
	}

	pair_drop(&p);

	(void)printf("\n检查项 %d，失败 %d\n", total, bad);
	return bad != 0;
}
