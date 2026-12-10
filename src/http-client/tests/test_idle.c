/*
 * test_idle.c —— `select` 的等待状态是每轮新建的（2026-12-10，第 7、8 条的靶子）
 *
 * 第 7 条的错法是循环外只赋一次 `timeval`：Linux 的 `select` 会把它改写成"剩余
 * 时间"（POSIX 只说"返回后内容未指定"，`select(2)` 的 BUGS 一节明确写了要每轮
 * 重新赋值），于是第二轮拿到的是"5 秒减去上一轮等过的时间"，几轮之后归零。
 * 修完之后 5 秒的含义变成"相邻两次数据之间最长等多久"，整次调用的总时长没有
 * 上界——对端只要每 5 秒内还送一个字节，就一直收下去。
 *
 * 这条差别只在"对端分多次、慢慢送"时露出来：一次性写完再关，第一轮就把数据
 * 收全，timeval 里剩下多少都无所谓。所以两个用例都要一个在**同一时刻**往对端
 * 写字节的角色——同一进程里做不到（`http_collect_response` 会阻塞），这里用
 * `fork`：子进程当对端，父进程调库。
 *
 *   一、分四块送，间隔 1.8 秒。第四块在总量的第 5.4 秒到达，越过旧实现的 5 秒
 *       硬顶：旧实现返回前三块（15 字节）且总耗时约 5.0 秒，新实现拿全 20 字节、
 *       总耗时约 5.4 秒。断言"长度 20"与"总耗时 >= 5.2 秒"两项同时钉住这件事——
 *       只看长度的话，"超时被取消"也能通过；只看耗时的话，"睡满 5.4 秒再返回
 *       空串"也能通过。
 *   二、对端送一块之后保持静默、不关闭。这时唯一的结束条件是空闲超时，断言总耗时
 *       落在 5 秒附近（4.9 ~ 8.0 秒）。没有这一项，"每轮重建"可以退化成"永不
 *       超时"，第一项照样通过。
 *
 * 第 8 条（`fd_set` 不重建）在本函数里没有独立的行为观测面：Linux 的 `select`
 * 只保留仍然就绪的位，而这个描述符每一轮都就绪，所以旧写法在 Linux 上是侥幸
 * 正确。它的证据是代码形态与一处变异检验（重建之后忘了 `FD_SET` → 本文件第一项
 * 失败），记在 README 第 5 节。
 *
 * 代价：本文件是整个 test 目标里唯一按秒计的，两项合计约 11 秒。`alarm(30)` 是
 * 硬上限：真出现"永不返回"（比如 recv 退化成阻塞）时，宁可被 SIGALRM 杀掉、
 * 让 make 看到非零退出码，也不要挂住整条构建。
 *
 * 用法：./bin/test_idle
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 */

#include "httpclient.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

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

/* 在本进程内建一对已连上的回环 TCP 描述符。与 tests/test_wire.c 的同名函数一致；
 * 各测试二进制互相独立（不共享 .c），所以这里复制一份而不是提到公共文件里。 */
static int loopback_pair(int *client, int *peer) {

	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) return -1;

	struct sockaddr_in sin = {0};
	sin.sin_family = AF_INET;
	sin.sin_port = 0;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	if (bind(lfd, (struct sockaddr *)&sin, (socklen_t)sizeof sin) != 0) {
		(void)close(lfd);
		return -1;
	}
	if (listen(lfd, 1) != 0) {
		(void)close(lfd);
		return -1;
	}

	socklen_t slen = (socklen_t)sizeof sin;
	if (getsockname(lfd, (struct sockaddr *)&sin, &slen) != 0) {
		(void)close(lfd);
		return -1;
	}

	int c = socket(AF_INET, SOCK_STREAM, 0);
	if (c < 0) {
		(void)close(lfd);
		return -1;
	}
	if (connect(c, (struct sockaddr *)&sin, (socklen_t)sizeof sin) != 0) {
		(void)close(c);
		(void)close(lfd);
		return -1;
	}

	int s = accept(lfd, NULL, NULL);
	(void)close(lfd);

	if (s < 0) {
		(void)close(c);
		return -1;
	}

	*client = c;
	*peer = s;
	return 0;
}

static int write_all(int fd, const char *p, size_t n) {

	size_t off = 0;
	while (off < n) {
		ssize_t w = write(fd, p + off, n - off);
		if (w <= 0) return -1;
		off += (size_t)w;
	}
	return 0;
}

