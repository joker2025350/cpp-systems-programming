/*
 * dnsclient.c —— 手写 DNS 查询报文并解析应答（UDP，系统调用层）
 *
 * 来源：D:\6. DNS协议与请求\code\dns.c（2019 年的课程示例）。
 * 2026-11-23 作为"入库态"进仓库，2026-11-27 拆成本文件 + include/dnsclient.h +
 * 薄驱动 src/main.c。
 *
 * 2026-11-28 起进入"逐条修缺陷"：先是解析侧（长度形参 + 边界核对 +
 * 压缩指针必须回退，README 第 8 节第 4、5 条）；2026-11-29 修了 TTL 的
 * 4 字节读取与 `type` 的字节序转换（第 1、2 条），同时把打印从库里搬走、
 * 把结果的释放规则收进 dns_items_free（第 6、13 条）；2026-11-30 给连接管理
 * 加了接收超时（第 7 条），并把目标地址、端口、超时提成 `dns_client_query`
 * 的形参（第 10 条的一半）；2026-12-02 先比对事务 ID 与问题段的 QNAME，
 * 不匹配的数据报丢掉继续等（第 16 条），等待上限因此从"每次 recvfrom"变成
 * "整次查询共用一份预算"；2026-12-03 事务 ID 换掉 srandom(time)+random()，
 * 改由 getrandom(2) 取（第 3 条）；2026-12-04 最高位为 1 的 TTL 按
 * RFC 2181 §8 当作 0（第 15 条）。报文构造（第 9、11 条）仍未改动。
 *
 * 入库时为了零警告做过五处编译层改动（语义不变），逐条写在 README 的
 * "实现记录"里；这里不再重复。
 *
 * 内部与对外的分界：is_pointer / dns_name_read / read_u16 仍在文件内 static，
 * 它们没有独立意义（一个判压缩指针的高 2 位，一个带边界地读域名，一个带边界地
 * 读 16 位字段）；其余五个函数在 include/dnsclient.h 里有声明。
 */

#include "dnsclient.h"

/* 没有 <stdio.h>：2026-11-29 起库里不再有任何 printf（第 13 条），
 * 不引用 stdio 让"库不碰 stdout"这件事在编译期就成立。 */
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>		/* open / O_RDONLY：/dev/urandom 那条兜底路径 */

#include <sys/random.h>		/* getrandom：<sys/types.h> 里的 ssize_t 由它带上 */
#include <sys/socket.h>
#include <sys/time.h>		/* struct timeval：SO_RCVTIMEO 的取值类型 */
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#define DNS_SERVER_PORT		53
#define DNS_SERVER_IP		"114.114.114.114"

/* 默认接收超时（毫秒）。取值只影响 dns_client_commit 这一个便捷入口；
 * dns_client_query 要多少由调用方给。2 秒的依据：同一台服务器上正常应答的
 * 往返时间在毫秒级（README"性能"一节），而 RFC 1035 §4.2.1 建议的 UDP 重传
 * 间隔是秒级——等满两秒还没收到，就不该再等。 */
#define DNS_TIMEOUT_MS		2000

#define DNS_HOST			0x01
#define DNS_CNAME			0x05

/* 取 2 字节不可预测的值填进 *out（README 第 8 节第 3 条，2026-12-03 关闭）。
 *
 * 2026-12-03 之前这里是 `srandom((unsigned int)time(NULL)); id = random();`：
 * 每次调用都拿当前秒数重新播种，同一秒内的两次调用因此得到同一个序列，
 * 报文的事务 ID 完全相同。RFC 5452 §9.2 把"事务 ID 与源端口不可预测"列为
 * 缓存投毒的第一道防线，可预测的 ID 把需要猜的位数从 16 位降到"猜时间"。
 *
 * 取值来源分两级：
 *   1. getrandom(2)：Linux 3.17 起提供，glibc 2.25 起在 <sys/random.h> 里声明
 *      （该头文件在 glibc 2.35 上无条件声明它，不需要 _GNU_SOURCE）。flags 传 0
 *      表示"熵池尚未初始化就阻塞"——正在初始化的系统上宁可等，也不要拿一个
 *      可预测的 ID 把查询发出去。返回值是**写入的字节数**，可能因 EINTR 或
 *      一次熵不足而少于请求量，所以循环补齐。
 *   2. getrandom 不可用（ENOSYS，例如内核 < 3.17）或被 seccomp 拦下时，
 *      退到 /dev/urandom 读 2 字节。它同样不可预测，只是多两次系统调用。
 *
 * 两条路都失败才返回 -1：拿不到不可预测的 ID 就不该构造报文，否则等于把
 * 第 3 条又放回去。 */
