#include "tcpserver.h"

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <dirent.h>		/* opendir / readdir（/proc/self/fd 计数） */

#include <sys/socket.h>
#include <sys/resource.h>	/* getrlimit / setrlimit / RLIMIT_NOFILE */
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/epoll.h>

struct pair {
	int lfd;		/* 监听 fd，库建 */
	int epfd;		/* epoll 实例，库建 */
	int sfd;		/* 服务端这一侧的连接，accept 返回的 */
	int cfd;		/* 客户端这一侧的连接，用例自己建 */
};

/* sink 的计数器。tcp_server_drain 的交付方式是回调，所以"交付了几次、
 * 每次多长"只能用调用方的 ctx 自己记——这就是"看不到就测不到"的另一面：
 * 回调参数是观测面，ctx 是记录的位置。 */
struct sink_stat {
	size_t calls;
	size_t bytes;
	size_t min_len;
	size_t max_len;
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

static void stat_reset(struct sink_stat *st) {

	st->calls = 0;
	st->bytes = 0;
	st->min_len = (size_t)-1;
	st->max_len = 0;
}

static void count_chunk(void *ctx, const char *buf, size_t len) {

	struct sink_stat *st = ctx;

	(void)buf;
	st->calls++;
	st->bytes += len;
	if (len < st->min_len) st->min_len = len;
	if (len > st->max_len) st->max_len = len;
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

	/* accept + 切非阻塞 + 按 EPOLLIN | EPOLLET 注册都在这一次调用里。 */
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

/* 当前进程打开的 fd 数量（/proc/self/fd 里的目录项，"."与".."不算）。
 * opendir 自己会多开一个 fd，但每次调用都多这一个，前后相减抵消。
 * 用来验证"accept 失败路径不漏描述符"——没有这个计数，"库关没关那个 fd"
 * 在进程内没有别的观测面。返回 -1 表示 /proc 不可用。 */
static int open_fd_count(void) {

	DIR *d = opendir("/proc/self/fd");
	struct dirent *de;
	int n = 0;

	if (d == NULL) return -1;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] != '.') n++;
	}
	(void)closedir(d);
	return n;
}

static void sleep_ms(long ms) {

	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
		/* 被信号打断就接着睡满剩下的时间 */
	}
}

static void on_alarm(int sig) {

	static const char msg[] = "FAIL  墙钟上限 20 秒到期（某一步挂住了）\n";

	(void)sig;
	(void)!write(STDOUT_FILENO, msg, sizeof(msg) - 1);
	_exit(142);
}

