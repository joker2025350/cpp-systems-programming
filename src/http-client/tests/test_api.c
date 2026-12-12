/*
 * test_api.c —— 拆库之后的接口检查（2026-12-05 建立，2026-12-07 补空输入，
 *              2026-12-12 把签名契约补齐到七个函数）
 *
 * 拆库那天没有可断言的报文级行为：请求仍在 http_send_request 内部用一行 sprintf 拼，
 * 应答仍在同一个函数的 while 循环里收。所以这里只钉住"拆分是否真的发生了"和本层
 * 唯一能离线跑的那件事（名字解析）。2026-12-06 的两个新入口有自己的用例文件
 * （tests/test_wire.c），本文件只把它们的签名一并纳入编译期契约。
 *
 * 编译期就已经完成的两件事，不占检查项：
 *   - 签名契约：七个函数各取进一个显式写出完整类型的函数指针里，形参个数、类型、
 *     返回类型任一处漂移都直接编译错误。2026-12-12 补齐了两处：`http_set_nonblock`
 *     （12-10 加的）与 `http_send_all`（12-12 加的）此前都不在这个契约里，文档却
 *     写着"12-10 补进来了"——这类"文档说验过、代码里没有"的偏差只有在补第三个入口
 *     时才会露出来，补的方式是让代码追上文档，不是删掉那句话。
 *   - 头文件自足与独立链接：本文件只 #include "httpclient.h"，链接的只有
 *     libhttpclient.a，不编译任何模块源码。头文件漏一个 include 就编不过；
 *     库里缺一个符号就链接失败。
 *
 * 检查项：
 *   1~2. http_host_to_ip("localhost")。这是本层唯一不碰网络的路径：glibc 的 NSS
 *        默认顺序里 files 在 dns 之前（/etc/nsswitch.conf 的 `hosts: files ...`），
 *        localhost 由 /etc/hosts 命中，不会发出任何查询。前提是 /etc/hosts 里有
 *        `127.0.0.1 localhost`（Debian/Ubuntu 默认有）。
 *   3.   第 14 条的机械证据：两次调用返回同一个地址、内容相同。这不是希望的行为，
 *        是"返回值指向静态缓冲区"这条限制的可观测形式。等换成 getaddrinfo
 *        （调用方给缓冲区）时，这一项要跟着改写成新契约，不能照抄。
 *   4~7. 第 2 条（2026-12-07 关闭）：NULL 与"解析失败"都只产生返回值，不产生
 *        解引用。四项都不碰网络：http_host_to_ip(NULL) 在查名字之前返回，
 *        http_create_socket(NULL) 在建 socket 之前返回；http_send_request("", "/")
 *        会走到 gethostbyname 那一层，空名字在解析器里本地判失败（实测 5 ms、
 *        strace 里没有 AF_INET socket），再由 ip == NULL 那条守卫返回 NULL。
 *        所以四项都能在没有网卡、没有 /etc/hosts、没有 DNS 的机器上跑。
 *
 * 不检查的：真实网络路径（解析成功的域名 -> 建连 -> 收发）。它需要一台对端，
 * 用例里没有可替换的靶子——域名解析用的是 gethostbyname，目标地址来自系统 DNS
 * 配置，进程内改不了。第 2 条在真实域名上的表现（退出码 2、不再 SIGSEGV）
 * 由第 5 节的一次实测记录，不挂进 make test。
 *
 * 用法：./bin/test_api
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 */

#include "httpclient.h"

#include <stdio.h>
#include <stddef.h>
#include <string.h>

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

int main(void) {

	/* 签名契约（编译期）：写法本身就是要验的东西，运行期不再判断。 */
	char *(*p_host_to_ip)(const char *) = http_host_to_ip;
	int (*p_create_socket)(char *) = http_create_socket;
	char *(*p_send_request)(const char *, const char *) = http_send_request;
	int (*p_build_request)(const char *, const char *, char *, size_t) = http_build_request;
	int (*p_send_all)(int, const void *, size_t, int) = http_send_all;
	int (*p_collect_response)(int, char **, size_t *) = http_collect_response;
	int (*p_set_nonblock)(int) = http_set_nonblock;
	(void)p_create_socket;
	(void)p_send_request;
	(void)p_build_request;
	(void)p_send_all;
	(void)p_collect_response;
	(void)p_set_nonblock;

	char *ip = p_host_to_ip("localhost");
	check("localhost 能解析出地址", ip != NULL);
	check("localhost 解析成 127.0.0.1", ip != NULL && strcmp(ip, "127.0.0.1") == 0);

	/* 第 3 项必须在上面那次 strcmp 之后取，否则 ip 指向的内容已经被覆盖。 */
	char *again = http_host_to_ip("localhost");
	check("两次调用共用一块静态缓冲区且内容相同（第 14 条）",
	      again != NULL && again == ip && strcmp(again, "127.0.0.1") == 0);

	/*
	 * 第 2 条：NULL 不许进到 gethostbyname / inet_addr 里。下面四项都是纯返回值
	 * 断言，不建连接、不查名字、不出网。
	 */
	check("http_host_to_ip(NULL) 返回 NULL（第 2 条）",
	      http_host_to_ip(NULL) == NULL);
	check("http_create_socket(NULL) 返回 -1（第 2 条）",
	      http_create_socket(NULL) == -1);

	/*
	 * 这一项才是 http_send_request 里那处守卫的断言：输入是空串（不是 NULL），
	 * 于是 http_build_request 自己的 NULL 检查兜不住它，只有 ip == NULL 那条路
	 * 能让结果是 NULL。空串在解析器里本地就失败（实测 5 ms，strace 里连一个
	 * AF_INET socket 都没有），所以仍然离线。
	 * 变异检验：把这处守卫删掉，本项以崩溃被抓——-1 被当成描述符送进
	 * http_collect_response，`FD_SET(-1, ...)` 里 `1UL << (-1 % 64)` 是负移位
	 * （C11 6.5.7p3：移位量为负是未定义行为），glibc 的 fortify 版本直接
	 * `__chk_fail` 终止，UBSan 报 "shift exponent -1 is negative"。所以判变异
	 * 要看退出码，不能只看有没有 FAIL（12-06 在 `len < 0` 那条变异上踩过同一坑）。
	 */
	check("解析失败时 http_send_request 返回 NULL（第 2 条，空前缀名）",
	      http_send_request("", "/") == NULL);

	/*
	 * 这一项钉的是契约（NULL 进、NULL 出、不崩），不是 ip 守卫：hostname 为 NULL 时
	 * http_build_request 自己也会返回 -1，两条路都通向 NULL。变异检验里把它标出来了——
	 * 删掉 ip 守卫这一项照样通过。留着是因为"崩不崩"本身值得每次构建都验一遍。
	 */
	check("http_send_request(NULL, ...) 返回 NULL 而不是崩",
	      http_send_request(NULL, "/") == NULL);

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