static int random_u16(unsigned short *out) {
	unsigned char buf[sizeof(unsigned short)];
	size_t got = 0;
	ssize_t n;
	int fd;

	if (out == NULL) return -1;

	while (got < sizeof(buf)) {
		n = getrandom(buf + got, sizeof(buf) - got, 0);
		if (n > 0) {
			got += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR) continue;	/* 被信号打断，接着要 */
		break;					/* n == 0 或别的错误：换 urandom */
	}

	if (got < sizeof(buf)) {
		got = 0;
		fd = open("/dev/urandom", O_RDONLY);
		if (fd < 0) return -1;

		while (got < sizeof(buf)) {
			n = read(fd, buf + got, sizeof(buf) - got);
			if (n > 0) {
				got += (size_t)n;
				continue;
			}
			if (n < 0 && errno == EINTR) continue;
			/* read 返回 0 表示文件结束；字符设备 /dev/urandom 不会到此，
			 * 真到了就说明这条路也拿不到数，按失败处理。 */
			(void)close(fd);
			return -1;
		}

		(void)close(fd);
	}

	/* 报文里的 ID 是 16 位字段，两个字节就是它的全部内容；用 memcpy 而不是
	 * 类型双关，避免对齐问题（C11 6.3.2.3p7）。 */
	memcpy(out, buf, sizeof(buf));
	return 0;
}

/* client sendto dns server */
int dns_create_header(struct dns_header *header) {

	unsigned short id;

	if (header == NULL) return -1;
	memset(header, 0, sizeof(struct dns_header));

	/* ID 取不可预测值（第 3 条）。失败时整个报文头不成立：flags 与 QDCOUNT
	 * 填得再对，ID 可预测的查询也不该发出去。 */
	if (random_u16(&id) < 0) return -1;
	header->id = id;

	header->flags = htons(DNS_FLAGS_RD);
	header->questions = htons(1);

	return 0;
}

/* hostname: www.0voice.com
 * www
 * 0voice
 * com
 *
 * name: 3www60voice3com0（每个 label 前一个长度字节，末尾一个 0x00）
 */
int dns_create_question(struct dns_question *question, const char *hostname) {

	if (question == NULL || hostname == NULL) return -1;
	memset(question, 0, sizeof(struct dns_question));

	question->name = (unsigned char *)malloc(strlen(hostname) + 2);
	if (question->name == NULL) {
		return -2;
	}

	question->length = (int)(strlen(hostname) + 2);

	question->qtype = htons(1); /* A */
	question->qclass = htons(1); /* IN */

	/* name */
	const char delim[2] = ".";
	unsigned char *qname = question->name;

	char *hostname_dup = strdup(hostname); /* strdup --> malloc */
	char *token = strtok(hostname_dup, delim); /* www.0voice.com */

	while (token != NULL) {

		size_t len = strlen(token);

		*qname = (unsigned char)len;
		qname ++;

		memcpy(qname, token, len + 1);
		qname += len;

		token = strtok(NULL, delim); /* 0voice.com , com */

	}

	free(hostname_dup);

	return 0;
}

/* struct dns_header   *header
 * struct dns_question *question
 * char                *request
 */
