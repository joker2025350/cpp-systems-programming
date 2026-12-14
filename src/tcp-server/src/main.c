/*
 * main.c —— 薄驱动
 *
 * 只做三件事：看命令行参数、建监听并进入 epoll 循环、把读到的字节打到屏幕。
 * socket / bind / listen / accept / epoll_ctl / recv / close 全在 libtcpserver.a 里，
 * 本文件不重复编译任何模块源码——这样"库能被独立链接"每构建一次就被验证一次。
 *
 * 2026-12-14 的循环体与入库态有三处实质差别（对应 README 第 8 节第 1、6、7 条）：
 *   - 一次事件读到接收缓冲区空（tcp_server_drain），而不是只 recv 一次；
 *   - EAGAIN 不再被当成断开：只有 EOF 与真错误才关连接；
 *   - 输出按长度交出去（fwrite），不再依赖缓冲区尾部的 NUL。
 *
 * 仍在的缺陷：
 *   - printf 还在读路径上（第 18 条），每段一次；
 *   - epoll_wait 返回 -1 无条件 continue，不看 errno（第 8 条）；
 *   - 从不读 events[i].events，只按 data.fd 分支（第 9 条）。
 *
 * 不参与构建的 pthread 分支（第 19~21 条）保持入库时的样子，包括其中那行
 * printf("%s")——它不参与构建，改它没有观测面，反而会让那段"原文痕迹"失真。
 */

#include "tcpserver.h"

#include <stdio.h>
#include <stdlib.h>

#include <sys/epoll.h>		/* epoll_wait / EPOLLIN / struct epoll_event */

/* 每读到一段就交到这里。用 fwrite 而不是 printf("%s") 是第 7 条的修法：
 * C11 7.21.6.1p8 要求 %s 的参数指向"以空字符结尾的字符数组"，而 recv 不追加
 * 终止符——一次读满 1024 字节时数组里没有 0，%s 会越界读。fwrite 按长度写，
 * 既不依赖 NUL，也不因为数据里出现 0 字节而截断（%s 会截断）。
 *
 * 三次 stdio 调用拼一行，是因为这一行既要格式化又要按长度输出字节。
 * 每段一次 printf 系列的代价记在第 18 条。 */
static void print_chunk(void *ctx, const char *buf, size_t len) {

	(void)ctx;
	(void)printf("Recv: ");
	(void)fwrite(buf, 1, len, stdout);
	(void)printf(", %zu byte(s)\n", len);
}

/* 原文这里是裸的 #if 0，client_routine 定义在块外、调用在块内。用同一个宏
 * 管住定义与调用是 2026-11-25 入库时的编译层改动，等价于原文的 #if 0。
 * 这段代码不参与构建；它的问题（第 19~21 条）留在这里，因为第二阶段一旦启用
 * 就是真缺陷。 */
#define TCP_SERVER_PTHREAD	0

#if TCP_SERVER_PTHREAD

void *client_routine(void *arg) {

	int clientfd = *(int *)arg;

	while (1) {

		char buffer[TCP_SERVER_BUFFER_SIZE] = {0};
		int len = tcp_server_read(clientfd, buffer, sizeof(buffer));
		if (len < 0) {
			(void)close(clientfd);
			break;
		} else if (len == 0) { // disconnect
			(void)close(clientfd);
			break;
		} else {
			(void)printf("Recv: %s, %d byte(s)\n", buffer, len);
		}

	}

}

#endif /* TCP_SERVER_PTHREAD */


// ./tcp-server <port>

int main(int argc, char *argv[]) {

	if (argc < 2) {
		(void)printf("Param Error\n");
		return -1;
	}
	int port = atoi(argv[1]);

	int sockfd = tcp_server_socket();

	if (tcp_server_bind_any(sockfd, port) < 0) {
		perror("bind");
		return 2;
	}

	if (tcp_server_listen(sockfd, TCP_SERVER_BACKLOG) < 0) {
		perror("listen");
		return 3;
	}
	//

#if TCP_SERVER_PTHREAD

	while (1) {

		struct sockaddr_in client_addr;
		memset(&client_addr, 0, sizeof(struct sockaddr_in));
		socklen_t client_len = (socklen_t)sizeof(client_addr);

		int clientfd = accept(sockfd, (struct sockaddr *)&client_addr, &client_len);

		pthread_t thread_id;
		pthread_create(&thread_id, NULL, client_routine, &clientfd);

	}

#else

	int epfd = tcp_server_epoll_create();
	struct epoll_event events[TCP_SERVER_EPOLL_EVENTS] = {0};

	/* 监听描述符按 EPOLLIN（水平触发）注册：它是一个"总等着被 accept"的 fd，
	 * 用 ET 会丢掉同一批里第 2 个及以后的连接。返回值不看，第 4 条。 */
	(void)tcp_server_epoll_add(epfd, sockfd, EPOLLIN);

	while (1) {

		int nready = epoll_wait(epfd, events, TCP_SERVER_EPOLL_EVENTS, 5); // -1, 0, 5
		if (nready == -1) continue;

		int i = 0;
		for (i = 0;i < nready;i ++) {

			if (events[i].data.fd == sockfd) { // listen

				/* accept + 按 EPOLLIN | EPOLLET 注册都在库里面。
				 * 返回的连接 fd 不用再做什么，所以没有变量接它。 */
				(void)tcp_server_accept(sockfd, epfd);

			} else {

				int clientfd = events[i].data.fd;

				/* 读到缓冲区空为止。buffer 只是库里取数的中转站，容量与
				 * "这次能收多少字节"无关：65536 字节会被分成 64 段逐段交付
				 * （第 1、17 条）。不再需要零初始化——按长度输出不依赖 NUL。 */
				char buffer[TCP_SERVER_BUFFER_SIZE];
				size_t got = 0;
				int rc = tcp_server_drain(clientfd, buffer, sizeof(buffer),
				                          print_chunk, NULL, &got);

				if (rc == TCP_SERVER_AGAIN) {
					/* 读空了，连接还能用：等下一次状态变化（第 6 条）。
					 * 入库态把这条路径也送进 close，一个非阻塞连接第一次
					 * 读完就会被自己关掉。 */
					continue;
				}

				/* TCP_SERVER_EOF（对端 FIN）或 -1（真错误）：关连接。 */
				(void)tcp_server_close(clientfd, epfd);

			}

		}

	}


#endif

	return 0;
}
