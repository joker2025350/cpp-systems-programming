# tcp-server —— epoll 边缘触发的 TCP 服务端

用 `epoll` 单线程接连接、读数据、打屏。没有线程、没有连接池、没有协议解析：
`accept` 之后把新 fd 切成非阻塞、以 `EPOLLET` 注册进 epoll 集合，来事件就在一个
循环里 `recv` 到接收缓冲区为空，每段字节按长度交出去打到标准输出。代码来自
`D:\8. TCP服务器\tcp_server.c`（2019 年的课程示例）。

**这是一个库了**（2026-12-13）：`include/tcpserver.h` 暴露十个函数——建 socket、
绑端口、listen、建 epoll 实例、注册、accept、读一次、读到空、切非阻塞、关闭——
`src/main.c` 退化成薄驱动，只链接 `libtcpserver.a`。

当前状态一句话：**收到事件后读到接收缓冲区为空，一次写入 65536 字节全部读出；
`accept` 与 `close` 的失败路径各有契约——errno 保留失败原因、失败的连接不漏描述符、
先从 epoll 集合删除再 close；驱动按 errno 分支处理 `epoll_wait` 的失败，并从
`events[i].events` 显式识别 `EPOLLERR` / `EPOLLHUP` 关闭连接（复位前到达的字节
先经 `drain` 交付）。**
2026-12-14 实测：同一份客户端（写 65536 个 `X`、沉默 300 毫秒、关）打两版服务端，
旧实现交付 3072 字节（3 行），新实现交付 65536 字节（64 行、66880 字节输出）。
已知缺陷 21 条里已修 10 条（第 1、2、3、4、5、6、7、8、9、17 条），其余 11 条在「已知局限」。
第二阶段按「待办」的顺序逐日推进，时间窗是 2026-12-13 ~ 2026-12-19。

## 目录结构

```
src/tcp-server/
├── Makefile                 all / lib / cli / test / check / sanitize / bench / clean
├── README.md                本文件
├── include/tcpserver.h      对外接口：10 个函数 + 3 个常量 + 2 个状态码 + 1 个回调类型
├── src/tcpserver.c          实现（只搬系统调用 + 读循环，不含 stdout）
├── src/main.c               薄驱动：参数、循环、按长度输出
└── tests/
    ├── test_api.c           44 项：接口契约 + 监听链路 + 非阻塞标志 + 失败通道（不碰网络）
    ├── test_loop.c          93 项：回环上的一对真实连接，含 65536 字节验收、EMFILE 与 RST 掩码
    └── smoke.sh             5 项：命令行行为（离线）
```

没有 `testdata/`：这个模块没有任何"字节数即语义"的固定输入——它读的是
socket 上流过来的字节，用例自己现写。

## 对外接口

十个函数，全部定义在 `include/tcpserver.h`。前四个与 `tcp_server_read` 是**一层
包装**：参数交给系统调用，返回值就是系统调用的返回值，`errno` 既不读也不改。
`tcp_server_accept`、`tcp_server_drain`、`tcp_server_set_nonblock`、
`tcp_server_close` 有契约：返回值分几档、每档含义、失败时已经做了什么清理，
由头文件定义。

| 函数 | 做什么 | 返回 |
|---|---|---|
| `tcp_server_socket(void)` | `socket(AF_INET, SOCK_STREAM, 0)` | fd，失败 -1 |
| `tcp_server_bind_any(int fd, int port)` | 填 `sockaddr_in`（`INADDR_ANY` + `htons((uint16_t)port)`）后 `bind` | `bind` 的结果 |
| `tcp_server_listen(int fd, int backlog)` | `listen` | `listen` 的结果 |
| `tcp_server_epoll_create(void)` | `epoll_create(1)` | epfd，失败 -1 |
| `tcp_server_epoll_add(int epfd, int fd, uint32_t events)` | `epoll_ctl(ADD)` | `epoll_ctl` 的结果（两处调用都检查它） |
| `tcp_server_accept(int listen_fd, int epfd)` | `accept` + 切 `O_NONBLOCK` + 按 `EPOLLIN \| EPOLLET` 注册 | **新连接 fd**；失败 -1 且 errno 保留原因，已清理 |
| `tcp_server_read(int fd, char *buf, size_t cap)` | `recv(..., cap, 0)` | `recv` 的原值：`>0` 字节数、`0` FIN、`-1` 错误 |
| `tcp_server_drain(int fd, char *buf, size_t cap, tcp_server_sink sink, void *ctx, size_t *total)` | 循环 `recv` 到接收缓冲区为空，每段交给 `sink` | `TCP_SERVER_EOF` / `TCP_SERVER_AGAIN` / -1 |
| `tcp_server_set_nonblock(int fd)` | `F_GETFL` → 按位或 `O_NONBLOCK` → `F_SETFL` | 0 成功，-1 失败 |
| `tcp_server_close(int fd, int epfd)` | 先 `epoll_ctl(DEL)` 再 `close` | 0 成功；-1 且 errno 是失败那一步的原因，DEL 失败也仍会 close |

三个常量：`TCP_SERVER_BUFFER_SIZE`（1024，单次读上限）、
`TCP_SERVER_EPOLL_EVENTS`（1024，`epoll_wait` 单次返回上限）、
`TCP_SERVER_BACKLOG`（5）。两个状态码：`TCP_SERVER_EOF`（0，对端 FIN）、
`TCP_SERVER_AGAIN`（1，读空了但连接可用）。一个类型：
`tcp_server_sink`，`void (*)(void *ctx, const char *buf, size_t len)`。

**为什么 `drain` 用回调而不是返回整个缓冲区。** 一次状态变化对应的字节数没有
上界（第 1 条修的正是这件事）。要求调用方提供一个"足够大"的缓冲区是把问题推给
上游；回调是流式交付，与容量无关。代价是调用方必须在下一次 `recv` 之前把这一段
处理完——`buf` 会被覆盖，这个指针不允许留存。

**为什么 `read` 和 `drain` 两个都留着。** 它们回答两个不同的问题：`read` 是
"这一次 `recv` 给了多少字节"，`drain` 是"这个就绪状态下一共有多少字节"。
前者是后者的构件，也是一些调用方真正需要的语义（按段做流式解析时，段边界来自
`recv` 的返回值，不是随便切的）。

**为什么还剩四个是包装。** 它们只是把一次系统调用交出去：`socket` / `bind` /
`listen` / `epoll_add` 的返回值就是那个系统调用的返回值，调用方自己看 `errno`。
`tcp_server_bind_any` 的 `port` 是 `int` 而不是 `uint16_t`（这样 70000 的截断
留在库里，而不是被调用方的类型系统假装拦住，第 14 条）。
2026-12-15 之前 `tcp_server_accept` 与 `tcp_server_close` 也在这个名单里，它们
正是第 3、4、5 条的落点：`accept` 的 -1 被继续交给 `set_nonblock` 与 `epoll_add`，
errno 被后一步覆盖成 `EBADF`，描述符耗尽（`EMFILE`）与非法 fd 再也分不开；
两处 `(void)` 把注册失败吞掉，连接"活着但不被服务"；`close` 先于 `DEL`，
`DEL` 打在已关闭的号上必然失败，而 `close` 之后号可被复用。现在这两个函数
各有契约（表后的头文件注释与第 8 节第 3、4、5 条）。

拆分前这些事全在 `main` 的 `for` 循环体里，中间没有任何可单独调用的函数，
于是"新连接该不该注册""这次读该不该读第二次"既没有入口也没有观测面。
「已知局限」里至少 7 条（第 1、2、3、6、7、8、9 条）在拆分之前只能靠起真实
对端碰运气复现；现在 `tests/test_loop.c` 在回环上逐条断言。

## 设计要点

**epoll 的两种触发模式。** 先给定义，因为整个模块的正确性都压在这一点上。

`epoll` 是 Linux 提供的 I/O 多路复用接口：把一个或多个文件描述符注册到一个
内核对象（epoll 实例）里，然后调用 `epoll_wait` 阻塞等待，直到其中至少一个
"就绪"。**就绪（readiness）** 指 fd 上的某个操作现在可以不阻塞地完成——
对读来说就是接收缓冲区非空，对写来说就是发送缓冲区有空间。

触发模式决定"同一个就绪状态要报告几次"：

- **水平触发（level-triggered，LT）**：默认模式。只要条件成立（接收缓冲区非空），
  每次 `epoll_wait` 都报告这个 fd。没读完不要紧，下次还会报。
- **边缘触发（edge-triggered，ET）**：只在条件从**不成立变为成立**的那一刻报告一次。
  上报之后，即使缓冲区里还有数据，只要没有新的数据到达，就不会再报。

于是 ET 的使用约束是硬性的：**收到事件后必须循环 `recv` 直到返回 `EAGAIN`**，
把这一次"变为可读"所对应的数据全部取走。`epoll(7)` 的
"Level-triggered and edge-triggered" 一节把这个约束写在明面上，并且要求
配合非阻塞 fd——否则循环会在最后那次读上永久阻塞。