int dns_build_request(struct dns_header *header, struct dns_question *question,
                      char *request, int rlen) {

	if (header == NULL || question == NULL || request == NULL) return -1;
	memset(request, 0, (size_t)rlen);

	/* header --> request */

	memcpy(request, header, sizeof(struct dns_header));
	int offset = (int)sizeof(struct dns_header);

	/* question --> request */
	memcpy(request + offset, question->name, (size_t)question->length);
	offset += question->length;

	memcpy(request + offset, &question->qtype, sizeof(question->qtype));
	offset += (int)sizeof(question->qtype);

	memcpy(request + offset, &question->qclass, sizeof(question->qclass));
	offset += (int)sizeof(question->qclass);

	return offset;
}

/* 域名压缩（RFC 1035 §4.1.4）：一个 2 字节指针，高 2 位是 11，
 * 低 14 位是从报文起点算的偏移。这个判断只看高 2 位。 */
static int is_pointer(int in) {
	return ((in & 0xC0) == 0xC0);
}

/* 线上编码的域名最长 255 字节：每个 label 一个长度字节 + 内容，末尾一个根标签
 * （RFC 1035 §2.3.4）。
 *
 * 换成点分文本后长度恒为 253：文本长度 = 内容字节之和 + 分隔点个数，而
 * 线上长度 = 内容字节之和 + label 个数（长度字节）+ 1（根标签）；两个 label
 * 之间的分隔点有 "label 个数 - 1" 个，一加一减正好抵消，所以总是少 2。 */
#define DNS_MAX_WIRE_NAME	255
#define DNS_MAX_TEXT_NAME	253

/* 单个 label 的内容上限（RFC 1035 §2.3.4）。长度字节取值 1..63；
 * 64..191 高 2 位是 01 / 10，属于"扩展 label 类型"，本模块不认。 */
#define DNS_MAX_LABEL		63

/* 从 msg 的 off 处原样取出 2 字节，按本机字节序解释成 16 位值，**不做网络序
 * 转换**——转换留在调用点，这样"这一处该用 ntohs 还是 htons"的缺陷仍然原样
 * 留在原来那行（第 8 节第 2 条，今天没修）。
 *
 * 用 memcpy 而不是 *(unsigned short *)(msg + off)：按 C11 6.3.2.3p7，指针转换
 * 的结果未按目标类型对齐时行为未定义。报文里的字段从任意偏移开始，而缓冲区
 * 本身是 char 数组（对齐要求 1），除偏移 0 外都不保证 2 字节对齐。
 *
 * 越界返回 -1，不读。比较写成减法形式，避免 off + 2 在 off 接近 SIZE_MAX 时回绕。 */
static int read_u16(const unsigned char *msg, size_t len, size_t off,
                    unsigned short *out) {
	if (off > len || len - off < 2) return -1;
	memcpy(out, msg + off, 2);
	return 0;
}

/* 同上，取 4 字节，**不做网络序转换**——TTL 是 32 位字段（RFC 1035 §4.1.3），
 * 转换由调用点用 ntohl 完成，与 read_u16 的分工一致。
 *
 * 为什么不用 `ntohl(*(uint32_t *)(msg + off))`：MSG 是 char 数组，对齐要求为 1，
 * 强制转换在未对齐时按 C11 6.3.2.3p7 是未定义行为；先把 4 字节 memcpy 到
 * uint32_t 变量再调 ntohl，与在本机字节序下的"读出来"无关，只取决于 ntohl
 * （它接受的就是"网络序的 32 位整数"）。
 *
 * 越界返回 -1，不读。 */
static int read_u32(const unsigned char *msg, size_t len, size_t off,
                    uint32_t *out) {
	if (off > len || len - off < 4) return -1;
	memcpy(out, msg + off, 4);
	return 0;
}

