/*
 * test_wire.c —— 报文级用例（2026-12-06）
 *
 * 2026-12-05 拆库之后，库里有了三个函数，但"拼请求"与"收应答"仍然关在
 * http_send_request 里面，用例控制不了它的输入，只能连真实网络碰运气。12-06 把
 * 这两步各提成一个函数（http_build_request / http_collect_response），本文件因此
 * 第一次能对"字节"下断言。分两组：
 *
 *   一、请求字节。给 hostname 与 resource，断言写出来的每一个字节，包括格式串里
 *       那个多出来的空行（README 第 3 节）与结尾的 NUL。期望值是**手写**的字面量，
 *       不是从程序输出抄回来的——照抄的话，程序错成什么样，期望值就跟着错成什么样。
 *
 *   二、收尾行为。回环上建一对已经连上的 TCP 描述符（socket / bind / listen /
 *       connect / accept，全在本进程内，不 fork、不起线程、不出网），往对端写固定
 *       字节再关掉，断言 http_collect_response 的返回码、字节数、内容。
 *
 * 为什么要单独建一条回环 TCP 而不是用 socketpair：本条要断言的第 4 条缺陷是
 * `recv` 返回 -1 的那条路，而在这台机器上让 recv 返回 -1 的唯一确定做法是让对端
 * 发 RST——这需要 TCP 的 SO_LINGER(1, 0)，socketpair（AF_UNIX）没有这个概念，
 * close 只会给对面一个"读到 0"。回环 TCP 同时也能覆盖"对端正常关闭"（读到 0）。
 *
 * 不检查的：真实 DNS 与真实 HTTP 服务器。前者会把"对端今天解析成什么"变成断言的
 * 输入；后者需要外网，而外网可达性不是本模块的契约。
 *
 * 用法：./bin/test_wire
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 */

#include "httpclient.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include <unistd.h>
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

/* 哨兵字节：用来证明"失败时一个字节都没写"。取 0xA5 是因为它既不是 0（空串的
 * 内容）也不是任何可打印字符，混进半截请求里一眼能看出来。 */
#define CANARY ((char)0xA5)

/* ---------------------------------------------------------------- 一、请求字节 */

static void test_build_request(void) {

	/* 逐字节手写。三处 \r\n 在 "close" 之后：结束字段、结束头部、以及格式串里
	 * 多出来的那个空行（%s 后面还跟一个 "\r\n"，而宏自带一个）。 */
	static const char expect_root[] =
		"GET / HTTP/1.1\r\n"
		"Host: example.com\r\n"
		"Connection: close\r\n"
		"\r\n"
		"\r\n";

	char out[512];
	int n = http_build_request("example.com", "/", out, sizeof out);

	check("请求字节与手写期望值逐字节相同（含结尾 NUL）",
	      n == (int)(sizeof expect_root - 1) &&
	      memcmp(out, expect_root, sizeof expect_root) == 0);
	check("返回值是不含 NUL 的字节数，等于 strlen(out)",
	      n > 0 && (size_t)n == strlen(out));

	/* 第二个输入：路径带查询串。这一项钉的是"resource 原样拼进去、不做转义"，
	 * 也钉格式串里 resource 与版本之间那个空格确实在。 */
	static const char expect_doc[] =
		"GET /doc.txt?x=1 HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Connection: close\r\n"
		"\r\n"
		"\r\n";

	int n2 = http_build_request("localhost", "/doc.txt?x=1", out, sizeof out);
	check("带查询串的 request-target 同样逐字节相同",
	      n2 == (int)(sizeof expect_doc - 1) &&
	      memcmp(out, expect_doc, sizeof expect_doc) == 0);

	/* 容量边界。cap 是"含 NUL 的容量"，所以 need + 1 是恰好装下，need 就差一个
	 * 字节——这一对是"差一"错误唯一会露出来的地方。 */
	int need = n;

	memset(out, CANARY, sizeof out);
	int r_fit = http_build_request("example.com", "/", out, (size_t)need + 1);
	check("cap = 字节数 + 1 时恰好装下",
	      r_fit == need && memcmp(out, expect_root, sizeof expect_root) == 0);

	memset(out, CANARY, sizeof out);
	int r_short = http_build_request("example.com", "/", out, (size_t)need);
	check("cap = 字节数时返回 -1（装不下结尾 NUL）", r_short == -1);
	check("失败时 out 一个字节都不写（首、尾、原末字节仍是哨兵）",
	      out[0] == CANARY &&
	      out[(size_t)need - 1] == CANARY &&
	      out[sizeof out - 1] == CANARY);

	check("cap = 0 返回 -1", http_build_request("example.com", "/", out, 0) == -1);
	check("out = NULL 返回 -1", http_build_request("example.com", "/", NULL, 64) == -1);
	check("hostname = NULL 返回 -1", http_build_request(NULL, "/", out, 64) == -1);
	check("resource = NULL 返回 -1", http_build_request("example.com", NULL, out, 64) == -1);

	/* 第 3 条的可断言形式：4096 的栈缓冲区，主机名 5000 字符。
	 * 原实现走 sprintf，写越界是 C11 6.5.2.1p2 的未定义行为（实际覆盖栈上
	 * 的 sockfd / fdread / tv）；现在它是 -1。 */
	static char big_host[5001];
	memset(big_host, 'a', 5000);
	big_host[5000] = '\0';

	char big_out[4096];
	check("5000 字符的主机名装不进 4096 时返回 -1（第 3 条）",
	      http_build_request(big_host, "/", big_out, sizeof big_out) == -1);

	/* 对照组：4000 字符装得下。没有这一项，"永远返回 -1"同样能让上面那条通过。 */
	big_host[4000] = '\0';
	int n_fit = http_build_request(big_host, "/", big_out, sizeof big_out);
	check("4000 字符的主机名装得下，且以两个 CRLF 收尾",
	      n_fit > 0 && (size_t)n_fit < sizeof big_out &&
	      memcmp(big_out, "GET / HTTP/1.1\r\nHost: ", 22) == 0 &&
	      memcmp(big_out + (size_t)n_fit - 4, "\r\n\r\n", 4) == 0);
}

