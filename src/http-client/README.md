# http-client —— 手写 HTTP/1.1 请求，把应答的原始字节取回

用 TCP 直接跟 Web 服务器对话：自己拼请求行与头部、自己 `select` 等可读、自己把
应答字节拼成一个字符串，中间不经过任何 HTTP 库。代码来自
`D:\7. http客户端请求\code\httprequest.c`（2019 年的课程示例）。

2026-11-24 入库（单文件程序），2026-12-05 拆成库，2026-12-06 把"拼请求"与
"收应答"各提成一个函数，2026-12-07 关掉最后一条会让进程崩的缺陷，2026-12-08 把
"失败"在连接这一层表达清楚并消掉描述符泄漏，2026-12-09 把初始分配的容量与它的用途
对齐（一个空字符串的 1 字节），2026-12-10 把关连接的那一步里的标志字操作提成函数
（`http_set_nonblock`）并把 `select` 的等待状态改成每轮重建，2026-12-11 让 `select`
的 -1 单独处置（EINTR 重来一轮、真出错返回 -1），2026-12-12 让写出阶段循环到写完
（`http_send_all`，短写不再丢字节）。当前状态一句话：
**`httpclient.h` 暴露七个函数，`main.c` 只链接 `libhttpclient.a`；请求字节、应答
收尾、名字解析失败、连接失败的 errno、描述符有没有还回去、初始分配要了多少字节、
标志字里别的位有没有被抹掉、空闲超时的边界、`select` 被打断之后还能不能收全、
短写之后剩下的字节有没有接着写，这十件事都有能离线断言的入口，17 条已知缺陷里
第 1、2、3、4、5、6、7、8、10、11、16 条已修——"会崩/会写坏内存"那一组清空，
"语义错误"那一组只剩 `connect` 无超时一条**（第 8 节）。第二阶段窗口
2026-12-05 ~ 2026-12-12 到此结束，窗口内没有做完的事列在第 9 节。

## 目录结构

```
src/http-client/
├── Makefile                 all / lib / cli / test / check / sanitize / bench / clean
├── README.md                本文件
├── include/httpclient.h     对外接口（7 个函数 + 调用约定）
├── src/
│   ├── httpclient.c         实现：域名解析、连接建立、设非阻塞、拼请求、写满一个缓冲区、收应答，不含 main
│   └── main.c               薄驱动：看参数、调库、把应答打到 stdout
└── tests/
    ├── test_api.c           7 项：签名契约、名字解析、三处 NULL/解析失败（链接 libhttpclient.a）
    ├── test_wire.c          22 项：请求字节逐字节、容量边界、收尾行为（回环 TCP）
    ├── test_fd.c            8 项：失败后描述符数不变、EMFILE 时 errno 未被覆盖（/proc/self/fd）
    ├── test_alloc.c         10 项：初始分配与追加的请求字节数（链接期 --wrap malloc/calloc/realloc）
    ├── test_flags.c         17 项：F_SETFL 的覆盖语义（socket 上的 O_ASYNC、普通文件上的 O_APPEND）
    ├── test_idle.c          8 项：空闲超时是"每轮 5 秒"（fork 出慢速对端，按秒计，约 11 秒）
    ├── test_select.c        15 项：`select` 的 -1（EINTR 重来、前缀不丢、EBADF 返回 -1，约 1.7 秒）
    ├── test_send.c          20 项：短写续写（4 KiB 缓冲写 64 KiB、预算与 EINTR，约 2.8 秒）
    └── smoke.sh             5 项：命令行行为（缺参数、退出码、无输出）
```

没有 `tsan`：全程单连接、单描述符、单线程，没有并发可查。`bench` 目标存在但只打印
原因——可量的对象（收应答的拷贝量）已经能调到了（`http_collect_response`），但要量的是
"追加 n 字节一共拷贝了多少字节"，那得先把它改成 `(buf, len, cap)` 三元组，见第 6 节。

## 对外接口

七个函数。前三个是一次 GET 的三个阶段——名字解析 `http_host_to_ip`、连接建立
`http_create_socket`、请求与应答 `http_send_request`；跟着四个是其中几步被单独
暴露出来的形态——`http_build_request`（host + resource + 容量 → 请求字节）、
`http_send_all`（(buf, len) → 全部写进描述符，12-12）、`http_collect_response`
（描述符 → 应答字节 + 长度）、`http_set_nonblock`（描述符 → 原有标志 |
`O_NONBLOCK`，12-10）。签名、返回码、失败时出参的状态、内存所有权、可重入性都写在
`include/httpclient.h` 的注释里，那里是唯一权威；本文件不重复一遍，免得两处说法
漂移。

前三个函数是 2026-12-05 拆库时的形态：它们本来就在那个单文件里，那天只做"搬进库 +
改链接属性"，函数体一行未动。**真正缺的两个入口是拼请求与收应答**，它们当时还在
`http_send_request` 内部：前者是一行 `sprintf`，后者是一个 `while` 循环。没有这两个
入口，"请求拼得对不对"与"应答收得对不对"都只能连真实网络碰运气，第 8 节里第 1、3、
4、5、11、13 条因此在拆分之前写不成断言。12-06 补上之后，第 3、4 条随之关闭
（理由见第 7 节），其余四条仍然开着。12-07 关掉第 2 条：`NULL` 与"解析失败"在三个
入口上都只产生返回值（`NULL` / `-1` / `NULL`），不再有哪条路能把空指针送到
`inet_addr` 里。12-08 关掉第 1 条与第 10 条：`socket()` / `connect()` 的失败都从
`http_create_socket` 以 -1 出来，组合层看得见（因此返回 NULL 而不是一块空串），
描述符在成功与失败两条路上都还了回去。12-09 关掉第 5 条：初始分配从
`malloc(sizeof(int))` 改成 `malloc(1)`、初始化从 `memset(result, 0, sizeof(int))`
改成 `result[0] = '\0'`，容量与用途成了同一个数。这一条的观测面只有"向分配器要了
多少字节"——空串内容、返回值、描述符数都看不见它，因此另建了一个靠链接期符号替换
观测分配请求的二进制（`test_alloc`，见第 5 节）。

12-10 关掉第 6、7、8 条，三条都在同一处等待逻辑上：一是 `fcntl(fd, F_SETFL,
O_NONBLOCK)` 把标志字整个覆盖掉（POSIX 规定 F_SETFL 是"设为"，不是"或上"），
二是 `timeval` 在循环外只赋一次、被 Linux 的 `select` 改成"剩余时间"之后继续复用，
三是 `fd_set` 不每轮重建（POSIX 说返回后内容未指定）。前一条的修法是把这一步提成
`http_set_nonblock`：覆盖与按位或在"刚建好的 socket"上结果完全一样，观测面为零，
只有把描述符交进一个独立函数、拿"已经带着别的标志位"的描述符去喂它，才看得出
差别（`test_flags`，17 项）。后两条不需要新接口，但需要时间：`test_idle` 用 `fork`
出来的慢速对端，对端分四块、每块间隔 1.8 秒——旧写法在总量的第 5 秒就放弃，
丢掉第四块；新写法每轮重新起算，拿全 20 字节。这一天加进来的两份二进制都要按秒计
（`test_idle` 约 11 秒）。

12-12 关掉第 11 条：写入阶段从"调一次 `send` 且不看返回值"改成 `http_send_all`
（循环续写 + `select` 等可写 + 整次调用一个预算）。它需要一个新入口，理由与
`http_set_nonblock` 那次同形：**短写只在"内核缓冲装不下这次要写的量"时发生**，
而模块真实发出去的请求只有几十字节，压不进那个条件；用例必须能自己挑靶子（两端
缓冲压到 4 KiB、写 64 KiB），才看得见"一次写不完"（`test_send`，20 项）。

有两条约定是从实现里读出来、而不是设计出来的，用之前必须知道：

- `http_build_request` 的 `cap` 是**含结尾 NUL 的容量**。所以"恰好装下"是
  `cap == 返回值 + 1`，`cap == 返回值` 会返回 -1。
- 失败时它一个字节都不往 `out` 里写。实现是两遍 `snprintf`（第一遍只要长度），
  代价是格式化两次，换来的是失败路径上 `out` 不被半截请求污染。

有一处只改了名字：`host_to_ip` → `http_host_to_ip`。C 只有一层全局命名空间，
外部符号必须带模块前缀，否则与别处的同名函数在链接期冲突，而报错点会落在调用方。

## 设计要点

**请求的字节形态**（RFC 9112 §3、RFC 9110 §7.2）：请求行是
`method SP request-target SP HTTP-version CRLF`，随后若干
`field-name ":" OWS field-value CRLF`，最后以一个空行（单独的 CRLF）结束头部。
程序拼出来的完整请求是（2026-12-05 用回环假服务器抓的原始字节，`repr` 形式）：

```
GET <resource> HTTP/1.1\r\n
Host: <hostname>\r\n
Connection: close\r\n
\r\n
\r\n          ← 实现里多出来的一个空行
```

三处值得说：

- 上面这四行不再是"照着格式串读出来的描述"：2026-12-06 起它由 `tests/test_wire.c`
  钉住，期望值是**手写**的字面量，逐字节 `memcmp`（含结尾 NUL），输入换一组
  （`/doc.txt?x=1` + `localhost`）再比一遍。
- `Host` 在 HTTP/1.1 里是必需字段，缺了服务器应当回 400（RFC 9110 §7.2 规定
  客户端"必须"发送，服务器"必须"拒绝缺失的请求）。
- `Connection: close` 把连接的生命周期钉成"一次请求一次连接"，于是"`recv` 返回 0"
  就成了天然的结束条件——收数据的循环不需要知道 `Content-Length`，也不需要认
  chunked 编码。这是整段代码里唯一正确的设计判断，也解释了它为什么能在回环上
  跑通：Python 的 `http.server` 正好也按 `HTTP/1.0` + 关闭连接回。
- 最后一个空行是多出来的。格式串是 `"%s\r\n" "\r\n"`，而 `CONNETION_TYPE` 这个宏
  自带一个 `\r\n`，于是 `close` 之后一共三个 CRLF：第一个结束字段、第二个结束头部、
  第三个是多余的空行。它不构成协议错误——RFC 9112 §2.2 原文："In the interest of
  robustness, a server that is expecting to receive and parse a request-line SHOULD
  ignore at least one empty line (CRLF) received prior to the request-line."
  这个空行正好落在"下一次请求行"的位置上，而连接随即关闭。入库时这段字节是照着
  格式串读出来的，写成了四个 CRLF 结束；12-05 抓包对了一遍，改成上面这样。

**收数据的结构**（`http_collect_response`）：`select` 等可读 → `recv` 一次最多
4096 字节 → 追加到堆上的字符串，直到 `recv` 返回 0、`select` 等满 5 秒或 `select`
出错。所以它是"非阻塞读 + 事件等待"，但全程只有一条连接、一个描述符。

`select` 的语义有两处容易记错：第一个参数是"**关心的最大描述符 + 1**"，不是描述符
个数；要关心的描述符用 `FD_SET` 记进一个 `fd_set` 位图。这两点在 dns-client 里
没有出现（那边是阻塞的 `recvfrom`），是本模块与它最实质的差别。

`fd_set` 与 `timeval` 都是**每轮新建**的（2026-12-10 起）。POSIX 对 `select` 的
规定是"返回时这两个参数的指向内容未指定"：`fd_set` 在 Linux 上只保留仍然就绪的位
（BSD 直接清空），`timeval` 在 Linux 上被改写成"剩余时间"。复用它们等于把"上一轮的
结果"当成"这一轮的输入"——在旧写法里，`fd_set` 因为是同一个描述符一直就绪而侥幸没
出事，`timeval` 则真的会退化：第二轮的 5 秒变成"5 秒减去上一轮等过的"，几轮之后
归零，`select` 成了纯轮询。修完之后 5 秒的含义从"整次调用的总预算"变成"**相邻两次
数据之间最长等多久**"（空闲超时）：对端在 5 秒内再送一个字节，就一直收下去，
整次调用的总时长因此没有上界。`tests/test_idle.c` 的两个用例分别钉这两半——
分四块慢送时必须拿全（否则说明预算是总预算），对端静默时必须在 5 秒附近返回
（否则说明超时被取消了）。

五个出口要分开看（2026-12-11 起，第 16 条）：

| 条件 | 含义 | 返回 |
|---|---|---|
| `recv` 返回 0 | 协议意义上的收完（对端关闭） | 0 + 已收字节 |
| `select` 返回 0 | 时间意义上的收完（空闲超时） | 0 + 已收字节 |
| `select` 返回 -1 且 `errno == EINTR` | 被信号处理函数打断，**数据状态没变** | 重来一轮，不返回 |
| `select` 返回 -1 且其他 errno | 真出错（EBADF / EINVAL / ENOMEM） | -1，前缀丢弃，出参置空 |
| `recv` 返回 -1 | 读失败（ECONNRESET 等） | -1，前缀丢弃，出参置空 |

