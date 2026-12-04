/*
 * test_net.c —— 连接管理与完整往返的离线用例
 *（2026-11-30 起，2026-12-01 加假服务器，2026-12-02 加配对）
 *
 * 这一层要断言的东西全都可以在本机造出来，不需要外网，也不需要真正的 DNS
 * 服务器。对端有三种扮演方式：
 *
 *   不回包的：bind 一个回环 UDP socket 之后不理它。内核照样把数据报排进它的
 *             接收队列、不回 ICMP，发送方就卡在 recvfrom 上——这是"服务器不
 *             回包"这个场景，用来断言超时；
 *   会回包的：同一个 socket，fork 一个子进程替它收请求、按固定字节回应答
 *             （2026-12-01 加）。这是"查询→应答→解析"的完整往返，用来断言
 *             解析结果、返回值是收到的字节数、以及 NXDOMAIN 不算失败；
 *   会按脚本回多份的：同一个子进程按顺序发一串应答，每份可以指定"ID 用请求
 *             里的值"还是"故意改错"（2026-12-02 加）。这是唯一能验证
 *             "客户端丢掉配不上的数据报、继续等下一份"的手段。
 *
 * 2026-11-30 那批（沉默对端、无人监听、参数契约）钉住四件事：
 *   1. 沉默的对端让查询以 DNS_ERR_TIMEOUT 结束，而且确实等满了设定的上限
 *      （短于上限说明没设 SO_RCVTIMEO，长于上限说明超时没生效）；
 *   2. 请求报文真的发出去了：对着对端收到的那条数据报逐字节断言，
 *      与 test_message.c 断言"构造出来的字节"是两条独立的路径；
 *   3. "没人回"与"没人听"是两个码：回环上未监听的 UDP 端口会收到内核的
 *      ICMP port unreachable，recvfrom 以 ECONNREFUSED 失败，返回 -1 而不是
 *      DNS_ERR_TIMEOUT；
 *   4. 参数与出参的契约：地址串非法、指针为 NULL 时返回 -1，函数入口无条件
 *      清空两个出参（调用前故意把它们写成非初值）。
 *
 * 2026-12-01 那批（假服务器）钉住另外三件事：
 *   5. 收到应答之后的返回值与出参：返回值是**收到的字节数**（不是 0、也不是
 *      记录条数），出参里是解析出来的域名、地址、TTL——TTL 用 604800 秒，
 *      所以"只读低 2 字节"会得 14976、"只读高 2 字节"会得 9，三种读法互不
 *      相同，这条断言能区分它们；
 *   6. ANCOUNT=0（NXDOMAIN）走完整条链路时返回收到的字节数、出参为"没有
 *      记录"，而不是 -1——"服务器说有、但是零条"与"报文坏了"必须分开；
 *   7. timeout_ms <= 0（不设上限）不会把一次有应答的查询判成超时。这条只有
 *      在"对端会回包"时才有意义：没有应答时，"不设上限"与"上限特别长"在外部
 *      观察上无法区分。
 *
 * 2026-12-02 那批（配对）钉住三件事：
 *   8. 先到的那份应答 ID 不对时，客户端丢掉它、继续等，最终用的是后到的那份
 *      ——两份应答的地址与 TTL 都不同，所以"用了哪一份"是可判定的，而不是
 *      两份内容一样时"看起来也对"；
 *   9. 只有 ID 不对的应答时，在预算内等到超时，而不是把旧应答当结果交出去；
 *  10. QNAME 不对的应答、以及没有问题段（QDCOUNT=0）的应答同样不算数。
 *
 * 仍然测不了的：真实服务器。它回什么不是断言的输入——所有应答字节都是本文件
 * 里的常量，手工按 RFC 1035 §4.1 编码，与 testdata/ 那些固定字节同源。
 *
 * 全部用例只碰 127.0.0.1，不需要外网，也不需要 root（绑的是临时端口）。
 *
 * 编译：make test（链接 bin/libdnsclient.a，不重复编译模块源码）
 * 用法：./test_net
 */

#include "dnsclient.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

static int g_checks   = 0;
static int g_failures = 0;

static void pass(const char *name) {
	(void)printf("ok    %s\n", name);
}

static void fail(const char *name, const char *detail) {
	g_failures++;
	(void)printf("FAIL  %-52s %s\n", name, detail);
}

static void expect_int(const char *name, int got, int want) {
	g_checks++;
	if (got != want) {
		char buf[96];
		(void)snprintf(buf, sizeof(buf), "得到 %d，期望 %d", got, want);
		fail(name, buf);
		return;
	}
	pass(name);
}

static void expect_str(const char *name, const char *got, const char *want) {
	g_checks++;
	if (got == NULL || strcmp(got, want) != 0) {
		char buf[256];
		(void)snprintf(buf, sizeof(buf), "得到 \"%s\"，期望 \"%s\"",
		               (got == NULL) ? "(NULL)" : got, want);
		fail(name, buf);
		return;
	}
	pass(name);
}

