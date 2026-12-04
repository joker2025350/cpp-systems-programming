/*
 * dnsclient.h —— dns-client 模块的对外接口
 *
 * 接口分三组，对应一次 DNS 查询的三个阶段：
 *
 *   报文构造   dns_create_header / dns_create_question / dns_build_request
 *   应答解析   dns_parse_response
 *   连接管理   dns_client_query（目标地址、端口、超时都由调用方给）
 *              dns_client_commit（沿用模块默认值的一次查询）
 *
 * 2026-11-27 从单文件程序拆出。拆分只动了链接属性与文件位置：函数体逐行沿用
 * 2026-11-23 入库的那份（原始素材 D:\6. DNS协议与请求\code\dns.c）。
 * 2026-11-28 起按 README 待办的顺序逐条修：先是解析的接口与游标（加 len 形参、
 * 全程核对边界、压缩指针要求回退），2026-11-29 是 TTL 的 4 字节读取、`type` 的
 * `ntohs` 与"库不再写 stdout"，2026-11-30 是接收超时与可指定的目标地址，
 * 2026-12-04 是最高位为 1 的 TTL 按 RFC 2181 §8 当作 0。
 * 未修的条目仍原样留在 README 第 8 节。
 *
 * 为什么结构体是可见的、不做成不透明句柄：报文是按字段直接写内存的，
 * 调用方必须先有一块可写的 struct dns_header / struct dns_question。
 * 改成不透明句柄要同时引入一对构造/析构函数，那已经属于接口设计，
 * 会和"先修哪条缺陷"纠缠在一起，单独排一次做更清楚。
 *
 * 字节序：报文里所有 16 位、32 位字段都是网络字节序（大端，RFC 1035 §2.3.2
 * 规定传输格式为 big-endian）。本头文件里凡是 unsigned short 成员，
 * 存进去之前都要 htons，读出来之后都要 ntohs。struct dns_header 的成员名
 * 用的是报文里的字段名，不是主机序的语义。
 */

#ifndef DNSCLIENT_H
#define DNSCLIENT_H

/* size_t：dns_parse_response 的长度形参用，也建议调用方拿 recvfrom 的返回值
 * 直接传进来——两者是同一个类型，不会在中间转换时丢掉"收到了多少"。 */
#include <stddef.h>

/* uint32_t：struct dns_item.ttl 用。TTL 在报文里就是 32 位无符号整数
 * （RFC 1035 §4.1.3），用 uint32_t 而不是 unsigned int 是为了让"32 位"这件事
 * 写在类型里，而不是靠"本平台的 unsigned int 恰好是 32 位"这个前提。 */
#include <stdint.h>

/* 报文头定长（RFC 1035 §4.1.1）：
 * ID(2) + Flags(2) + QDCOUNT(2) + ANCOUNT(2) + NSCOUNT(2) + ARCOUNT(2)。 */
#define DNS_HEADER_SIZE		12

/* 查询报文的 Flags 取值：0x0100 只置了 RD 位（Recursion Desired，请求递归解析），
 * QR 位为 0（这是查询而非应答）。应答里服务器把 QR 置 1 并填 RA、RCODE。
 * 完整位图见 RFC 1035 §4.1.1。 */
#define DNS_FLAGS_RD		0x0100

struct dns_header {

	unsigned short id;			/* 事务 ID。RFC 1035 §4.1.1 只要求应答原样带回；
								 * 2026-12-03 起由 getrandom(2) 取，取值不可预测
								 * （RFC 5452 §9.2） */
	unsigned short flags;

	unsigned short questions;	/* QDCOUNT，本模块恒为 1 */
	unsigned short answer;		/* ANCOUNT */

	unsigned short authority;	/* NSCOUNT */
	unsigned short additional;	/* ARCOUNT */

};

/* 一条待查询的问题（RFC 1035 §4.1.2：QNAME + QTYPE + QCLASS）。
 *
 * name 存的是 QNAME 的**线上编码**，不是点分字符串：每个 label 前一个长度字节，
 * 末尾一个 0x00 表示根。www.0voice.com 编码后是 16 字节
 *   03 'w' 'w' 'w' 07 '0' 'v' 'o' 'i' 'c' 'e' 03 'c' 'o' 'm' 00
 * length 是这 16 字节的长度，不是 hostname 的字符数。 */
