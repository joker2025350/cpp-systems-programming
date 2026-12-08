/*
 * test_fd.c —— 描述符与 errno 的用例（2026-12-08）
 *
 * 前两个文件（test_api / test_wire）钉的是返回值、字节、收尾行为；本文件钉的是
 * 两个没办法从返回值看出来、但确实被改坏了的东西：
 *
 *   一、失败的 -1 有没有被当描述符继续用。第 1 条。
 *   二、失败的路径有没有把描述符漏掉。第 10 条。
 *
 * 两条都只能用"进程自己持有多少个描述符"来观测：`/proc/self/fd` 的条目数。这不是
 * 可移植的做法（Linux 专有），但它比"读一遍源码，我记得关了"强——它每次构建都跑。
 *
 * 靶子的选取有讲究，两个靶子各钉一条路径，都不能换成 127.0.0.1:80：
 *
 *   - **不可达地址 255.255.255.255**：`connect` 立刻以 ENETUNREACH 失败（实测
 *     0 ms、errno 101），描述符是真实存在的、失败的，于是"失败后有没有关"能观测到。
 *     换成 127.0.0.1 就变成"依赖这台机器 80 端口上没有监听"——有监听就变成连接成功，
 *     用例会因为环境不同而结论不同。
 *   - **描述符耗尽**：把 RLIMIT_NOFILE 的软上限临时压到 64，再开满 /dev/null，
 *     于是 `socket()` 一定以 EMFILE 失败（POSIX 对 `socket` 的规定：失败返回 -1 并置
 *     errno）。这一项钉的是"`socket()` 的 -1 有没有被送进 `connect`"——送进去了的话
 *     真正的原因 EMFILE 会被 `connect` 的 EBADF 覆盖，返回值同样是 -1，只有 errno
 *     能分辨。用完必须把上限恢复，否则后续用例自己就会缺描述符。
 *
 * 不检查的：**成功路径的 close。** 它需要真正连上 80 端口，而端口硬编码在
 * `src/httpclient.c` 里（第 12 条），用例没有可替换的靶子。这一条用临时副本 + 回环
 * 假服务器实测（README 第 5 节），不挂进 make test：那需要改源码里的一个常量。
 *
 * 用法：./bin/test_fd
 * 输出：ok / FAIL 逐项，末行"检查项 N，失败 M"；退出码 0 表示全过。
 */

#include "httpclient.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/resource.h>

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

/*
 * 本进程持有的描述符数。`/proc/self/fd` 里每个条目就是一个打开的描述符，多出一个
 * 是因为 `opendir` 自己也占一个，减掉它。
 *
 * 返回 -1 表示数不出来——描述符已经耗尽时 `opendir` 会失败。调用方必须处理这个值，
 * 不能当成 0 用：那会让"泄漏"看起来像"从 0 涨到 1"。
 */
static int fd_count(void) {
	DIR *dir = opendir("/proc/self/fd");
	if (dir == NULL) return -1;

	int n = 0;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.') continue;
		n++;
	}
	(void)closedir(dir);

	return n - 1;
}

/* 不可达地址。目的地址在 240.0.0.0/4（保留段），本机路由表里没有到它的路由，
 * 于是 connect 立刻失败，不依赖任何端口上有没有监听。 */
#define UNREACHABLE "255.255.255.255"

/* 一次失败的 connect 之后，errno 应当还是"网络不通"这一类。不钉具体值：路由表
 * 不同则具体 errno 不同（ENETUNREACH / EHOSTUNREACH），有防火墙时可能是 EACCES。
 * 钉的是"它没有被换成 EBADF"——EBADF 说明 -1 被当成了描述符。 */
static int network_errno(int e) {
	return e == ENETUNREACH || e == EHOSTUNREACH || e == EACCES ||
	       e == ETIMEDOUT || e == ECONNREFUSED;
}

int main(void) {

	/* ---- 一、不可达地址：失败之后描述符要还回去（第 10 条的 connect 分支） ---- */

	int before = fd_count();
	errno = 0;
	int ret = http_create_socket(UNREACHABLE);
	int err = errno;
	int after = fd_count();

	check("不可达地址：http_create_socket 返回 -1", ret == -1);
	check("不可达地址：errno 是网络原因，不是 EBADF（第 1 条）", network_errno(err));
	check("不可达地址：失败后描述符数不变（第 10 条）",
	      before >= 0 && after == before);

	/* 组合层：`http_create_socket` 的 -1 有没有被看见（第 1 条）。
	 * 修复前这里返回的是**非 NULL 的空字符串**——失败被伪装成"对端什么都没回"，
	 * 而且要先在 select 里等满 5 秒。 */
	before = fd_count();
	char *resp = http_send_request(UNREACHABLE, "/");
	after = fd_count();

	check("不可达地址：http_send_request 返回 NULL（第 1 条）", resp == NULL);
	check("不可达地址：http_send_request 之后描述符数不变（第 10 条）",
	      before >= 0 && after == before);
	free(resp);

	/* ---- 二、描述符耗尽：socket() 的 -1 不许进 connect（第 1 条） ---- */

	struct rlimit orig;
	if (getrlimit(RLIMIT_NOFILE, &orig) != 0) {
		(void)printf("FAIL  取不到 RLIMIT_NOFILE：%s\n", strerror(errno));
		bad++;
		total++;
	} else {
		struct rlimit tight = orig;
		tight.rlim_cur = 64;

		if (setrlimit(RLIMIT_NOFILE, &tight) != 0) {
			(void)printf("FAIL  压不下 RLIMIT_NOFILE：%s\n", strerror(errno));
			bad++;
			total++;
		} else {
			int hole[128];
			int n = 0;
			while (n < 128) {
				int fd = open("/dev/null", O_RDONLY);
				if (fd < 0) break;
				hole[n++] = fd;
			}

			errno = 0;
			int r2 = http_create_socket("127.0.0.1");
			int err2 = errno;

			check("描述符耗尽：http_create_socket 返回 -1", r2 == -1);
			/* 修复前这里是 EBADF（9）：socket() 的 -1 进了 connect。
			 * 现在应当是 EMFILE（24），也就是 socket() 自己报的原因。 */
			check("描述符耗尽：errno 是 EMFILE，不是 EBADF（第 1 条）", err2 == EMFILE);

			while (n > 0) {
				(void)close(hole[--n]);
			}
			if (setrlimit(RLIMIT_NOFILE, &orig) != 0) {
				(void)printf("FAIL  恢复不了 RLIMIT_NOFILE：%s\n", strerror(errno));
				bad++;
				total++;
			}
		}
	}

	/* 恢复之后还能正常建 socket，说明上面那套操作没有把进程留在坏状态里。
	 * 这一项测的是夹具本身，不是被测代码——留着是因为"用完没恢复"会让后续
	 * 任何一项都以 EMFILE 莫名其妙地失败。 */
	int probe = open("/dev/null", O_RDONLY);
	check("夹具自检：恢复上限后仍能打开描述符", probe >= 0);
	if (probe >= 0) (void)close(probe);

	(void)printf("检查项 %d，失败 %d\n", total, bad);
	return bad == 0 ? 0 : 1;
}