/* 逐字节比对，失败时报第一个不同的偏移——"不一致"本身没有信息量，
 * 差在第几个字节才有。 */
static void expect_bytes(const char *name, const unsigned char *got,
                         const unsigned char *want, size_t n) {
	size_t i;

	g_checks++;
	for (i = 0; i < n; i++) {
		if (got[i] != want[i]) {
			char buf[128];
			(void)snprintf(buf, sizeof(buf), "第 %zu 字节是 0x%02x，期望 0x%02x",
			               i, (unsigned)got[i], (unsigned)want[i]);
			fail(name, buf);
			return;
		}
	}
	pass(name);
}

/* 单调时钟的差值，单位毫秒。用 CLOCK_MONOTONIC 而不是 CLOCK_REALTIME：
 * 后者会随系统时间调整跳变，测"等了多久"时可能算出负数。 */
static long ms_between(const struct timespec *a, const struct timespec *b) {
	long sec  = (long)(b->tv_sec - a->tv_sec);
	long nsec = (long)(b->tv_nsec - a->tv_nsec);

	return sec * 1000L + nsec / 1000000L;
}

/* 在回环上 bind 一个 UDP socket 并把端口写进 *port 返回。端口取 0，让内核挑
 * 一个空闲的临时端口——固定端口会和别的用例、别的进程撞车，撞车时的报错
 * （EADDRINUSE）看起来像"功能坏了"。
 *
 * 这个 socket 之后怎么用由调用方决定：不读就是沉默对端，交给子进程读就是
 * 假服务器。 */
static int bind_loopback_udp(unsigned short *port) {
	struct sockaddr_in addr;
	socklen_t len = (socklen_t)sizeof(addr);
	int fd;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return -1;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = 0;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		(void)close(fd);
		return -1;
	}

	if (getsockname(fd, (struct sockaddr *)&addr, &len) < 0) {
		(void)close(fd);
		return -1;
	}

	*port = ntohs(addr.sin_port);
	return fd;
}

/* 假服务器这一侧（运行在子进程里）看到的东西。用定长结构体走管道，而不是
 * 让子进程往 stdout 打一行字再由父进程解析——断言的对象应该是数值本身，
 * 拼串与解串各自都会出错，而这两处错和被测的库没有任何关系。 */
struct peer_report {
	int got;				/* 收到的请求字节数；-1 表示 recvfrom 没成功 */
	int sent;				/* 最后一次 sendto 的返回值；-1 表示没发出去 */
	int sends;				/* 成功的 sendto 次数 */
	unsigned short req_id;	/* 请求开头那 2 字节（事务 ID，网络序原样） */
	int exit_ok;			/* 子进程是否以 0 退出；-1 表示没等到 */
};

/* 一份要发回去的应答。stale 非 0 表示"故意把 ID 改错"——把请求 ID 逐位取反
 * 写进去，模拟同一台服务器晚到的旧应答（RFC 1035 §4.1.1 的 ID 就是用来
 * 把这种应答挑出去的）。 */
struct answer_spec {
	const unsigned char *bytes;
	size_t len;
	int stale;
};

/* 子进程：收一条请求，按 specs 的顺序把应答发回去，把记录写进管道，然后
 * _exit。
 *
 * 几件事值得单说：
 *
 *   1. 正常的那几份应答，第 0、1 字节被改成请求里的 ID。RFC 1035 §4.1.1 规定
 *      ID 由"发起查询的一方"选取，应答原样带回，请求方靠它把应答配上查询。
 *   2. stale 的那份反过来：ID 逐位取反，必然对不上。两份应答的地址与 TTL 也
 *      不同，这样"客户端用了第一份还是第二份"在出参上就可以区分。
 *   3. 子进程自己设接收上限（3 秒）。父进程那边万一因为用例写错而根本没
 *      发请求过来，这条 recvfrom 就会永远等下去，而 fork 出来的子进程不在
 *      任何超时机制里——那会让 make test 卡死而不是失败。
 *
 * 用 _exit 而不是 exit：子进程是从 fork 出来的，它继承了父进程的 stdio 缓冲
 * 与（在 sanitize 构建下）内存检查器的退出钩子，走 exit 会把这些状态刷一遍，
 * 影响父进程那一侧的判断；_exit 只关文件描述符并结束进程。 */