struct dns_question {
	int length;
	unsigned short qtype;		/* 1 = A，5 = CNAME（RFC 1035 §3.2.2） */
	unsigned short qclass;		/* 1 = IN */
	unsigned char *name;		/* malloc 分配，长度 length，调用方负责 free */
};

/* 一条解析出来的 A 记录。domain 与 ip 都是 calloc 分配的 NUL 结尾字符串，
 * 数组本身由 dns_parse_response 一次性 calloc；三者都由调用方交给
 * dns_items_free 释放（也可以各自 free，规则见该函数的注释）。
 *
 * ttl 是**这条记录自己的** TTL，单位秒，已经由解析函数从网络字节序转成主机序。
 * 2026-11-29 之前它没有落脚点：只能在解析函数里 printf 出来，既断言不了，
 * 也把库和 stdout 绑在一起（README 第 8 节第 1、13 条）。
 *
 * 取值恒在 0 .. 2147483647（2^31 - 1）之间：RFC 2181 §8 把 TTL 定义为无符号数，
 * 发送时只占 32 位字段的低 31 位、最高位固定为 0，并要求接收方把最高位为 1 的值
 * 整个当作 0。这条规则由 dns_parse_response 执行，调用方拿到的就是"有效 TTL"，
 * 不必再判断（第 15 条，2026-12-04 修）。 */
struct dns_item {
	char *domain;
	char *ip;
	uint32_t ttl;
};

/* 把 header 填成一份 A 记录递归查询的报文头：ID 取 2 字节不可预测值（
 * getrandom(2)，失败退到 /dev/urandom），Flags = htons(DNS_FLAGS_RD)，
 * QDCOUNT = htons(1)，其余计数为 0。
 *
 * 返回 0；header 为 NULL 返回 -1；**取不到随机数也返回 -1**——ID 可预测的查询
 * 在 RFC 5452 §9.2 的意义上等于把缓存投毒的门槛降到"猜时间"，宁可不发。
 *
 * 2026-12-03 之前 ID 是 `random()`，种子每次调用都用 `time(NULL)` 重置，
 * 同一秒内的两次查询拿到同一个 ID（README 第 8 节第 3 条，已修）。 */
int dns_create_header(struct dns_header *header);

/* 把点分域名编码成 QNAME 写进 question，并填 qtype = htons(1)（A）、
 * qclass = htons(1)（IN）。name 由 malloc 分配，长度 strlen(hostname) + 2
 * （每个 label 一个长度字节，加末尾的根标签 0x00）。
 *
 * 返回 0；参数为 NULL 返回 -1；分配 name 失败返回 -2。
 *
 * 缺陷（第 9 条）：label 长度按 (unsigned char) 截断，不检查单 label ≤ 63 字节、
 * 整个域名 ≤ 253 字节的上限（RFC 1035 §2.3.4）。 */
int dns_create_question(struct dns_question *question, const char *hostname);

/* 按 header → QNAME → QTYPE → QCLASS 的顺序把查询报文写进 request，
 * 写入前把 request 的前 rlen 字节清零。
 *
 * 返回值是**写入的字节数**（合法输入下为 12 + question->length + 4），
 * 不是 0/-1 那种错误码风格；参数为 NULL 时返回 -1，两者靠符号区分。
 *
 * 缺陷（第 8 节第 4、11 条）：不检查 rlen 够不够，也不检查 header 里的
 * 计数字段与实际问题是否一致——报文长度由调用方自己记住。 */
int dns_build_request(struct dns_header *header, struct dns_question *question,
                      char *request, int rlen);