前两行在返回值上仍不可分——这是设计选择而不是缺陷：两者的区别是"对端说完了"还是
"我等够了"，而调用方要的是字节，两者都给同一份字节。第 16 条关心的只是"出错不能
混进来"，现在它不能了。

前两行之外的三种在旧实现里是怎么走的，值得记一笔，因为 12-06 记第 16 条时写错了
机制：`if (!selection || !FD_ISSET(fd, &fdread)) break;` 里 `!(-1)` 是 0（`-1` 在 C
里是真值），所以 `select` 出错**不会** break，而是掉进下面那次 `recv`。于是
"读失败"与"读完了"并没有在返回值上混在一起——混在一起的是"出错"与"可读"，后果
分两种：描述符是阻塞的（测试里自建的回环连接），`recv` 卡在里面等数据，**空闲超时
被完全绕过去**（实测：一次性 0.5 秒信号 + 对端静默 15 秒，旧实现 9 秒都没返回、
被外层 `timeout 9` 杀掉，退出码 124；新实现 5.51 秒按空闲超时返回）；描述符是非
阻塞的（`http_create_socket` 交出来的真实形态），`recv` 立刻返回 EAGAIN，`len < 0`
那条路把**已经收到的字节 `free` 掉**并报失败。

**写数据这一侧**（`http_send_all`，2026-12-12）：`send` 成功时返回**实际写出的
字节数**，它允许短写——返回值小于请求长度，剩下的字节没有进内核。描述符是
`O_NONBLOCK` 的，缓冲满了之后 `send` 不阻塞，而是返回 -1 并置 `EAGAIN`；所以写法是
"能写多少写多少 → 满了就用 `select` 等可写 → 再写"，直到写完或预算耗尽。

这里有两个"超时"语义，形状不同，不要混：

| | 位置 | 语义 | 总时长 |
|---|---|---|---|
| `IDLE_TIMEOUT_SEC` = 5 秒 | 收应答 | 每轮 `timeval` 重建，管"相邻两次数据之间最长等多久" | 无上界（对端一直在送就一直收） |
| `SEND_TIMEOUT_MS` = 5000 | 写请求 | 一个绝对截止时刻，每轮按**剩余量**设 `timeval` | 有上界 |

差别来自"要处理多少字节是不是事先知道"：收的时候对端可能发一个很长的流，写成总预算
会在正常的大应答上误伤；写的时候长度在入口就已知，总时长可以也应该有界。`EINTR`
在两边都**不重置**预算：信号不是数据，让它延长超时等于让一个定时器把超时无限往后推。

预算耗尽时返回 -1 并且 `errno = ETIMEDOUT`。这不是哪个系统调用给的码——`send` 本身
没有超时概念（设 `SO_SNDTIMEO` 时 Linux 报的也是 `EAGAIN`），"我等够了"只能由这个
函数自己表达；而出口上的 `EAGAIN` 不可能表示"暂时没空间，你再调一次"（那时函数还
没返回），所以两者用不同的码区分。

**应答不解析。** 拿到的字节流原样返回，`main` 用 `printf("%s")` 打出来。状态行、
头部字段、`Content-Length`、chunked 解码一概不处理（第 8 节第 13 条）。

## 构建

```bash
cd src/http-client
make              # 静态库 bin/libhttpclient.a + 命令行 bin/http-client
make lib          # 只建库
make cli          # 只建命令行（链接 libhttpclient.a，不重编模块源码）
make test         # test_api + test_wire + test_fd + test_alloc + test_flags + test_idle
                  # + test_select + test_send
                  # （7 + 22 + 8 + 10 + 17 + 8 + 15 + 20 = 107 项，进程内，回环 TCP，
                  #   不出网；约 15 秒，时间都花在 test_idle / test_select / test_send
                  #   的按秒用例上）
make check        # tests/smoke.sh（5 项，命令行行为）
make sanitize     # ASan + UBSan 重建并跑 test + check，产物在 bin/sanitize/
make bench        # 暂无吞吐可量，打印原因
make clean
```

用法：

```bash
./bin/http-client example.com /
```

两个参数是主机名与 request-target（要带前导 `/`）。端口硬编码在
`src/httpclient.c` 的 `htons((uint16_t)80)` 里，改端口要改源码重编——这也是为什么
回环上的功能复验用的是一个只改了这一个常量的临时副本（第 5 节）。

**这里没有 feature test macro，与 dns-client 不同，是实测的结果。** 三种组合在
gcc 11.4.0 / glibc 2.35 上都是零警告：不给任何宏、只给 `-D_POSIX_C_SOURCE=200809L`、
给 `-D_DEFAULT_SOURCE`。原因是本模块真正用到的东西分两类：`select` / `fd_set` /
`struct timeval` 由 `<sys/select.h>` 提供（头文件体里无条件声明），
`gethostbyname` / `inet_addr` / `inet_ntoa` 在 glibc 的头文件里也是无条件声明的，
不受 `__USE_MISC` 控制。dns-client 那边必须给 `-D_DEFAULT_SOURCE`，是因为它用的
`random` / `srandom` / `bzero` 确实藏在 `__USE_MISC` 之后——**那条经验不能整体照搬**，
这次是编译一遍确认的，不是推断的。2026-12-10 加进来的 `http_set_nonblock` 只用到
`fcntl` / `F_GETFL` / `O_NONBLOCK`，`<fcntl.h>` 无条件提供，库这一侧仍然零宏。

**例外是三份测试二进制：`tests/test_idle.c`、`tests/test_select.c` 与
`tests/test_send.c`。** 它们要
`fork` / `waitpid` / `kill` / `nanosleep` / `clock_gettime` / `CLOCK_MONOTONIC` /
`alarm`，后两份另外还要 `sigaction` / `sigemptyset` / `setitimer` /
`struct itimerval`，全是 POSIX 接口，而 `-std=c11` 打开了 `__STRICT_ANSI__`、glibc
在严格模式下不给任何 `_POSIX_C_SOURCE`（实测：编译期 4 条 error，
`CLOCK_MONOTONIC` 未声明）。所以 `Makefile` 只给这三个目标加
`-D_POSIX_C_SOURCE=200809L`（`POSIX_CPPFLAGS`），不要挪进全局 `CPPFLAGS`——库本身
不需要它，加了只是掩盖"库里到底依赖什么"。

真正必须补的头文件只有一个：`<sys/select.h>`。原文只包了 `<sys/socket.h>`，
在 `-std=c11` 下 `fd_set` 直接是未知类型、`struct timeval` 的 storage size 未知，
这是编译错误而不是警告。

## 测试与验证

环境：内网 Ubuntu 22.04.5，Linux 6.8.0-149 / gcc 11.4.0 / 16 线程。下表是 2026-12-12
的复测结果；11-24 入库那次只有 `smoke.sh` 的 5 项，12-05 拆库后是 3 + 5 项，
12-06 是 25 项，12-07 是 29 项，12-08 是 37 项，12-09 是 47 项，12-10 是 72 项，
12-11 是 87 项，12-12 起是 107 项。
12-10 起的复测跑在 WSL2 里的同版本 Ubuntu 22.04（gcc 11.4.0 / 内核 6.18）——内网
服务器这几天 22 端口都是握手前就被对端关闭（`kex_exchange_identification:
Connection closed by remote host`），而 12-12 的直接原因是本机所在网段又变成了
`192.168.1.x`（服务器固定在 `192.168.31.191`，不同网段不可达）。11-27 记过同一处置
办法，WSL 是备用验证机，编译器版本与服务器一致。

| 项目 | 结果 |
|---|---|
| 默认构建 | 0 条警告（`-std=c11 -Wall -Wextra -Wconversion -O2 -g`） |
| 加严构建 | 0 条警告（在默认三项之上再加 `-Wsign-conversion -Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow -Wstrict-prototypes -Wmissing-prototypes`，合计十二个 `-W`） |
| `make test` | **107 项**，0 失败（`tests/test_api.c` 7 项 + `tests/test_wire.c` 22 项 + `tests/test_fd.c` 8 项 + `tests/test_alloc.c` 10 项 + `tests/test_flags.c` 17 项 + `tests/test_idle.c` 8 项 + `tests/test_select.c` 15 项 + `tests/test_send.c` 20 项，都只链接 `libhttpclient.a`） |
| `make check` | **5 项**，0 失败（`tests/smoke.sh`） |
| `make sanitize` | 0 条警告，107 + 5 项全过，无 ASan/UBSan 报告 |
| 库的符号 | `nm -g --defined-only bin/libhttpclient.a` 恰好七个 `T`：`http_host_to_ip` / `http_create_socket` / `http_set_nonblock` / `http_build_request` / `http_send_all` / `http_collect_response` / `http_send_request`；`nm -u` 里没有本模块自己的符号，也没有 `printf` |
| 变异检验（12-06） | 三处变异分别命中 2 / 5 / 崩溃：`cap` 边界 `>=` 改 `>` 命中 2 项，`*out_len` 除以 2 命中 5 项，去掉 `len < 0` 那条守卫则进程直接 abort（`free(): double free detected in tcache 2`，退出码 134） |
| 变异检验（12-07） | 三处 NULL 守卫逐个删掉，三处都被抓住，但**没有一条表现为 FAIL**：删 `http_send_request` 的 `ip` 守卫 → 退出码 134（`-1` 被当描述符送进 `FD_SET`，`1UL << (-1 % 64)` 是负移位，UBSan 报 `shift exponent -1 is negative`，fortify 版 `__chk_fail` 终止）；删 `http_create_socket` 的 `ip` 守卫 → 段错误（`inet_addr(NULL)`）；删 `http_host_to_ip` 的 `hostname` 守卫 → 段错误（`gethostbyname(NULL)` 在 glibc 内部解引用） |
| 变异检验（12-08） | 三处：删 `socket()` 的返回值检查 → `EMFILE` 那 1 项 FAIL（返回值分辨不出来，只有 errno 能）；删 `connect` 失败分支的 `close` → 2 项 FAIL（两处描述符计数）；删组合层的 `sockfd < 0` → 退出码 134，**不表现为 FAIL**（同 12-07 的 `FD_SET(-1)`） |
| 旧实现跑新用例（12-08） | 用改动之前的源码编出 `libhttpclient.a`，喂同一份 `test_fd.c`：`失败后描述符数不变` FAIL，第 4 项在 `FD_SET(-1, ...)` 上 `buffer overflow detected` 终止（退出码 134）——旧实现在这条路径上连"返回空串"都走不到 |
| 变异检验（12-09） | 三处：容量回退成 `malloc(sizeof(int))` → 2 项 FAIL（报出 `malloc(4)`）；容量 1 字节而初始化仍写 `sizeof(int)` → 编译期一条 `-Wstringop-overflow`（`memset` 写 4 字节到 1 字节的对象），运行期 fortify 的 `__memset_chk` 终止（退出码 134），ASan 报 `heap-buffer-overflow` `WRITE of size 4`；`realloc` 少算结尾 NUL → 1 项 FAIL（容量账面），ASan 在 `strncat` 报 `heap-buffer-overflow` |
| 旧实现跑新用例（12-09） | 同一份 `test_alloc.c` 喂改动之前的库：`初始分配恰好一次，请求 1 字节` 两项 FAIL。有意思的是 -O2 构建里报出的是 `calloc(4)` 而不是 `malloc(4)`——`malloc` + `memset(0)` 被 GCC 折成了 `calloc`，而 -O0 构建里是 `malloc(4)`（见第 7 节） |
| 旧实现跑新用例（12-10） | 用 `git show HEAD:src/http-client/src/httpclient.c` 编出的库：`test_idle` 3 项 FAIL（只收到 15 字节、内容不符、总耗时不到 5.2 秒）。`http_set_nonblock` 在旧库里不存在，所以另配一个"旧写法"的同名函数（`fcntl(fd, F_SETFL, O_NONBLOCK); return 0;`）再跑 `test_flags`：**6 项 FAIL**——socket 上的 `O_ASYNC`、普通文件上的 `O_APPEND` 各丢两项断言，另外 `http_set_nonblock(-1)` 与已关闭描述符返回 0 而不是 -1（旧写法没有 `F_GETFL`，没有"失败"这个出口） |
| 变异检验（12-10，四处） | ①`F_SETFL` 退回 `O_NONBLOCK` 的覆盖写法 → `test_flags` 4 项 FAIL，`test_idle` 全过（两条正交）；②`timeval` 挪回循环外、`fd_set` 仍每轮重建 → `test_idle` 3 项 FAIL；③重建 `fd_set` 时漏掉 `FD_SET` → `test_idle` 5 项 FAIL（集合为空，`select` 每轮都等到超时）；④`fd_set` 挪回循环外 → **0 项 FAIL**，这是预期：Linux 的 `select` 只保留仍就绪的位，而这条描述符每轮都就绪，旧写法在本模块里行为上不可分辨（见第 5 节末） |
| 旧实现跑新用例（12-11） | 同一个 `git show HEAD:…` 编出的库喂 `test_select.c`：**6 项 FAIL**——两组 EINTR 各丢"长度/内容/耗时"三项（第一组在 0.4 秒报失败，第二组把已收的 `abc` 丢掉了）。第三组（EBADF）在新旧实现上都通过：旧实现也是在 `recv` 上拿到 EBADF 才返回 -1，所以这一组钉的是契约，不是回归 |
| 旧实现 + 一次性信号 + 静默对端（12-11） | 一次性 0.5 秒 `SIGALRM`，对端静默 15 秒后关闭：旧实现阻塞在 `recv` 里，`timeout 9` 把它杀掉（退出码 124）——**空闲超时被完全绕过去了**；新实现 5.51 秒返回（0.5 秒信号 + 5 秒空闲），退出码 0。这是第 16 条最重的后果，比"返回码分不清"严重 |
| 变异检验（12-11，三处） | ①去掉 `if (errno == EINTR) continue;`（把 EINTR 当失败）→ 6 项 FAIL；②把它改成 `if (errno == EINTR) break;`（当收完）→ 6 项 FAIL；③把它改成 `continue;`（一律重来、不区分错误）→ **过程序被 `alarm` 杀掉，退出码 142，不表现为 FAIL**（EBADF 上无限重试）。第三处是 `alarm` 硬上限存在的理由 |
| 回环 200 次真实请求（12-08） | 临时副本把端口换成 8080、`python3 -m http.server` 当对端：描述符 **3 → 3**；改动之前同一脚本 **3 → 203**。ASan + `detect_leaks=1` 下同样 3 → 3、无报告 |
| 真实请求（回环） | 临时副本把端口从 80 改成 8080（其余逐字节相同）：假服务器收到的仍是 `GET /doc.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n\r\n`，回一份 `Content-Length: 5` 的应答，客户端原样取回 |
| 对端 RST（回环） | 同一条临时副本，假服务器 accept 后 `SO_LINGER(1,0)` 关闭：默认构建与 ASan 构建都以退出码 2 结束、stderr 一行说明，不再崩溃——11-24 在这一条上段错误 |
| 解析失败（真实域名） | `./bin/http-client nonexistent.invalid /`：12-07 之前退出码 139（ASan 报 `SEGV` 在 `inet_addr`），现在是退出码 2 加 stderr 一行，ASan 构建同样干净 |
| 变异检验（12-12，四处） | ①短写不续写（`sent += len`，等于旧的单次 `send` 语义）→ **9 项 FAIL**（字节数、校验和、超时那三组的全部断言，因为函数立刻返回）；②`select` 的 EINTR 当失败 → 2 项 FAIL；③预算每轮重新起算（`wait_ms = timeout_ms`）→ **退出码 142，不表现为 FAIL**（循环永不返回，被处理函数里那道 `_exit(142)` 兜住）；④`timeout_ms = 0` 当成立刻超时 → 2 项 FAIL |
| 旧实现跑新用例（12-12） | 做不了：改动之前的库里没有 `http_send_all`，`test_send` 链接期就缺符号。所以"旧行为"由变异 ① 表示——把第一笔写出的字节数当成全部，正是旧代码丢掉返回值之后的语义 |
| 整仓 `SKIP=mysql-client` | 构建 0 警告；`make test` **1581 项**、`make check` 123 项、`make sanitize` / `make bench` 全过（sanitize 下无 ASan/UBSan 报告） |