int main(void) {

	struct pair p;
	struct sink_stat st;
	struct epoll_event ev;
	char buf[4096];
	size_t got = 0;
	int n;
	int rc;
	int i;
	int k;
	int events = 0;
	uint32_t mask = 0;
	int maskfd = -1;

	(void)signal(SIGALRM, on_alarm);
	(void)alarm(20);

	/* --- tcp_server_read 的单次语义：一次 recv，不读到空 --- */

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

	/* tcp_server_read 是一次 recv：4096 字节在缓冲区里，它也只给 1024。 */
	n = tcp_server_read(p.sfd, buf, TCP_SERVER_BUFFER_SIZE);
	check("tcp_server_read 一次只给 1024", n == 1024);
	check("读到的内容就是写进去的字节",
	      n == 1024 && buf[0] == 'X' && buf[1023] == 'X');

	/* 100 毫秒的沉默期：让任何还在路上的分段到达并触发它自己那一次。
	 * 之后还没有新事件，才说明"剩下的数据不会自己叫醒我"是确定的——
	  */
	sleep_ms(100);

	check("沉默期内 epoll_wait 返回 0", epoll_wait(p.epfd, &ev, 1, 0) == 0);

	/* 数据确实还在：接着读就能拿到剩下的 3072 字节。 */
	n = tcp_server_read(p.sfd, buf, sizeof(buf));
	check("缓冲区里仍剩 3072 字节", n == 3072);

	/* 第三次读已经没有数据了。这一项同时也是"accept 出来的 fd 是非阻塞的"
	 * 行为证据：阻塞 fd 上这里会挂住，而不是返回 -1。 */
	errno = 0;
	n = tcp_server_read(p.sfd, buf, TCP_SERVER_BUFFER_SIZE);
	check("再读一次返回 -1", n == -1);
	check("其 errno 是 EAGAIN（fd 已是非阻塞）",
	      n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));

	pair_drop(&p);

	/* --- tcp_server_drain：同一批字节一次读完（第 1、6、17 条） ---
	 *
	 * 与上面那组是同一件事的两半：同样的 4096 字节，read 只给 1024，
	 * drain 一次给 4096 并停在 EAGAIN 上。 */

	rc = pair_open(&p);
	check("第二对连接建立", rc == 0);
	if (rc != 0) {
		(void)printf("      建连失败在第 %d 步，errno = %d（%s）\n", -rc, errno,
		             strerror(errno));
		(void)printf("\n检查项 %d，失败 %d\n", total, bad);
		return 1;
	}

	memset(buf, 'Y', sizeof(buf));
	check("客户端写 4096 字节成功（第二对）", write_all(p.cfd, buf, 4096) == 0);

	stat_reset(&st);
	errno = 0;
	rc = tcp_server_drain(p.sfd, buf, TCP_SERVER_BUFFER_SIZE,
	                      count_chunk, &st, &got);
	check("drain 返回 TCP_SERVER_AGAIN（读空而不是断开）", rc == TCP_SERVER_AGAIN);
	check("drain 一共交付 4096 字节", got == 4096);
	check("sink 记录的字节数也是 4096", st.bytes == 4096);
	check("交付分成了不止一段（cap 是 1024）", st.calls >= 2);
	check("每段都不超过 cap", st.max_len <= TCP_SERVER_BUFFER_SIZE);
	(void)printf("      （实测 %zu 段，最短 %zu、最长 %zu）\n",
	             st.calls, st.calls == 0 ? 0 : st.min_len, st.max_len);

	/* 已经读空，再调一次：还是 AGAIN，一个字节都不交付。这一条钉的是
	 * "drain 不把空读当错误、也不报告假数据"。 */
	stat_reset(&st);
	got = 12345;		/* 故意写个假值，验证出参每次都会被重写 */
	rc = tcp_server_drain(p.sfd, buf, TCP_SERVER_BUFFER_SIZE, count_chunk, &st, &got);
	check("再 drain 一次仍然返回 TCP_SERVER_AGAIN", rc == TCP_SERVER_AGAIN);
	check("这一次交付 0 字节", got == 0 && st.calls == 0);

	/* cap 为 0 必须被挡住：recv 给 0 会立刻返回 0，被误读成 FIN。 */
	errno = 0;
	rc = tcp_server_drain(p.sfd, buf, 0, count_chunk, &st, &got);
	check("cap = 0 时 drain 返回 -1", rc == -1);
	check("其 errno 是 EINVAL", errno == EINVAL);

	/* sink 传 NULL 时仍然累计字节数：这条让"只关心长度"的调用方不必写空回调。 */
	memset(buf, 'Z', sizeof(buf));
	check("客户端写 512 字节成功", write_all(p.cfd, buf, 512) == 0);
	got = 0;
	rc = tcp_server_drain(p.sfd, buf, TCP_SERVER_BUFFER_SIZE, NULL, NULL, &got);
	check("sink 为 NULL 时仍然返回 TCP_SERVER_AGAIN", rc == TCP_SERVER_AGAIN);
	check("sink 为 NULL 时 total 仍然是 512", got == 512);

	pair_drop(&p);

	/*
	 *
	 * 一次 drain 读完，并断言沉默期内不再有事件——两半合起来才说明
	 * "数据没有留在内核里、也没有新的状态变化可等"。 */

	rc = pair_open(&p);
	check("第三对连接建立", rc == 0);
	if (rc != 0) {
		(void)printf("      建连失败在第 %d 步，errno = %d（%s）\n", -rc, errno,
		             strerror(errno));
		(void)printf("\n检查项 %d，失败 %d\n", total, bad);
		return 1;
	}

	memset(buf, 'W', sizeof(buf));
	rc = 0;
	for (k = 0; k < 16; k++) {
		if (write_all(p.cfd, buf, sizeof(buf)) != 0) {
			rc = -1;
			break;
		}
	}
	check("客户端写 65536 字节成功（16 × 4096）", rc == 0);

	for (i = 0; i < 16; i++) {
		if (epoll_wait(p.epfd, &ev, 1, 0) <= 0) break;
	}

	stat_reset(&st);
	got = 0;
	errno = 0;
	rc = tcp_server_drain(p.sfd, buf, TCP_SERVER_BUFFER_SIZE,
	                      count_chunk, &st, &got);
	check("65536 字节：drain 返回 TCP_SERVER_AGAIN", rc == TCP_SERVER_AGAIN);
	check("65536 字节：一次 drain 全部读出", got == 65536);
	check("65536 字节：sink 记录的字节数一致", st.bytes == 65536);
	check("65536 字节：每段都不超过 cap", st.max_len <= TCP_SERVER_BUFFER_SIZE);
	check("65536 字节：段数在 1..64 之间", st.calls >= 1 && st.calls <= 64);
	(void)printf("      （实测 %zu 段，最短 %zu、最长 %zu）\n",
	             st.calls, st.calls == 0 ? 0 : st.min_len, st.max_len);

	sleep_ms(100);
	check("65536 字节：沉默期内 epoll_wait 返回 0（已无残留）",
	      epoll_wait(p.epfd, &ev, 1, 0) == 0);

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
			  */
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

	/* --- FIN：read 返回 0，drain 返回 TCP_SERVER_EOF --- */

	rc = pair_open(&p);
	check("第四对连接建立", rc == 0);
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

	rc = pair_open(&p);
	check("第五对连接建立", rc == 0);
	if (rc != 0) {
		(void)printf("      建连失败在第 %d 步，errno = %d（%s）\n", -rc, errno,
		             strerror(errno));
		(void)printf("\n检查项 %d，失败 %d\n", total, bad);
		return 1;
	}

	check("客户端再 shutdown(SHUT_WR) 成功", shutdown(p.cfd, SHUT_WR) == 0);
	stat_reset(&st);
	got = 0;
	rc = tcp_server_drain(p.sfd, buf, TCP_SERVER_BUFFER_SIZE, count_chunk, &st, &got);
	check("FIN 之后 drain 返回 TCP_SERVER_EOF", rc == TCP_SERVER_EOF);
	check("FIN 这一次没有交付字节", got == 0 && st.calls == 0);

	pair_drop(&p);


	rc = pair_open(&p);
	check("第六对连接建立", rc == 0);
	if (rc != 0) {
		(void)printf("      建连失败在第 %d 步，errno = %d（%s）\n", -rc, errno,
		             strerror(errno));
		(void)printf("\n检查项 %d，失败 %d\n", total, bad);
		return 1;
	}

	{
		int fl = fcntl(p.sfd, F_GETFL);

		check("F_GETFL 成功", fl >= 0);
		/* 配置证据。上面"再读一次返回 -1 / EAGAIN"是行为证据，
		 * 两条都要：配置对了行为也可能因为别的原因对，反之亦然。 */
		check("accept 返回的 fd 已带 O_NONBLOCK", fl >= 0 && (fl & O_NONBLOCK) != 0);
	}

	errno = 0;
	n = tcp_server_read(p.sfd, buf, TCP_SERVER_BUFFER_SIZE);
	check("非阻塞无数据时 read 返回 -1", n == -1);
	check("其 errno 是 EAGAIN（不是 0、不是断开）",
	      n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));

	pair_drop(&p);

	/* --- close 的次序：先 DEL 再 close（第 4、5 条的修法） --- */

	rc = pair_open(&p);
	check("第七对连接建立", rc == 0);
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
		/* 旧顺序（先 close 再 DEL）在这里返回 -1 / EBADF：DEL 打在已关闭
		 * 的号上。现在 DEL 先做、fd 还在集合里，返回 0。 */
		check("第 4、5 条：tcp_server_close 返回 0", rc == 0);
		p.sfd = -1;

		errno = 0;
		check("close 之后这个号确实无效", fcntl(closed_fd, F_GETFD) == -1);
		check("其 errno 是 EBADF", errno == EBADF);

		/* 期望的行为不是"close 顺带删掉了"，而是 DEL 成功之后集合里已没有
		  */
		check("集合里不再有这项", epoll_wait(p.epfd, &ev, 1, 0) == 0);
	}


	{
		int closed_lfd = p.lfd;

		(void)close(p.lfd);
		p.lfd = -1;
		errno = 0;
		/* 传的是那个**已经关掉的号**，不是 -1：要测的是"accept 在失效的
		 * 描述符上失败并原样交出来"，不是"传 -1 会怎样"。 */
		rc = tcp_server_accept(closed_lfd, p.epfd);
		check("监听 fd 关闭后 accept 返回 -1", rc == -1);
		check("其 errno 是 EBADF", errno == EBADF);
		check("失败的 accept 没有往集合里加任何东西",
		      epoll_wait(p.epfd, &ev, 1, 0) == 0);
	}

	pair_drop(&p);

	/*
	 *
	 * 把人造的描述符占满之后，accept 以 EMFILE 失败。旧代码把 -1 继续交给
	 * set_nonblock 与 epoll_add，errno 被后一步改成 EBADF，调用方分不出
	 * "描述符用完了"和"fd 无效"。这里同时断言：失败后集合里没有多出项，
	 * 释放一个描述符后同一个监听 fd 立刻能接。 */
	{
		struct rlimit orig = {0, 0};
		struct rlimit low;
		int opened[512];
		int nopen = 0;
		int lfd = -1;
		int epfd = -1;
		int cfd = -1;
		int sfd = -1;
		int port = 0;
		int got_orig;
		int set_ok;
		int i;

		got_orig = (getrlimit(RLIMIT_NOFILE, &orig) == 0);
		check("读 RLIMIT_NOFILE 成功", got_orig);
		low = orig;
		if (got_orig && low.rlim_cur > 64) low.rlim_cur = 64;
		set_ok = got_orig && (setrlimit(RLIMIT_NOFILE, &low) == 0);
		check("把 RLIMIT_NOFILE 软限压到 64", set_ok);

		rc = make_listener(&lfd, &port);
		check("EMFILE 用例：监听 fd 建立", rc == 0);
		if (rc == 0) {
			epfd = tcp_server_epoll_create();
			cfd = connect_loopback(port);
			check("EMFILE 用例：客户端 connect 成功（连接挂在 backlog 里）",
			      epfd >= 0 && cfd >= 0);

			/* 占满进程的描述符表：open 一直成功直到返回 EMFILE。 */
			while (nopen < (int)(sizeof(opened) / sizeof(opened[0]))) {
				int fd = open("/dev/null", O_RDONLY);
				if (fd < 0) break;
				opened[nopen++] = fd;
			}
			check("描述符被占满（open 最终以 EMFILE 失败）",
			      nopen > 0 && nopen < (int)(sizeof(opened) / sizeof(opened[0])));

			errno = 0;
			rc = tcp_server_accept(lfd, epfd);
			check("描述符耗尽时 accept 返回 -1", rc == -1);
			check("其 errno 是 EMFILE（未被后续步骤覆盖）",
			      errno == EMFILE);
			check("EMFILE 之后集合里没有多出东西",
			      epoll_wait(epfd, &ev, 1, 0) == 0);

			/* 腾出一个描述符，同一个监听 fd 与同一个排队的连接应该能接。 */
			if (nopen > 0) {
				(void)close(opened[--nopen]);
			}
			errno = 0;
			sfd = tcp_server_accept(lfd, epfd);
			check("腾出一个描述符后 accept 成功", sfd >= 0);
			if (sfd >= 0) {
				memset(buf, 'Q', 1);
				(void)write_all(cfd, buf, 1);
				check("恢复后的连接已注册进集合（epoll_wait 报可读）",
				      epoll_wait(epfd, &ev, 1, 100) == 1 &&
				      ev.data.fd == sfd);
				(void)tcp_server_close(sfd, epfd);
			}
		}

		for (i = 0; i < nopen; i++) (void)close(opened[i]);
		if (cfd >= 0) (void)close(cfd);
		if (lfd >= 0) (void)close(lfd);
		if (epfd >= 0) (void)close(epfd);
		if (got_orig) (void)setrlimit(RLIMIT_NOFILE, &orig);
	}

	/*
	 *
	 * 传一个无效的 epfd：accept 与 set_nonblock 都会成功，epoll_add 以
	 * EBADF 失败。库应该关掉新连接、返回 -1 并保留 epoll_ctl 的 errno。
	 * "关掉了"的观测面是 /proc/self/fd 的计数前后一致（漏一个就 +1）。 */
	{
		int lfd = -1;
		int cfd = -1;
		int port = 0;
		int before;
		int after;

		rc = make_listener(&lfd, &port);
		check("注册失败用例：监听 fd 建立", rc == 0);
		if (rc == 0) {
			cfd = connect_loopback(port);
			check("注册失败用例：客户端 connect 成功", cfd >= 0);
			before = open_fd_count();
			errno = 0;
			rc = tcp_server_accept(lfd, -1);
			check("epoll_ctl(ADD) 失败时 accept 返回 -1", rc == -1);
			check("其 errno 是 epoll_ctl 的 EBADF", errno == EBADF);
			after = open_fd_count();
			check("失败的连接 fd 已关闭（fd 计数不变）",
			      before >= 0 && before == after);
		}
		if (cfd >= 0) (void)close(cfd);
		if (lfd >= 0) (void)close(lfd);
	}

	/*
	 *
	 * epoll(7) 规定 EPOLLERR / EPOLLHUP 不受注册掩码影响、总会被报告。
	 * ECONNRESET。驱动依据正是这两件事：识别掩码里的 ERR/HUP 关连接，
	 * 同时不能直接丢弃已经到达的字节。 */
	rc = pair_open(&p);
	check("RST 用例：连接建立", rc == 0);
	if (rc != 0) {
		(void)printf("      建连失败在第 %d 步，errno = %d（%s）\n", -rc, errno,
		             strerror(errno));
		(void)printf("\n检查项 %d，失败 %d\n", total, bad);
		return 1;
	}

	{
		struct linger lg;

		memset(buf, 'R', 5);
		check("RST 用例：客户端先写 5 字节成功", write_all(p.cfd, buf, 5) == 0);
		lg.l_onoff = 1;
		lg.l_linger = 0;	/* close 时发 RST，而不是正常 FIN */
		check("RST 用例：设 SO_LINGER{1,0} 成功",
		      setsockopt(p.cfd, SOL_SOCKET, SO_LINGER, &lg, (socklen_t)sizeof(lg)) == 0);
		(void)close(p.cfd);
		p.cfd = -1;
		sleep_ms(20);

		n = epoll_wait(p.epfd, &ev, 1, 0);
		check("RST 之后 epoll_wait 报告就绪", n == 1);
		check("data.fd 是这条连接", n == 1 && ev.data.fd == p.sfd);
		check("掩码含 EPOLLERR（不受注册掩码影响）",
		      n == 1 && (ev.events & EPOLLERR) != 0);
		check("掩码含 EPOLLHUP（不受注册掩码影响）",
		      n == 1 && (ev.events & EPOLLHUP) != 0);

		stat_reset(&st);
		got = 0;
		errno = 0;
		rc = tcp_server_drain(p.sfd, buf, TCP_SERVER_BUFFER_SIZE,
		                      count_chunk, &st, &got);
		check("RST 之前到达的 5 字节仍被交付",
		      got == 5 && st.bytes == 5 && st.calls == 1);
		check("随后 drain 返回 -1（真错误）", rc == -1);
		check("其 errno 是 ECONNRESET", errno == ECONNRESET);
	}

	pair_drop(&p);

	(void)alarm(0);
	(void)printf("\n检查项 %d，失败 %d\n", total, bad);
	return bad != 0;
}
