/*
 * main.c —— 薄驱动
 *
 * 只做三件事：看命令行参数、建监听并进入 epoll 循环、把读到的字节打到屏幕。
 * socket / bind / listen / accept / epoll_ctl / recv / close 全在 libtcpserver.a 里，
 * 本文件不重复编译任何模块源码——这样"库能被独立链接"每构建一次就被验证一次。
 *
 * 循环体与入库态逐行对应，缺陷也逐行保留：
 *   - 每次事件只读一次（第 1 条），超出的字节留在内核缓冲区；
 *   - clientfd 没有切成 O_NONBLOCK（第 2 条），所以"读到 EAGAIN"这件事
 *     当前不会发生；
 *   - recv 的 -1 与 0 走同一个出口，一律 close（第 6 条）；
 *   - printf("%s") 依赖 NUL，而 recv 不追加终止符（第 7 条）；
 *   - epoll_wait 返回 -1 无条件 continue，不看 errno（第 8 条）；
 *   - 从不读 events[i].events，只按 data.fd 分支（第 9 条）。
 *
 * 与入库态唯一的可见差别：那几行系统调用现在是一次函数调用。
 * 输出格式、退出码、循环节奏、缓冲区的零初始化全部不变。
 */

#include "tcpserver.h"

#include <stdio.h>
#include <stdlib.h>

#include <sys/epoll.h>		/* epoll_wait / EPOLLIN / struct epoll_event */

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

				/* 每次事件都从一张全零的缓冲区开始，与原文相同：
				 * 这是 len < 1024 时 %s 还能在数组内找到终止符的唯一原因
				 * （第 7 条的侥幸，不是保证）。 */
				char buffer[TCP_SERVER_BUFFER_SIZE] = {0};
				int len = tcp_server_read(clientfd, buffer, sizeof(buffer));
				if (len < 0) {
					(void)tcp_server_close(clientfd, epfd);

				} else if (len == 0) { // disconnect
					(void)tcp_server_close(clientfd, epfd);

				} else {
					(void)printf("Recv: %s, %d byte(s)\n", buffer, len);
				}


			}

		}

	}


#endif

	return 0;
}
