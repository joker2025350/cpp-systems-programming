/*
 * test_flags.c —— `http_set_nonblock` 的标志字语义（2026-12-10，第 6 条的靶子）
 *
 * 第 6 条的错法是 `fcntl(fd, F_SETFL, O_NONBLOCK)`：POSIX 规定 F_SETFL 把文件状态
 * 标志**设为**第三个参数的值，不是按位或，于是此前生效的其它状态位会被清掉。
 *
 * 这一条为什么需要一个专门的用例文件：在 `http_create_socket` 内部那个刚建好的
 * socket 上，覆盖与按位或得到的结果一模一样（初始标志字里除了访问模式没有别的
 * 状态位），观测面为零。所以 `http_set_nonblock` 是一个公开函数，本文件把两种
 * "事先已经带着别的状态位"的描述符交给它：
 *
 *   一、socketpair 上先置 O_ASYNC。这条走的是内核里 socket 自己的 `F_SETFL` 路径
 *       （`sock_fcntl`），旧写法会把 O_ASYNC 抹掉。O_ASYNC 不需要 F_SETOWN——
 *       没有 owner 时内核不投递任何信号，所以它在这里是纯粹的"一个会被清掉的位"。
 *   二、以 O_APPEND 打开的普通文件。这条走的是通用的 `setfl()` 路径，
 *       `filp->f_flags` 里 O_APPEND 会被旧写法覆盖掉。两条路径分开验，
 *       因为"覆盖整个标志字"这件事在两个子系统里是两段独立实现。
 *
 * 第三次断言（"除 O_NONBLOCK 之外一位都没变"）用 `before | O_NONBLOCK == after`
 * 表达，它同时管住"多设了一个位"与"少了一个位"两个方向。
 *
 * 不检查的：`http_create_socket` 里那处调用。它要连上 80 端口才走得到（端口硬编码，
 * README 第 12 条），`make test` 里没有可替换的靶子；这处调用在源码里只有一行，
 * 由第 5 节的一次回环复验覆盖，不假装在这里测过。
 *
 * 用法：./bin/test_flags
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 */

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
	check("socket 上 O_ASYNC 没有被抹掉（第 6 条的靶子）",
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
	 * 所有目标一律不给 feature test macro（README 第 4 节）。open 的 O_* 常量由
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
	check("普通文件上 O_APPEND 没有被抹掉（第 6 条的第二个靶子）",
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
	 * 关掉的描述符：F_GETFL 失败，函数必须在 F_SETFL 之前就返回，而不是把 -1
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