**2026-12-14 之前这段代码两条都没做**：`EPOLLET` 注册了，但每次事件只 `recv`
一次，clientfd 也从未切成 `O_NONBLOCK`（文件包了 `<fcntl.h>`，一次都没用）。
它的行为因此是"每次状态变化最多取 1024 字节"。一次写入 16384 字节（对端之后
不再发任何字节），服务端只输出两行、每行 1024 字节，剩余 14336 字节永久滞留：

```
$ ./bin/tcp-server 19004 &          # 服务端
$ ./tcp-client 19004                # 写 16384 字节 'X'，沉默 300 ms，关
=== 服务端输出：2 行，共 2090 字节（每行 1044 字符）===
Recv: XXXX...（1024 个）, 1024 byte(s)
Recv: XXXX...（1024 个）, 1024 byte(s)
```

为什么是 2 行而不是 1 行：内核把这 16384 字节按 MSS 分成了两个报文段，
每段到达都构成一次"空 → 非空"的变化。这恰好说明 ET 的语义是
"按状态变化计数"，不是"按数据量计数"——第一次变化给 1024，第二次变化再给 1024，
之后没有第三次变化，剩下的 14336 永远读不到。

现在两条都做了：`tcp_server_accept` 里 `accept` 之后立刻
`tcp_server_set_nonblock`，驱动用 `tcp_server_drain` 读到 `EAGAIN`。同一份
客户端（写 65536 字节、沉默 300 毫秒、关）在新旧两版上的差别是可以量的：

| | 服务端输出 | 交付的 `X` 个数 |
|---|---|---|
| 2026-12-13 的实现 | 3 行 / 3135 字节 | **3072**（剩 62464 永久滞留） |
| 2026-12-14 的实现 | 64 行 / 66880 字节 | **65536** |

旧实现这次是 3 行而不是 2 行，因为客户端分 16 次 `write` 发；内核把这些写合并
成了 3 次"空 → 非空"的变化，于是只取了 3×1024。这个数字比 2 行更能说明
"按状态变化计数"：16 次写、3 次事件、3 KiB 交付，与发了多少字节无关。
新实现不管分成几次写，一次 `drain` 就把 65536 全部取走。

`tests/test_loop.c` 把这条语义做成了可以重复跑的对照实验：两只监听 fd 上都
挂着待 `accept` 的连接（这个就绪状态能"卡住"），水平触发的那只连续三次
`epoll_wait` 都报告，边缘触发的那只报一次就沉默。而"沉默"不等于"没数据"——
紧接着的 `read` 还能把剩下 3072 字节读回来。

**5 毫秒超时。** `epoll_wait(epfd, events, TCP_SERVER_EPOLL_EVENTS, 5)` 的第四个参数
是超时（毫秒），5 表示"最多等 5 毫秒就返回，即使没有事件"。这个程序没有任何
定时任务，所以超时的唯一作用是让主循环每 5 毫秒空转一圈。实测 2 秒内
`epoll_wait` 被调用 391 次（约 195 次/秒），与 1000/5 吻合（第 5 节）。

**`listen` 的 backlog 是 5。** `listen(fd, backlog)` 的第二个参数限制的是
"已完成三次握手、等待 `accept` 取走"的连接队列长度（Linux 上取
`min(backlog, net.core.somaxconn)`，`listen(2)` 的 NOTES 一节说明了这一点）。
backlog 取 5 意味着同时有 6 个连接在握手完成后来不及被 `accept`，第 7 个的 SYN
就可能被丢弃、由对端重传。这个数值与"百万并发"的标题是矛盾的。

**单线程、无连接状态。** 每个连接除了 fd 号之外没有任何状态：不记录对端地址、
不记录已读字节数、不记录最后一次活动时间。所以既做不了空闲回收，也没法在
一次读不完时暂存半条消息。这个"无状态"是后面所有容量类缺陷的根源。

2026-12-14 修第 1 条时没有引入每连接状态，因为它不需要：读到空这件事的状态
（"还能读多少"）活在 `tcp_server_drain` 的栈上，一段读完立刻交出去，缓冲区不留
残留。需要跨事件保留的东西在这个模块里不存在——没有协议分帧，就没有"半条消息"
这个概念。**这也是第 17 条在本模块的落点：不是补一个暂存结构，而是让"读到的字节
在被覆盖之前就已经交付"**，于是"读到哪了"不再需要记住。真正要按连接存状态的是
空闲回收与限速，那两条还没做。

**`epoll_wait` 的 -1 与 `EPOLLERR` / `EPOLLHUP`。** 这两个缺陷（第 8、9 条）都在
驱动里，但依据在 `epoll(7)` 的接口契约：

- `epoll_wait` 返回 -1 并置 `errno`。`EINTR` 的定义是"被信号打断，调用方重试即可"
  （`signal(7)`），重试不会丢失任何状态；其余原因（`EBADF` = epfd 不是有效的
  epoll 实例、`EINVAL` = epfd 无效或 `maxevents <= 0`、`EFAULT` = 事件数组地址
  不可写）是持续性错误——**立刻重试会以同样的原因再返回 -1**，旧代码无条件
  `continue`，循环因此变成纯空转：CPU 占满、不服务任何连接、也不报告原因。
  现在 `EINTR` 才 `continue`，其余 `perror("epoll_wait")` 后以退出码 5 退出。
- `EPOLLERR` / `EPOLLHUP` 是"这个 fd 上出错 / 对端已挂断"的事件位，
  `epoll(7)` 的 `EPOLLERR` 一节明文规定它们**不受注册 `events` 掩码影响、只要
  发生就一定报告**。因此即使只按 `EPOLLIN | EPOLLET` 注册，对端复位时
  `events[i].events` 里也会出现它们。驱动旧代码从不读 `events` 字段，只按
  `data.fd` 分支，容错完全依赖"随后 `recv` 会返回 0 或 -1"这条间接路径——
  行为碰巧对，依据却是另一条机制。现在直接检查
  `(mask & (EPOLLERR | EPOLLHUP)) != 0`：即便 `drain` 返回 `TCP_SERVER_AGAIN`
  也会关闭连接。**关闭之前仍然先 `drain`**：实测对端发 5 字节后 `SO_LINGER(1,0)`
  关闭（发 RST）时，内核报告的掩码是 `EPOLLIN | EPOLLERR | EPOLLHUP`，且这 5
  字节先由 `recv` 返回、随后才返回 -1 / `ECONNRESET`；若一见 `ERR|HUP` 就
  `close`，这 5 字节会随连接一起丢掉。这个顺序是 2026-12-16 由变异 m2（直接
  `close` 不 `drain`）验证的：服务端输出里少了 `Recv: hello, 5 byte(s)` 这一行。

**库不写 stdout。** 与 dns-client 2026-11-29 同一条规矩：库只返回事实
（读到了多少字节），怎么打印由调用方决定。拆库时那行 `printf` 从读路径
搬到了 `src/main.c`，`nm -u bin/libtcpserver.a` 里因此没有 `printf`。

**输出按长度而不是按 NUL。** 这是第 7 条的修法，在 `src/main.c` 的 `print_chunk`：
`fwrite(buf, 1, len, stdout)`。它同时取代了两个旧行为——`printf("%s")` 越界读
（C11 7.21.6.1p8 要求 `%s` 的参数指向以空字符结尾的字符数组），以及
`printf("%s")` 遇到数据里的 0 字节就截断。**这条不是"顺手修"**：循环读起来之后，
同一张 1024 字节的缓冲区会被下一段覆盖，原来"缓冲区恰好有个 0"的侥幸在满读时
必然失效（第 1 条一改，第 7 条就从"潜在 UB"变成"每次满读都触发"）。

## 构建

```bash
cd src/tcp-server
make              # bin/libtcpserver.a + bin/tcp-server
make lib          # 只建 bin/libtcpserver.a
make cli          # 只建 bin/tcp-server
make test         # 44 + 83 项，全部链接 libtcpserver.a
make check        # tests/smoke.sh（5 项，离线）
make sanitize     # ASan + UBSan 重建并跑 test 与 check，产物在 bin/sanitize/
make bench        # 暂无可比吞吐，打印原因后正常退出
make clean
```

用法：

```bash
./bin/tcp-server 9000
```

唯一的参数是监听端口，绑 `INADDR_ANY`。缺参数时打印 `Param Error` 并
`return -1`（退出状态 255）。`bind` 失败退出 2，`listen` 失败退出 3，
监听 fd 的 `epoll_ctl(ADD)` 失败退出 4（2026-12-15 新增，第 4 条），
`epoll_wait` 以 `EINTR` 以外的原因失败退出 5（2026-12-16 新增，第 8 条，
stderr 为 `epoll_wait: <strerror>`）。运行中 `accept` 返回 `EMFILE` / `ENFILE`
时驱动睡 50 毫秒再试（第 3 条）。