1581 是按各模块自报的汇总行（`检查项 N，失败 M` 与 `N 项检查，0 项失败` 两种格式）
相加得到的。**基数是同一天从 `git archive HEAD` 导出的改动前那棵树里跑出来的 1561**，
本模块 87 → 107 项（+20）正好对上。此前记在这里的 1024、1525 两个值都复现不出来
（1525 与实测差 4，差值来源未查清），所以这张表只写能在同一台机器上重算的数字：
先跑基线、再跑改后，两个数一起出现。1561 本身也是这么来的（12-10 的基线是 1521、
改后 1546；12-11 的基线正是 1546）。

这台机器上**外网 HTTP 不能用作证据**：DNS 走 Clash 的 fake-IP，`getent hosts
example.com` 得到 `198.18.0.190`，TCP 能建立但对端零字节返回，于是
`http_collect_response` 走 `select` 的 5 秒超时、拿到空串、驱动以退出码 0 结束。新旧实现在
这一点上完全相同（改动前后各跑一次，输出一致），所以它不是 12-08 引入的，
成功路径的实测一律放在回环上。

**这 107 项各自钉住什么。** `test_api` 七项：七个函数的签名契约（写进显式类型的
函数指针里，漂移就编不过；`http_build_request` / `http_collect_response` 是 12-07
补进来的，`http_set_nonblock` 是 12-10，`http_send_all` 是 12-12）、`localhost` 经
`/etc/hosts` 解析成 `127.0.0.1`、"两次调用共用一块静态缓冲区"（第 14 条的可观测
形式）、以及第 2 条的四项空输入（见下）。它是本模块唯一碰 NSS 的路径：glibc 的 NSS
顺序里 files 在 dns 之前，`localhost` 不会发出查询。

第 2 条那四项的输入各不相同，因为"NULL 不崩"和"解析失败不崩"是两件事：

- `http_host_to_ip(NULL)`、`http_create_socket(NULL)` 两项钉的是两个解引用点的守卫。
- `http_send_request("", "/")` 钉的是组合层：空串**而不是 NULL**，因为 NULL 会让
  `http_build_request` 自己的检查先返回 -1，这条路根本走不到连接那一步，用例会因为
  别的原因通过（12-07 的变异检验第一次就是这么假绿的）。12-08 起组合层判的是
  `http_create_socket` 的返回值，空串仍然经由"解析失败 → -1"走到那条判断上。
  空串在解析器里本地失败：实测 5 ms 返回 NULL、`h_errno = 3`，
  `strace -e trace=network` 里连一个 `AF_INET` socket 都没有。
- `http_send_request(NULL, "/")` 只钉"NULL 进、NULL 出、不崩"这条契约。12-07 时它
  明确不覆盖 `ip` 守卫（变异检验里删掉守卫这一项照样通过）；12-08 那处守卫换成了
  "看 `sockfd` 的返回值"，本项仍然只是契约断言，覆盖它的是 `test_fd` 那组。


`test_wire` 22 项分两组：

- **请求字节 12 项。** 两组输入（`/` 与 `/doc.txt?x=1`）逐字节比对手写的期望值，
  含结尾 NUL——这钉住三件事：`Host` 字段在、`Connection: close` 后面的三个 CRLF
  一个不多一个不少、resource 原样拼进去不做转义。容量边界四项：`cap` 等于
  字节数 + 1 时恰好装下、等于字节数时返回 -1、失败时 `out` 的首字节与末字节仍是
  哨兵、`cap = 0` 返回 -1。空指针三项（`out` / `hostname` / `resource`）。
  最后一对是第 3 条的正反例：5000 字符的主机名装不进 4096 要返回 -1，
  而 4000 字符装得下且仍以两个 CRLF 收尾——只有前一项时，"永远返回 -1"同样通过。
- **收尾行为 10 项。** 全部在回环上自建一对已连上的 TCP 描述符（`socket` / `bind` /
  `listen` / `connect` / `accept`，全在本进程内，不 fork、不起线程、不出网）：
  一份完整应答（状态行 + `Content-Length` + 正文）逐字节相同；对端一个字节不发就
  关闭时返回 0 与空串；12288 字节分三轮以上收完（钉 `realloc` + `strncat` 的追加
  循环，单轮就收完的用例对这段是盲的）；对端 RST 时返回 -1 且出参置空（第 4 条）。

`test_fd` 8 项（12-08 新增），观测手段只有一个：`/proc/self/fd` 的条目数。它是
Linux 专有的，比"读一遍源码，我记得关了"可靠——每次构建都重跑一次。

- **不可达地址 `255.255.255.255`**（`connect` 立刻以 ENETUNREACH 失败，实测 0 ms）
  五项：返回 -1、`errno` 属于网络类错误、失败后描述符数不变、`http_send_request`
  返回 NULL、它之后描述符数仍不变。为什么不换成 `127.0.0.1`：那会变成"依赖这台机器
  80 端口上没有监听"，有监听就连上了，同一份用例在不同机器上结论不同。
- **描述符耗尽**三项：把 `RLIMIT_NOFILE` 软上限压到 64，再开满 `/dev/null`，
  `socket()` 必然以 EMFILE 失败。钉的是 `errno == EMFILE`——修复前这里是 EBADF，
  因为 -1 进了 `connect`；返回值同样是 -1，只有 errno 能区分。第三项是夹具自检：
  恢复上限后还能打开描述符，避免"用完没恢复"把后续任何一项都变成 EMFILE 失败。

`test_alloc` 10 项（12-09 新增），观测手段是链接期符号替换：构建时给
`-Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc`，`libhttpclient.a` 对这三个
符号的未定义引用就绕到 `tests/test_alloc.c` 的 `__wrap_*`，由它们记下请求字节数再转给
`__real_*`。它回答的是"向分配器要了多少字节"，这是第 5 条唯一的观测面。

- **空应答四项**：对端一个字节不发就关闭，`recv` 第一次就返回 0，循环一次都不进——
  这是唯一能把"初始分配"单独隔出来的输入（有一次 `realloc`，账就混了）。断言返回 0、
  空串、**初始分配恰好一次且请求 1 字节**（第 5 条的靶子）、没有 `realloc`。
- **12288 字节六项**：同一份输入换成三轮以上收完。断言内容回归、初始分配 1 字节、
  `realloc` 至少三次、请求量**严格递增**、**最后一笔恰好是最终长度 + 1**、没有任何
  一笔超过最终长度 + 1。后两条是"容量账面"：漏算结尾 NUL 或预留空洞都会让它 FAIL。
  这一组在修第 5 条之前之后都成立，它防的是以后改成 2 倍增长时把某个 `+1` 丢掉——
  那时内容比对可能仍然通过，只有账面这一项会响。

`test_flags` 17 项（12-10 新增），钉的是"F_SETFL 是覆盖还是按位或"。三类描述符：

- **socketpair 上先置 `O_ASYNC`**（8 项）：这条走内核里 socket 自己的 `F_SETFL`
  路径（`sock_fcntl`）。断言 `http_set_nonblock` 返回 0、`O_NONBLOCK` 已置位、
  `O_ASYNC` 仍在、标志字恰好等于 `before | O_NONBLOCK`（同时管住"多设一位"与
  "少一位"）、重复调用幂等。`O_ASYNC` 不需要 `F_SETOWN`——没有 owner 时内核不投递
  任何信号，它在这里只是"一个会被旧写法清掉的位"。
- **以 `O_APPEND` 打开的普通文件**（4 项）：走通用的 `setfl()` 路径，是"覆盖标志字"
  在另一个子系统里的独立实现。断言 `O_APPEND` 没被抹掉、`O_NONBLOCK` 已置位、
  标志字恰好是 `before | O_NONBLOCK`。
- **失败路径**（5 项）：`-1` 与"已关闭的描述符"都必须返回 -1 且 `errno == EBADF`。
  这一条防的是"`F_GETFL` 失败之后把 -1 当标志字写回去"——`fcntl(fd, F_SETFL,
  -1 | O_NONBLOCK)` 会成功，一个全 1 的标志字也能写进去，于是失败被抹成成功。
  旧写法这正是它的行为（对照见上表）。

`test_idle` 8 项（12-10 新增），钉 5 秒的含义。它是唯一用 `fork` 的测试二进制：
`http_collect_response` 会阻塞，要"对端在另一时刻写字节"就得有第二个执行体。
子进程只做三件事——关掉自己那份客户端描述符、按节奏写、`_exit`（不走 `exit`，
不刷父进程那一侧的缓冲，也不跑 sanitizer 的退出钩子）。

- **分四块送、间隔 1.8 秒**（5 项）：子进程正常退出、长度 20、内容与顺序逐字节
  相同、总耗时 ≥ 5.2 秒（越过旧实现的 5 秒硬顶）、总耗时 < 10 秒（没有失控）。
  "长度 20"与"≥ 5.2 秒"必须成对：只看长度的话，"把超时取消掉"也能通过；
  只看耗时的话，"睡满 5.4 秒再返回空串"也能通过。
- **对端送一块后静默、不关闭**（3 项）：返回 0、长度 5、总耗时落在 4.9 ~ 8.0 秒。
  没有这一项，"每轮重建 timeval"可以退化成"永不超时"，上面那一组照样通过。
  收拾子进程用 `SIGKILL` + `waitpid`；子进程自己也只睡 15 秒就退出，
  万一本进程被 `alarm(30)` 杀掉也不会留下一个永久挂着的进程。

`test_select` 15 项（12-11 新增），钉第 16 条。三组，前两组各自要一个能在"`select`
正阻塞时"把信号送进来的角色，所以也 `fork`：