/* 从 msg 的 off 处读一个域名，写成点分文本放进 out（容量 outsz，含结尾 NUL）。
 *
 * 返回值是这个域名在报文里**实际占用的字节数**（不是文本长度）：不带压缩指针
 * 时是各 label 的长度字节 + 内容 + 根标签；带指针时只算到指针为止，指针指向
 * 的那一段不重复计入。失败返回 -1。
 *
 * 与 2026-11-27 之前的 dns_parse_name 有三处差别，都是第 4、5 条缺陷的修法：
 *   1. 每一步都对照 len，越出 len 一律返回 -1，不再顺着报文自称的长度读下去；
 *   2. 压缩指针必须**回退**（目标偏移严格小于当前偏移）。RFC 1035 §4.1.4 说
 *      指针指向"报文里先前出现过的"域名，所以回退是协议本身的要求，不只是
 *      防环手段；回退保证每跳一次 pos 严格减小，跳转次数因此有上界，
 *      指向自己或指向后面的指针在第一跳就被拒掉（不再栈溢出）；
 *   3. 不再递归。原来跳指针时递归调用自己，深度由报文内容决定；这里用循环，
 *      跳转次数另有上限（DNS_MAX_WIRE_NAME，远超合法报文可能出现的次数）。
 */
static int dns_name_read(const unsigned char *msg, size_t len, size_t off,
                         char *out, size_t outsz) {
	size_t pos = off;
	size_t olen = 0;		/* 已写入的文本字符数，不含 NUL */
	size_t jumps = 0;
	int consumed = -1;		/* 到根标签或第一个指针为止占用的字节数 */

	if (msg == NULL || out == NULL || outsz == 0) return -1;

	while (1) {

		unsigned char c;
		size_t dot;

		if (pos >= len) return -1;
		c = msg[pos];

		if (c == 0) {			/* 根标签：名字到此结束 */
			if (consumed < 0) consumed = (int)(pos - off) + 1;
			break;
		}

		if (is_pointer((int)c)) {	/* 压缩指针：2 字节 */
			size_t target;

			if (len - pos < 2) return -1;
			target = ((size_t)(c & 0x3F) << 8) | (size_t)msg[pos + 1];
			if (consumed < 0) consumed = (int)(pos - off) + 2;
			if (target >= pos) return -1;
			if (++jumps > DNS_MAX_WIRE_NAME) return -1;
			pos = target;
			continue;
		}

		/* 走到这里说明高 2 位是 00；再排除 01 / 10 两种保留类型。
		 * 它们的长度字节都 > 63，与 label 上限合并成一条检查。 */
		if ((size_t)c > DNS_MAX_LABEL) return -1;
		if (len - pos < (size_t)c + 1) return -1;

		dot = (olen > 0) ? 1U : 0U;
		if (olen + dot + (size_t)c + 1 > outsz) return -1;			/* 留 1 字节给 NUL */
		if (olen + dot + (size_t)c > DNS_MAX_TEXT_NAME) return -1;

		if (dot != 0) out[olen++] = '.';
		memcpy(out + olen, msg + pos + 1, (size_t)c);
		olen += (size_t)c;
		pos += (size_t)c + 1;
	}

	out[olen] = '\0';
	return consumed;
}