**这里没有 feature test macro，是实测的结果而不是照搬。** gcc 11.4.0 /
glibc 2.35 上三种组合都是零警告：不给任何宏、只给 `-D_POSIX_C_SOURCE=200809L`、
给 `-D_DEFAULT_SOURCE`。原因是本文件用到的东西——`socket` / `bind` / `listen` /
`accept` / `recv`（`<sys/socket.h>`）、`close`（`<unistd.h>`）、`epoll_*`
（`<sys/epoll.h>`）、`htons`（`<arpa/inet.h>`）、`fcntl` / `F_GETFL` / `F_SETFL` /
`O_NONBLOCK`（`<fcntl.h>`，2026-12-14 新引入）——在 glibc 的头文件里都是
无条件声明，不受 `__USE_MISC` 控制。dns-client 必须给 `-D_DEFAULT_SOURCE`，
是因为它用的 `random` / `srandom` / `bzero` 确实藏在 `__USE_MISC` 之后；
**那条经验不能整体照搬**，这次是编译一遍确认的。加 `fcntl` 那天又编了一遍三种
组合，仍然零警告。

例外有两处，都只加在单个目标上，库本身仍然零宏：

- `tests/test_loop.c`：它要等 100 毫秒的沉默期，用 `nanosleep` 实现，而
  `nanosleep` / `struct timespec` / `alarm` / `signal` 里前两个要
  `_POSIX_C_SOURCE >= 199309L`，`alarm` 要 200112L。`-std=c11` 打开
  `__STRICT_ANSI__`，严格模式下 glibc 不给任何 `_POSIX_C_SOURCE`，不定义这个宏时
  `nanosleep` 是隐式声明（C11 6.5.2.2p6 起不允许，实测 1 条 error）。
  （2026-12-15 起它还用了 `getrlimit` / `setrlimit`、`opendir` / `readdir`，
  同样由这个宏声明。）
- `src/main.c`：2026-12-15 在 `EMFILE` 分支用 `nanosleep` 退避 50 毫秒，
  `main.o` 单独带 `-D_POSIX_C_SOURCE=200809L`（Makefile 里目标专属的
  `CPPFLAGS +=`）。驱动不是库的一部分。

## 测试与验证

环境：WSL2 上的 Ubuntu 22.04，Linux 6.18.58.1 / gcc 11.4.0（内网 Ubuntu 服务器
在这台机器所在网段上 banner 之前就断连，与 12-10 ~ 12-12 相同）。

| 项目 | 结果 |
|---|---|
| 默认构建 | 0 条警告（`-std=c11 -Wall -Wextra -Wconversion -O2 -g`） |
| 加严构建 | 0 条警告（再叠加 `-Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wsign-conversion`，合计十二个 `-W`） |
| `make test` | **137 项**（`test_api` 44 + `test_loop` 93），0 失败 |
| `make check` | 5 项，0 失败 |
| `make sanitize` | 0 条警告，137 + 5 项全过，无 ASan/UBSan 报告 |
| `nm -g --defined-only libtcpserver.a` | 恰好十个 `T`：与头文件一一对应 |
| 驱动链接行 | 只有 `main.o libtcpserver.a`，没有模块源码 |
| `nm -u libtcpserver.a` | 没有 `printf`（库不碰 stdout） |
| 拆分前后等价性 | 同一份客户端写 16384 字节：旧实现 2 行 / 2090 字节，新实现 2 行 / 2090 字节，**逐字节相同**（2026-12-13） |
| 一次写 65536 字节（2026-12-14） | 旧实现 3 行 / 交付 3072；新实现 **64 行 / 66880 字节 / 交付 65536** |
| `drain` 的段数 | 65536 字节 → 64 段，每段都是满的 1024（实测两次：4096 → 4 段） |
| 变异检验（2026-12-14） | 四处退化分别命中 4 / 12 / 1 / 1 项（见下） |
| 变异检验（2026-12-15） | 五处退化分别命中 1 / 8 / 2 / 1 / 1 项（见「实现记录 12-15」） |
| RST 掩码（2026-12-16） | 对端写 5 字节后 `SO_LINGER(1,0)` 关闭：`epoll_wait` 掩码 `0x19` = `EPOLLIN \| EPOLLERR \| EPOLLHUP`，`drain` 先交付 5 字节再返回 -1 / `ECONNRESET` |
| 驱动 e2e（2026-12-16） | RST 后服务端输出 `hello` 与下一连接的 `after-rst`、fd 数 5 → 5、进程存活；`epoll_wait` 首次 `EINTR` 重试后正常服务；首次 `EBADF` 退出 5 且 stderr `epoll_wait: Bad file descriptor` |
| 空转计数 | 2 秒内 `epoll_wait` 391 次（≈195/秒，2026-11-25 测，超时仍是 5 毫秒） |
| 端口被占 | 第二个实例 `bind` 失败，stderr `bind: Address already in use`，退出码 2 |

`test_api` 的 44 项里，两条仍钉的是**当前**行为而不是期望行为，修掉对应缺陷时
要改写：端口 70000 被静默截成 4464（第 14 条）、`bind(-1)` 得到 `EBADF`
而不是在库这一层被拦下（第 10 条）。同一个 fd 重复 `ADD` 得到 `EEXIST` 那两项
钉的是包装函数的返回值可信（`epoll_ctl` 的原值），第 4 条修的是调用方有没有
看它。另有 10 项钉 `tcp_server_set_nonblock`：socket 与字符设备两条内核路径各测
一次（`sock_fcntl` 与 `setfl()` 是两段实现），以及"按位或而不是覆盖"——构造一个
"有 `O_APPEND`、没有 `O_NONBLOCK`"的标志字，设完之后两者都必须在。`O_NONBLOCK`
那项覆盖式写法也会通过，只有 `O_APPEND` 那项能分辨。2026-12-15 加的 8 项是三个
失败通道里不需要真实连接的那半：`ADD` 到无效 epfd 得到 `EBADF`、`accept(-1)`
直接返回 -1 且 errno 是 `EBADF`、对未注册 socket 调 `tcp_server_close` 时 DEL 的
`ENOENT` 被报告而 fd 仍被关闭。

`test_loop` 的 93 项覆盖：`tcp_server_read` 的单次语义（一次给 1024、剩 3072、
第三次 -1/`EAGAIN`）、`tcp_server_drain` 的三种出口（`AGAIN` / `EOF` / `-1`
配 `EINVAL`）、`cap = 0` 被挡住、`sink = NULL` 时仍累计字节数、**65536 字节一次
读完且沉默期内无残留**、`accept` 返回的 fd 已带 `O_NONBLOCK`、LT 与 ET 的三次 /
一次对照、FIN 之后 `read` 返回 0、`tcp_server_close` 返回 0 且 fd 已失效、集合里
没有这项、监听 fd 关闭后 `accept` 返回 `EBADF` 且集合不变。2026-12-15 加的是
两个需要真实连接的状态：**EMFILE**（把 `RLIMIT_NOFILE` 软限压到 64 并用
`/dev/null` 占满描述符表 → `accept` 返回 -1 且 errno 是 `EMFILE`，集合不变；
关掉一个占位 fd 后同一个监听 fd 接上排队的连接、数据可读事件照常报告）与
**注册失败回收**（传无效 epfd 让 `epoll_ctl(ADD)` 以 `EBADF` 失败 → `accept`
返回 -1 并保留 `EBADF`，`/proc/self/fd` 的计数前后相同，即刚 accept 到的 fd
已被关闭）。它不需要 fork：两端在同一个进程里，`connect` 在 backlog 里排着，
`accept` 把它取走，顺序完全确定。2026-12-16 加的 10 项是第 9 条的靶子：客户端
写 5 字节后设 `SO_LINGER{1,0}` 关闭（发 RST）→ `epoll_wait` 报告就绪、掩码同时
含 `EPOLLERR` 与 `EPOLLHUP`（注册掩码只有 `EPOLLIN | EPOLLET`，这是协议层的
明文规定而不是巧合）→ `drain` 先把 5 字节交付给 sink，再返回 -1 / `ECONNRESET`。
驱动依据的正是这个掩码与"先交付后报错"的顺序；驱动层的分支本身在进程外验证，
见「实现记录 12-16」。

**墙钟上限 20 秒，`SIGALRM` 的处置写在用例里。** 写 65536 字节那一步在"接收方
完全不读"的坏实现下会阻塞在 `write` 里（客户端 fd 是阻塞的），进程会挂住而不是
失败。处置函数打印一行后 `_exit(142)`——`_exit` 与 `write` 是 POSIX 的异步信号
安全函数，`printf` 不是。这条兜底在变异 m4 上真的用到了（见下）。

