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
	check("两次调用共用一块静态缓冲区且内容相同",
	      again != NULL && again == ip && strcmp(again, "127.0.0.1") == 0);

	/*
	 * 断言，不建连接、不查名字、不出网。
	 */
	check("http_host_to_ip(NULL) 返回 NULL",
	      http_host_to_ip(NULL) == NULL);
	check("http_create_socket(NULL) 返回 -1",
	      http_create_socket(NULL) == -1);

	/*
	 * 这一项才是 http_send_request 里那处守卫的断言：输入是空串（不是 NULL），
	 * 于是 http_build_request 自己的 NULL 检查兜不住它，只有 ip == NULL 那条路
	 * AF_INET socket 都没有），所以仍然离线。
	 * http_collect_response，`FD_SET(-1, ...)` 里 `1UL << (-1 % 64)` 是负移位
	 * （C11 6.5.7p3：移位量为负是未定义行为），glibc 的 fortify 版本直接
	 */
	check("解析失败时 http_send_request 返回 NULL",
	      http_send_request("", "/") == NULL);

	/*
	 * 这一项钉的是契约（NULL 进、NULL 出、不崩），不是 ip 守卫：hostname 为 NULL 时
	 * 删掉 ip 守卫这一项照样通过。留着是因为"崩不崩"本身值得每次构建都验一遍。
	 */
	check("http_send_request(NULL, ...) 返回 NULL 而不是崩",
	      http_send_request(NULL, "/") == NULL);

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