- **EINTR 之后必须继续收**（6 项）：子进程睡 1 秒后写 5 字节再关闭；父进程装一个
  没有 `SA_RESTART` 的 `SIGALRM` 处理函数（`sa_flags = 0`——给了 `SA_RESTART`
  内核会自己重启 `select`，本进程连 EINTR 都拿不到，这一组会变成"什么都没测"），
  挂 200 ms 重复定时器。断言：对端正常退出、调用期间至少被打断一次（夹具自检）、
  返回 0 且长度 5、内容逐字节相同、耗时 ≥ 0.9 秒（旧实现在 0.4 秒就报失败）、
  耗时 < 10 秒。
- **前缀不许丢**（4 项）：同一条连接先送 `abc`、静默 0.9 秒、再送 `def` 并关闭；
  客户端描述符设成 `O_NONBLOCK`（`http_create_socket` 交出来的真实形态），定时器
  在静默期打断。进调用前先 `msleep(100)`，保证第一轮 `select` 一定看得见 `abc`——
  少了这一步，第一次信号可能落在"一个字节都没收到"的时候，这一组就退化成第一组，
  而"前缀被丢弃"根本没被踩到。断言最终内容是 `abcdef`。**起点（`clock_gettime`）
  取在那次 `msleep(100)` 之前**：取在之后的话，期望耗时正好是"静默期减去 100 ms"，
  与 0.6 秒的阈值没有余量，并发负载下会闪失败（12-12 撞到过一次，见第 7 节）。
- **真出错返回 -1**（5 项）：拿一个刚关闭的 `/dev/null` 描述符进来，`select` 以
  EBADF 失败。调用前用 `fcntl(F_GETFD)` 自检"这个编号此刻确实是关的"。断言返回
  -1、出参置空、`errno == EBADF`。**这一组在新旧实现上都通过**（旧实现也是在
  `recv` 上拿到 EBADF 才返回 -1），它钉操作契约，回归由前两组钉。

`test_send` 20 项（12-12 新增），钉第 11 条。核心是**把"一次写不完"变成必然**：
两端各把内核缓冲压到 4 KiB（`SO_SNDBUF` / `SO_RCVBUF`），再写 64 KiB——一次
`send` 在物理上不可能完成，循环必须转过十几圈。五组：

- **短写靶子自检**（2 项）：同一份配置下裸调一次 `send`，断言 `n > 0` 且
  `n < 64 KiB`。没有这一项，后面几组可能在"其实一次就写完了"的机器上通过。
  两项分开断言是因为 `n == -1`（EAGAIN）也说明"没写完"，却看不出"短写"这个形态。
- **64 KiB 全部送达**（5 项）：`fork` 一个读端子进程（它必须同时读——父进程会在
  "等可写"上停住，而那正是被测行为），父进程用 5000 ms 预算写完；子进程把收到的
  字节数与 FNV-1a 校验和通过管道交回。断言返回 0、子进程正常退出、收到了报告、
  字节数等于 65536、校验和相等。
- **预算为 0 = 不设上限**（3 项）：读端子进程晚 300 ms 才开始读，父进程传
  `timeout_ms = 0`，期间在 `select` 里无限等可写。这一项钉的是那个分支：把
  `<= 0` 也当成"立刻超时"照样能过上一组。
- **对端不读：按预算失败**（3 项）：同进程里那个 `accept` 出来的描述符一个字节都不
  读，预算 300 ms。断言返回 -1、`errno == ETIMEDOUT`、耗时落在 0.25 ~ 1.5 秒。
- **预算不被 EINTR 延长**（4 项）：挂一个没有 `SA_RESTART` 的 60 ms 重复 `SIGALRM`，
  预算 600 ms。断言至少被打断一次（夹具自检）、仍然按预算失败、耗时 ≥ 0.55 秒
  （没有在第一次信号就报错）、< 1.6 秒（预算没有被信号一次次重置）。
- **入参边界**（3 项）：`len == 0` 返回 0 且不碰描述符、`buf == NULL` 而 `len > 0`
  返回 -1、`fd = -1` 时返回 -1 且 `errno == EBADF`（这个码是内核给的，不是本函数
  编的）。

**仍然钉不住的是什么。** 五条：①**真实请求路径上的短写**——`http_send_request` 的
请求只有几十字节，要让它短写就得把发送缓冲压到比请求还小，那已经不是同一份代码的
常规形态；`test_send` 验的是"循环本身正确"，请求路径的正确性来自"它现在走这条循环"
这一事实，不能声称端到端验过短写；②`connect` 无超时（第 9 条）——断言它要等两三
分钟；③**收到一半再收到 EBADF**（第 16 条的一半）——要把描述符从另一个执行体
关掉，而"关掉一个正被 `select` 盯着的描述符"在 POSIX 里未规定（编号可能立即被复用），
写出来的用例会时绿时红；④**成功路径的 `close`**（第 10 条的
另一半）——它需要真正连上 80 端口，而端口硬编码在 `src/httpclient.c` 里（第 12 条），
`make test` 里没有可替换的靶子。这一条用临时副本 + 回环假服务器跑了 200 次
（描述符 3 → 3，改动前 3 → 203），记在表里，但不挂进 `make test`：那需要改源码里的
一个常量。⑤**`fd_set` 不重建**（第 8 条）**在 Linux 上根本没有行为观测面**——
`select` 返回后只保留仍就绪的位，而这个描述符每轮都就绪，于是旧写法与正确写法
行为一致。它的证据只有两条：代码形态，以及"重建时漏掉 `FD_SET`"那处变异让
`test_idle` 5 项 FAIL（说明用例确实在读这个集合）。这几条只记在已知局限里，
不假装测过。

下面两条是 2026-11-24 入库时复现的，也是 `/tmp` 里的临时副本，仓库源码没改；
文件路径与行号是当时的（那个文件 12-05 已拆成 `src/httpclient.c`）。**两条现在都已修**：

**一、域名解析失败时直接段错误。** 把主机名换成一个不存在的域名，`gethostbyname`
返回 NULL，`http_create_socket` 拿这个 NULL 去喂 `inet_addr`：

```
$ ./bin/sanitize/http-client nonexistent.invalid /
AddressSanitizer: SEGV on unknown address 0x000000000000
    #0 (/lib/x86_64-linux-gnu/libc.so.6+0x147cad)
    #1 inet_addr
    #2 http_create_socket src/httpclient.c:92
    #3 http_send_request  src/httpclient.c:212
```

对应第 8 节第 2 条。`inet_addr`（POSIX 对 `inet_addr` 的说明、glibc 的实现）要求
参数是有效的以 NUL 结尾的字符串，传 NULL 是未定义行为，实际落在 `strtoul` 里解引用
空指针。上面这份 trace 是 2026-12-07 动手之前又跑了一遍的（源文件已改名，
`bin/sanitize/` 下那份构建里没有 `-U_FORTIFY_SOURCE`，行号与 11-24 不同）。

**这条 12-07 已修。** 同一条命令现在以退出码 2 结束，ASan 构建同样干净：

```
$ ./bin/http-client nonexistent.invalid / ; echo $?
http-client: 请求失败（域名解析、连接、缓冲区或对端异常）      # stderr
2
```

修法是三处守卫，各自钉在"空指针会被解引用"的那个函数入口上，理由与验法见第 7 节
12-07 那一条。另外两处也实测过：`gethostbyname(NULL)` 在 glibc 2.35 上直接
SIGSEGV（一个 3 行 stub，退出码 139），所以 `http_host_to_ip` 那个 NULL 检查不是
防御性装饰，去掉它用例立刻以崩溃告终。

**二、对端用 RST 断开时也段错误，而且机制完全不同。** 用一个 accept 之后立刻
`SO_LINGER(1,0)` 关闭的假服务器，让 `recv` 返回 -1 / ECONNRESET 而不是 0：

```
runtime error: null pointer passed as argument 1, which is declared to never be null
AddressSanitizer: SEGV on unknown address 0x000000000000
    #2 strncat
    #3 http_send_request /tmp/hc8080.c:149
```

链条是：`len == -1` → `realloc(result, strlen + (size_t)(-1) + 1)` = `realloc(result, 0)`
→ glibc 释放并返回 NULL → `strncat(NULL, buffer, SIZE_MAX)`。对应第 8 节第 4 条，
这是入库时全篇最严重的一处。

**这条 12-06 已修。** 同一台假服务器、同一条路径现在以退出码 2 结束：

```
$ ./bin/http-client localhost /doc.txt          # 对端 accept 后 SO_LINGER(1,0) 关闭
http-client: 请求失败（域名解析、连接、缓冲区或对端异常）      # stderr
$ echo $?
2
```

ASan 构建下同一条命令同样是 2，没有报告；`tests/test_wire.c` 里那两项
（`对端 RST：返回 -1`、`出参置 NULL`）随 `make test` 每次都跑。修法与为什么现在能修，
见第 7 节 12-06 那一条。

## 性能

没有测量，现阶段也不该测。单次请求的墙钟时间由两段构成：DNS 解析与 TCP 握手
往返（都是到对端的 RTT），加上对端生成应答的时间；程序自身的开销只是几次
`memcpy` 与 `realloc`，量它得到的是网络噪声。

可以从代码直接读出的复杂度倒是有意义的一处：**收应答是 O(n²)**。
每一轮循环都做 `strlen(result)`（从头扫一遍已收的字节）和
`strncat(result, ...)`（为了找结尾再从头部扫一遍），再加一次 `realloc`。
一个 1 MiB 的应答按 4096 字节分块是 256 轮，累计扫描量约
`256 × 1 MiB / 2 ≈ 128 MiB`。这个量级无关痛痒，但它是"边收边拼字符串"这种写法的
固有代价：正确做法是维护 `(buf, len, cap)` 三元组，追加时只写 `buf + len`，
扩容按 2 倍增长。12-06 拆出 `http_collect_response` 之后这个函数已经能被直接调用，
但可量的对象还不是它现在的样子——要量"追加 n 字节一共拷贝了多少字节"，得先换成
三元组，否则量出来的只是"O(n²) 现在有多慢"，与改完之后的数字不可比。
`make bench` 目前只打印这段原因，不留空目标，也不假装量过。

## 实现记录

### 2026-12-12 关掉第 11 条：写出阶段循环到写完（第二阶段第 8 天，窗口收尾）

一行改成二十几行。原来那句是：

```c
send(sockfd, buffer, (size_t)n, 0);
```

`send` 成功时返回**实际写出的字节数**（POSIX 对 `send` 的规定），它允许短写：
返回值小于请求长度，剩下的字节没有进内核。丢掉返回值等于把后半截请求扔了。

**为什么"回环上测不出来"不能当成"不会发生"。** 请求只有几十字节，而 `send` 的
一次拷贝量受发送缓冲限制（默认 16 KiB 量级），所以原来那条路径确实几乎不会短写。
但"几乎不会"是这台机器这个时刻的参数，不是契约：对端窗口被压小、请求被拼到接近
4096 字节、或者内核缓冲被别的连接挤占，都会让它发生。判断一条缺陷该不该修，判据是
"违反契约之后后果有多重、调用方能不能发现"，不是"我在本机见没见过"。

**修法为什么要连等待一起做。** 描述符是 `O_NONBLOCK` 的（`http_set_nonblock`，
12-10），缓冲满之后 `send` 不再阻塞，而是返回 -1 并置 `EAGAIN`。所以"循环到写完"
必然包含"等可写"：只加 `while` 不加 `select`，遇到 `EAGAIN` 就只能报失败，短写
从"丢字节"变成"整个请求失败"，仍然是错的。

```c
while (sent < len) {
	ssize_t n = send(fd, p + sent, len - sent, 0);
	if (n > 0) { sent += (size_t)n; continue; }
	if (n < 0 && errno == EINTR) continue;
	if (n == 0) return -1;
	if (!(errno == EAGAIN || errno == EWOULDBLOCK)) return -1;

	int wait_ms = bounded ? ms_left(&deadline) : -1;
	if (bounded && wait_ms <= 0) { errno = ETIMEDOUT; return -1; }

	fd_set wset; FD_ZERO(&wset); FD_SET(fd, &wset);
	struct timeval tv; struct timeval *ptv = NULL;
	if (wait_ms > 0) { tv.tv_sec = wait_ms / 1000; tv.tv_usec = (wait_ms % 1000) * 1000; ptv = &tv; }

	int rc = select(fd + 1, NULL, &wset, NULL, ptv);
	if (rc < 0) { if (errno == EINTR) continue; return -1; }
	if (rc == 0) { errno = ETIMEDOUT; return -1; }
}
```

三处决定值得单独说：

- **预算按绝对截止时刻算，不按每轮重置。** 用 `timespec_get(&ts, TIME_UTC)`
  （C11 7.27.2.5）取起始时间，加 `timeout_ms` 得到截止时刻，每轮用"剩余量"设
  `timeval`。用 `CLOCK_MONOTONIC` 更合适，但它要 `-D_POSIX_C_SOURCE`，而库这一侧
  从 11-24 起就是零宏（第 4 节）；`TIME_UTC` 的代价是 NTP 跳变会让差值失真，而这里
  的预算只有几秒、只用来给"对端一直不收"设上界，跳变影响的是"多等或少等一会儿"。