**`test_loop` 里有一条被实测推翻的假设，写在这里免得再犯。** 第一版用例去
`epoll_wait` 返回的 `events.events` 里找 `EPOLLET` 位，结果 FAIL：内核返回的
事件掩码来自该 fd 的 `poll` 回调（`EPOLLIN` / `EPOLLOUT` / `EPOLLERR` /
`EPOLLHUP`），`EPOLLET` 是注册在 interest list 里的模式位，**不随事件返回**。
也就是说"注册成 ET 了没有"在 `epoll_wait` 这一侧没有观测面，只有行为
（报几次）有。判据改成上面那个 LT / ET 对照实验。

`smoke.sh` 的 5 项钉的是与网络无关的事实：二进制能起、缺参数退出码非 0（实测 255）、
缺参数输出恰为 `Param Error`、重复调用退出码一致、给了端口后进入监听循环而不是
自己退出（用端口 0 让内核分配，因此不会有"端口被占"的偶发失败；`timeout 1` 的
退出码 124 表示到点被杀，也就是进程一直活着）。**这 5 项不验证 accept、不验证
读写、不验证连接关闭**——那部分在 `make test` 里，理由见 `tests/smoke.sh` 文件头。
2026-12-14 的输出方式从 `printf("%s")` 换成 `printf` + `fwrite` + `printf` 之后，
这 5 项照旧全过——它们断言的是"启动后无输出"，与输出格式无关。

等价性对照的做法（2026-12-13，仍然可重跑）：从 `git show HEAD:src/tcp-server/src/tcp_server.c`
导出旧实现，在同一台机器上编出 `old-server`，与新的 `bin/tcp-server` 各起一次、
各接一个写 16384 字节的客户端，把 stdout 重定向到文件后 `cmp`。两边都是 2 行、
每行 1044 字符、合计 2090 字节，逐字节相同——拆分没有改变任何一处运行行为。
客户端只做三件事：`connect`、`write` 16384 个 `'X'`、沉默 300 毫秒后 `close`。
服务端输出要先 `stdbuf -o0`——重定向到文件时 `stdout` 是全缓冲，被 `SIGTERM`
杀掉时缓冲区里的内容会丢掉，这一步不做会看到"服务端什么都没收到"的假象。
2026-12-14 的 65536 字节对照用的是同一份客户端（第二个参数给字节数），同一套
`stdbuf` + `kill` 流程。

**变异检验：把修好的四处各改坏一次，看用例报不报。**

| 变异 | 改法 | 结果 |
|---|---|---|
| m1 | `drain` 里 `rc = TCP_SERVER_AGAIN` 改成 `TCP_SERVER_EOF` | `test_loop` 4 项 FAIL |
| m2 | `drain` 里读完整段后的 `continue` 改成 `break`（只读一段） | `test_loop` 12 项 FAIL |
| m3 | `set_nonblock` 的 `F_SETFL(fd, flags \| O_NONBLOCK)` 改成 `F_SETFL(fd, O_NONBLOCK)` | `test_api` 1 项 FAIL（`O_APPEND` 那项；`O_NONBLOCK` 那项照过） |
| m4 | `accept` 里删掉 `tcp_server_set_nonblock(clientfd)` | `test_loop` 1 项 FAIL，随后 `SIGALRM` 兜底 `_exit(142)` |

四条读法：

- **m1 的 4 项说明"读空"与"断开"在用例里是两条独立断言**，不是一条判断的两面。
- **m2 的 12 项说明第 1 条的验收不止一条路径**：段数、总字节、沉默期无事件，
  以及那组"`read` 只给 1024 / `drain` 给 4096"的对照，全都会跟着报。
- **m3 只有 1 项**，正是"覆盖 vs 按位或"这条缺陷在字符设备上的观测面：
  `O_NONBLOCK` 那项两种写法都通过，只有 `O_APPEND` 能分辨。这是 2026-12-10 在
  http-client 上得到的结论在另一个模块重演。
- **m4 不是 FAIL 而是退出码 142**：fd 回到阻塞态之后，无数据的那次 `read` 会
  挂住，用例不是"判断错"而是"回不来"。`alarm(20)` 的处置把它变成 142。
  这条同时证明第 2 条是第 1、6 条的前提——没有非阻塞 fd，"读到 EAGAIN" 这个
  约定本身无法成立。

脚本里有一件事是必须的：**每个变异单独一个目录，并且 `cmp` 确认变异真的发生了**
（2026-12-12 记的教训：`sed` 模式写错、`awk` 提前退出，三份"变异"跑的都是未改动
的二进制，日志全绿，看起来像"用例抓不住变异"）。

## 性能

能直接量出来的只有空转成本：`epoll_wait` 超时 5 毫秒，无事件时每秒唤醒 195 次
（实测 391 次 / 2 秒）。每次唤醒的代价是两次系统调用（`epoll_wait` 返回 0、
`for` 循环不进入、再调一次），空载时 CPU 占用不是 0，而是一个可以算出来的常数。
把超时改成 -1（永久阻塞）在"没有定时任务"的前提下是等价且更省的正确做法。

吞吐方面仍然没有可比的数字，但瓶颈的位置变了。2026-12-13 之前是两件事叠加：
每次事件最多取 1024 字节（数据留在内核里，吞吐被"每事件 1 KiB"钉死），以及
每段一次 `printf("%s")`。第 1、2 条修完之后前一半没了——一次事件能把接收缓冲区
读空（65536 字节实测 64 段），所以现在剩下的瓶颈只有输出：每段一次
`printf` + `fwrite` + `printf`，走 stdio 的锁与格式化，比 `recv` 本身贵一个
数量级。**`make bench` 因此仍然只打印原因**：量出来的会是 stdio 的速度，
与网络栈无关。真正要量吞吐，得先把输出改成有界缓冲并搬出读路径（第 18 条）。

## 实现记录

### 2026-11-25 入库

从课程示例搬进仓库，只做让它在零警告前提下构建所需的编译层改动，
运行行为与原始示例相同（逐条写在 `src/tcp_server.c` 的文件头，该文件已在
2026-12-13 拆掉，内容见 git 历史）：

| 改动 | 原因 |
|---|---|
| 补 `<unistd.h>` 与 `<sys/socket.h>` | `close` 原本无声明，`-std=c11` 下隐式声明是错误（C11 6.5.2.2p6）；`socket` 等的声明原先是靠间接包含链碰巧拿到的 |
| 用宏 `TCP_SERVER_PTHREAD`（默认 0）同时管住 `client_routine` 的定义与 `main` 里的 pthread 分支 | 原文把定义留在 `#if 0` 块外、调用关在块内，函数没有调用点：不加 `static` 触发 `-Wmissing-prototypes`，加了 `static` 触发 `-Wunused-function`，两条路都过不去。与原文的 `#if 0` 等价，那段代码依旧不参与构建 |
| 显式转换五处：`htons((uint16_t)port)`、两处 `(socklen_t)sizeof(...)`、两处 `(int)recv(..., (size_t)BUFFER_LENGTH, 0)` | `-Wconversion` / `-Wsign-conversion`。转换不改变任何一处的结果（`recv` 的返回值域是 [-1, 1024]，落在 `int` 里） |

### 2026-12-13 拆库

`src/tcp_server.c` 拆成 `include/tcpserver.h` + `src/tcpserver.c` + 152 行的
`src/main.c`（其中 60 行是那段不参与构建的 pthread 代码）。函数体逐行沿用，
签名是新起的（原文全是 `main` 的内联语句，没有函数可搬），缺陷 0 条修复。

| 改动 | 原因 |
|---|---|
| 八个函数把系统调用各自包一层，返回值原样 | 拆分是为了给"注册"和"读一次"一个可调用的入口与返回值；包装成"契约"（收敛错误码、把 `-1` 换成 `-2`）属于第 3、4、10、11 条的修法，会与当天的验收条件纠缠 |
| `printf` 留在驱动 | 库不写 stdout（与 dns-client 2026-11-29 同一条规矩）。**不是修第 7 条**：`%s` 依赖 NUL、`read` 不补 NUL，UB 换了个文件而已 |
| `TCP_SERVER_PTHREAD` 与那段 pthread 代码留在 `src/main.c` | 它不参与构建，是"原文作者想做但关掉了"的痕迹，也是第 19~21 条的载体。搬到库里反而会让一段死代码进入库 |
| `tcp_server_bind_any` 的 `port` 用 `int` | 保留第 14 条的截断位置。改成 `uint16_t` 只是把截断挪到调用处，缺陷仍在，且看起来像修过了 |

三条机械验收，都能在 CI 里重跑：

1. `nm -g --defined-only bin/libtcpserver.a` 的 `T` 符号恰好是头文件里那八个；
2. 驱动链接行只有 `main.o libtcpserver.a`（`make -n cli` 看得到），没有模块源码；
3. 同一份客户端打同一个服务端，拆分前后 stdout 逐字节相同（2090 字节）。

