/*
 * httpclient.c —— 手写 HTTP/1.1 请求、把应答原始字节取回（TCP 阻塞 socket + select）
 *
 * 实现来自 D:\7. http客户端请求\code\httprequest.c（2019 年的课程示例），
 * 2026-11-24 入库时是单文件程序，2026-12-05 拆出本文件与 include/httpclient.h，
 * 2026-12-06 又把"拼请求"与"收应答"各提成一个函数，2026-12-10 把"设非阻塞"
 * 提成一个函数（`http_set_nonblock`）并把 select 的等待状态改成每轮重建，
 * 2026-12-11 让 select 的 -1 单独判为失败（EINTR 与真出错分开），
 * 2026-12-12 把"写满一个缓冲区"提成一个函数（`http_send_all`，第 11 条）。
 * 17 条已知缺陷见 README 第 8 节，按日期逐条修的过程见第 7 节。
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
#include <time.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include <netdb.h>
#include <fcntl.h>
#include <errno.h>


#define HTTP_VERSION		"HTTP/1.1"
#define CONNETION_TYPE		"Connection: close\r\n"

#define BUFFER_SIZE		4096

/*
 * `select` 每一轮等待的上限，单位秒。2026-12-10 起它的含义是"相邻两次数据之间
 * 最长等多久"（第 7 条），不是"整次调用一共等多久"——所以这个值只出现在循环体里，
 * 每一轮重新赋给一份新的 timeval。整次调用的总时长因此没有上界：只要对端每 5 秒
 * 内还送一个字节，就一直收下去。这个语义由 tests/test_idle.c 的两个用例钉住。
 */
#define IDLE_TIMEOUT_SEC	5

/*
 * 一次请求的写入阶段总共允许多久，单位毫秒（2026-12-12，第 11 条）。
 *
 * 与 IDLE_TIMEOUT_SEC 是两种语义，不要合并：收应答那边管的是"相邻两次数据之间
 * 最长等多久"，整次调用没有上界（对端可能是一个很慢的流）；这边要写的字节数在
 * 调用开始时就是已知的，所以给的是整次调用的上限。5 秒与收应答那边的单轮上限
 * 取同一个量级，只是为了让两个数字不必分别记。
 */
#define SEND_TIMEOUT_MS		5000

/*
 * 请求的格式串，也就是"请求字节长什么样"的唯一出处（README 第 3 节按它逐字节写）。
 * 写成相邻字符串字面量而不是行尾反斜杠续行：续行时行尾多一个空格会被悄悄拼进请求，
 * 肉眼看不出来（这是 2026-11-24 入库时就改掉的）。
 */
#define REQUEST_FORMAT		"GET %s %s\r\n"		\
				"Host: %s\r\n"		\
				"%s\r\n"		\
				"\r\n"


/*
 * 域名 -> 点分十进制 IPv4 字符串。
 * gethostbyname 返回的 hostent 与 inet_ntoa 返回的字符串都在静态区里，
 * 下一次调用会覆盖（见 README 第 8 节第 14 条）。
 *
 * hostname 为 NULL 时直接返回 NULL（2026-12-07 加）。不设这一处，NULL 会原样交给
 * gethostbyname：POSIX 没有规定它对无效名字的表现，glibc 2.35 上实测是 SIGSEGV
 * （一个 3 行的 stub 直接调 `gethostbyname(NULL)`，退出码 139），崩在 libc 内部
 * 处理主机名的那一段，不在本模块的代码里。返回值本来就表示"解析失败"，
 * NULL 输入归到这一类。
 */