- **`EINTR` 不重置预算**，所以一个 60 ms 的重复定时器不能把 600 ms 变成无限长。
  这与收应答那边"EINTR 不消耗空闲预算"是同一个判断，只是那边的预算是每轮的。
- **预算耗尽报 `ETIMEDOUT`，不报 `EAGAIN`。** `send` 本身没有超时概念；出口上的
  `EAGAIN` 不可能表示"暂时没空间，你再调一次"（那时函数还没返回），所以两个含义
  用两个码分开。

**用例：`tests/test_send.c` 20 项**（设计见第 5 节）。靶子必须先造出来：两端缓冲
压到 4 KiB、写 64 KiB，"一次写不完"才是必然的。第一组就断言这件事（`0 < n < 64 KiB`），
它是后面所有断言的前提——没有它，机器参数一变，整组会在"其实一次就写完了"的情况下
全绿。

**验证。**

- 默认 / 加严（十二个 `-W`）各 0 警告；`make test` **107 项**（7 + 22 + 8 + 10 +
  17 + 8 + 15 + 20）0 失败；`make check` 5 项；`make sanitize` 107 + 5 项无
  ASan/UBSan 报告；`nm -g --defined-only` 从六个 `T` 变成**七个**（新增
  `http_send_all`），`nm -u` 里仍没有 `printf`。
- 变异四处：①短写不续写（`sent += len`，等于旧的单次 `send` 语义）→ **9 项 FAIL**；
  ②`select` 的 EINTR 当失败 → 2 项 FAIL；③预算每轮重新起算 → **退出码 142，
  不表现为 FAIL**；④`timeout_ms = 0` 当成立刻超时 → 2 项 FAIL。
- 整仓 `SKIP=mysql-client`：基线（同一天从 `git archive HEAD` 导出的改动前那棵树）
  **1561 → 1581** 项（+20 正好是本模块新增的），构建 0 警告，check 123 项、
  sanitize、bench 全过。

**这一天暴露的两件事，都不是被测代码的问题。**

- **变异脚本自己会骗人，第二次踩。** 第一版把 m1 的 `sed` 模式写成单行，而源码早就
  是多行；m2 的 `awk` 要找两处 `if (errno == EINTR) continue;`（实际只有一处，另一处
  带 `n < 0 &&` 前缀），`awk` 提前退出，文件根本没被改动。于是两份"变异"跑的都是
  未改动的二进制，日志 20 项全过——**看起来是"用例抓不住变异"，其实是"变异没发生"**。
  现在脚本里加了一道 `cmp`：变异之后必须与原文不同，否则直接退出。12-04 记过同一个
  坑（`set -e` 让后面几条变异根本没建目录），这次是模式匹配失败，判据相同：
  **变异检验的第一步是证明变异真的发生了。**
- **`alarm` 会被 `setitimer` 顶掉。** `main` 里挂的 `alarm(20)` 是"坏实现不许挂住
  `make test`"的兜底，而信号那一组用 `setitimer(ITIMER_REAL)` 装了一个 60 ms 的重复
  定时器——它替换掉了前者。变异 ③（预算被重置、循环永不返回）于是让整个 `make test`
  挂住，第一次跑变异脚本时卡了 8 分钟才发现。兜底只能放进处理函数里：数到第 41 次
  `_exit(142)`（`_exit` 是 POSIX 列出的异步信号安全函数之一）。这才是变异 ③
  "退出码 142 而不是 FAIL"那句话成立的实际原因。
- **顺带修掉一条既有用例的零余量断言。** 复验时这台机器上另有一份整仓 `sanitize`
  在并发跑，`test_select` 的"耗时越过静默期（>= 0.6 秒）"失败了一次。原因不是被测
  代码：那一组的起点（`clock_gettime`）取在 `msleep(100)` 之后，期望耗时正好是
  "静默期 0.7 秒减去 100 ms"= 0.6 秒，与阈值相等，负载让那次等待多睡 50 ms 就跌破。
  改法是"起点挪到等待之前 + 静默期 0.7 → 0.9 秒"，两项一起给出 300 ms 余量，方向
  也是对的：负载只会让耗时变大。第二次证据更硬：**改动前的基线树**（`git archive
  HEAD` 导出）在同一次并发负载下以同一项失败，`make test` 停在 1075 项、退出码 2——
  这条断言本来就没有余量，不是今天引入的。**断言用"约等于"的地方必须有余量，而这个
  余量要用最坏情况（机器被别的构建占满）来定，不是用空载时的实测值加点数。**

### 2026-12-11 关掉第 16 条：`select` 的 -1 有自己的出口（第二阶段第 7 天）

**先说更正。** 12-06 记这条时写的是"`selection == -1` 时同样 `break`"。这是错的：
`-1` 在 C 里是真值，`!(-1)` 是 0，所以 `select` 出错**不会** break，而是掉进下面
那次 `recv`。真正的毛病是"出错"被当成"可读"，兜底全靠 `recv` 跟着失败——而它对
EINTR 是错的。

后果分两种，都实测过：

| 描述符形态 | 旧实现走到哪 | 结果 |
|---|---|---|
| 阻塞（测试里自建的回环连接） | `select` -1 → `recv` 卡住等数据 | **空闲超时被完全绕过**。一次性 0.5 秒信号 + 对端静默 15 秒：旧实现 9 秒都没返回，`timeout 9` 杀掉（退出码 124）；新实现 5.51 秒返回 |
| 非阻塞（`http_create_socket` 交出来的形态） | `select` -1 → `recv` 立刻 EAGAIN → `len < 0` | **已收的字节被 `free` 掉**，整个调用报 -1。实测：先收 `abc`、静默期被打断，最终只拿到 -1，`abc` 没了 |

第一种比"返回码分不清"严重得多：一个信号就能让 5 秒空闲超时失效，对端不发数据
时进程永久阻塞。

**修法：三路分支，一行判断拆成三行。**

```c
if (selection < 0) {
	if (errno == EINTR) continue;

	int saved = errno;
	free(result);
	errno = saved;
	return -1;
}

if (selection == 0) break;              /* 空闲超时：按"收完了"返回 */
if (!FD_ISSET(fd, &fdread)) break;      /* 集合里没有它，本轮无数据 */
```

- **EINTR 重来一轮**，依据是 POSIX 对 `select` 的错误条件：EINTR 表示"被信号处理
  函数打断"，数据状态没有任何变化，可移植的做法就是重试。重来不需要额外清理——
  `fd_set` 与 `timeval` 在循环头重建（12-10 才做的），`result` 里的前缀仍然有效。
- **其余 errno 真出错**：释放前缀、返回 -1、出参保持入口处置的 NULL / 0。`errno`
  先存再 `free` 再写回——`free` 不保证不动 `errno`，而"为什么失败"是调用方唯一的
  线索。
- **EINTR 不消耗空闲预算**（写进 `httpclient.h`）：信号不是数据，把它算进"相邻两次
  数据之间的间隔"会让一个定时器把超时无限往后推。代价是信号不断时总时长同样没有
  上界——与"空闲超时"这个语义本身一致。

**用例：`tests/test_select.c` 15 项**（设计见第 5 节）。三组的分工不是"多写几个
断言"，而是三种不同的观测面：被打断后还能不能收全（长度/内容/耗时）、打断之前收到
的前缀还在不在（`abcdef`）、真出错返回什么（-1 + 出参清空 + errno）。第三组在新旧
实现上都通过，这一点写在文件头里——它钉契约，不冒充回归。

**12-12 补记**：第二组的时长断言当时没有余量——起点取在 `msleep(100)` 之后，期望
耗时正好等于阈值 0.6 秒，机器被别的构建占满时失败过一次。起点已挪到那次等待之前、
静默期由 0.7 秒加长到 0.9 秒，最坏情况的算法见 12-12 那条。上面这段记的是当天的
设计，不改写。

**验证。**

- 默认与加严（十二个 `-W`）构建各 0 警告；`make test` **87 项**（7 + 22 + 8 + 10 +
  17 + 8 + 15）0 失败；`make check` 5 项；`make sanitize` 87 + 5 项无报告；
  `nm -g --defined-only` 仍是六个 `T`（没有新增公开符号）。
- 旧实现（`git show HEAD:…` 编出的库）跑同一份 `test_select.c`：**6 项 FAIL**。
- 变异三处：去掉 EINTR 分支 → 6 项 FAIL；把 `continue` 改成 `break` → 6 项 FAIL；
  把分支改成"一律重来"（`continue` 不看 errno）→ 进程被 `alarm` 杀掉、退出码 142，
  **不表现为 FAIL**。第三处正是 `alarm` 硬上限存在的原因。
- 整仓 `SKIP=mysql-client`：基线（同一天导出的 HEAD 树）**1546** → **1561** 项，
  构建 0 警告，check / sanitize / bench 全过。

### 2026-12-10 关掉第 6、7、8 条：标志字不再被覆盖，`select` 的等待状态每轮重建（第二阶段第 6 天）

三条都在"连接之后、读之前"这一小段里，但性质完全不同：第 6 条是 `fcntl` 的调用形式
错，第 7 条是把"返回后未指定"的参数当输入复用，第 8 条同一个毛病换到 `fd_set` 上。
一天做完的理由不是它们相似，而是**第 6 条需要一次接口调整、第 7、8 条共享同一段
循环头**——分开做会在同一处代码上改两遍。

**第 6 条。** 原来那一行是 `fcntl(sockfd, F_SETFL, O_NONBLOCK)`。POSIX 对 F_SETFL 的
规定是把文件状态标志**设为**第三个参数的值（`fcntl` 的规范：数值被"set to the value
of the third argument"），不是按位或，于是此前生效的 `O_ASYNC`、`O_DIRECT` 等位会被
清掉。修法是先 `F_GETFL` 取回现有标志字、按位或上 `O_NONBLOCK` 再写回，并把这一步
提成公开函数 `http_set_nonblock(int fd)`；`http_create_socket` 改为调用它，失败时
关描述符、保存并写回 `errno`（与 `connect` 失败那条出口同形）。顺带关掉的是同一行上
的第二个问题：`fcntl` 的返回值原来被丢掉，设不成非阻塞时调用方拿到的是一个"连着但
仍然阻塞"的描述符。

为什么必须提成函数：**覆盖与按位或在"刚建的 socket"上结果一模一样**。探针实测
（glibc 2.35 / Linux 6.18）——新 socket 的 `F_GETFL` 是 `0x2`，旧写法之后 `0x802`，
新写法之后也是 `0x802`，一位不差。观测面为零的缺陷，只有把描述符经手一次才能验：
`test_flags` 先给 socketpair 置 `O_ASYNC`（旧写法抹成 `0x802`）、再拿一个以
`O_APPEND` 打开的普通文件（旧写法把 `0x8402` 抹成 `0x8802`），两个子系统各一条路径，
都要保住原来的位。

**第 7、8 条。** `fd_set` 与 `timeval` 的声明与初始化都挪进了 `while` 循环里。
`fd_set` 这一条在 Linux 上没有行为差别（`select` 只保留仍就绪的位，而这条描述符
每轮都就绪），只能靠变异检验间接证明用例在读它：把 `FD_SET` 从重建里删掉，
`test_idle` 立刻 5 项 FAIL。`timeval` 这一条有真差别：Linux 会把 `timeval` 改写成
剩余时间（`select(2)` 的 BUGS 一节写明了），复用之后第二轮只剩下"5 秒减去上一轮"，
几轮归零、退化成纯轮询。修完 5 秒的含义从"整次调用的总预算"变成"相邻两次数据之间
最长等多久"——这是一次语义变化，所以写进头文件与第 3 节，并用 `test_idle` 的两组
用例把两半都钉住（慢速分块必须收全、对端静默必须在 5 秒附近返回）。

**这一天没做第 16 条。** `select` 返回 -1 仍与返回 0 走同一条路。它需要一份"让
`select` 出错"的输入，而最容易构造的那种（把描述符关掉）会把"读失败"和"读完"
混在同一份证据里，比第 4 条的 RST 难造得多，排到 12-11。

验证：

- 默认与加严（十二个 `-W`）构建各 0 警告；`make test` 72 项（7 + 22 + 8 + 10 + 17 + 8）
  0 失败；`make check` 5 项；`make sanitize` 72 + 5 项无 ASan/UBSan 报告；
  `nm -g --defined-only` 恰好六个 `T`。
- 旧实现对照（`git show HEAD:…httpclient.c` 编出的库）：`test_idle` 3 项 FAIL
  （15 字节 / 内容不符 / 耗时 5.0 秒），`test_flags` 配一个"旧写法"的同名函数后
  6 项 FAIL。
