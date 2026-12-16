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
 * 2026-12-15 改的是三个错误路径（第 3、4、5 条）：
 *   - 监听 fd 的 epoll_ctl(ADD) 失败时打印原因并以退出码 4 退出；
 *   - tcp_server_accept 返回 -1 时看 errno：EMFILE / ENFILE 退避 50 毫秒
 *     再试（监听 fd 仍就绪，不睡会 100% 占满 CPU），其它原因直接下一轮；
 *   - tcp_server_close 失败（DEL 或 close）时打印原因。
 *
 * 2026-12-16 改的是两个"把错误状态当正常状态"的地方（第 8、9 条）：
 *   - epoll_wait 返回 -1 时按 errno 分支：EINTR 重试（被信号打断不是错误），
 *     其余（EBADF / EINVAL / EFAULT）打印原因并以退出码 5 退出——旧写法
 *     无条件 continue，这类错误立刻再次返回 -1，循环变成纯空转忙等；
 *   - 读 events[i].events：EPOLLERR / EPOLLHUP 不受注册掩码影响（epoll(7)
 *     明文规定总会被报告），出现时强制关闭这条连接，不再只靠 recv 返回
 *     0/-1 这条间接路径。RST 实测掩码是 EPOLLIN | EPOLLERR | EPOLLHUP，
 *     且复位前到达的字节仍可读，所以先 drain 交付剩余字节再关闭。
 *
 * 仍在的缺陷：
 *   - printf 还在读路径上（第 18 条），每段一次。
 *
 * 不参与构建的 pthread 分支（第 19~21 条）保持入库时的样子，包括其中那行
 * printf("%s")——它不参与构建，改它没有观测面，反而会让那段"原文痕迹"失真。
 */

#include "tcpserver.h"

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>		/* EMFILE / ENFILE */
#include <time.h>		/* struct timespec / nanosleep（EMFILE 退避） */

#include <sys/epoll.h>		/* epoll_wait / EPOLLIN / struct epoll_event */

/* 本文件要 nanosleep，所以 main.o 单独带 -D_POSIX_C_SOURCE=200809L
 * （见 Makefile）：-std=c11 打开 __STRICT_ANSI__，严格模式下 glibc 不给
 * POSIX 声明。库本身仍然零宏。 */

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
	 * 用 ET 会丢掉同一批里第 2 个及以后的连接。
	 * 第 4 条：注册失败时监听 fd 没进集合，进程活着却永远收不到连接——
	 * 必须报错退出。错误码 4 是第 11 条"统一出口"落地前的临时值。 */
	if (tcp_server_epoll_add(epfd, sockfd, EPOLLIN) < 0) {
		perror("epoll_ctl(ADD listen)");
		return 4;
	}

	while (1) {

		int nready = epoll_wait(epfd, events, TCP_SERVER_EPOLL_EVENTS, 5); // -1, 0, 5
		/* 第 8 条：-1 有两种性质完全不同的原因。EINTR 是信号打断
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
				 * 第 3 条：-1 的 errno 说明原因。EMFILE / ENFILE 是描述符耗尽
				 * （RLIMIT_NOFILE 或系统级限制），监听 fd 仍处于可读状态，立刻
				 * 重试会 100% 占满 CPU：退避 50 毫秒再试。ECONNABORTED / EINTR
				 * 是暂时性失败，下一个事件再说；EBADF 之类的编程错误留给第 11 条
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
				/* 第 9 条：EPOLLERR / EPOLLHUP 总会被报告（epoll(7) 的
				 * EPOLLERR 一节：不受 events 掩码影响）。它们是"这条连接
				 * 已经坏了"的直接信号，旧代码从不读 events 字段，只能等
				 * recv 返回 0 或 -1 才知道。 */
				int broken = (mask & (EPOLLERR | EPOLLHUP)) != 0;

				/* 读到缓冲区空为止。buffer 只是库里取数的中转站，容量与
				 * "这次能收多少字节"无关：65536 字节会被分成 64 段逐段交付
				 * （第 1、17 条）。不再需要零初始化——按长度输出不依赖 NUL。
				 * 对端复位时内核先投递 RST 之前到达的字节、再以 ECONNRESET
				 * 报错（实测 RST 掩码是 EPOLLIN | EPOLLERR | EPOLLHUP，recv
				 * 先返回那 5 字节）；所以 broken 时也先 drain 交付，不能把
				 * 已经收到的字节随复位一起丢掉。 */
				char buffer[TCP_SERVER_BUFFER_SIZE];
				size_t got = 0;
				int rc = tcp_server_drain(clientfd, buffer, sizeof(buffer),
				                          print_chunk, NULL, &got);

				if (rc == TCP_SERVER_AGAIN && !broken) {
					/* 读空了，连接还能用：等下一次状态变化（第 6 条）。
					 * 入库态把这条路径也送进 close，一个非阻塞连接第一次
					 * 读完就会被自己关掉。 */
					continue;
				}

				/* TCP_SERVER_EOF（对端 FIN）、-1（真错误）或掩码里有
				 * EPOLLERR / EPOLLHUP：关连接（第 9 条）。即便 drain 返回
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