char *http_host_to_ip(const char *hostname) {

	if (hostname == NULL) return NULL;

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
 * 把描述符的文件状态标志设成"原来的标志 + O_NONBLOCK"，成功返回 0，失败返回 -1
 * 并保留 `errno`（2026-12-10，第 6 条关闭）。
 *
 * 为什么不能只写 F_SETFL：POSIX 对 `fcntl` 的 F_SETFL 规定是把文件状态标志**设为**
 * 第三个参数的值（"the file status flags ... shall be set to the value of the
 * third argument"），不是按位或。原来的 `fcntl(sockfd, F_SETFL, O_NONBLOCK)`
 * 因此是一次覆盖：在此之前生效的 O_ASYNC、O_DIRECT 等位会被清掉。描述符是刚建的
 * socket 时这些位通常本来就是 0，所以覆盖与按位或在旧代码里看不出区别——但"通常"
 * 不是契约，改成 F_GETFL | O_NONBLOCK 之后这一位从哪里来就不重要了。
 *
 * 为什么单独成为一个函数：这一条的差别（覆盖 vs 按位或）在"刚建的 socket"上没有
 * 观测面——两种写法得到的标志字完全一样。要断言它，靶子必须是一个"已经带着别的
 * 状态标志"的描述符，而那需要能把描述符交给本函数，不是 `http_create_socket`
 * 内部那个刚建好、只被本模块持有的 socket。用例见 tests/test_flags.c：一个以
 * O_APPEND 打开的普通文件，调用之后 O_APPEND 必须还在。
 *
 * 本函数对任何描述符都成立：socket 上 O_NONBLOCK 真正生效（非阻塞读写），普通文件
 * 上该标志被内核接受但读写行为不变（`read` 对普通文件不会返回 EAGAIN），所以它既能
 * 当库的组件，也能被用例拿别的描述符验证同一个语义。
 */
int http_set_nonblock(int fd) {

	int flags = fcntl(fd, F_GETFL);
	if (flags < 0) return -1;

	if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;

	return 0;
}

/*
 * 建一条到 ip:80 的 TCP 连接，成功后切成非阻塞并返回描述符。
 *
 * 失败一律返回 -1，`errno` 保留失败原因（2026-12-08）：
 *   - `socket()` 失败：POSIX 规定它返回 -1 并置 errno（EMFILE / ENFILE / EAFNOSUPPORT
 *     等），此时直接返回，不再往下走。原来没有这一行，-1 会进 `connect`，得到 EBADF，
 *     于是"描述符耗尽"被伪装成"描述符非法"，真正的原因被覆盖掉。
 *   - `connect()` 失败：描述符在这里关掉（原来不关，是第 10 条的一半）。
 *     关之前先存 errno、关之后写回：POSIX 允许 `close` 在失败时改写 errno，
 *     状态是"连接失败"这件事不能被 `close` 的副作用冲掉。
 *   - 设非阻塞失败（2026-12-10）：同样关描述符、同样保存并写回 errno。这一段以前
 *     是 `fcntl(sockfd, F_SETFL, O_NONBLOCK)` 一行，返回值被丢掉——设不成非阻塞时
 *     调用方拿到的是一个"连上了但仍然是阻塞的"描述符，随后的 `recv` 会一直等到
 *     对端发数据或断开。第 6 条的两个问题（覆盖标志字、不检查返回值）在这一行上。
 *
 * ip 为 NULL 时返回 -1（2026-12-07 加）。这一处是本条缺陷的解引用点：inet_addr 的
 * 形参按 POSIX 必须是"以 NUL 结尾的、标准点分十进制形式的字符串"，NULL 不是字符串，
 * 进到函数体里就成了空指针解引用（实测崩在 strtoul）。它同时是公开函数，不能不设防——
 * 只在 http_send_request 里拦，直接调用本函数的人仍然会崩。
 */
int http_create_socket(char *ip) {

	if (ip == NULL) return -1;

	int sockfd = socket(AF_INET, SOCK_STREAM, 0);
	if (sockfd < 0) return -1;

	struct sockaddr_in sin = {0};
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)80); //
	sin.sin_addr.s_addr = inet_addr(ip);

	if (0 != connect(sockfd, (struct sockaddr*)&sin, (socklen_t)sizeof(struct sockaddr_in))) {
		int saved = errno;
		close(sockfd);
		errno = saved;
		return -1;
	}

	if (http_set_nonblock(sockfd) != 0) {
		int saved = errno;
		close(sockfd);
		errno = saved;
		return -1;
	}

	return sockfd;

}

