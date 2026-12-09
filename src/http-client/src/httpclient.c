/*
 * httpclient.c —— 手写 HTTP/1.1 请求、把应答原始字节取回（TCP 阻塞 socket + select）
 *
 * 实现来自 D:\7. http客户端请求\code\httprequest.c（2019 年的课程示例），
 * 2026-11-24 入库时是单文件程序，2026-12-05 拆出本文件与 include/httpclient.h，
 * 2026-12-06 又把"拼请求"与"收应答"各提成一个函数。
 * 16 条已知缺陷见 README 第 8 节，按日期逐条修的过程见第 7 节。
 *
 * 入库时只做了"让它在 -Wall -Wextra -Wconversion 与加严旗标下零警告"所必需的改动，
 * 都是编译层面的事，输出字节与原始示例完全相同（历史记录，留在这里便于与原文对照）：
 *   1. 补上缺失的头文件 <sys/select.h> 与 <stdint.h>。select / fd_set / FD_ZERO /
 *      FD_ISSET / struct timeval 按 POSIX 声明在 <sys/select.h>，原文只包了
 *      <sys/socket.h>，于是 fd_set 是未知类型、timeval 的 storage size 未知——
 *      这两条是编译错误，不是警告。gethostbyname / inet_addr / inet_ntoa 在
 *      glibc 2.35 上是无条件声明的，所以**不需要** -D_DEFAULT_SOURCE，
 *      这一点与 dns-client 不同（那边 random/srandom/bzero 藏在 __USE_MISC 之后）。
 *      <stdint.h> 只为下面的 (uint16_t) 显式转换。
 *   2. 显式转换，消掉 -Wconversion / -Wsign-conversion：htons((uint16_t)80)、
 *      (socklen_t)sizeof(struct sockaddr_in)、(size_t)BUFFER_SIZE、
 *      (int)recv(...)，以及 strncat 的第三参数 (size_t)len。
 *      **转换不改变任何行为**，但把 len 可能是 -1 这件事显式化了，见 README 第 8 节第 4 条。
 *   3. 请求格式串从"行尾反斜杠续行"改成"相邻字符串字面量"，逐字节相同。
 *      继续用反斜杠时，行尾多一个空格就会被悄悄拼进请求里，肉眼看不出来。
 *
 * 刻意没有动的一处：宏名 CONNETION_TYPE 的拼写沿用原文（少一个 C）。它是本文件内的
 * 标识符，改名只会让"与原始示例对照"变难。
 */

#include "httpclient.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include <netdb.h>
#include <fcntl.h>
#include <errno.h>


#define HTTP_VERSION		"HTTP/1.1"
#define CONNETION_TYPE		"Connection: close\r\n"

#define BUFFER_SIZE		4096

/*
 * 请求的格式串，也就是"请求字节长什么样"的唯一出处（README 第 3 节按它逐字节写）。
 * 写成相邻字符串字面量而不是行尾反斜杠续行：续行时行尾多一个空格会被悄悄拼进请求，
 * 肉眼看不出来（这是 2026-11-24 入库时就改掉的）。
 */
#define REQUEST_FORMAT		"GET %s %s\r\n"		\
				"Host: %s\r\n"		\
				"%s\r\n"		\
				"\r\n"


/*
 * 域名 -> 点分十进制 IPv4 字符串。
 * gethostbyname 返回的 hostent 与 inet_ntoa 返回的字符串都在静态区里，
 * 下一次调用会覆盖（见 README 第 8 节第 14 条）。
 *
 * hostname 为 NULL 时直接返回 NULL（2026-12-07 加）。不设这一处，NULL 会原样交给
 * gethostbyname：POSIX 没有规定它对无效名字的表现，glibc 2.35 上实测是 SIGSEGV
 * （一个 3 行的 stub 直接调 `gethostbyname(NULL)`，退出码 139），崩在 libc 内部
 * 处理主机名的那一段，不在本模块的代码里。返回值本来就表示"解析失败"，
 * NULL 输入归到这一类。
 */
char *http_host_to_ip(const char *hostname) {

	if (hostname == NULL) return NULL;

	struct hostent *host_entry = gethostbyname(hostname); //dns

	// 14.215.177.39 -->
	//inet_ntoa ( unsigned int --> char *
	// 0x12121212 --> "18.18.18.18"
	if (host_entry) {
		return inet_ntoa(*(struct in_addr*)*host_entry->h_addr_list);
	}

	return NULL;
}