**一条经验（可复用）：模式位没有观测面，行为才有。** 想断言"这个 fd 注册成
ET 了"，`epoll_wait` 的返回里找不到答案（见第 5 节）；能钉住的只有"同一个
就绪状态被报了几次"。这类"我想验的是配置，平台只暴露行为"的地方，
判据要按行为写，并且**对照组必须与被测组只差一个变量**（这次是同一类
监听 fd，只差注册掩码）。

### 2026-12-14 修第 1、2、6、7、17 条

这五条是同一件事的五个面。一次状态变化对应的字节必须一次取完（第 1 条），
前提是非阻塞 fd（第 2 条）；循环里要分清"读空"与"出错"（第 6 条）；字节数
可能超过任何固定缓冲区，所以交付方式是流式的（第 17 条）；一旦循环复用同一张
缓冲区，原来的 `printf("%s")` 就必然越界（第 7 条）。

| 改动 | 原因 |
|---|---|
| 新增 `tcp_server_set_nonblock(int fd)`：`F_GETFL` → 按位或 `O_NONBLOCK` → `F_SETFL` | 第 2 条。用按位或而不是 `F_SETFL(fd, O_NONBLOCK)`，后者会清掉已有的 `O_APPEND` / `O_ASYNC` 等位——与 http-client 2026-12-10 的第 6 条同一个坑 |
| `tcp_server_accept` 在 `accept` 之后、注册之前切非阻塞 | 第 2 条的落点。切成"库负责"而不是"调用方负责"，是因为 ET 注册与"必须读到空"是一体的，分开做迟早有人只做一半。返回值仍是 `accept` 的结果（第 3 条未修） |
| 新增 `tcp_server_drain(fd, buf, cap, sink, ctx, total)`：循环 `recv` 到 `EAGAIN` / FIN / 真错误 | 第 1 条。`EINTR` 内部重试（`signal(7)`：被打断，重试即可）；`EAGAIN` 返回 `TCP_SERVER_AGAIN`；`0` 返回 `TCP_SERVER_EOF`；其余 `-1` 且 `errno` 原样 |
| 驱动改判 `drain` 的返回值：只有 `EOF` 与 `-1` 才 `close` | 第 6 条。入库态 `len < 0` 与 `len == 0` 走同一出口；非阻塞之后"读空"会被当成断开，一个活连接第一次读完就被自己关掉 |
| `print_chunk` 用 `printf` + `fwrite(buf, 1, len, stdout)` + `printf` | 第 7 条。`%s` 依赖 NUL（C11 7.21.6.1p8），`recv` 不补；`fwrite` 按长度写，既不依赖 NUL，也不因为数据里有 0 字节而截断 |
| 新增 `tcp_server_sink` 回调类型与 `TCP_SERVER_EOF` / `TCP_SERVER_AGAIN` 两个状态码 | 第 17 条：不引入每连接状态，用"读到就立刻交付"代替"暂存"。回调参数是观测面，`ctx` 是记录的位置（用例用它数段数与字节数） |

**为什么第 7 条必须和它们一起改，不是顺手修。** 入库态每次事件都用一张全新的
`char buffer[1024] = {0}`，所以 `printf("%s")` 在"读不满 1024"时总能在数组内碰到
那个 0。循环读起来之后同一张缓冲区会被下一段覆盖，满读时数组里一个 0 都没有，
`%s` 就必然越界——从"换编译器可能出问题"变成"每次满读都触发"。判据是
2026-12-06 在 http-client 上用过的那个：**修法有没有牵连到返回值语义**。
这里牵连的是"输出这一侧能不能按长度写"；不按长度写，第 1 条的修法自己就带来
一条新的 UB。

三条机械验收：

1. `nm -g --defined-only bin/libtcpserver.a` 的 `T` 符号恰好十个，与头文件一一对应；
2. `nm -u bin/libtcpserver.a` 仍然没有 `printf`（库不碰 stdout，输出在驱动）；
3. 同一份客户端（写 65536 字节、沉默 300 毫秒、关）打新旧两版：
   旧实现交付 3072，新实现交付 65536。

**一条经验（可复用）：一条缺陷修完，要问"它原来遮住了什么"。**
第 1 条遮住了第 7 条——单次读加每事件零初始化的缓冲区，让 `%s` 看起来没事。
把第 1 条修好，第 7 条立刻从"潜在"变成"必然"。所以修一组相互关联的缺陷时，
先列出"原来的侥幸依赖哪几个条件"，再看新写法还留不留这些条件。

### 2026-12-15 修第 3、4、5 条

这三条都是"出错路径没有人看"：`accept` 失败后 errno 被后续调用覆盖，两处
`epoll_ctl` 的返回值被 `(void)` 吞掉，`close` 排在 `DEL` 前面。它们改变的是
库的失败通道，所以三处一起做；`tcp_server_close` 的返回值语义（原来是"那个
注定失败的 DEL 的结果"，现在是"0 或 -1+errno"）随之改变，旧的"钉当前行为"
断言改写成正面断言。

| 改动 | 原因 |
|---|---|
| `tcp_server_accept`：`accept` 返回 -1 时直接返回 -1，不再调用 `set_nonblock` / `epoll_add` | 第 3 条。旧路径下 accept 的 `EMFILE` 会被 `set_nonblock(-1)` 的 `EBADF` 覆盖，调用方分不出"描述符耗尽"和"fd 无效" |
| `tcp_server_accept`：`set_nonblock` 失败与 `epoll_add` 失败都 `close(clientfd)`、保存 errno 后返回 -1 | 第 4 条。失败若不关 fd，每失败一次漏一个描述符——而描述符不够（`EMFILE`）恰是失败高发的时候；注册失败的连接"活着但不被服务" |
| `tcp_server_accept` 头文件写明三档返回与 errno 来源；`EMFILE` / `ENFILE` 时调用方应退避 | 第 3 条需要调用方能按 errno 分支；监听 fd 仍可读，不该忙等 |
| 驱动：监听 fd 的 `epoll_ctl(ADD)` 检查返回值，失败 `perror` 并以退出码 4 退出 | 第 4 条三处调用点之一。失败意味着进程活着却永远收不到连接 |
| 驱动：`tcp_server_accept` 返回 -1 时看 errno，`EMFILE` / `ENFILE` 睡 50 毫秒再试，其余下一轮 | 第 3 条的"退避"。监听 fd 水平触发仍就绪，不睡会 100% 占满 CPU。`nanosleep` 让 `main.o` 单独带 `-D_POSIX_C_SOURCE=200809L`，库仍然零宏 |
| 驱动：`tcp_server_close` 失败时 `perror("tcp_server_close")` | 第 4 条：DEL 与 close 的失败都要有出口 |
| `tcp_server_close`：先 `epoll_ctl(DEL)` 再 `close`；DEL 失败仍 `close`，返回 -1 且 errno 是失败那一步 | 第 5 条。旧顺序下 DEL 打在已关闭的号上必然 EBADF，且 POSIX `close()` 之后号可被复用，DEL 可能删掉新连接的注册；第 4 条要求 DEL 失败可报告，何况不能因为集合操作失败就漏描述符 |

**库的公开入口没变（仍是十个），变的是 `accept` 与 `close` 的返回值契约。**
所以 `nm` 的机械验收照旧，头文件注释与接口表改了。

**用例为什么必须制造 `EMFILE`。** 变异 m1（去掉 `if (clientfd < 0) return -1;`，
恢复旧行为）只命中 1 项且命中在 EMFILE 用例上：`accept(-1)` 那两项在旧行为下
照样通过，因为 `accept(-1)` 的 errno 本来就是 `EBADF`，被后面覆盖成 `EBADF`
看不出差别；只有 `EMFILE` 会被覆盖成 `EBADF`。换言之**这条缺陷的观测面只有在
"accept 的原 errno 不是 EBADF"时才存在**。

**`epoll_ctl(DEL)` 打在一个不能进 epoll 的文件上是 `EPERM`，不是 `ENOENT`。**
第一版"DEL 未注册 fd → ENOENT"用 `/dev/null` 做靶子，实测 errno = 1
（`EPERM`）——内核在查成员关系之前先拒绝这个文件类型。换成未注册的 socket
才是 `ENOENT`。测试靶子选错会让"errno 保留"那条断言报错，而实现是对的。

**变异检验（五处，各改坏一次）：**

| 变异 | 改法 | 结果 |
|---|---|---|
| m1 | `accept` 失败不提前返回（继续走 `set_nonblock` / `epoll_add`） | `test_loop` 1 项 FAIL（EMFILE 的 errno 被覆盖） |
| m2 | `epoll_add` 的返回值不再检查（条件恒假） | `test_loop` 8 项 FAIL（连接未注册，事件报告全部落空） |
| m3 | 恢复旧顺序：先 `close` 再 `epoll_ctl(DEL)` | `test_api` 1 项 + `test_loop` 1 项 FAIL |
| m4 | `close` 里忽略 DEL 的失败（只在 DEL 成功时返回 -1） | `test_api` 1 项 FAIL（DEL 未注册 fd 应返回 -1） |
| m5 | `epoll_add` 失败分支不 `close(clientfd)` | `test_loop` 1 项 FAIL（fd 计数 +1） |

