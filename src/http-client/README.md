# http-client —— 手写 HTTP/1.1 请求，把应答的原始字节取回

用 TCP 直接跟 Web 服务器对话：自己拼请求行与头部、自己 `select` 等可读、自己把
应答字节拼成一个字符串，中间不经过任何 HTTP 库。代码来自
`D:\7. http客户端请求\code\httprequest.c`（2019 年的课程示例）。

2026-11-24 入库（单文件程序），2026-12-05 拆成库，2026-12-06 把"拼请求"与
"收应答"各提成一个函数，2026-12-07 关掉最后一条会让进程崩的缺陷。当前状态一句话：
**`httpclient.h` 暴露五个函数，`main.c` 只链接 `libhttpclient.a`；请求字节、
应答收尾、名字解析失败这三件事都有能离线断言的入口，16 条已知缺陷里第 2、3、4 条
已修，其余照旧**（第 8 节）。第二阶段窗口是 2026-12-05 ~ 2026-12-12，
按第 9 节的顺序逐日推进。

## 目录结构

```
src/http-client/
├── Makefile                 all / lib / cli / test / check / sanitize / bench / clean
├── README.md                本文件
├── include/httpclient.h     对外接口（5 个函数 + 调用约定）
├── src/
│   ├── httpclient.c         实现：域名解析、连接建立、拼请求、收应答，不含 main
│   └── main.c               薄驱动：看参数、调库、把应答打到 stdout
└── tests/
    ├── test_api.c           7 项：签名契约、名字解析、三处 NULL/解析失败（链接 libhttpclient.a）
    ├── test_wire.c          22 项：请求字节逐字节、容量边界、收尾行为（回环 TCP）
    └── smoke.sh             5 项：命令行行为（缺参数、退出码、无输出）
```

没有 `tsan`：全程单连接、单描述符、单线程，没有并发可查。`bench` 目标存在但只打印
原因——可量的对象（收应答的拷贝量）已经能调到了（`http_collect_response`），但要量的是
"追加 n 字节一共拷贝了多少字节"，那得先把它改成 `(buf, len, cap)` 三元组，见第 6 节。

## 对外接口

五个函数。前三个是一次 GET 的三个阶段——名字解析 `http_host_to_ip`、连接建立
`http_create_socket`、请求与应答 `http_send_request`；后两个是其中两个步骤被单独
暴露出来的形态——`http_build_request`（host + resource + 容量 → 请求字节）与
`http_collect_response`（描述符 → 应答字节 + 长度）。签名、返回码、失败时出参的
状态、内存所有权、可重入性都写在 `include/httpclient.h` 的注释里，那里是唯一权威；
本文件不重复一遍，免得两处说法漂移。

前三个函数是 2026-12-05 拆库时的形态：它们本来就在那个单文件里，那天只做"搬进库 +
改链接属性"，函数体一行未动。**真正缺的两个入口是拼请求与收应答**，它们当时还在
`http_send_request` 内部：前者是一行 `sprintf`，后者是一个 `while` 循环。没有这两个
入口，"请求拼得对不对"与"应答收得对不对"都只能连真实网络碰运气，第 8 节里第 1、3、
4、5、11、13 条因此在拆分之前写不成断言。12-06 补上之后，第 3、4 条随之关闭
（理由见第 7 节），其余四条仍然开着。12-07 关掉第 2 条：`NULL` 与"解析失败"在三个
入口上都只产生返回值（`NULL` / `-1` / `NULL`），不再有哪条路能把空指针送到
`inet_addr` 里。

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
4096 字节 → 追加到堆上的字符串，直到 `recv` 返回 0 或 `select` 等满 5 秒。所以它是
"非阻塞读 + 事件等待"，但全程只有一条连接、一个描述符。

`select` 的语义有两处容易记错：第一个参数是"**关心的最大描述符 + 1**"，不是描述符
个数；要关心的描述符用 `FD_SET` 记进一个 `fd_set` 位图。这两点在 dns-client 里
没有出现（那边是阻塞的 `recvfrom`），是本模块与它最实质的差别。