/* 解析一份应答报文，把其中的 A 记录收进 *domains。
 *
 * buffer 是收到的原始字节，len 是**实际收到的字节数**（`recvfrom` 的第三个
 * 返回值就是它，类型相同，直接传）。2026-11-28 之前这个函数拿不到长度，
 * 只能按报文内部的长度字段推进指针，一份被截断或伪造的应答可以让它读到
 * 缓冲区之外；现在每一步推进都对照 len 核对（README 第 8 节第 4、5 条）。
 *
 * 返回值：写进 *domains 的 A 记录条数（可以是 0，见下）；以下情况返回 -1，
 * 并把 *domains 置 NULL：
 *   - 参数为 NULL；
 *   - len < 12（连报文头都不完整）；
 *   - 报文自称的 QDCOUNT / ANCOUNT 与实际字节数不符（任何一次读取越出 len）；
 *   - 域名编码非法：label 长度 > 63、名字超过 255 字节、压缩指针指向自己或
 *     指向后面的位置（RFC 1035 §2.3.4 与 §4.1.4）；
 *   - 分配 A 记录数组或字符串失败。
 * 这些情况共用一个 -1，调用方无法区分"报文坏了"与"内存不够"——
 * 第 8 节第 14 条（错误码不成体系）仍未处理。
 *
 * ANCOUNT 为 0（例如 NXDOMAIN）时返回 0 且 *domains 为 NULL，调用方不必
 * 判空就能 free(NULL)。
 *
 * *domains 是一个 answers 长度的数组（按 ANCOUNT 分配，按实际 A 记录数使用），
 * 每条的 domain / ip 各自 calloc，数组本身 calloc——三者都归调用方，
 * 用 dns_items_free(*domains, 返回值) 一次释放。
 *
 * 它只填结构体，不写 stdout。2026-11-29 之前这里会用 printf 打出域名、地址与
 * TTL；库函数写 stdout 是接口缺陷（第 13 条），那两行现在在驱动里。
 *
 * TTL 按 RFC 1035 §4.1.3 的 4 字节字段读、`ntohl` 转成主机序，存在
 * struct dns_item.ttl 里（第 1、2 条，2026-11-29 修）。最高位为 1 的值按
 * RFC 2181 §8 整个当作 0，所以交出去的 ttl 不会超过 2^31 - 1（第 15 条，
 * 2026-12-04 修）。
 */
int dns_parse_response(const char *buffer, size_t len, struct dns_item **domains);

/* 释放 dns_parse_response 交出来的一整组记录：先 free 每条的 domain 与 ip，
 * 再 free 数组本身。items 为 NULL 时什么都不做（count 也就不会被用到）。
 *
 * 存在的理由：释放规则写两遍就会有一遍写错。数组按 ANCOUNT 分配、只为
 * 实际 A 记录数填充，调用方手里的数字是"条数"而不是"容量"，手工循环很容易
 * 用错那个数字。count 必须正好是 dns_parse_response 的返回值。 */
void dns_items_free(struct dns_item *items, int count);

/* 查询的返回值在"字节数 / 负数"之外多了一种结果：超时。它单独占一个码，
 * 因为"对端一直不回"和"对端回了一份坏报文"要分开处置——前者可以换服务器或
 * 重试，后者重试多少次都是同一个结果。负值沿用一个固定常量而不是 errno，
 * 是因为 errno 随时会被下一个库调用覆盖（POSIX errno(3p)：任何函数都可能改它），
 * 调用方没法拿着它穿过几次函数调用。
 *
 * 取值 -2：-1 已经是"其余一切失败"（参数、socket、地址格式、recvfrom 的其它
 * 错误），两者都小于 0，旧的 `if (ret < 0)` 判断不受影响。 */
#define DNS_ERR_TIMEOUT		(-2)

