/*
 * test_alloc.c —— 分配容量与用途是否一致（2026-12-09）
 *
 * 第 5 条是"初始分配 4 字节、用途 1 字节"：`malloc(sizeof(int))` 配
 * `memset(result, 0, sizeof(int))`。在 x86-64 上 `sizeof(int) == 4 >= 1`，所以
 * 它不崩——"够用"是巧合，不是不变量。这类缺陷的观测面只有一处：**向分配器要了
 * 多少字节**。字符串内容是看不见这件事的（空串就是一个 NUL），返回值也看不见。
 *
 * 观测手段是链接期符号替换（GNU ld 的 `--wrap`）：链接时把所有对符号 S 的
 * **未定义引用**改指 `__wrap_S`，同时把 `__real_S` 解析成原来的 S。于被链接的
 * 目标文件（即 libhttpclient.a 里的 httpclient.o）对 malloc / calloc / realloc
 * 的引用绕到本文件的 `__wrap_*`，由它们记下请求字节数再转给 `__real_*`。
 * 三点限制必须知道：
 *
 *   - 只拦**本次链接里的目标文件**。libc 内部自己调的分配（例如 stdio 的缓冲区）
 *     不经过这里，所以日志里不会混进无关记录，也不能拿它统计整个进程的分配。
 *   - 本文件的 `check()` 用 printf 打印，printf 的缓冲区是 libc 自己分配的，
 *     同样不进日志。
 *   - `--wrap` 是 GNU ld 的功能，不是 C 语言或 POSIX 的东西。这个仓库只在
 *     Linux / gcc 上构建，代价可以接受；换到不支持它的链接器上这份二进制编不过，
 *     而不是悄悄测了个空。
 *
 * **为什么连 calloc 一起拦。** 只拦 malloc 会漏：`malloc(n)` 紧跟
 * `memset(p, 0, n)` 这个组合在 -O2 下被 GCC 折成一次 `calloc(1, n)`
 * （`-foptimize-strlen` 带的变换，实测见 README 第 7 节 12-09 那一节）。修的正是
 * 这一对语句，于是"修复前"在 -O2 构建里连一次 malloc 都看不到。只拦 malloc 的
 * 用例因此会把"优化器换了调用"读成"没有分配"。
 *
 * 断言的是两件事：
 *
 *   一、**初始分配就是 1 字节**（空字符串含 NUL 的容量），且只发生一次。这一项是
 *       第 5 条的靶子：修复前这里请求的是 4，用例 FAIL。
 *   二、**追加时请求的容量等于"已收字节数 + 1"**：realloc 的请求序列严格递增，
 *       最大的一笔恰好是最终长度 + 1——没有预留空洞，也没有哪一轮少算 1 字节。
 *       这一项修第 5 条之前之后都成立，它钉的是"容量账面"，防止以后改成 2 倍增长
 *       时把某处的 +1 丢掉（那时这一项会 FAIL，而内容比对可能仍然通过）。
 *
 * 用法：./bin/test_alloc
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 */

#include "httpclient.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>

#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ---------------------------------------------------------------- 拦截器 */

#define MAX_EVENTS 256

/* 初始分配：malloc 或 calloc 二者之一，记下"要了多少字节"与是哪一个。 */
static size_t init_req[MAX_EVENTS];
static const char *init_kind[MAX_EVENTS];
static int init_n;

/* 追加：realloc。单参数，请求的就是总容量。 */
static size_t realloc_req[MAX_EVENTS];
static int realloc_n;

/* 先给原型：-Wmissing-prototypes 要求定义之前有声明。 */
void *__wrap_malloc(size_t n);
void *__wrap_calloc(size_t count, size_t size);
void *__wrap_realloc(void *p, size_t n);

extern void *__real_malloc(size_t n);
extern void *__real_calloc(size_t count, size_t size);
extern void *__real_realloc(void *p, size_t n);

static void log_reset(void) {
	init_n = 0;
	realloc_n = 0;
}

void *__wrap_malloc(size_t n) {
	if (init_n < MAX_EVENTS) {
		init_req[init_n] = n;
		init_kind[init_n] = "malloc";
		init_n++;
	}
	return __real_malloc(n);
}