int dns_parse_response(const char *buffer, size_t len, struct dns_item **domains) {

	const unsigned char *msg = (const unsigned char *)buffer;

	unsigned short field;
	int querys, answers;
	int i, cnt = 0;
	int type, datalen;
	uint32_t ttl_raw;
	uint32_t ttl;
	size_t off;
	char aname[DNS_MAX_TEXT_NAME + 1];
	char cname[DNS_MAX_TEXT_NAME + 1];
	char ip[20];
	char netip[4];
	struct dns_item *list;

	if (buffer == NULL || domains == NULL) return -1;
	*domains = NULL;

	if (len < DNS_HEADER_SIZE) return -1;

	/* 报文头字段布局（RFC 1035 §4.1.1）：ID 0、Flags 2、QDCOUNT 4、
	 * ANCOUNT 6、NSCOUNT 8、ARCOUNT 10。 */
	if (read_u16(msg, len, 4, &field) < 0) return -1;
	querys = (int)ntohs(field);
	if (read_u16(msg, len, 6, &field) < 0) return -1;
	answers = (int)ntohs(field);

	off = DNS_HEADER_SIZE;

	/* 跳过问题段：QNAME + QTYPE(2) + QCLASS(2)。QDCOUNT 通常为 1，
	 * 但报文自称几段就跳几段——它是报文的一部分，不是常量。 */
	for (i = 0; i < querys; i++) {
		int adv = dns_name_read(msg, len, off, aname, sizeof(aname));
		if (adv < 0) return -1;
		off += (size_t)adv;
		if (len - off < 4) return -1;
		off += 4;
	}

	/* ANCOUNT 为 0（NXDOMAIN 等）：没有记录可收，但这不是错误。
	 * 显式返回 0 而不是让 calloc(0) 决定——glibc 上它返回一个可 free 的
	 * 非空指针，别处可能返回 NULL，行为不该依赖这个。 */
	if (answers == 0) return 0;

	/* 一条记录最少 11 字节：NAME 最短是一个根标签（1 字节），加上
	 * TYPE(2) + CLASS(2) + TTL(4) + RDLENGTH(2)。ANCOUNT 是 16 位字段，
	 * 伪造时最大 65535（约 1 MB 的 dns_item），先用这个下限把"自称很多条、
	 * 后面根本没有这么多字节"的报文拒掉，不为它分配内存。 */
	if (len - off < (size_t)answers * 11) return -1;

	list = (struct dns_item *)calloc((size_t)answers, sizeof(struct dns_item));
	if (list == NULL) return -1;

	for (i = 0; i < answers; i++) {

		/* 一条资源记录的布局（RFC 1035 §4.1.3）：
		 * NAME | TYPE(2) | CLASS(2) | TTL(4) | RDLENGTH(2) | RDATA。
		 * NAME 之后的定长部分是 10 字节，先整体核对够不够，再逐字段读。 */
		int adv = dns_name_read(msg, len, off, aname, sizeof(aname));
		unsigned short raw;

		if (adv < 0) goto bad;
		off += (size_t)adv;
		if (len - off < 10) goto bad;

		if (read_u16(msg, len, off, &raw) < 0) goto bad;
		type = ntohs(raw);		/* 报文里的字段是网络序，取出来要转主机序 */

		/* TTL 是 4 字节的无符号整数（RFC 1035 §4.1.3），落在 TYPE 与 CLASS
		 * 之后：NAME | TYPE(2) | CLASS(2) | TTL(4) | RDLENGTH(2) | RDATA。 */
		if (read_u32(msg, len, off + 4, &ttl_raw) < 0) goto bad;
		ttl = ntohl(ttl_raw);

		/* RFC 2181 §8 把 TTL 规定为"最小 0、最大 2^31 - 1 的无符号数"，发送时
		 * 编码在 32 位字段的低 31 位，最高位固定为 0；同一节要求接收方把最高位
		 * 为 1 的值**整个当作 0**（原文："Implementations should treat TTL
		 * values received with the most significant bit set as if the entire
		 * value received was zero."）。
		 *
		 * 不这样做的后果是一份 4 字节全 1 的 TTL 会变成 4294967295 秒（约 136
		 * 年）——它比"这条记录早就过期"更坏：调用方拿到的是一个看起来完全合法
		 * 的时长，没有任何迹象说明这个值本来就不可用。第 15 条，2026-12-04 修。 */
		if ((ttl & 0x80000000U) != 0U) ttl = 0;

		if (read_u16(msg, len, off + 8, &raw) < 0) goto bad;
		datalen = (int)ntohs(raw);

		off += 10;

		if (len - off < (size_t)datalen) goto bad;

		if (type == DNS_CNAME) {

			/* CNAME 的 RDATA 是另一个域名。解析它只为确认编码合法
			 * （非法编码会在这里被拒），文本本身不落库——本模块只返回
			 * A 记录。cname 缓冲因此只写不读，用途就是这个检查。 */
			if (dns_name_read(msg, len, off, cname, sizeof(cname)) < 0) goto bad;

		} else if (type == DNS_HOST && datalen == 4) {

			memcpy(netip, msg + off, 4);
			if (inet_ntop(AF_INET, netip, ip, sizeof(ip)) == NULL) goto bad;

			/* 只填结构体，不打印。格式化输出是驱动的事：库不知道 stdout
			 * 有没有被重定向或关掉（第 13 条，2026-11-29 关闭）。 */
			list[cnt].domain = (char *)calloc(strlen(aname) + 1, 1);
			if (list[cnt].domain == NULL) goto bad;
			memcpy(list[cnt].domain, aname, strlen(aname));

			list[cnt].ip = (char *)calloc(strlen(ip) + 1, 1);
			if (list[cnt].ip == NULL) goto bad;
			memcpy(list[cnt].ip, ip, strlen(ip));

			list[cnt].ttl = ttl;

			cnt ++;
		}

		off += (size_t)datalen;
	}

	*domains = list;
	return cnt;

bad:
	/* 失败路径必须自己收尾：已经收进 list 的字符串若不在这里释放，
	 * 就是解析侧"新造"的泄漏（与第 6 条那条正常路径的泄漏不同）。 */
	dns_items_free(list, cnt);
	return -1;

}