static void serve_script(int fd, const struct answer_spec *specs, int nspecs, int wfd) {

	struct peer_report rep = { -1, -1, 0, 0, 0 };
	unsigned char req[512];
	unsigned char out[512];
	struct sockaddr_in from;
	socklen_t fromlen = (socklen_t)sizeof(from);
	struct timeval tv;
	ssize_t n;
	int i;

	tv.tv_sec = 3;
	tv.tv_usec = 0;
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, (socklen_t)sizeof(tv));

	n = recvfrom(fd, req, sizeof(req), 0, (struct sockaddr *)&from, &fromlen);

	if (n > 0) {
		rep.got = (int)n;

		if (n >= 2) memcpy(&rep.req_id, req, 2);

		for (i = 0; i < nspecs; i++) {

			size_t alen = specs[i].len;

			if (alen > sizeof(out)) alen = sizeof(out);
			memcpy(out, specs[i].bytes, alen);

			if (n >= 2) {
				if (specs[i].stale) {
					out[0] = (unsigned char)(req[0] ^ 0xFF);
					out[1] = (unsigned char)(req[1] ^ 0xFF);
				} else {
					memcpy(out, req, 2);		/* 应答带回请求的 ID */
				}
			}

			rep.sent = (int)sendto(fd, out, alen, 0,
			                       (struct sockaddr *)&from, fromlen);
			if (rep.sent >= 0) rep.sends++;
		}
	}

	/* 记录写不进去时以非 0 退出：父进程那边"子进程以 0 退出"这条断言会因此
	 * 报失败，比一个 (void) 强转把错误吞掉要诚实。 */
	if (write(wfd, &rep, sizeof(rep)) != (ssize_t)sizeof(rep)) _exit(2);

	(void)close(wfd);
	_exit(0);
}

/* 一次完整的往返：bind → fork 出假服务器 → dns_client_query 当客户端 →
 * 读回子进程的记录 → waitpid。返回 dns_client_query 的返回值，*rep 是子进程
 * 的记录（子进程没起来时 *rep 保持初值，调用方的断言会因此失败而不是"静静
 * 通过"）。
 *
 * specs 按顺序发出去，所以"第一份不对、第二份对"这类时序可以在这个入口上
 * 表达；只回一份时用下面的 ask 包装。
 *
 * 父进程 fork 之后立刻关掉自己那份 socket：端口由子进程持有，父进程留着它
 * 只会让"什么时候端口被释放"多一个影响着。 */