/*
 * 拼请求。两遍 snprintf：第一遍只问"要多少字节"，第二遍才写。
 *
 * 为什么不直接用 sprintf 再检查长度：sprintf 写越界的那一刻就已经是 C11 6.5.2.1p2
 * 的未定义行为，事后检查救不回来。snprintf 则按 C11 7.21.6.5p4 保证"最多写 cap-1
 * 个字符再加一个 NUL"，返回的是"若容量足够会写多少个字符"，于是"够不够"可以在
 * 写入之前判断。
 *
 * 先问长度再写，是为了让失败时 out 一个字节都不动：只写一遍的话，snprintf 会先把
 * 前缀写进去再返回"还需要更多"，失败路径上 out 就被半截请求污染了。
 */
int http_build_request(const char *hostname, const char *resource,
		       char *out, size_t cap) {

	if (hostname == NULL || resource == NULL || out == NULL) return -1;
	if (cap == 0) return -1;

	int need = snprintf(NULL, 0, REQUEST_FORMAT,
			    resource, HTTP_VERSION, hostname, CONNETION_TYPE);
	if (need < 0) return -1;
	if ((size_t)need >= cap) return -1;

	(void)snprintf(out, cap, REQUEST_FORMAT,
		       resource, HTTP_VERSION, hostname, CONNETION_TYPE);

	return need;
}

/*
 * 距离 deadline 还有多少毫秒。返回值 <= 0 表示预算已经用完。
 *
 * 用的是 C11 `<time.h>` 的 `timespec_get(&ts, TIME_UTC)`，不是 POSIX 的
 * `clock_gettime(CLOCK_MONOTONIC)`：后者要 `-D_POSIX_C_SOURCE`，而本库从 2026-11-24
 * 入库起就是"一个 feature test macro 都不要"（见 README 构建一节）。代价是 `TIME_UTC`
 * 读的是墙上时钟，NTP 跳一下会让差值失真；这里的预算只有几秒，且只用来给"对端一直
 * 不收"设一个上界，跳变影响的是一次失败要多等或少等一会儿，不是正确性。
 *
 * 夹到一小时是防 `int` 溢出：调用方把 `timeout_ms` 传成 INT_MAX 时，
 * `deadline.tv_sec` 会落在几十年后，两个 `long long` 相减再转 `int` 是
 * 实现定义的行为（C11 6.3.1.3p3），不如显式夹住。
 */
static int ms_left(const struct timespec *deadline) {

	struct timespec now;
	if (timespec_get(&now, TIME_UTC) != TIME_UTC) return 0;

	long long ms = ((long long)deadline->tv_sec - (long long)now.tv_sec) * 1000LL
		     + ((long long)deadline->tv_nsec - (long long)now.tv_nsec) / 1000000LL;

	if (ms > 3600000LL) ms = 3600000LL;	/* 一小时 */
	if (ms < 0LL) ms = -1;

	return (int)ms;
}

