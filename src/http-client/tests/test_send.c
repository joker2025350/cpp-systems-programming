/*
 * test_send.c —— `send` 的短写必须续写（2026-12-12，第 11 条的靶子）
 *
 * 第 11 条原来是这一行：
 *
 *     send(sockfd, buffer, (size_t)n, 0);
 *
 * 返回值丢掉。POSIX 对 `send` 的规定是成功时返回**实际写出的字节数**，允许短写
 * （返回值小于请求长度）；剩下的字节没有进内核，对端收到的是半个请求行或残缺的
 * 头部。`send` 只保证"写进内核缓冲"，不保证"对端收到"，更不保证"一次写完"。
 *
 * 为什么这条在原来的用例里全都看不见：请求只有几十字节，而默认发送缓冲是
 * 16 KiB 量级，回环上一次 `send` 就把整份请求拷进内核了。**靶子必须让"一次写不完"
 * 成为必然**，做法是把两端的内核缓冲都压到 4 KiB，再写 64 KiB：
 *
 *   - `SO_SNDBUF` 与 `SO_RCVBUF` 都是"内核会取整并翻倍"的提示值（Linux 里
 *     `setsockopt` 之后 `/proc/sys/net/core/wmem_min` 与 TCP 的窗口缩放都会影响
 *     实际值），所以用例不假设它们精确等于 4 KiB，只假设"64 KiB 远超两者之和"。
 *   - 客户端描述符用 `http_set_nonblock` 切成非阻塞——这是 `http_create_socket`
 *     实际交出来的形态。缓冲满时 `send` 返回 -1 并置 `EAGAIN`，旧写法连"写了
 *     多少"都不知道，新写法 `select` 等可写再续。
 *
 * 四组用例，观测面各不同：
 *
 *   一、**短写靶子自检**：同一份配置下裸调一次 `send`，断言 `0 < n < 64 KiB`。
 *       没有这一项，后面各组可能在"其实一次就写完了"的机器上通过，什么也没证明。
 *   二、**64 KiB 全部送达**：fork 一个子进程当读端（它必须同时读，否则父进程会
 *       在"等可写"上停住——这正是被测行为本身），父进程 `http_send_all(…, 5000)`；
 *       子进程把收到的字节数与 FNV-1a 校验和通过管道交回来。断言返回 0、字节数、
 *       校验和三者都对。缓冲只有 8 KiB 量级而写了 64 KiB，这个用例通过就意味着
 *       循环至少转了十几圈——一次 `send` 在物理上不可能完成。
 *   三、**预算为 0（不设上限）时照样写完**：同一份输入，子进程延迟 300 ms 才开始
 *       读，父进程传 `timeout_ms = 0`，期间 `select` 无限等可写。这一项钉的是
 *       "`<= 0` 表示无上限"这个分支，没有它，把 `<= 0` 也当成"立刻超时"照样能过
 *       第二组。
 *   四、**对端不读：按预算失败，且预算不被信号延长**。两组：
 *       - 对端（同进程里那个 `accept` 出来的描述符）一个字节都不读，预算 300 ms，
 *         断言返回 -1、`errno == ETIMEDOUT`、耗时落在 0.25 ~ 1.5 秒。
 *       - 挂一个**没有 SA_RESTART** 的 60 ms 重复 `SIGALRM`，预算 600 ms，断言
 *         仍然失败、耗时 ≥ 0.55 秒（没有在第一次信号就报错）且 < 1.6 秒（预算
 *         没有被信号一次次重置——那会让它永不返回，靠 `alarm` 兜住）。
 *
 * 钉不住的：**真实请求路径上的短写**。`http_send_request` 的请求只有几十字节，
 * 要让它短写就得把发送缓冲压到比请求还小，而那已经不是"同一份代码的常规形态"。
 * 所以这里验的是"循环本身正确"，请求路径的正确性是"它现在走这条循环"这一事实
 * 加上来的——写在这里，不冒充"端到端验过短写"。
 *
 * 代价：实测约 2.8 秒。其中 0.3 秒与 0.6 秒是两组超时用例，另两秒是两次 64 KiB
 * 传输——4 KiB 的接收窗口把一次传输切成几十个往返，而 Nagle 与延迟 ACK 让每个往返
 * 按几十毫秒走。这个数字是量出来的，不是估的（第一版载荷取 128 KiB，四秒）。
 *
 * 用法：./bin/test_send
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 */

#include "httpclient.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* 64 KiB：远超 4 KiB 的两份内核缓冲之和，一次 `send` 不可能写完。 */
#define PAYLOAD		(64u * 1024u)

/* 两端各压到 4 KiB。内核会取整并翻倍，用例不假设精确值，只依赖"64 KiB 装不下"。 */
#define SMALL_BUF	4096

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

