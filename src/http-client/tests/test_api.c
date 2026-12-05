/*
 * test_api.c —— 拆库之后的接口检查（2026-12-05）
 *
 * 这一天没有可断言的报文级行为：请求仍然在 http_send_request 内部用一行 sprintf 拼，
 * 应答仍然在同一个函数的 while 循环里收，两段之间没有可单独调用的入口。所以这里只
 * 钉住"拆分是否真的发生了"和本层唯一能离线跑的那件事（名字解析）。
 *
 * 编译期就已经完成的两件事，不占检查项：
 *   - 签名契约：三个函数取进显式写出完整类型的函数指针里，形参个数、类型、返回类型
 *     任一处漂移都直接编译错误。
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
 *        是"返回值指向静态缓冲区"这条限制的可观测形式。等 12-xx 换成 getaddrinfo
 *        （调用方给缓冲区）时，这一项要跟着改写成新契约，不能照抄。
 *
 * 不检查的：请求字节（第 3 条缺陷就在那行 sprintf 里，但它的输入来自命令行，
 * 没有可替换的入口）、应答收尾行为（第 4 条的崩溃需要"对端 RST"，要假服务器，
 * 也仍然要能进到函数里）。两件事都要等 12-06 把 build_request 与 collect_response
 * 暴露出来之后才有断言的位置。
 *
 * 用法：./bin/test_api
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 */

#include "httpclient.h"

#include <stdio.h>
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
	(void)p_create_socket;
	(void)p_send_request;

	char *ip = p_host_to_ip("localhost");
	check("localhost 能解析出地址", ip != NULL);
	check("localhost 解析成 127.0.0.1", ip != NULL && strcmp(ip, "127.0.0.1") == 0);

	/* 第 3 项必须在上面那次 strcmp 之后取，否则 ip 指向的内容已经被覆盖。 */
	char *again = http_host_to_ip("localhost");
	check("两次调用共用一块静态缓冲区且内容相同（第 14 条）",
	      again != NULL && again == ip && strcmp(again, "127.0.0.1") == 0);

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