/*
 * 把 len 个字节全部写进 fd，短写就接着写，直到写完或预算耗尽（2026-12-12，
 * 第 11 条关闭）。
 *
 * 为什么必须循环：POSIX 对 `send` 的规定是"成功时返回实际写出的字节数"，它允许
 * **短写**——返回值小于请求长度，剩余字节没有进内核。只调一次而丢掉返回值，等于
 * 把请求的后半截扔了；服务器收到的是半个请求行（或头部缺了一截），按 RFC 9112 §2.2
 * 的报文语法解析失败，回 400 或者干脆等后续字节。回环上 4 KiB 以内几乎不会发生，
 * 因为一次 `send` 的拷贝量远小于默认的发送缓冲；但"几乎不会"不是契约。
 *
 * 为什么短写之后要等：`http_create_socket` 交出来的描述符是 `O_NONBLOCK` 的
 * （2026-12-10 起由 `http_set_nonblock` 设置），缓冲满了 `send` 不再阻塞，而是返回
 * -1 并置 `EAGAIN`。所以要拿 `select` 等它可写——等的是"内核腾出了空间"，
 * 不是"对端收到了"，这两件事之间隔着一段网络。
 *
 * timeout_ms 的语义：**整次调用的上限**（不是每一轮的上限，与收应答那边的
 * 空闲超时不同——那边总时长没有上界，因为对端可能是一个很慢的流；这边要写的
 * 字节数一开始就知道，总时长可以也应该有上界）。`<= 0` 表示不设上限，只在
 * `select` 里无限期等可写，等价于"阻塞式发送"。
 *
 * 失败时返回 -1，`errno` 保留原因：
 *   - `send` 的非 EAGAIN 错误（ECONNRESET、EPIPE 由调用处决定、EBADF 等）原样保留；
 *   - `select` 真出错（EBADF / EINVAL / ENOMEM）原样保留；
 *   - 预算耗尽时置 `ETIMEDOUT`。这一条不是哪个系统调用给的码——`send` 本身没有
 *     超时概念（除非设 `SO_SNDTIMEO`，而那样 Linux 报的是 `EAGAIN`），"我等够了"
 *     必须由本函数自己表达。选 `ETIMEDOUT` 而不是 `EAGAIN`：`EAGAIN` 在这个函数
 *     的出口上不可能表示"暂时没空间，你再调一次"——那时函数还没返回——所以把
 *     "预算用完"报成 `ETIMEDOUT` 与"暂时满"区分得开。
 *   - `send` 返回 0 而 len > 0：不在 POSIX 给 `send` 列出的成功情形里（成功就是
 *     返回写入的字节数），按失败处理，但不编一个 `errno` 出来，保持原值。
 *
 * 不处理 `SIGPIPE`：对端已经关闭时 `send` 会先发 `SIGPIPE`，默认动作是终止进程，
 * 根本走不到返回 -1（第 17 条，2026-12-12 新记，未修）。
 */
int http_send_all(int fd, const void *buf, size_t len, int timeout_ms) {

	if (buf == NULL && len > 0) return -1;
	if (len == 0) return 0;

	struct timespec deadline;
	int bounded = 0;

	if (timeout_ms > 0) {
		if (timespec_get(&deadline, TIME_UTC) != TIME_UTC) return -1;

		deadline.tv_sec += (time_t)(timeout_ms / 1000);
		deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec += 1;
			deadline.tv_nsec -= 1000000000L;
		}
		bounded = 1;
	}

	const char *p = buf;
	size_t sent = 0;

	while (sent < len) {

		ssize_t n = send(fd, p + sent, len - sent, 0);

		if (n > 0) {
			sent += (size_t)n;
			continue;
		}

		/* EINTR：被信号处理函数打断，没有字节写出，重来一次即可。
		 * 与收应答那边同一个判断，依据也一样（POSIX 允许阻塞接口在这种情况下
		 * 返回 -1 并置 EINTR）。 */
		if (n < 0 && errno == EINTR) continue;

		if (n == 0) return -1;	/* 见文件头：不编 errno */

		if (!(errno == EAGAIN || errno == EWOULDBLOCK)) return -1;

		int wait_ms = -1;
		if (bounded) {
			wait_ms = ms_left(&deadline);
			if (wait_ms <= 0) {
				errno = ETIMEDOUT;
				return -1;
			}
		}

		fd_set wset;
		FD_ZERO(&wset);
		FD_SET(fd, &wset);

		struct timeval tv;
		struct timeval *ptv = NULL;
		if (wait_ms > 0) {
			tv.tv_sec = (time_t)(wait_ms / 1000);
			tv.tv_usec = (suseconds_t)((wait_ms % 1000) * 1000);
			ptv = &tv;
		}

		/*
		 * `select` 的三个返回值在这里也要分开：> 0 是可写，0 是等满了
		 * （此时预算已耗尽，因为 tv 就是按剩余量设的），-1 要么是 EINTR
		 * 重来、要么是真出错。这套判断与收应答那边同形，但那边每轮重建
		 * timeval 拿满 5 秒，这边按剩余预算递减。
		 */
		int rc = select(fd + 1, NULL, &wset, NULL, ptv);

		if (rc < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (rc == 0) {
			errno = ETIMEDOUT;
			return -1;
		}
	}

	return 0;
}

