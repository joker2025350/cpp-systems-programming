#include "tcpserver.h"

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>		/* EMFILE / ENFILE */
#include <time.h>		/* struct timespec / nanosleep（EMFILE 退避） */

#include <sys/epoll.h>		/* epoll_wait / EPOLLIN / struct epoll_event */

/* 本文件要 nanosleep，所以 main.o 单独带 -D_POSIX_C_SOURCE=200809L
 * （见 Makefile）：-std=c11 打开 __STRICT_ANSI__，严格模式下 glibc 不给
 * POSIX 声明。库本身仍然零宏。 */

/*
 * C11 7.21.6.1p8 要求 %s 的参数指向"以空字符结尾的字符数组"，而 recv 不追加
 * 终止符——一次读满 1024 字节时数组里没有 0，%s 会越界读。fwrite 按长度写，
 * 既不依赖 NUL，也不因为数据里出现 0 字节而截断（%s 会截断）。
 *
 * 三次 stdio 调用拼一行，是因为这一行既要格式化又要按长度输出字节。
  */
static void print_chunk(void *ctx, const char *buf, size_t len) {

	(void)ctx;
	(void)printf("Recv: ");
	(void)fwrite(buf, 1, len, stdout);
	(void)printf(", %zu byte(s)\n", len);
}

/*
  */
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
	 * 用 ET 会丢掉同一批里第 2 个及以后的连接。
	  */
	if (tcp_server_epoll_add(epfd, sockfd, EPOLLIN) < 0) {
		perror("epoll_ctl(ADD listen)");
		return 4;
	}

	while (1) {

		int nready = epoll_wait(epfd, events, TCP_SERVER_EPOLL_EVENTS, 5); // -1, 0, 5
		/*
		 * （signal(7)：重试即可），继续等；其余（EBADF = epfd 失效、
		 * EINVAL = epfd 不是 epoll 实例、EFAULT = 内核没拷贝成功）
		 * 是持续性错误，重来一次立刻又返回 -1，循环会变成占满 CPU 的
		 * 忙等——必须报告并退出。 */
		if (nready < 0) {
			if (errno == EINTR) continue;
			perror("epoll_wait");
			return 5;
		}

		int i = 0;
		for (i = 0;i < nready;i ++) {

			if (events[i].data.fd == sockfd) { // listen

				/* accept + 切非阻塞 + 按 EPOLLIN | EPOLLET 注册都在库里面。
				 * 成功时连接已注册，驱动不再需要这个 fd 号，只用返回值判断成败。
				 * （RLIMIT_NOFILE 或系统级限制），监听 fd 仍处于可读状态，立刻
				 * 重试会 100% 占满 CPU：退避 50 毫秒再试。ECONNABORTED / EINTR
				 * 的统一错误出口。 */
				int clientfd = tcp_server_accept(sockfd, epfd);

				if (clientfd < 0) {
					if (errno == EMFILE || errno == ENFILE) {
						struct timespec ts;

						ts.tv_sec = 0;
						ts.tv_nsec = 50 * 1000 * 1000L;
						(void)nanosleep(&ts, NULL);
					}
					continue;
				}

			} else {

				int clientfd = events[i].data.fd;
				uint32_t mask = events[i].events;
				/*
				 * EPOLLERR 一节：不受 events 掩码影响）。它们是"这条连接
				 * 已经坏了"的直接信号，旧代码从不读 events 字段，只能等
				 * recv 返回 0 或 -1 才知道。 */
				int broken = (mask & (EPOLLERR | EPOLLHUP)) != 0;

				/* 读到缓冲区空为止。buffer 只是库里取数的中转站，容量与
				 * "这次能收多少字节"无关：65536 字节会被分成 64 段逐段交付
				 * （第 1、17 条）。不再需要零初始化——按长度输出不依赖 NUL。
				 * 先返回那 5 字节）；所以 broken 时也先 drain 交付，不能把
				 * 已经收到的字节随复位一起丢掉。 */
				char buffer[TCP_SERVER_BUFFER_SIZE];
				size_t got = 0;
				int rc = tcp_server_drain(clientfd, buffer, sizeof(buffer),
				                          print_chunk, NULL, &got);

				if (rc == TCP_SERVER_AGAIN && !broken) {
					/*
					 * 读完就会被自己关掉。 */
					continue;
				}

				/* TCP_SERVER_EOF（对端 FIN）、-1（真错误）或掩码里有
				 * AGAIN，只要掩码报告了错误或挂断也必须关闭，不能留下一个
				 * 收不到后续事件、又占着描述符的连接。
				 * 第 4、5 条：DEL 与 close 的失败都报告出来。 */
				if (tcp_server_close(clientfd, epfd) < 0) {
					perror("tcp_server_close");
				}

			}

		}

	}


#endif

	return 0;
}