/*
 * 建一条到 ip:80 的 TCP 连接，成功后切成非阻塞并返回描述符。
 *
 * 失败一律返回 -1，`errno` 保留失败原因（2026-12-08）：
 *   - `socket()` 失败：POSIX 规定它返回 -1 并置 errno（EMFILE / ENFILE / EAFNOSUPPORT
 *     等），此时直接返回，不再往下走。原来没有这一行，-1 会进 `connect`，得到 EBADF，
 *     于是"描述符耗尽"被伪装成"描述符非法"，真正的原因被覆盖掉。
 *   - `connect()` 失败：描述符在这里关掉（原来不关，是第 10 条的一半）。
 *     关之前先存 errno、关之后写回：POSIX 允许 `close` 在失败时改写 errno，
 *     状态是"连接失败"这件事不能被 `close` 的副作用冲掉。
 *
 * ip 为 NULL 时返回 -1（2026-12-07 加）。这一处是本条缺陷的解引用点：inet_addr 的
 * 形参按 POSIX 必须是"以 NUL 结尾的、标准点分十进制形式的字符串"，NULL 不是字符串，
 * 进到函数体里就成了空指针解引用（实测崩在 strtoul）。它同时是公开函数，不能不设防——
 * 只在 http_send_request 里拦，直接调用本函数的人仍然会崩。
 */
int http_create_socket(char *ip) {

	if (ip == NULL) return -1;

	int sockfd = socket(AF_INET, SOCK_STREAM, 0);
	if (sockfd < 0) return -1;

	struct sockaddr_in sin = {0};
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)80); //
	sin.sin_addr.s_addr = inet_addr(ip);

	if (0 != connect(sockfd, (struct sockaddr*)&sin, (socklen_t)sizeof(struct sockaddr_in))) {
		int saved = errno;
		close(sockfd);
		errno = saved;
		return -1;
	}

	fcntl(sockfd, F_SETFL, O_NONBLOCK);

	return sockfd;

}

/*
 * 拼请求。两遍 snprintf：第一遍只问"要多少字节"，第二遍才写。
 *
 * 为什么不直接用 sprintf 再检查长度：sprintf 写越界的那一刻就已经是 C11 6.5.2.1p2
 * 的未定义行为，事后检查救不回来。snprintf 则按 C11 7.21.6.5p4 保证"最多写 cap-1
 * 个字符再加一个 NUL"，返回的是"若容量足够会写多少个字符"，于是"够不够"可以在
 * 写入之前判断。
 *
 * 先问长度再写，是为了让失败时 out 一个字节都不动：只写一遍的话，snprintf 会先把
 * 前缀写进去再返回"还需要更多"，失败路径上 out 就被半截请求污染了。
 */
int http_build_request(const char *hostname, const char *resource,
		       char *out, size_t cap) {

	if (hostname == NULL || resource == NULL || out == NULL) return -1;
	if (cap == 0) return -1;

	int need = snprintf(NULL, 0, REQUEST_FORMAT,
			    resource, HTTP_VERSION, hostname, CONNETION_TYPE);
	if (need < 0) return -1;
	if ((size_t)need >= cap) return -1;

	(void)snprintf(out, cap, REQUEST_FORMAT,
		       resource, HTTP_VERSION, hostname, CONNETION_TYPE);

	return need;
}

/*
 * 收应答：select 等可读 -> recv 一次最多 4096 字节 -> 追加到堆上的字符串，
 * 直到 recv 返回 0 或 select 等满 5 秒。函数体是 2026-12-05 那个 while 循环的
 * 原样搬移，唯一的语义改动是 recv 返回 -1 的处理（见下面第 4 条那段注释）。
 *
 * 照旧没有动的地方：timeval 与 fd_set 仍不在循环里重建（第 7、8 条）；
 * 追加仍是 strlen + strncat，也就是每轮从头扫一遍（性能一节说它是 O(n²)）。
 *
 * 初始分配与初始化在 2026-12-09 一并对齐（第 5 条关闭）：malloc(1) + result[0] = '\0'。
 * 原来那句是 malloc(sizeof(int)) + memset(result, 0, sizeof(int))——为"存一个空字符串"
 * 申请了 4 字节，写得也是 4 字节。x86-64 上 sizeof(int) == 4 ≥ 1，于是"够用"是巧合，
 * 不是不变量；两处都是按 int 的大小算的，谁改了其中一处，另一处就变成越界。
 */