/* 在本进程内建一对已连上的回环 TCP 描述符，并把两端的缓冲压到 bufsize。
 * 与 test_wire / test_idle / test_select 的同名函数一致；各测试二进制互相独立
 * （不共享 .c），所以这里复制一份。 */
static int loopback_pair(int *client, int *peer, int bufsize) {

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

	(void)setsockopt(c, SOL_SOCKET, SO_SNDBUF, &bufsize, (socklen_t)sizeof bufsize);
	(void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, &bufsize, (socklen_t)sizeof bufsize);

	*client = c;
	*peer = s;
	return 0;
}

/* FNV-1a 64 位：子进程只回传"字节数 + 一个校验和"，不为"怎么把 64 KiB 传回来"
 * 再引入一段与库无关的协议。 */
#define FNV_INIT	1469598103934665603ULL

static unsigned long long fnv1a(unsigned long long h, const unsigned char *p, size_t n) {

	for (size_t i = 0; i < n; i++) {
		h ^= (unsigned long long)p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

/* 子进程交回来的东西。定长结构体走管道：让子进程打一行字再由父进程解析，等于把
 * 两处与库无关的解析错误引进用例。 */
struct report {
	long long got;
	unsigned long long hash;
	int eof;
};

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
 * 的类型，printf / malloc 这些都不是异步信号安全的。
 *
 * 但只有累加不够：本组用例用 `setitimer` 装了一个 60 ms 的重复定时器，它**顶掉了**
 * `main` 里那个 `alarm(20)`。于是"预算被信号重置、循环永不返回"这类坏实现会一直
 * 挂着，`make test` 卡死而不是失败（2026-12-12 的变异检验第一次就是这么挂住的）。
 * 兜底只能放进处理函数里：`_exit` 是 POSIX 列出的异步信号安全函数之一，可以在这里
 * 调用。上限取 40 次 × 60 ms = 2.4 秒，远大于 600 ms 的预算，正常路径碰不到。 */
static volatile sig_atomic_t alarms;

static void on_alarm(int signo) {

	(void)signo;
	alarms++;
	if (alarms > 40) _exit(142);
}

/* 子进程：读端。delay_ms > 0 时先睡一会儿，用来构造"父进程等可写"的窗口。
 * 用 `_exit` 而不是 `exit`：不刷父进程那一侧的 stdio 缓冲，也不跑 sanitizer 的
 * 退出钩子。所有失败路径都用非零退出码，父进程的 WEXITSTATUS 断言自然会报。 */
static void reader_child(int fd, int wfd, long delay_ms) {

	struct report rep;
	rep.got = 0;
	rep.hash = FNV_INIT;
	rep.eof = 0;

	if (delay_ms > 0) msleep(delay_ms);

	size_t cap = 65536;
	unsigned char *buf = malloc(cap);
	if (buf == NULL) _exit(4);

	for (;;) {
		ssize_t n = read(fd, buf, cap);
		if (n == 0) {
			rep.eof = 1;
			break;
		}
		if (n < 0) {
			if (errno == EINTR) continue;
			break;
		}
		rep.hash = fnv1a(rep.hash, buf, (size_t)n);
		rep.got += (long long)n;
	}

	free(buf);

	const char *p = (const char *)&rep;
	size_t off = 0;
	while (off < sizeof rep) {
		ssize_t w = write(wfd, p + off, sizeof rep - off);
		if (w <= 0) _exit(5);
		off += (size_t)w;
	}

	_exit(0);
}

/* 父进程：把定长结构体读完。读不满就是子进程出事，返回 0。 */
static int read_report(int fd, struct report *rep) {

	char *p = (char *)rep;
	size_t off = 0;
	while (off < sizeof *rep) {
		ssize_t n = read(fd, p + off, sizeof *rep - off);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) continue;
			return 0;
		}
		off += (size_t)n;
	}
	return 1;
}

static unsigned char *make_payload(void) {

	unsigned char *p = malloc(PAYLOAD);
	if (p == NULL) return NULL;

	/* 每个字节都不同、可复算：内容错了会同时反映在长度与校验和上。 */
	for (size_t i = 0; i < PAYLOAD; i++) {
		p[i] = (unsigned char)((i * 31u + 7u) & 0xffu);
	}
	return p;
}

/* --------------------------- 一、夹具自检：一次性 send 确实写不满 */