- 变异四处：覆盖写法回退 → 4 项 FAIL；`timeval` 挪出循环 → 3 项 FAIL；
  重建里漏 `FD_SET` → 5 项 FAIL；`fd_set` 挪出循环 → 0 项 FAIL（预期，见上）。
- 整仓 `SKIP=mysql-client`：基线（同一天导出的 HEAD 树）1521 → **1546** 项，
  构建 0 警告，check / sanitize / bench 全过。

### 2026-12-09 关掉第 5 条：初始分配的容量与它的用途对齐（第二阶段第 5 天）

两行，但必须当一处改：

```c
char *result = malloc(1);
if (result == NULL) return -1;
result[0] = '\0';
```

原来那两行是 `malloc(sizeof(int))` 与 `memset(result, 0, sizeof(int))`：容量与初始化
都按 `int` 的宽度算，而用途只是"存一个空字符串"（含结尾 NUL 的 1 字节）。两处数字
一致，所以编译器没有任何意见；一个 `int` 与本模块的容量需求又没有关系（C11 6.2.5p5：
`int` 的大小由实现定义），于是"够用"这件事依赖 ABI 的巧合而不是代码里的不变量。

**为什么不能只改一处。** 两个方向都实测过（第 5 节的变异检验）：

- 只把容量改成 1 字节、初始化仍写 `sizeof(int)`：编译期就有
  `-Wstringop-overflow`（"`memset` writing 4 bytes into a region of size 1"，
  目标对象的大小来自 `malloc` 的 `alloc_size` 属性），运行期 fortify 的
  `__memset_chk` 直接终止（退出码 134），ASan 报 `heap-buffer-overflow`、
  `WRITE of size 4`。关掉 fortify 之后两种构建都静默通过——那条 `4` 字节的写
  落在 glibc 最小 chunk 的可用空间里，谁也看不见。
- 只把初始化改成 `result[0] = '\0'`、容量仍是 `sizeof(int)`：不崩、不报警告、
  内容正确，**只有**观测分配请求的手段才看得见 `malloc(4)`。这就是这一条的靶子。

**观测面为什么只有"向分配器要了多少字节"。** 空串的内容就是一个 NUL，
返回值是 `0`，描述符数与它无关：三种现成的观测手段在这条上全是盲的。所以新建
`tests/test_alloc.c`，用链接期符号替换（GNU ld 的 `--wrap`）记下请求字节数：
被链接目标文件对 `malloc` / `calloc` / `realloc` 的未定义引用改指 `__wrap_*`，
再由它们转给 `__real_*`。contact-list 早就在用同一手段做分配失败注入，这里只是
换了个用途——从一个"让它失败"变成"看它要多少"。

**为什么连 `calloc` 一起拦——这一天的意外发现。** 第一次只拦 `malloc` 与 `realloc`，
拿改动之前的库跑，日志里显示"初始分配 0 次"：一次 `malloc` 都没有。原因不是没分配，
而是 `malloc(n)` 紧跟 `memset(p, 0, n)` 这个组合在 -O2 下被 GCC 折成了
`calloc(1, n)`（`-foptimize-strlen` 带的变换，-O1 起默认开）。两处实测：

```
$ cc -std=c11 -O2 -Iinclude -c src/httpclient.c -o old.o
$ nm -u old.o | grep -E "malloc|calloc|memset"
                 U calloc                     ← 没有 malloc、没有 memset

$ cc -std=c11 -O2 -fno-optimize-strlen -Iinclude -c src/httpclient.c -o old_nostrlen.o
$ nm -u old_nostrlen.o | grep -E "malloc|calloc|memset"
                 U malloc                     ← 加回 malloc，calloc 消失
```

于是同一份用例在 -O2 下读到 `calloc(4)`、在 -O0 下读到 `malloc(4)`，两条都是 FAIL，
但报出来的"函数名"不同。**拦一个符号就以为观测面完整，是这一天最容易犯的错**——
优化器改的是调用的形态，不是行为，而观测面是钉在形态上的。修完之后的代码是
`malloc(1)` + `result[0] = '\0'`，没有 `memset`，也就没有这个折叠，-O0 与 -O2
的日志一致。

**用例：`tests/test_alloc.c` 10 项**（设计说明见第 5 节）。两组输入的分工是
"能不能把初始分配单独隔出来"：空应答（`recv` 第一次就是 0，一次追加都没有）钉初始
容量；12288 字节（至少三轮追加）钉容量账面——请求量严格递增、最后一笔恰好是
最终长度 + 1、没有一笔超过它。

**验证。**

- 默认 / 加严（十二个 `-W`）各 0 警告；`make test` **47 项**（7 + 22 + 8 + 10）、
  `make check` 5 项、`make sanitize` 47 + 5 项无 ASan/UBSan 报告。
- 旧实现跑新用例：两项初始分配项 FAIL，-O2 下日志是 `calloc(4)`、-O0 下是
  `malloc(4)`（见上）。
- 变异三处：容量回退 → 2 项 FAIL；初始化回退 → 编译警告 + fortify 终止 + ASan
  `WRITE of size 4`；`realloc` 少算结尾 NUL → 容量账面 1 项 FAIL，ASan 在 `strncat`
  报 `heap-buffer-overflow`。
- 整仓 `SKIP=mysql-client`：构建 0 警告，`make test` 1515 → **1525** 项，
  check / sanitize / bench 全过。

### 2026-12-08 关掉第 1 条与第 10 条：失败的 -1 不再被当描述符，描述符不再泄漏（第二阶段第 4 天）

两条缺陷在同一条路径上，分开修都不成立：只判 `socket()` 的返回值而不加 `close`，
失败路径照样泄漏；只加 `close` 而不判返回值，`-1` 仍然会进 `connect`。所以一天一起做。

**改动一：`http_create_socket` 里 `socket()` 的返回值参与判断。**

```c
int sockfd = socket(AF_INET, SOCK_STREAM, 0);
if (sockfd < 0) return -1;
```

为什么非判不可：不判的话 -1 会进 `connect`，得到 EBADF，于是"描述符耗尽"这件事被
伪装成"描述符非法"。返回值两种情况都是 -1，**只有 `errno` 能分辨**——这也是用例
为什么钉 errno 而不只钉返回值（见下）。

**改动二：`connect` 失败时关掉描述符，并把 `errno` 保住。**

```c
if (0 != connect(...)) {
        int saved = errno;
        close(sockfd);
        errno = saved;
        return -1;
}
```

存一次再写回不是多余的：POSIX 对 `close` 的规定是失败时返回 -1 并置 `errno`，
EINTR 打断同样可能改动它。若不管，"连接被拒"这个原因会被 `close` 的副作用冲掉，
调用方拿到 -1 却不知道为什么。

**改动三：组合层改判返回值。**

12-07 那处 `if (ip == NULL) return NULL;` 撤掉，换成 `if (sockfd < 0) return NULL;`。
撤掉的理由不是它错了，是它的前提没了：当时的注释写着"`http_create_socket` 的 -1
在本函数里没人看（第 1 条未修）"，所以组合层必须自己判空。第 1 条修完之后，NULL 与
"连不上"走的是同一条路（create_socket 的 NULL 守卫立刻返回 -1，不发系统调用），
同一个条件不必在两层各判一次。`test_api` 里那项空前缀名的用例仍然通过，只是它现在
命中 `sockfd < 0` 而不是 `ip == NULL`。

**改动四：`http_send_request` 的每条出口都 `close`。**

| 出口 | 关的位置 |
|---|---|
| 连接失败 | 在 `http_create_socket` 内部（描述符还没交出来） |
| 拼请求失败 | `if (n < 0) { close(sockfd); return NULL; }` |
| 收应答失败 | 先 `close` 再判 `rc`，失败时 `result` 已由 `http_collect_response` 置 NULL |
| 成功 | 同上，返回前关闭 |

写成"只有一条出口"的写法（拿不到就 `goto done`）也能省掉重复，但四条路径的收尾并不
相同（拼请求失败时没有 `result` 要处理），逐一写出来比重构控制流更容易核对。

**用例：`tests/test_fd.c` 8 项。** 观测手段是 `/proc/self/fd` 的条目数。设计这份用例
时最费时间的不是写断言，是选靶子——两条失败路径对输入的要求完全不同：

- 要观测"失败后有没有关"，`connect` 必须**真实地失败**：靶子取 `255.255.255.255`
  （240.0.0.0/4 保留段，路由表里没有到它的路由），实测 `connect` 立刻以 ENETUNREACH
  失败、0 ms。换成 `127.0.0.1` 就变成"依赖这台机器 80 端口上没有监听"，同一份用例
  在别的机器上结论会反过来。
- 要观测"`socket()` 的 -1 有没有进 `connect`"，只能让 `socket()` **失败**：
  `RLIMIT_NOFILE` 软上限压到 64，再开满 `/dev/null`，`socket()` 必然 EMFILE。
  这一项的判据只能是 `errno`（EMFILE 24 vs 修复前的 EBADF 9）。
- 压完上限必须恢复，并且恢复之后自己验一次"还能打开描述符"：没恢复的话，后续任何
  一项都会以 EMFILE 莫名其妙地失败，而失败原因看起来跟被测代码无关。

**验证。**

- 默认 / 加严各 0 警告；`make test` 37 项、`make check` 5 项、`make sanitize`
  37 + 5 项无报告。
- 回环 200 次真实请求（临时副本端口换 8080，`python3 -m http.server` 当对端）：
  描述符 **3 → 3**；改动之前同一脚本 **3 → 203**。这是第 10 条唯一能直接看到的数字。
- 旧实现跑新用例：`失败后描述符数不变` FAIL，下一项在 `FD_SET(-1, ...)` 上
  `buffer overflow detected` 终止（134）。
- 变异：删 `socket()` 检查 → 恰好 1 项 FAIL（EMFILE 那项）；删 `connect` 分支的
  `close` → 2 项 FAIL；删组合层的 `sockfd < 0` → 134，**不表现为 FAIL**。
  第三次连续三天遇到同一件事：这类守卫被删掉的表现是崩溃，判变异要看退出码。

### 2026-12-07 关掉第 2 条：空指针在三个入口上终止（第二阶段第 3 天）

一天只动这一条。改动是三处 `if`，但它们不是同一个判断抄三遍——三处拦的是三条不同的
路径，缺任何一处都还有一条路能把 `NULL` 送到解引用上：

| 位置 | 守卫 | 不设它会怎样（都是实测，不是推断） |
|---|---|---|
| `http_host_to_ip` | `hostname == NULL` → 返回 NULL | `gethostbyname(NULL)` 在 glibc 2.35 上 SIGSEGV（3 行 stub 实测退出码 139）。POSIX 没有规定它对无效名字的表现，所以这不能算"上游的错" |
| `http_create_socket` | `ip == NULL` → 返回 -1 | `inet_addr(NULL)` 落进 `strtoul` 解引用空指针（ASan 报 `SEGV` 在 `inet_addr`，见第 5 节）。这是第 2 条的原始崩溃点，也是公开函数——只在组合层拦，直接调用它的人仍然崩 |
| `http_send_request` | `ip == NULL` → 返回 NULL | 解析失败时 `-1` 会被当描述符继续用：`send(-1)` 失败、`http_collect_response(-1, ...)` 里 `FD_SET(-1, ...)` 的 `1UL << (-1 % 64)` 是负移位（C11 6.5.7p3：移位量为负是未定义行为），随后返回一块**内容为空**的字符串。调用方看到的是"成功但应答为空"，比崩更难查 |

第三处为什么不能省：`http_create_socket` 返回的 -1 在 `http_send_request` 里没有人看
（第 1 条还没修），所以失败不会自己变成 NULL。这也是第 1 条与第 2 条的实际耦合点——
第 1 条一天不修，组合层就必须自己判空。

**12-08 补记**：这条耦合在第二天就解开了。第 1 条修完之后 -1 在组合层看得见，
那处 `ip == NULL` 因此撤掉、换成 `sockfd < 0`（理由见上一节）。上面这段是当天的
记录，不改写——它记的是"当时为什么必须这么写"。

用例加在 `tests/test_api.c`，3 项变 7 项。两项直接调入口，第三项用**空串**主机名，
不用 NULL：用 NULL 的话 `http_build_request` 自己的 NULL 检查先返回 -1，`ip` 守卫
根本走不到，用例会因为别的原因通过。空串在解析器里本地失败（5 ms、`h_errno = 3`、
`strace -e trace=network` 里没有 `AF_INET` socket），所以这一项仍然离线。第四项
（`http_send_request(NULL, ...)`）只钉契约，不冒充覆盖守卫，注释里写明。

变异检验三处，全部被抓住，**但没有一条表现为 FAIL**——都是崩溃：删组合层守卫 →
exit 134（负移位触发 fortify 的 `__chk_fail`，UBSan 同时报
`shift exponent -1 is negative`）；删另两处 → 段错误。判变异只看有没有 `FAIL` 的话，
这一天会得出"三处守卫都没被测到"的反向结论。