/*
 * 收应答：select 等可读 -> recv 一次最多 4096 字节 -> 追加到堆上的字符串，
 * 直到 recv 返回 0 或 select 等满 IDLE_TIMEOUT_SEC 秒。函数体是 2026-12-05 那个
 * while 循环的原样搬移，语义改动有三处：recv 返回 -1 的处理（第 4 条）、
 * 2026-12-10 把 select 的等待状态改成每轮重建（第 7、8 条，见循环头）、
 * 2026-12-11 让 select 返回 -1 单独判为失败（第 16 条，见循环里那三路分支）。
 *
 * 照旧没有动的地方：追加仍是 strlen + strncat，也就是每轮从头扫一遍（性能一节
 * 说它是 O(n²)）；`select` 只等这一个描述符，没有用 `poll` 或 `epoll`。
 *
 * 初始分配与初始化在 2026-12-09 一并对齐（第 5 条关闭）：malloc(1) + result[0] = '\0'。
 * 原来那句是 malloc(sizeof(int)) + memset(result, 0, sizeof(int))——为"存一个空字符串"
 * 申请了 4 字节，写得也是 4 字节。x86-64 上 sizeof(int) == 4 ≥ 1，于是"够用"是巧合，
 * 不是不变量；两处都是按 int 的大小算的，谁改了其中一处，另一处就变成越界。
 */