void dns_items_free(struct dns_item *items, int count) {
	int i;

	if (items == NULL) return;

	for (i = 0; i < count; i++) {
		free(items[i].domain);
		free(items[i].ip);
	}
	free(items);
}

/* 这次查询还剩多少毫秒可以等。start 是等待窗口的起点（CLOCK_MONOTONIC），
 * 返回 0 表示预算已经用完。
 *
 * 每收到一份不匹配的数据报都要重算一次，否则"继续等"会退化成"再等一整段
 * 上限"：一份伪造报文就能把总等待时间翻倍，n 份就翻 n 倍。 */
static int remaining_ms(const struct timespec *start, int budget_ms) {
	struct timespec now;
	long elapsed;

	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	elapsed = (long)(now.tv_sec - start->tv_sec) * 1000L
	          + (now.tv_nsec - start->tv_nsec) / 1000000L;

	if (elapsed >= (long)budget_ms) return 0;
	return budget_ms - (int)elapsed;
}

/* 一份应答是否属于这次查询（README 第 8 节第 16 条）。
 *
 * 两条判据，都要满足：
 *
 *   1. 前 2 字节与请求的 ID 相同。按字节比 `memcmp`，不经过 `ntohs`——
 *      比较的是报文里的字段，不是主机序的数值，字节相同就是同一个 ID。
 *      RFC 1035 §4.1.1 把 ID 的用途写成"请求方用它把应答配上查询"；
 *      RFC 5452 §9.2 在讨论伪造抵抗力时把 ID 与问题段都列为应答必须核对的
 *      东西。
 *   2. 问题段里第一段的 QNAME 与请求的 QNAME 相同。域名比较按 RFC 1035
 *      §2.3.3 是大小写无关的，所以用 `strcasecmp`；两侧都用 dns_name_read
 *      还原成文本再比，而不是拿原始字节比——应答那侧的 QNAME 由服务器照抄，
 *      大小写不保证与请求一致，报文形态也可能不同（压缩与否）。
 *
 * QDCOUNT 为 0 时判为不匹配：§4.1.2 要求应答把问题段复制回去，一份没有
 * 问题段的报文无法证明它是这次查询的答案。代价写在 README 第 8 节第 16 条：
 * 不合规的错误应答（例如只带 RCODE 的 REFUSED）会表现为超时，而不是被当成
 * "零条记录"交出去。
 *
 * resplen 不足 12 或问题段编码非法时也返回 0，不当错误处理：坏包与"别人的
 * 应答"在这条 socket 上一样，都是不该被采纳的数据，丢掉继续等即可。
 *
 * 只比 QNAME，不比 QTYPE / QCLASS：本库只会问 A / IN，而解析侧也只收 A 记录，
 * 记在待办里。 */