四条读法：

- **m1 只有 1 项**，说明第 3 条的验收完全落在 EMFILE 这个"原 errno 不是 EBADF"
  的场景上（见上）。
- **m2 有 8 项**：注册被跳过之后，后面每一组依赖"事件能到达"的用例跟着垮，
  说明注册是整条链路的入口，不是一条孤立断言。
- **m3 命中两处**：`test_api` 靠 DEL 自己的 errno 分辨顺序（先 close 时 `DEL`
  得 `EBADF`），`test_loop` 靠返回值（旧顺序返回 -1）。一个测 errno、一个测
  返回值，两条一起才能钉住"顺序改了且结果如实返回"。
- **m4 / m5 各 1 项**，分别对应"DEL 失败被报告"与"注册失败不漏 fd"这两个
  新断言；没有这两个断言，删掉对应代码其余 126 项全绿。

### 2026-12-16 修第 8、9 条

这两条都在 `src/main.c`（驱动），库 `libtcpserver.a` 一行未改、入口仍十个。
它们都属于"把错误状态当正常状态"：`epoll_wait` 的 -1 被无条件 `continue`，
以及从不读 `events[i].events`。改动只涉及驱动的两个分支与一条新的退出码 5。

| 改动 | 原因 |
|---|---|
| `epoll_wait` 返回 -1 时按 errno 分支：`EINTR` → `continue`，其余 → `perror("epoll_wait")` 并 `return 5` | 第 8 条。`EINTR` 按 `signal(7)` 是"被打断，重试即可"；`EBADF` / `EINVAL` / `EFAULT` 是持续性错误，立刻重试会一再返回 -1，`continue` 变成占满 CPU 的忙等，也不报告原因 |
| 读 `uint32_t mask = events[i].events`，`broken = (mask & (EPOLLERR \| EPOLLHUP)) != 0`；`rc == AGAIN && !broken` 才 `continue`，否则 `tcp_server_close` | 第 9 条。EPOLLERR / EPOLLHUP 不受注册掩码影响（`epoll(7)`），是"连接已坏"的直接信号；旧代码只靠 `recv` 返回 0/-1 的间接路径。`broken` 时即使 `drain` 返回 `AGAIN` 也必须关 |
| `broken` 时仍先 `tcp_server_drain` 再 `close` | 复位前到达的字节还留在接收缓冲里：实测 RST 掩码是 `EPOLLIN \| EPOLLERR \| EPOLLHUP`，`recv` 先返回那 5 字节再返回 -1 / `ECONNRESET`。直接 `close` 会丢掉这 5 字节（变异 m2 的输出少了 `hello` 行） |
| README 构建节补退出码 5（stderr 文本由 `perror` 给出） | 第 11 条说没有统一出口；这条是第 8 条的落点，退出码必须能查。2 / 3 / 4 / 5 各有原因，仍未收敛成一个统一表，第 11 条保持打开 |

**为什么第 8 条不能"遇到 -1 就退出"，也不能"永远重试"。** 两类原因在返回值上
完全相同（都是 -1），只有 errno 分得开：`EINTR` 重试后下一次调用能正常阻塞或
返回事件；`EBADF` 重试多少次都一样失败。旧代码不读 errno，就只能选"一直重试"，
于是一个永久错误变成 CPU 空转——实测用 `LD_PRELOAD` 桩让第一次 `epoll_wait`
返回 -1 / `EBADF`，旧驱动在 `timeout 1` 下被杀死（退出码 124），新驱动立刻以 5
退出并打出 `epoll_wait: Bad file descriptor`。

**为什么第 9 条在旧实现下"行为对、缺陷仍在"。** 用同一份 RST 客户端分别打旧
驱动（`git show HEAD:src/tcp-server/src/main.c` 编出）与新驱动，两边都输出
`Recv: hello, 5 byte(s)` 与下一条连接的 `Recv: after-rst, 9 byte(s)`，fd 数都
回到 5——因为 `recv` 在任何时刻读到复位都会先给数据、再给 -1，旧代码靠"`drain`
返回 -1 就 `close`"也走到了同一个结果。这条修复没有让任何输出变化，**它的价值
是把"靠 recv 间接发现"换成"直接消费 epoll 报告的事件位"**；可断言的观测面在
`test_loop`（内核报告了 `EPOLLERR | EPOLLHUP`）与变异 m2（不先 `drain` 就
`close` 会丢 `hello` 字节）。这也是为什么不能把 m2 当成"修了第 9 条的证据"——
m2 证明的是"关闭前必须先交付"这个顺序，不是"分支存在"。

**验证（进程级，WSL2 Ubuntu 22.04 / Linux 6.18 / gcc 11.4.0）：**

| 场景 | 做法 | 结果 |
|---|---|---|
| RST 的正常路径 | 客户端写 `hello`（5 字节）后 `SO_LINGER{1,0}` 关闭；150 ms 后再建一条连接写 `after-rst` 并 FIN | 服务端输出两行 `Recv: hello, 5 byte(s)` / `Recv: after-rst, 9 byte(s)`，fd 数 5 → 5，进程存活 |
| 第 8 条 EINTR | `LD_PRELOAD` 桩让第一次 `epoll_wait` 返回 -1 / `EINTR`（4） | 驱动 `continue` 重试，进程存活并照常服务两条连接，stderr 为空 |
| 第 8 条 EBADF | 同一个桩让第一次返回 -1 / `EBADF`（9） | 退出码 5，stderr `epoll_wait: Bad file descriptor`，stdout 空 |
| 旧驱动对照 | HEAD 的 `main.c` 链同一个库 | RST 场景输出与新版相同（第 9 条结构缺陷的行为证据） |
| 变异 m1 | 恢复 `if (nready == -1) continue;` | `EBADF` 桩下 `timeout 1` → 退出码 124（忙等被到点杀死）vs 5 |
| 变异 m2 | `broken` 时直接 `tcp_server_close`，不 `drain` | 输出只有 `Recv: after-rst, 9 byte(s)`，`hello` 行丢失 |

**用例与变异计数：** `test_api` 44 项不变；`test_loop` 83 → **93**（新增 10 项
RST 掩码与交付顺序，见第 5 节）；`make test` 127 → **137**。变异共两处，都是
进程级观测（m1：退出码 124 vs 5；m2：stdout 少一行），不产生 `make test` 的 FAIL
项——因为两条改动都在驱动，库用例碰不到驱动分支。

## 已知局限

按"触发了会怎样"分组：第一组丢数据或让连接失控，第二组把错误状态当成正常状态，
第三组是容量与协议覆盖面的缺口，第四组在不参与构建的代码里。每条都给标准依据。

**编号不重排。** 修掉某条之后保留原编号并标"已修"，因为源码注释、用例名与
提交信息里引用的都是"第 N 条"；重排会让这些引用全部指向别处。
拆分之后每条的位置也写在条内：库是 `src/tcpserver.c`，驱动是 `src/main.c`。

**丢数据 / 连接失控**

1. **`EPOLLET` 配"每次事件只 `recv` 一次"，超出的数据永久滞留。**
   **已修（2026-12-14）**：`tcp_server_drain` 循环 `recv` 到 `EAGAIN`。
   原文的行为是 `epoll(7)` 的 "Level-triggered and edge-triggered" 一节明确禁止的：
   ET 模式下必须循环读到 `EAGAIN`，只读一次时剩下的字节要等**下一次状态变化**
   才有机会，而对端不再发数据时就没有下一次。原实测 16384 字节只读到 2048
   （剩 14336）、65536 只读到 3072（剩 62464）。验证：一次写 65536 字节全部读出
   （64 段、66880 字节输出，第 5 节）；变异 m2（只读一段就返回）命中 12 项。
2. **clientfd 没有切成 `O_NONBLOCK`。**
   **已修（2026-12-14）**：新增 `tcp_server_set_nonblock`，`tcp_server_accept`
   在 `accept` 之后、注册之前调用它。依据是同一个 `epoll(7)` 小节——ET 下"循环
   读到 `EAGAIN`"这条约束在阻塞 fd 上无法实现，最后那次读会永久挂住。
   验证：`test_api` 在 socket 与字符设备两条内核路径上各断言"标志字里有
   `O_NONBLOCK`、原有的 `O_APPEND` 还在"，`test_loop` 用 `F_GETFL` 读 `accept`
   返回的 fd，并用"第三次读返回 -1 / `EAGAIN`"作行为证据；变异 m3 / m4 各命中
   1 项（m4 之后进程挂在阻塞读上，靠 `alarm` 兜底退出 142）。