/* nanosleep 而不是 usleep：`usleep` 在 glibc 里藏在 __USE_MISC 之后，-std=c11
 * 严格模式下不声明；`nanosleep` 是 POSIX 的接口。本文件用到的 fork / waitpid /
 * kill / clock_gettime / CLOCK_MONOTONIC / alarm 全都是 POSIX 的，而 -std=c11
 * 会把 __STRICT_ANSI__ 打开、glibc 因此一个 feature test macro 都不给——
 * 所以这一份二进制由 Makefile 单独加 `-D_POSIX_C_SOURCE=200809L`（库本身仍然
 * 不要任何宏）。被信号打断时按 POSIX 的规定把剩余时间再睡一遍。 */
static void msleep(long ms) {

	struct timespec ts;
	ts.tv_sec = (time_t)(ms / 1000);
	ts.tv_nsec = (ms % 1000) * 1000000L;

	while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
		/* 剩余时间已被写回 ts，继续睡 */
	}
}

static double seconds_between(const struct timespec *a, const struct timespec *b) {

	double s = (double)(b->tv_sec - a->tv_sec);
	double ns = (double)(b->tv_nsec - a->tv_nsec) / 1000000000.0;
	return s + ns;
}

/* -------------------------------------------------- 一、分四块送，间隔 1.8 秒 */

static void test_budget_per_round(void) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s) != 0) {
		check("回环上建立一对已连接的描述符（分块）", 0);
		return;
	}

	pid_t pid = fork();
	if (pid < 0) {
		check("fork 出对端进程（分块）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	if (pid == 0) {
		/* 子进程：对端。四块各 5 字节，块间睡 1.8 秒，写完就关闭（发 FIN）。
		 * 用 _exit 而不是 exit：不刷父进程那一侧的 stdio 缓冲，也不跑
		 * sanitizer 的退出钩子（dns-client 的假服务器踩过同一处，见 12-01）。 */
		(void)close(c);
		char msg[5];
		for (int i = 0; i < 4; i++) {
			if (i > 0) msleep(1800);
			memset(msg, 'a' + i, sizeof msg);
			if (write_all(s, msg, sizeof msg) != 0) _exit(3);
		}
		(void)close(s);
		_exit(0);
	}

	(void)close(s);

	struct timespec t0;
	struct timespec t1;
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);

	char *buf = NULL;
	size_t len = 0;
	int r = http_collect_response(c, &buf, &len);

	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	double elapsed = seconds_between(&t0, &t1);

	int status = 0;
	(void)waitpid(pid, &status, 0);

	check("对端进程正常退出（每块都写成功）",
	      WIFEXITED(status) && WEXITSTATUS(status) == 0);
	check("四块全部收到：返回 0 且长度为 20", r == 0 && len == 20);
	check("四块内容与顺序逐字节相同",
	      buf != NULL && len == 20 &&
	      memcmp(buf, "aaaaabbbbbcccccddddd", 21) == 0);
	/* 第四块在总量的第 5.4 秒到达。>= 5.2 秒说明调用越过了旧实现那个 5 秒总预算，
	 * 而长度 20 说明越过去之后确实还收到了东西。 */
	check("总耗时越过旧实现的 5 秒硬顶（>= 5.2 秒）", elapsed >= 5.2);
	check("总耗时没有失控（< 10 秒）", elapsed < 10.0);

	free(buf);
	(void)close(c);
}

/* -------------------------------------------- 二、对端静默：空闲超时仍然生效 */

static void test_idle_timeout(void) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s) != 0) {
		check("回环上建立一对已连接的描述符（静默对端）", 0);
		return;
	}

	pid_t pid = fork();
	if (pid < 0) {
		check("fork 出对端进程（静默对端）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	if (pid == 0) {
		/* 子进程：送 5 字节，然后保持连接、什么都不做。睡 15 秒而不是永久
		 * pause()：万一父进程被 alarm 杀掉，这个子进程也会自己退出，不留下
		 * 一个永远挂着的进程。 */
		(void)close(c);
		if (write_all(s, "hello", 5) != 0) _exit(3);
		msleep(15000);
		_exit(0);
	}

	(void)close(s);

	struct timespec t0;
	struct timespec t1;
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);

	char *buf = NULL;
	size_t len = 0;
	int r = http_collect_response(c, &buf, &len);

	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	double elapsed = seconds_between(&t0, &t1);

	/* 对端不关闭，只能由空闲超时结束；收拾掉还在睡的子进程。 */
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, NULL, 0);

	check("对端静默时返回 0、长度 5", r == 0 && len == 5);
	check("内容逐字节相同", buf != NULL && len == 5 && memcmp(buf, "hello", 6) == 0);
	check("空闲超时在 5 秒附近触发（4.9 ~ 8.0 秒）",
	      elapsed >= 4.9 && elapsed <= 8.0);

	free(buf);
	(void)close(c);
}

int main(void) {

	/* 硬上限：两项合法等待合计约 11 秒，30 秒只用来兜住"永不返回"的坏实现。 */
	(void)alarm(30);

	test_budget_per_round();
	test_idle_timeout();

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