static void test_short_write_exists(const unsigned char *payload) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s, SMALL_BUF) != 0) {
		check("回环上建立一对已连接的描述符（短写自检）", 0);
		return;
	}

	if (http_set_nonblock(c) != 0) {
		check("把客户端描述符切成非阻塞（短写自检）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	errno = 0;
	ssize_t n = send(c, payload, PAYLOAD, 0);

	/* 这一项是"靶子成立"的唯一证据。n == -1（EAGAIN）也说明"没写完"，但那样
	 * 就看不出"短写"这个具体形态，所以两项分开断言。 */
	check("夹具自检：一次性 send 写出了至少一个字节", n > 0);
	check("夹具自检：一次性 send 写不满 64 KiB（短写确实会发生）",
	      n > 0 && (size_t)n < PAYLOAD);

	(void)close(s);
	(void)close(c);
}

/* ------------------- 二、64 KiB 全部送达（有预算 5 秒，读端立即开始读） */

static void test_full_write(const unsigned char *payload) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s, SMALL_BUF) != 0) {
		check("回环上建立一对已连接的描述符（全量写出）", 0);
		return;
	}

	if (http_set_nonblock(c) != 0) {
		check("把客户端描述符切成非阻塞（全量写出）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	int pfd[2];
	if (pipe(pfd) != 0) {
		check("建立回传用的管道（全量写出）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	pid_t pid = fork();
	if (pid < 0) {
		check("fork 出读端进程（全量写出）", 0);
		(void)close(pfd[0]);
		(void)close(pfd[1]);
		(void)close(s);
		(void)close(c);
		return;
	}

	if (pid == 0) {
		(void)close(c);
		(void)close(pfd[0]);
		reader_child(s, pfd[1], 0);
	}

	/* 父进程这一侧只留客户端描述符：对端那份必须关掉，否则子进程读不到 EOF。 */
	(void)close(s);
	(void)close(pfd[1]);

	struct timespec t0;
	struct timespec t1;
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);

	int r = http_send_all(c, payload, PAYLOAD, 5000);

	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	int saved = errno;

	/* 先关再读：不关的话子进程永远等不到 EOF，`read_report` 会一直挂着。 */
	(void)close(c);

	struct report rep;
	memset(&rep, 0, sizeof rep);
	int got_report = read_report(pfd[0], &rep);
	(void)close(pfd[0]);

	int status = 0;
	(void)waitpid(pid, &status, 0);

	check("64 KiB 全部写出：返回 0", r == 0);
	check("读端子进程正常退出", WIFEXITED(status) && WEXITSTATUS(status) == 0);
	check("子进程交回了结果", got_report && rep.eof);
	check("对端收到的字节数等于写入的字节数",
	      rep.got == (long long)PAYLOAD);
	check("内容逐字节相同（FNV-1a 校验和相等）",
	      rep.hash == fnv1a(FNV_INIT, payload, PAYLOAD));

	if (r != 0) {
		(void)printf("      （失败时 errno = %d）\n", saved);
	}
}

/* ------------- 三、预算为 0 = 不设上限：读端晚 300 ms 才开始读，仍然写完 */

static void test_unbounded_wait(const unsigned char *payload) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s, SMALL_BUF) != 0) {
		check("回环上建立一对已连接的描述符（无上限）", 0);
		return;
	}

	if (http_set_nonblock(c) != 0) {
		check("把客户端描述符切成非阻塞（无上限）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	int pfd[2];
	if (pipe(pfd) != 0) {
		check("建立回传用的管道（无上限）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	pid_t pid = fork();
	if (pid < 0) {
		check("fork 出读端进程（无上限）", 0);
		(void)close(pfd[0]);
		(void)close(pfd[1]);
		(void)close(s);
		(void)close(c);
		return;
	}

	if (pid == 0) {
		(void)close(c);
		(void)close(pfd[0]);
		reader_child(s, pfd[1], 300);
	}

	(void)close(s);
	(void)close(pfd[1]);

	/* timeout_ms = 0：只在 select 里无限等可写。读端 300 ms 后才开始读，
	 * 所以这一次至少要跨过一轮"等可写"才会成功。 */
	int r = http_send_all(c, payload, PAYLOAD, 0);

	(void)close(c);

	struct report rep;
	memset(&rep, 0, sizeof rep);
	int got_report = read_report(pfd[0], &rep);
	(void)close(pfd[0]);

	int status = 0;
	(void)waitpid(pid, &status, 0);

	check("timeout_ms = 0（不设上限）时仍然写完", r == 0);
	check("读端子进程正常退出（无上限）",
	      WIFEXITED(status) && WEXITSTATUS(status) == 0);
	check("对端收到全部 64 KiB（无上限）",
	      got_report && rep.eof && rep.got == (long long)PAYLOAD);
}

/* ------------------------- 四之一、对端不读：预算耗尽即失败，不挂住 */

static void test_timeout(const unsigned char *payload) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s, SMALL_BUF) != 0) {
		check("回环上建立一对已连接的描述符（超时）", 0);
		return;
	}

	if (http_set_nonblock(c) != 0) {
		check("把客户端描述符切成非阻塞（超时）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

	/* 对端（s）不读也不关：内核会一直把数据排在对端接收队列里，发送缓冲满了
	 * 就只有 EAGAIN。这正是"对端收得慢"的形态。载荷必须是 64 KiB——十来个
	 * 字节的话第一轮 `send` 就写完了，根本走不到等可写那一步。 */
	struct timespec t0;
	struct timespec t1;
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);

	errno = 0;
	int r = http_send_all(c, payload, PAYLOAD, 300);
	int saved = errno;

	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	double elapsed = seconds_between(&t0, &t1);

	check("对端不读时返回 -1", r == -1);
	check("预算耗尽时 errno 为 ETIMEDOUT", r == -1 && saved == ETIMEDOUT);
	check("耗时落在预算附近（0.25 ~ 1.5 秒）", elapsed >= 0.25 && elapsed < 1.5);

	(void)close(s);
	(void)close(c);
}

/* ----------------- 四之二、预算不被 EINTR 延长（整次调用的上限） */

static void test_timeout_under_signals(const unsigned char *payload) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s, SMALL_BUF) != 0) {
		check("回环上建立一对已连接的描述符（信号）", 0);
		return;
	}

	if (http_set_nonblock(c) != 0) {
		check("把客户端描述符切成非阻塞（信号）", 0);
		(void)close(s);
		(void)close(c);
		return;
	}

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
		(void)close(s);
		(void)close(c);
		return;
	}

	struct itimerval it;
	memset(&it, 0, sizeof it);
	it.it_interval.tv_sec = 0;
	it.it_interval.tv_usec = 60000;		/* 每 60 ms 一次 */
	it.it_value = it.it_interval;

	alarms = 0;
	if (setitimer(ITIMER_REAL, &it, NULL) != 0) {
		check("挂上 60 ms 的 ITIMER_REAL", 0);
		(void)sigaction(SIGALRM, &old, NULL);
		(void)close(s);
		(void)close(c);
		return;
	}

	struct timespec t0;
	struct timespec t1;
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);

	errno = 0;
	int r = http_send_all(c, payload, PAYLOAD, 600);
	int saved = errno;

	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	double elapsed = seconds_between(&t0, &t1);

	/* 先拆定时器再断言：断言里有 printf，而信号随时可能再来一次。 */
	memset(&it, 0, sizeof it);
	(void)setitimer(ITIMER_REAL, &it, NULL);
	(void)sigaction(SIGALRM, &old, NULL);

	/* main 里那个 alarm 已被 setitimer 顶掉，重新挂一个兜住后面。 */
	(void)alarm(20);

	check("调用期间至少被打断一次（夹具自检）", alarms >= 1);
	check("被反复打断仍然按预算失败（-1 且 errno == ETIMEDOUT）",
	      r == -1 && saved == ETIMEDOUT);
	/* 预算按墙上时钟算：信号不延长它。若实现改成"每轮重新起算 600 ms"，
	 * 60 ms 一个信号会让它永不返回，这一项与下一项都会以超时形态失败。 */
	check("没有在第一次信号就返回（耗时 >= 0.55 秒）", elapsed >= 0.55);
	check("预算没有被信号延长（耗时 < 1.6 秒）", elapsed < 1.6);

	(void)close(s);
	(void)close(c);
}

