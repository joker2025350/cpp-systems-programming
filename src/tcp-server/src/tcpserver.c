#include "tcpserver.h"

#include <string.h>			/* memset */
#include <errno.h>			/* EINTR / EAGAIN / EWOULDBLOCK / EINVAL */
#include <fcntl.h>			/* fcntl / F_GETFL / F_SETFL / O_NONBLOCK */

#include <sys/socket.h>		/* socket / bind / listen / accept / recv */
#include <unistd.h>			/* close */
#include <netinet/in.h>		/* struct sockaddr_in / INADDR_ANY */
#include <arpa/inet.h>		/* htons */
#include <sys/epoll.h>		/* epoll_create / epoll_ctl / EPOLLIN / EPOLLET */

/*
 * 用到的 socket / bind / listen / accept / recv / close / htons / epoll_*
 * 在 glibc 2.35 的头文件里都是无条件声明，不受 __USE_MISC 控制。
 * <fcntl.h> 里无条件声明，不引入新的宏需求——Makefile 仍然零宏。 */

int tcp_server_socket(void) {

	return socket(AF_INET, SOCK_STREAM, 0);
}

int tcp_server_bind_any(int fd, int port) {

	struct sockaddr_in addr;

	memset(&addr, 0, sizeof(struct sockaddr_in));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);	/* 截断，*/
	addr.sin_addr.s_addr = INADDR_ANY;

	return bind(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(struct sockaddr_in));
}

int tcp_server_listen(int fd, int backlog) {

	return listen(fd, backlog);
}

int tcp_server_epoll_create(void) {

	return epoll_create(1);
}

int tcp_server_epoll_add(int epfd, int fd, uint32_t events) {

	struct epoll_event ev;

	ev.events = events;
	ev.data.fd = fd;

	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

int tcp_server_accept(int listen_fd, int epfd) {

	struct sockaddr_in client_addr;
	socklen_t client_len;
	int clientfd;

	memset(&client_addr, 0, sizeof(struct sockaddr_in));
	client_len = (socklen_t)sizeof(client_addr);

	/*
	 * EMFILE / ENFILE 是描述符耗尽，ECONNABORTED 是握手中被对端复位，
	 * EINTR 是信号打断，EBADF / EINVAL 是调用方的错）。不能拿这个 -1 去
	 * 走下面两步——那会把 errno 覆盖成 EBADF，调用方再也分不出 EMFILE。 */
	clientfd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
	if (clientfd < 0) return -1;

	/*
	 * 在阻塞 fd 上做不到，最后那次读会永久挂住（epoll(7) 的
	 * 若第一次事件立刻到达，读的那一侧必须已经是非阻塞的。
	 * 就漏一个描述符，而 EMFILE 恰恰就是描述符不够用的时候。 */
	if (tcp_server_set_nonblock(clientfd) < 0) {
		int saved = errno;

		(void)close(clientfd);
		errno = saved;
		return -1;
	}

	/*
	 * 时 fd 没有进集合，从此收不到事件，"活着但不被服务"。同样关掉 fd、
	 * 保留 epoll_ctl 的 errno 后返回 -1。events 掩码是 EPOLLIN | EPOLLET，
	  */
	if (tcp_server_epoll_add(epfd, clientfd, EPOLLIN | EPOLLET) < 0) {
		int saved = errno;

		(void)close(clientfd);
		errno = saved;
		return -1;
	}

	return clientfd;
}

int tcp_server_read(int fd, char *buf, size_t cap) {

	/* cap 由调用方给，本函数不截断也不补 NUL。返回值的域是
	 * [-1, cap]，落在 int 里，这个转换不改变结果（第 3 阶段改 API 时再看）。 */
	return (int)recv(fd, buf, cap, 0);
}

int tcp_server_drain(int fd, char *buf, size_t cap,
                     tcp_server_sink sink, void *ctx, size_t *total) {

	size_t got = 0;
	int rc;

	/* cap 是内部取数的缓冲区容量，不是"这次最多读多少字节"。给 0 会让
	 * recv 立刻返回 0 并被当成 FIN，所以这里必须挡住。 */
	if (cap == 0 || buf == NULL) {
		errno = EINVAL;
		if (total != NULL) *total = 0;
		return -1;
	}

	for (;;) {

		ssize_t n = recv(fd, buf, cap, 0);

		if (n > 0) {
			got += (size_t)n;
			/* 交付完这一段才去取下一段：buf 会在下一次 recv 时被覆盖，
			 * 所以 sink 拿到的是"这一段"，不是一个可以留存的缓冲区。 */
			if (sink != NULL) sink(ctx, buf, (size_t)n);
			continue;
		}

		if (n == 0) {			/* 对端 FIN（POSIX recv() 的返回值语义） */
			rc = TCP_SERVER_EOF;
			break;
		}

		/* n < 0。EINTR 不是状态而是被打断（signal(7)），重试即可；
		 * EAGAIN 表示"此刻没有更多数据"，对非阻塞 fd 是正常结束。 */
		if (errno == EINTR) continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			rc = TCP_SERVER_AGAIN;
			break;
		}
		rc = -1;
		break;
	}

	if (total != NULL) *total = got;
	return rc;
}

int tcp_server_set_nonblock(int fd) {

	int flags;

	flags = fcntl(fd, F_GETFL);
	if (flags < 0) return -1;

	/* 按位或，不是覆盖：F_SETFL(fd, O_NONBLOCK) 会把标志字里已有的
	  */
	if ((flags & O_NONBLOCK) != 0) return 0;
	if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
	return 0;
}

int tcp_server_close(int fd, int epfd) {

	struct epoll_event ev;
	int rc;

	ev.events = EPOLLIN;
	ev.data.fd = fd;
	rc = epoll_ctl(epfd, EPOLL_CTL_DEL, fd, &ev);

	/*
	 * epoll 集合里移除，所以旧顺序（先 close 再 DEL）的 DEL 必然以 EBADF
	 * 失败；更实际的是 POSIX close() 之后这个号立即可被复用，若下一个
	 * accept 正好拿到同一个号，那次 DEL 删掉的是新连接的注册。
	 *
	 * 注册过；或 EBADF：fd 或 epfd 无效）时 fd 仍然要 close，不能因为集合
	 * 操作失败就漏掉描述符。两步都失败时报 DEL 的原因（第一处失效点）。
	 * 返回值：0 = 已从集合移除且已关闭；-1 = 至少一步失败，errno 是失败的
	 * 那一步的 errno；无论返回值如何，只要 close 本身没失败，fd 就已关闭。 */
	{
		int del_err = errno;
		int close_rc = close(fd);

		if (rc < 0) {
			errno = del_err;
			return -1;
		}
		if (close_rc < 0) return -1;
		return 0;
	}
}