int http_collect_response(int fd, char **out_buf, size_t *out_len) {

	if (out_buf == NULL || out_len == NULL) return -1;

	*out_buf = NULL;
	*out_len = 0;

	char buffer[BUFFER_SIZE] = {0};

	/*
	 * 第 5 条（2026-12-09 关闭）：容量按用途算，就是"一个空字符串"的 1 字节
	 * （含结尾 NUL），不是 sizeof(int)。初始化也只写这 1 字节——写满 sizeof(int)
	 * 与 malloc(1) 配在一起就是越界写（C11 6.5.2.1p2 的未定义行为）。
	 * 空字符串这个用途没有变，变的是它现在与容量是同一个数。
	 */
	char *result = malloc(1);
	if (result == NULL) return -1;
	result[0] = '\0';

	while (1) {

		/*
		 * 第 7、8 条（2026-12-10 关闭）：`fd_set` 与 `timeval` 每轮都重建。
		 *
		 * 第 8 条（fd_set）：POSIX 对 `select` 的规定是"返回时 fd_set 的内容未
		 * 指定"（"the descriptor sets shall be modified"），Linux 只保留仍然就绪
		 * 的位、BSD 会清空。原来只在进循环之前 `FD_ZERO` / `FD_SET` 一次，于是
		 * 正确性取决于"这个描述符每一轮都还在就绪集合里"——在本模块里它确实一直
		 * 就绪（对端关了就是 recv 返回 0，先 break 了），所以旧写法在 Linux 上是
		 * 侥幸正确。把重建放进循环之后，"上一轮改了集合"不再是前提。
		 *
		 * 第 7 条（timeval）：Linux 的 `select` 会把 timeval 改写成"剩余时间"
		 * （POSIX 说返回后内容未指定），`select(2)` 的 BUGS 一节专门列了这条并
		 * 要求可移植代码每轮重新赋值。复用同一份 timeval 时，第二轮拿到的是
		 * "5 秒减去上一轮实际等过的时间"，几轮之后归零，`select` 退化成纯轮询。
		 * 下面每轮重新赋值，于是 IDLE_TIMEOUT_SEC 的含义变成"相邻两次数据之间
		 * 最长等多久"，而不是"整次调用一共等多久"。这条语义在 tests/test_idle.c
		 * 里用"对端每 1.8 秒送 5 字节、一共四块"钉住：旧写法在总量的第 5 秒就会
		 * 放弃，丢掉第四块。
		 */
		fd_set fdread;
		FD_ZERO(&fdread);
		FD_SET(fd, &fdread);

		struct timeval tv;
		tv.tv_sec = IDLE_TIMEOUT_SEC;
		tv.tv_usec = 0;

		int selection = select(fd+1, &fdread, NULL, NULL, &tv);

		/*
		 * 第 16 条（2026-12-11 关闭）：-1 有自己的一条出口。
		 *
		 * POSIX 给 select 的三个返回值各定了含义：大于 0 是就绪的描述符个数，
		 * 0 是等到超时，-1 是出错并置 errno。原来那句
		 * `if (!selection || !FD_ISSET(fd, &fdread)) break;` 实际上只拦住了 0
		 * （`!(-1)` 是 0，-1 在 C 里是真值），出错时会直接掉进下面的 recv——
		 * 也就是把"出错"当成"可读"。于是描述符非阻塞时 recv 拿到 EAGAIN，
		 * `len < 0` 那条路把已收的前缀 free 掉并报失败；描述符阻塞时 recv
		 * 卡在那里等数据，空闲超时被整个绕过。12-06 记这条时把机制写成了
		 * "出错也 break"，README 第 8 节第 16 条已更正。
		 *
		 * -1 内部还要再分两种，依据是 POSIX 列的 select 出错条件：
		 *   - EINTR：被信号处理函数打断。POSIX 允许阻塞接口在这种情况下返回
		 *     -1 并置 EINTR，含义是"没有任何数据状态变化"，所以重来一轮。
		 *     重来不需要额外清理——fd_set 与 timeval 在循环头重建，result
		 *     里已收的前缀也仍然有效。
		 *   - 其余（EBADF / EINVAL / ENOMEM）：真出错。释放已收的前缀、返回
		 *     -1，出参保持入口处置的 NULL / 0。errno 先存、free 之后写回：
		 *     free 不保证不动 errno，而"select 为什么失败"是调用方唯一的线索。
		 *
		 * EINTR 不消耗空闲预算：信号不是数据，把它算进"相邻两次数据之间的
		 * 间隔"会让一个定时器把超时无限往后推。代价是信号不断时整次调用的
		 * 时长没有上界——这与"空闲超时"这个语义一致（见 httpclient.h）。
		 */
		if (selection < 0) {
			if (errno == EINTR) continue;

			int saved = errno;
			free(result);
			errno = saved;
			return -1;
		}

		if (selection == 0) break;	/* 空闲超时：按"收完了"返回 */

		if (!FD_ISSET(fd, &fdread)) break;	/* 集合里没有它，本轮无数据 */

		memset(buffer, 0, (size_t)BUFFER_SIZE);
		int len = (int)recv(fd, buffer, (size_t)BUFFER_SIZE, 0);
		if (len == 0) { // disconnect
			break;
		}

		/*
		 * 第 4 条：原来这里没有这一行，len == -1 会被当成"追加 -1 字节"，
		 * (size_t)len 变成 SIZE_MAX，长度回绕成 0，realloc(p, 0) 释放并
		 * 返回 NULL，紧接着 strncat 写 NULL。给出返回值语义之后，recv
		 * 的 -1 只能是失败——这就是修法本身，不是顺手改的。
		 */
		if (len < 0) {
			free(result);
			return -1;
		}

		char *grown = realloc(result, strlen(result) + (size_t)len + 1);
		if (grown == NULL) {
			free(result);
			return -1;
		}
		result = grown;

		strncat(result, buffer, (size_t)len);

	}

	*out_buf = result;
	*out_len = strlen(result);

	return 0;
}

