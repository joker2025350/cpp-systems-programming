/*
 * test_net.c —— 连接管理这一层的离线用例（2026-11-30）
 *
 * 2026-11-30 给 dns_client_query 加了两个形参（目标地址、超时），这一层第一次
 * 有了不依赖外网的断言方式：断言需要的对端不必是真正的 DNS 服务器，只要是一个
 * "不会应答的 UDP 端口"——本机回环上 bind 一个 socket 然后不理它即可。服务器
 * 今天回什么不是断言的输入，这一点与 test_response.c 的固定字节是同一个原则。
 *
 * 这批用例钉住四件事：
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
 * 仍然测不了的：真正收到一份应答并解析出来——那要有会回包的假服务器，
 * 排在 2026-12-01。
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

/* 在回环上 bind 一个 UDP socket 并返回它，端口写进 *port。
 * 这个 socket 之后既不读也不写——对发送方来说它就是一个"收下了包、
 * 但永远不回"的对端。内核照样会把数据报排进它的接收队列，不会回 ICMP。 */
static int make_silent_peer(unsigned short *port) {
	struct sockaddr_in addr;
	socklen_t len = (socklen_t)sizeof(addr);
	int fd;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return -1;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = 0;					/* 0：让内核挑一个空闲端口 */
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

	peer = make_silent_peer(&port);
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

	peer = make_silent_peer(&port);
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

int main(void) {

	(void)printf("dns-client 连接管理离线用例（只碰 127.0.0.1，不需要外网）\n\n");

	test_silent_peer();
	test_refused();
	test_bad_target();

	(void)printf("\n%d 项检查，%d 项失败\n", g_checks, g_failures);
	return (g_failures == 0) ? 0 : 1;
}