顺带纠了两处文档/代码不一致，两处都是做这一条时才露出来的：

- `test_api.c` 的签名契约**只有三个函数**，而第 5 节写着"12-06 又加了两个新函数进去"。
  今天把 `http_build_request` 与 `http_collect_response` 的指针补进契约，那句话才成立
  （改写成 12-07 补进）。
- 源码注释原先写"glibc 2.35 内部先判 NULL 再返回 NULL"。实测是 SIGSEGV，
  `gethostbyname(NULL)` 没有任何 NULL 检查。凭印象写实现细节，写错了连依据都是假的。

### 2026-12-06 拆出"拼请求"与"收应答"（第二阶段第 2 天）

入口从三个变成五个：新增 `http_build_request`（host + resource + 容量 → 请求字节）
与 `http_collect_response`（描述符 → 字节 + 长度），`http_send_request` 退化成把三步
串起来。**两段代码是从 `http_send_request` 里原样搬出来的**，搬的过程中只发生了三件
必须发生的事：

| 变化 | 为什么必须发生 |
|---|---|
| 拼请求改成"两遍 `snprintf` + 容量上界" | 拆出函数就必须有返回值语义，而没有上界的 `sprintf` 无法表达"装不下"：C11 6.5.2.1p2 把写越界定为未定义行为，事后检查救不回来。第 3 条因此关闭 |
| `recv` 返回 -1 单独判为失败 | 同上：函数的返回值要表达"收没收到"，`len == -1` 在这个语义里只能是失败。第 4 条因此关闭 |
| 驱动多一个 `response == NULL` 分支（退出码 2） | `http_send_request` 现在会返回 NULL。按 C11 7.21.6.1p8，`%s` 要求参数指向以 NUL 结尾的字符数组，把 NULL 交给 `printf` 是未定义行为 |

两条缺陷是"拆"的副产品而不是顺手修的：判据是**给出返回值语义就必然要做这个判断**。
反过来说，凡是不影响返回值语义的都没动——初始分配仍是 `malloc(sizeof(int))`
（第 5 条）、`timeval` 与 `fd_set` 仍不在循环里重建（第 7、8 条）、socket 仍不
`close`（第 10 条）、`send` 的返回值仍不检查（第 11 条）、`select` 返回 -1 仍与
返回 0 走同一条路（第 16 条，12-06 新记）。

**12-09 补记**：这段里列的五条已关三条（第 10 条 12-08、第 5 条 12-09），
第 7、8、11、16 条仍开着。上面这段不改写——它记的是"当时为什么判断这些不算
必须做的事"。

新增 `tests/test_wire.c` 22 项（请求字节 12 + 收尾行为 10），与 `test_api` 一起挂在
`make test` 与 `make sanitize` 下。期望值全部手写，不从程序输出抄。

### 2026-12-05 拆库（第二阶段第 1 天）

`include/httpclient.h` + `libhttpclient.a` + 薄驱动。**函数体一行没动，缺陷一条没修**，
请求字节与 11-24 入库那份逐字节相同（下面第 5 节有抓包对照）。

| 改动 | 说明 |
|---|---|
| `src/httprequest.c` → `src/httpclient.c` | 只去掉 `main`，三个函数从 `static` 改成外部链接 |
| `host_to_ip` → `http_host_to_ip` | 外部符号要带模块前缀，C 只有一层全局命名空间 |
| 新增 `src/main.c` | 薄驱动，只链接 `libhttpclient.a`，不重编模块源码 |
| 新增 `tests/test_api.c` | 3 项：签名契约（编译期）、`localhost` 解析、静态缓冲区复用 |
| `Makefile` 补 `lib` / `cli` / `test` / `check` / `bench` | 原来只有 `all` / `test` / `sanitize` / `clean`，`test` 里跑的是 `smoke.sh`；现在 `test` 是库的用例，`smoke.sh` 归 `check` |

顺带改正两处文档错误，两处都是"照格式串/照旧编号读出来"而不是对实际东西核过的：

- 第 3 节把请求字节写成"`Connection: close` 之后一个 CRLF 结束头部"。实际字节多一个
  空行（格式串 `"%s\r\n" "\r\n"` 碰上自带 `\r\n` 的宏）。12-05 抓包确认后改成五行，
  并给出 RFC 9112 §2.2 的依据说明它为什么不构成协议错误。
- 全文 12 处"第 9 节 / 第 10 节"整体错位一节：已知局限是第 8 节，待办是第 9 节。
  这是 11-27 在 dns-client 上发现的同一类错，这回在本模块里清掉了。
  源码注释与 Makefile 注释里的引用一并改。

### 2026-11-24 入库

从课程示例搬进仓库，只做让它在零警告前提下构建所需的四处编译层改动，
输出字节与原始示例完全相同（逐条写在 `src/httpclient.c` 的文件头）：

| 改动 | 原因 |
|---|---|
| 补 `<sys/select.h>` 与 `<stdint.h>` | 前者缺失是**编译错误**：`-std=c11` 下 `fd_set` 是未知类型、`struct timeval` 的 storage size 未知（POSIX 把 `select` / `fd_set` / `FD_*` 都声明在这个头里）；后者只为 `(uint16_t)` 显式转换 |
| 三个函数改 `static` | 只在本文件用且无对外声明，留着外部链接会触发 `-Wmissing-prototypes`。**12-05 拆库时改回外部链接**，同时补上 `-Wmissing-prototypes` 需要的唯一一处声明来源：`include/httpclient.h` |
| 显式转换：`htons((uint16_t)80)`、`(socklen_t)sizeof(...)`、`(size_t)BUFFER_SIZE`、`(int)recv(...)`、`strncat` 的 `(size_t)len` | `-Wconversion` / `-Wsign-conversion`。转换不改变行为，但把"`len` 可能是 -1"显式化了，见第 8 节第 4 条 |
| 请求格式串从"行尾反斜杠续行"改成"相邻字符串字面量" | 逐字节相同。继续用反斜杠时，行尾多一个空格会被悄悄拼进请求，肉眼看不出来 |

刻意**没有**动的两处：

- `main` 末尾没有 `return`。按 C11 5.1.2.2.3p1，从 `main` 掉出去等价于 `return 0`，
  不是缺陷，也不产生警告。dns-client 里补的那个 `return` 是因为那个函数不是 `main`，
  按 C11 6.9.1p12 返回值未指定。
- 宏名 `CONNETION_TYPE` 少一个 `C`，沿用原文。它是本文件内的标识符，
  改名只会让"与原始示例对照"变难。

根 `Makefile` 自动发现本模块（`make list` 里能看到 `http-client`），不需要改根构建。
根 `README` 的模块表新增一行，并把 "Layout" 一节里漏掉的 `dns-client` 一并补上。

## 已知局限

按"触发了会怎样"分组：第一组是**会崩或写坏内存**的，第二组是**语义错了但当前
不崩**的，第三组是资源与协议覆盖面的缺口。每条都给标准依据。

编号**不重排**：源码注释、头文件与提交信息里都写着"第 N 条"，改编号会让它们指向
错条目。修掉的条目留在原位、划掉标题、写明修法日期与验法，指向第 7 节。
现在 17 条里第 1、2、3、4、5、6、7、8、10、11、16 条已关闭（12-06 关 3、4，12-07
关 2，12-08 关 1、10，12-09 关 5，12-10 关 6、7、8，12-11 关 16，12-12 关 11），
**第一条组已经清空**；第二组只剩第 9 条，另有 12-12 新记的第 17 条（`SIGPIPE`
没有屏蔽，触发了会杀死进程，属于"会崩"那一组的同一类）；第三组（资源与覆盖面，
第 12 ~ 15 条）整体仍然开着。

**会崩 / 会写坏内存**

1. ~~**`socket()` 的返回值不检查。**~~ **已修 2026-12-08**：`socket()` 失败时立刻
   返回 -1 并保留 `errno`；`http_send_request` 改判 `http_create_socket` 的返回值
   （`sockfd < 0` → NULL），替掉 12-07 那处 `ip == NULL`（理由见第 7 节）。
   修之前的形态：失败时返回 -1（POSIX `<sys/socket.h>` 的规定，并置 `errno`），
   代码把 -1 当描述符继续用——`connect(-1, ...)` 得到 EBADF，"描述符耗尽"被伪装成
   "描述符非法"；随后 `send(-1)` 与 `FD_SET(-1, ...)` 里的 `1UL << (-1 % 64)` 更是
   负移位（C11 6.5.7p3 定义为未定义行为）；组合层最后返回一块**空字符串**，
   调用方看到"成功但应答为空"。
   验法：`test_fd` 的 EMFILE 两项（压 `RLIMIT_NOFILE` 造 `socket()` 失败，断言
   `errno == EMFILE` 而不是 EBADF——返回值分辨不出来，只有 errno 能）与
   `http_send_request` 返回 NULL 那一项。
2. ~~**`gethostbyname` 返回 NULL 时不终止。**~~ **已修 2026-12-07**：三处守卫，
   分别挡在 `gethostbyname` 之前（`hostname == NULL`）、`inet_addr` 之前
   （`ip == NULL`）与组合层（`http_send_request` 拿不到地址就返回 NULL），
   理由与每条路径不设防时的实测表现见第 7 节。
   修之前的形态：`http_host_to_ip` 返回 NULL，`http_create_socket(NULL)` 到
   `inet_addr(NULL)` 解引用空指针，**已实测崩**（第 5 节），ASan 报在 `inet_addr`
   内部。依据：`inet_addr` 的参数必须是有效的以 NUL 结尾的字符串——POSIX 给
   `inet_addr` 规定的输入就是"标准点分十进制形式的字符串"，NULL 连字符串都不是；
   而 `gethostbyname(NULL)` 在 glibc 2.35 上直接 SIGSEGV（实测退出码 139），
   所以两处空指针都不是"库会替我挡住"的那种。
   验法：`test_api` 的四项空输入（`http_host_to_ip(NULL)`、`http_create_socket(NULL)`、
   空串主机名走完解析失败、`http_send_request(NULL, ...)`）+ 一次真实域名
   （`nonexistent.invalid`）的端到端：修复前退出码 139，修复后 2。
3. ~~**`sprintf` 拼请求没有长度上界。**~~ **已修 2026-12-06**，改法是
   `http_build_request` 先问长度再写，`cap` 不够返回 -1 且不写一个字节（第 7 节）。
   留在这里是为了编号不重排——源码、头文件与提交信息里都写着"第 N 条"。
   修之前的形态：`buffer` 是 4096 字节的栈数组，格式串里两个 `%s` 直接来自命令行，
   长度任意；超出时按 C11 6.5.2.1p2 是未定义行为，实际覆盖同一栈帧里的
   `sockfd` / `fdread` / `tv`。HTTP 层的惯例上限是请求行加头部 8 KiB
   （RFC 9112 §3 允许实现自行设定上限，主流实现取 8 KiB）。
   验法：`test_wire` 的两项——5000 字符的主机名装不进 4096 返回 -1；4000 字符装得下
   且以两个 CRLF 收尾（没有对照组的话"永远返回 -1"也能过）。
4. ~~**`recv` 返回 -1 时仍走"追加"分支。**~~ **已修 2026-12-06**：`len < 0` 现在
   释放缓冲区并返回 -1，出参置 NULL（第 7 节）。修之前的链条：只有 `len == 0` 被
   当作断开处理，`len == -1`（EAGAIN / EINTR / ECONNRESET）继续往下，
   `realloc(result, strlen + (size_t)len + 1)` 里 `(size_t)-1` 是 `SIZE_MAX`，
   长度回绕成 0，`realloc` 释放原块并返回 NULL，接着
   `strncat(NULL, buffer, SIZE_MAX)`。**已实测崩**（第 5 节）。
   验法：`test_wire` 的 `对端 RST` 两项（回环上 `SO_LINGER(1,0)` 关闭）
   + 一次真实的 RST 端到端（退出码 2）。
5. ~~**`result` 的初始分配与用途不匹配。**~~ **已修 2026-12-09**：`malloc(1)` +
   `result[0] = '\0'`，容量与初始化都按"一个空字符串"算，与 `sizeof(int)` 脱钩。
   修之前的形态：`malloc(sizeof(int))` 给 4 字节、`memset(result, 0, sizeof(int))`
   写 4 字节，而用途只是"存一个空字符串"，1 字节（含结尾 NUL）就够。一个 `int` 的
   宽度与本模块的容量需求没有任何关系（C11 6.2.5p5：`int` 的大小由实现定义）；
   在 x86-64 上 `sizeof(int) == 4 >= 1`，所以"恰好够用"是巧合而不是不变量。
   依据：容量与访问范围必须自洽——写入的字节数超出分配得到的字节数是未定义行为
   （C11 6.5.2.1p2 的下标越界规则；`malloc` 分配的对象只有 `n` 字节）。
   验法：`test_alloc` 的初始分配四项（用 `--wrap` 观测请求字节数，`1` 而不是 `4`）；
   另有 12288 字节那一组的容量账面六项，防止追加路径把结尾 NUL 算漏。