3. **`accept` 的返回值不检查。** `accept` 失败返回 -1 并置 `errno`
   （POSIX `accept()`），典型原因是 `EMFILE` / `ENFILE`（描述符耗尽）、
   `ECONNABORTED`（握手后被对端复位）、`EINTR`（被信号打断）。代码把这个 -1
   直接交给 `epoll_ctl(ADD, -1)`，后者返回 `EBADF`，而返回值又不检查（第 4 条）。
   结果是：一次暂时性的 `ECONNABORTED` 之后，这个连接被静默丢弃，对端等到超时。
   位置：`tcp_server_accept`（`src/tcpserver.c`），-1 一路传到 `tcp_server_epoll_add`。
   **已修（2026-12-15）**：`accept` 返回 -1 时立刻返回 -1，errno 原样保留；
   驱动按 errno 分支：`EMFILE` / `ENFILE` 退避 50 毫秒，其它原因等下一个事件。
   依据：POSIX `accept()` 的失败原因只在 errno 里，后续任何一次系统调用都会
   把它覆盖掉。验证：`test_loop` 把 `RLIMIT_NOFILE` 压到 64 并占满描述符 →
   `accept` 返回 -1 且 errno 是 `EMFILE`，释放一个 fd 后同一个监听 fd 立刻能接；
   `test_api` 里有 `accept(-1)` → `EBADF`；变异 m1（去掉提前返回）命中 1 项
   （EMFILE 用例——`accept(-1)` 那两项在旧行为下照样通过）。
4. **三处 `epoll_ctl` 的返回值全不检查。** `ADD` 失败（`ENOMEM`、`ENOSPC`——内核
   `max_user_watches` 到顶）时 fd 没有进集合，此后永远收不到事件，连接"活着但
   不被服务"，对端看到的是连接建立成功然后永远没有响应。`DEL` 失败同理。
   位置：`tcp_server_epoll_add` 与 `tcp_server_accept` 内部的 `(void)`、`src/main.c`
   对监听 fd 的那次 `(void)tcp_server_epoll_add`。
   **已修（2026-12-15）**：三处调用点都检查返回值——`tcp_server_accept` 里
   `set_nonblock` 与 `epoll_add` 任一失败都 `close(clientfd)`、保留 errno 后
   返回 -1；驱动对监听 fd 的 ADD 失败 `perror` 并以退出码 4 退出；`tcp_server_close`
   检查 DEL 的返回值（失败仍 close，返回 -1 且 errno 是失败那一步）。验证：
   `test_loop` 传无效 epfd 让 `epoll_add` 以 `EBADF` 失败 → accept 返回 -1 /
   `EBADF` 且 `/proc/self/fd` 计数不变；`test_api` 对未注册 socket 调 close →
   -1 / `ENOENT` 且 fd 仍被关闭；变异 m2（忽略 ADD 返回值）命中 8 项、
   m4（忽略 DEL 失败）命中 1 项、m5（注册失败不关 fd）命中 1 项。
5. **`close` 在 `epoll_ctl(DEL)` 之前。** `close` 会把 fd 从所有 epoll 集合里移除
   （`epoll(7)` 的 "Q6: Will closing a file descriptor cause it to be removed from all
   epoll sets?" 一节：只要没有别的 fd 指向同一个打开文件描述，就移除）。所以
   `DEL` 是多余动作——第 5 节的用例把它钉成 `-1` / `EBADF`。更实际的危险在另一头：
   POSIX `close()` 之后该 fd 号立即可被复用，`accept` 拿到的下一个连接很可能就是
   同一个号——此时 `DEL` 删掉的是**新连接**的注册。正确顺序是 `DEL` 然后 `close`，
   或者只 `close`。位置：`tcp_server_close`（`src/tcpserver.c`）。
   **已修（2026-12-15）**：顺序改成先 `DEL` 再 `close`，返回值 0 表示两步都成功，
   -1 且 errno 是失败那一步的原因；DEL 失败（`ENOENT`）时 fd 仍被关闭。
   验证：`test_loop` 的 `tcp_server_close` 返回 0、fd 随后 `EBADF`、集合空；
   `test_api` 对未注册 socket 调 close → -1 / `ENOENT`、fd 已关；变异 m3
   （恢复旧顺序）命中 2 项。
6. **`recv` 返回 -1 时一律当断开。**
   **已修（2026-12-14）**：退出条件改成三条——`0` 是 FIN（`TCP_SERVER_EOF`）、
   `EAGAIN` / `EWOULDBLOCK` 是读空（`TCP_SERVER_AGAIN`）、`EINTR` 重试、
   其余才是错误。依据：POSIX `recv()` 的返回值语义里 `0` 只表示对端发了 FIN；
   `EAGAIN` 在非阻塞 fd 上是"此刻没数据"，不是错误；`EINTR` 按 `signal(7)` 的
   定义是"被打断，重试即可"。原文把三种情况压成一个出口，第 2 条一改就会
   "正确地读到 `EAGAIN`、错误地关掉连接"。验证：`test_loop` 断言
   `drain` 在"读空但连接还在"时返回 `AGAIN` 且不 close、在 FIN 时返回 `EOF`，
   驱动那一侧的判据是 `rc == TCP_SERVER_AGAIN → continue`；变异 m1（把 `AGAIN`
   报成 `EOF`）命中 4 项。
7. **`printf("%s", buffer)` 依赖 `buffer` 以 NUL 结尾，而 `recv` 不追加终止符。**
   **已修（2026-12-14）**：输出改成 `printf` + `fwrite(buf, 1, len, stdout)` +
   `printf`。依据仍在：C11 7.21.6.1p8 要求 `%s` 对应的参数指向"以空字符结尾的
   字符数组"，而 `buffer` 是 1024 字节、`recv` 最多写满 1024 字节、一个终止符都
   不留；`fwrite` 按长度写，这条约束不再适用（顺带也解决了 `%s` 会把数据里的
   0 字节当成结尾而截断的问题）。**这条不是顺手修**：第 1 条的循环会让同一张
   缓冲区被下一段覆盖，"读不满 1024 时恰好有个 0"的侥幸在满读时必然失效。
   原文里的两个观察仍然值得记：ASan 拦不住这条（glibc 的 `vfprintf` 用内部
   扫描，不经过 ASan 的拦截点），所以"ASan 没报"不能当作证据。
   位置：`src/main.c` 的 `print_chunk`。

**把错误当正常**

8. **`epoll_wait` 返回 -1 时无条件 `continue`，不看 `errno`。** 被信号打断
   （`EINTR`）时 `continue` 是对的；但 `EBADF`（epfd 被关）、`EINVAL`（`EPOLL_SIZE`
   非法）这类错误会让循环变成纯空转的忙等——`epoll_wait` 立即返回 -1，`continue`
   立即再调，CPU 占满。位置：`src/main.c`。
   **已修（2026-12-16）**：`nready < 0` 时只有 `EINTR` 才 `continue`（`signal(7)`：
   被打断，重试即可）；其余 `perror("epoll_wait")` 后以退出码 5 退出。依据：
   `epoll(7)` / `epoll_wait(2)`——`EBADF` / `EINVAL` / `EFAULT` 是持续性错误，
   重试必定再次返回 -1。验证：`LD_PRELOAD` 桩让第一次 `epoll_wait` 返回 -1 /
   `EBADF` → 旧驱动被 `timeout` 杀（124），新驱动退出 5 且 stderr 为
   `epoll_wait: Bad file descriptor`；桩返回 `EINTR` → 进程存活并照常服务连接。
9. **没有注册 `EPOLLERR` / `EPOLLHUP`，也没有主动处理它们。** `epoll(7)` 规定这两个
   事件总是会被报告，不受 `events` 掩码影响，所以它们在 `events[i].events` 里会
   出现——但代码从不读 `events[i].events`，只看 `data.fd`。现在的容错完全依赖
   "`recv` 会返回 0 或 -1"这条间接路径，行为能对，但依据是别的机制。位置：
   `src/main.c`（2026-12-13 以后 `test_loop` 能读出这个掩码，但驱动仍然不看）。
   **已修（2026-12-16）**：驱动读 `events[i].events`，`(mask & (EPOLLERR | EPOLLHUP)) != 0`
   时即使 `drain` 返回 `TCP_SERVER_AGAIN` 也关闭连接；关闭之前仍先 `drain`，
   因为 RST 时内核先交付复位前到达的字节、再报 `ECONNRESET`（实测掩码
   `EPOLLIN | EPOLLERR | EPOLLHUP`，5 字节先到账）。验证：`test_loop` 加 10 项
   断言掩码含 `EPOLLERR` 与 `EPOLLHUP` 且 `drain` 先交付 5 字节再 -1 / `ECONNRESET`；
   进程级 RST e2e 输出 `hello` 与下一连接的数据、fd 数回到 5；变异 m2（`broken`
   时直接 `close` 不 `drain`）使输出丢掉 `hello` 行。旧实现在同一 RST 场景下输出
   相同——这条缺陷的价值是替换间接依据，行为观测面在掩码与交付顺序。