void *__wrap_calloc(size_t count, size_t size) {
	if (init_n < MAX_EVENTS) {
		init_req[init_n] = count * size;
		init_kind[init_n] = "calloc";
		init_n++;
	}
	return __real_calloc(count, size);
}

void *__wrap_realloc(void *p, size_t n) {
	if (realloc_n < MAX_EVENTS) {
		realloc_req[realloc_n] = n;
		realloc_n++;
	}
	return __real_realloc(p, n);
}

/* ---------------------------------------------------------------- 用例骨架 */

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

static void report_sizes(const char *tag) {
	(void)printf("      [%s] 初始分配 %d 次：", tag, init_n);
	for (int i = 0; i < init_n; i++) {
		(void)printf(" %s(%zu)", init_kind[i], init_req[i]);
	}
	(void)printf("；realloc 请求 %d 次：", realloc_n);
	for (int i = 0; i < realloc_n; i++) (void)printf(" %zu", realloc_req[i]);
	(void)printf("\n");
}

/* 与 test_wire 相同的回环建连：全在本进程内，端口由内核分配。 */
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

/* ---------------------------------------------------------------- 一、空应答 */

/* 对端一个字节不发就关闭：recv 第一次就返回 0，循环一次都不进。
 * 这是唯一能把"初始分配"单独隔出来的输入——有一次 realloc，账就混了。 */
static void test_empty(void) {

	int c = -1;
	int s = -1;
	if (loopback_pair(&c, &s) != 0) {
		check("回环上建立一对已连接的描述符（空应答）", 0);
		return;
	}
	(void)close(s);

	char *buf = NULL;
	size_t len = 0;

	log_reset();
	int r = http_collect_response(c, &buf, &len);

	report_sizes("空应答");

	check("空应答：返回 0", r == 0);
	check("空应答：缓冲区是空串、长度 0",
	      buf != NULL && len == 0 && buf[0] == '\0');
	check("空应答：初始分配恰好一次，请求 1 字节（第 5 条的靶子）",
	      init_n == 1 && init_req[0] == 1);
	check("空应答：没有 realloc（初始容量就够用）", realloc_n == 0);

	free(buf);
	(void)close(c);
}

/* ---------------------------------------------------------------- 二、多轮追加 */

static void test_grow(void) {

	enum { PAYLOAD = 12288 };  /* 4096 的单次上限，至少三轮 */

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

	log_reset();
	int r = http_collect_response(c, &buf, &len);

	report_sizes("多轮");

	check("12288 字节：长度与内容正确（回归）",
	      r == 0 && buf != NULL && len == (size_t)PAYLOAD &&
	      memcmp(buf, payload, (size_t)PAYLOAD) == 0);
	check("12288 字节：初始分配恰好一次，请求 1 字节",
	      init_n == 1 && init_req[0] == 1);
	check("12288 字节：realloc 至少三次（单轮就收完的话这一项是盲的）",
	      realloc_n >= 3);

	/* 严格递增：每一轮都往已收字节之后追加，请求量必须比上一轮大。 */
	int rising = 1;
	for (int i = 1; i < realloc_n; i++) {
		if (realloc_req[i] <= realloc_req[i - 1]) rising = 0;
	}
	check("12288 字节：realloc 请求量严格递增", rising);

	/* 容量账面：最后一次追加把累计字节数推到 len，于是那一笔请求 len + 1。
	 * 少算 1 字节（漏掉结尾 NUL）或预留空洞，都会让这一项 FAIL。 */
	size_t last = realloc_n > 0 ? realloc_req[realloc_n - 1] : 0;
	check("12288 字节：最后一次 realloc 请求 = 最终长度 + 1",
	      r == 0 && last == len + 1);

	int within = 1;
	for (int i = 0; i < realloc_n; i++) {
		if (realloc_req[i] > len + 1) within = 0;
	}
	check("12288 字节：没有一次 realloc 超过最终长度 + 1（不预留空洞）", within);

	free(buf);
	(void)close(c);
}

int main(void) {

	test_empty();
	test_grow();

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