**语义错误，当前不崩**

6. ~~**`fcntl(sockfd, F_SETFL, O_NONBLOCK)` 覆盖整个标志字。**~~ **已修 2026-12-10**：
   改为 `http_set_nonblock`（`F_GETFL` → 按位或 `O_NONBLOCK` → `F_SETFL`），
   `http_create_socket` 调用它，失败时关描述符并保留 `errno`。POSIX 对 `fcntl` 的
   F_SETFL 规定是把文件状态标志**设为**第三个参数的值，不是按位或；此前生效的
   `O_ASYNC` 等会被清掉。同一行上的第二个问题也一并关掉：`fcntl` 的返回值原来被丢掉，
   设不成非阻塞时调用方拿到一个"连着但仍然阻塞"的描述符。
   验法：`test_flags` 17 项——socketpair 上先置 `O_ASYNC`、再拿以 `O_APPEND` 打开的
   普通文件，两条内核路径各验一次"原来的位没被抹掉"，另加 `-1` 与已关闭描述符的
   `EBADF` 两项。旧写法跑同一份用例失败 6 项，变异（退回覆盖写法）失败 4 项。
7. ~~**`select` 的 `timeval` 在同一轮循环里被复用。**~~ **已修 2026-12-10**：`fd_set`
   与 `timeval` 都挪进循环里每轮新建。Linux 会把 `timeval` 改写成"剩余时间"（POSIX
   说该参数返回后内容未指定；`select(2)` 的 BUGS 一节要求可移植代码每轮重新赋值），
   于是第二轮迭代的 5 秒是"上一轮剩下的"，几轮之后变成 0，`select` 退化成纯轮询。
   修完 `IDLE_TIMEOUT_SEC` 的含义是"相邻两次数据之间最长等多久"，整次调用的总时长
   因此没有上界（写进头文件与第 3 节）。
   验法：`test_idle` 8 项——对端分四块、每块间隔 1.8 秒时必须拿全 20 字节且总耗时
   ≥ 5.2 秒（旧实现只拿到 15 字节、5.0 秒就返回）；对端送一块后静默时必须在 4.9 ~ 8.0
   秒之间返回（否则说明超时被取消）。变异（`timeval` 挪回循环外）失败 3 项。
8. ~~**`fd_set` 在循环里不重建。**~~ **已修 2026-12-10**：与第 7 条同一处，集合在每轮
   循环开头 `FD_ZERO` + `FD_SET`。POSIX 规定 `select` 返回后 `fd_set` 内容未指定
   （Linux 只保留就绪位，BSD 会清空），原来是进循环前设一次、靠"这个描述符一直就绪"
   侥幸正确。
   验法：**这一条在 Linux 上没有行为观测面**（旧写法与正确写法在本模块里行为一致），
   所以证据只有两条：代码形态，以及"重建时漏掉 `FD_SET`"的变异让 `test_idle` 5 项
   FAIL。不声称"用例覆盖了它"。
9. **阻塞 `connect` 没有超时，`O_NONBLOCK` 设得比它晚。** SYN 得不到应答时
   `connect` 按 TCP 重传表退避（Linux 默认 `net.ipv4.tcp_syn_retries = 6`，
   约两分钟），这段时间程序没有任何输出也无法中断。把 socket 切成非阻塞的动作
   发生在 `connect` **之后**，对它不起作用。

**资源与覆盖面的缺口**

10. ~~**`sockfd` 从不 `close`。**~~ **已修 2026-12-08**：`connect` 失败的分支在
    `http_create_socket` 里关掉（先存 `errno`、关完写回，POSIX 允许 `close` 失败时
    改写它），`http_send_request` 的四条出口各关一次（连接失败、拼请求失败、
    收应答失败、成功）。
    修之前的形态：每次调用泄漏一个描述符，`connect` 失败的分支同样泄漏。
    验法：`test_fd` 的两项描述符计数（不可达地址，失败后 / `http_send_request`
    之后都要与调用前相同）+ 一次回环 200 次真实请求（3 → 3；改动前 3 → 203）+
    ASan + `detect_leaks=1` 下同一脚本无报告。成功路径那一半在 `make test` 里
    钉不住，原因是端口硬编码（第 12 条），见第 5 节。
11. ~~**`send` 的返回值不检查。**~~ **已修 2026-12-12**：写入阶段改成
    `http_send_all(fd, buf, len, timeout_ms)`——短写就续写，缓冲满（`EAGAIN`）就用
    `select` 等可写，整次调用一个 5 秒预算，耗尽时返回 -1 并置 `ETIMEDOUT`
    （第 7 节）。`http_send_request` 改判它的返回值，失败时存 `errno`、关描述符、
    返回 NULL。
    修之前的形态：`send` 允许短写（POSIX：成功时返回**实际写出的字节数**，可能
    小于请求值），剩余字节被丢弃，服务器收到半个请求；对端窗口小、或请求被拼到
    接近 4096 字节时会发生。`send` 只保证"写进内核缓冲"，不保证"对端收到"，
    更不保证"一次写完"。
    验法：`test_send` 20 项——两端缓冲压到 4 KiB 写 64 KiB（`n < 64 KiB` 的
    自检项 + 字节数 + FNV-1a 校验和）、预算为 0 时读端晚 300 ms 仍写完、对端不读
    时按 300 ms 预算报 `ETIMEDOUT`、60 ms 重复信号下预算不被延长。变异四处：
    短写不续写 → 9 项 FAIL，EINTR 当失败 → 2 项 FAIL，预算每轮重算 → 退出码 142
    （不表现为 FAIL），`timeout_ms = 0` 当成立刻超时 → 2 项 FAIL。
12. **只支持 HTTP，端口硬编码 80，不解析 URL。** `resource` 要调用方自己给
    （含前导 `/`）。输入 `https://...` 会静默连到 80 端口；TLS 是另一个层次的事，
    不在本模块范围内。
13. **完全不解析应答。** 返回原始字节流，`printf("%s")` 直接打印：没有状态行、
    没有头部字段、没有 chunked 解码（RFC 9112 §7.1）、没有 `Content-Length` 校验。
    头部值里出现 `\0` 时 `printf` 会截断。响应码 404 与 200 在程序看来没有区别。
14. **`gethostbyname` 与 `inet_ntoa` 都返回静态缓冲区。** POSIX 对这两个接口的说明里
    明确：返回值可能指向静态存储，下一次调用会覆盖。因此本模块不可重入、不能并发
    调用；`h_addr_list` 也直接按 `struct in_addr` 使用，没有看 `h_addrtype`
    （POSIX 要求先确认是 `AF_INET`）。
15. **只取 `h_addr_list[0]`。** 一个主机名解析出多个地址时只用第一个，
    第一个不可达不会尝试下一个。

**2026-12-06 新记的一条（语义错误，当前不崩）**

16. ~~**`select` 返回 -1 与返回 0 走同一条路。**~~ **已修 2026-12-11**：判断拆成
    三路——`selection < 0` 且 `errno == EINTR` 重来一轮（不消耗空闲预算），
    `selection < 0` 且其他 errno 释放前缀、返回 -1 并保留 `errno`，`selection == 0`
    按"收完了"返回。依据是 POSIX 对 `select` 的规定：超时返回 0，出错返回 -1 并置
    `errno`，两者只能靠返回值与 `errno` 区分；EINTR 表示"被信号处理函数打断"，
    数据状态没变，重试即可。
    修之前的形态要更正 12-06 那次记录：`!(-1)` 是 0，所以出错**不会** break，而是
    掉进 `recv`。后果两条，都实测过——描述符阻塞时 `recv` 卡住，**空闲超时被完全
    绕过**（一次性 0.5 秒信号 + 对端静默 15 秒，旧实现 9 秒未返回、被 `timeout 9`
    杀掉，退出码 124）；描述符非阻塞时 `recv` 拿到 EAGAIN，`len < 0` 那条路把
    **已收的前缀 `free` 掉**并报失败。
    验法：`test_select` 15 项（EINTR 后收全 / 前缀不丢 / EBADF 返回 -1）+ 旧实现
    跑同一份用例 6 项 FAIL + 变异三处（6 / 6 / 退出码 142）。

**2026-12-12 新记的一条（会崩，未修）**

17. **`SIGPIPE` 没有屏蔽。** 对端已经关闭时 `send` 会返回 -1 并置 `EPIPE`，
    **并且先投递一个 `SIGPIPE`**（POSIX 对 `send` 的规定："the socket is shut down
    for writing ... a SIGPIPE signal shall also be sent to the thread"）。该信号的
    默认动作是终止进程（`signal(7)` 的默认处置表：Term），于是本模块在
    "对端先关、我再写"这条路上不是返回错误，而是**进程被信号杀死**，退出状态是
    `WIFSIGNALED`，退出码 141。这不是 12-12 引入的，12-12 只是把它量清楚了：
    写出阶段现在真的会调 `send` 并看返回值，`EPIPE` 那个分支只有在屏蔽了信号之后
    才走得到。
    依据：POSIX `send()` 的 ERRORS 一节；`SIGPIPE` 的默认处置是 Term
    （`signal(7)` / POSIX `signal.h`）。修法三条任选：进程级 `signal(SIGPIPE,
    SIG_IGN)`、`send` 加 `MSG_NOSIGNAL`（Linux 专有，但本模块本来就在用
    `epoll` 之外的 Linux 语义）、或 `sigaction` 屏蔽后恢复。取哪一条取决于"库该不该
    改进程级信号处置"——库擅自忽略 `SIGPIPE` 会影响整个进程，`MSG_NOSIGNAL` 只影响
    这一次调用，本模块应取后者。
    现在没有用例能钉它：要复现必须先让对端关闭（或 RST）再写，而 `test_wire` 的 RST
    用例走的是收方向。把它排在下一轮，与"第 9 条 connect 超时"一起做（两者都在
    "对端不配合"这条路上）。

## 待办

第二阶段（2026-12-05 ~ 2026-12-12）的窗口到此结束。下面这些没做完的事留给以后的
轮次；`tcp-server` 的窗口 2026-12-13 起，本模块不再占用每日的改动额。

- [x] 拆成 `include/httpclient.h` + `libhttpclient.a` + 薄驱动（第一件，2026-12-05）
- [x] 把"拼请求"与"收应答"各暴露成一个函数，补固定输入的用例（2026-12-06；
      连带关闭第 3、4 条）
- [x] 修第 2 条（`gethostbyname` 返回 NULL 时终止）：三处守卫 + `test_api` 四项空输入
      （2026-12-07）。剩下一条要连带修的还没做：第 1 条不修，组合层就必须自己判空
- [x] 修第 1 条：`socket()` / `connect()` 的 -1 不再被当描述符用（2026-12-08）。
      组合层因此改判 `http_create_socket` 的返回值，12-07 那处 `ip == NULL` 随之撤掉
- [x] 加 `close`，把第 10 条的泄漏消掉（2026-12-08；回环 200 次 3 → 3，LSan 干净）
- [x] 修第 5 条：初值改成 `malloc(1)` + `result[0] = '\0'`（2026-12-09；
      `test_alloc` 10 项，观测手段是 `--wrap` 记分配请求字节数）
- [x] 修第 6、7、8 条（2026-12-10）：`http_set_nonblock`（`F_GETFL | O_NONBLOCK`）、
      每轮重设 `timeval`、每轮重建 `fd_set`；`test_flags` 17 项 + `test_idle` 8 项
- [x] 修第 16 条（2026-12-11）：`select` 返回 -1 拆成三路，EINTR 重来一轮（不消耗
      空闲预算）、其他 errno 释放前缀返回 -1；`test_select` 15 项。顺带更正 12-06
      记错的机制（`!(-1)` 是 0，旧实现出错不会 break 而是掉进 `recv`）
- [x] 修第 11 条（2026-12-12）：`http_send_all`——短写续写、`select` 等可写、整次
      调用一个 5 秒预算、耗尽时报 `ETIMEDOUT`；`test_send` 20 项（窗口最后一天）
- [ ] 第 17 条：`send` 加 `MSG_NOSIGNAL`（或按进程处置 `SIGPIPE`），并补一份
      "对端先关再写"的用例——它与第 9 条同在"对端不配合"这条路上，一起做
- [ ] 收应答改成 `(buf, len, cap)` + 2 倍增长，并用固定长度应答量拷贝字节数，
      同时补上 `bench`——顺带把这个 5 秒的空闲超时做成参数
- [ ] 加超时：`connect` 用非阻塞 + `poll`，或 `SO_SNDTIMEO` / `SO_RCVTIMEO`（第 9 条）
- [ ] 端口改成参数、加 URL 解析（scheme / host / port / path）
- [ ] 解析状态行与头部，认 `Content-Length` 与 chunked
- [ ] 主机名解析换 `getaddrinfo`（可重入、支持 IPv6、多地址回退）