int http_collect_response(int fd, char **out_buf, size_t *out_len) {

	if (out_buf == NULL || out_len == NULL) return -1;

	*out_buf = NULL;
	*out_len = 0;

	char buffer[BUFFER_SIZE] = {0};

	fd_set fdread;

	FD_ZERO(&fdread);
	FD_SET(fd, &fdread);

	struct timeval tv;
	tv.tv_sec = 5;
	tv.tv_usec = 0;

	/*
	 * 第 5 条（2026-12-09 关闭）：容量按用途算，就是"一个空字符串"的 1 字节
	 * （含结尾 NUL），不是 sizeof(int)。初始化也只写这 1 字节——写满 sizeof(int)
	 * 与 malloc(1) 配在一起就是越界写（C11 6.5.2.1p2 的未定义行为）。
	 * 空字符串这个用途没有变，变的是它现在与容量是同一个数。
	 */
	char *result = malloc(1);
	if (result == NULL) return -1;
	result[0] = '\0';

	while (1) {

		int selection = select(fd+1, &fdread, NULL, NULL, &tv);
		if (!selection || !FD_ISSET(fd, &fdread)) {
			break;
		} else {

			memset(buffer, 0, (size_t)BUFFER_SIZE);
			int len = (int)recv(fd, buffer, (size_t)BUFFER_SIZE, 0);
			if (len == 0) { // disconnect
				break;
			}

			/*
			 * 第 4 条：原来这里没有这一行，len == -1 会被当成"追加 -1 字节"，
			 * (size_t)len 变成 SIZE_MAX，长度回绕成 0，realloc(p, 0) 释放并
			 * 返回 NULL，紧接着 strncat 写 NULL。给出返回值语义之后，recv
			 * 的 -1 只能是失败——这就是修法本身，不是顺手改的。
			 */
			if (len < 0) {
				free(result);
				return -1;
			}

			char *grown = realloc(result, strlen(result) + (size_t)len + 1);
			if (grown == NULL) {
				free(result);
				return -1;
			}
			result = grown;

			strncat(result, buffer, (size_t)len);
		}

	}

	*out_buf = result;
	*out_len = strlen(result);

	return 0;
}

/*
 * 发一个 GET 请求，把应答原样收进堆上的字符串返回。
 * 调用方负责 free。描述符在返回之前关掉（2026-12-08，第 10 条）。
 *
 * 三条失败路径各关一次，成功路径也关一次——一共四处，写成"拿不到就返回、
 * 其余都落到末尾"会漏掉中间那两条，所以干脆每一条出口自己关。
 */
char * http_send_request(const char *hostname, const char *resource) {

	char *ip = http_host_to_ip(hostname); //

	/*
	 * 第 1 条（2026-12-08 关闭）：这里看 http_create_socket 的返回值。
	 *
	 * 原来这处判的是 `ip == NULL`（12-07 加的），理由是"create_socket 的 -1 在本函数
	 * 里没人看"。第 1 条修完之后那条理由不成立：socket() / connect() 的失败现在都以
	 * -1 落到这里，判一次就够，不必在两层各判一次同一个条件。`ip` 为 NULL 时仍然走
	 * 这条路——`http_create_socket` 自己的 NULL 守卫会立刻返回 -1，不发任何系统调用。
	 *
	 * 不判会怎样（12-07 的变异检验里实测过）：-1 被当描述符送进 send 与
	 * `http_collect_response`，后者 `FD_SET(-1, ...)` 里 `1UL << (-1 % 64)` 是负移位
	 * （C11 6.5.7p3：移位量为负是未定义行为），最后返回一块内容为空的字符串——
	 * 调用方看到"成功但应答为空"，比崩更难查。
	 */
	int sockfd = http_create_socket(ip);
	if (sockfd < 0) {
		return NULL;
	}

	char buffer[BUFFER_SIZE] = {0};
	int n = http_build_request(hostname, resource, buffer, sizeof buffer);
	if (n < 0) {
		close(sockfd);
		return NULL;
	}

	send(sockfd, buffer, (size_t)n, 0);

	char *result = NULL;
	size_t len = 0;

	int rc = http_collect_response(sockfd, &result, &len);

	/*
	 * 先关再判：成功与失败两条路都要关，而失败时 `result` 已被
	 * `http_collect_response` 置 NULL（它的失败契约），没有别的东西要收尾。
	 */
	close(sockfd);

	if (rc != 0) {
		return NULL;
	}

	/* 驱动按 %s 打印，长度这里用不上；它留给"按字节输出"的下一个调用方。 */
	(void)len;

	return result;
}

