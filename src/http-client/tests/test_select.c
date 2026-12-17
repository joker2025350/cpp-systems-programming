#include "httpclient.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/time.h>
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

/* 在本进程内建一对已连上的回环 TCP 描述符。与 tests/test_wire.c、tests/test_idle.c
 * 的同名函数一致；各测试二进制互相独立（不共享 .c），所以这里复制一份。 */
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

/* 被信号打断时把剩余时间再睡一遍（POSIX 规定 nanosleep 会把剩余量写回 ts）。
 * `usleep` 不走：它在 glibc 里藏在 __USE_MISC 之后，-std=c11 严格模式下不声明。 */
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

/* 处理函数里只累加：sig_atomic_t 是 C11 7.14.1.1p5 保证"信号处理函数能原子读写"
 * 的类型，printf / malloc 这些都不是异步信号安全的，不能在处理函数里调用。 */
static volatile sig_atomic_t alarms;

static void on_alarm(int signo) {

	(void)signo;
	alarms++;
}

/* ---------------------------------------- 一、EINTR：打断之后要重来，不是收完 */

static void test_eintr_retried(void) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s) != 0) {
		check("回环上建立一对已连接的描述符（EINTR）", 0);
		return;
	}

	pid_t pid = fork();
	if (pid < 0) {
		check("fork 出对端进程（EINTR）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	if (pid == 0) {
		/* 子进程：先静默 1 秒（让父进程的 select 至少被定时器打断四次），
		 * 再写 5 字节并关闭。用 _exit 而不是 exit：不刷父进程那一侧的 stdio
		 * 缓冲，也不跑 sanitizer 的退出钩子。 */
		(void)close(c);
		msleep(1000);
		if (write_all(s, "hello", 5) != 0) _exit(3);
		(void)close(s);
		_exit(0);
	}

	(void)close(s);

	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_alarm;
	(void)sigemptyset(&sa.sa_mask);
	/* sa_flags = 0 是关键：给了 SA_RESTART，内核会自己把 select 重启，
	 * 本进程根本拿不到 EINTR，这一组就变成了"什么都没测"。 */
	sa.sa_flags = 0;

	struct sigaction old;
	if (sigaction(SIGALRM, &sa, &old) != 0) {
		check("装 SIGALRM 处理函数（无 SA_RESTART）", 0);
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		(void)close(c);
		return;
	}

	/* 200 ms 重复一次：select 每轮 5 秒，必然被打断；重复是为了不依赖第一次
	 * 信号落在哪个时刻。 */
	struct itimerval it;
	memset(&it, 0, sizeof it);
	it.it_interval.tv_sec = 0;
	it.it_interval.tv_usec = 200000;
	it.it_value = it.it_interval;

	alarms = 0;
	if (setitimer(ITIMER_REAL, &it, NULL) != 0) {
		check("挂上 200 ms 的 ITIMER_REAL", 0);
		(void)sigaction(SIGALRM, &old, NULL);
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		(void)close(c);
		return;
	}

	struct timespec t0;
	struct timespec t1;
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);

	char *buf = NULL;
	size_t len = 0;
	int r = http_collect_response(c, &buf, &len);

	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	double elapsed = seconds_between(&t0, &t1);

	/* 先拆定时器再断言：断言里有 printf，而信号随时可能再来一次。 */
	memset(&it, 0, sizeof it);
	(void)setitimer(ITIMER_REAL, &it, NULL);
	(void)sigaction(SIGALRM, &old, NULL);

	/* main 里那个 alarm 已被 setitimer 顶掉，重新挂一个兜住后面的两组。 */
	(void)alarm(20);

	int status = 0;
	(void)waitpid(pid, &status, 0);

	check("对端进程正常退出（EINTR）",
	      WIFEXITED(status) && WEXITSTATUS(status) == 0);
	/* 夹具自检：没有这一项，定时器万一开始得太晚（数据先到），这一组会在
	 * "select 一次都没被打断"的情况下通过，什么也没证明。判据只取"至少一次"：
	 * "重来了一轮"由下面两项（长度 5、耗时 >= 0.9 秒）负责，不在这里重复断言，
	 * 否则坏实现会让同一件事失败两次，读日志时看不出是哪一件先坏。 */
	check("调用期间至少被打断一次（夹具自检）", alarms >= 1);
	check("被打断之后继续收：返回 0 且长度为 5", r == 0 && len == 5);
	check("内容逐字节相同",
	      buf != NULL && len == 5 && memcmp(buf, "hello", 5) == 0);
	/*
	 * 1.0 秒的数据到达。这一项是"重来了一轮"在时间轴上的证据。 */
	check("没有在第一次 EINTR 就返回（耗时 >= 0.9 秒）", elapsed >= 0.9);
	check("耗时没有失控（< 10 秒）", elapsed < 10.0);

	free(buf);
	(void)close(c);
}


