#include "httpclient.h"

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>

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

/* ------------------------------------------------------------------ 一、socket */

static void test_socket_flags(void) {

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
		(void)printf("FAIL  建立 socketpair：%s\n", strerror(errno));
		total++;
		bad++;
		return;
	}

	check("socketpair 初始不带 O_NONBLOCK", (fcntl(sv[0], F_GETFL) & O_NONBLOCK) == 0);

	/*
	 * 夹具自检：先给这个描述符置一个"会被覆盖掉的位"。设不上就说明这台机器上
	 * 这条靶子不成立，后面两项会以"O_ASYNC 不在"失败——那正是它们该做的。
	 */
	int ok_async = (fcntl(sv[0], F_SETFL, O_ASYNC) == 0);
	check("socket 上能置 O_ASYNC（夹具自检）", ok_async);

	int before = fcntl(sv[0], F_GETFL);
	check("置 O_ASYNC 之后标志字里确实有它（夹具自检）",
	      before >= 0 && (before & O_ASYNC) != 0);

	check("http_set_nonblock(socket) 返回 0", http_set_nonblock(sv[0]) == 0);

	int after = fcntl(sv[0], F_GETFL);
	check("socket 上 O_NONBLOCK 已置位", after >= 0 && (after & O_NONBLOCK) != 0);
	check("socket 上 O_ASYNC 没有被抹掉",
	      after >= 0 && (after & O_ASYNC) != 0);
	check("socket 上除 O_NONBLOCK 之外一位都没变",
	      before >= 0 && after == (before | O_NONBLOCK));

	check("重复调用返回 0 且标志字不变",
	      http_set_nonblock(sv[0]) == 0 && fcntl(sv[0], F_GETFL) == after);

	(void)close(sv[0]);
	(void)close(sv[1]);
}

/* ------------------------------------------------------------- 二、普通文件 */

static void test_file_flags(void) {

	/*
	 * 文件名带 pid，避免同一台机器上并发跑两份用例时撞车。用 open 而不是 mkstemp：
	 * 后者在 -std=c11 严格模式下要 _POSIX_C_SOURCE >= 200809L 才声明，而本模块
	 * <fcntl.h> 无条件提供。
	 */
	char path[64];
	(void)snprintf(path, sizeof path, "/tmp/httpclient-flags-%ld.tmp", (long)getpid());

	int fd = open(path, O_CREAT | O_RDWR | O_APPEND, 0600);
	if (fd < 0) {
		(void)printf("FAIL  建临时文件 %s：%s\n", path, strerror(errno));
		total++;
		bad++;
		return;
	}
	(void)unlink(path);

	int before = fcntl(fd, F_GETFL);
	check("普通文件以 O_APPEND 打开，标志字里确实有它（夹具自检）",
	      before >= 0 && (before & O_APPEND) != 0);

	check("http_set_nonblock(普通文件) 返回 0", http_set_nonblock(fd) == 0);

	int after = fcntl(fd, F_GETFL);
	check("普通文件上 O_NONBLOCK 已置位", after >= 0 && (after & O_NONBLOCK) != 0);
	check("普通文件上 O_APPEND 没有被抹掉",
	      after >= 0 && (after & O_APPEND) != 0);
	check("普通文件上除 O_NONBLOCK 之外一位都没变",
	      before >= 0 && after == (before | O_NONBLOCK));

	(void)close(fd);
}

/* --------------------------------------------------------------- 三、失败路径 */

static void test_bad_fd(void) {

	errno = 0;
	check("http_set_nonblock(-1) 返回 -1", http_set_nonblock(-1) == -1);
	check("失败时 errno 是 EBADF（F_GETFL 没有被兜住）", errno == EBADF);

	/*
	 * 当标志字写回去（`fcntl(fd, F_SETFL, -1 | O_NONBLOCK)` 会成功——一个
	 * 全是 1 的标志字也能写进去，于是"失败"被抹成"成功"）。
	 */
	int fd = open("/dev/null", O_RDONLY);
	if (fd < 0) {
		(void)printf("FAIL  打开 /dev/null：%s\n", strerror(errno));
		total++;
		bad++;
		return;
	}
	(void)close(fd);

	errno = 0;
	check("已关闭的描述符返回 -1", http_set_nonblock(fd) == -1);
	check("已关闭的描述符 errno 是 EBADF", errno == EBADF);
}

int main(void) {

	test_socket_flags();
	test_file_flags();
	test_bad_fd();

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