/* -------------------------------------------- 五、入参边界（不碰网络） */

static void test_edges(void) {

	/* len == 0：一个字节都不该写，描述符非法也不该被碰。 */
	check("len == 0 返回 0（不碰描述符）", http_send_all(-1, NULL, 0, 100) == 0);
	check("buf 为 NULL 而 len > 0 返回 -1", http_send_all(-1, NULL, 1, 100) == -1);

	/* fd 非法：本函数不预设检查，靠 send 自己以 EBADF 失败——errno 因此是
	 * 内核给的，不是这里编的。 */
	errno = 0;
	int r = http_send_all(-1, "x", 1, 100);
	check("fd 非法时返回 -1 且 errno == EBADF", r == -1 && errno == EBADF);
}

int main(void) {

	/* 硬上限：四组用例合计约 1.5 秒，20 秒只用来兜住"预算被重置"这类会让
	 * 循环永不返回的坏实现——宁可被信号杀掉、让 make 看到非零退出码，
	 * 也不要挂住整条构建。 */
	(void)alarm(20);

	unsigned char *payload = make_payload();
	if (payload == NULL) {
		(void)printf("FAIL  构造 64 KiB 载荷\n检查项 1，失败 1\n");
		return 1;
	}

	test_short_write_exists(payload);
	test_full_write(payload);
	test_unbounded_wait(payload);
	test_timeout(payload);
	test_timeout_under_signals(payload);
	test_edges();

	free(payload);

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
