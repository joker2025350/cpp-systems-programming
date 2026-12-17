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


	int before = fd_count();
	errno = 0;
	int ret = http_create_socket(UNREACHABLE);
	int err = errno;
	int after = fd_count();

	check("不可达地址：http_create_socket 返回 -1", ret == -1);
	check("不可达地址：errno 是网络原因，不是 EBADF", network_errno(err));
	check("不可达地址：失败后描述符数不变",
	      before >= 0 && after == before);

	/*
	 * 而且要先在 select 里等满 5 秒。 */
	before = fd_count();
	char *resp = http_send_request(UNREACHABLE, "/");
	after = fd_count();

	check("不可达地址：http_send_request 返回 NULL", resp == NULL);
	check("不可达地址：http_send_request 之后描述符数不变",
	      before >= 0 && after == before);
	free(resp);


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
			/*
			 * 现在应当是 EMFILE（24），也就是 socket() 自己报的原因。 */
			check("描述符耗尽：errno 是 EMFILE，不是 EBADF", err2 == EMFILE);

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