/* ---------------------------------------------------------------- 二、收应答 */

/* 在本进程内建一对已连上的回环 TCP 描述符。client 是发起方，peer 是对端。
 * 监听用的描述符在 accept 之后立刻关掉，端口由内核临时分配（sin_port = 0），
 * 因此不占用固定端口、也不受"本机 80 端口是否被占"影响。 */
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

/* write 允许短写（POSIX 对 write 的说明：返回实际写出的字节数）。回环上几乎不会
 * 发生，但"几乎"不能写进断言的输入，所以照标准写法循环到写完。 */
static int write_all(int fd, const char *p, size_t n) {

	size_t off = 0;
	while (off < n) {
		ssize_t w = write(fd, p + off, n - off);
		if (w <= 0) return -1;
		off += (size_t)w;
	}
	return 0;
}

static void test_collect_small(void) {

	static const char reply[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Length: 5\r\n"
		"\r\n"
		"hello";

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s) != 0) {
		check("回环上建立一对已连接的描述符", 0);
		return;
	}

	if (write_all(s, reply, sizeof reply - 1) != 0) {
		check("对端写满整份应答", 0);
		(void)close(s);
		(void)close(c);
		return;
	}
	(void)close(s);

	char *buf = NULL;
	size_t len = 0;
	int r = http_collect_response(c, &buf, &len);

	check("完整应答：返回 0", r == 0);
	check("完整应答：字节数与内容逐字节相同",
	      buf != NULL && len == sizeof reply - 1 &&
	      memcmp(buf, reply, sizeof reply) == 0);
	check("完整应答：出参长度等于 strlen(buf)", buf != NULL && len == strlen(buf));

	free(buf);
	(void)close(c);
}

static void test_collect_empty(void) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s) != 0) {
		check("回环上建立一对已连接的描述符（空应答）", 0);
		return;
	}

	/* 一个字节都不发就关闭：recv 第一次就返回 0。 */
	(void)close(s);

	char *buf = NULL;
	size_t len = 0;
	int r = http_collect_response(c, &buf, &len);

	check("对端直接关闭：返回 0 而不是 -1", r == 0);
	check("对端直接关闭：长度 0、缓冲区是空串",
	      buf != NULL && len == 0 && buf[0] == '\0');

	free(buf);
	(void)close(c);
}

static void test_collect_multiround(void) {

	/* 4096 是 recv 的单次上限（BUFFER_SIZE），12288 字节至少要三轮才能收完。
	 * 这一项钉的是"追加循环"本身：每轮的 realloc 与 strncat 有没有把已收的字节
	 * 拼对、长度算对。单轮就收完的用例对 realloc 的错误是盲的。 */
	enum { PAYLOAD = 12288 };

	static char payload[PAYLOAD + 1];
	memset(payload, 'A', PAYLOAD);
	payload[PAYLOAD - 1] = 'Z';
	payload[PAYLOAD] = '\0';

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s) != 0) {
		check("回环上建立一对已连接的描述符（多轮）", 0);
		return;
	}

	if (write_all(s, payload, (size_t)PAYLOAD) != 0) {
		check("对端写满 12288 字节", 0);
		(void)close(s);
		(void)close(c);
		return;
	}
	(void)close(s);

	char *buf = NULL;
	size_t len = 0;
	int r = http_collect_response(c, &buf, &len);

	check("12288 字节分多轮收完：长度正确", r == 0 && len == (size_t)PAYLOAD);
	check("12288 字节分多轮收完：内容逐字节相同",
	      buf != NULL && len == (size_t)PAYLOAD &&
	      memcmp(buf, payload, (size_t)PAYLOAD) == 0);
	check("12288 字节分多轮收完：末尾是 Z（没有丢尾块）",
	      buf != NULL && len == (size_t)PAYLOAD && buf[PAYLOAD - 1] == 'Z');

	free(buf);
	(void)close(c);
}

static void test_collect_rst(void) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s) != 0) {
		check("回环上建立一对已连接的描述符（RST）", 0);
		return;
	}

	/* SO_LINGER 打开、l_linger = 0 时 close 不发 FIN 而发 RST（POSIX 对
	 * SO_LINGER 的说明；Linux 上实现为 tcp_close 里的"带 RST 的复位"）。
	 * 对端随后 recv 得到 -1 / ECONNRESET，而不是 0。 */
	struct linger lg;
	lg.l_onoff = 1;
	lg.l_linger = 0;
	(void)setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, (socklen_t)sizeof lg);
	(void)close(s);

	char *buf = NULL;
	size_t len = 0;
	int r = http_collect_response(c, &buf, &len);

	/* 第 4 条：原实现在这里崩（realloc(p, 0) 返回 NULL 之后 strncat 写它）。 */
	check("对端 RST：返回 -1（第 4 条）", r == -1);
	check("对端 RST：出参置 NULL、长度为 0，调用方 free 不会踩野指针",
	      buf == NULL && len == 0);

	free(buf);
	(void)close(c);
}

int main(void) {

	test_build_request();

	test_collect_small();
	test_collect_empty();
	test_collect_multiround();
	test_collect_rst();

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