static int response_matches(const unsigned char *req, size_t reqlen,
                            const unsigned char *resp, size_t resplen) {
	unsigned short qdcount;
	char want[DNS_MAX_TEXT_NAME + 1];
	char got[DNS_MAX_TEXT_NAME + 1];

	if (resplen < DNS_HEADER_SIZE) return 0;
	if (memcmp(req, resp, 2) != 0) return 0;

	/* QDCOUNT 在偏移 4（ID 2 + Flags 2，RFC 1035 §4.1.1）。 */
	if (read_u16(resp, resplen, 4, &qdcount) < 0) return 0;
	if (ntohs(qdcount) < 1) return 0;

	if (dns_name_read(req, reqlen, DNS_HEADER_SIZE, want, sizeof(want)) < 0) return 0;
	if (dns_name_read(resp, resplen, DNS_HEADER_SIZE, got, sizeof(got)) < 0) return 0;

	return (strcasecmp(want, got) == 0) ? 1 : 0;
}

int dns_client_query(const char *domain, const char *server_ip,
                     unsigned short port, int timeout_ms,
                     struct dns_item **items, int *count) {

	int ret, length, n;
	int sockfd;
	struct sockaddr_in servaddr;
	struct dns_header header = {0};
	struct dns_question question = {0};
	char request[1024] = {0};
	char response[1024] = {0};
	struct sockaddr_in addr;
	socklen_t addr_len = sizeof(struct sockaddr_in);
	struct timespec t0;
	struct dns_item *dns_domain = NULL;

	/* 出参先清成"没有结果"，后面任何一条失败路径都因此不必再管它们。 */
	if (items != NULL) *items = NULL;
	if (count != NULL) *count = 0;

	if (domain == NULL || server_ip == NULL) return -1;

	/* 地址在这里就校验，而不是留给 inet_addr：后者的返回值把"格式不对"
	 * 与 255.255.255.255 混成一个 INADDR_NONE，目标地址由调用方给出之后，
	 * 这个混淆会把拼错的字符串变成"发给广播地址"。inet_pton 的三种返回
	 * 分别是 1 成功、0 格式不对、-1 地址族不支持（POSIX inet_pton(3p)），
	 * 这里只接受 1。 */
	memset(&servaddr, 0, sizeof(servaddr));
	servaddr.sin_family = AF_INET;
	servaddr.sin_port = htons(port);
	if (inet_pton(AF_INET, server_ip, &servaddr.sin_addr) != 1) return -1;

	sockfd = socket(AF_INET, SOCK_DGRAM, 0);
	if (sockfd < 0) {
		return -1;
	}

	/* UDP 的 connect 不握手，只做两件事：给这个 socket 绑一个默认对端、
	 * 过滤掉其他来源的报文（POSIX connect(3p)）。它失败说明本端没能建立
	 * 到该地址的关联，后面的 sendto 也发不出去，所以按错误返回——
	 * 原代码把返回值 printf 出来就不再管，那行打印随第 13 条一起去掉了。 */
	ret = connect(sockfd, (struct sockaddr *)&servaddr, sizeof(servaddr));
	if (ret < 0) {
		(void)close(sockfd);
		return -1;
	}

	if (dns_create_header(&header) < 0) {
		(void)close(sockfd);
		return -1;
	}

	if (dns_create_question(&question, domain) < 0) {
		(void)close(sockfd);
		return -1;
	}

	length = dns_build_request(&header, &question, request, (int)sizeof(request));

	/* QNAME 的字节已经拷进 request，这块 malloc 的缓冲区到此不再需要。
	 * 原代码从未释放它（第 6 条的另一半），函数返回后就不可达了。 */
	free(question.name);
	question.name = NULL;

	if (length < 0) {
		(void)close(sockfd);
		return -1;
	}

	/* request */
	(void)sendto(sockfd, request, (size_t)length, 0, (struct sockaddr *)&servaddr, sizeof(struct sockaddr));

	/* 等待窗口的起点。用 CLOCK_MONOTONIC 而不是 CLOCK_REALTIME：后者会随
	 * 系统时间调整跳变，"还剩多少毫秒"可能算出负数或倒退
	 * （POSIX clock_gettime(3p)）。 */
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);

	/* 等一份配得上这次查询的应答。不匹配的数据报按第 16 条丢掉、继续等
	 * 剩下的时间——旧实现拿到第一个数据报就当作本次查询的结果，同一台
	 * 服务器晚到的旧应答因此能冒充答案。
	 *
	 * 上限仍然只有一个 timeout_ms，由整次查询共用（第 7 条）：每轮按剩余
	 * 预算重设 SO_RCVTIMEO，所以 n 份垃圾报文不会把总等待拖成 n 倍。
	 * timeout_ms <= 0 时不设上限，退回"一直等到有配得上的应答或出错"——
	 * 那正是这个参数的既有语义：调用方自己保证对端会回包。 */
	for (;;) {
		if (timeout_ms > 0) {
			int remain = remaining_ms(&t0, timeout_ms);
			struct timeval tv;

			/* 预算在等之前就用完了（上一份数据报回来得太晚），按超时返回，
			 * 而不是拿一份已经过期的预算再调一次 setsockopt。errno 设成
			 * EAGAIN，与 recvfrom 自己超时那条路径保持一致。 */
			if (remain <= 0) {
				(void)close(sockfd);
				errno = EAGAIN;
				return DNS_ERR_TIMEOUT;
			}

			tv.tv_sec = remain / 1000;
			tv.tv_usec = (remain % 1000) * 1000;

			if (setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
				(void)close(sockfd);
				return -1;
			}
		}

		n = (int)recvfrom(sockfd, response, sizeof(response), 0,
		                  (struct sockaddr *)&addr, &addr_len);

		if (n < 0) {
			/* 超时的标志是 errno == EAGAIN 或 EWOULDBLOCK（POSIX recvfrom(3p)：
			 * 设了 SO_RCVTIMEO 的读操作到点时以 EAGAIN 失败）。close 自身失败
			 * 也会改 errno，所以先存下来、关完再放回去——调用方按 errno 分支时
			 * 不该被本函数的收尾动作影响。 */
			int saved = errno;

			(void)close(sockfd);
			errno = saved;

			if (saved == EAGAIN || saved == EWOULDBLOCK) return DNS_ERR_TIMEOUT;
			return -1;
		}

		if (response_matches((const unsigned char *)request, (size_t)length,
		                     (const unsigned char *)response, (size_t)n)) {
			break;
		}
	}

	/* 走到这里的字节已经配上了这次查询。解析失败（-1）与"没有 A 记录"（0）
	 * 仍然由调用方从出参看出来，这里不额外分支。 */
	{
		int parsed = dns_parse_response(response, (size_t)n, &dns_domain);

		/* parsed == 0（没有 A 记录）时 dns_domain 是 NULL，-1 时也是 NULL，
		 * 两种情况调用方都不该拿到东西——free(NULL) 是空操作，这里不必分支。 */
		if (parsed > 0) {
			if (items != NULL && count != NULL) {
				*items = dns_domain;
				*count = parsed;
			} else {
				/* 调用方只要其中一项（或都不要）时，结果就得由本函数释放，
				 * 否则交出去的所有权没有主人。 */
				dns_items_free(dns_domain, parsed);
			}
		} else {
			dns_items_free(dns_domain, 0);
		}
	}

	(void)close(sockfd);

	return n;

}

int dns_client_commit(const char *domain, struct dns_item **items, int *count) {
	return dns_client_query(domain, DNS_SERVER_IP, DNS_SERVER_PORT,
	                        DNS_TIMEOUT_MS, items, count);
}