10. **`socket()` 的返回值不检查。** 失败返回 -1（POSIX `<sys/socket.h>`，并置
    `errno`），代码拿 -1 去 `bind`，`bind` 返回 `EBADF`，`perror("bind")` 打出
    `bind: Bad file descriptor`，退出码 2。于是"描述符耗尽"被伪装成"绑定失败"，
    而退出码 2 在调用方看来是端口问题。位置：`src/main.c` 第一处调用
    （`tcp_server_socket` 只把 -1 交出来，不拦；`test_api` 里那条
    `bind(-1) → EBADF` 是它的机械证据）。
11. **`listen` 失败与 `bind` 失败用不同的退出码（3 与 2），但没有统一的错误出口。**
    四个失败点各写各的（2 / 3 / 4 / 5，其中 5 是 2026-12-16 第 8 条新增的
    `epoll_wait` 失败），README「构建」节有表可查，库这一层只给"系统调用的原值"，
    调用方仍然只能看 stderr 的文本与各点自己的退出码。位置：`src/main.c`；
    收敛没有优先级，仍待做。

**容量与协议覆盖面**

12. **`listen(sockfd, 5)` 的 backlog 太小。** `listen(2)` 说明 backlog 上限受
    `net.core.somaxconn` 约束；取 5 时，握手完成但尚未 `accept` 的连接超过 5 个，
    Linux 会按 `tcp_abort_on_overflow` 的取值丢弃或复位新连接，对端只能靠 SYN 重传
    重来。这个值在单机回环上几乎碰不到，在真实负载下是第一批暴露的问题。
    位置：`TCP_SERVER_BACKLOG`（头文件）。
13. **`epoll_wait` 超时 5 毫秒导致空转。** 没有定时任务却每秒醒 195 次（实测）。
    改成 -1 就好；如果将来要做空闲连接回收，超时才应该取"下一个连接到期还有多久"，
    而不是一个常数。位置：`src/main.c`。
14. **端口号不校验，`htons` 的参数被静默截断。** `atoi` 可以返回 0、负数、70000；
    `htons` 的原型是 `uint16_t htons(uint16_t)`（POSIX `<arpa/inet.h>`），
    `(uint16_t)70000` 是 4464，`(uint16_t)-1` 是 65535。于是 `./bin/tcp-server 70000`
    监听在 4464 上，`./bin/tcp-server -1` 监听在 65535 上，两者都不报错。
    位置：`atoi` 在 `src/main.c`，截断在 `tcp_server_bind_any`；`test_api` 用
    `getsockname` 把 4464 读回来，这条现在是可断言的行为而不是笔记。
15. **没有 `SO_REUSEADDR`，但当前代码路径下它还没有造成重启失败。** 这一条要
    说准确：`SO_REUSEADDR`（`socket(7)` 的 SO_REUSEADDR 一节）的作用是允许
    `bind` 到存在 `TIME_WAIT` 连接的本地端口。`TIME_WAIT` 由**主动关闭方**进入
    （RFC 9293 §3.5，Closing a Connection）。而本模块只在 `recv` 返回 0 或 -1 后
    `close`——那时对端已经发过 FIN，所以服务端永远是**被动关闭方**，不进 `TIME_WAIT`。
    实测确认：客户端 `shutdown(SHUT_WR)` 之后 `ss -tan` 里的 `TIME-WAIT` 出现在
    客户端临时端口那一侧，杀掉服务端后立刻重启是成功的。**所以这条现在只是隐患**：
    第二阶段一旦加上"空闲连接由服务端主动关闭"，`TIME_WAIT` 就落到服务端，
    那时缺 `SO_REUSEADDR` 会让重启直接 `bind` 失败。
16. **没有连接上限，也没有 `EMFILE` 的处理。** `TCP_SERVER_EPOLL_EVENTS`（1024）只是
    `epoll_wait` 单次返回的事件数上限，不是连接数上限——这两个数在代码里长得一样，
    很容易被读成"最多 1024 个连接"。真实的连接上限是 `RLIMIT_NOFILE`，到顶之后
    `accept` 返回 `EMFILE`，然后落进第 3 条。
17. **每个连接没有任何状态，所以做不了空闲回收、半包暂存、按连接限速。**
    **已修（2026-12-14，按"不需要暂存"的方式）**：第 1 条修完之后确实要处理
    "一次读到 `EAGAIN` 可能跨多个 TCP 段"，但不需要把段攒起来——`tcp_server_drain`
    每取到一段就通过 `sink` 交出去，交付发生在下一次 `recv` 覆盖缓冲区之前，
    所以"读到哪了"不必记住。这个模块没有协议分帧，也就不存在"半条消息"需要暂存。
    空闲回收与限速还需要真状态，那两条仍未做。
    验证：`test_loop` 用 `sink_stat` 数出 4096 字节 = 4 段、65536 字节 = 64 段，
    字节数与段数都与写入量一致（若交付憋在半路，这两个数会对不上）。
18. **单线程、`printf` 在关键路径上。** 第 1 条修完之后"每事件最多 1024 字节"
    这一半没了（一次事件能读空接收缓冲区），剩下的瓶颈是输出：每段一次
    `printf` + `fwrite` + `printf`，走 stdio 的锁与格式化，比 `recv` 本身贵一个
    数量级。与目录名"百万并发的服务器"仍不符——这是"单线程 + 同步格式化输出"。
    要谈并发，得把输出改成有界缓冲并搬出读路径。

**在不参与构建的代码里（`src/main.c` 的 `#if TCP_SERVER_PTHREAD`）**

19. **`pthread_create(..., &clientfd)` 传的是循环内局部变量的地址。** `clientfd`
    每轮 `accept` 都被重新赋值，新线程读到的可能是下一轮的 fd（甚至是被复用的同一个
    栈槽），这是两个线程对同一对象的无同步读写，按 C11 5.1.2.4 的定义是数据竞争，
    竞争导致未定义行为。正确做法是把 fd 值本身传进去（`(void *)(intptr_t)fd`）
    或者在堆上分配。
20. **`thread_id` 从不 `pthread_join`。** 线程结束后资源不回收（POSIX
    `pthread_join()`），长时间运行会耗尽线程资源；主循环也没有退出路径。
21. **`client_routine` 没有 `return`，而它返回 `void *`。** C11 6.9.1p12：到达函数
    末尾的 `}` 而调用方使用了返回值，行为未定义。`pthread_join` 会把这个不确定值
    交给回收者。

## 待办

第二阶段（2026-12-13 ~ 2026-12-19）按这个顺序推进，一天一条：

- [x] 拆成 `include/tcpserver.h` + `libtcpserver.a` + 薄驱动（2026-12-13）
- [x] 把"接一个新连接"与"读一次/读到底"各暴露成一个函数，补可离线判定的用例：
      回环起真实对端 → 断言注册行为；固定字节 → 断言读到的长度序列（2026-12-13）
- [x] 修第 1、2、6、17 条（一组）：clientfd 设 `O_NONBLOCK`，循环 `recv` 到
      `EAGAIN`，区分 `EAGAIN` / `EINTR` / 真错误，为半包留状态。验证方式：
      一次写 65536 字节，断言全部读出（2026-12-14；第 7 条一并修，理由见实现记录）
- [x] 修第 3、4、5 条：`accept` 检查 `EMFILE` 并有退避、`epoll_ctl` 全部检查、
      调换 `DEL` 与 `close` 的顺序（2026-12-15）
- [x] 修第 7 条：`recv` 之后按返回长度补 NUL，或者用 `%.*s` / `fwrite` 按长度输出
      （2026-12-14，选了 `fwrite`——`%.*s` 会把数据里的 0 字节当成结尾而截断）
- [x] 修第 8、9 条：`epoll_wait` 按 `errno` 分支；显式处理 `EPOLLERR` / `EPOLLHUP`
      （2026-12-16；驱动层，`test_loop` 加 RST 掩码 10 项，进程级 e2e 见实现记录）
- [ ] 修第 10、11、14 条：`socket` 检查、错误码收敛、端口范围校验（1..65535）
- [ ] 修第 13 条：超时改 -1，或将超时与"下一个空闲连接到期时间"绑定
- [ ] 加 `SO_REUSEADDR`，并加上空闲连接回收（两条一起做，第 15 条才会被真正触发）
- [ ] 加连接上限与 `EMFILE` 退避，把 `TCP_SERVER_EPOLL_EVENTS` 的用途写清
- [ ] 输出改成有界缓冲，`printf` 移出读路径；之后补 `bench`
- [ ] 补 `tsan`（启用 pthread 分支之后）