三个结束条件里有两条要分开看：`recv` 返回 0 是**协议意义上的收完**（对端关闭），
`select` 返回 0 是**时间意义上的收完**（5 秒没等到更多字节），而 `select` 返回 -1
（EINTR 或描述符被关掉）在实现里走的是同一条路——于是"读失败"与"读完了"在返回值
上分不开，见第 16 条。第三种（`recv` 返回 -1）原来是第四条缺陷，12-06 起单独判为
失败。

**应答不解析。** 拿到的字节流原样返回，`main` 用 `printf("%s")` 打出来。状态行、
头部字段、`Content-Length`、chunked 解码一概不处理（第 8 节第 13 条）。

## 构建

```bash
cd src/http-client
make              # 静态库 bin/libhttpclient.a + 命令行 bin/http-client
make lib          # 只建库
make cli          # 只建命令行（链接 libhttpclient.a，不重编模块源码）
make test         # test_api + test_wire（7 + 22 项，进程内，回环 TCP，不出网）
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
这次是编译一遍确认的，不是推断的。

真正必须补的头文件只有一个：`<sys/select.h>`。原文只包了 `<sys/socket.h>`，
在 `-std=c11` 下 `fd_set` 直接是未知类型、`struct timeval` 的 storage size 未知，
这是编译错误而不是警告。

## 测试与验证

环境：内网 Ubuntu 22.04.5，Linux 6.8.0-149 / gcc 11.4.0 / 16 线程。下表是 2026-12-07
的复测结果；11-24 入库那次只有 `smoke.sh` 的 5 项，12-05 拆库后是 3 + 5 项，
12-06 是 25 项，12-07 起是 29 项。

| 项目 | 结果 |
|---|---|
| 默认构建 | 0 条警告（`-std=c11 -Wall -Wextra -Wconversion -O2 -g`） |
| 加严构建 | 0 条警告（在默认三项之上再加 `-Wsign-conversion -Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow -Wstrict-prototypes -Wmissing-prototypes`，合计十二个 `-W`） |
| `make test` | **29 项**，0 失败（`tests/test_api.c` 7 项 + `tests/test_wire.c` 22 项，都只链接 `libhttpclient.a`） |
| `make check` | **5 项**，0 失败（`tests/smoke.sh`） |
| `make sanitize` | 0 条警告，29 + 5 项全过，无 ASan/UBSan 报告 |
| 库的符号 | `nm -g --defined-only bin/libhttpclient.a` 恰好五个 `T`：`http_host_to_ip` / `http_create_socket` / `http_build_request` / `http_collect_response` / `http_send_request`；`nm -u` 里没有本模块自己的符号 |
| 变异检验（12-06） | 三处变异分别命中 2 / 5 / 崩溃：`cap` 边界 `>=` 改 `>` 命中 2 项，`*out_len` 除以 2 命中 5 项，去掉 `len < 0` 那条守卫则进程直接 abort（`free(): double free detected in tcache 2`，退出码 134） |
| 变异检验（12-07） | 三处 NULL 守卫逐个删掉，三处都被抓住，但**没有一条表现为 FAIL**：删 `http_send_request` 的 `ip` 守卫 → 退出码 134（`-1` 被当描述符送进 `FD_SET`，`1UL << (-1 % 64)` 是负移位，UBSan 报 `shift exponent -1 is negative`，fortify 版 `__chk_fail` 终止）；删 `http_create_socket` 的 `ip` 守卫 → 段错误（`inet_addr(NULL)`）；删 `http_host_to_ip` 的 `hostname` 守卫 → 段错误（`gethostbyname(NULL)` 在 glibc 内部解引用） |
| 真实请求（回环） | 临时副本把端口从 80 改成 8080（其余逐字节相同）：假服务器收到的仍是 `GET /doc.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n\r\n`，回一份 `Content-Length: 5` 的应答，客户端原样取回 |
| 对端 RST（回环） | 同一条临时副本，假服务器 accept 后 `SO_LINGER(1,0)` 关闭：默认构建与 ASan 构建都以退出码 2 结束、stderr 一行说明，不再崩溃——11-24 在这一条上段错误 |
| 解析失败（真实域名） | `./bin/http-client nonexistent.invalid /`：12-07 之前退出码 139（ASan 报 `SEGV` 在 `inet_addr`），现在是退出码 2 加 stderr 一行，ASan 构建同样干净 |
| 整仓 `SKIP=mysql-client` | 构建 0 警告；`make test` 1024 项、`make check` / `make sanitize` / `make bench` 全过 |

**这 29 项各自钉住什么。** `test_api` 七项：五个函数的签名契约（写进显式类型的
函数指针里，漂移就编不过；`http_build_request` 与 `http_collect_response` 12-07 才
补进这组契约）、`localhost` 经 `/etc/hosts` 解析成 `127.0.0.1`、"两次调用共用一块
静态缓冲区"（第 14 条的可观测形式）、以及第 2 条的四项空输入（见下）。
它是本模块唯一碰 NSS 的路径：glibc 的 NSS 顺序里 files 在 dns 之前，`localhost`
不会发出查询。

第 2 条那四项的输入各不相同，因为"NULL 不崩"和"解析失败不崩"是两件事：

- `http_host_to_ip(NULL)`、`http_create_socket(NULL)` 两项钉的是两个解引用点的守卫。
- `http_send_request("", "/")` 钉的是组合层那处守卫，输入的**空串而不是 NULL**——
  用 NULL 的话 `http_build_request` 自己的检查先返回 -1，这条路根本走不到 `ip == NULL`，
  用例会因为别的原因通过（12-07 的变异检验第一次就是这么假绿的）。空串在解析器里
  本地失败：实测 5 ms 返回 NULL、`h_errno = 3`，`strace -e trace=network` 里连一个
  `AF_INET` socket 都没有。
- `http_send_request(NULL, "/")` 只钉"NULL 进、NULL 出、不崩"这条契约；它不覆盖
  `ip` 守卫（变异检验里删掉守卫这一项照样通过），文档里就按这个写，不冒充。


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

**仍然钉不住的是什么。** 三条：①`send` 的短写（第 11 条）——回环上 4 KiB 以内不会
发生，要构造需要把对端接收窗口压到极小；②`connect` 无超时（第 9 条）——断言它要
等两三分钟；③`select` 返回 -1 与返回 0 无法区分（第 16 条）——要构造需要给一个
会被同时关掉的描述符，会掩盖真正要测的东西。这三条都只记在已知局限里，不假装测过。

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
现在 16 条里第 2、3、4 条已关闭（12-06 关 3、4，12-07 关 2），第一条组只剩第 1、5 条，
第二、三组整体仍然开着。

**会崩 / 会写坏内存**

1. **`socket()` 的返回值不检查。** 失败时返回 -1（POSIX `<sys/socket.h>` 的规定，
   并置 `errno`），代码把 -1 当描述符继续用：`connect(-1, ...)` 得到 EBADF，
   于是"描述符耗尽"这件事被伪装成"连不上服务器"，`fcntl(-1, ...)` 同样失败、
   同样不检查。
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
5. **`result` 的初始分配与用途不匹配。** `malloc(sizeof(int))` 给 4 字节，用途是
   "存一个空字符串"，而空字符串只要 1 字节。在 x86-64 上 `sizeof(int) == 4 >= 1`，
   所以"恰好够用"是巧合：换成更窄的整型或别的 ABI 就变成"分配 2 字节、
   `strlen` 读 4 字节"的越界读。

**语义错误，当前不崩**

6. **`fcntl(sockfd, F_SETFL, O_NONBLOCK)` 覆盖整个标志字。** POSIX 规定 `F_SETFL`
   把文件状态标志**设为**第三个参数的值，不是按位或；此前生效的 `O_ASYNC` 等会被
   清掉。正确写法是先 `F_GETFL` 再 `| O_NONBLOCK`。
7. **`select` 的 `timeval` 在同一轮循环里被复用。** Linux 会把 `timeval` 改写成
   "剩余时间"（POSIX 说该参数返回后内容未指定），于是第二轮迭代的 5 秒是"上一轮
   剩下的"，几轮之后变成 0，`select` 退化成纯轮询。`select(2)` 的 BUGS 一节专门写了
   这一条，可移植代码必须每轮重新赋值。
8. **`fd_set` 在循环里不重建。** POSIX 规定 `select` 返回后 `fd_set` 内容未指定
   （Linux 只保留就绪位，BSD 会清空）。代码只在进循环前 `FD_ZERO` / `FD_SET` 一次，
   在当前 Linux 上因为 `sockfd` 一直就绪而侥幸正确。
9. **阻塞 `connect` 没有超时，`O_NONBLOCK` 设得比它晚。** SYN 得不到应答时
   `connect` 按 TCP 重传表退避（Linux 默认 `net.ipv4.tcp_syn_retries = 6`，
   约两分钟），这段时间程序没有任何输出也无法中断。把 socket 切成非阻塞的动作
   发生在 `connect` **之后**，对它不起作用。

**资源与覆盖面的缺口**

10. **`sockfd` 从不 `close`。** 每次调用泄漏一个描述符，`connect` 失败的分支同样
    泄漏。
11. **`send` 的返回值不检查。** `send` 允许短写（POSIX：返回实际写出的字节数，
    可能小于请求值），剩余字节被丢弃，服务器收到半个请求。回环上 4 KiB 以内几乎
    不会发生，但对端窗口小、或请求被 `sprintf` 拼到接近 4096 字节时会。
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

16. **`select` 返回 -1 与返回 0 走同一条路。** 判据是 `if (!selection || ...) break;`，
    `selection == -1` 时同样 `break`，于是"读失败"（EINTR、描述符被关、
    `fd` 不合法得到 EBADF）与"5 秒内没有更多数据"在返回值上完全一样：调用方拿到
    0 和一段已经收到的前缀，无从分辨这是完整应答还是半截。依据是 POSIX 对
    `select` 的规定——超时返回 0，出错返回 -1 并置 `errno`；两者只能靠返回值与
    `errno` 区分，实现两个都没看。这一条在拆出 `http_collect_response` 之前只是
    "循环里的一个 break"，现在它是公开函数的契约缺口，所以单独记。

## 待办

第二阶段（2026-12-05 ~ 2026-12-12）按这个顺序推进，一天一条：

- [x] 拆成 `include/httpclient.h` + `libhttpclient.a` + 薄驱动（第一件，2026-12-05）
- [x] 把"拼请求"与"收应答"各暴露成一个函数，补固定输入的用例（2026-12-06；
      连带关闭第 3、4 条）
- [x] 修第 2 条（`gethostbyname` 返回 NULL 时终止）：三处守卫 + `test_api` 四项空输入
      （2026-12-07）。剩下一条要连带修的还没做：第 1 条不修，组合层就必须自己判空
- [ ] 修第 1 条：`socket()` / `connect()` 的 -1 不再被当描述符用（第 2 条的守卫因此
      可以退化成"只在解引用点拦"）
- [ ] 修第 5 条：初值改成 `malloc(1)` + `result[0] = '\0'`
- [ ] 加 `close`，把第 10 条的泄漏消掉（LSan 下跑一次真实请求）
- [ ] 修第 6、7、8 条：`F_GETFL | O_NONBLOCK`、每轮重设 `timeval`、
      每轮重建 `fd_set`
- [ ] 修第 16 条：`select` 返回 -1 单独判为失败（与第 4 条同一类，但需要一份
      "让 select 出错"的输入，不比第 4 条的 RST 好造）
- [ ] 收应答改成 `(buf, len, cap)` + 2 倍增长，并用固定长度应答量拷贝字节数，
      同时补上 `bench`
- [ ] 加超时：`connect` 用非阻塞 + `poll`，或 `SO_SNDTIMEO` / `SO_RCVTIMEO`
- [ ] 端口改成参数、加 URL 解析（scheme / host / port / path）
- [ ] 解析状态行与头部，认 `Content-Length` 与 chunked
- [ ] 主机名解析换 `getaddrinfo`（可重入、支持 IPv6、多地址回退）
