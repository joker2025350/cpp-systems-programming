/*
 * httpclient.c —— 手写 HTTP/1.1 请求、把应答原始字节取回（TCP 阻塞 socket + select）
 *
 * 实现来自 D:\7. http客户端请求\code\httprequest.c（2019 年的课程示例），
 * 2026-11-24 入库时是单文件程序，2026-12-05 拆出本文件与 include/httpclient.h。
 * 拆分只动了链接属性与文件位置，**函数体一行未改，缺陷一条未修**。
 * 15 条已知缺陷见 README 第 8 节，按日期逐条修的过程见第 7 节。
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


#define HTTP_VERSION		"HTTP/1.1"
#define CONNETION_TYPE		"Connection: close\r\n"

#define BUFFER_SIZE		4096


/*
 * 域名 -> 点分十进制 IPv4 字符串。
 * gethostbyname 返回的 hostent 与 inet_ntoa 返回的字符串都在静态区里，
 * 下一次调用会覆盖（见 README 第 8 节第 14 条）。
 */
char *http_host_to_ip(const char *hostname) {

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
 * socket() 的返回值没有检查，connect() 失败时描述符也不关（README 第 8 节 1、10 条）。
 */
int http_create_socket(char *ip) {

	int sockfd = socket(AF_INET, SOCK_STREAM, 0);

	struct sockaddr_in sin = {0};
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)80); //
	sin.sin_addr.s_addr = inet_addr(ip);

	if (0 != connect(sockfd, (struct sockaddr*)&sin, (socklen_t)sizeof(struct sockaddr_in))) {
		return -1;
	}

	fcntl(sockfd, F_SETFL, O_NONBLOCK);

	return sockfd;

}

/*
 * 发一个 GET 请求，把应答原样收进堆上的字符串返回。
 * 调用方负责 free；没有 close(sockfd)，描述符在这里泄漏（README 第 8 节第 10 条）。
 */
char * http_send_request(const char *hostname, const char *resource) {

	char *ip = http_host_to_ip(hostname); //
	int sockfd = http_create_socket(ip);

	char buffer[BUFFER_SIZE] = {0};
	sprintf(buffer,
"GET %s %s\r\n"
"Host: %s\r\n"
"%s\r\n"
"\r\n",

		resource, HTTP_VERSION,
		hostname,
		CONNETION_TYPE
	);

	send(sockfd, buffer, strlen(buffer), 0);



	//select

	fd_set fdread;

	FD_ZERO(&fdread);
	FD_SET(sockfd, &fdread);

	struct timeval tv;
	tv.tv_sec = 5;
	tv.tv_usec = 0;

	char *result = malloc(sizeof(int));
	memset(result, 0, sizeof(int));

	while (1) {

		int selection = select(sockfd+1, &fdread, NULL, NULL, &tv);
		if (!selection || !FD_ISSET(sockfd, &fdread)) {
			break;
		} else {

			memset(buffer, 0, (size_t)BUFFER_SIZE);
			int len = (int)recv(sockfd, buffer, (size_t)BUFFER_SIZE, 0);
			if (len == 0) { // disconnect
				break;
			}

			result = realloc(result, (strlen(result) + (size_t)len + 1) * sizeof(char));
			strncat(result, buffer, (size_t)len);
		}

	}

	return result;
}