static void test_prefix_kept(void) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s) != 0) {
		check("回环上建立一对已连接的描述符（前缀）", 0);
		return;
	}

	/*
	 * 之后掉进 `recv`，非阻塞时拿到 EAGAIN，`len < 0` 那条路会把已收的前缀
	 * `free` 掉——这一项就是为此准备的。 */
	int flags = fcntl(c, F_GETFL);
	if (flags < 0 || fcntl(c, F_SETFL, flags | O_NONBLOCK) < 0) {
		check("把客户端描述符切成非阻塞（夹具自检）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	pid_t pid = fork();
	if (pid < 0) {
		check("fork 出对端进程（前缀）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	if (pid == 0) {
		/* 先送 3 字节，静默 0.9 秒，再送 3 字节并关闭。静默期正是定时器打断
		 * 另有一份整仓 sanitize 在并发跑，"耗时 >= 0.6 秒"那一项失败了一次——
		 * 断言本身没有余量（进调用前的 100 ms 等待被算进了起点之外，期望值正好
		 * 300 ms 余量，且负载只会让耗时变大，不会变小。 */
		(void)close(c);
		if (write_all(s, "abc", 3) != 0) _exit(3);
		msleep(900);
		if (write_all(s, "def", 3) != 0) _exit(3);
		(void)close(s);
		_exit(0);
	}

	(void)close(s);

	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_alarm;
	(void)sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;

	struct sigaction old;
	if (sigaction(SIGALRM, &sa, &old) != 0) {
		check("装 SIGALRM 处理函数（前缀，无 SA_RESTART）", 0);
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		(void)close(c);
		return;
	}

	/* 400 ms 之后第一次响，之后每 400 ms 一次。 */
	struct itimerval it;
	memset(&it, 0, sizeof it);
	it.it_interval.tv_sec = 0;
	it.it_interval.tv_usec = 400000;
	it.it_value = it.it_interval;

	alarms = 0;
	if (setitimer(ITIMER_REAL, &it, NULL) != 0) {
		check("挂上 400 ms 的 ITIMER_REAL（前缀）", 0);
		(void)sigaction(SIGALRM, &old, NULL);
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		(void)close(c);
		return;
	}

	/* 等 100 ms 再进调用：让第一轮的 `select` 一定看得见 "abc"。没有这一步，
	 * 第一次信号可能落在"一个字节都还没收到"的时候，这一组就退化成第一组，
	 * 而"前缀被丢弃"这件事根本没被踩到。
	 *
	  */
	struct timespec t0;
	struct timespec t1;
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);

	msleep(100);

	char *buf = NULL;
	size_t len = 0;
	int r = http_collect_response(c, &buf, &len);

	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	double elapsed = seconds_between(&t0, &t1);

	memset(&it, 0, sizeof it);
	(void)setitimer(ITIMER_REAL, &it, NULL);
	(void)sigaction(SIGALRM, &old, NULL);
	(void)alarm(20);

	int status = 0;
	(void)waitpid(pid, &status, 0);

	check("对端进程正常退出（前缀）",
	      WIFEXITED(status) && WEXITSTATUS(status) == 0);
	check("打断之后前缀没丢：返回 0 且长度为 6", r == 0 && len == 6);
	check("内容逐字节相同（abc + def）",
	      buf != NULL && len == 6 && memcmp(buf, "abcdef", 6) == 0);
	/*
	  */
	check("耗时越过静默期（>= 0.6 秒）", elapsed >= 0.6);

	free(buf);
	(void)close(c);
}

/* ------------------------------------ 三、真出错：返回 -1，前缀不当成"收完了" */

static void test_hard_error(void) {

	int fd = open("/dev/null", O_RDONLY);
	check("拿到一个可用的描述符（/dev/null）", fd >= 0);
	if (fd < 0) return;

	(void)close(fd);

	/* 夹具自检：编号此刻必须是关的。别处泄漏的描述符会让 select 正常等满
	 * 5 秒，本组的三项断言就会以"结论反了"的方式失败，而不是以"夹具坏了"
	 * 的方式失败。 */
	errno = 0;
	check("夹具自检：该编号在调用前确实是关的（EBADF）",
	      fcntl(fd, F_GETFD) < 0 && errno == EBADF);

	/* 出参先放哨兵：函数入口会把它们置 NULL / 0，这里要能看出它真的置了。 */
	char dummy = 0;
	char *buf = &dummy;
	size_t len = 999;

	errno = 0;
	int r = http_collect_response(fd, &buf, &len);

	check("select 因 EBADF 失败时返回 -1", r == -1);
	check("失败时出参置空：buf 为 NULL、len 为 0", buf == NULL && len == 0);
	check("errno 保留了失败原因（EBADF）", errno == EBADF);
}

int main(void) {

	/* 硬上限。前两组各约 1 秒，第三组瞬间完成；20 秒只用来兜住"EINTR 重来
	 * 写成死循环"这类坏实现。注意前两组会把这个定时器换成自己的重复定时器，
	 * 每组结束时再挂回 20 秒。 */
	(void)alarm(20);

	test_eintr_retried();
	test_prefix_kept();
	test_hard_error();

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