/*
 * 发一个 GET 请求，把应答原样收进堆上的字符串返回。
 * 调用方负责 free。描述符在返回之前关掉（2026-12-08，第 10 条）。
 *
 * 三条失败路径各关一次，成功路径也关一次——一共四处，写成"拿不到就返回、
 * 其余都落到末尾"会漏掉中间那两条，所以干脆每一条出口自己关。2026-12-12 起
 * 又多了一条同类出口（发送阶段失败，第 11 条），形制与拼请求那条相同。
 */
char * http_send_request(const char *hostname, const char *resource) {

	char *ip = http_host_to_ip(hostname); //

	/*
	 * 第 1 条（2026-12-08 关闭）：这里看 http_create_socket 的返回值。
	 *
	 * 原来这处判的是 `ip == NULL`（12-07 加的），理由是"create_socket 的 -1 在本函数
	 * 里没人看"。第 1 条修完之后那条理由不成立：socket() / connect() 的失败现在都以
	 * -1 落到这里，判一次就够，不必在两层各判一次同一个条件。`ip` 为 NULL 时仍然走
	 * 这条路——`http_create_socket` 自己的 NULL 守卫会立刻返回 -1，不发任何系统调用。
	 *
	 * 不判会怎样（12-07 的变异检验里实测过）：-1 被当描述符送进 send 与
	 * `http_collect_response`，后者 `FD_SET(-1, ...)` 里 `1UL << (-1 % 64)` 是负移位
	 * （C11 6.5.7p3：移位量为负是未定义行为），最后返回一块内容为空的字符串——
	 * 调用方看到"成功但应答为空"，比崩更难查。
	 */
	int sockfd = http_create_socket(ip);
	if (sockfd < 0) {
		return NULL;
	}

	char buffer[BUFFER_SIZE] = {0};
	int n = http_build_request(hostname, resource, buffer, sizeof buffer);
	if (n < 0) {
		close(sockfd);
		return NULL;
	}

	/*
	 * 第 11 条（2026-12-12 关闭）：原来这一行是 `send(sockfd, buffer, (size_t)n, 0);`
	 * ——返回值丢掉，短写的部分永久丢失。现在整段请求交给 `http_send_all`，
	 * 它循环到写完或预算耗尽；失败时这里与拼请求失败那条出口同形：存 errno、
	 * 关描述符、写回、返回 NULL。
	 *
	 * 失败为什么要返回 NULL 而不是"接着收应答"：半个请求发出去之后，对端要么
	 * 等剩下的字节（直到它自己的超时），要么按 RFC 9112 §2.2 的报文语法回 400。
	 * 两种都不是调用方要的结果，而"发送失败"这个原因比"收到了 400"更接近事实。
	 */
	if (http_send_all(sockfd, buffer, (size_t)n, SEND_TIMEOUT_MS) != 0) {
		int saved = errno;
		close(sockfd);
		errno = saved;
		return NULL;
	}

	char *result = NULL;
	size_t len = 0;

	int rc = http_collect_response(sockfd, &result, &len);

	/*
	 * 先关再判：成功与失败两条路都要关，而失败时 `result` 已被
	 * `http_collect_response` 置 NULL（它的失败契约），没有别的东西要收尾。
	 */
	close(sockfd);

	if (rc != 0) {
		return NULL;
	}

	/* 驱动按 %s 打印，长度这里用不上；它留给"按字节输出"的下一个调用方。 */
	(void)len;

	return result;
}