static int ask_specs(const struct answer_spec *specs, int nspecs, int timeout_ms,
                     struct dns_item **items, int *count, struct peer_report *rep) {

	unsigned short port = 0;
	int fd, fds[2];
	pid_t pid;
	int rc, st = 0;
	size_t got = 0;

	rep->got = -1;
	rep->sent = -1;
	rep->sends = 0;
	rep->req_id = 0;
	rep->exit_ok = -1;

	fd = bind_loopback_udp(&port);
	if (fd < 0) return -1000;

	if (pipe(fds) < 0) {
		(void)close(fd);
		return -1000;
	}

	pid = fork();
	if (pid < 0) {
		(void)close(fd);
		(void)close(fds[0]);
		(void)close(fds[1]);
		return -1000;
	}

	if (pid == 0) {
		(void)close(fds[0]);
		serve_script(fd, specs, nspecs, fds[1]);
		_exit(0);					/* serve_script 自己 _exit，这行只是兜底 */
	}

	(void)close(fd);
	(void)close(fds[1]);

	rc = dns_client_query("example.com", "127.0.0.1", port, timeout_ms,
	                      items, count);

	/* 必须读满一条记录再断言：管道是字节流，一次 read 可能只拿到前半截，
	 * 那样后面几条断言读到的就是未初始化的栈内容。 */
	while (got < sizeof(*rep)) {
		ssize_t n = read(fds[0], (char *)rep + got, sizeof(*rep) - got);

		if (n <= 0) break;
		got += (size_t)n;
	}
	(void)close(fds[0]);

	/* 不 wait 会留下僵尸进程；而且"子进程以 0 退出"本身也是一条断言——
	 * 它排除了"父进程的查询碰巧返回、子进程其实死在半路"这种情况。 */
	(void)waitpid(pid, &st, 0);
	rep->exit_ok = (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 1 : 0;

	if (got != sizeof(*rep)) {
		rep->got = -1;
		rep->sent = -1;
		rep->sends = 0;
	}

	return rc;
}

/* 只回一份应答的常见情形。 */
static int ask(const unsigned char *answer, size_t alen, int timeout_ms,
               struct dns_item **items, int *count, struct peer_report *rep) {

	struct answer_spec spec;

	spec.bytes = answer;
	spec.len = alen;
	spec.stale = 0;

	return ask_specs(&spec, 1, timeout_ms, items, count, rep);
}

/* 用例一：对端收下请求但不回，查询必须在设定上限附近以超时结束。
 *
 * 断言"等了多久"而不是"等到超时就完事"，是因为返回 DNS_ERR_TIMEOUT 有两种
 * 可能的实现：设了 SO_RCVTIMEO，或者内部有个循环把时钟读了几遍。只有实测
 * 时长贴住设定值，才能说明等待真的交给了内核。 */
static void test_silent_peer(void) {

	/* 期望发出的字节（RFC 1035 §4.1.2）。前 2 字节是事务 ID，由 random()
	 * 给，不参与比较；其余 27 字节都是定值。example.com 的线上编码：
	 * 07 "example" 03 "com" 00，共 13 字节；12 + 13 + 4 = 29。 */
	static const unsigned char want[29] = {
		0x00, 0x00,							/* ID：随机，不比较 */
		0x01, 0x00,							/* Flags：RD=1、QR=0 */
		0x00, 0x01,							/* QDCOUNT = 1 */
		0x00, 0x00,							/* ANCOUNT = 0 */
		0x00, 0x00,							/* NSCOUNT = 0 */
		0x00, 0x00,							/* ARCOUNT = 0 */
		0x07, 'e', 'x', 'a', 'm', 'p', 'l', 'e',
		0x03, 'c', 'o', 'm',
		0x00,								/* 根标签 */
		0x00, 0x01,							/* QTYPE = A */
		0x00, 0x01							/* QCLASS = IN */
	};

	unsigned char buf[512];
	unsigned short port = 0;
	struct dns_item fake;
	struct dns_item *items = &fake;		/* 故意指向非空，验证入口会清掉 */
	struct timespec t0, t1;
	long elapsed;
	int count = 7;						/* 同上，故意写个非 0 值 */
	int peer, rc, saved;

	peer = bind_loopback_udp(&port);
	expect_int("回环上 bind 一个不应答的 UDP 端口", (peer >= 0) ? 1 : 0, 1);
	if (peer < 0) return;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	rc = dns_client_query("example.com", "127.0.0.1", port, 150, &items, &count);
	saved = errno;						/* close 之后 errno 可能变，先取走 */
	clock_gettime(CLOCK_MONOTONIC, &t1);

	elapsed = ms_between(&t0, &t1);
	(void)printf("      实测等待 %ld ms（设定上限 150 ms）\n", elapsed);

	expect_int("沉默对端：返回 DNS_ERR_TIMEOUT", rc, DNS_ERR_TIMEOUT);
	expect_int("超时后 errno 仍是 EAGAIN / EWOULDBLOCK",
	           (saved == EAGAIN || saved == EWOULDBLOCK) ? 1 : 0, 1);
	expect_int("超时后 *items 被清成 NULL", (items == NULL) ? 1 : 0, 1);
	expect_int("超时后 *count 被清成 0", count, 0);

	/* 150 ms 的下界不留余量：内核的超时只会晚到，不会早到（POSIX 只保证
	 * "到点之后失败"）。上界给 2 秒余量，用来排除"恰好因为别的原因晚返回"。 */
	expect_int("等待不短于设定的 150 ms", (elapsed >= 150L) ? 1 : 0, 1);
	expect_int("等待不超过 150 ms + 2 s 余量", (elapsed < 2150L) ? 1 : 0, 1);

	/* 请求确实发出去了：对端队列里那条数据报就是证据。 */
	{
		ssize_t got = recvfrom(peer, buf, sizeof(buf), MSG_DONTWAIT, NULL, NULL);

		expect_int("对端收到 1 条数据报，长度 29", (int)got, 29);
		if (got == 29) {
			expect_bytes("报文头：Flags=0x0100、QDCOUNT=1、其余计数 0",
			             buf + 2, want + 2, 10);
			expect_bytes("QNAME = 07 example 03 com 00", buf + 12, want + 12, 13);
			expect_bytes("QTYPE=A、QCLASS=IN", buf + 25, want + 25, 4);
		}
	}

	(void)close(peer);
}

/* 用例二：端口上没人监听时，失败必须在毫秒级到来，而且不是超时那个码。
 * 这条区分了两个"没有应答"：对端在听但不回（超时），对端根本不在（被拒）。 */
static void test_refused(void) {
	unsigned short port = 0;
	int peer, rc;

	peer = bind_loopback_udp(&port);
	expect_int("取一个稍后会被关掉的端口", (peer >= 0) ? 1 : 0, 1);
	if (peer < 0) return;
	(void)close(peer);

	/* 回环上向未监听的 UDP 端口发包，内核回 ICMP port unreachable
	 * （RFC 1122 §4.1.3.3 要求主机报告不可达的 UDP 端口），已 connect 的
	 * socket 在下次接收时以 ECONNREFUSED 失败。超时给 800 ms：真走到了超时
	 * 说明 ICMP 没被送达，那这条用例就该报失败而不是静静通过。 */
	rc = dns_client_query("example.com", "127.0.0.1", port, 800, NULL, NULL);
	expect_int("无人监听：返回 -1 而不是 DNS_ERR_TIMEOUT", rc, -1);
}

/* 用例三：参数与出参契约。三条都在建 socket 之前返回，不产生任何流量。 */
static void test_bad_target(void) {
	struct dns_item *items = NULL;
	int count = 0;

	expect_int("地址串非法：inet_pton 拒绝，返回 -1",
	           dns_client_query("example.com", "not.an.ip", 53, 100, &items, &count), -1);
	expect_int("域名指针为 NULL：返回 -1",
	           dns_client_query(NULL, "127.0.0.1", 53, 100, &items, &count), -1);
	expect_int("服务器地址指针为 NULL：返回 -1",
	           dns_client_query("example.com", NULL, 53, 100, &items, &count), -1);
}

/* 假服务器的应答，手工按 RFC 1035 §4.1 编码，对应查询 `example.com` 的 A。
 *
 * 字节 0、1 是占位：子进程会把请求里的 ID 抄进去。其余每个字段都是定值，
 * 与 testdata/a-simple.bin 同一套布局，只是记录的取值换成了另外一组：
 *
 *   TTL = 604800（00 09 3a 80）
 *     只读高 2 字节得 9、只读低 2 字节得 14976、按 4 字节读得 604800。
 *     三种读法结果互不相同，所以断言 604800 能证明读的是 4 字节而不是
 *     "恰好两种读法给出同一个数"（a-simple.bin 的 TTL=300 分不出后两种）。
 *   地址 = 198.51.100.7（TEST-NET-2，RFC 5737）
 *     不指向任何真实主机，看到它就说明这份应答确实来自本文件。 */
static const unsigned char k_answer_a[45] = {
	0x00, 0x00,							/* ID：子进程填成请求里的值 */
	0x81, 0x80,							/* QR=1、RD=1、RA=1、RCODE=0 */
	0x00, 0x01,							/* QDCOUNT = 1 */
	0x00, 0x01,							/* ANCOUNT = 1 */
	0x00, 0x00,							/* NSCOUNT = 0 */
	0x00, 0x00,							/* ARCOUNT = 0 */

	0x07, 'e', 'x', 'a', 'm', 'p', 'l', 'e',	/* QNAME = example.com */
	0x03, 'c', 'o', 'm',
	0x00,
	0x00, 0x01,							/* QTYPE = A */
	0x00, 0x01,							/* QCLASS = IN */

	0xC0, 0x0C,							/* NAME：压缩指针指回偏移 12 */
	0x00, 0x01,							/* TYPE = A */
	0x00, 0x01,							/* CLASS = IN */
	0x00, 0x09, 0x3A, 0x80,				/* TTL = 604800 */
	0x00, 0x04,							/* RDLENGTH = 4 */
	0xC6, 0x33, 0x64, 0x07				/* 198.51.100.7 */
};

/* NXDOMAIN 应答：ANCOUNT=0、RCODE=3，问题段与上一条相同。29 字节。 */
static const unsigned char k_answer_nxdomain[29] = {
	0x00, 0x00,							/* ID：子进程填 */
	0x81, 0x83,							/* QR=1、RD=1、RA=1、RCODE=3（NXDOMAIN） */
	0x00, 0x01,							/* QDCOUNT = 1 */
	0x00, 0x00,							/* ANCOUNT = 0 */
	0x00, 0x00,							/* NSCOUNT = 0 */
	0x00, 0x00,							/* ARCOUNT = 0 */

	0x07, 'e', 'x', 'a', 'm', 'p', 'l', 'e',
	0x03, 'c', 'o', 'm',
	0x00,
	0x00, 0x01,							/* QTYPE = A */
	0x00, 0x01							/* QCLASS = IN */
};

/* 一份"旧应答"：除了地址与 TTL，其余与 k_answer_a 相同。子进程会把它的事务
 * ID 改成请求 ID 的取反，于是它必然配不上本次查询。
 *
 * 地址取 203.0.113.9（TEST-NET-3，RFC 5737）、TTL 取 111——两条都与正确应答
 * 不同，所以"客户端最后用的是哪一份"在出参上可以直接看出来：如果它拿了这份，
 * 断言会打出 203.0.113.9 / 111，而不是 198.51.100.7 / 604800。 */
static const unsigned char k_answer_stale[45] = {
	0x00, 0x00,							/* ID：子进程填成请求 ID 的取反 */
	0x81, 0x80,							/* QR=1、RD=1、RA=1、RCODE=0 */
	0x00, 0x01,							/* QDCOUNT = 1 */
	0x00, 0x01,							/* ANCOUNT = 1 */
	0x00, 0x00,							/* NSCOUNT = 0 */
	0x00, 0x00,							/* ARCOUNT = 0 */

	0x07, 'e', 'x', 'a', 'm', 'p', 'l', 'e',
	0x03, 'c', 'o', 'm',
	0x00,
	0x00, 0x01,							/* QTYPE = A */
	0x00, 0x01,							/* QCLASS = IN */

	0xC0, 0x0C,							/* NAME：压缩指针指回偏移 12 */
	0x00, 0x01,							/* TYPE = A */
	0x00, 0x01,							/* CLASS = IN */
	0x00, 0x00, 0x00, 0x6F,				/* TTL = 111 */
	0x00, 0x04,							/* RDLENGTH = 4 */
	0xCB, 0x00, 0x71, 0x09				/* 203.0.113.9 */
};

/* ID 正确、问题段却是另一个域名（example.net）的应答。长度与 k_answer_a 相同
 * （两个域名的文本长度都是 11），只有问题段的内容不同；记录的 NAME 仍用
 * 指针指回偏移 12，所以一旦被当成结果，解析出来的域名会是 example.net。 */
static const unsigned char k_answer_wrong_qname[45] = {
	0x00, 0x00,							/* ID：子进程填成请求的 ID */
	0x81, 0x80,							/* QR=1、RD=1、RA=1、RCODE=0 */
	0x00, 0x01,							/* QDCOUNT = 1 */
	0x00, 0x01,							/* ANCOUNT = 1 */
	0x00, 0x00,							/* NSCOUNT = 0 */
	0x00, 0x00,							/* ARCOUNT = 0 */

	0x07, 'e', 'x', 'a', 'm', 'p', 'l', 'e',	/* QNAME = example.net */
	0x03, 'n', 'e', 't',
	0x00,
	0x00, 0x01,							/* QTYPE = A */
	0x00, 0x01,							/* QCLASS = IN */

	0xC0, 0x0C,							/* NAME：指回问题段 */
	0x00, 0x01,							/* TYPE = A */
	0x00, 0x01,							/* CLASS = IN */
	0x00, 0x09, 0x3A, 0x80,				/* TTL = 604800 */
	0x00, 0x04,							/* RDLENGTH = 4 */
	0xC6, 0x33, 0x64, 0x07				/* 198.51.100.7 */
};

/* 只有报文头、没有问题段也没有记录（QDCOUNT=0、ANCOUNT=0）的 12 字节应答。
 * RFC 1035 §4.1.2 要求应答把问题段复制回去，这份报文不合规；用它来钉住
 * "QDCOUNT 为 0 时判为不匹配，不能只凭 ID 就采纳"。 */
static const unsigned char k_answer_no_question[12] = {
	0x00, 0x00,							/* ID：子进程填成请求的 ID */
	0x81, 0x80,							/* QR=1、RD=1、RA=1、RCODE=0 */
	0x00, 0x00,							/* QDCOUNT = 0 */
	0x00, 0x00,							/* ANCOUNT = 0 */
	0x00, 0x00,							/* NSCOUNT = 0 */
	0x00, 0x00							/* ARCOUNT = 0 */
};

/* 用例四：完整往返。收到一份真应答，返回值与出参都要对。
 *
 * 这条用例覆盖的是"库的四层一次跑通"：构造（27 字节定值 + 2 字节 ID）→
 * 发送 → 接收 → 解析。三层各自都有专门的用例（test_message / test_net 的
 * 沉默对端 / test_response），但只有这里能证明它们接得上——比如 recvfrom
 * 的返回值没有被漏传、解析用的缓冲区与接收用的缓冲区是同一块。
 *
 * 返回值这一项特别值得钉：头文件写的是"成功时是收到的字节数"，而 45 这个数
 * 与"1 条记录"、"0 表示成功"都不撞车，实现如果按条数或布尔量返回，这里立刻
 * 就报出来。 */
static void test_fake_server(void) {

	struct dns_item *items = NULL;
	struct peer_report rep;
	int count = 0;
	int rc;

	rc = ask(k_answer_a, sizeof(k_answer_a), 2000, &items, &count, &rep);

	expect_int("假服务器：子进程收到 29 字节的请求", rep.got, 29);
	expect_int("假服务器：子进程把 45 字节的应答发了出去",
	           (rep.sent == (int)sizeof(k_answer_a)) ? 1 : 0, 1);
	expect_int("假服务器：子进程以 0 退出", rep.exit_ok, 1);

	expect_int("返回值是收到的字节数 45（不是条数、也不是 0）", rc, 45);
	expect_int("解析出 1 条 A 记录", count, 1);

	if (count == 1) {
		expect_str("域名取自记录的 NAME（压缩指针指回问题段）",
		           items[0].domain, "example.com");
		expect_str("地址是应答里的 198.51.100.7", items[0].ip, "198.51.100.7");
		expect_int("TTL = 604800（只读低 2 字节会得 14976、高 2 字节得 9）",
		           (int)items[0].ttl, 604800);
	} else {
		/* 条数不对时仍然要问一句"出参是不是被清空了"，否则后面三条
		 * 断言会被跳过，一次失败的用例看起来只失败了两项。 */
		expect_int("没有记录时 *items 为 NULL", (items == NULL) ? 1 : 0, 1);
	}

	dns_items_free(items, count);
}

/* 用例五：ANCOUNT=0 的应答（NXDOMAIN）走完整条链路。
 *
 * 这不是错误——服务器明确回答了"这个名字没有记录"。所以返回值仍是收到的
 * 字节数，出参是"没有记录"，而不是 -1。区别在于调用方的处置：NXDOMAIN 可以
 * 直接告诉用户"域名不存在"，返回 -1 则会让人以为是网络或报文坏了。 */
static void test_nxdomain(void) {

	struct dns_item *items = NULL;
	struct peer_report rep;
	int count = 0;
	int rc;

	rc = ask(k_answer_nxdomain, sizeof(k_answer_nxdomain), 2000,
	         &items, &count, &rep);

	expect_int("NXDOMAIN：子进程收到请求并回了包",
	           (rep.got == 29 && rep.sent == (int)sizeof(k_answer_nxdomain)) ? 1 : 0, 1);
	expect_int("NXDOMAIN：返回值是收到的 29 字节，不是 -1", rc, 29);
	expect_int("NXDOMAIN：*items 为 NULL", (items == NULL) ? 1 : 0, 1);
	expect_int("NXDOMAIN：count 为 0", count, 0);
}

/* 用例六：timeout_ms <= 0 表示"不设上限"，不能把一次有应答的查询判成超时。
 *
 * 这条断言看着弱，但它排除的是一种具体写错法：把"算截止时间"实现成
 * `now + timeout_ms` 之后，0 就成了"已经到期"，负数更早——于是一次完全正常的
 * 查询会立刻返回 DNS_ERR_TIMEOUT。库现在的做法是"<= 0 就不调 setsockopt"，
 * 而 POSIX setsockopt(2) 规定 timeval 全 0 恰好也表示不设超时，两条路都通。
 *
 * 唯一的风险是它真的永不返回（比如应答被内核丢掉、子进程根本没起来）。
 * 这里用 alarm 兜底：真挂住时本进程以 SIGALRM 结束，make test 报失败，
 * 而不是让整条命令卡在那里。10 秒远大于本机回环的一次往返。 */
static void test_no_timeout(void) {

	static const int cases[2] = { 0, -1 };
	int i;

	for (i = 0; i < 2; i++) {

		struct dns_item *items = NULL;
		struct peer_report rep;
		int count = 0;
		int rc;
		char name[96];

		(void)alarm(10);
		rc = ask(k_answer_a, sizeof(k_answer_a), cases[i], &items, &count, &rep);
		(void)alarm(0);

		(void)snprintf(name, sizeof(name),
		               "timeout_ms = %d（不设上限）：返回收到的 45 字节", cases[i]);
		expect_int(name, rc, 45);

		(void)snprintf(name, sizeof(name),
		               "timeout_ms = %d：仍然解析出 1 条记录", cases[i]);
		expect_int(name, count, 1);

		dns_items_free(items, count);
	}
}

/* 用例七：先到一份 ID 不对的旧应答，再到他这次查询的应答。
 *
 * 两份应答只有地址与 TTL 不同，所以"客户端用了哪一份"是可判定的：出参里出现
 * 198.51.100.7 / 604800 说明第一份被丢掉、第二份被采纳；出现 203.0.113.9 /
 * 111 则说明它仍在采纳"第一个到达的数据报"。
 *
 * 两份在同一个子进程里连着发出。UDP 不保证顺序（RFC 768 没有为数据报规定
 * 到达次序），但这条用例要证明的是"ID 不对的那份不会被采纳"——若内核把顺序
 * 颠倒，客户端采纳正确的那份、把旧的留在队列里，结论不变；顺序只是把两条
 * 路径压进一次调用。 */
static void test_stale_then_match(void) {

	struct answer_spec specs[2];
	struct dns_item *items = NULL;
	struct peer_report rep;
	int count = 0;
	int rc;

	specs[0].bytes = k_answer_stale;
	specs[0].len = sizeof(k_answer_stale);
	specs[0].stale = 1;					/* ID 改成请求 ID 的取反 */

	specs[1].bytes = k_answer_a;
	specs[1].len = sizeof(k_answer_a);
	specs[1].stale = 0;

	rc = ask_specs(specs, 2, 2000, &items, &count, &rep);

	expect_int("配对的假服务器：子进程收到 29 字节的请求", rep.got, 29);
	expect_int("配对的假服务器：两份应答都发出去了", rep.sends, 2);
	expect_int("ID 不对的那份被丢掉：返回值仍是 45", rc, 45);
	expect_int("ID 不对的那份被丢掉：解析出 1 条记录", count, 1);

	if (count == 1) {
		expect_str("采纳的是第二份：地址 198.51.100.7（旧应答是 203.0.113.9）",
		           items[0].ip, "198.51.100.7");
		expect_int("采纳的是第二份：TTL 604800（旧应答是 111）",
		           (int)items[0].ttl, 604800);
	} else {
		expect_int("没有记录时 *items 为 NULL", (items == NULL) ? 1 : 0, 1);
	}

	dns_items_free(items, count);
}

/* 用例八：只回一份 ID 不对的应答，查询必须在预算内等到超时。
 *
 * 这条是对"丢掉继续等"的反面断言：丢掉之后没有第二份，所以结果只能是超时，
 * 不能是"零条记录"（那会说明它把旧应答解析了一遍）。实测等待不短于 250 ms
 * 是为了排除"收到就返回、只是碰巧返回了 -2"——上限设 300 ms，按剩余预算
 * 重设 SO_RCVTIMEO 会截掉不足 1 ms 的零头，所以下界留 50 ms 余量。
 *
 * 返回值另有一个用处：它把"丢包"和"超时"区分在时间维度上——如果客户端在
 * 收到第一份时就返回 -1（解析失败），这条断言同样会报（-1 ≠ -2）。 */
static void test_stale_only(void) {

	struct answer_spec spec;
	struct dns_item *items = NULL;
	struct peer_report rep;
	struct timespec t0, t1;
	long elapsed;
	int count = 0;
	int rc;

	spec.bytes = k_answer_stale;
	spec.len = sizeof(k_answer_stale);
	spec.stale = 1;						/* 只有这一份，而且 ID 不对 */

	clock_gettime(CLOCK_MONOTONIC, &t0);
	rc = ask_specs(&spec, 1, 300, &items, &count, &rep);
	clock_gettime(CLOCK_MONOTONIC, &t1);

	elapsed = ms_between(&t0, &t1);
	(void)printf("      只有旧应答时实测等待 %ld ms（预算 300 ms）\n", elapsed);

	expect_int("只有旧应答：子进程把应答发出去了", rep.sends, 1);
	expect_int("只有旧应答：返回 DNS_ERR_TIMEOUT", rc, DNS_ERR_TIMEOUT);
	expect_int("只有旧应答：*items 为 NULL", (items == NULL) ? 1 : 0, 1);
	expect_int("只有旧应答：count 为 0", count, 0);
	expect_int("只有旧应答：等满预算（≥ 250 ms）", (elapsed >= 250L) ? 1 : 0, 1);
}

/* 用例九：ID 对、问题段的 QNAME 不对。
 *
 * 这份应答如果被采纳，解析出来的是 example.net（记录的 NAME 用指针指回问题
 * 段），所以"域名没被交出来"这件事同时证明了 QNAME 比对的生效——只比 ID
 * 的实现会在这里返回 45 与 1 条记录。 */
static void test_wrong_qname(void) {

	struct dns_item *items = NULL;
	struct peer_report rep;
	struct timespec t0, t1;
	long elapsed;
	int count = 0;
	int rc;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	rc = ask(k_answer_wrong_qname, sizeof(k_answer_wrong_qname), 300,
	         &items, &count, &rep);
	clock_gettime(CLOCK_MONOTONIC, &t1);

	elapsed = ms_between(&t0, &t1);
	(void)printf("      QNAME 不对时实测等待 %ld ms（预算 300 ms）\n", elapsed);

	expect_int("QNAME 不对：返回 DNS_ERR_TIMEOUT", rc, DNS_ERR_TIMEOUT);
	expect_int("QNAME 不对：count 为 0", count, 0);
	expect_int("QNAME 不对：等满预算（≥ 250 ms）", (elapsed >= 250L) ? 1 : 0, 1);
}

/* 用例十：ID 对、但报文没有问句段（QDCOUNT=0）。
 *
 * RFC 1035 §4.1.2 要求应答复制问题段，没有问题段的报文无法证明它是这次查询
 * 的答案。这条钉住"只凭 ID 就采纳"是不允许的——即便 ID 恰好对上。
 * 只比 ID 的实现会返回 12（收到的字节数）与 0 条记录，这条用例报 -2。 */
static void test_no_question(void) {

	struct dns_item *items = NULL;
	struct peer_report rep;
	struct timespec t0, t1;
	long elapsed;
	int count = 0;
	int rc;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	rc = ask(k_answer_no_question, sizeof(k_answer_no_question), 300,
	         &items, &count, &rep);
	clock_gettime(CLOCK_MONOTONIC, &t1);

	elapsed = ms_between(&t0, &t1);
	(void)printf("      没有问题段时实测等待 %ld ms（预算 300 ms）\n", elapsed);

	expect_int("QDCOUNT=0：返回 DNS_ERR_TIMEOUT", rc, DNS_ERR_TIMEOUT);
	expect_int("QDCOUNT=0：count 为 0", count, 0);
	expect_int("QDCOUNT=0：等满预算（≥ 250 ms）", (elapsed >= 250L) ? 1 : 0, 1);
}

int main(void) {

	(void)printf("dns-client 连接管理离线用例（只碰 127.0.0.1，不需要外网）\n\n");

	test_silent_peer();
	test_refused();
	test_bad_target();
	test_fake_server();
	test_nxdomain();
	test_no_timeout();
	test_stale_then_match();
	test_stale_only();
	test_wrong_qname();
	test_no_question();

	(void)printf("\n%d 项检查，%d 项失败\n", g_checks, g_failures);
	return (g_failures == 0) ? 0 : 1;
}