/* 向 server_ip:port 发一次 A 记录查询，最多等 timeout_ms 毫秒的应答。
 *
 * 五个"怎么连"的要素都在形参里：查哪个域名、发给谁、发到哪个端口、等多久。
 * 2026-11-30 之前这一层把服务器地址与端口写成编译期常量（README 第 8 节
 * 第 7、10 条），于是"超时"这条路径连测都没法测——断言需要把包发到一个
 * 已知不会有人应答的地方，而目标地址改不了。
 *
 * timeout_ms 的语义：
 *   - 大于 0：整次查询共用这一份预算。等待被拆成若干轮 `recvfrom`，
 *     每轮按"还剩多少"重设 `SO_RCVTIMEO`；到点时 `recvfrom` 返回 -1、
 *     errno 为 EAGAIN 或 EWOULDBLOCK（POSIX recvfrom(3p)），本函数把它翻成
 *     `DNS_ERR_TIMEOUT`；
 *   - 小于等于 0：不设上限，退回"一直阻塞到有包或出错"的旧行为
 *     （POSIX setsockopt(2)：timeval 两个成员都为 0 表示不设超时），
 *     调用方自己负责保证对端会回包。
 *
 * 为什么用 SO_RCVTIMEO 而不是 poll + recvfrom：poll 那套要自己算剩余时间，
 * 每被信号打断一次（EINTR）就得重新计算，而"剩余时间"必须用单调时钟算，
 * 用墙钟会随系统时间调整跳变；SO_RCVTIMEO 把这段等待放进内核的 recvfrom
 * 内部，调用点只有一处。代价是精度受内核时钟中断粒度限制（常见 1~4 ms），
 * 对秒级超时无所谓，对"毫秒级精确"不适用。
 *
 * server_ip 只接受 IPv4 点分文本，内部用 inet_pton 而不是 inet_addr：
 * 后者把"格式不对"与 255.255.255.255 混成同一个返回值 INADDR_NONE
 * （POSIX inet_addr(3p)），地址由调用方给出之后这个混淆会把一个拼错的字符串
 * 变成"发给广播地址"。inet_pton 用返回值区分三种情况：1 成功、0 格式不对、
 * -1 地址族不支持。
 *
 * 返回值：成功时是收到的字节数。配得上的应答至少有 12 字节（报文头定长），
 * 更短的数据报在配对那一关就被丢掉，所以不再有"收到 0 字节"这种成功结果；
 * DNS_ERR_TIMEOUT 表示在 timeout_ms 内没有收到配得上的应答；-1 表示其余失败。
 * 出错时 errno 尽量保留原值（内部 close 造成的覆盖会被还原）。
 *
 * 收到的数据报先与请求配对，配不上就丢掉、继续等剩下的预算
 * （第 8 节第 16 条，2026-12-02 关闭）。配对看两处：
 *   - 前 2 字节的事务 ID 与请求相同（RFC 1035 §4.1.1：ID 由发起查询的一方
 *     选取，应答原样带回，请求方靠它把应答配上查询）；
 *   - 问题段第一段的 QNAME 与请求相同，比较大小写无关（RFC 1035 §2.3.3）。
 * QDCOUNT 为 0 的应答判为不匹配：§4.1.2 要求应答复制问题段，没有问题段的
 * 报文无法证明它是这次查询的答案。代价是不合规的错误应答会表现为超时
 * （RCODE 本来也还没读，见第 14 条）。QTYPE / QCLASS 尚未比对。
 *
 * items 与 count 的约定与 dns_client_commit 相同：进入时无条件清空。 */
int dns_client_query(const char *domain, const char *server_ip,
                     unsigned short port, int timeout_ms,
                     struct dns_item **items, int *count);

/* 用模块默认值调一次 dns_client_query：服务器 114.114.114.114、端口 53、
 * 超时 2000 ms（这三个值定义在 src/dnsclient.c 的宏里）。
 *
 * items 与 count 是出参，两个都可以传 NULL（表示不关心那一项），
 * dns_client_query 的约定相同：
 *   - 解析出 n > 0 条 A 记录：*items 指向数组、*count = n，所有权归调用方，
 *     用 dns_items_free(*items, *count) 释放；
 *   - 解析失败、应答里没有 A 记录、超时、网络错误：*items = NULL、*count = 0。
 * 进入函数时先无条件把两个出参清成上面那组初值，调用方不必预先初始化；
 * 只传其中一项时，另一项由函数自己释放，不会漏。
 *
 * 保留这个函数是因为驱动的命令行还没开始收这些参数——CLI 契约要和错误码
 * 一起重新定义（README 第 8 节第 14 条），今天只把库这一层打开。
 *
 * 返回值同 dns_client_query，包括 DNS_ERR_TIMEOUT。
 *
 * 缺陷（第 8 节第 10 条，已修一半）：库不再把地址写死，但驱动仍然只能查
 * 默认服务器；`inet_addr` 换成 `inet_pton` 的那一半已经修了。
 * 缺陷（第 8 节第 7 条，2026-11-30 关闭）：不再永久阻塞。 */
int dns_client_commit(const char *domain, struct dns_item **items, int *count);

#endif /* DNSCLIENT_H */
