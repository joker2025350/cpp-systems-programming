# Changelog

按工作日记录。每天追加一节，写清**改了什么、为什么改、验证了什么**。

写法约定：

- 一节一个日期，标题为 `## YYYY-MM-DD`。
- 每条以模块名或作用范围开头，用 `-` 列表。
- 只写有信息量的内容。"修了拼写"这类不需要记录。
- 每次改动必须有对应的验证结论（编译警告数、测试项数、实测数据），
  没有验证的改动不写进这里，因为写进来就意味着它是可信的。

---

## 2026-12-16

### tcp-server（第二阶段第 12 天，窗口第 4 天：epoll_wait 错误分支与 EPOLLERR/EPOLLHUP）

- 修第 8、9 条（一组，`src/main.c` 驱动层，库 `libtcpserver.a` 一行未改、
  入口仍十个）。
  - 第 8 条：`epoll_wait` 返回 -1 时按 `errno` 分支——`EINTR` 才 `continue`
    （`signal(7)`：被信号打断，重试即可）；其余 `perror("epoll_wait")` 后
    `return 5`。旧写法无条件 `continue`，`EBADF` / `EINVAL` / `EFAULT` 会让
    `epoll_wait` 立即再返回 -1，循环变成占满 CPU 的忙等。README「构建」节
    补退出码 5（stderr 为 `epoll_wait: <strerror>`）。
  - 第 9 条：读 `uint32_t mask = events[i].events`，
    `broken = (mask & (EPOLLERR | EPOLLHUP)) != 0`；
    `rc == TCP_SERVER_AGAIN && !broken` 才 `continue`，否则关闭连接。
    `EPOLLERR` / `EPOLLHUP` 不受注册掩码影响（`epoll(7)`），旧代码只靠
    `recv` 返回 0/-1 的间接路径发现连接已坏。
  - 关闭前仍先 `tcp_server_drain`：实测对端写 5 字节后 `SO_LINGER{1,0}` 关闭
    （RST）时，`epoll_wait` 掩码是 `0x19` = `EPOLLIN | EPOLLERR | EPOLLHUP`，
    且 5 字节先由 `recv` 交付、随后才返回 -1 / `ECONNRESET`；直接 `close`
    会把这 5 字节丢掉（变异 m2 的输出少了 `hello` 行）。
- 用例：`test_api` 44 项不变；`test_loop` 83 → **93**（新增 10 项：RST 之后
  `epoll_wait` 报告就绪、`data.fd` 正确、掩码含 `EPOLLERR` 与 `EPOLLHUP`、
  `drain` 先交付 5 字节且 sink 计数一致、随后返回 -1 / `ECONNRESET`）。
  `make test` 127 → **137** 项。
- 进程级验证（WSL2 Ubuntu 22.04 / Linux 6.18 / gcc 11.4.0；`LD_PRELOAD` 桩让
  第一次 `epoll_wait` 返回指定 errno）：
  - RST 正常路径：客户端写 `hello` 后 RST，150 ms 后再连一条写 `after-rst` 并 FIN
    → 服务端输出两行 `Recv: hello, 5 byte(s)` / `Recv: after-rst, 9 byte(s)`，
    fd 数 5 → 5，进程存活。
  - 第 8 条 `EINTR`：桩返回 -1 / 4 → 驱动重试，存活并照常服务两条连接，stderr 空。
  - 第 8 条 `EBADF`：桩返回 -1 / 9 → 退出码 5，stderr
    `epoll_wait: Bad file descriptor`，stdout 空。
  - 旧驱动对照（HEAD `main.c` 链同一库）：RST 输出与新版相同——第 9 条旧实现
    行为本就靠 `recv` 碰巧对，本次改动是把依据换成直接读事件位。
  - 变异 m1（恢复 `if (nready == -1) continue;`）：`EBADF` 桩下 `timeout 1`
    退出 124（忙等被到点杀死）vs 正常退出 5；变异 m2（`broken` 时直接 close
    不 drain）：输出只剩 `Recv: after-rst, 9 byte(s)`。
- 验证：默认/加严（十二个 `-W`）各 0 警告；137 + 5 项全过；`make sanitize`
  0 报告；`nm -g` 仍十个 `T`、`nm -u` 仍无 `printf`；整仓 `SKIP=mysql-client`
  HEAD 460 → 工作区 **470**（+10，等于 tcp-server 127 → 137）、check 77 不变、
  sanitize 0 报告、bench 正常、整仓加严构建 0 警告。
- 文档：模块 README 摘要/目录/设计要点（`epoll_wait` 的 -1 与
  `EPOLLERR`/`EPOLLHUP`）/构建退出码/测试节/实现记录 12-16 节/第 8、9 条标
  "已修"与验证方式/待办勾掉、第 11 条改写为四个退出码；根 README 的
  tcp-server 行与目录树（8 → 10 条已修）。

---

## 2026-12-15

### tcp-server（第二阶段第 11 天，窗口第 3 天：失败通道与关闭次序）

- 修第 3、4、5 条（一组，三条都是"出错路径没有人看"）。入口仍十个，变的是
  `tcp_server_accept` 与 `tcp_server_close` 的返回值契约。
  - 第 3 条：`tcp_server_accept` 在 `accept` 返回 -1 时立刻返回 -1，errno 原样
    保留（`EMFILE` / `ENFILE` / `ECONNABORTED` / `EINTR` / `EBADF`），不再拿 -1
    去走 `set_nonblock` / `epoll_add`（旧路径把 errno 覆盖成 `EBADF`）。驱动按
    errno 分支：`EMFILE` / `ENFILE` 用 `nanosleep` 退避 50 毫秒（监听 fd 仍可读，
    不睡会 100% 占满 CPU），其余原因下一个事件再说。`main.o` 因此单独带
    `-D_POSIX_C_SOURCE=200809L`，库仍零宏。
  - 第 4 条：三处 `epoll_ctl` 返回值全部检查。`accept` 里 `set_nonblock` 或
    `epoll_add` 失败都 `close(clientfd)`、保留 errno 后返回 -1（不漏描述符、
    不留"未被注册的连接"）；驱动的监听 fd `ADD` 失败 `perror` 并以退出码 4
    退出；`tcp_server_close` 检查 DEL 的返回值，DEL 失败（如 `ENOENT`）仍 close，
    返回 -1 且 errno 是失败那一步的原因。
  - 第 5 条：`tcp_server_close` 改成先 `epoll_ctl(DEL)` 再 `close`，返回 0 表示
    两步都成功；旧顺序下 DEL 打在已关闭的号上必然 `EBADF`，且 `close` 之后
    号可被复用，DEL 可能删掉新连接的注册。
- 用例：`test_api` 36 → **44**（`ADD` 到无效 epfd → `EBADF`；`accept(-1)` →
  `EBADF`；未注册 socket 调 `tcp_server_close` → -1 / `ENOENT` 且 fd 仍被关闭），
  `test_loop` 68 → **83**（`RLIMIT_NOFILE` 压到 64 并占满描述符表 → `accept` 返回
  -1 且 errno 是 `EMFILE`、集合不变、释放一个 fd 后同一监听 fd 立刻接上；
  传无效 epfd 让 `epoll_add` 失败 → 返回 -1 / `EBADF`、`/proc/self/fd` 计数不变；
  close 用例改写为返回 0、fd 失效、集合空）。`make test` 104 → **127** 项。
- 验证：默认/加严（十二个 `-W`）各 0 警告；127 + 5 项全过；`make sanitize`
  0 报告；`nm -g` 仍十个 `T`、`nm -u` 仍无 `printf`；整仓 `SKIP=mysql-client`
  test 437 → **460**、check 77 不变、sanitize 0 报告、bench 正常；变异五处：
  accept 不提前返回 1 项（只在 EMFILE 用例上暴露）、忽略 ADD 返回值 8 项、
  恢复先 close 再 DEL 2 项、忽略 DEL 失败 1 项、注册失败不关 fd 1 项。
- 文档：模块 README 接口表、失败契约、构建/测试节、实现记录 12-15 节、
  第 3/4/5 条标"已修"与验证方式、待办勾掉；根 README 的 tcp-server 行与目录树
  同步（5 → 8 条已修）。

---

## 2026-12-14

### tcp-server（第二阶段第 10 天，窗口第 2 天：一次读到空）

- 修第 1、2、6、7、17 条（一组），对外入口 8 → 10。
  - `tcp_server_set_nonblock(int fd)`：`F_GETFL` → 按位或 `O_NONBLOCK` →
    `F_SETFL`。用按位或而不是 `F_SETFL(fd, O_NONBLOCK)`，后者会清掉已有的
    `O_APPEND` / `O_ASYNC` 等位——与 http-client 2026-12-10 的第 6 条同一个坑。
  - `tcp_server_accept` 在 `accept` 之后、注册之前调用它（第 2 条）。切成
    "库负责"而不是"调用方负责"：ET 注册与"必须读到空"是一体的，分开做迟早
    有人只做一半。返回值仍是 `accept` 的结果（第 3 条未修）。
  - `tcp_server_drain(fd, buf, cap, sink, ctx, total)`：循环 `recv` 到
    `EAGAIN` / FIN / 真错误（第 1 条）。`EINTR` 内部重试（`signal(7)` 的定义
    是"被打断，重试即可"），`EAGAIN` → `TCP_SERVER_AGAIN`，`0` →
    `TCP_SERVER_EOF`，其余 `-1` 且 `errno` 原样。`cap` 只是每段上限，与
    "一次能收多少字节"无关（第 17 条）；`sink` 是流式交付，一段交付完才取
    下一段，所以"读到哪了"不必存进连接状态。
  - 驱动改判返回值：`AGAIN` 继续等，只有 `EOF` 与 `-1` 才 `close`（第 6 条）。
    入库态把 `-1` 与 `0` 压进同一出口；非阻塞之后，"读空"会被当成断开，
    一个活连接第一次读完就被自己关掉。
  - 输出改 `printf` + `fwrite(buf, 1, len, stdout)` + `printf`（第 7 条）。
    **这条不是顺手修**：循环复用同一张缓冲区之后，"读不满 1024 时恰好有个 0"
    的侥幸在满读时必然失效，`%s` 会越过数组末尾（C11 7.21.6.1p8）。
- 新增/改写用例：`test_api` 23 → 36（`set_nonblock` 在 socket 与字符设备两条
  内核路径各测一次，外加"按位或而非覆盖"——构造"有 `O_APPEND`、无
  `O_NONBLOCK`"的标志字，设完两者都要在；`O_NONBLOCK` 那项覆盖式写法也会通过，
  只有 `O_APPEND` 能分辨）；`test_loop` 40 → 68（`read` 的单次语义与 `drain`
  的读到底并排、`drain` 的三种出口、`cap = 0` → `EINVAL`、`sink = NULL` 仍累计
  字节数、65536 字节一次读完且沉默期无残留、`accept` 返回的 fd 已带
  `O_NONBLOCK`）。`make test` 63 → **104 项**。
- `test_loop` 加 `alarm(20)` 兜底：写 65536 字节在"接收方不读"的坏实现下会阻塞
  在 `write` 里，进程会挂住而不是失败。处置函数用 `write` + `_exit(142)`——
  POSIX 的异步信号安全函数，`printf` 不是。
- 验证：默认/加严（十二个 `-W`）各 0 警告；104 + 5 项全过；`make sanitize`
  0 报告；`nm -g` 恰好十个 `T`、`nm -u` 仍无 `printf`；整仓 `SKIP=mysql-client`
  test 396 → **437**、check 77 不变、sanitize 0 报告、bench 正常；
  `git archive HEAD` 复验通过。
- 端到端对照（同一份客户端：写 65536 字节、沉默 300 ms、关）：
  2026-12-13 的实现输出 3 行 / 交付 3072 字节；新实现 **64 行 / 66880 字节 /
  交付 65536**。旧实现是 3 行而不是 2 行，因为客户端分 16 次 `write`，内核把这些
  写合并成 3 次"空 → 非空"的变化——这个数字比 2 行更能说明 ET"按状态变化计数"。
- 变异检验（四处退化各一份独立目录，`cmp` 确认变异生效）：`drain` 把 `AGAIN`
  报成 `EOF` 命中 4 项；`drain` 读完一段就 `break` 命中 12 项；`set_nonblock`
  改成覆盖式命中 1 项；删掉 `accept` 里的 `set_nonblock` 命中 1 项，随后挂在
  阻塞读上，由 `alarm` 退出 142——这条同时证明第 2 条是第 1、6 条的前提。
- 一条经验：**一条缺陷修完要问"它原来遮住了什么"。** 第 1 条遮住了第 7 条
  （单次读 + 每事件零初始化的缓冲区，让 `%s` 看起来没事）；修好第 1 条，
  第 7 条立刻从"潜在"变成"必然"。修一组相互关联的缺陷时，先列出"原来的侥幸
  依赖哪几个条件"，再看新写法还留不留这些条件。

## 2026-12-13

### tcp-server（第二阶段第 9 天，窗口第 1 天：拆库）

- 拆库：`src/tcp_server.c`（单文件程序）拆成 `include/tcpserver.h`
  （3 个常量 + 8 个函数）、`src/tcpserver.c`（121 行）与 `src/main.c`
  （152 行，其中 60 行是那段不参与构建的 pthread 代码）。八个函数是
  `tcp_server_{socket, bind_any, listen, epoll_create, epoll_add, accept, read,
  close}`，签名照搬各自对应的系统调用，**返回值就是系统调用的返回值、
  `errno` 不读不改**。函数体逐行沿用 2026-11-25 入库的那份，缺陷 0 条修复。
- 为什么形状是"包装"而不是"契约"：第 3、4、10、11 条的修法（`accept` 区分
  `EMFILE` 与失败、`epoll_ctl` 全部检查、`socket` 失败拦下、错误码收敛）会
  改变返回值语义，而拆库这天的验收条件是"行为逐字节不变"。把两件事分开，
  修法留给窗口第 3、4 天。
- `printf` 留在驱动：库不写 stdout（与 dns-client 2026-11-29 同一条规矩），
  `nm -u bin/libtcpserver.a` 因此没有 `printf`。**这不是修第 7 条**——
  `%s` 仍依赖 NUL、`tcp_server_read` 仍不补 NUL，未定义行为只是换了个文件，
  README 第 8 节第 7 条改为标注"位置：`src/main.c`"。
- `tcp_server_bind_any(int fd, int port)` 的 `port` 刻意用 `int`：`htons` 的形参是
  `uint16_t`，70000 在库里被截成 4464（第 14 条）。改成 `uint16_t` 只是把截断
  挪到调用方，缺陷仍在而看起来像修过了。
- 新增 `tests/test_api.c` 23 项：3 个常量、8 个函数的签名契约（编译期）、
  socket 类型、端口 0 由内核分配、重复绑定 `EADDRINUSE`、`bind(-1)` 得 `EBADF`
  （第 10 条的机械证据）、`listen` 在普通文件上 `ENOTSOCK`、重复
  `epoll_ctl(ADD)` 得 `EEXIST`。新增 `tests/test_loop.c` 40 项：回环上自建
  一对连接（监听 fd 走库，客户端直接 `socket` + `connect`，不需要 fork），
  验注册掩码含 `EPOLLIN`、`data.fd` 就是 `accept` 的返回值、写 4096 字节时
  一次 `read` 只给 1024 而缓冲区还剩 3072、沉默 100 ms 内不再来事件、
  `FIN` → 0、非阻塞无数据 → `EAGAIN`、`close` 之后 `DEL` 得 `EBADF` 且 fd
  已不在集合里、监听 fd 关掉后 `accept` 得 `EBADF`。
- `make test` 由 5 项（`smoke.sh`）改为 **63 项**（23 + 40），`smoke.sh` 归
  `make check`（5 项，仍是命令行的退出码与输出）。Makefile 补
  `lib` / `cli` / `check` / `bench`；`tests/test_loop.c` 单独加
  `-D_POSIX_C_SOURCE=200809L`（它有一次 100 ms 沉默期，用 `nanosleep` 实现，
  实测不给这个宏时编译期 1 条 error；库本身仍然零宏）。
- 一条被实测推翻的假设：**`epoll_wait` 的返回里没有 `EPOLLET`。** 第一版用例去
  `events.events` 里找 `EPOLLET` 位，结果 2 项 FAIL。内核返回的掩码来自该 fd 的
  `poll` 回调（`EPOLLIN` / `EPOLLOUT` / `EPOLLERR` / `EPOLLHUP`），`EPOLLET` 是
  注册在 interest list 里的模式位，不随事件返回。也就是"注册成 ET 了没有"
  在 `epoll_wait` 这一侧**没有观测面**，只有"同一个就绪状态被报了几次"有。
  判据改成对照实验：两只监听 fd 都挂着待 `accept` 的连接，水平触发的那只
  连续三次 `epoll_wait` 都报，边缘触发的那只报一次就沉默，而沉默之后紧接着的
  `read` 还能把剩下 3072 字节读回来。
- 等价性（拆分前后逐字节对照）：从 `git show HEAD:src/tcp-server/src/tcp_server.c`
  导出旧实现，与新的 `bin/tcp-server` 各接一个"写 16384 个 `X`、沉默 300 ms、
  `close`"的客户端，stdout 重定向后 `cmp`。两边都是 **2 行、每行 1044 字符、
  合计 2090 字节，逐字节相同**——14336 字节仍然永久滞留，第 1 条一条没动。
- 验证：默认构建 0 警告；加严构建（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）
  0 警告；`make test` 63 项、`make check` 5 项、`make sanitize` 全过且 0 条
  ASan/UBSan 报告；`nm -g --defined-only libtcpserver.a` 恰好八个 `T`；驱动链接行
  只有 `main.o libtcpserver.a`；整仓 `SKIP=mysql-client` 构建 0 警告，
  test **338 → 396 项**（+58，正好是 tcp-server 的 5 → 63 项）、
  check **72 → 77 项**（+5，本模块此前没有 `check` 目标）、sanitize 0 报告、
  bench 正常退出。两个数字都是同一次脚本里 `git archive HEAD` 树与工作区各跑一遍
  得到的成对值；与 12-12 记的 1581 不是同一口径（那次统计的来源没查清），
  不沿用。

---

## 2026-12-12

### http-client（第二阶段第 8 天，窗口收尾：第 11 条——写出阶段循环到写完）

- 第 11 条：`send(sockfd, buffer, (size_t)n, 0);` 改成 `http_send_all(fd, buf, len,
  timeout_ms)`。POSIX 对 `send` 的规定是成功时返回**实际写出的字节数**，允许短写；
  原来丢掉返回值，剩下的字节无声消失，对端收到半个请求。描述符是 `O_NONBLOCK` 的，
  缓冲满时 `send` 返回 -1 并置 `EAGAIN`，所以"循环到写完"必然包含"等可写"：
  `select` 等到可写再续写，直到写完或预算耗尽（`SEND_TIMEOUT_MS` = 5000，整次调用
  一个绝对截止时刻，每轮按剩余量设 `timeval`）。`EINTR` 重来一次且**不重置预算**；
  预算耗尽返回 -1 并置 `ETIMEDOUT`——`send` 没有超时概念，出口上的 `EAGAIN` 也不
  可能表示"你再调一次"（那时函数还没返回）。
- 时间来源用 C11 `<time.h>` 的 `timespec_get(&ts, TIME_UTC)`，不用
  `clock_gettime(CLOCK_MONOTONIC)`：后者要 `-D_POSIX_C_SOURCE`，而库这一侧从
  11-24 起零宏。代价是 NTP 跳变会让差值失真，而这里只是给"对端一直不收"设上界。
- 新增 `tests/test_send.c` 20 项，`make test` 87 → **107 项**。靶子先造出来：
  两端 `SO_SNDBUF` / `SO_RCVBUF` 压到 4 KiB、写 64 KiB——一次 `send` 在物理上不可能
  完成，第一组就断言这件事（`0 < n < 64 KiB`）。五组：短写自检、全部送达
  （fork 读端 + FNV-1a 校验和）、预算为 0 时读端晚 300 ms 仍写完、对端不读时按
  300 ms 预算报 `ETIMEDOUT`、60 ms 重复 `SIGALRM` 下预算不被延长。
- 变异四处：短写不续写 → **9 项 FAIL**；`select` 的 EINTR 当失败 → 2 项 FAIL；
  预算每轮重新起算 → **退出码 142，不表现为 FAIL**；`timeout_ms = 0` 当成立刻超时 →
  2 项 FAIL。
- 记第 17 条（未修）：`SIGPIPE` 没有屏蔽。对端已关闭时 `send` 会先投递 `SIGPIPE`，
  该信号默认处置是 Term（`signal(7)` 的默认动作表），于是进程被杀死而不是拿到
  `EPIPE` 返回值。修法倾向 `send` 加 `MSG_NOSIGNAL`（库不该改进程级信号处置），
  与第 9 条（`connect` 无超时）同属"对端不配合"一路，排到下一轮。

验证：

- 默认与加严（十二个 `-W`）构建各 0 警告；`make test` 107 项（7 + 22 + 8 + 10 +
  17 + 8 + 15 + 20）0 失败；`make check` 5 项；`make sanitize` 107 + 5 项无
  ASan/UBSan 报告；`nm -g --defined-only` 从六个 `T` 变成七个（新增
  `http_send_all`），`nm -u` 里仍没有 `printf`。
- 整仓 `SKIP=mysql-client`：基线（同一天 `git archive HEAD` 导出的改动前那棵树）
  **1561 → 1581** 项（+20 正好是本模块新增的）；构建 0 警告，check 123 项、
  sanitize、bench 全过。

### http-client（同日附带的两处用例修正，都是复验时撞出来的）

- `tests/test_api.c` 的签名契约只有五个函数指针，而 README 从 12-10 起写着
  "`http_set_nonblock` 补进来了"。代码追上文档：补进 `http_set_nonblock` 与
  `http_send_all`，文件头写明这类"文档说验过、代码里没有"的偏差是怎么露出来的。
- `tests/test_select.c` 第二组的时长断言零余量：起点取在 `msleep(100)` 之后，
  期望耗时正好等于阈值 0.6 秒。改法是起点挪到等待之前 + 静默期 0.7 → 0.9 秒，
  给出 300 ms 余量，方向也对（负载只会让耗时变大）。证据是两次：改后树在并发跑
  `sanitize` 时失败过一次；连**改动前的基线树**（`git archive HEAD` 导出）也在
  一次并发负载下以同一项失败、`make test` 停在 1075 项（退出码 2）——所以这不是
  今天引入的回归，而是那条断言一直没有余量。
- `test_send` 的载荷由 128 KiB 降到 64 KiB：4 KiB 的接收窗口把一次传输切成几十个
  往返，Nagle 与延迟 ACK 让每个往返按几十毫秒走，128 KiB 要四秒、64 KiB 两秒，
  仍是缓冲的 8 倍，"一次 `send` 写不完"这条前提不变。实测 `make test` 合计 15.1 秒。

---

## 2026-12-11

### http-client（第二阶段第 7 天：第 16 条——`select` 的 -1 有自己的出口）

- 第 16 条：判断从 `if (!selection || !FD_ISSET(fd, &fdread)) break;` 拆成三路。
  `selection < 0` 且 `errno == EINTR` 时重来一轮（POSIX：EINTR 表示被信号处理函数
  打断，数据状态没变，可移植做法就是重试）；`selection < 0` 且其他 errno 时 `free`
  前缀、返回 -1，`errno` 先存后写回（`free` 不保证不动它）；`selection == 0` 仍按
  "收完了"返回。EINTR 不消耗空闲预算——信号不是数据，把它算进"相邻两次数据之间
  的间隔"会让定时器把超时无限往后推（写进 `httpclient.h`，代价是信号不断时总时长
  同样没有上界）。
- **更正 12-06 记这条时写错的机制。** 原文说"`selection == -1` 时同样 `break`"，
  实际 `!(-1)` 是 0（`-1` 在 C 里是真值），所以出错**不会** break，而是掉进下面那次
  `recv`。毛病是"出错"被当成"可读"，兜底全靠 `recv` 跟着失败。后果两种，都实测：
  描述符阻塞（测试里自建的回环连接）时 `recv` 卡住，**空闲超时被完全绕过**——
  一次性 0.5 秒信号 + 对端静默 15 秒，旧实现 9 秒都没返回、被 `timeout 9` 杀掉
  （退出码 124），新实现 5.51 秒返回；描述符非阻塞（`http_create_socket` 交出来的
  真实形态）时 `recv` 立刻 EAGAIN，`len < 0` 那条路把**已收的 `abc` 丢掉**并报 -1。
- 新增 `tests/test_select.c` 15 项，三组分工是三种观测面：EINTR 之后能不能收全
  （返回 0 / 长度 5 / 内容 / 耗时 ≥ 0.9 秒，子进程睡 1 秒再写）、打断之前收到的
  前缀还在不在（先把客户端设成 `O_NONBLOCK`，进调用前 `msleep(100)` 保证第一轮
  `select` 看见 `abc`，断言最终是 `abcdef`）、真出错返回什么（刚关闭的 `/dev/null`
  描述符 → EBADF，返回 -1 + 出参清空 + `errno` 保留）。第三组在新旧实现上都通过，
  文件头里写明它钉契约、不冒充回归。`make test` 72 → **87 项**。
- 构建：`test_select` 与 `test_idle` 一样要 feature test macro（`fork` /
  `clock_gettime` / `sigaction` / `setitimer`），`Makefile` 里 `IDLE_CPPFLAGS` 改名
  `POSIX_CPPFLAGS` 给两个目标共用。库本身仍然零宏。
- 一处“必须有的兜底”得到验证：把 EINTR 分支改成"一律重来、不看 errno"后，
  EBADF 上无限重试，进程被 `alarm` 杀掉（退出码 142），**不表现为 FAIL**——
  没有 `alarm` 的话 `make test` 会挂住而不是失败。

验证：

- 默认与加严（十二个 `-W`）构建各 0 警告；`make test` 87 项（7 + 22 + 8 + 10 + 17 +
  8 + 15）0 失败；`make check` 5 项；`make sanitize` 87 + 5 项无 ASan/UBSan 报告；
  `nm -g --defined-only` 仍是六个 `T`（没有新增公开符号）。
- 旧实现对照：`git show HEAD:…httpclient.c` 编出的库跑 `test_select`，**6 项 FAIL**
  （两组 EINTR 各丢长度 / 内容 / 耗时三项；第一组 0.4 秒就报失败）。
- 变异三处：去掉 EINTR 分支 → 6 项 FAIL；改成 `break`（当收完）→ 6 项 FAIL；
  改成一律 `continue` → 退出码 142，不表现为 FAIL（见上）。
- 整仓 `SKIP=mysql-client`：构建 0 警告；`make test` **1546 → 1561** 项（基线是同一天
  从 `git archive HEAD` 导出的改动前那棵树），check / sanitize / bench 全过。

---

## 2026-12-10

### http-client（第二阶段第 6 天：第 6、7、8 条——标志字不再被覆盖，`select` 的等待状态每轮重建）

三条都在"连上之后、读之前"这一小段里。放在一天做，是因为第 6 条要动一次接口、
第 7、8 条共享同一段循环头，分开做会在同一处改两遍。

- 第 6 条：`fcntl(sockfd, F_SETFL, O_NONBLOCK)` 是**覆盖**整个标志字。POSIX 对
  `fcntl` 的 F_SETFL 规定是把文件状态标志"设为第三个参数的值"，不是按位或，
  于是此前生效的 `O_ASYNC`、`O_DIRECT` 会被清掉。改为
  `http_set_nonblock(int fd)`（`F_GETFL` → 按位或 `O_NONBLOCK` → `F_SETFL`，
  失败返回 -1 并保留 `errno`），`http_create_socket` 调它、失败时关描述符。
  同一行上的第二个问题一并关掉：原来 `fcntl` 的返回值被丢掉，设不成非阻塞时
  调用方拿到的是一个"连着但仍然阻塞"的描述符。
- 为什么第 6 条必须提成一个公开函数：**覆盖与按位或在刚建好的 socket 上结果一模
  一样**。探针实测新 socket 的 `F_GETFL` 是 `0x2`，两种写法之后都是 `0x802`，
  一位不差——观测面为零。把描述符经手一次才能验：`test_flags` 先给 socketpair 置
  `O_ASYNC`（旧写法抹成 `0x802`），再拿一个以 `O_APPEND` 打开的普通文件
  （旧写法把 `0x8402` 抹成 `0x8802`），socket 的 `sock_fcntl` 与通用 `setfl()`
  两条内核路径各验一次。
- 第 7、8 条：`fd_set` 与 `timeval` 的声明与初始化都挪进 `while` 循环。
  `timeval` 有真差别——Linux 把它改写成"剩余时间"（`select(2)` 的 BUGS 一节写明），
  复用后第二轮只剩"5 秒减去上一轮"，几轮归零、退化成纯轮询。修完 5 秒的含义从
  "整次调用的总预算"变成"相邻两次数据之间最长等多久"（空闲超时），整次调用总时长
  因此没有上界——这是一次语义变化，已写进 `httpclient.h` 与 README 第 3 节。
  `fd_set` 在 Linux 上没有行为差别（`select` 只保留仍就绪的位，而这条描述符每轮
  都就绪），只能靠变异间接证明用例在读它。
- 新增 `tests/test_flags.c` 17 项、`tests/test_idle.c` 8 项，`make test` 47 → **72 项**。
  `test_idle` 是唯一用 `fork` 的测试二进制：`http_collect_response` 会阻塞，
  要"对端在另一时刻写字节"就得有第二个执行体；子进程 `_exit`、父进程 `alarm(30)`
  兜住"永不返回"的坏实现。它也是唯一按秒计的，两项合计约 11 秒。
- 构建上的一处例外：`test_idle` 要 `fork` / `waitpid` / `kill` / `nanosleep` /
  `clock_gettime` / `alarm`，`-std=c11` 打开 `__STRICT_ANSI__` 后 glibc 不给任何
  `_POSIX_C_SOURCE`（实测 4 条 error），所以 `Makefile` 只给这一个目标加
  `-D_POSIX_C_SOURCE=200809L`（`IDLE_CPPFLAGS`）。库本身仍然零宏。

验证：

- 默认与加严（十二个 `-W`）构建各 0 警告；`make test` 72 项（7 + 22 + 8 + 10 + 17 + 8）
  0 失败；`make check` 5 项；`make sanitize` 72 + 5 项无 ASan/UBSan 报告；
  `nm -g --defined-only bin/libhttpclient.a` 恰好六个 `T`。
- 旧实现对照：用 `git show HEAD:src/http-client/src/httpclient.c` 编出的库跑新用例，
  `test_idle` 3 项 FAIL（15 字节 / 内容不符 / 耗时 5.0 秒）；`http_set_nonblock` 在
  旧库里不存在，补一个"旧写法"的同名函数（`fcntl(fd, F_SETFL, O_NONBLOCK);
  return 0;`）后 `test_flags` 6 项 FAIL。
- 变异四处：①覆盖写法回退 → `test_flags` 4 项 FAIL（`test_idle` 全过，两条正交）；
  ②`timeval` 挪出循环 → `test_idle` 3 项 FAIL；③重建里漏 `FD_SET` →
  `test_idle` 5 项 FAIL；④`fd_set` 挪出循环 → **0 项 FAIL**，预期如此（见上）。
- 整仓 `SKIP=mysql-client`：构建 0 警告；`make test` **1521 → 1546** 项
  （基数是同一天从 `git archive HEAD` 导出的改动前那棵树跑出来的），
  `make check` / `make sanitize` / `make bench` 全过（sanitize 无报告）。
- 记录上一处数字口径：12-08 记的 1515、12-09 记的 1525 在本机都复现不出来
  （1525 与实测 1521 差 4，来源未查清）。此后本节只写"先跑基线、再跑改后"的成对数字。

---

## 2026-12-09

### http-client（第二阶段第 5 天：第 5 条——初始分配的容量与它的用途对齐）

容量与初始化必须一起改，单独改哪一半都留下一条没人看得见的路径。

- 第 5 条：`malloc(sizeof(int))` + `memset(result, 0, sizeof(int))` 改成
  `malloc(1)` + `result[0] = '\0'`。用途只是"存一个空字符串"（含结尾 NUL 的
  1 字节），`int` 的宽度与本模块的容量需求没有关系（C11 6.2.5p5：`int` 的大小
  由实现定义），x86-64 上 `sizeof(int) == 4 >= 1` 使"够用"成为 ABI 巧合而不是
  不变量。依据：写入字节数超出分配得到的字节数是未定义行为（C11 6.5.2.1p2）。
- 只改容量、不改初始化会被三层挡住，全部实测：编译期 `-Wstringop-overflow`
  （`memset` 写 4 字节到 1 字节的对象，目标大小来自 `malloc` 的 `alloc_size`
  属性）、运行期 fortify 的 `__memset_chk` 终止（退出码 134）、ASan
  `heap-buffer-overflow` `WRITE of size 4`。关掉 fortify 之后静默通过——那条写
  落在 glibc 最小 chunk 的可用空间里。
- 只改初始化、不改容量不崩也不报警告，只有观测"向分配器要了多少字节"才看得见，
  所以新增 `tests/test_alloc.c` 10 项：链接期符号替换
  （`-Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc`）记录请求字节数。
  空应答（`recv` 第一次就是 0）钉初始容量；12288 字节多轮钉容量账面——请求量严格
  递增、最后一笔恰好是最终长度 + 1、没有一笔超过它。`make test` 37 → **47 项**。
- 观测面本身有价值的一处发现：只拦 `malloc` 会漏掉修复前的代码。-O2 下
  `malloc(n)` + `memset(p, 0, n)` 被 GCC 折成 `calloc(1, n)`
  （`-foptimize-strlen`），`nm -u` 里只剩 `calloc`；加 `-fno-optimize-strlen`
  之后 `malloc` 回来、`calloc` 消失。因此旧实现在 -O2 下报 `calloc(4)`、
  在 -O0 下报 `malloc(4)`——优化器改的是调用形态，而观测面钉在形态上。

验证：

- 默认与加严（十二个 `-W`）构建各 0 警告；`make test` 47 项（7 + 22 + 8 + 10）
  0 失败；`make check` 5 项；`make sanitize` 47 + 5 项无 ASan/UBSan 报告。
- 旧实现（改动之前的源码编出的 `libhttpclient.a`）跑 `test_alloc`：两项初始分配
  项 FAIL，日志分别是 `calloc(4)`（-O2）与 `malloc(4)`（-O0）。
- 变异三处：容量回退 → 2 项 FAIL；初始化回退 → 编译警告 + fortify 终止 + ASan
  `WRITE of size 4`；`realloc` 少算结尾 NUL → 容量账面 1 项 FAIL，ASan 在
  `strncat` 报 `heap-buffer-overflow`。
- 整仓 `SKIP=mysql-client`：构建 0 警告，`make test` 1515 → **1525** 项，
  `make check` / `make sanitize` / `make bench` 全过（sanitize 无报告）。

---

## 2026-12-08

### http-client（第二阶段第 4 天：第 1、10 条一起关——失败的 -1 不再被当描述符，描述符不再泄漏）

两条缺陷在同一条代码路径上，必须一起关：只修第 1 条（判 `socket()` 的返回值）而不加
`close`，失败路径照样泄漏；只加 `close` 不修第 1 条，`-1` 仍然会进 `connect`。

- 第 1 条，`socket()` 这一层：`http_create_socket` 里 `if (sockfd < 0) return -1;`。
  原来 -1 会进 `connect`，得到 EBADF 并把真正的 `errno`（EMFILE 等）覆盖掉——
  返回值同样是 -1，只有 errno 能分辨"描述符耗尽"与"描述符非法"。
- 第 1 条，组合层：`http_send_request` 改判 `http_create_socket` 的返回值
  （`sockfd < 0` → NULL），替掉 12-07 那处 `ip == NULL`。那处判空的理由是
  "create_socket 的 -1 在本函数里没人看"，第 1 条一修，这条理由就不成立了；
  同一个条件不必在两层各判一次。`ip` 为 NULL 时仍走这条路（create_socket 自己的
  NULL 守卫立刻返回 -1，不发系统调用）。
- 第 10 条：`connect` 失败分支 `close(sockfd)`，`http_send_request` 在四条出口上
  （连接失败、拼请求失败、收应答失败、成功）各 `close` 一次。关之前先把 `errno`
  存出来、关完写回：POSIX 允许 `close` 失败时改写 `errno`，"连接失败"这个状态
  不能被 `close` 的副作用冲掉。
- 用例：新增 `tests/test_fd.c` 8 项，`make test` 29 → **37 项**。观测手段是
  `/proc/self/fd` 的条目数（Linux 专有，但每次构建都跑）。两个靶子各有分工：
  不可达地址 `255.255.255.255`（`connect` 立刻 ENETUNREACH，不依赖 80 端口有没有
  监听）钉第 10 条；把 `RLIMIT_NOFILE` 软上限压到 64 再开满 `/dev/null` 造 EMFILE，
  钉第 1 条的 errno。

验证：

- 默认与加严（十二个 `-W`）构建各 0 警告；`make test` 37 项（7 + 22 + 8）0 失败；
  `make check` 5 项；`make sanitize` 37 + 5 项无 ASan/UBSan 报告。
- 回环 200 次真实请求（临时副本把端口换成 8080，`python3 -m http.server` 当对端）：
  描述符 **3 → 3**；改动之前同一脚本是 **3 → 203**（每次泄漏一个，正是第 10 条的
  可观测形式）。ASan + `detect_leaks=1` 下同一条脚本 200 次同样 3 → 3、无报告。
- 用改动之前的库跑新用例（`git show HEAD:` 那版源码编出来的 `libhttpclient.a`）：
  第 3 项 `失败后描述符数不变` FAIL，第 4 项在 `FD_SET(-1, ...)` 上以
  `buffer overflow detected` 终止（退出码 134）——旧实现在这条路径上连"返回空串"
  都走不到。
- 变异三处：删 `socket()` 检查 → `EMFILE 还是 EBADF` 那 1 项 FAIL（正是设计给它
  的那一项，返回值分辨不出来、只有 errno 能）；删 `connect` 失败分支的 `close` →
  2 项 FAIL；删组合层的 `sockfd < 0` → 退出码 134，**不表现为 FAIL**
  （`FD_SET(-1, ...)` 的负移位，与 12-06、12-07 同一坑：判变异要看退出码）。
- 外网不可用不是本次改动引起的：这台机器的 DNS 走 Clash 的 fake-IP，
  `getent hosts example.com` 得到 `198.18.0.190`，TCP 能建立但对端零字节返回，
  新旧实现都是"5 秒超时 + 空串 + 退出码 0"。成功路径的实测因此放在回环上，
  不拿外网当证据。
- 顺带把整仓测试项数算对：按各模块自报的汇总行相加，改动前 **1507**、改动后
  **1515**。此前各节写的 1024 复现不出来（只累加了部分模块的结果），也没有查清
  是哪一步算错；从今天起只写这个可重算的数字。

---

## 2026-12-07

### http-client（第二阶段第 3 天：关掉第 2 条——空指针在三个入口上终止，进程不再崩）

第 2 条是"`gethostbyname` 返回 NULL 时不终止"，从 11-24 入库起就是全模块唯一还能让
进程崩的一条。今天只做这一条，动的是三处 `if`，但三处拦的是三条不同的路径，缺任何
一处都还剩一条路能把 `NULL` 送到解引用上。

- `http_host_to_ip`：`hostname == NULL` 直接返回 NULL。不设它，`NULL` 原样进
  `gethostbyname`——POSIX 没有规定它对无效名字的表现，glibc 2.35 实测 SIGSEGV
  （3 行 stub 直接调 `gethostbyname(NULL)`，退出码 139）。源码注释原先写着
  "glibc 内部先判 NULL 再返回 NULL"，是凭印象写的，已按实测改正。
- `http_create_socket`：`ip == NULL` 返回 -1。这是原始崩溃点，也是公开函数；
  只在组合层拦的话，直接调用它的人仍然崩在 `inet_addr` 里（`POSIX` 给 `inet_addr`
  规定的输入是"标准点分十进制形式的字符串"，NULL 连字符串都不是）。
- `http_send_request`：拿不到地址就返回 NULL。不能靠 `http_create_socket` 的 -1：
  那条 -1 在本函数里没人看（第 1 条未修），于是失败会一路走到 `send(-1)` 与
  `http_collect_response(-1, ...)`，最后返回一块**内容为空**的字符串——调用方看到
  "成功但应答为空"，比崩更难查。第 1 条与第 2 条的实际耦合点就在这里。
- 用例：`tests/test_api.c` 3 → 7 项。两项直接调入口；第三项用**空串**主机名而不用
  NULL（用 NULL 的话 `http_build_request` 自己的检查先返回 -1，`ip` 守卫根本走不到，
  用例会因为别的原因假绿——变异检验第一次就是这么骗过去的）；第四项只钉
  "NULL 进、NULL 出、不崩"这条契约，注释里写明它不覆盖守卫。空串在解析器里本地失败
  （实测 5 ms、`h_errno = 3`、`strace -e trace=network` 里没有 `AF_INET` socket），
  四项因此都不出网。
- 顺带把 `http_build_request` 与 `http_collect_response` 补进参数契约：第 5 节写着
  "12-06 又加了两个新函数进去"，而 `test_api.c` 里一直只有三个指针，这句话此前是假的。

验证：默认与加严（十二个 `-W`，含 `-Wsign-conversion`、`-Wpedantic`、`-Wcast-qual`）
构建各 0 警告；`make test` **29 项**（7 + 22）0 失败、`make check` 5 项、
`make sanitize` 29 + 5 项无 ASan/UBSan 报告；真实域名 `nonexistent.invalid`
从退出码 139（ASan 报 `SEGV` 在 `inet_addr`）变成退出码 2，ASan 构建同样干净；
整仓 `SKIP=mysql-client` 构建 0 警告、`make test` **1024 项**、check / sanitize 全过。

变异三处，全部被抓住，**但没有一条表现为 FAIL**：删组合层守卫 → 退出码 134
（`-1` 被当描述符送进 `FD_SET`，`1UL << (-1 % 64)` 是负移位，C11 6.5.7p3 定义为
未定义行为；UBSan 报 `shift exponent -1 is negative`，fortify 版 `__chk_fail` 终止），
删另两处守卫 → 段错误。判变异只看有没有 `FAIL`，这一天会得出"三处守卫都没被测到"
的反向结论——这条与 12-06 那次 `abort` 的教训是同一个。

---

## 2026-12-06

### http-client（第二阶段第 2 天：拆出"拼请求"与"收应答"，请求字节与收尾行为第一次成为断言）

昨天拆库只动了链接属性，报文逻辑还关在 `http_send_request` 里，用例控制不了它的输入。
今天按优先级 2 把两段各提成一个函数，缺陷列表里第 3、4 条随之关闭——它们不是顺手
修的，而是"给这个函数定返回值语义"就必然要做出的判断。

- 新增 `http_build_request(host, resource, out, cap)`：两遍 `snprintf`，第一遍只问
  长度、第二遍才写，`cap` 不够返回 -1 且**一个字节都不写进 `out`**。为什么必须先问
  长度：`sprintf` 写越界的那一刻就已经是 C11 6.5.2.1p2 的未定义行为，事后检查救不
  回来；而只写一遍的话，失败路径上 `out` 会被半截请求污染，"失败时不留痕迹"这条
  契约就没法断言了。第 3 条因此关闭。
- 新增 `http_collect_response(fd, **buf, *len)`：从 `http_send_request` 的 `while`
  循环原样搬出，`recv` 返回 -1 单独判为失败（原来 `(size_t)-1` 会把长度回绕成 0，
  `realloc(p, 0)` 释放并返回 NULL，紧接着 `strncat` 写 NULL——11-24 实测段错误的那条
  路径）。第 4 条因此关闭。**没动的**：初始分配仍是 `malloc(sizeof(int))`（第 5 条）、
  `timeval` / `fd_set` 仍不在循环里重建（第 7、8 条）、socket 仍不 `close`
  （第 10 条）、`send` 的返回值仍不检查（第 11 条）——它们都不影响返回值语义。
- `http_send_request` 退化成三步串联（解析 → 建连 → 拼 + 发 + 收），失败返回 NULL。
  驱动因此多一个分支：打一行到 stderr、退出码 2。不能再把 NULL 交给 `printf` 的
  `%s`——按 C11 7.21.6.1p8 那要求参数指向以 NUL 结尾的字符数组。
- 新增 `tests/test_wire.c` 22 项，全部离线：请求字节与**手写**字面量逐字节比对
  （含结尾 NUL、含 `Connection: close` 后面那个多出来的空行）、容量边界四项
  （`cap` = 字节数 + 1 装得下 / = 字节数返回 -1 / 失败时不写 / `cap = 0`）、空指针
  三项、第 3 条的正反例（5000 字符装不进 4096，4000 字符装得下）；收尾十项用回环上
  自建的一对 TCP 描述符（`socket`/`bind`/`listen`/`connect`/`accept`，不 fork、
  不起线程、不出网）：完整应答、对端零字节关闭、12288 字节分三轮以上、
  对端 `SO_LINGER(1,0)` 关闭。
- 新记第 16 条：`select` 返回 -1（EINTR / EBADF）与返回 0 走同一条 `break`，
  于是"读失败"与"时间到"在返回值上分不开。拆出函数之前它只是循环里的一个 `break`，
  现在它是公开函数的契约缺口。
- 验证：默认与加严（十二个 `-W`）构建各 0 警告；`make test` **25 项**（3 + 22）
  0 失败、`make check` 5 项、`make sanitize` 25 + 5 项无 ASan/UBSan 报告；
  变异检验三处分别命中 2 / 5 / 崩溃（去掉 `len < 0` 守卫后 abort，
  `free(): double free detected in tcache 2`，退出码 134）；回环端到端（临时副本
  改 8080）请求字节与昨天逐字节相同、应答原样取回，对端 RST 时退出码 2 且 ASan 构建
  同样干净；整仓 `SKIP=mysql-client` 构建 0 警告、`make test` **1020 项**、
  check / sanitize / bench 全过；`git archive HEAD` 导出已提交树复验通过。

## 2026-12-05

### http-client（第二阶段第 1 天，窗口首日：拆成 `httpclient.h` + `libhttpclient.a` + 薄驱动）

`dns-client` 窗口在 12-04 关闭（16 条缺陷修了 10 条、第 10 条一半），今天起是
`http-client` 窗口。按优先级 1 做第一件事，**函数体一行未改、缺陷一条未修**：
请求字节与 11-24 入库那份逐字节相同，验证方式是回环抓包对照。

- 目录从"单文件程序"变成库：`include/httpclient.h`（3 个函数 + 调用约定）、
  `src/httpclient.c`（实现，去掉 `main`）、`src/main.c`（14 行驱动）。
  `src/httprequest.c` 删除。三个函数从 `static` 改成外部链接，`host_to_ip` 改名
  `http_host_to_ip`——C 只有一层全局命名空间，外部符号必须带模块前缀，
  否则与别处的同名函数在链接期冲突，且报错点落在调用方。
- `Makefile` 补 `lib` / `cli` / `check` / `bench`，`test` 的含义随之改变：原来
  `make test` 跑 `tests/smoke.sh`（5 项命令行行为），现在 `test` 是库的单元用例、
  `smoke.sh` 归 `check`。`bench` 只打印原因：可量的对象是收应答的拷贝量，
  要等 `collect_response` 拆出来。
- 新增 `tests/test_api.c` 3 项，全部不碰网络：三个函数的签名契约（写进显式类型的
  函数指针里，漂移即编译错误）、`localhost` 经 `/etc/hosts` 解析成 `127.0.0.1`、
  两次调用返回同一块静态缓冲区（第 14 条的可观测形式，`httpclient.h` 因此把
  "不可重入"写成接口约定的一部分）。**请求字节与应答收尾仍然一条都没断言**：
  两者都关在 `http_send_request` 内部，输入无法由用例控制；`build_request` 与
  `collect_response` 是 12-06 的事。
- 文档改正两处，两处都是"照格式串/照旧编号读出来"而不是对实际东西核过的：
  ① 第 3 节把请求字节写成 `Connection: close` 之后一个 CRLF 结束头部；抓包看到的是
  `Connection: close\r\n\r\n\r\n`——格式串 `"%s\r\n" "\r\n"` 碰上自带 `\r\n` 的
  `CONNETION_TYPE` 宏，多一个空行。它不构成协议错误（RFC 9112 §2.2 原文要求服务器
  "SHOULD ignore at least one empty line (CRLF) received prior to the request-line"），
  但文档必须写实际字节。② 全文 12 处"第 9 节 / 第 10 节"整体错位一节
  （已知局限是第 8 节、待办是第 9 节），源码注释与注释里的引用一并改。
- 根 `README`：http-client 那一行去掉"admission state"，改写为"since 2026-12-05 a
  library"，测试列改成 3 + 5 项；"three modules still in admission state" 改为两个
  （`tcp-server`、`epoll-server`），布局注释同步。

验证（内网 Ubuntu 22.04.5，`192.168.31.192`，内核 6.8.0-149，gcc 11.4.0，16 线程）：

- 默认构建 0 警告；加严（十一个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）0 警告。
- `make test` 3 项 0 失败；`make check` 5 项 0 失败；`make sanitize` 3 + 5 全过，
  无 ASan/UBSan 报告。
- `nm -g --defined-only bin/libhttpclient.a` 恰好三个 `T`：`http_host_to_ip` /
  `http_create_socket` / `http_send_request`；`nm -u` 里没有本模块自己的符号
  （驱动链接行是 `main.o libhttpclient.a`，没有模块源码，独立可链接每构建一次验一次）。
- 回环功能复验用 `/tmp` 里的临时副本（只把 `htons((uint16_t)80)` 改成 8080，
  其余逐字节相同）：假服务器收到
  `GET /doc.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n\r\n`，
  回 `HTTP/1.1 200 OK / Content-Length: 5`，客户端原样取回正文。
- 整仓 `SKIP=mysql-client`：默认构建 0 警告，`make test` / `make check` 全过。

## 2026-12-04

### dns-client（第二阶段第 8 天，窗口最后一天：TTL 最高位按 RFC 2181 §8 当作 0；第 15 条关闭）

RFC 1035 §4.1.3 只说 TTL 是 32 位无符号整数，没说这 32 位里有几位有效。RFC 2181 §8
补上这一层：TTL 是无符号数，范围 `0 .. 2^31-1`；发送时编码在 32 位字段的低 31 位，
最高位（符号位）固定为 0；接收方遇到最高位为 1 的值要**整个当作 0**，不是截掉最高位，
也不是当成负数。原实现 `ntohl` 之后直接存进 `uint32_t`，一份 4 字节全 1 的 TTL 会变成
4294967295 秒（约 136 年）——一个看起来完全合法、实际不可用的时长。

- `dns_parse_response` 在 `ntohl` 之后加一行 `if ((ttl & 0x80000000U) != 0U) ttl = 0;`。
  放在解析里而不是驱动里：`struct dns_item.ttl` 是库交出去的"有效 TTL"，这条规则属于
  协议层；留给调用方，每个使用者都得重复一遍，漏一处就多一处 136 年的缓存时长。
- 新增 `testdata/ttl-msb-set.bin`（TTL `80 00 00 00` = 2147483648，应读成 0）与
  `ttl-msb-clear.bin`（TTL `7f ff ff ff` = 2147483647，§8 允许的上限，应原样保留），
  各 48 字节，地址分别取 `198.51.100.8` / `198.51.100.9`（TEST-NET-2，RFC 5737）。
  两份必须成对：只有第一份时，"把每个 TTL 都清成 0"同样能通过，而那会抹掉所有正常
  的缓存时长；取边界值而非随便一个大数，是因为"上限是否被一起清掉"这类差一位的错误
  只在边界上露出来。`test_response` 38 → 48 项。
- 变异验证：删掉那一行 → 1 项失败（`ttl-msb-set.bin` 得到 2147483648）；改成
  `ttl >= 0x7FFFFFFFU` 也清 0 → 1 项失败（对照组得到 0）；改成无条件 `ttl = 0`
  → 5 项失败（四份正常应答的 TTL 也全错）。第一行说明这条缺陷此前没有任何用例能看见。
- 文档：README 第 8 节第 15 条标已修；11-29 记这条时把 §8 写成"32 位有符号整数"，
  对着原文改正（原文是 unsigned，只是"最高位为 0"与符号位位置重合）；"实现记录"加
  12-04 一节，引原文两句；`dnsclient.h` 写明 `ttl` 的取值恒在 `0 .. 2^31-1`。

验证（内网 Ubuntu 22.04.5，`192.168.31.192`，内核 6.8.0-149，gcc 11.4.0，16 线程）：

- 默认构建 0 警告；加严（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）0 警告。
- `make test` 24 + 48 + 49 项 0 失败；`make check` 3 项；`make sanitize`
  24 + 48 + 49 + 3 全过，无 ASan/UBSan/LSan 报告。
- 真实查询 `www.baidu.com` → CNAME `www.a.shifen.com` → `183.2.172.177`，TTL 606 秒，
  与 `dig @114.114.114.114 +noall +answer` 的 A 记录 606 一致。真实服务器不会发最高位
  为 1 的 TTL（§8 要求发送方置 0），所以"读成 0"这条规则只能靠固定字节验证，
  真实查询能验的只是"没把正常值改坏"。
- 整仓 `SKIP=mysql-client`：默认构建 0 警告、test / check / sanitize 全过。

## 2026-12-03

### dns-client（第二阶段第 7 天：事务 ID 换 `getrandom`；第 3 条关闭）

配对（12-02）只在 ID 难猜时才算数：一份能猜出来的 ID 让"伪造一份配得上的应答"
从 16 位搜索降到"猜时间"。原实现两处都错——`srandom(time(NULL))` 每次调用都重置
种子，同一秒内的查询拿到同一个 ID；`random()` 是线性同余序列，看到输出就能推下一个。
RFC 5452 §9.2 把"事务 ID 与源端口不可预测"列为缓存投毒的第一道防线。

- `dns_create_header` 的 ID 改由 `random_u16()` 取，两级来源：`getrandom(2)`
  （Linux 3.17+，glibc 2.25 起在 `<sys/random.h>` 里声明，本机 glibc 2.35 上是
  无条件声明，不需要 `_GNU_SOURCE`）取 2 字节，`flags` 传 0——熵池未初始化时
  宁可阻塞，也不要拿可预测的 ID 把查询发出去；返回值按"可能少于请求量"处理，
  循环补齐。`getrandom` 不可用（`ENOSYS`、被 seccomp 拦）时退到
  `open("/dev/urandom") + read`。两条路都失败则 `dns_create_header` 返回 -1：
  拿不到不可预测的 ID 就不该发查询。
- 源端口那一半（同一条 §9.2）不在本层手里：内核在 `connect` / `sendto` 时从
  `net.ipv4.ip_local_port_range` 里挑，本模块能保证的只有"每次新建 socket、
  不 `bind` 固定端口、不开 `SO_REUSEADDR`"。这一点写进 README 的"对外接口"，
  因为它是"为什么不自己管端口"的依据，不是遗漏。
- 顺手去掉 `-D_DEFAULT_SOURCE`：该宏原来的存在理由是 `random` / `srandom` /
  `bzero` 藏在 `__USE_MISC` 之后，库里不再引用它们之后就没有必要了。用"只给
  `_POSIX_C_SOURCE=200809L`"单独编过一遍，两个源文件 0 警告。
- 用例加 2 项（`test_message` 22 → 24）：连续 512 次 `dns_create_header` 都返回 0；
  512 个 ID 里至少 400 个不同值。断言的是**退化**而不是"不可预测"——后者是对
  攻击者而言的性质，进程内没有观察点能证明，只能靠取值来源保证（下一步用
  `nm -u` 与 `strace` 验）。512 份样本从 65536 个值里抽，不同值个数的期望 510.0，
  跌到 400 以下的概率约 `1e-19`。

变异验证：把 `dns_create_header` 换回 `srandom(time(NULL))` + `random()` 重编同一个
用例，报"512 份样本只有 1 个不同值（要求 ≥ 400）"，其余 23 项照旧通过。

验证（内网 Ubuntu 22.04.5，`192.168.31.192`，内核 6.8.0-149，gcc 11.4.0，16 线程）：

- 默认构建 0 警告；加严（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）0 警告。
- `make test` 24 + 38 + 49 项 0 失败；`make check` 3 项；`make sanitize`
  24 + 38 + 49 + 3 全过，无 ASan/UBSan/LSan 报告；`test_message` 重复 20 次全过。
- 512 次取样实测 509 / 510 / 511 个不同值（三次），与期望 510.0 一致。
- `strace -e trace=getrandom ./bin/dns-client www.baidu.com`：`getrandom(buf, 2, 0)
  = 2`（另有两条 8 字节 `GRND_NONBLOCK` 的是 glibc 自己的）。
- `/dev/urandom` 兜底：`LD_PRELOAD` 一个让 `getrandom` 返回 `ENOSYS` 的桩之后，
  `strace` 里 512 次取样对应 512 次 `/dev/urandom` 打开，不同值 511 个。
- `nm -u bin/libdnsclient.a` 的未定义符号里没有 `random` / `srandom` / `time`，
  有 `getrandom` / `open` / `read`。
- 真实查询 `www.baidu.com` → CNAME `www.a.shifen.com` → `183.2.172.177`、TTL 603 秒。
- 整仓 `SKIP=mysql-client`：默认与加严构建各 0 警告；test（dns-client 24 + 38 + 49，
  其余模块见各自 README）与 check（含 dns-client 3 项）全过；sanitize 全过；bench 正常。
- `git archive HEAD` 导出已提交树复验一次，结论同上，`testdata/` 八份字节数原样。

没有做的：第 15 条（TTL 最高位按 RFC 2181 §8 当 0）仍未动，它要一份"最高位为 1"
的固定字节和一条独立断言，留给窗口最后一天；`QTYPE` / `QCLASS` 未比对；命令行仍只查
默认服务器、仍以 0 退出（第 10 条的另一半、第 14 条）。

---

## 2026-12-02

### dns-client（第二阶段第 6 天：应答与请求配对；第 16 条关闭）

昨天把假服务器做出来时顺手记下第 16 条：服务器按 RFC 1035 §4.1.1 把请求的事务
ID 抄回答应，客户端从不比对，也没有比对问题段的 QNAME。到达这条已经 `connect`
的 socket 的第一个数据报就被当成本次查询的结果——同一台服务器晚到的旧应答因此
能冒充答案。这一天修它。

- `dns_client_query` 收到的数据报先过两道检查：前 2 字节与请求的事务 ID 相同
  （`memcmp` 按字节比，不经 `ntohs`——比的是报文里的字段，不是主机序的数值）；
  问题段第一段的 QNAME 与请求相同（两侧都用 `dns_name_read` 还原成文本再
  `strcasecmp`，依据 RFC 1035 §2.3.3 域名比较大小写无关、§4.1.2 应答复制问题
  段）。配不上就丢掉、继续等。
- `QDCOUNT` 为 0 的应答判为不匹配。§4.1.2 要求应答复制问题段，没有问题段的
  报文无法证明它是这次查询的答案。代价写在 README：不合规的错误应答会表现为
  超时而不是"零条记录"，而 RCODE 本来也没读（第 14 条）。`QTYPE` / `QCLASS`
  尚未比对，进待办。
- 等待结构从"一次 `recvfrom`"变成"循环 + 一份预算"：`CLOCK_MONOTONIC` 记下窗口
  起点，每轮按剩余毫秒重设 `SO_RCVTIMEO`。否则第 n 份不匹配的报文之后又能等满
  一整段上限，总时长随报文数增长。`timeout_ms` 的语义因此从"单次 `recvfrom` 的
  上限"变成"整次查询共用的预算"。
- 零长度数据报不再交给解析：长度 0 一定配不上（比报文头短），丢掉继续等。旧
  实现把它当成"收到 0 字节"返回给调用方，等于让一个空数据报冒充答案。
- `tests/test_net.c` 的假服务器改成按脚本连发：每份应答可以指定"ID 用请求里的
  值"还是"逐位取反"（模拟过期/伪造应答）。新增 17 项，`test_net` 32 → 49 项。
  旧应答的地址与 TTL 都换成另一组（`203.0.113.9` / 111），这样"客户端用了哪一份"
  在出参上直接可读。

变异验证（同目录改一处源码后重编重跑）：

| 变异 | 命中 | 实测 |
|---|---|---|
| ID 比较失效（`memcmp(req, resp, 2)` → `memcmp(req, req, 2)`） | 6 项 | `得到 "203.0.113.9"，期望 "198.51.100.7"`、`得到 111，期望 604800`、只有旧应答那条 4 项 |
| QNAME 比较失效（`return 1;`） | 3 项 | `得到 45，期望 -2`、`得到 1，期望 0`、`得到 0，期望 1` |
| QDCOUNT=0 时只按 ID 采纳（`return 1`） | 2 项 | `得到 12，期望 -2`、`得到 0，期望 1` |

对照组：把旧应答的 ID 改成正确值（`spec.stale = 0`），同一组字节被正常采纳，
出参是 `203.0.113.9` / 111——写用例时 `test_stale_only` 一度误用只回一份的
`ask` 包装，忘了置 `stale`，四条断言当场报错。它证明新用例拒绝那份应答的原因是
ID，而不是内容（内容是完全合法的应答，只是不属于这次查询）。

验证（内网 Ubuntu 22.04.5，`192.168.31.192`，内核 6.8.0-149，gcc 11.4.0，16 线程）：

- 默认构建 0 警告；加严（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）0 警告。
- `make test` 22 + 38 + **49** 项，0 失败（默认与加严各一次）；`make check` 3 项；
  `test_net` 重复 20 次全过。
- `make sanitize`：22 + 38 + 49 + 3 全过，无 ASan/UBSan/LSan 报告。
- 配对用例的实测等待 302 / 304 / 304 ms（预算 300 ms），偏差与 11-30 那条
  2023 ms 同源：`SO_RCVTIMEO` 的精度受内核时钟中断粒度限制，只会晚到不会早到。
- 真实查询仍正常：`www.baidu.com` → `153.3.238.28` / `153.3.238.127` 两条 A、
  TTL 35 秒，与 `dig @114.114.114.114 +noall +answer` 逐字段一致。这条是必须跑
  的——真实服务器若不在应答里复制问题段，配对会误伤，表现为空输出 + 超时。
- 整仓 `SKIP=mysql-client`：`make` 0 警告；test（226 → 242 项）/
  check（64 项 + 3 项）/ sanitize / bench 全过。`make test` 编到 `contact-list`
  的 `tests/test_seed.c` 时仍有一条既存 `-Wformat-truncation=`，与昨天一样，
  不是今天引入的。

没有做的：`QTYPE` / `QCLASS` 没比对（本库只问 A / IN，解析侧也只收 A 记录）；
事务 ID 仍由 `srandom(time(NULL))` 生成（第 3 条）；命令行仍只查默认服务器、
仍以 0 退出（第 10 条的另一半、第 14 条）。

---

## 2026-12-01

### dns-client（第二阶段第 5 天：假服务器把"构造 → 发送 → 接收 → 解析"接起来；库源码 0 行改动）

昨天留下了两条没有用例的分支：`timeout_ms <= 0`（不设上限）和"收到应答之后
返回值与出参对不对"。两条是同一个缺口——**没有会回包的对端**。这一天只加用例，
库的源码一行未改：要解决的不是"哪条逻辑错了"，而是四层各自的用例都绿、接缝处
仍是空白（`recvfrom` 的返回值有没有漏传、解析用的缓冲区与接收用的是不是同一块，
只有接起来才看得见）。

- `tests/test_net.c` 加一个 `fork` 出来的假服务器：父进程 `bind` 一个回环 UDP
  socket（端口由内核挑）后 `fork`，子进程 `recvfrom` 收请求、把请求的事务 ID
  抄进应答、`sendto` 发回去、通过管道把自己看到的数值（收到多少字节、`sendto`
  的返回值、是否正常退出）交给父进程，然后 `_exit`。父进程 `close` 掉自己那份
  socket 再调 `dns_client_query`，回来读管道、`waitpid`。新增 16 项，`test_net`
  共 32 项。
- 应答是文件里的 45 字节常量，手工按 RFC 1035 §4.1 编码，与 `testdata/` 同源：
  `example.com` 的 A 记录、TTL 604800、地址 `198.51.100.7`（TEST-NET-2，
  RFC 5737）。TTL 取 604800 是因为三种读法必须给出三个不同的数——`00 09 3a 80`
  只读高 2 字节得 9、只读低 2 字节得 14976、按 4 字节读得 604800；`a-simple.bin`
  的 300 分不出后两种（低 2 字节恰好也是 300）。
- 另两份断言：NXDOMAIN（`ANCOUNT = 0`、`RCODE = 3`）走完整条链路时返回收到的
  29 字节、出参为"没有记录"，而不是 -1——"服务器明确说没有"与"报文坏了"要
  分开处置。`timeout_ms = 0` 与 `-1` 各两条：不设上限的两种写法都不能把正常
  应答判成超时。
- 三处非显然的选择写进了 README 的"实现记录"：`fork` 而不是线程（进程隔离让
  "子进程死在半路"变成可断言的 `WIFEXITED`，也不必给整个模块加 `-pthread`）；
  子进程自己也设 3 秒接收上限（否则用例写错时 `make test` 卡死而不是失败）；
  子进程用 `_exit`（不刷继承来的 stdio 缓冲与检查器退出钩子）。`timeout_ms <= 0`
  的两条挂了 `alarm(10)`，它们是唯一可能无限等待的调用。
- 新记第 8 节第 16 条：**应答与请求从不配对。** 假服务器按 RFC 1035 §4.1.1
  把请求的 ID 抄回答应，而客户端从不比对它，也没有比对问题段的 QNAME。风险被
  "每次查询新建 socket + 临时端口 + `connect` 的过滤"压低，能漏过的只剩同一台
  服务器晚到的旧应答；修法要与"回错 ID 的假服务器"用例一起做，已进待办。

变异验证（同目录改一处源码后重编重跑，用来证明这套用例会失败）：

| 变异 | 命中 | 实测 |
|---|---|---|
| `return n;` → `return 0;` | 4 项 | `得到 0，期望 45` ×3、`得到 0，期望 29` |
| TTL 只取低 16 位 | 1 项 | `得到 14976，期望 604800` |
| `timeout_ms <= 0` 直接返回 `DNS_ERR_TIMEOUT` | 4 项 | `得到 -2，期望 45`、`得到 0，期望 1` 各两条 |

验证（内网 Ubuntu 22.04.5，`192.168.31.192`，内核 6.8.0-149，gcc 11.4.0，16 线程）：

- 默认构建 0 警告；加严（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）0 警告。
  加严那一遍先报了 `tests/test_net.c` 里 `(void)write(...)` 的 `-Wunused-result`，
  已改成"写不满一条记录就以非 0 退出"——子进程猝死本来就该让父进程的断言失败，
  而不是被一个 `(void)` 强转吞掉。
- `make test` 22 + 38 + **32** 项，0 失败（两种构建各跑一次）；`make check` 3 项。
- `make sanitize`：22 + 38 + 32 + 3 全过，无 ASan/UBSan/LSan 报告。`fork` 出来的
  子进程走 `_exit`，不参与父进程那一侧的泄漏检查。
- 沉默对端那条的实测等待 151 ms（设定 150 ms），与昨天一致。
- `test_net` 重复跑 20 次全过（`fork` + 临时端口这类用例最容易抖），整套耗时
  0.159 s（其中 0.15 s 是那条 150 ms 的超时用例）；ASan 构建重复 10 次全过，
  `ASAN_OPTIONS=detect_leaks=1` 单跑一次无报告。
- 整仓 `SKIP=mysql-client`：`make` 0 警告，test / check / sanitize 全过，
  `make bench` 正常退出。顺带记一条**既存的**警告（不是今天引入的）：
  `make test` 编到 `contact-list` 的 `tests/test_seed.c` 时有一条
  `-Wformat-truncation=`，`git archive HEAD` 的干净树上同样有，属于那个模块的
  待办，今天不动它。

没有做的：第 16 条只记了没修（要配一条回错 ID 的用例，属于下一次改动）；
命令行仍只查默认服务器、仍以 0 退出。

---

## 2026-11-30

### dns-client（第二阶段第 4 天：接收超时 + 目标地址提成形参；第 7 条关闭、第 10 条修一半）

待办里的下一件事是"加超时，把"服务器不回包"变成可判定的失败"。动手时发现它不能
单独做：超时这条路径要断言，就得把包发到一个已知不会有人应答的地方，而服务器地址
是宏（第 10 条），用例改不了靶子。所以一天做了三件事，它们互为前提：

- 新增 `dns_client_query(domain, server_ip, port, timeout_ms, **items, *count)`：
  一次查询的"发给谁、发到哪个端口、等多久"全部提成形参（第 10 条的一半）。
  `dns_client_commit` 保留原签名，退化成用默认值（`114.114.114.114`、53、
  2000 ms）的包装，驱动因此一行没改。
- `setsockopt(SO_RCVTIMEO)`，只在 `timeout_ms > 0` 时设。依据是 POSIX
  `recvfrom(3p)`：设了 `SO_RCVTIMEO` 的读操作到点以 `EAGAIN` 失败；
  `setsockopt(2)` 规定 `timeval` 两成员全 0 表示不设超时，所以跳过调用与设 0 等价
  （第 7 条关闭）。
- 超时占一个独立的返回码 `DNS_ERR_TIMEOUT`（-2），其余失败仍是 -1；函数内部
  先存 `errno`、关完 socket 再放回去。分成两个码是因为处置方式相反：对端不回可以
  换服务器或重试，对端回了一份坏报文重试多少次都一样。不用 `errno` 传这个信息，
  是因为它随时会被下一个库调用覆盖（POSIX `errno(3p)`）。
- `inet_addr` 换成 `inet_pton`，返回值不等于 1 就返回 -1。这不是顺手清理：
  地址变成形参之后，一个拼错的字符串会让 `inet_addr` 返回 `INADDR_NONE`，
  而那正是 `255.255.255.255` 的数值——把"用户打错了"变成"把查询广播出去"，
  是这次改动**引入**的风险。

新增 `tests/test_net.c` 16 项，全部只碰 `127.0.0.1`：对端是本进程 bind 的 UDP
socket，收下包但永远不回。断言包括"等待不短于设定的 150 ms"（实测 156 ms，
短于它说明没设超时、长于它说明超时没生效）、"返回 `DNS_ERR_TIMEOUT`"、
"`errno` 仍是 `EAGAIN`"、"两个出参被清空"，以及**发出去的字节**——
从对端队列里取那条 29 字节数据报，逐字节比对报文头、QNAME、QTYPE/QCLASS。
另外两条：回环上未监听的端口返回 -1 而不是超时（内核回 ICMP port unreachable，
RFC 1122 §4.1.3.3）；地址串非法、指针为 NULL 各返回 -1。

改动前后的对照（靶子都是 `127.0.0.1:55353` 上一个只 bind 不回包的 socket；旧程序
是把 `HEAD` 的源码导出后只改两个宏编出来的，逻辑一字未动）：

| | 旧实现 | 新实现 |
|---|---|---|
| 返回 | 3 秒仍未返回，被 `timeout 3` 杀掉（退出码 124） | 2023 ms 返回 `-2`，`errno` 11（`EAGAIN`） |

"被 `timeout` 杀掉"只证明"3 秒内没返回"，不证明"永远不返回"——不带
`SO_RCVTIMEO` 的 `recvfrom` 等的是"有包或出错"，对端晚回它照样返回。问题在于
**过期**的应答与查询不再对应，而调用方没有任何办法给这段等待设上限。

验证（内网 Ubuntu 22.04.5，`192.168.31.192`，内核 6.8.0-149，gcc 11.4.0；
这台机器 11-27 至 11-29 不可达，今天恢复）：

- 默认构建 0 警告；加严（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）0 警告。
- `make test` 22 + 38 + **16** 项，0 失败；两种构建各跑一次。`make check` 3 项。
- `make sanitize`：22 + 38 + 16 + 3 全过，无 ASan/UBSan/LSan 报告。
- 真实查询：`www.baidu.com` → CNAME `www.a.shifen.com` → `183.2.172.177`、
  TTL 603 秒，与 `dig @114.114.114.114 +noall +answer` 逐字段一致，18 ms 返回；
  `ASAN_OPTIONS=detect_leaks=1` 下同一条命令无 LSan 报告。
- 整仓 `SKIP=mysql-client`：构建 0 警告，test / check / sanitize 全过，`make bench`
  正常退出。

没有做的：驱动的命令行仍只查默认服务器、仍以 0 退出（`CLI 契约`与错误码一起改，
已进待办）；`timeout_ms <= 0` 这条"不设上限"的分支没有用例——没有"会回包的对端"
时它与"超时特别长"在外部观察上无法区分，等 12-01 的假 DNS 服务器一起做。

---

## 2026-11-29

### dns-client（第二阶段第 3 天：TTL 读 4 字节、打印搬回驱动、结果所有权归调用方；第 1、2、6、13 条关闭）

11-28 收尾时留了一句："TTL 那条不能单独修，因为它没有落脚点"——解析函数把 TTL
`printf` 出来就算完，`struct dns_item` 里没有字段，断言无从下手。这一天把四件事
当成一件做完，因为它们互为前提：

- `struct dns_item` 加 `uint32_t ttl`，解析用新增的 `read_u32` 读 4 字节再
  `ntohl`。依据是 RFC 1035 §4.1.3：TTL 是 32 位无符号整数。原来的
  `ttl = htons(raw)` 读的是高 2 字节、且用了方向相反的转换函数（第 1 条）。
  `read_u32` 与 `read_u16` 同一套写法：先 `memcpy` 到对齐的局部变量再转换，
  因为 `msg` 是 `char` 数组、对齐要求为 1，`*(uint32_t *)(msg + off)` 在未对齐时
  按 C11 6.3.2.3p7 是未定义行为。
- `type = htons(raw)` 改为 `ntohs(raw)`（第 2 条）。如实写一句：`htons` 与
  `ntohs` 在 16 位字段上是同一个运算，所以这一处**没有任何断言能区分改前改后**；
  它修的是语义。留着"两个错互相抵消"的写法会误导下一个改这段的人——TTL 那行
  就是照抄出来的。
- 解析里的两条 `printf` 与连接管理里的 `printf("connect : %d")` 移出库，格式化
  输出搬到 `src/main.c`；`src/dnsclient.c` 不再包含 `<stdio.h>`。库不知道
  `stdout` 是否被重定向或关闭（C11 7.21.3），`printf` 的返回值也从来没人看
  （POSIX `printf(3)` 失败返回负值并置 `errno`）（第 13 条）。`connect` 失败
  原先是打印出来后继续跑，现在直接返回 -1——`connect` 打印的唯一用途就是显示
  那个返回值。
- 新增 `dns_items_free(items, count)`；`dns_client_commit` 改签名为
  `(domain, **items, *count)`，把解析结果交出去，并在返回前 `free(question->name)`
  与 `close(sockfd)`（原代码连 socket 都没关）。释放规则因此只有一处实现，
  调用方不必自己写循环，也就不会把"条数"和"数组容量"弄混——数组按 ANCOUNT
  分配，只有前"条数"个元素被填过（第 6 条）。

顺带记一条发现但**没有**修的：TTL 最高位为 1 时按 RFC 2181 §8 应当当作 0，
现在的实现会把它原样当秒数用（`0xFFFFFFFF` → 约 136 年）。它要一份新的固定字节
与一条独立断言，单独排一次，已作为第 15 条写进 README。

新增 `testdata/large-ttl.bin`（48 字节，TTL = 604800）。这不是凑数：只读高 2 字节
得 9、只读低 2 字节得 14976、按 4 字节读才是 604800，三个值互不相同，所以它
能区分"读对了"与两种半读法。用改动前的实现跑同一批字节，四份应答打印的 TTL
分别是 0 / 0 / 0 / **9**，改动后结构体里是 300 / 60 / 10 / 604800。

验证（WSL2 Ubuntu 22.04.5，gcc 11.4.0；内网 Ubuntu 当天仍是 banner 阶段超时）：

- 默认构建 0 警告；加严（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）0 警告。
- `make test` 22 + **38** 项（原 30 项 + 4 条 TTL 断言 + `large-ttl.bin` 的
  字节数/条数/域名/地址/TTL），0 失败；两种构建各跑一次。`make check` 3 项。
- `make sanitize`：22 + 38 + 3 全过，无 ASan/UBSan/LSan 报告。
- 真实查询 TTL 第一次正确：`www.baidu.com` → `198.18.1.182`、TTL 1 秒，与
  `dig @114.114.114.114 +noall +answer` 逐字段一致；`example.com` 同样一致。
- 泄漏检查：`ASAN_OPTIONS=detect_leaks=1 ./bin/sanitize/dns-client www.baidu.com`
  退出时无任何 LSan 报告（改动前会报 `domain` / `ip`）。
- `nm -u bin/libdnsclient.a` 的未定义符号里没有 `printf`——"库不碰 stdout"
  从"我记得改过"变成可机械核对的结论。
- 整仓 `SKIP=mysql-client`：构建 0 警告，test / check / sanitize 全过，
  `make bench` 正常退出。

---

## 2026-11-28

### dns-client（第二阶段第 2 天：解析侧加边界，第 4、5 条关闭）

拆库之后第一次能问"解析一个坏报文会怎样"：以前喂进去的字节由 `recvfrom` 决定，
现在任何调用方都能拿任意字节调它。这一天的改动只在这一条线上——**游标推进必须与
真实字节数一致**——不掺 TTL、不掺 `printf`（那两件事有先后依赖，见 README 待办）。

- `dns_parse_response` 加 `size_t len` 形参（`char *` 改为 `const char *`）。理由是
  函数拿不到缓冲区长度，边界就无从核对；这一步同时是 README 第 8 节第 4 条的入口。
  驱动改成把 `recvfrom` 的返回值直接传进来，并且**只在 `n > 0` 时调用**——
  `-1` 转成 `size_t` 是 `SIZE_MAX`，边界检查会把它当成"报文很长"而放过去。
- 游标从裸指针 `ptr` 改成 `size_t off`，全程对照 `len`；字段读取统一走
  `read_u16`（`memcpy` 两字节 + 越界返回 -1）。`memcpy` 不是洁癖：原写法
  `*(unsigned short *)ptr` 在 `ptr` 未按 2 字节对齐时行为未定义（C11 6.3.2.3p7），
  而缓冲区是 `char` 数组、对齐要求为 1，除偏移 0 外都不保证对齐。
- `dns_parse_name`（递归）换成 `dns_name_read`（循环），并给压缩指针加了一条
  协议本来就有的约束：**目标偏移必须严格小于当前位置**。RFC 1035 §4.1.4 说指针
  指向"报文里先前出现过的"域名，所以回退是协议要求，不只是防环手段；得到的结果是
  每跳一次 `pos` 严格减小，跳转必然终止（第 5 条关闭）。函数返回值改成"这个名字在
  记录里占多少字节"——压缩指针算 2，完整写出的名字按 `1 + len` 累加——
  调用方一句 `off += adv` 就同时解决了"边界"与"游标"两件事。
- 顺带被带出来的两处，不改就没法改边界：① NAME 之后原来固定 `ptr += 2`，只在
  NAME 是指针时碰巧正确，现在按实际消耗推进；② 新增的失败路径必须自己释放已经
  `calloc` 出来的 `domain` / `ip`，否则就是这次改动**新造**的一条泄漏（与第 6 条
  那条正常路径的泄漏不是同一件事）。
- `ANCOUNT` 为 0（NXDOMAIN 等）显式返回 0 且 `*domains = NULL`，不再让
  `calloc(0)` 的返回值决定行为（glibc 给非空指针，别处可能给 NULL）。
- 新增 `testdata/` 七份固定字节（48 / 74 / 62 / 33 / 40 / 46 / 28 字节），按
  RFC 1035 §4.1 手工编码：一条 A 记录（压缩指针 NAME）、CNAME + A（第二条的 NAME
  指向第一条 RDATA 里的域名）、NAME 完整写出、NXDOMAIN、截在 TTL 中间、
  截在 RDATA 里、指针指向自己。新增 `tests/test_response.c`（**30 项**），
  钉住文件字节数、条数、域名、地址，失败用例还断言 `*domains` 被置 NULL
  （调用前指向栈上的假结构，所以"有没有真的清掉"才是被验证的事）。
- **这批用例的验收证据**：把 `git show HEAD:src/dns-client/src/dnsclient.c` 导出的
  旧实现用 ASan 编一份，喂同一批字节——`uncompressed-name.bin` 返回 0（漏记录）、
  `truncated-question.bin` 返回 0（把截断当"无记录"）、`truncated-rdata.bin` 返回 1
  且地址读成 `93.184.0.0`、`bad-pointer.bin` 直接 stack-overflow 崩溃。
  其中 `truncated-rdata` 那一份 **ASan 没有报警**：越界读的地址仍落在同一个 512 字节
  数组内部，不算越界。长度核对与 ASan 是两道独立防线，互相替代不了。

验证（WSL2 上的 Ubuntu 22.04.5，gcc 11.4.0）：

- 默认构建 0 警告；加严构建（十二个 `-W`）0 警告
- `make test` **22 + 30 项** 0 失败（默认与加严各跑一次）；`make check` **3 项**
  0 失败；`make sanitize` 0 警告、22 + 30 + 3 项全过、无 ASan/UBSan/LSan 报告
- 整仓 `SKIP=mysql-client`：构建 0 警告，`make test` / `make check` /
  `make sanitize` 全过，`make bench` 正常退出
- `git archive HEAD` 导出已提交树复验：同上

---

## 2026-11-27

### dns-client（第二阶段第 1 天：拆 `dnsclient.h` + `libdnsclient.a` + 薄驱动）

四天入库期结束后进入第二阶段，`dns-client` 的窗口是 11-27 ~ 12-04。第一件事必然是
拆库——报文构造与解析此前都关在 `main` 所在的同一个文件里、且全是 `static`，
"发出去的字节对不对"没有任何可断言的入口。**拆分只改链接属性与文件位置，
函数体一行没动、原有 12 条已知缺陷一条没修，签名也照搬**（含 `dns_parse_response(char *,
struct dns_item **)` 不接收长度这个入口——它正是第 4 条缺陷的根源，改它要和边界检查
一起做）。

- 三个文件的分界按功能切：`include/dnsclient.h`（3 个结构体 + 5 个函数 + `DNS_HEADER_SIZE`
  / `DNS_FLAGS_RD`）、`src/dnsclient.c`（实现；`is_pointer` 与 `dns_parse_name` 仍留
  文件内 `static`，前者只判压缩指针高 2 位、后者是解析的递归辅助，都没有独立意义）、
  `src/main.c`（15 行薄驱动）。原 `src/dns.c` 删除。
- 结构体保持可见、没做不透明句柄：报文按字段直接写内存，调用方必须先有一块可写的
  `struct dns_header`；封句柄要同时引入构造/析构，属于接口设计，单独排一次。
- `Makefile` 补齐 `lib` / `cli` / `check` / `bench`，并把 `test` 与 `check` 分开：
  `test` 跑库的单元用例，`check` 跑命令行行为。驱动只链接 `bin/libdnsclient.a`、
  不重复编译模块源码，于是"库能被独立链接"每构建一次就被验证一次。
  `bench` 只打印"暂无可量的吞吐"并正常退出，理由写在同一文件里（单次查询的耗时由
  RTT 主导，批量并发在飞的结构还没有）；留着它，根 `make bench` 就不用写模块例外。
- 新增 `tests/test_message.c`（**22 项**），由 `make test` 跑。期望值不是从程序输出
  抄回来的——那样只能证明"改动前后一样"，不能证明"对"——而是按 RFC 1035 §4.1.2
  手写的常量数组。断言分三组：报文头（RD 位比较前 `ntohs` 回主机序，否则就变成
  "在小端上断言 0x0001"；QDCOUNT = 1，其余计数 0；`NULL` 入参 -1）、QNAME
  （`www.0voice.com` → `03 www 06 0voice 03 com 00` 共 16 字节、单 label 的
  `localhost` → `09 localhost 00` 共 11 字节）、整条报文（返回值 32 = 12 + 16 + 4、
  前 12 字节与 `struct dns_header` 逐字节相同、尾部 `00 01 00 01`、返回值之后到缓冲区
  末尾全为 0——缓冲区先填 `0xA5`，"没写"与"写 0"因此能区分）。
- 写这批期望值时对出一处**文档错误**：11-23 入库的 README 把 `0voice` 的长度字节写成
  `07`，实际是 `06`（六个字符）。按 07 编码整条 QNAME 会是 17 字节，与
  `strlen + 2 = 16` 自相矛盾。已改正。
- 已知局限补两条，都是拆库之后才浮出来的：**第 13 条** `dns_parse_response` 与
  `dns_client_commit` 里的三条 `printf` 变成了"库替调用方决定往哪写"
  （C11 7.21.3 里 `stdout` 是程序启动时预定义的流，库不知道它是否被重定向或已关闭，
  `printf` 的返回值也从未检查）；**第 14 条** 错误码不成体系——0/-1/-2、
  "正数即字节数"、直接透传 `recvfrom` 三种风格并存，RCODE 字段（RFC 1035 §4.1.1）
  从来没被读过。两条都只记录、不修，签名变更要和对应缺陷一起做。

验证（WSL2 上的 Ubuntu 22.04.5，gcc 11.4.0；换验证机的原因见下）：

- 默认构建 0 警告；加严构建（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）0 警告
- `make test` **22 项** 0 失败（默认与加严各跑一次）；`make check` **3 项** 0 失败；
  `make sanitize` 0 警告、22 + 3 项全过、无 ASan/UBSan/LSan 报告
- 整仓 `SKIP=mysql-client`：构建 0 警告，`make test` / `make check` / `make sanitize`
  全过；`make list` 里 `dns-client` 仍在
- 真实查询：`www.baidu.com` → `198.18.1.188`，与
  `dig @114.114.114.114 +noall +answer` 的同一条记录一致（出口被代理接管，
  两边拿到的都是同一条 fake-IP 记录，比对的是"同一台服务器、同一条记录"的一致性）；
  TTL 仍是 0 而 `dig` 给 1，第 1 条缺陷原封不动
- **验证机换了**：内网 Ubuntu 是 `192.168.31.192`，今天本机在 `192.168.1.109` 网段，
  那台不可达（`ssh` 在 banner exchange 阶段超时，`192.168.1.0/24` 上没有开 22 端口的
  主机）；本机 WSL 原本没有发行版，导入 `ubuntu-base-22.04.5` 的 rootfs 后得到
  gcc 11.4.0，与各 README 记录的编译器版本一致，"零警告"的结论前提没变

## 2026-11-26

### epoll-server（入库：多端口 epoll 服务端 + 压测客户端，一个模块两个二进制）

两个月计划的第 4 天、四天入库期的最后一天：`D:\9. 百万并发的服务器\` 下的
`tcp_server.c` 与 `mul_port_client_epoll.c` 进仓库，成为 `src/epoll-server`。
**逻辑与原始示例一致，缺陷一个没修**。

- 一个模块两个可执行文件，因为源素材就是配套的两个程序：`bin/epoll-server`
  在 `port..port+99` 上建 100 个监听 fd，`bin/mul-port-client` 在其中轮转
  `connect`。Makefile 的 `all` 产出两个 bin，`test` / `sanitize` 一起跑。
- 目录仍是 `Makefile` + `src/*.c` + `tests/smoke.sh` + `README.md`，没有
  `include/`、`lib`、`cli`、`check`、`bench`、`tsan`。第二阶段（12-20 起）
  第一件事是拆成 `include/epollserver.h` + `libepollserver.a` + 两个薄驱动。
- 两个目标给不同的 feature macro，是分别实测的：服务端三种组合（不给宏 /
  `_POSIX_C_SOURCE=200809L` / `_DEFAULT_SOURCE`）都是零警告；客户端只给
  `-D_DEFAULT_SOURCE` 才零警告，另外两种组合各有 1 条 `usleep` 隐式声明
  （`usleep` 藏在 `__USE_MISC` 之后，`-std=c11` 的 `__STRICT_ANSI__` 把它关掉）。
  新增的头文件三个：服务端 `<unistd.h>`、`<sys/socket.h>`，客户端 `<unistd.h>`、
  `<sys/time.h>`；都是编译错误而不是警告。
- 编译层改动里一个不是纯机械的：服务端沿用 `tcp-server` 的做法，用宏
  `EPOLL_SERVER_PTHREAD`（默认 0）同时管住 `client_routine` 的定义与 `main`
  里的 pthread 分支（原文定义在 `#if 0` 块外、调用在块内 → 无调用点，`static`
  与非 `static` 各触发一个警告）；另加 `islistenfd` 加 `static`、内层事件循环
  的计数 `i` 改名 `k`（与端口循环的 `i` 构成遮蔽，`-Wshadow`）。其余是 11 处
  显式转换（服务端 7、客户端 4）。
- 新增 `tests/smoke.sh`（**11 项**）：服务端缺参数退出码非 0（实测 255）、
  输出恰为 `Param Error`、重复一致、给端口后进入监听循环（`timeout 1` 的 124）、
  启动输出 100 行、首尾端口为 `BASE` 与 `BASE+99`、端口被占时退出码 2 与
  `Address already in use`；客户端缺参数退出码为 0（**钉住缺陷**）、用法行、
  重复一致。全部离线：只在回环/本机内核表上 bind 与 listen，不 accept、不发包。
- 两个与网络无关的操作性坑，写进 `tests/smoke.sh` 也值得记：**基端口不能从 0
  开始**——`./bin/epoll-server 0` 第一次 `bind` 拿到内核分配的临时端口，`i=1`
  就撞 1 号端口，非 root 时立刻 `bind: Permission denied` 退出 2；**数启动输出
  必须借 pty**——stdout 重定向到文件时全缓冲，`SIGTERM` 杀掉会整块丢掉，
  `script -q -e -c` 让 stdout 变行缓冲才数得到 100 行，且 pty 会把行尾换成 CRLF。
- **核心缺陷是实测的**：客户端 `EPOLLOUT` / `EPOLLIN` 两个分支都用 `sockfd`
  而不是 `events[i].data.fd`。一次 `epoll_wait` 拿到 999 个 `EPOLLOUT` 事件后，
  999 条 `data from N` 全部从同一个连接发出——服务端只有一个 fd 收到它们，
  且因为服务端同样是"`EPOLLET` + 每事件只 `recv` 一次"，一次 `recv` 只读到
  1024 字节（其中含 77 条），其余约 12 KB 滞留。
- 同一类问题的另一面：`if (EPOLLOUT) ... else if (EPOLLIN)` 而客户端 socket
  一直可写，水平触发下 `EPOLLOUT` 每次都报，`EPOLLIN` 分支几乎不执行。
  实测：回声服务器为 2923 个连接各回一行 `pong`，客户端 `RecvBuffer` 打印 **0** 行。
- `send` 无 `MSG_NOSIGNAL`、不忽略 `SIGPIPE`：对端复位后写入被 SIGPIPE 终止。
  实测 RST 服务器下第 189 个连接处退出状态 **141**（128+13）。`send` 的返回值
  也从不检查。
- 容量类两条：客户端 `usleep(1 ms)` + 阻塞 `connect` 把连接速率钉在 ~900/s
  （实测 1000 个连接 1.1 s），340000 个连接至少 340 s；每个连接占一个 fd，
  默认 `RLIMIT_NOFILE=1024` 下第 999 个连接后 `socket: Too many open files`，
  `ulimit -n 4096` 下约 4000 个后同样失败——而且错误路径 `return 0`，进程以
  成功状态退出。
- 服务端：`epoll_wait` 超时 5 ms 无定时任务，实测 2 秒 **386 次**、5 秒 937 次
  （≈190/秒），20 秒空载消耗 8 个 tick（80 ms，约 0.4% CPU）。`listen` backlog
  是 5 且 100 个端口都是 5。端口参数不校验：`./bin/epoll-server 70000` 打印
  `listen on port : 70000`、实际监听 4464..4563（`ss` 计到 100 个）。
- 一条需要写准确、不能照抄的结论：**`SO_REUSEADDR` 设在了 accept 之后的连接 fd
  上，对 bind 无效**（`socket(7)`）。当前它还没造成重启失败——`TIME_WAIT` 由主动
  关闭方进入（RFC 9293 §3.5），服务端只在 `recv` 返回 0/-1 后 `close`，永远是
  被动关闭方。实测 `TIME-WAIT` 落在客户端端口（`127.0.0.1:52182 → 25037`），
  杀掉服务端后立刻重启成功。第二阶段加上空闲回收（服务端主动关闭）后才是真问题。

验证（内网 Ubuntu，Linux 6.8.0-149，gcc 11.4.0）：

- 默认构建 0 警告（两个文件）；加严构建（十二个 `-W`，含 `-Wpedantic`、
  `-Wcast-qual`）0 警告；三种 feature macro 组合按文件分别实测，结论不同
- `make test` **11 项** 0 失败；`make sanitize` 0 警告、11 项全过、无报告
- `ss -ltn` 在 `BASE..BASE+99` 范围计到 100 个 LISTEN
- 整仓 `SKIP=mysql-client`：构建 0 警告、`make test` / `make check` 全过，
  `make list` 出现 `epoll-server`
- `git archive HEAD` 导出已提交树复验

根 `README` 模块表新增一行（标注 "not a library yet"），"前三个"改成四个都到齐；
Layout 一节补上本目录。根 `Makefile` 自动发现，未改。

---

## 2026-11-25

### tcp-server（入库：把课程示例搬进仓库，零警告、能跑、EPOLLET 丢数据已实测）

两个月计划的第 3 天、四天入库期的第 3 天：`D:\8. TCP服务器\tcp_server.c` 进仓库，
成为 `src/tcp-server`。**逻辑与原始示例一致，缺陷一个没修**。

- 目录用 `Makefile` + `src/tcp_server.c` + `tests/smoke.sh` + `README.md`，仍然没有
  `include/`、`lib`、`cli`、`check`、`bench`、`tsan`：源码是单文件程序，accept、
  `epoll_ctl`、recv、close 全写在 `main` 的同一个 `for` 循环里。这个"缺"写进了
  README，第二阶段（12-13 起）第一件事就是拆成 `include/tcpserver.h` +
  `libtcpserver.a` + 薄驱动。
- 编译层改动三组，逐条写在 `src/tcp_server.c` 文件头：补 `<unistd.h>` 与
  `<sys/socket.h>`（`close` 原本完全无声明，`-std=c11` 下隐式声明是错误，C11
  6.5.2.2p6；socket 一族的声明原先是靠 `<arpa/inet.h>` → `<netinet/in.h>` →
  `<sys/socket.h>` 这条间接包含链碰巧拿到的）；用一个宏 `TCP_SERVER_PTHREAD`
  （默认 0）同时管住 `client_routine` 的定义与 `main` 里的 pthread 分支——原文把
  定义留在 `#if 0` 块外、调用关在块内，函数没有调用点，不加 `static` 触发
  `-Wmissing-prototypes`、加了 `static` 触发 `-Wunused-function`，两条路都过不去；
  五处显式转换（`htons((uint16_t)port)`、两处 `(socklen_t)sizeof(...)`、两处
  `(int)recv(..., (size_t)BUFFER_LENGTH, 0)`）。
- 新增 `tests/smoke.sh`（**5 项**）：二进制能起、缺参数退出码非 0（实测 255）、
  缺参数输出恰为 `Param Error`、重复调用退出码一致、给端口后进入监听循环
  （端口 0 让内核分配，`timeout 1` 的 124 表示到点被杀即进程一直活着）。全部与
  网络无关：不连任何对端、不发任何报文。
- **核心缺陷是实测出来的，不是推的**：`EPOLLET` 配"每次事件只 `recv` 一次"。
  `epoll(7)` 的 "Level-triggered and edge-triggered" 一节要求 ET 下循环读到
  `EAGAIN`；这里只读一次，超出的字节要等**下一次状态变化**才有机会被读。
  回环上一次写入 16384 字节、之后对端静默 3 秒，服务端只输出 2 行 × 1024 字节，
  剩余 14336 字节永久留在内核缓冲区；换成 65536 字节，同样是 2 行、剩 63488。
  之所以是 2 行而不是 1 行，是因为内核把数据按 MSS 分成了两段，每段到达各构成
  一次"空→非空"的变化——这恰好说明 ET 按状态变化计数，不按数据量计数。
- 同一条读路径上还有两处：clientfd 从未设 `O_NONBLOCK`（文件包了 `<fcntl.h>`
  但一次没用），以及 `recv` 返回 -1 时一律当断开（不区分 `EAGAIN`/`EINTR` 与
  真错误）。三条必须一起修，单修一条会被另一条抵消。
- 另外两条与"百万并发"这个标题直接矛盾的量：`listen` 的 backlog 是 5（`listen(2)`
  说明它受 `net.core.somaxconn` 约束，5 意味着握手完成后第 7 个连接就可能被丢）；
  `epoll_wait` 超时 5 毫秒且没有任何定时任务，实测 2 秒内被调用 **391 次**
  （约 195 次/秒），空载时 CPU 不是 0 而是一个可算的常数。
- 一条需要写准确、不能照抄的结论：**缺 `SO_REUSEADDR` 在当前代码路径下还没有
  造成重启失败**。`TIME_WAIT` 由主动关闭方进入（RFC 9293 §3.5），而本模块只在
  `recv` 返回 0 或 -1 之后 `close`，那时对端已发过 FIN，服务端永远是**被动关闭方**。
  实测：客户端 `shutdown(SHUT_WR)` 之后 `ss -tan` 的 `TIME-WAIT` 落在客户端临时
  端口那一侧（`127.0.0.1:42490 → 127.0.0.1:19281`），杀掉服务端后立刻重启是成功的。
  第二阶段一旦加上"服务端主动关闭空闲连接"，这条才会变成真问题。
- `printf("%s", buffer)` 无 NUL 保证这一条，本次入库**没有得到运行时报告，也没有
  可观察的错误输出**：以正好 1024 字节输入跑 ASan 构建，无报告，输出每行恰好
  1044 字符（`Recv: ` 6 + 1024 + `, 1024 byte(s)` 14），说明这次栈布局里
  `buffer[1024]` 恰好是 0。ASan 拦不住它——glibc 的 `vfprintf` 用内部字符扫描而不是
  libc 的 `strlen`，不经过 ASan 的拦截点。所以这条只给标准依据（C11 7.21.6.1p8
  要求 `%s` 的参数指向以空字符结尾的数组）与代码路径，不声称已复现。

验证（内网 Ubuntu，Linux 6.8.0-149，gcc 11.4.0）：

- 默认构建 0 警告；加严构建（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）0 警告；
  三种 feature macro 组合（不给宏 / `_POSIX_C_SOURCE=200809L` / `_DEFAULT_SOURCE`）
  都是零警告，所以 Makefile 不给宏——与 dns-client 相反，与 http-client 一致
- `make test` **5 项** 0 失败；`make sanitize` 0 警告、5 项全过、无 ASan/UBSan 报告
- 整仓 `SKIP=mysql-client`：构建 0 警告、`make test` / `make check` 全过，
  `make list` 出现 `tcp-server`
- `git archive HEAD` 导出已提交树复验

根 `README` 模块表新增一行（标注 "not a library yet"），`dns-client` / `http-client`
那段"前两个"改成"前三个"；Layout 一节补上本目录。根 `Makefile` 自动发现，未改。

---

## 2026-11-24

### http-client（入库：把课程示例搬进仓库，零警告、能运行、两条崩溃已复现）

两个月计划的第 2 天、四天入库期的第 2 天：`D:\7. http客户端请求\code\httprequest.c`
进仓库，成为 `src/http-client`。**逻辑与原始示例一致，输出字节完全相同，缺陷一个没修**。

- 目录用 `Makefile` + `src/httprequest.c` + `tests/smoke.sh` + `README.md`，仍然没有
  `include/`、`lib`、`cli`、`check`、`bench`、`tsan`：源码是单文件程序，三个函数全是
  `static`。这个"缺"写进了 README 第 2 节，第二阶段（12-05 起）第一件事就是拆成
  `include/httpclient.h` + `libhttpclient.a` + 薄驱动。
- 只做了让它在零警告前提下构建所必需的**四处编译层改动**（逐条写在 `src/httprequest.c`
  文件头）：补 `<sys/select.h>`（原文只包 `<sys/socket.h>`，`-std=c11` 下 `fd_set`
  是未知类型、`struct timeval` 的 storage size 未知——这是编译错误不是警告）与
  `<stdint.h>`（只为 `(uint16_t)` 转换）；三个函数改 `static`（否则
  `-Wmissing-prototypes`）；显式转换五处（`htons((uint16_t)80)`、
  `(socklen_t)sizeof`、`(size_t)BUFFER_SIZE`、`(int)recv(...)`、`strncat` 的
  `(size_t)len`）；请求格式串从"行尾反斜杠续行"改成"相邻字符串字面量"（逐字节相同，
  继续用反斜杠时行尾多一个空格会被悄悄拼进请求）。
- **一处与 dns-client 相反的结论，是编译一遍确认的**：本模块**不需要**
  `-D_DEFAULT_SOURCE`。`gethostbyname` / `inet_addr` / `inet_ntoa` 在 glibc 2.35 的
  头文件里是无条件声明的，`select` / `fd_set` / `struct timeval` 由 `<sys/select.h>`
  提供；实测"不给宏 / 只给 `_POSIX_C_SOURCE=200809L` / 给 `_DEFAULT_SOURCE`"三种组合
  在 gcc 11.4.0 上都是零警告。dns-client 那条经验来自 `random`/`srandom`/`bzero`
  确实藏在 `__USE_MISC` 之后，不能整体照搬。
- 新增 `tests/smoke.sh`（**5 项**）：二进制能起、无参数时退出码非 0（实测 255）、
  无参数时无输出、**只给一个参数时同样拒绝且不碰网络**（本程序的判据是 `argc < 3`，
  少一个参数的边界是它自己的，写成 `argc < 2` 就会拿 `argv[2]` 去 `sprintf`）、
  重复调用退出码一致。**不验证请求字节与应答处理**，理由见文件头。
- README 已知局限写了 **15 条**，分"会崩/写坏内存""语义错了但不崩""资源与覆盖面"三组。
  其中两条**已复现**（用 `/tmp` 临时副本 + 假服务器，仓库源码没改）：
  ① 域名解析失败 → `host_to_ip` 给 NULL → `inet_addr(NULL)`，ASan 报 SEGV，
  栈帧落在 `http_create_socket` 第 84 行；② 对端用 `SO_LINGER(1,0)` 发 RST →
  `recv` 返回 -1 → `realloc(result, strlen + (size_t)(-1) + 1)` 等于 `realloc(result, 0)`
  → glibc 释放并返回 NULL → `strncat(NULL, buffer, SIZE_MAX)`，UBSan 先报
  "null pointer passed as argument 1" 再 SEGV。链条两端都是"一行代码看着没事"。
- 另记三处"读代码得出、未构造触发条件"的：`sprintf` 拼请求无上界（C11 6.5.2.1 是
  未定义行为）；`select` 的 `timeval` 被 Linux 改写成剩余时间后未重设（`select(2)`
  BUGS 一节）；`fd_set` 在循环里不重建（POSIX 说返回后内容未指定）。
- 验证（内网 Ubuntu，Linux 6.8.0-149 / gcc 11.4.0）：默认构建与加严构建
  （合计十一个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）各 **0 警告**；`make test` **5 项 0 失败**；`make sanitize` 0 警告、5 项全过、
  无 ASan/UBSan 报告；回环上真实请求（`python3 -m http.server`，端口 8080 的临时副本）
  服务端日志为 `"GET /doc.txt HTTP/1.1" 200 -`，客户端拿到的 `Content-Length: 31`
  与正文 31 字节一致；整仓 `SKIP=mysql-client`：构建 0 警告、`make test` / `make check`
  全过、`make sanitize` 无报告，`make list` 里出现 `http-client`。
- 根 `README` 模块表新增一行，标注"入库态、还不是库"；把上一轮漏掉的 `dns-client`
  补进 "Layout" 一节，并把"第一个从编号素材目录入库"那段改成"前两个"。
- 下一步（第二阶段 12-05 ~ 12-12）：拆接口 → 把"拼请求"与"收应答"各暴露成一个函数 →
  补固定输入用例 → 修 `len < 0` 与 NULL 两条崩溃 → 加 `close` → 修
  `timeval`/`fd_set`/`F_SETFL` 三处 → 收应答改 `(buf, len, cap)` 消除 O(n²)。
- CI：run #62 对 `24dbf9f` 是 **success**。加严警告构建 0 条（`-Wcast-qual` 也是 0），
  TSan 0 条，ASan/UBSan 0 条；`make test` 输出里多了 `http-client` 一行（5 项 0 失败），
  报告分支 `ci-reports` 的正文落在 `24dbf9f5…txt`。

## 2026-11-23

### dns-client（入库：把课程示例搬进仓库，先让它零警告、可运行、缺陷有据可查）

这是两个月计划的第一天，也是"四天入库期"的第 1 天：`D:\6. DNS协议与请求\code\dns.c`
进仓库，成为 `src/dns-client`。**逻辑与原始示例一致，缺陷一个没修**——四天只做入库，
工程化与修缺陷从第二阶段的 11-27 开始逐日推进。

- 目录用 `Makefile` + `src/dns.c` + `tests/smoke.sh` + `README.md`，**没有** `include/`、
  `lib`、`cli`、`check`、`bench`、`tsan`：源码是单文件程序，五个函数目前全是 `static`，
  没有对外接口可拆。这个"缺"是记账不是遗漏，README 第 2、10 节写明第二阶段第一件事
  就是拆成 `include/dnsclient.h` + `libdnsclient.a` + 薄驱动。
- 只做了让它在零警告前提下构建所必需的**五处编译层改动**，语义一行没变（逐条写在
  `src/dns.c` 文件头）：补 `<time.h>` / `<arpa/inet.h>` / `<strings.h>` 与
  `-D_DEFAULT_SOURCE`（`random`/`srandom`/`bzero` 是 BSD 遗留接口，glibc 藏在
  `__USE_MISC` 之后；原文靠隐式声明编过，按 C11 6.5.2.2p6 那不是合法写法）；
  五个函数改 `static`（否则 `-Wmissing-prototypes`）；`dns_create_question` 补
  `return 0`（声明返回 `int` 却从末尾掉出去，C11 6.9.1p12 返回值未指定）；
  显式转换（`size_t`→`int`、`char *` ↔ `unsigned char *`）；
  `strncpy(qname, token, len+1)` 改 `memcpy` 并删掉从未使用的 `alen`
  （拷贝长度正好是 `len` 个字符加 NUL，两者逐字节相同）。
- 新增 `tests/smoke.sh`（3 项）：只钉与网络无关的事实——二进制能起、缺参数时退出码
  非 0（实测 255）、缺参数时无输出。**它不验证报文对不对**，因为报文构造与应答解析
  现在都关在 `dns_client_commit` 里面，没有能被单独调用的入口；要测就得连真实服务器，
  那样断言依赖"服务器今天回什么"。
- README 的已知局限写了 **12 条**，每条都给标准依据，其中三条是本轮实测出来的：
  ① TTL 按 2 字节读（RFC 1035 §4.1.3 规定是 32 位），同一台服务器上 `dig` 报 606 秒、
  本程序报 0 分 0 秒；② `type` 用 `htons` 而非 `ntohs`——16 位字段上两者数值恒等，
  所以只是语义错误，但它正是 TTL 那处被照抄的来源；③ 解析全程不与收到的字节数核对，
  `ptr` 可被应答里的长度字段推出 1024 字节缓冲区（唯一一条"能打出来就是漏洞"的）。
- 验证（内网 Ubuntu，Linux 6.8.0-149 / gcc 11.4.0）：默认构建与加严构建
  （十二个 `-W`）各 **0 警告**；`make test` **3 项 0 失败**；`make sanitize`
  0 警告、3 项全过、无 ASan/UBSan 报告；真实查询 `www.baidu.com` 得到
  `www.a.shifen.com` / `183.2.172.177`，与 `dig @114.114.114.114` 的应答集一致
  （IP 一致，TTL 不一致——见缺陷 1）。
- 根 `Makefile` 自动发现本模块，不需要改根构建；根 `README` 模块表新增一行并标注
  "入库态、还不是库"，正文补一段说明为什么它不计入"五个模块都是库"那句话。
- 下一步（第二阶段 11-27 起）：拆接口 → 补"固定应答字节 → 断言解析结果"的用例 →
  修 TTL 与 `type` → 解析加边界检查 → 加超时。
- CI：run #60 对 `9f06838` 是 **success**，全程 63 秒（这一次的"基准"步骤只用了 39 秒，
  与 11-17 那次 12 分钟对比，说明共享运行器的耗时波动与代码无关）。
  加严警告构建这一步覆盖了本模块，`make test` 里也多出 `dns-client 3 项`一行。

## 2026-11-17

### thread-pool（`make stress` 终于接进 CI：卡死有了退出码、诊断与自检）

- 背景：`make stress` 从 1.4.0 起就有，却一直没进 CI。障碍不是"要不要跑"，而是
  "卡死了怎么看"——这段竞态（`destroy` 与屏障等待并发）有两种表现：1.3.0 的构造下
  是 ASan 报 heap-use-after-free（进程中止，报告里有栈），1.4.0 的闸门构造下是
  **卡死**（等待方挂在已被销毁的条件变量上，不返回、不报错、不打印任何东西）。
  后者只能靠外部 `timeout` 变成失败，且拿不到任何上下文。
- `tests/stress_waiter_destroy.c` 新增看门狗线程：最近一次阶段推进超过
  `STRESS_WATCHDOG_S`（默认 30 s）就把轮次与阶段写到 `stderr`，然后 `_Exit(3)`。
  三个取舍：看门狗**只读自己的原子变量与静态常量表**，不碰 `threadpool`
  （池此刻可能正被销毁，为报告卡死而去读池状态会先制造一次 use-after-free）；
  用 `_Exit` 而非 `exit`（其它线程可能正持锁或在 `malloc` 内部，`atexit` 与 stdio
  清理会在不一致状态上执行，先手工 `fflush` 两条流）；阶段号由主线程在每步之前写，
  于是"停在哪一阶段"就是卡住的位置。
- 新增 `selftest` 模式（故意永卡，期望 N 秒后以退出码 3 结束）。看门狗是卡死时的
  唯一信息来源，它坏了却不会有人知道，直到真的卡死那一天；`make stress` 因此每次
  先跑自检。**判据要先自证**，与设计要点 10.6 同源。退出码扩成四个：
  0 / 1（状态码或就位失败或看门狗起不来）/ 2（参数）/ 3（卡死）。
- `Makefile`：`stress` 目标改成"先自检、后 300 轮"，新增 `STRESS_WATCHDOG_S`、
  `STRESS_SELFTEST_S` 两个旋钮（连同 `STRESS_ROUNDS` / `STRESS_WAITERS` 共四个）；
  自检外面再套一层 `timeout`，兜住"看门狗没起来"（此时退出码 124 而不是 3）。
  顺带补 `.PHONY`：`stress` / `stress-run` 原来漏在里面。
- 根 `Makefile` 新增 `stress` 转发目标（有该目标的模块才跑），此前 `make stress`
  在仓库根不存在，只能 `make -C src/thread-pool`。
- `ci.yml` 新增"竞态压力（thread-pool）"步骤，放在命令行检查之后、ASan 之前
  （`make stress` 用自己的 `bin/stress` 输出目录，不会污染其它构建）。
  两层时间上界不是重复：程序内看门狗结束进程并给出上下文，外层
  `timeout -k 5 300` 只兜"看门狗失效"。反过来只有外层 timeout 不够——
  `timeout` 杀的是 `make`，孙进程（`sh` → 压力二进制）会留下并继续持有 `tee` 的
  管道，这一步照样挂到作业上限；这条是实测出来的，不是推的。
- CI 除了判退出码还要求输出里同时出现"看门狗自检通过"与"结果："两行：
  退出码 0 不代表跑过，0 轮同样返回 0。
- 为什么值得进 CI：这条竞态常规测试一次都抓不到（注入去掉 `waiters` 之后
  `make test` 215 项全过），一项检查不进 CI 就等于只存在于"记得手动跑"的那几次提交。
- 验证（内网 Ubuntu，Linux 6.8.0-149 / gcc 11.4.0 / Ryzen 7 5700X）：
  默认构建与加严构建（十二个 `-W`，含 `-Wpedantic`、`-Wcast-qual`）各 **0 警告**
  （新增的压力源码另用同一套旗标单独编过一次，0 警告——加严步骤只覆盖 lib 与 cli，
  测试源码不在它范围内，已记进待办）；`make test` 215 项、`make check` 64 项；
  `make sanitize` 与 `make tsan` 各 215 项全过、无 ASan/UBSan/TSan 报告；
  `make stress` 自检 2 s + 300 轮 2.1 s 共 4.1 s，9600 个等待方全部 `TPOOL_OK`；
  **300 轮连跑 20 次 0 次失败**（要进 CI，先证明它不抖）；全仓
  `SKIP=mysql-client` 单元 1341 项 0 失败、check 六段全过、四套构建 0 警告；
  `git archive HEAD` 导出已提交树复验通过；testdata 字节数未变。
- 注入两处，检验的是看门狗这条判据本身：① `destroy` 的等待条件里去掉 `waiters`
  （第三次复验）→ 第 **274** 轮卡在"放行后等等待方与 destroy 返回"，看门狗
  30 134 ms 后以退出码 3 结束并打出轮次与阶段，`make` 报 `Error 3`；
  ② `watchdog_start` 静默返回成功但不建线程 → 自检永卡，22 s 后被自检自己那层
  `timeout` 结束（退出码 124），`make` 报 `看门狗自检失败：退出码 124（期望 3）`。
  第二行才是这一轮的关键：**只看"300 轮跑完了没有"完全看不出看门狗失效**，
  注入之后正常路径依然 300 轮全绿。
- 顺带修一处文档事实错误：10.6 原写"去掉 `waiters` 后第 1 轮就会卡死"。本轮复验
  落在第 274 轮，11-05 那次落在更早的轮次，说明**撞上的轮次本身是随机的**，
  改成"某一轮"并注明实测值——"卡在第几轮"正是诊断信息的一部分，不能给一个固定数字。
- 库代码与头文件零改动，版本号仍是 1.4.0，ABI 不受影响。
- CI：run #58（`44089935658`）对 `80e48d8` 是 **success**。新加的"竞态压力"
  是第 7 步，5 s 跑完、结论 success，`ci-reports` 的报告里能看到自检的三行
  （`看门狗自检通过（3，2 s 内结束）`）与 `结果：9600 个等待方里返回非 TPOOL_OK 的有 0 个`
  ——这条检查以前在报告里根本不存在。同一份报告里另外三条判定照旧：
  ASan+UBSan 0 警告、TSan 0 警告、加严构建 0 警告（`-Wcast-qual` 0 条）。
  另记一个环境现象："基准"步骤这次从 13:10 起跑了 12 分钟以上仍未结束
  （11-01 记的整轮是 3.5 min），慢在基准而不是新加的那步，与"共享运行器之间
  耗时能差 2 倍"是同一类波动。

## 2026-11-16

### mysql-client（新增 `mc_errno` / `mc_sqlstate`，并补上并发用例）

- 新增 `unsigned int mc_errno(const mc_conn *)` 与 `const char *mc_sqlstate(const mc_conn *)`。
  错误文本、错误号、SQLSTATE 三者由同一个出口 `set_failure()` 一次写下，
  `set_mysql_error()` / `set_stmt_error()` 负责从 `MYSQL` / `MYSQL_STMT` 上取号。
  与服务器无关的失败（参数非法、内存不足、文件打不开）写 0 与 `"00000"`，
  不保留上一次的服务端错误号。
- 为什么改：本轮要写的并发用例必须判断"这次失败能不能重试"，而这在接口层
  原先只有一段文本可看。1213（死锁，服务器整笔回滚）与 1205（锁等待超时，
  只回滚当前语句）都返回 `MC_ERR_QUERY`，靠返回值分不开；靠 `strstr` 匹配
  文本又受服务端 `lc_messages` 与版本措辞影响。三者的差别见 README 3.18。
- 新增 `tests/test_concurrent.c`（52 项，`make check-live` 第五段，
  同时在 `make sanitize-live` 里跑插桩版）。五组：8 条连接各插 250 行、
  相反顺序更新同两行制造死锁、锁等待超时、4 条连接各 prepare 一次执行 100 次、
  错误号契约。`Makefile` 新增 `TESTCONC`，编译时带 `-pthread`。
- 用例本身的第一个结论是方法论的：单线程写这段代码测不出死锁。A 连接阻塞在
  被 B 持有的行上时，B 的第二条语句在同一个线程里还没发出去，等待环从未形成，
  两方都等满 50 s 拿 1205。改成两条线程 + 栅栏卡住"首次更新之后、第二次更新之前"
  才稳定出现 1213（20~30 ms）。**"没有出现死锁"与"死锁检测没生效"是两件事。**
- 1205 与 1213 的差别靠反向证据测：超时之后在同一个事务里改一行别的数据、
  再回滚，由第三方连接确认那处改动消失——只有事务还开着才可能这样。
  死锁那组用同一手法的反面：两行最终各只 +1，说明被牺牲的那笔事务确实整笔回滚了。
- 驱动层零改动（错误号只进库，不进 CLI 输出），CLI 的既有 41 项断言因此不受影响。
- 验证：默认构建与加严构建（`ci.yml` 那套十二个 `-W`，含 `-Wpedantic`、
  `-Wcast-qual`）各 **0 警告**；`make test` 99 + 23；`make check` 41；
  `make check-live` **96 + 65 + 56 + 100 + 52** 全过；`make sanitize` 无 ASan/UBSan
  报告；`make sanitize-live` 五套全过、无 ASan/UBSan/LSan 报告；testdata 未变。
- 三条注入，失败集合互不相交：`set_mysql_error` 只记文本 → 12 项失败；
  SQLSTATE 恒写 `"HY000"` → 4 项失败（1205 那条仍绿，因为它的 SQLSTATE 本来就是
  `HY000`——期望值越接近默认值，判据越没有分辨力）；`set_stmt_error` 只记文本 →
  1 项失败（"prepare 阶段的错误号是 1064"）。
- 插桩版当场抓到用例自身的一处缺陷：`mc_query_each` 的第 4 个参数是 `ctx`，
  第 5 个是 `out_rows`，用例把两者写反了，回调里解引用空指针。
  非插桩版表现为"段错误且零输出"（`stdout` 全缓冲，崩溃时缓冲区一起丢），
  ASan 版直接给出文件行号与调用栈。这也是把新用例挂进 `sanitize-live` 的理由。
- 记进 README 的两条已知局限与待办：8.10（`mc_exec(c, NULL, ...)` 这类指针为 NULL
  的早退不记原因，错误号也不更新，属 10-22 起的既有行为，本轮用一条用例钉住）、
  死锁重试的库级支持（要先回答重试次数、退避、非幂等语句，暂不做）。

## 2026-11-15

### concurrent-lock（1.2.0：新增第六种实现 `adaptive`，实测结论与教科书相反）

- 新增 `COUNTER_KIND_ADAPTIVE`（枚举值追加为 5，`COUNTER_KIND_COUNT` 5 → 6）与
  `counter_adaptive_spins()`。`counter_add` 先做 `COUNTER_ADAPTIVE_SPINS` 次
  `pthread_mutex_trylock`，全部失败才转 `pthread_mutex_lock`；语义与 `mutex`
  完全相同，差别只在等待策略，状态复用 `u.mtx`（单开一格会让 `union` 里出现两个
  布局相同的成员）。
- 为什么改：README 待办里"增加 `COUNTER_KIND_MUTEX_ADAPTIVE`（先自旋若干次再睡），
  对照 `spin` 与 `mutex`"挂了五轮，是这个模块唯一剩下的实现类待办。
- 阈值是编译期常量，默认 **1**，`-DCOUNTER_ADAPTIVE_SPINS=N` 覆盖，`< 1` 用
  `#error` 挡住（0 会让 adaptive 静默退化成 `mutex`，两者功能上不可区分）。
  默认值不是抄的：扫描显示阈值越大越慢，1 是"在 adaptive 这个形状里损失最小"的取值。
- 驱动表头打印 `adaptive-spins=N`（否则两次不同阈值的运行在表格上无从区分）；
  新增 `make bench-spins`（`SPIN_SWEEP` 默认 `1 8 32 64 256 1024`），每个阈值
  编译到独立输出目录——共用 `bin/` 时"换了阈值还在跑旧二进制"完全无从察觉。
- 实测（10 线程 × 20 万次/线程，3 轮平均，总 200 万次）。同会话基准 `mutex`
  77.83 / 79.38 ms，`spin` 187.93 / 177.89 ms：

  | 阈值 | 3 轮平均 | 吞吐 | 相对 `mutex` |
  |---|---|---|---|
  | 1（默认） | 86.28 ms | 23.18 Mops/s | 慢 11% |
  | 8 | 150.50 ms | 13.29 Mops/s | 慢 1.9 倍 |
  | 32 | 421.78 ms | 4.74 Mops/s | 慢 5.4 倍 |
  | 64 | 481.67 ms | 4.15 Mops/s | 慢 6.2 倍 |
  | 256 | 465.81 ms | 4.29 Mops/s | 慢 6.0 倍 |
  | 1024 | 490.79 ms | 4.08 Mops/s | 慢 6.3 倍 |

  阈值 64 时比纯 `spin` 还慢 2.6 倍：自旋期间反复抢缓存行，耗尽后还要付 futex
  的睡眠与唤醒，两笔一起付。线程数维度（2/4/8/16）结论相同，`adaptive(1)`
  10.27 / 22.47 / 61.75 / 153.31 ms，同期 `mutex` 8.58 / 18.27 / 57.75 / 138.09 ms。
- 单线程 200 万次 × 5 轮：`mutex` 13.33 / 13.09 ms，`adaptive` 14.84 / 15.96 ms
  ——无竞争时也慢 11 ~ 22%，即"多一次 `trylock` 调用"的固定成本约 0.8 ns/次。
  所以 adaptive 在任何线程数下都没有胜过 `mutex` 的配置，这条写进了 README 8。
- `pause` 提示被数据否掉：同一份代码、阈值 64，循环体带 `pause` 时
  523.75 / 527.47 ms，不带 472.76 / 504.12 ms（两个区间不重叠）。成因没查清
  （Zen 3 的 `pause` 延迟比 Intel 低一个数量级，按这个解释差异该更小），
  按数据删掉 `spin_hint()`，不留在"书上说要写"的位置上。
- 测试 72 → 89 项、端到端 42 → 51 项：新增语义用例、阈值读数、`-k all` 的六行
  清单、`-k adaptive` 单跑。`check_pool.sh` 的行数统计要按"$2 是数字"过滤，
  否则文末那句以 `raw` 开头的说明会被数成第七行。
- 反向验证四处：自旋耗尽后不 `lock` → 单元 3 项 + 端到端 2 项失败；
  `COUNTER_KIND_COUNT` 保持 5 → **单元 79 项全绿**（少了 10 项却没有任何断言失败），
  只有端到端的"`-k all` 必须打印 6 行"抓到；阈值读数返回 0 → 单元 1 项 + 端到端
  1 项；删掉 `pause` → **两套全绿**（只能靠耗时数据区分，所以 6.3 那张表是这一轮
  唯一的证据）。
- 验证：内网 Ubuntu（Linux 6.8.0-149 / gcc 11.4.0）。默认 / 加严（`ci.yml` 那套
  十二个 `-W`，含 `-Wpedantic` / `-Wcast-qual`）/ ASan+UBSan / TSan **四种构建 0 警告**；
  `make sanitize` 89 项、`make tsan` 88 项（跳过 raw）均无 sanitizer 报告；
  全仓 `make SKIP=mysql-client test` **1341 项 0 失败**（原 1324），
  全仓加严构建 0 条；`check` 51 / 50 / 64 / 6+28+87+72+24+12 全绿；
  `src/*/testdata/*` 字节数未变。
- 文档：README 目录结构、2.1 枚举、2.3 接口表、3.1、新增 **3.8**（实现细节与
  "为什么不用 `PTHREAD_MUTEX_ADAPTIVE_NP`"）、5.2/5.4/5.5 计数、新增 **5.6**
  （四处注入与"通过数量不是判据"）、6.2 补一句、新增 **6.3**（阈值扫描 / 线程数
  维度 / 单线程 / `pause` A-B / 适用边界）、新增 **7.4**、8 节加 `adaptive` 行与
  经验规则、新增 **9.7**（三条边界）、10 节划掉该待办；根 README 模块表
  "Five ways" → "Six ways" 与计数。

---

## 2026-11-14

### mysql-client（接口新增：语句对象；`mc_query_each_ex` 的内部实现被抽成共用函数，行为不变）

- 新增不透明类型 `mc_stmt` 与七个函数：`mc_stmt_prepare` / `mc_stmt_param_count` /
  `mc_stmt_columns` / `mc_stmt_execute` / `mc_stmt_rows` / `mc_stmt_each` /
  `mc_stmt_close`。prepare 一次、execute N 次，参数在每次 execute 时给出，
  语句可以返回结果集。
- 新增状态码 `MC_ERR_STATE`（`wrong object state`）：未 execute 就取数、
  结果集已经交付过再取，都返回它。
- 为什么要改：README 8.4 记的"参数绑定只覆盖不返回结果集的语句"是最后一个接口缺口。
  查询方向要传值仍得拼字符串，而那正是 SQL 注入的成因。补法有两种——给
  `mc_query` / `mc_query_each_ex` 各加一个参数数组，或引入语句对象。
  选后者：前者的签名会到七八个参数，且"参数在返回之后还有效吗""绑定失败算哪一步"
  这类问题没有唯一答案；语句对象把这些都收在对象状态里。
- 取数逻辑抽成 `static stream_deliver(conn, stmt, on_cols, fn, ctx, out_rows)`，
  `mc_query_each_ex` 与 `mc_stmt_rows` / `mc_stmt_each` 共用一份。截断处理、
  列名时机、NULL 与空串的区分只有一处实现——两条路径各自演进是这类代码最容易
  分叉的地方。
- 对象状态用两个布尔量（`executed` / `consumed`）表达，不用
  `mysql_stmt_field_count()` 推断：`free_result` 之后 `field_count` 仍是 2，
  照它判断会把"已经取过"误判成"可以再取"，交付一个 0 行的空结果集，
  与"查询确实没有行"混成同一个结果。
- `affected` 只在 `st->cols == 0` 时写入。返回结果集的语句不碰它——那种语句在
  服务端的"受影响行数"与"交付了几行"含义不同，共用一个出参会被读成同一个数。
- `mc_stmt_execute` 在绑定新参数之前显式丢弃上一轮没读完的结果集。8.0.46 的
  `mysql_stmt_execute` 自己也会丢弃，因此这次调用没有可观测差异；
  保留它是把"丢弃"写成显式意图，而 README 3.17 明确记录了这一点，
  不声称断言覆盖了它。
- 驱动层新增 `stmt -q SQL [-a P] [-r N]`：`-r` 是"执行 N 次"，只对 `stmt` 有效，
  用在别的子命令上退出码 2。`cmd_sql` 的输出排版抽成 `print_rows()`，`sql` /
  `each` / `stmt` 三条路径的输出逐字节一致。
- 新增 `tests/test_stmt.c`（100 项，自建自删 `mc_stmt_db.s`）与 `check_live.sh`
  的 2c 组（13 项）。`test_stmt --bench N` 顺带做 prepare 复用的计时。
- 验证环境：内网 Ubuntu（Linux 6.8.0-149 / gcc 11.4.0），MySQL 8.0.46。
  **实例是今天重建的**：验证机重启后 `/tmp` 被清、mysqld 已退出，重新从 tuna
  镜像取七个 deb 解包到 `/tmp/mcdeps`，`--initialize-insecure` 到 `/tmp/mcdata`，
  再在 3306 上起服务。本机 Windows 不参与构建。
- 验证：在一份**干净工作树**上做（`tar` 打包时排除 `.git` / `bin` / `config.h`，
  解到 `/tmp/v1114`，等价于新克隆）——默认构建 0 警告；加严构建
  （`ci.yml` 那套十二个 `-W`，含 `-Wpedantic`）**0 条**；
  `make test` 99 + 23、`make check` 41 全过；
  `make check-live` **96 + 65 + 56 + 100** 全过（`check_live.sh` 83 → 96，
  `test_stmt` 新增 100）；`make sanitize` 99 + 23 无 ASan/UBSan 报告；
  `make sanitize-live` 96 + 65 + 56 + 100 无 ASan/UBSan/LSan 报告。
  全仓 `make SKIP=mysql-client test` **1324 项 0 失败**，`check` 42 / 50 / 64 全绿；
  `testdata` 未改。
- 性能（20000 次只读 `SELECT 1, 2`，四轮）：每次 prepare 的 `mc_query_each_ex`
  1409 ~ 1466 ms（72.2 ~ 72.7 µs/次），prepare 一次的 `mc_stmt` 589 ~ 630 ms
  （29.8 ~ 31.5 µs/次），比值 2.31 / 2.43 / 2.33 / 2.40，**每次省 41 ~ 43 µs**。
  前两版基准都失败：InnoDB 单行 `INSERT` 比值 1.01（每次提交等一次 `fsync`），
  换 MEMORY 表仍是 0.94——等的是 `sync_binlog = 1` 的 binlog 落盘，与存储引擎无关。
  基准要测"省了几次往返"，必须把写路径整个排除。
- 反向验证四条注入：

  | 注入 | `test_stmt` | `check_live` |
  |---|---|---|
  | 去掉 `!st->consumed` 判据 | 败 2 项 | 0 |
  | `affected` 的写入不判 `st->cols == 0` | 败 1 项 | 0 |
  | 删掉 `stmt_discard_result(st)` 调用 | **0** | 0 |

  前两条说明"0 行"与"已经取过"必须是两个结果、`affected` 不能被结果集语句改写。
  第三条**没有**变红：8.0.46 的 `mysql_stmt_execute` 自己会丢弃未读完的结果集，
  两件事在这个版本上无法用行为区分。这一条没有归入"已验证覆盖"，
  而是在 `test_stmt.c` 与 README 3.17 写明那组断言证明的是"复用不被半读破坏"。
- 注入过程中另有一处定位值得记：`test_stmt` 首次运行时段错误（rc 139），原因是
  `mc_query("SELECT LENGTH(s), COUNT(*) …")` 在 `sql_mode=only_full_group_by` 下
  失败，`mc_rows` 被清零后仍访问 `cell[1]`。验证机没有 gdb，用一次临时 ASan 构建
  定位到行号，修法是断言里加 `st == MC_OK &&` 保护、查询改成
  `SELECT MIN(LENGTH(s)), MAX(LENGTH(s)), COUNT(*)`。

## 2026-11-13

### mysql-client（接口新增；`mc_blob_write` 有一处错误码变化）

- 新增 `mc_param` / `mc_param_kind` 与
  `mc_exec_params(conn, sql, params, n, affected)`：值按类型绑定，不再拼进 SQL 文本。
  六种 kind——`NULL` / `INT`（有符号 64 位）/ `UINT` / `DOUBLE` / `TEXT` / `BLOB`，
  `len` 超过 `MC_BLOB_CHUNK` 的 `TEXT` / `BLOB` 改走 `send_long_data` 分块。
- 为什么要改：README 8.4 记的"`mc_exec` 的 SQL 是非参数化的"是本模块最后一个接口级
  缺口。拼字符串写入是 SQL 注入的成因（拼接发生在客户端，与 `mysql_real_query`
  是否安全无关），而且二进制值必须先转义、每个整数都要考虑引号，代价落在每个调用方身上。
  同时 `mc_blob_write` 与 `mc_exec` 是两条互不相干的写路径：前者只认一个 `?`、
  固定按长字段发，后者的分块逻辑因此只能有一份，等于把最容易出错的协议细节复制一遍。
- `mc_blob_write` 改为 `n == 1` 的 `MC_PARAM_BLOB` 包装。错误码一处变化：`sql` 里有
  多个 `?` 时从 `MC_ERR_STMT` 变成 `MC_ERR_PARAM`。这一变化顺带修掉一个既有隐患——
  包装之前绑定数组只有一个元素，而 `mysql_stmt_bind_param` 按占位符个数遍历，
  第二个参数落在栈上相邻内存里，值不确定、`execute` 却可能成功。
- 实现要点（四条都是实测出来的，写进 README 3.16）：
  ① 槽位里的 `MYSQL_BIND` 必须显式拷进交给库的数组（`bind[i] = s->bind`）。漏掉时
  `calloc` 出来的数组全零，而 `buffer_type == 0` 是 `MYSQL_TYPE_DECIMAL`，
  于是每个参数都变成数字 0——语句成功、受影响行数正确，只有值不对。
  ② `is_unsigned` 在参数绑定方向只看指针是否存在、不看它指向的值：
  `&false` 与 `&true` 都会把 `-42` 发成 `18446744073709551614`，服务端报
  `Out of range value`；有符号必须让它保持 `NULL`。手工绑 `MYSQL_BIND` 三种组合各跑
  一次确认过，而结果集方向的行为相反（会回填 `*is_unsigned`）。
  ③ 零字节参数的 `buffer` 不能是 `NULL`（`execute` 期间会解引用），指到槽位自己的内存上。
  ④ `MYSQL_BIND::buffer` 是 `void *`，把 `const` 转掉会触发 `-Wcast-qual`，
  经 `uintptr_t` 中转，运行时值相同。
- 占位符个数与 `n` 不等时返回 `MC_ERR_PARAM`，错误信息带两边的数字。不检查的后果不是
  报错而是绑定错位：多给的被忽略、少给的读越界。
- 驱动层新增 `exec-params -q SQL -a TYPE:VALUE`（`-a` 可重复，六种类型，
  blob 写作 `@路径`）；`-a` 与 `-n` 一样只对特定子命令有效。`blob-put` 与
  `-a blob:@file` 的文件读取抽成 `load_file()`，两处共用。
- 验证环境：内网 Ubuntu（Linux 6.8 / gcc 11.4.0），MySQL 8.0.46 仍是 11-12 起的
  那一份解包实例（端口 3306，无 root）。本机 Windows 不参与构建。
- 验证：默认构建 0 警告；加严构建（`ci.yml` 那套八个 `-W`）**0 条**；
  ASan+UBSan 无报告、无泄漏。新增 `tests/test_params.c` **65 项**；
  `test_db` **20 → 23 项**、`check_live.sh` **55 → 83 项**；
  `test_pure` 99、`test_stream` 56、`check_cli.sh` 41 不变，全部通过。
  `make sanitize-live` 上 83 + 65 + 56 也全过。全仓 `make SKIP=mysql-client test`
  **1324 项 0 失败**；`testdata` 未改；`git archive HEAD` 导出已提交树复验通过。
- 反向验证四条注入，两层同时变红：

  | 注入 | `test_params` | `check_live` |
  |---|---|---|
  | 注释掉 `bind[i] = s->bind` | 败 42 项 | 败 21 项 |
  | 有符号整数也把 `is_unsigned` 指针给上 | 败 8 项 | 败 1 项 |
  | `send_long_data` 的下标写死成 0 | 败 7 项 | 败 2 项 |
  | 去掉占位符个数检查（`if (want != n)` → `if (0)`） | 败 3 项 | 败 2 项 |

  第四条最不容易察觉：函数给少了参数不会报错，读越界的值恰好是 0（后面的栈槽是干净的），
  于是写入成功、值全错——只有"占位符个数与参数个数相等"这条断言能抓到。
  前三条的判据都落在取回的值上，而不是退出码：参数绑错时退出码照样是 0。

## 2026-11-12

### mysql-client（接口新增；`mc_query_each` 签名与行为不变）

- 新增 `mc_cols_fn` 与 `mc_query_each_ex(conn, sql, on_cols, fn, ctx, out_rows)`：
  列名在**交付第一行之前**由 `on_cols` 一次性交给调用方。`mc_query_each` 保留为
  `on_cols == NULL` 的包装，旧调用方不用改，开销也不变（这条路径连列名拷贝都不做）。
- 为什么要改：README 待办里"回调里给出列名"是 2026-10-23 记下的，代价是驱动层的
  `each` 一直打不出表头——同一查询 `sql` 有表头、`each` 没有，两个子命令的输出没法
  直接 `cmp`，脚本里得先 `tail -n +2` 去掉一行再比。这不只是不整齐：CSV 导出用
  流式取数（内存与行数无关）就拿不到表头，只能用物化的 `mc_query`，把流式的意义抵消掉。
- 列名单独一个回调而不是加进行回调（详见 README 3.15）：列名是结果集的属性，
  `prepare` 之后元数据就完整。塞进行回调有三个代价——每行多传一遍同一个指针、
  0 行的结果集拿不到（而 `WHERE 1=0` 恰恰是只想要表头的写法）、驱动层为了表头必须
  先把首行缓存起来。另一条路 `mc_query_names(conn, sql, char ***)` 要执行两遍语句，
  或者把语句句柄跨调用保存、把接口变成两段式。
- 实现要点：列名从 `mysql_stmt_result_metadata()` 返回的 `MYSQL_RES` 上取
  （`mysql_fetch_field_direct()`），取完立刻 `mysql_free_result`；名字整体拷进一段
  连续内存，因为调用方被允许在行回调里继续读它们。`on_cols` 的调用点放在
  `mysql_stmt_execute` 之后：`prepare` 只验语法，表不存在、权限不足在执行阶段才暴露，
  放在执行之后，"失败时一次回调都不发生"就是自然结果。
- 驱动层：`each` 打印表头，格式与 `sql` 逐字节相同（0 行也打）；`-n` 语义不变，
  表头不算一行。`check_live.sh` 的比较从"去掉表头再 `cmp`"改成整份 `cmp`。
- 新增目标 `make sanitize-live`：把 `check_live` 与 `test_stream` 跑在 ASan+UBSan 版上。
  以前这条是手工执行的（README 5.7 引用过它的输出但没进 Makefile），现在递归子 make
  完成，`OUT` 覆盖成 `bin/sanitize`，避免插桩产物与普通产物共用目录。
- 验证环境：验证机上装的 MySQL 是 8.0.46，今天临时解包 `mysql-server-core-8.0` +
  `libmysqlclient-dev` 到 `/tmp` 后 `--initialize-insecure` 起了一个实例（无 root），
  端口 3306、socket 在 `/tmp/mcrun`。
- 验证：默认构建 0 警告；加严构建（`ci.yml` 那套 `-Wpedantic -Wcast-qual -Wundef
  -Wvla -Wformat=2 -Wshadow -Wstrict-prototypes -Wmissing-prototypes`）0 警告；
  ASan+UBSan 无报告、无泄漏。`test_stream` **24 → 56 项**、`check_live.sh`
  **50 → 55 项**，全过；`test_pure` 99 项与 `test_db` 20 项不变；全仓
  `make SKIP=mysql-client test` **1324 项 0 失败**、`check` 全绿
  （50 / 64 / 72 / 24 / 12 五段）；`make sanitize-live` 55 + 56 全过。
- 反向验证三条注入，失败集合互不重叠：跳过 `on_cols` → `check_live` 败 6 项、
  `test_stream` 败 16 项；列名拷完立刻 `free`（模拟名字跟着元数据释放）→
  ASan 在 `names_fnv` 报 `heap-use-after-free`，`freed by mc_query_each_ex`；
  列名按 8 字节截断 → 64 字节与 9 字节 UTF-8 两个用例失败。第三条顺带暴露一个细节：
  截断切在多字节字符中间会产出非法 UTF-8，`grep` 直接把整段输出当二进制，
  所以列名长度只能取服务器的 `name_length`，不能用固定缓冲区。
- 记录：`testdata` 未改；解析出的列名不参与任何固定长度缓冲，UTF-8 列名逐字节保留。

## 2026-11-11

### word-count（驱动层；`wordcount.h` 与 `wordcount.c` 未改，版本仍 1.1.0）

- 新增 fd 配额：规划阶段按 `getrlimit(RLIMIT_NOFILE)` 的软上限算出"同时能保留几个
  切分 fd"，配额用尽的文件退化成整文件任务，不再报错退出。配额 = 软上限 − 预留，
  预留 = `jobs` + 4（`jobs` 个整文件任务并发 `fopen`、3 个标准流、1 次规划期临时打开），
  不变量是 `held + jobs + 3 + 1 <= limit`。
- 为什么要改：第八轮把 fd 的寿命拉长到"规划期打开、任务结束才关"，于是同时打开的文件数
  等于可切文件数。此前的行为是超出的文件报 `cannot open file: Too many open files` 并
  以非零码退出，这破坏了两处契约——同一批文件不加 `-j` 能跑完（2.x 节"两种方式输出
  逐字节相同，含错误信息与退出码"），且失败是按文件发生的，使用者拿到"部分成功"报告
  与非零码，得自己数哪几个漏了，而漏掉的原因与被漏的文件毫无关系。
- 复现（修复前）：40 个文件 × 3 088 185 字节，`ulimit -n 24`、`-j 4` → **19 个文件**
  报 `Too many open files`，退出码 1；同一批文件顺序路径 rc=0。
- 修复后同条件：配额 16（24 − 4 − 4）、持有 16、因配额降级 24；任务 56 个
  （32 段 + 24 个整文件），工作线程 4；**rc=0、stderr 0 字节、stdout 与顺序路径逐字节相同**。
  `-j 8` 同上限下预留 12、可用 12、降级 28——预留随 `jobs` 变化是必须的，见下条。
- 一处只有注入验证才能发现的设计错误：第一版预留写成固定 8（"标准流 3 + 临时打开 1 +
  余量"）。此时配额自身自洽，但整文件任务在各自线程里 `fopen`，最坏 `jobs` 个同时持有，
  于是 `-j 16` 配 `ulimit -n 24` 时 `EMFILE` 落在整文件任务里，输出比对失败。
  **预留的每一项都必须对应一个确实会同时发生的 fd 使用者**，"余量"不是使用者。
- 配额判据放在对齐扫描**之前**：扫描产出的是区间，而区间任务只能靠规划期留下的 fd 读，
  先算切点再发现留不住 fd，扫描读的字节全是白读。
- 观测量：`WORDCOUNT_TRACE_SPLIT` 下多一行配额记录（软上限 / 预留 / 可用 / 已持有 /
  降级数），且**只在持有数或降级数不为 0 时打印**。无条件打印会让
  `tests/check_split.sh` 那条"小于 2 MiB 的文件不该产生任何切分记录"（靠 stderr 为空）
  悄悄降级成"有一行无关记录"，从而失效。
- 测试：新增 `tests/check_fdlimit.sh`（**12 项**，进 `make check` 第六段）。24 个
  2.95 MiB 文件，三档上限 16 / 10 / 8（配额 8 / 2 / 0）。断言分三层：输出逐字节一致、
  配额账（预留 = `jobs` + 4、持有 = `min(可用, 文件数)`、降级 = 文件数 − 持有）、
  调度（配额 > 0 时切分记录条数 = 持有数、任务数 = 段数之和 + 整文件；配额 = 0 时全部
  整文件）。另有对照一组：上限足够时持有 24、降级 0，用来证明那些降级数是上限推出来的
  而不是某个恒定值。
- 反向验证四条（本地改一到两行重编，同一台 Ubuntu）：

  | 注入 | 失败项数 | 失败落在哪一层 |
  |---|---|---|
  | 去掉退化判据（回到老行为，一律留着 fd） | **8** | 三层全败，三档上限下都出现 `Too many open files` |
  | 预留漏掉 `jobs` 项（只减 4） | **6** | 三档输出比对全败（配额 12 + 4 个整文件任务 + 3 个标准流 > 16） |
  | `held` 从不自增（算了但不记账） | **7** | 输出 + 账 + 对照；`ulimit -n 8` 那档仍通过（配额本来就是 0） |
  | 判据写反（`held < budget` 就退化） | **8** | **三条输出比对全过**，只有账与调度两层抓到 |

  最后一条是重点：判据写反时所有文件都退化成整文件任务，于是不切分、不占 fd、
  输出与顺序路径完全一致——只看输出这一层，一个缺陷都抓不到。
- 文档：README 新增 3.9（配额与预留的每一项依据、为什么不改上限、为什么不分批规划）、
  5.12（三层断言 + 四条注入）、7.9（第九轮实现记录）、1 目录结构、9.5 两条改写、
  10 待办划掉"fd 全部保持打开"那条；Makefile 的 `check` 头部注释同步。
- 验证（内网 Ubuntu / Linux 6.8.0-138 / gcc 11.4.0 / Ryzen 7 5700X）：默认构建
  **0 警告**；加严（`-Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow
  -Wstrict-prototypes -Wmissing-prototypes`）**0 条**；`make sanitize` 与 `make tsan`
  各 0 警告、无 sanitizer 报告（word-count 两类单元 40 + 226 全过）；`make check`
  六段全过（6 / 28 / 87 / 72 / 24 / **12**）；全仓单元 **1324** 项 0 失败
  （本轮无常量单元测试，判据都在命令行层）；`make SKIP=mysql-client check` 退出码 0。
  另把 `check_fdlimit.sh` 指向 ASan 版二进制跑了一遍（12/12）——被 `EMFILE` 打断的
  路径也进了 ASan 的视野。testdata 未改，字节数不变。

---

## 2026-11-10

### word-count（驱动层；`wordcount.h` 与 `wordcount.c` 未改，版本仍 1.1.0）

- 把 `-j` 的两条互斥路径合并成一条带权重的共享队列。此前的规则是"多个文件时一个文件
  一个任务、单个文件时切成若干段"，两条路径各有一份测试，而"多个文件、其中几个大到
  该切"这个组合从没走过——README 9.5 与待办里挂了同一条：文件也拆成字节区间任务，
  共用一个队列，需要一个带权重的调度器。
- 任务单元改成"某个文件的一个字节区间"。规划阶段逐个文件 `open` + `fstat`：不小于
  2 MiB 的普通文件按既有规则切段（每段不小于 1 MiB、每文件不超过 `jobs × 4` 段、
  切点按 `min(段长/4, 1 MiB)` 预算对齐），其余文件整份一个任务。规划与执行分成两段，
  原因是任务总数必须在建池之前已知，线程数才能取 `min(-j, 任务数)`。
- 提交顺序按任务字节数降序（LPT）。列表调度的完工时间上界是 `4/3 - 1/(3m)`；按 argv
  顺序提交时末尾剩一个大任务，其余线程只能空转，最坏退化成单线程——那是"按文件分发"
  的老问题，只是从文件级挪到了区间级。等长任务按 `(文件, 段号)` 定序，因为 `qsort`
  不稳定，只比长度会让提交次序依赖 libc。区间长度已等价于耗时，所以"带权重的调度器"
  实际只是一次 `qsort`。
- 两处退化：`-j 1` 直接走顺序路径（一个 worker 的并行只是多一次入队出队）；任务总数
  为 1 时不建池，内联执行同一个 `task_exec`。可切文件的 fd 在规划阶段打开并保持到
  全部任务结束（任务用 `pread`，不抢偏移），代价是同时打开的文件数 = 可切文件数，
  已写进 9.5。
- 测试：新增 `tests/check_mix.sh`（24 项，进 `make check`）。除逐字节比对外，断言
  "切分真的发生"：切分记录条数 = 不小于 2 MiB 的文件数、任务数 = 各文件段数之和且
  大于文件数、工作线程数 = `min(-j, 任务数)`、首个任务 ≥ 2 MiB。最后一条要求把最大
  的文件放在 argv **末尾**，否则"按 argv 顺序提交"与"按长度降序提交"的首个任务相同，
  区分不了两种写法（放在末尾后两者分别是 118 字节与 2 MiB）。
- 新增 `tests/bench_mix_weight.sh`（`make bench` 第五段）：1 × 64 MiB + 7 × 1 MiB、
  `-j 8`，量顺序 / 老路径地板 / 新路径三行，并用 `cmp` 顺手核对输出一致。
- 文档：README 3.6 重写、新增 5.11 与 6.7、6.3 补两轮 CI 数据并说明旧表属"按文件
  分发"时代、1 / 7.8 / 9.5 / 10 同步。

**数据（CI / ubuntu-22.04 / gcc 11.4.0，各 3 轮取平均，三次运行）**

| 配置 | 第一次 | 第二次 | 第三次 | 说明 |
|---|---|---|---|---|
| 顺序 | 239 ms | 206 ms | 169 ms | 8 个文件顺序扫一遍，共 71 MiB |
| `-j 1 huge.txt` | 215 ms | 185 ms | 162 ms | 老路径的完工时间地板（huge 独占一个线程） |
| `-j 8` | 86 ms | 75 ms | 54 ms | 39 个任务：32 段 + 7 个整文件 |

相对地板 **2.50× / 2.46× / 3.00×**，相对顺序 **2.77× / 2.74× / 3.12×**。地板不是
"另一份二进制"，而是同一份二进制在 `-j 1` 下的耗时，所以分母与分子来自同一次运行、
同一份代码，不存在"拿老实现的数字去比新实现的数字"这种错配。

**只能报"约 2.5~3 倍"这个量级**：绝对耗时三次差 1.6 倍（顺序 239 → 169 ms），
比值在 2.46~3.00 之间浮动。中间曾经据前两次运行写过"比值比绝对值稳（只差 1.6%）"，
第三次运行把它推翻了——**两次运行说明不了稳定性**。同一天另一组（8 个等大文件）
的绝对耗时也差 1.54 倍（顺序 415 → 641 ms），跨运行比任何绝对值都会得出不同的结论。

- 验证：CI 四次 success（代码 `82d22d3` run 42821783716；文档 + bench `6684078`
  run 42825497943；`ab43eda` run 42827228484；最终文档 `df5f1f8` run 42828623460）。
  默认 / ASan+UBSan+LSan / TSan 三种构建 **0 警告**、无 sanitizer 报告；加严构建
  **0 条**警告（`-Wcast-qual` 也是 0）；word-count 单元 40 + 226、check
  6 + 28 + 87 + 72 + **24** 全过；全仓单元 **1324** 项 0 失败（本轮没有新增单元测试，
  新增的判据都在命令行层）。
- 反向验证两条（临时分支改一行，推 CI 跑）：

  | 注入 | 失败项数 | 抓到它的断言 |
  |---|---|---|
  | LPT 排序方向写反（最短的先提交） | **1** | 只有"首个任务 ≥ 2 MiB"，实测报 `首个任务 118 字节` |
  | 多文件时不切分（恢复"只有单个文件才切"） | **9** | 切分记录条数 ×4、任务数 ×4、工作线程数 ×1 |

  两条的失败集合不相交：第二条注入下 16 MiB 那个文件仍是最大的任务，"首个任务 ≥ 2 MiB"
  照样通过；第一条注入下切分照常发生。一个断言管"切了没有"，另一个管"排序对不对"。
- 一条方法教训：第一条注入最初的做法是**直接删掉 `qsort`**，CI 在第一步（零警告构建）
  就以 `-Wunused-function` 失败，测试根本没跑到。**"CI 失败"不等于"测试抓到了"**，
  必须看失败发生在哪一步；改坏的代码如果连编译都过不去，它对测试的检验力是零。
  改成"方向写反"之后编译无警告，失败才落在断言上。
- 环境：内网 Ubuntu 不可达（本机在 192.168.194.x，`ssh Ubuntu` 指向的 192.168.31.192
  被代理掐断），验证全走 GitHub Actions。顺带查清了一个挂了三轮的问题：
  `git fetch origin ci-reports:...` 在分支被 force-push 之后会**静默失败**
  （非快进被拒），必须写成 `git fetch origin +ci-reports:...`。此前几轮把
  "取不到报告"当成"报告没生成"。

---

## 2026-11-09

### word-count（驱动层 + 测试 + 文档；`wordcount.h` 与 `wordcount.c` 未改，版本仍 1.1.0）

- 给预算除数 `ALIGN_BUDGET_DIV = 4` 补实测依据。第六轮定这个值时 README 写的是
  "这个 4 没有推导……能用来定它的输入（超长行日志）还没有数据"，待办里也挂着同一句话。
  要补的不是又一组吞吐数字，而是一个此前不可观测的量：**被接受切点离下一个分隔符
  最远有多少字节**。预算大于它就不会丢切点，比它大得越多说明除数越保守。
- `src/main.c`：`WORDCOUNT_TRACE_SPLIT` 增加"接受切点最长扫描"。只统计被接受的切点
  ——被放弃的那一次必然读满预算，算进去会让这个值恒等于预算，退化成预算的副本。
  顺带修两处旧问题：TRACE 注释里"第五轮起多打三项"重复了一行；`usage` 里"一个切点
  往后 1 MiB 内找不到分隔符"是第五轮的说法，第六轮起预算是 `min(段长/4, 1 MiB)`。
- 新增 `tests/bench_align_sparse.sh`（`make bench` 第四段）：造行长 4 KiB / 64 KiB /
  1 MiB 三类"分隔符稀疏但存在"的输入，对 `-j 2/4/8/16` 打段数、放弃数、预算、对齐
  读取量、最长扫描与余量。前两组行长整除段长，每个建议切点都落在行首，测到的就是
  最坏距离；第三组行长取 1048571（不整除的奇数），测"预算只够覆盖一部分切点"。
- `tests/check_align_budget.sh` 54 → **72** 项。新增第四类输入（8 MiB、每行 96 KiB）
  与两条断言：被接受切点的最长扫描严格小于预算；稀疏分隔符的文件一个切点都不该
  放弃（另配一条"输入确实稀疏"的断言，防止把输入造成密集文本后照样通过）。
  前三种输入一个太密、两个太稀，都测不出"预算刚好够用"这一档。
- 文档：README 3.8 改写"为什么除数取 4"（判据换成预算余量，写清为什么不改成 1/8）、
  5.10 补不变量三与四、新增 6.6（三组完整表格 + 四条结论）、9.5 补一条"行长超过预算
  的文件同样切不动"、10 待办划掉实测那条并给"首个切点被放弃就中止"补上实测代价；
  根 README 模块表 41 → 72。

**数据（CI / ubuntu-22.04 / gcc 11.4.0，读取量与切点数是确定值）**

| 输入 | 行长 | 最紧一档预算 | 最长扫描 | 余量 |
|---|---|---|---|---|
| 67 108 864 字节 | 4 KiB | 256 KiB（`-j 16`） | 4 095 | 64× |
| 33 554 432 字节 | 64 KiB | 256 KiB（`-j 8/16`） | 65 535 | 4× |
| 16 777 216 字节 | 1 MiB | 256 KiB（`-j 4/8/16`） | — （15 个切点全放弃） | — |

**结论：除数仍取 4。** 覆盖边界落在"行长 ≈ 预算"，实测 256 KiB；行 64 KiB 这类
现实中最紧的形态还有 4 倍余量。改成 1/8 能把最坏浪费从 25% 降到 12.5%（16 MiB 输入上
3.9 MB → 约 2 MB，十几毫秒），代价是把可切行长上限从 256 KiB 砍到 128 KiB——
一边是十几毫秒，一边是"本来能并行的文件退回单线程"，不是一个量级。

- 验证：CI 四次运行（一次主状态 + 三条注入 + 一次除数 16 注入，共五次）。主状态
  `26785bb` **success**：默认 / ASan+UBSan+LSan / TSan 三种构建 **0 警告**、无 sanitizer
  报告；加严构建 **0 条**警告（`-Wcast-qual` 也是 0）；word-count 单元 40 + 226、
  check 6 + 28 + 87 + **72** 全过；全仓单元 **1324** 项 0 失败。
- 反向验证四条（都在临时分支上改一行重编，推 CI 跑；不是本地推测）：

  | 注入 | 失败项数 | 抓到它的断言 |
  |---|---|---|
  | `ALIGN_BUDGET_DIV` 改 1（≡ 固定 1 MiB） | 22 | 预算公式 + 总量上界 |
  | `scan_to = size`（预算算了不用） | 14 | 总量上界 + 最长扫描 |
  | 把被放弃的扫描也算进最长扫描 | 8 | 只有最长扫描 |
  | 除数改 16（实现与脚本同步） | 1 | 只有稀疏分隔符那条 |

  第一、二条对"最长扫描"基本无感，第三条对它全部失败而前两条全绿，第四条只有下界
  那条失败——四条断言各管一个方向，不重复。
- 方法教训：第一次在 CI 上跑时，行 1 MiB 那组造出的是 **0 字节文件**。原因是 `yes`
  的模式行作为 `execve` 实参超过 Linux 的 `MAX_ARG_STRLEN`（32 页 = 128 KiB）返回
  E2BIG，而脚本没有检查生成结果，于是"解析失败"只印了三行提示、bench 照样退出 0。
  **一次什么都没测到的通过**，与 5.9/5.10 记录的两个假通过同源：断定某件事发生之前，
  先确认它真的发生了。修法是先造"行长整数倍"的块再反复 `cat`（块大小取行长整数倍，
  否则 `head -c` 截掉块尾换行会让两块连成一行，假行长直接进测量）。

---

## 2026-11-08

### word-count（驱动层；`wordcount.h` 与 `wordcount.c` 未改，版本仍 1.1.0）

- 切点对齐的读取预算从固定 1 MiB 改成 `min(段长 / 4, 1 MiB)`。昨天那轮的预算是
  "每个切点 1 MiB"，而切点个数随 `-j` 线性增长，总量于是也跟着涨：64 MiB 全字母文件
  `-j 16` 时 63 个切点各读 1 MiB，合计 63 MiB，占文件大小的 98%。昨天在 README 6.5
  末尾把这一行单独点出来了（"一遍这个上界不算小"），今天做掉它。
- 改成与段长成比例之后总量有了与 `-j`、与段数都无关的上界：
  `Σ budget_i ≤ Σ chunk_i / 4 = size / 4`。这个不等式只用到
  `min(x, ALIGN_SCAN_BYTES) ≤ x`，不依赖段长是否均匀，也不依赖有多少切点被放弃。
  1 MiB 这个上限保留，它管相反的方向：段很大时（低 `-j` + 大文件）预算不该跟着段长膨胀，
  400 MiB / `-j 8` 的 3.1 MiB 比例预算会白白多读两兆多。
- 改动三行：循环外算 `chunk_bytes` 与 `align_budget`，循环内把 `ALIGN_SCAN_BYTES`
  换成 `align_budget`；新增 `ALIGN_BUDGET_DIV` 与一条 `_Static_assert`（挡住"除数改成
  让预算变 0"这种改法——预算为 0 时每个切点都会被立刻放弃，切分静默退化成顺序路径）。
  库仍然一行未改，**预算始终是驱动层的策略，不是 `wc_align_chunk` 的语义**。
- `WORDCOUNT_TRACE_SPLIT` 多打一项"预算 N 字节/切点"。理由与前两轮相同：策略本身
  不可观测就断言不了它。现在脚本能分别核对"预算算得对不对"与"预算用没用上"。
- 测试：`tests/test_split.c` 207 → **226** 项。`test_align_budget` 重写为 36 项——
  3 MiB 嵌 1 MiB 单词的文件在三组 cap（生产值 / 64 KiB / 0）下各 5 项，判据从单边
  改成区间（下界"必须读满预算"、上界"不许超过"）；再加一个 2 MiB 全字母文件在
  `nchunks = 2/4/8/16` 下各 5 项，核心断言是 `Σ读取 ≤ size / 4`。
  `tests/check_align_budget.sh` 17 → **41** 项：三类输入 × `-j 2/4/8/16`，
  每组都核对预算公式（与 `TRACE` 报的数逐字节相等）与总量上界。
- 实测（内网 Ubuntu / Ryzen 7 5700X / gcc 11.4.0，64 MiB 全字母文件，各 3 轮；
  "旧"是把 `ALIGN_BUDGET_DIV` 改成 1 后重编的同一份代码，两个二进制交替跑）：

  | 配置 | 预算/切点 | 对齐读取（新） | 对齐读取（旧） | 耗时（新） | 耗时（旧） |
  |---|---|---|---|---|---|
  | 顺序 | — | 0 | 0 | 154 ms | 同左 |
  | `-j 2` | 1 MiB | 7 340 032（10%） | 7 340 032（10%） | 160 ms | 162 ms |
  | `-j 4` | 1 MiB | 15 728 640（23%） | 15 728 640（23%） | 168 ms | 168 ms |
  | `-j 8` | 512 KiB | 16 252 928（24%） | 32 505 856（48%） | 168 ms | 183 ms |
  | `-j 16` | 256 KiB | 16 515 072（24%） | 66 060 288（98%） | 169 ms | 213 ms |

  `-j 2` 与 `-j 4` 两行新旧完全相同：段长 ≥ 4 MiB 时比例预算超过 1 MiB，封顶值先起作用，
  两种策略取值相同。**分歧从 `-j 8` 开始**——这也是"只测 `-j 4` 的测试抓不到策略回退"
  的原因，5.10 因此覆盖四个 `-j`。
- 验证：内网 Ubuntu，默认 / ASan+UBSan+LSan / TSan 三种构建 **0 警告**、无 sanitizer
  报告；加严构建（`-Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow
  -Wstrict-prototypes -Wmissing-prototypes`）**0 条**警告；word-count 单元 40 + 226、
  check 6 + 28 + 87 + **41** 全过；全仓单元 1305 → **1324** 项 0 失败；
  testdata 字节数未变。
- 反向验证两条（临时副本上改一行，重编重跑 `check_align_budget.sh`）：
  ① 把 `ALIGN_BUDGET_DIV` 改成 1（等价于昨天的固定 1 MiB）→ **18 项失败**，
  其中公式 11 项、读取量 7 项；`-j 2` 那些断言照样通过（两种策略在该点取值相同），
  `mixed` 只失败公式那条（正常文本读 15 字节，离上界差三个数量级）。
  ② 把 `limit` 改回文件末尾（预算算了但不用）→ **10 项失败**，而**公式那条 12 项全过**：
  `TRACE` 依旧把 `align_budget` 算对并打印，只是没拿它截断。这是今天最值得记的一条——
  **"算对了"与"用上了"必须分别断言**，只看预算值的测试会对这种注入全绿。

---

## 2026-11-07

### word-count（驱动层；`wordcount.h` 与 `wordcount.c` 未改，版本仍 1.1.0）

- 单个大文件切段时，切点对齐有了读取预算：`wc_align_chunk` 的 `limit` 从文件末尾
  改成 `min(size, 建议切点 + 1 MiB)`，预算内找不到分隔符的切点直接放弃，它所在的那一段
  并进前一段。旧行为是每个切点一路读到末尾才放弃，`nchunks - 1` 个切点合计读约
  `(nchunks - 1) / 2` 遍文件——README 9.5 把这条写成"读两次"，实际 `-j 16`（64 段）时
  是 **31.5 遍**。结果一直是对的，只是慢，属于不会让任何断言失败的退化。
- 库一行没改。`wc_align_chunk` 本来就把"区间内没有分隔符"表达成 `*out == limit`，
  而 3.7 节已经把这个返回值定义为"这一段没有可用切点、并进上一段"；驱动层只是把
  搜索区间截短，改动落在 `src/main.c` 的取边界循环。
- 丢切点不影响正确性：被接受的边界仍然是"≥ 建议切点的第一个分隔符"（预算只截短区间、
  不改起点），因此接受序列仍单调不减；被跳过的段由前后两个被接受的边界夹住，内容照旧
  统计且只统计一次。最坏情况有硬上界：段长 ≥ 1 MiB ⇒ 建议切点 ≤ `size / 1 MiB` ⇒
  对齐读取 ≤ 一遍文件，与 `-j` 无关。
- `WORDCOUNT_TRACE_SPLIT` 从"几个段"扩成四个数：段数、建议切点、接受、放弃、
  对齐读取字节数。理由同 11-06：加不加预算输出逐字节相同，没有可观测量就断言不了。
- 测试：`tests/test_split.c` 190 → **207** 项（`chunked_stat_budget` +
  `test_align_budget`；3 MiB 文本里嵌 1 MiB 单词，让三个建议切点按
  "接受 / 放弃 / 接受"排列，另测 `cap = 0` 与 `cap = size` 两个端点）；
  新增 `tests/check_align_budget.sh`（**17** 项比对，`make check` 第四段）。
- `make bench` 加一组 64 MiB 全字母文件，打印 `-j 2/4/8/16` 的对齐读取字节数与耗时。
- 实测（CI / ubuntu-22.04 / gcc 11.4.0，64 MiB 全字母文件，各跑 3 轮）：

  | 配置 | 段数 | 建议切点 | 对齐读取 | 3 轮合计 |
  |---|---|---|---|---|
  | 顺序 | — | — | 0 | 194 ms |
  | `-j 2` | 1 | 7 | 7 340 032（10%） | 214 ms |
  | `-j 4` | 1 | 15 | 15 728 640（23%） | 211 ms |
  | `-j 8` | 1 | 31 | 32 505 856（48%） | 230 ms |
  | `-j 16` | 1 | 63 | 66 060 288（98%） | 270 ms |

  旧实现同配置按 `size × (nchunks - 1) / 2` 推算为 **224 / 480 / 992 / 2 016 MiB**
  （3.5~31.5 遍文件）；这个公式在 32 MiB 文件的注入实跑里对上了——
  `-j 4`（16 段）读 251 658 240 字节 = 240 MiB = `32 × 15 / 2`。
  新上界是"一遍文件"，`-j 16` 那行正好贴近上界（98%）——那是段数多导致的
  累加，不是预算值选错，已写进 README 6.5 与待办。
- 验证（CI run 42376006889，`8e94f39`，`result: success`）：默认构建 0 警告、
  ASan+UBSan 0 警告、TSan 0 警告、加严构建 0 条警告（含 `-Wcast-qual`）；
  word-count 单元 40 + 207 项、check 6 + 28 + 87 + 17 全过；
  全仓单元 1288 → **1305** 项 0 失败；testdata 字节数未变。
  本节所在的文档提交（`1b3fb74`）的 CI 同样是 success（run 42376584267），
  各模块项数与上表一致。
- 反向验证：在临时分支 `rev-align-budget` 上去掉预算（`limit` 改回文件末尾），
  让 CI 实跑（run 42376269332，`result: failure`，与预期一致）。`check_align_budget.sh`
  4 项失败：`oneword · 对齐读取超出预算：251658240 字节 > 15 x 1048576`
  （240 MiB，与 `size × (nchunks - 1) / 2` 的推算值一致）、
  `longword · 应只放弃一部分切点：段数 2，建议切点 5，放弃 0`、
  `longword · 对齐读取超出预算：10485800 字节`、
  `oneword · -j 4 耗时 126 ms 对顺序 33 ms：比值超过 3.0`。
  而"全部切点被放弃、退化为 1 段"这条在注入版里**照样通过**——段数、输出、退出码
  一个都不动，能区分"有没有预算"的只有读取字节数与耗时。临时分支已删除。

---

## 2026-11-06

### word-count（1.1.0）

- 单个普通文件也能切段并行了：`-j N`（N ≥ 2）只给一个文件时，把这个文件按
  **分隔符对齐**切成若干段，每段一个任务提交给 `thread-pool`。此前 `-j` 只在文件之间
  并行，一个 40 GB 的单文件用 `-j 16` 仍只有一个线程在跑（旧 README 9.5）。
- 库侧新增两个**不碰线程**的原语，版本 1.1.0：

  | 接口 | 作用 |
  |---|---|
  | `wc_align_chunk(fd, from, limit, *out)` | 从 `from` 往后找第一个分隔符，写进 `*out`；`[from, limit)` 内没有分隔符时写 `limit` |
  | `wc_count_fd_range(fd, from, to, *out)` | 统计 `[from, to)`，用 `pread`，同一 fd 可被多线程并发读不同区域 |

  放进库里而不是只写在 `main.c` 的理由是"正确性可以脱离并发来验证"：
  `tests/test_split.c` 在单线程里顺序调用这两个函数、把各段相加，与整文件结果比对，
  190 项不涉及任何线程。线程池只出现在驱动层，`wordcount.h` 仍不引用 pthread。
- 切点为什么必须落在分隔符上：状态机只在 `OUT -> IN` 跳变计数（3.1 节），
  段首若是字母数字，前一段已把该词计过一次、本段又会把它当新词再计一次，
  **行数与字节数完全正常，只有词数偏大**。这类缺陷不会让任何数字"看起来不对"。
  `wc_align_chunk` 找的是"≥ 给定偏移的第一个分隔符"，该函数对参数单调不减，
  因此边界不会交叉，驱动层不需要再做夹紧（夹紧反而会掩盖库违反性质的事实）。
- 退化路径三条，都返回 `SPLIT_SKIP` 交回顺序路径：不是普通文件（管道/目录/设备）、
  小于 2 MiB、切出来只剩一段（全部建议切点被同一个超长单词吃掉）。
  `errno` 为 0 表示"还没读到终点就到了文件末尾"，与系统调用失败区分开，
  避免 `strerror(0)` 打出 `"Success"`。
- 可观测性：`WORDCOUNT_TRACE_SPLIT` 环境变量存在时，驱动把"切了几段、几个工作线程"
  打到 stderr。不加命令行选项是为了不破坏"三种方式 stdout/stderr 完全一致"这条契约；
  加它是因为 `tests/check_split.sh` 的判据（切分输出 = 顺序输出）在切分**没发生时也成立**，
  不观测就等于什么都没测。
- 新增 `tests/test_split.c`（190 项，`make test` 第二个程序）与 `tests/check_split.sh`
  （87 项比对，`make check` 第三个脚本）。测试用例是"9 个输入 × 切段数 1..20"的
  一致性比对，段数取到比字节还多，专门覆盖空段；另有 2 MiB 单单词文件、对齐期望值、
  参数错误与截短错误路径。
- 验证（内网 Ubuntu / Linux 6.8.0-138 / gcc 11.4.0 / Ryzen 7 5700X）：
  默认构建 **0 警告**；`make test` 40 + **190** 项 0 失败；`make check`
  6 + 28 + **87** 项全过；ASan+UBSan+LSan 与 TSan 两种构建 0 警告、无 sanitizer 报告；
  加严构建（`-Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow
  -Wstrict-prototypes -Wmissing-prototypes`）**0 条警告**；
  全仓单元 1098 → **1288** 项 0 失败；testdata 字节数未变；`git archive HEAD` 复验通过。
- 反向验证三处（都在 Ubuntu 上实跑）：驱动层不做切点对齐 → `check_split.sh`
  3 组不一致；`wc_align_chunk` 在无分隔符时返回 `from` 而不是 `limit` → 6 组不一致；
  `wc_count_fd_range` 把提前 EOF 当成正常结束 → `test_split` 2 项失败
  （`状态码 0，期望 3`）。第三条注入后程序没有任何崩溃或告警，只是把 4 字节
  当成统计完了并返回成功——这正是"读到末尾"与"读出错"混在一起的形态。
- 性能（401 464 050 字节，页缓存内，各跑 3 轮）：
  顺序 759~761 ms；`-j 2` 380~382 ms（2.00×）；`-j 4` 192~201 ms（3.96×）；
  `-j 8` 110~116 ms（6.7×）；`-j 16` 78~80 ms（9.6×）。
  五种配置的 stdout 与顺序基线 `cmp` 全部相同。
  **切分开销在单核上测不出来**：`taskset -c 0` 下顺序 761~764 ms、
  `-j 8`（8 段）759~761 ms，差在 0.5% 以内。
  8 MB 文件跑 20 轮：顺序 316 ms、`-j 2` 189 ms、`-j 4` 105 ms、`-j 8` 64 ms（4.9×），
  低于大文件是因为进程启动与建池的固定成本。

## 2026-11-05

### thread-pool

- 同步原语（一把互斥锁 + 三个条件变量）搬进单独分配的 `tp_sync`，`threadpool`
  只持有一个指针（1.4.0）。要解决的是"接口承诺 `const`、实现把承诺丢掉"：
  查询函数接收 `const threadpool *`，但加锁会写锁对象，而 C 没有 C++ 的
  `mutable`，于是只能 `(threadpool *)p` 转型，每条产生一次 `-Wcast-qual`
  （全仓 7 处 × 编译三次 = 21 条）。改成指针成员后，`const` 只限定指针本身，
  它指向的锁仍可写，加锁不需要任何转型。按 C11 6.7.3p6 原来那种写法是良定义的
  （对象本身不是 const 定义），但正确性依赖一个类型系统看不见的前提。
- `create` 的四段失败回滚收进 `sync_create` / `sync_destroy` 一对函数：
  每步 `init` 的紧邻位置放一步对称的 `destroy`，加第五个原语不用改四处。
  `sizeof(struct threadpool)` 从 304 降到 128，同步原语是独立的 184 字节对象；
  句柄不透明，**没有 ABI 破坏**。
- 新增 `threadpool_waiters(pool)`（此刻阻塞在屏障上的调用方数量）。
  它不是给调用方做判断用的（瞬时量），是给测试用的：见下一条。
- `tests/stress_waiter_destroy.c` 重写为闸门 + 观测。原构造有两个毛病，
  都在 20 次重复运行里露出来：① 创建完等待线程就立刻起 destroy 线程，
  迟到的等待方在池被 `free` 之后才取锁，ASan 报的栈与真竞态一模一样
  （20 次 1 次，调用方违反了头文件里"destroy 不得与正在进入模块的新调用并发"）；
  ② 更隐蔽——占位任务是固定 2 ms 忙等，若 32 个线程没在 2 ms 内起来，每个
  `wait_until` 都看到 `queued`/`running` 为 0、走快速路径直接返回 `OK`，
  打印"9600 个等待方 0 个异常"，实际一条竞态路径都没走。现在占位任务改为
  闸门（`running == 1` 可查），等待方用 `threadpool_waiters` 观测到 N 个就位
  之后才起 destroy 线程。`make stress` 从 1.25 s 变 2.1 s，连跑 20 次 0 次失败。
- 单元测试新增 `-- 只读接口经 const 指针调用 --`（12 项）：九个查询经
  `const threadpool *` 调用并与普通指针读到的值逐项对比；配套 10 条
  `_Static_assert(_Generic(&fn, ... (*)(const threadpool *): 1, default: 0), ...)`。
  为什么不用"传个 const 指针进去"当断言：实测把 `threadpool_queued` 的形参
  改回 `threadpool *`，`make test` 退出码仍是 0，只有一行
  `-Wdiscarded-qualifiers` 警告（本仓库没有 `-Werror`）。`_Generic` 比对
  完整函数类型，签名一变就是 error：退出码 2，
  `error: static assertion failed: "threadpool_queued must take const threadpool *"`。
- `destroy × 屏障等待` 用例里原来的 `sleep_ms(50)` 换成
  `wait_waiters(p, 1, 2000)`，与 `wait_running` 同构：观测计数，不等时间。
- 验证（内网 Ubuntu / Linux 6.8.0-138 / gcc 11.4.0 / Ryzen 7 5700X）：
  默认、ASan+UBSan+LSan、TSan 三种构建 0 警告、无 sanitizer 报告；
  单元 202 → **215**，check 64 不变；全仓单元 1081 → **1098** 项 0 失败；
  加严构建 **0 条警告**（含 `-Wcast-qual`，1.3.0 时是 23 条）；testdata 未变。
- 反向验证两处：去掉 `destroy` 等待条件里的 `waiters` → 某轮直接卡死
  （等待方挂在已销毁的条件变量上，既不返回也不报错，20 s 后被 `timeout` 杀掉；
  1.3.0 的旧构造下同一注入报的是 ASan heap-use-after-free）；把
  `threadpool_queued` 形参改回非 const → 静态断言编译失败。
- 性能：加锁路径 6.12~6.37 ns/次（1.3.0）对 6.20~6.41 ns/次（1.4.0），
  多一次解引用约 0.1~0.2 ns（2% 量级，两组区间重叠）。任务级基准第 1 组
  （空任务 20 万）两个版本轮流跑三轮：1 线程与 2 线程落在噪声内；
  4/8 线程 1.4.0 反而快 7%~12%，方向与"只增加工作"的改动相反，
  归因不了，因此不写进性能表。成因需要 `perf`，这台机器
  `perf_event_paranoid = 4` 且没有 `perf`。

### concurrent-lock

- `counter` 的 mutex / spin 锁改为指针成员、单独分配（1.1.0），与 thread-pool
  同一处改动、同一理由：`counter_get` 接收 `const counter *` 却要加锁。
  全仓最后 2 条 `-Wcast-qual` 随之消失。`sizeof(struct counter)` 从 56 降到 24；
  句柄不透明，**没有 ABI 破坏**。
- spin 那一格用 `void *lock_mem` 而不是 `pthread_spinlock_t *`：glibc 把
  `pthread_spinlock_t` 定义成 `volatile int` 的 typedef
  （`bits/pthreadtypes.h:103`），直接 `free` 会丢 `volatile`，触发
  `-Wdiscarded-qualifiers`（在 `-Wall` 里）。`void *` 保存 `malloc` 返回的块，
  加锁时隐式转换，路径上没有限定符丢失。
- `tests/test_counter.c` 新增 `test_const_get`（4 项，四种同步实现经 const 指针
  读值）与一条 `_Static_assert(_Generic(&counter_get, ...))`；68 → **72** 项。
- 验证：默认 / sanitize / tsan 构建 0 警告；72 项全过；加严 8 条 → **0 条**；
  `check_pool.sh` 42 项全过。
- 一次被推翻的假设：`mutex` 实现的吞吐比 1.0.0 高 20%（26.6/25.7/25.9 →
  31.0/31.1/32.2 Mops/s）。第一版解释是"锁与被保护值落在同一条缓存行"，
  于是做了对照实验：在锁与值之间插 32 字节填充，结果**更慢**（23.6 Mops/s），
  假设不成立。成因未查清（需要 `perf stat`），所以不写进性能表，只记在
  README 6.0 与 7.3。

### CI

- 加严警告构建取消 `-Wcast-qual` 的"只统计、不判定"例外，改为 0 条判定。
  留着这个例外，将来新写的转型会静默通过；现在它没有存在的理由了。
- 这次推送之后的运行（run 42036154804）回报 `result: success`：
  `加严警告构建：0 条警告（其中 -Wcast-qual 0 条，同样判定）（make 退出码 0）`，
  单元 72 / 242 / 466 / 20 / 43 / 215 / 40 合计 **1098 项 0 失败**，
  ASan+UBSan 与 TSan 均 0 条警告。**"零警告"这条判定本身被 CI 验过，
  不只是在本机手动跑过。**

---

## 2026-11-04

### contact-list

- 哈希加随机种子（1.4.0），把 README 9.7 那条从 1.1.0 就挂着的哈希洪泛处理掉。
  固定常量让哈希值只取决于姓名，可以离线搜出一批"低 12 位相同"的姓名，
  全部插入之后所有查找退化成一条长链——单次 O(n)，索引等于不存在。
  改法：`h = fnv1a64(name)`，非零种子时再做 `h = mix64(h ^ seed)`
  （splitmix64 的收尾混合）。雪崩那一步不能省：FNV 的低位只依赖低位输入，
  只把种子异或进初值的话，能影响桶下标的只有种子的低 b 位。
- **种子 0 是特殊值：不做随机化，桶分布与 1.3.0 逐位相同。** 这是解开
  "随机化与基准可复现对立"这个死结的地方——不是牺牲可复现性，而是把旧行为
  变成一条显式路径。基准固定用 0，历史数字仍可对照；要对照某一次随机运行，
  `stats` 会把种子打印出来。这一点在 CI 上被实测印证：`make bench` 四种规模
  （1000 / 4000 / 16000 / 64000）的最长链是 3 / 7 / 6 / 7、非空桶占比是
  68% / 57% / 64% / 56%，与 README 6.2 里 1.3.0 时期的表格逐项相同。
- 新增 `contacts_init_seeded(book, seed)` 与 `contacts_seed(book)`；`contacts_init`
  改为取随机种子。`contact_book` 末尾多一个 `uint64_t`，ABI 不兼容。
  `contacts_clear` 不重置种子（clear 的语义是释放内容，不是重新开始这本书）。
- 种子来源 `/dev/urandom`，失败降级到 `timespec_get(TIME_UTC)` 的秒 + 纳秒
  再混栈地址。第一版降级路径用的是 `clock()`，被实测否掉：`clock()` 返回进程
  CPU 时间，`CLOCKS_PER_SEC` 在 Windows 上是 1000，同一毫秒内连续初始化两本书
  会拿到同一个种子——正好是"一次构造、同时命中多本书"的场合。
- 命令行加 `-s SEED`（`strtoull`，支持 `0x` 前缀），`stats` 打印 `seed:` 一行；
  `bench` 固定 `seed=0` 并在表头注明来源。基准终于可以不靠"环境恰好一样"复现。
- 新增 `tests/test_seed.c`（`make test-seed`，43 项）：在测试里复现攻击者做的事，
  用独立实现的 FNV 常量搜出 64 个低 12 位相同的姓名，插进去之后 `seed=0` 下
  `used == 1`、`max_chain == 64`，两个固定非零种子下 `max_chain <= 16`。
  另有 4 个种子各插 300 条逐条回查、删一半再回查，抓"某处算下标漏传种子"。
  `check_cli.sh` +7 项（43 → 50）。
- 反向验证两处注入：算桶下标时不带种子 → 4 项失败（非空桶退化成 1 个，
  功能全对、只有分布退化，功能测试抓不到）；只在重挂桶链时不带种子 → 11 项失败
  （扩容后 256/300 条查不到、删除后 `count` 停在 278）。后者说明
  **"索引条数等于链表条数"这个不变量抓不到"挂错桶"**，索引正确性必须按名字回查。
- 验证（GitHub Actions，`cda5c61`）：`ubuntu-22.04` / gcc 11.4.0，默认构建、
  ASan+UBSan、TSan 三种构建 **0 警告**、无 sanitizer 报告；contact-list 单元
  242 + 466 + 20 + **43** 全过，`make check` **50** 项全过；
  全仓单元 1038 → **1081** 项 0 失败；加严警告 23 条全是 `-Wcast-qual`，其余 0。
  `testdata` 字节数未变。
- 性能：`mix64` 的代价在同一进程内交替对照测过，`seed=0` 对非零种子在
  n=64000（约 10 MB）是 33 vs 44 ns/次、n=1000000（约 160 MB）是 221 vs 300 ns/次，
  比值 1.33 / 1.36；对照组（两本都用 `seed=0`）比值 1.007，排除流程偏差。
  但 79 ns 的差值比 `mix64` 的指令数高两个数量级，桶分布与链长也解释不了，
  **原因没查清，因此不写进性能表**，只记在 README 6.7 与待办里。
  测量在 Windows / MSVC 上进行，Linux 侧没有对照。

---

## 2026-11-03

### thread-pool

- 新增 `threadpool_wait_until(pool, deadline)`（1.3.0）：屏障"等到队列空且无人执行"
  这件事从此有上界，等不到返回 `TPOOL_ERR_TIMEOUT`。改的是 1.2.0 已知局限里剩下的
  那条：`threadpool_wait` 完全没有上界，某个任务永久阻塞时，等它的人就永久阻塞。
  `deadline` 与提交侧同约定（`CLOCK_MONOTONIC` 绝对时刻，用 `threadpool_deadline_after`
  构造），`threadpool_wait` 变成 `deadline == NULL` 的同一条实现。
- 语义上最容易用错的一处写进了头文件与 README 10.1：两条路径都返回
  `TPOOL_ERR_TIMEOUT`，含义相反。提交侧超时表示任务**没被接受**、`arg` 可以立刻回收；
  屏障侧超时表示任务**仍在队列里或正在执行、之后一定会做完**，`arg` 的生存期必须覆盖
  到下一次屏障到达。库检测不了"提前 free"，那按 C11 6.2.4p2 是未定义行为。
- 新增 `threadpool_wait_timeouts(pool)`：只统计"屏障等到截止时间"的次数，与提交侧的
  `threadpool_timeouts` 分开。混成一个数字就只能看出"有东西超时了"，看不出是队列被
  堵死还是某个任务跑不完。
- 第二个时钟陷阱：`idle` 现在也参与 `timedwait`，必须与 `space` 一样用
  `pthread_condattr_setclock(CLOCK_MONOTONIC)` 初始化（原本只在 `space` 上做过）。
  两处合成一个 `init_cond_monotonic`。漏掉的表现与 1.2.0 那次完全相同——每次
  `timedwait` 立即返回 `ETIMEDOUT`，状态码照样是 `TIMEOUT`。
- 顺带补一处一直存在的 use-after-free：`destroy` 与屏障等待方在同一把互斥锁上排队时，
  若 `destroy` 先拿到锁，它会看到 `queued/running` 都是 0 就往下走，把还挂在 `idle`
  上的等待方连着条件变量一起销毁并 `free`。加法与 `waiting` 同构——一个 `waiters`
  计数进 `destroy` 的等待条件，屏障方离开时减到 0 并 broadcast 一次 `idle`。
- 驱动新增 `drain` 子命令（`-t/-n/-w/-m`）：先打印超时那一刻的 `completed/queued/running`，
  排空后再打印一次 `completed`。两组快照的差别就是"超时之后任务照样做完了"的直接证据，
  只看最后一个数字看不出来。
- 新增 `tests/stress_waiter_destroy.c`（`make stress`，ASan，300 轮 × 32 个等待方）。
  **这条压力检查不是可选项**：把 `destroy` 条件里的 `waiters` 去掉之后，`make test`
  202 项全过（一次也没撞到），而 `make stress` 立刻报
  `heap-use-after-free`，读点在 `wait_impl`、释放点在 `threadpool_destroy`。
  单个等待方醒来只走三四步，`destroy` 的收尾有十来步，前者几乎总是先跑完；
  单轮 10 次 × 32 个等待方一次都没撞到，300 轮才稳定。所以这条竞态只能由压力检查
  支撑，常规用例支撑不了——README 10.4 与"缺陷注入"两处都写明了这个边界。
- 反向验证两处注入：`idle` 改回默认时钟 → 8 项失败（首条"等满了截止时间（>= 40 ms）
  实际 0"，"排空即返回"变成 `TIMEOUT`，`completed=0 queued=6 running=2`）；
  去掉 `waiters` → 见上。
- 性能（Ryzen 7 5700X）：空闲池上 `wait` 9.9~10.1 ns/次、`wait_until` 9.7~9.9 ns/次
  （差别在噪声内）；"提交 1 个空任务 + 屏障" 5.85~6.01 µs/轮 vs 5.64~8.30 µs/轮，
  一轮的成本由 futex 唤醒决定，带不带截止时间不改变量级。
- 验证（内网 Ubuntu，Linux 6.8.0-138 / gcc 11.4.0）：默认 / ASan+UBSan / TSan
  三种构建 **0 警告**、无 sanitizer 报告；单元 167 → **202**、check 47 → **64**；
  `make stress` 300 轮 × 32 个等待方无报告；全仓单元 1003 → **1038** 项 0 失败；
  加严警告非 `-Wcast-qual` 的 **0 条**（`-Wcast-qual` 全仓 20 → **23** 条，
  多出的 3 条是新查询函数在三个模块里各编一次）；`testdata` 字节数未变。

---

## 2026-11-02

### concurrent-lock

- 驱动新增**池驱动**：`-p` 让 `main.c` 把工作切成任务提交给 `../thread-pool`，
  `-n` 变成任务数、`-b` 是每任务自增次数、`-q` 是队列上限（默认 4096）。
  改的原因不是"多一种跑法"：吞吐公式的分母里除了 `counter_add`，还有"谁在产生并发"。
  线程驱动下线程之间只交汇于计数器，池驱动下每次自增还要过一次全局队列（互斥锁 +
  条件变量）。实测一次任务分派 **633 ns**（`-b 0`，任务体空转），一次原子加约 11 ns，
  两者差 57 倍——所以任务粒度是 1 次自增时，测出来的 98% 是队列，不是计数器。
  这条边界以前只能靠推断，现在有数字。
- 用**有界池 + `threadpool_submit_wait`**，不是无界池：`-b 1` 时任务数可到百万级，
  无界队列会把提交与消费的速度差全变成内存（每个任务节点 24 字节，峰值不可预测）。
  有界队列把内存固定在「容量 × 24 字节」，提交端在满队列上阻塞——那个阻塞本来就是
  流水线的一部分，计进耗时是诚实的。计时窗口从**第一次提交之前**开始，理由与
  线程驱动那条"计时必须在 `pthread_create` 之前"相同：提交是单线程串行做的，
  等提交完再计时会把生产端从分母里拿掉。
- `-q` 单独存在的原因是"背压是否发生"取决于容量与消费速度的相对关系。第一版检查
  用"2 万个任务 + 1 个工作线程、默认容量 4096"，实测背压 **0** 次——两端速度相近，
  队列根本没堆到 4096。**"任务多"不等于"队列会满"**；容量 1 + 单工作线程 +
  每任务 5000 次自增时，提交第 3 个任务必然要等，这才是可推导的场景。
- 输出新增一行 `池统计：submitted=… completed=… backpressure=…`。`submitted` 与
  `completed` 由池自己计数，与驱动层算的 `expected` 是两条独立路径，对上才说明
  既没丢任务也没重复执行；反向验证时这一行直接指出"任务都提交了、只是没执行完"，
  比只看 `final` 少了 9069 次要信息量得多。
- 顺带修一处一直存在的溢出：`expected = threads * per_thread` 没有范围检查，
  `-n` 取大值时是有符号整数溢出（C11 6.5p5 未定义行为），不能指望"溢出成负数
  再比对不相等"。现在线程驱动与池驱动都在解析后先算一次上界，超出直接退出码 2。
- 新增 `tests/check_pool.sh`（`make check`，**42 项**）：四种实现的精确相等、
  池统计与驱动期望的双向核对（含 `-r 2` 的跨轮累加）、背压的两个互补断言
  （任务数 < 容量 → 背压 = 0；容量 1 + 慢任务 → 背压 > 0，实测 49 次）、
  `batch` 的两种极端（0 与单任务 × 1000）、输出契约、八种参数校验、`raw` 只报告
  不断言。`sanitize` 与 `tsan` 目标各加一条池驱动路径（TSan 下只跑 atomic）。
- 反向验证两条注入，都被抓住：`submit_wait` 换成非阻塞的 `submit` → 2 项失败
  （队列满时提交被拒、本轮中止）；删掉 `threadpool_wait` → 8 项失败
  （`completed` 分别停在 464 / 16 / 4646 / 4464，`final` 停在 240980/250000）。
- 接口与版本不动：`counter.h` 一行未改，`COUNTER_VERSION_*` 仍是 1.0.0，
  `libcounter.a` 里没有任何 `threadpool_*` 引用。改的只有驱动、Makefile、
  测试与文档，依赖方向仍是单向（驱动 → 池，库 → 无）。
- 文档：README 新增 3.7（两种驱动方式与"基准测的是什么"）、5.5（池驱动端到端，
  含反向验证）、6.2（驱动方式对结论的影响，两张表）、7.2（第八轮），
  9.6（池驱动下"每线程 n 次"语义消失、分派开销构成测量下限），8 节补一句
  "结论的成立条件与结论本身一样重要"；待办划掉该项，并新增"分派开销与自增
  开销分离应由驱动直接输出一列"。根 README 的模块表与"两个模块接起来"那段同步更新。
- 验证（内网 Ubuntu，Linux 6.8.0-138 / gcc 11.4.0 / Ryzen 7 5700X 16 线程）：
  默认、`sanitize`（ASan+UBSan）、`tsan` 三种构建 **0 警告**、无 sanitizer 报告；
  加严（CI 原始 CFLAGS）8 条且**全是 `-Wcast-qual`**（`counter.c` 2 + `threadpool.c` 6），
  非 `-Wcast-qual` 0 条；全仓加严 20 条，同样全是 `-Wcast-qual`
  （多出的 6 条来自 `threadpool.c` 被第三个模块编译一次）。单元 68 项（不变）、
  全仓单元 **1003 项** 0 失败；`make check` 42 项全过，全仓 check 42 / 43 / 47 / 28
  全过；`testdata` 字节数未变。
- 性能（8 工作线程，总自增 2^20，3 轮平均）：`-b 0/1/8/64/512` 对应
  663.70 / 684.69 / 89.00 / 13.79 / 11.60 ms，吞吐 0 / 1.53 / 11.78 / 76.04 / 90.39 Mops/s。
  `-b 1` 时五种实现落在 664.70 ~ 680.25 ms（极差 2.3%，噪声量级，`mutex` 还排第一），
  而线程驱动下 `atomic` 是 `mutex` 的 3.2 倍、`spin` 的 8.2 倍；`-b 512` 时
  90.39 Mops/s 与线程驱动的 88.59 Mops/s 相差 2%（只能说没有数量级差别，
  不能说池驱动更快）。`raw` 的丢失比例从线程驱动的 87.3% 降到 `-b 1` 的 1.3%：
  任务被队列串行化，同时重叠的读-改-写变少——**丢多少是并发程度的函数，不是实现的常数**。

---

## 2026-11-01

### thread-pool

- 新增带截止时间的阻塞提交（1.2.0）：`threadpool_submit_wait_until(pool, fn, arg, deadline)`
  在队列满时等到 `deadline` 这个 `CLOCK_MONOTONIC` **绝对时刻**，到点返回新状态码
  `TPOOL_ERR_TIMEOUT`，任务不被接受、`arg` 仍归调用方。配套
  `threadpool_deadline_after(&ts, ms)`（构造时刻）与 `threadpool_timeouts(pool)`
  （放弃次数）。改的原因：1.1.0 的阻塞提交没有上界，消费端被一个永久阻塞的任务卡住时
  提交方永远回不来，而容量与任务耗时只能给期望值、不构成上界。
- 接口取绝对时刻而不是相对时长：`pthread_cond_wait` / `timedwait` 必须在循环里反复调用
  （虚假唤醒、被 `destroy` 的 broadcast 唤醒都会返回），相对时长若在每次返回后重新换算，
  等待总长就变成"唤醒次数 × 时长"，没有上界——压力小时完全看不出来。
- `space` 条件变量改用 `pthread_condattr_setclock(&attr, CLOCK_MONOTONIC)` 初始化。
  `pthread_cond_timedwait` 按"条件变量自身的时钟"解释截止时间，而该时钟默认是
  `CLOCK_REALTIME`（POSIX `pthread_condattr_getclock` 默认值）；两边不一致时
  monotonic 的数值（开机时长）被当成 1970 年的时间点，每次调用都立即 `ETIMEDOUT`。
  初始化失败时 `threadpool_create` 返回 `TPOOL_ERR_SYSTEM`，不降级成"默认时钟继续跑"——
  那样 `create` 成功而 `submit_wait_until` 每次都立刻超时，两者自相矛盾。
- 拿到 `ETIMEDOUT` 之后必须重查条件再放弃：超时与"工作线程恰好腾出空位"可以同时发生，
  直接返回会偶发白丢一次本来能成功的提交。`closed` 优先于 `timeout`（池已停机比
  "这次没等到"更根本，且任务绝不能入队，否则就是"静默丢工作"）。工作线程仍然不在
  满队列上等待，与有没有截止时间无关——那是消除循环等待，不是"最多等多久"。
- 两条阻塞路径合并成 `submit_wait_impl`（`deadline == NULL` 即 1.1.0 的行为），
  避免两处"必须重查条件"的逻辑分叉；`threadpool_submit_wait` 的签名与语义不变，
  句柄仍不透明，因此**没有 ABI 破坏**，`TPOOL_ERR_TIMEOUT` 位于枚举末尾、旧值不变。
- 驱动新增 `timeout` 子命令（`-c 队列上限 -w 占住线程毫秒 -m 超时毫秒`）：先提交一个
  忙等 `-w` 的任务占住唯一的工作线程，把队列填满，再用 `-m` 的截止时间提交第三个任务。
  要求 `-m < -w`，于是"截止时间之前腾不出空位"是 FIFO 保证的事实而不是概率事件；
  输出同时给出 `timeouts=`、`backpressure=` 与"排空后 completed=3，超时的任务从未执行"。
- 测试 109 → **167** 项，`make check` 30 → **47** 项。新增 7 组用例：时刻构造
  （NULL / 负数 / 1500 ms 的 `tv_nsec` 进位 / 与 `clock_gettime` 的区间对照）、
  参数校验、空队列不等待、满队列等满 55 ms 以上才超时、过去时刻立即超时（< 50 ms）、
  超时之后池仍可用且重新提交只执行一次、工作线程 0.001 ms 返回 `FULL`、
  `destroy` 在 5 s 截止时间之前唤醒提交方并返回 `CLOSED`（实测等 1.1 ms）。
- 测试里的截止时间用本地 `deadline_in()` 构造，不调被测的 `threadpool_deadline_after`：
  辅助函数若把时钟写错，用它自己造输入去测它自己，两边错在同一处、测试一路通过。
- 反向验证四处缺陷注入，全部被抓住：① `space` 用默认时钟 → 5 项失败，首条是
  "确实等到了截止时间（>= 55 ms）实际 0"；② 醒来后不看 `closed` → 4 项失败
  （`CLOSED` 变 `ok`，被拒绝的任务居然执行了）；③ 删掉 `timeouts++` → 2 项失败；
  ④ `deadline_after` 改用 `CLOCK_REALTIME` → 3 项区间断言全灭，命令行表现为"永不超时"
  （原本 30 ms 该超时的调用等到 100 ms 后返回成功）。①④ 说明状态码和耗时都抓不住
  时钟错配，只有"等待时长"这个观察量能，因此 `check_cli.sh` 也从输出里取出毫秒数、
  要求落在 20 ~ 500 ms。
- 基准加第 5 组（同一套负载分别用 `submit_wait` 与 `submit_wait_until`，截止时间每次
  重算到 300 s 之后）：三次运行里带截止时间的那一行都更慢，差 5.2 ~ 17.0 ms
  （0.7% ~ 2.4%，折合每次提交 25 ~ 85 ns），与 `clock_gettime` + 一次超时判断的量级相符；
  但同模式运行间波动 1.5%、两行的背压次数本来就不同，只能得出"没有数量级差别"。
- 顺带修一个从 1.1.0 起就存在的基准缺陷：`bench_backlog` 在 `fork` 之前没有
  `fflush(stdout)`，stdout 接管道时是全缓冲，子进程继承父进程缓冲区的副本，
  `_exit` 前的一次 `fflush` 把"父进程已打印的内容 + 自己那一行"一起写出去——
  子进程有几个就重复几次。实测修复前 95 行、表头与前三组各出现 4 次，修复后 31 行、
  各 1 次，每行都合法、不报任何错。改成三行表格后才显形。
  接终端时是行缓冲，不会复现，只有重定向到文件或管道时出现。
- 验证（内网 Ubuntu，Linux 6.8.0-138 / gcc 11.4.0，Ryzen 7 5700X 8 核 16 线程）：
  默认构建、加严警告（`-Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow`）、
  ASan + UBSan + LSan、TSan 四种构建 **0 警告**，sanitizer 无报告；thread-pool
  `make test` **167 项** 0 失败、`make check` **47 项**全过（含 ASan 版与 TSan 版各跑一遍）；
  全仓单元 **945 → 1003 项** 0 失败（68 + 242 + 466 + 20 + 167 + 40），
  `make check` 全绿（43 / 47 / 6 + 28）；加严构建里非 `-Wcast-qual` 的警告 0 条，
  `-Wcast-qual` 全仓 14 条 = `threadpool.c` 的 6 处转型 × 编译两次（本模块一次、
  `word-count` 的驱动依赖一次）+ `concurrent-lock` 的 2 条；新增的
  `threadpool_timeouts` 带来第 6 处，按 C11 6.7.3p6 良定义，见模块待办；
  `testdata` 字节数未变。
- 文档：模块 README 新增设计要点 9（六个子节，含两处时钟陷阱的实测现象）、
  性能新增"带截止时间的提交贵多少"、实现记录新增 1.2.0 两节（含基准缺陷）、
  已知局限把"阻塞提交没有超时"换成四条更具体的限制（调用方给错时刻、精度是
  "至少等到"、超时后不重试、不做优先级）、待办划掉该项并补上 `wait_until`；
  根 README 模块表同步项数与描述。

---

## 2026-10-31

### contact-list

- 新增 `tests/test_save_fail.c`（`make test-save-fail`，20 项检查），补上"保存失败"
  这条一直只有实现代码支撑、没有测试的路径。README 9.3 从第一轮就写着"临时文件 +
  `rename`，失败时目标文件保持原样"，但在此之前的全部 708 项检查里没有一项走过写失败，
  这句话和一句错话在仓库里长得完全一样。**实现代码一行未改**，所以版本号不动（仍 1.3.0）。
- 三种制造失败的手段，都不需要 root：① `chmod 0500` 让目标目录不可写；
  ② `RLIMIT_FSIZE` 限死单文件大小，模拟磁盘满（POSIX.1-2017 `write()`：超出软限制返回
  -1、`errno = EFBIG`，并发 `SIGXFSZ`）；③ 把目标路径造成目录，让 `rename` 返回
  `EISDIR`（POSIX.1-2017 `rename()` 的 `[EISDIR]`）。
- 每个场景核对四件事，不只核对返回码：返回码落进契约允许的集合、`errno` 保留真正的
  失败点、目标文件的**内容 / 大小 / `inode`** 都没变、目录里不留 `*.tmp`。
  `inode` 这一条比"内容相等"强：内容相等也可能是"先截断再写回同样的字节"，
  而 tmp + `rename` 的实现失败时必须根本没碰目标。
- 两个实现细节值得记下来。① `SIGXFSZ` 的默认动作是 `Term`（`signal.h`），不先改成
  `SIG_IGN` 的话测试进程在第一次 `write` 就被杀掉，现象是"测试崩了"而不是"断言失败"。
  ② stdio 默认全缓冲（`BUFSIZ`，glibc 通常 4096），20 条约 600 字节全在缓冲区里，
  `fprintf` 一路返回成功，真正的 `write` 只发生在 `fclose`，所以返回码是
  `CONTACTS_ERR_CLOSE` 而不是 `WRITE`；断言因此写成"两者之一"并打印实际值，
  不把某种缓冲策略写进契约。
- 一个不在预期内的收获：**目录的写权限位管的是"建立或删除目录项"，不是"改写已有
  文件的内容"**。所以 0500 目录里已存在的 `book.txt` 仍然可写，真正失败的是
  `fopen("book.txt.tmp", "w")`。这条也正是 3.6 里"原子写要求目录可写、不只是文件可写"
  的原因。反向验证时把实现改成直接写目标文件，这一场景**返回了成功**并把目标截成
  0 字节——说明这条用例检验的不是"权限位生效"，而是"实现确实没有碰目标文件"。
- 反向验证两条缺陷，都被抓住：删掉失败后的 `remove(tmp)` → `磁盘满：不留 .tmp`
  与 `目标是目录：不留 .tmp` 共 2 项失败；把 tmp + `rename` 换成直接写目标 →
  7 项失败（`只读目录：返回 CONTACTS_ERR_OPEN` 实际 `success`、
  `只读目录：目标文件逐字节不变` 实际 0、`磁盘满：目标大小不变` 实际 0、
  `成功路径：inode 已更换` 实际 0 等）。
- `tests/check_cli.sh` 增加 5 项（38 → **43**）：保存到不存在的目录、保存到只读目录的
  退出码与 `cannot open file` 提示、失败后目标文件未改动、失败后不留 `.tmp`。
  以 root 运行时这一组显式打印 `skip`，不静默少跑。
- 文档：README 新增 5.6（保存失败注入，含三种手段的依据表与三次反向验证的观察）、
  7.6（第六轮：只补证据不改实现），原 5.6/5.7 顺延为 5.7/5.8；9.3 把"保存是安全的"
  拆成三条可核对的具体含义，并写出两条落在测试之外的限制（`remove(tmp)` 自身失败、
  父目录必须可写）；待办里划掉该项。
- 验证（内网 Ubuntu 恢复可用，Linux 6.8.0-138 / gcc 11.4.0，本轮没走 CI）：
  默认构建、加严警告（`-Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow`）、
  ASan + UBSan 三种构建都是 **0 警告**、无 sanitizer 报告；contact-list
  `make test` **728 项**（242 + 466 + 20）0 失败，`make check` **43 项**全过；
  全仓单元 **925 → 945 项** 0 失败（68 + 242 + 466 + 20 + 109 + 40），
  `make check` 全绿（43 / 30 / 6 + 28）；`testdata` 三份文件字节数与 `HEAD` 一致。
- 推上去之后 main 上的 CI（`ubuntu-22.04`）也跑了同一套：`result: success`，
  默认 / ASan+UBSan / TSan 三种构建 0 警告，加严警告 12 条全部是 `-Wcast-qual`
  （不判定，其余 0 条），单元 945 项 0 失败。报告是 `ci-reports` 分支上的
  `70f51dd….txt`，不带凭据也能读。

---

## 2026-10-30

### contact-list

- 按姓名排序，1.3.0。新增 `contacts_order(book, out, cap)` 与命令行 `list --sort`，
  头文件只多一个函数、结构体没动，因此 ABI 兼容。排序键取姓名的**字节序**
  （C11 7.24.4.4：`strcmp` 把字节当 `unsigned char` 比较），不跟随 `LC_COLLATE`。
- 数组由调用方给，模块只填指针。反过来的两种写法都有代价：返回 `malloc` 出来的数组
  要把释放责任推给调用方，还得再导出一个释放函数，否则调用方无从知道该用什么释放；
  模块内部临时分配则给"取指针数组"这件事新增一条 `NOMEM` 路径，且失败点离使用点很远。
  现在的形状下分配失败留在驱动层，它可以只报错而不动书里的数据。
- 比较函数在姓名之后按电话二级比较，使比较成为**全序**。姓名是主键（`contacts_add`
  查重），正常数据走不到第二级；但 `qsort` 不保证相等元素的相对顺序，
  一旦不变量被破坏、没有兜底键，同样的输入会给出不同顺序，"排序结果"就无法断言。
- 收集指针时上界写 `book->count` 而不是"一直沿 `next` 走"。`cap` 只保证不小于
  `count`，链比 `count` 长时照 `next` 走会写出数组边界（C11 6.5.6p8 的未定义行为）。
  按上界截断后再核对长度，把"内部不变量被破坏"暴露成 `CONTACTS_ERR_PARAM`，
  而不是把一个残缺数组交给后续的 `qsort` 与调用方。
- 测试 209 → **242 项**（+33），`make check` 30 → **38 项**（+8），`bench` 加 `order` 一列。
  排序用例里最要紧的不是"三条能排对"，而是两条容易漏的：
  ① `007` < `Zoe` < `alice` < `张三`，最后一环钉死"按 `unsigned char` 比较"——
  把字节读成 `signed char` 的实现会让 `0xE5` 变成负数，`张三` 排到最前，
  而纯 ASCII 数据上这个错误永远暴露不出来；② 命令行用 `sort(1)` 当对照物
  （`LC_ALL=C sort` 与 `list --sort` 输出逐字节相同），避免"自己再实现一遍排序
  来验证自己的排序"——两边错得一样时测试照样通过。
- 实测（`make bench`，同镜像的两次 CI 运行）：n = 64000 时 `order` 一次 4.8 ms、
  一次 2.4 ms，`build` 分别是 15.2 与 7.1 ms——同一份代码在共享型运行器上差一倍，
  所以只报比值：`order ÷ find` 是 5.2 万次与 4.7 万次查找，`order ÷ save` 是 0.6 与 0.5
  （排一遍比写一遍文件便宜），4 倍输入对应 4.0 ~ 4.4 倍耗时（n log n 的理论值是 4.6 倍）。
  绝对值唯一可信的是内存：n 个指针，8 字节/条，64000 条 500 KiB，临时分配。
  README 6.6 把两次运行并列写出，并说明跨运行比耗时没有意义。

### CI

- 报告里的基准从 `tail -80` 改成完整日志。根 Makefile 按模块顺序跑 `bench`，
  concurrent-lock 与 contact-list 的表格在开头，`tail` 只留得住最后两个模块——
  也就是说 2026-10-29 起那两次运行，前两个模块的基准根本没进报告，而报告本身是"成功"的。
  今天要用 `order` 这一列才发现。缺数据不报错，比没有报告更难察觉。

### 测试与验证

- 内网 Ubuntu 仍不可达：`ssh Ubuntu` 三次都是 `Connection closed by 192.168.31.191 port 22`
  （TCP 能连上、握手前被断），与 10-28 的"没有路由"不是同一种表现。验证继续走 GitHub Actions。
- 本机先做了一次预检：用 MSVC（VS2019 14.29）以 `/W4 /std:c11 /utf-8` 单独编译
  `contacts.c`、`main.c`、`test_contacts.c`，并把 `contacts.c` 编进一个临时夹具跑通排序逻辑。
  这只证明"语法与逻辑在 Windows 上也成立"，不代表 Linux 上的验证结果——
  权威结论来自 CI。
- CI 结论（`ubuntu-22.04` / gcc 11.4.0）：默认构建、ASan+UBSan、TSan 三种构建
  **0 条警告**；加严警告构建 12 条、全部是 `-Wcast-qual`（不判定，其余 0 条）；
  全仓单元测试 **925 项 0 失败**（68 + 242 + 466 + 109 + 40），
  `make check` 全绿（contact-list 38、thread-pool 30、word-count 28 + 6），
  sanitizer 无报告。`testdata` 三份文件的字节数未变。

---

## 2026-10-29

### thread-pool

- 有界队列与提交背压，1.1.0（代码在 10-28 写完，本节记录 10-29 的验证结果）。
  1.0.0 只有无界队列：提交速度持续高于消费速度时，队列与任务节点线性增长，
  最后在某一次 `submit` 里以 `malloc` 失败收场，调用方没有回退路径。
  新增 `threadpool_create_bounded` / `threadpool_submit_wait` /
  `threadpool_capacity` / `threadpool_backpressure` 与状态码 `TPOOL_ERR_FULL`
  （枚举末尾，旧值不变；句柄不透明，无 ABI 破坏）。结构上加第三个条件变量
  `space`、`max_queued` / `waiting` / `backpressure` 三个字段。
- 两处不改就会出错的细节：`destroy` 必须等 `waiting` 归零才释放池，
  否则被唤醒的提交方还持着已释放的互斥量（C11 6.2.4p2，对象生存期已结束）；
  `submit_wait` 醒来必须重查 `closed`，漏掉即把任务塞进停机中的池，
  提交方拿到 `OK` 而任务永不执行。工作线程调用 `submit_wait` 时满队列直接
  `FULL`，不等待空位——取任务的只有工作线程，都去等空位就没人消费，必然死锁。
- 驱动层加 `bounded` 子命令（`-c 容量`，阻塞提交，输出 `capacity=` /
  `backpressure=`）；`check_cli.sh` 加 8 项；`bench` 加第 4 组，
  `fork` 两个子进程分别跑无界与容量 64（`ru_maxrss` 是进程级高水位，
  同一进程内连跑两组，第二个数一定包含第一个的峰值）。
- 测试 54 → **109 项**（新增 6 组用例：参数与容量、满即失败、阻塞提交、
  工作线程不等待、4×500 生产者采样队列深度、destroy 唤醒阻塞提交方）。
  用例通过"闸门"构造"队列此刻恰好处在满/非满"这个事实，不靠 `sleep` 猜时序；
  闸门自带超时，实现有缺陷时报 FAIL 而不是把 `make test` 挂死。
- 实测（4 vCPU CI 运行器，`make bench` 第 4 组，1 个工作线程，每任务忙等 3 µs，
  提交 20 万）：无界 8.5 ~ 9.9 ms、队列深度峰值 197008 ~ 197540、RSS 6964 ~ 7092 KiB；
  容量 64 时 852 ~ 887 ms、深度硬性 64、背压 101409 ~ 107864 次、RSS 1204 KiB
  （内存省 5.8 倍，代价是提交端被串行化）。

### 测试与验证（thread-pool 的验证通道换成 CI）

- 10-28 写完之后内网 Ubuntu 连不上（本机换了网段），本机也没有任何 Linux 工具链，
  于是把验证搬到 GitHub Actions：`ubuntu-22.04`、gcc 11.4.0，与各模块 README
  记录的编译器同版本。选这个镜像的理由写进 workflow 文件头：换到 24.04（gcc 13）
  会引入新警告，已经写进文档的"0 条警告"就不再成立于同一前提。
- 第一次真跑抓到 11 项断言失败，**全部在测试代码里，实现一行没改**：
  闸门用 `clock_gettime(CLOCK_MONOTONIC)` 构造截止时间，而
  `pthread_cond_timedwait` 按条件变量自身的时钟解释它，默认是 `CLOCK_REALTIME`
  （POSIX `pthread_condattr_getclock` 的默认值）。monotonic 的值是"开机以来的
  时长"，当成 1970 年的时间点必然已经过去，`timedwait` 立刻返回 `ETIMEDOUT`——
  闸门从不阻塞，退化成空操作，于是"满队列"被瞬间排空、"背压计数"恒为 0。
  修法：`pthread_condattr_setclock(CLOCK_MONOTONIC)`，并让闸门记录 `timed_out`，
  在"闸门本应按住"的用例里断言它没被兜底超时放开（这条断言即回归检查）。
- TSan 报的一处 data race 也在测试里：`workerprobe.status` 由工作线程写、
  主线程在 `sleep_ms(50)` 之后读。`sleep` 不建立 happens-before，
  两条访问仍构成数据竞争（C11 5.1.2.4p25 的"冲突"定义不看实际是否交叠）。
  改为工作线程 release 存储 `done`、主线程 acquire 读等待它。
- 流水线本身也有一个缺陷：`make test 2>&1 | tee log` 的退出状态取管道最后一段
  （`tee`，恒为 0），不加 `set -o pipefail` 时测试失败而步骤报绿。第一轮的
  11 项失败因此只体现在报告文字里、没有体现在运行结论上。

### CI

- 新增 `.github/workflows/ci.yml`：默认构建、单元测试、`check`、ASan+UBSan、
  TSan、`bench`、加严警告构建，零警告与 sanitizer 干净作为硬条件；
  `SKIP=mysql-client`（需要客户端头文件与活的服务器，`check-live` / `check-scale`
  依赖真实数据库）。同一分支的新 push 取消旧运行。
- 汇总写到 `ci-reports` 分支（每次提交一个文件）。原因：Actions 日志读取要凭据，
  仓库内容不用，报告落在仓库里才是任何人都能查的构建记录；
  代码分支的 diff 也因此不被机器产物污染。失败时把日志尾部一并写进汇总，
  否则"失败"这个事实只能靠人猜。
- `-Wcast-qual` 单独计数、不判定失败：`const` 查询函数要给同步原语加锁，
  而 `pthread_mutex_lock` 的形参非 `const`；按 C11 6.7.3p6，只要对象本身不是
  `const` 限定的，通过转型丢弃 `const` 再修改它是良定义的（`counter` 与
  `threadpool` 都由 `create` 分配、调用方持有非 const 句柄）。
  彻底消掉要把同步原语移出对象（C 没有 `mutable`），已记入两个模块的待办。
- 统计口径踩过一个坑：想数"-Wcast-qual 有几条"不能 `grep -c 'Wcast-qual'`，
  make 回显的编译命令里也含这个旗标，实测数出 25 条而告警总数只有 12 条。
  只数"告警行里的 `-Wcast-qual`"才对。

### 根 Makefile

- 补 `tsan` 转发目标：此前只有单个模块定义了 `tsan`，根入口没有，
  于是 `concurrent-lock` 从没在 TSan 下构建过。加上之后第一次构建就报两处
  `-Wunused-function`——raw 施加例故意制造数据竞争，TSan 构建用
  `-DCOUNTER_TEST_SKIP_RAW` 把它从 `main` 里关掉，但只关了调用点，
  没关 `static` 函数的定义（`test_raw_demonstrates_loss`、`report_value`）。
  把定义纳入同一个条件编译块，两种构建都干净。

### 全仓验证（CI，2026-10-29，ubuntu-22.04 / gcc 11.4.0）

- 默认构建 0 警告；加严警告（追加 `-Wpedantic -Wundef -Wvla -Wformat=2
  -Wshadow -Wstrict-prototypes -Wmissing-prototypes`）0 条，
  另有 12 条 `-Wcast-qual` 记录在案、不参与判定。
- `make test` 全仓 **892 项 0 失败**：concurrent-lock 68、contact-list 209 + 注入 466、
  thread-pool 109、word-count 40。mysql-client 被 `SKIP` 排除，其 119 项不在其中。
- `make check`：contact-list 30 项、thread-pool 30 项、word-count 的两个脚本
  （`wc` 对照 6 项、并行与顺序 28 项比对）全部一致。
- `make sanitize`：0 警告，同一套 892 项全过，无 ASan / UBSan / LSan 报告。
- `make tsan`：0 警告，concurrent-lock 67 项（raw 用例按设计关闭）、
  thread-pool 109 项、word-count 40 项，无 data race 报告。
- `src/*/testdata/*` 未改动：本次 diff 里没有任何 testdata 路径，字节数仍是原值。

## 2026-10-27

### contact-list

- 删除时按装载因子收缩桶表：装载因子低于 1/4 时桶数减半，删空时整块释放桶数组。
  1.1.0 只涨不缩，装过十万条再删到十条仍占 128K 个桶（1 MiB）。1.2.0 实测
  n = 64000 删到 1024 条，桶数 65536 → 4096 → 2048（第一轮抖动再减一档），
  堆占用 10532 KiB → 212 KiB。
- 收缩与扩容共用同一个 `index_rehash`：换一张表、按新桶数重算每个节点的下标，
  只改 `hash_next` 不动 `prev` / `next`。因此收缩不影响遍历顺序，`save` 写出的
  文件与收缩前逐字节相同（单元测试断言行数与首行）。
- 阈值取 1/4 而不是 1/2：让收缩与扩容都把表留在"半满"，两个方向各 2 倍余量。
  理由与过程写进 README 3.11——第一版理由抄的是教科书上的"1/2 会抖动"，
  写完测试一量发现抖动并不发生（扩容判据是"插入后条数 > 桶数"，减半后
  `count <= nbuckets - 1`，要连插两条才再翻倍，2000 轮删加只有 1 次重分配）。
  1/2 真正的问题是收缩后装载因子约 1.0、表是满的，刚还回去的内存立刻处在
  "下一条记录就要拿回来"的状态；取 1/4 后收缩落在 0.5。
- `index_shrink` 用 `while` 而不是 `if`：收缩分配连续失败会积压，
  桶表 1024、count 降到 127 时，一次删除要连减两档（1024 → 512 → 256）。
  分配失败按降级处理（删除已经完成，返回 `NOMEM` 等于谎报"没删掉"），
  与扩容失败同一套理由。
- `contact_book` 与 `contacts_index_stats` 各加一个 `rehashes`（桶表重分配累计次数）。
  起因是验证"阈值附近反复增删会不会反复重建"时，测试里 `--wrap=calloc` 数不准：
  `-O2` 下 GCC 把 `malloc(n)` 紧跟 `memset(p, 0, n)` 合并成 `calloc(1, n)`
  （两者可观察行为相同，变换合法），而 `contacts_add` 正好是"分配节点 + 全零"，
  于是节点分配也进了计数，每轮恒为 1。计数器放进模块里才是确定值。
- 驱动层新增 `stats` 子命令，输出 `count / buckets / entries / used / max_chain /
  rehashes / load`（每行一个 `key: value`，便于脚本取单字段）。它让"桶数随删除收缩"
  在命令行上可直接观察，端到端测试因此能断言桶数而不必靠耗时反推。
- 版本 1.2.0，ABI 与 1.1.0 不兼容：`contact_book` 与 `contacts_index_stats`
  末尾各多一个 `size_t`（`contact` 未变）。`contact_book` 由调用方在栈上分配，
  库与调用方必须一起重编。
- 测试：`test_contacts` 新增收缩一节（174 → 209 项）——1/4 处不收缩、255 条时减半、
  一路减到下限 16、删空后 `buckets` 归 0、删空后再插入重建索引、收缩后遍历顺序仍是
  插入顺序、收缩后保存的文件行数与首行不变、累计重分配次数 7（建表 1 + 扩容 6）
  与 13（再收缩 6 次）。`test_alloc` 新增三组（410 → 466 项）：收缩分配失败只降级
  且不计入 `rehashes`、下一次删除重试成功、连续失败后的积压连减两档、
  边界处 2000 轮增删只重分配 1 次且装载因子回到 0.5。`check_cli.sh` 新增 9 项
  （21 → 30）：`stats` 与 `count` 一致、空表 `load` 为 `n/a`、批量载入 20 条时
  32 个桶、删到 3 条时回到下限 16。
- 验证（Ubuntu 22.04 / gcc 11.4.0 / Linux 6.8）：默认构建 0 警告；
  追加 `-Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow` 0 警告；
  `make sanitize`（ASan + UBSan，含注入测试）无报告；单元 209 + 注入 466 + CLI 30 全过；
  全仓 `make test` 68 + 209 + 466 + 99 + 20 + 54 + 40 = **956 项** 0 失败；
  全仓 `make check` 退出码 0（contact-list 30、mysql-client 41、thread-pool 19）。
- 反向验证：收缩阈值改 1/2 → 单元 3 项、注入 9 项 FAIL，其中
  `抖动后装载因子回到 0.5` 实际 0、`抖动起点桶数为 1024` 实际 512；
  `while` 改 `if` → `一次删除连减两档到 256` 实际 512、`连减两档计入两次重分配` 实际 1；
  判据 `<` 改 `<=` → `装载因子 1/4 时不收缩` 实际 512（期望 1024）。三条全部被抓住。
- 实测（`make bench` 末尾新增收缩一段，n = 64000）：删到 1024 条耗时 5.1 ms
  （62976 次删除，单次 0.08 µs）；随后 10 万轮"删一条加一条"12.2 ms，
  `rehashes` 增量 1。testdata 字节数仍是 158 / 160 / 58，未动。

---

## 2026-10-26

### contact-list

- 加入哈希索引：`contact_book` 多一个桶数组，`contact` 多一个桶链指针，
  `contacts_find` / 查重 / `contacts_remove` 从 O(n) 变成 O(1) 均摊，
  因此 `build` 与 `load` 从 O(n²) 回到 O(n)。接口语义不变（只新增一个诊断函数），
  1.1.0 的 ABI 与 1.0.0 不兼容：`contact` 从 136 字节变成 152 字节，库与调用方必须一起重编。
  动机是 9.1 与 9.2 两条已知局限已经与本模块的用途冲突——六万四千条时单次查找
  132 µs、载入 5.4 s，任何批量导入都不可用，而这已经不是常数问题。
- 选分离链接而不是开放寻址：删除时只改两个指针，与链表删除同构，不需要墓碑或搬移。
  桶数取 2 的幂，用 `nbuckets - 1` 掩码代替取模（运行期除数无法被编译器优化成乘法）。
  哈希用 FNV-1a：逐字节、乘数为奇数（`0x100000001b3`，低字节 `0xb3`；
  乘数为偶数会逐步清零低位熵，用低位取下标就会退化）、不带随机种子以便结果可复现。
- 装载因子超过 1.0 时桶数翻倍。**扩容分配失败只降级不失败**（旧表继续用，结果仍然正确，
  只是链更长）；**首次建索引失败必须返回 `NOMEM`**（否则等于把 O(n²) 悄悄还给调用方）。
  重挂桶链只改 `hash_next`，不动 `prev` / `next`——否则遍历顺序不再等于插入顺序，
  `save` 写出的文件会跟着变，破坏 3.3 的文件契约。
- 删除用二级指针拆链：`link` 指向"存放该节点指针的位置"，链首与链中间共用一段代码。
  分配顺序改为"先索引、后节点"，使节点分配失败时桶表只是一张空表，仍然自洽。
- 修掉一处被索引放大的缺陷：`contacts_load` 原来把 `contacts_add` 的 `NOMEM`
  与"坏行"归进同一个分支，内存耗尽时剩余所有行都被计成 `skipped` 并返回 `CONTACTS_OK`。
  改为立即中止并返回 `NOMEM`，`loaded` 是中止前的真实条数、`skipped` 保持 0。
- 新增诊断接口 `contacts_index_get`（桶数 / entries / 非空桶 / 最长链）。
  索引是内部实现，但这个接口让"两份结构是否一致""哈希分布是否合理"变成可断言的事实，
  而不是靠"跑得快所以大概对"。
- 新增 `tests/test_alloc.c`（410 项）与 `make test-alloc`：用 `-Wl,--wrap=malloc`
  与 `--wrap=calloc` 做分配失败注入，逐分配点核对六项不变量（`count`、遍历长度、
  索引 `entries`、已插入姓名全部可查、电话正确、未插入姓名不可查）。
  边界写清楚：`--wrap` 只重定向未定义引用，libc 内部（如 `fopen` 的 stdio 缓冲区）
  不受影响，注入的正是模块自己的分配。
- `tests/test_contacts.c` 增加索引用例（38 项，总数 136 → 174）：桶数增长点
  （16 条仍为 16 桶、第 17 条扩到 32）、两千条的 entries/count/遍历长度三者一致、
  装载因子 ≤ 1.0、最长链 ≤ 20、非空桶 > 50%、倒序删除一半后保留项全在、删除项全消、
  重名被拒后 entries 与 count 不变、全删后无残留命中。删除用例按倒序进行，
  因为桶链是头插：倒序删先删链首，正序删先删链尾，拆链写错通常只错一种。
- 文档：README 新增 2.8（诊断）、3.10（索引的全部取舍）、5.5（注入）、5.6（反向验证）、
  6.2（索引形态）、6.4（为什么仍要保留链表）；6.1 / 6.3 / 9.1 / 9.2 / 9.9 重写；
  新增 9.7（不随机化导致的哈希洪泛，给 28C3 / SipHash 的依据）、9.8（删除不收缩）。
  头文件同步接口契约与版本注释。
- 验证（Ubuntu 22.04 / gcc 11.4.0 / Linux 6.8）：
  默认构建 0 警告；追加 `-Wpedantic -Wcast-qual -Wundef -Wvla -Wformat=2 -Wshadow`
  0 警告（`-Wcast-qual` 抓到过一处把 `const contact *` 强转回非 const 的写法，已改成非 const 迭代）；
  `make sanitize`（ASan + UBSan，含注入测试）0 报告；单元 174 + 注入 410 + CLI 21 全过；
  全仓 `make test` 68 + 174 + 410 + 119 + 54 + 40 = **865 项** 0 失败。
- 反向验证（证明测试抓得住错）：只挂链表不挂桶链 → 大量 FAIL；
  删除不拆桶链 → 普通构建 `double free or corruption`、ASan 报 `heap-use-after-free`
  （栈顶 `__interceptor_strcmp`）；哈希恒返回 0 → `最长链不超过 20` 与 `非空桶超过一半` 失败；
  扩容不重挂 → `entries 等于 count` 实际 976（期望 2000）。四条全部被抓住。
- 实测（同一台机器同一次会话，`make bench`）：n = 64000 时
  `build` 5019.7 → 10.7 ms（469×）、`find`（2n 次）16868.8 → 8.4 ms（2008×）、
  `load` 5358.9 → 11.2 ms（478×）；`save` 8.1 → 4.7 ms 属于页缓存噪声，作为对照组。
  单次 `find` 132 µs → 65 ns。索引形态：65536 桶、装载因子 0.98、最长链 7、
  非空桶 56%、堆占用 10016 KiB（160 B/条，与 152 字节节点 + 8.2 字节桶表的算术一致）。
  testdata 字节数仍是 158 / 160 / 58，未动。

---

## 2026-10-25

### mysql-client

- `mc_file_write` 覆盖已有文件时保留它原有的 `0777` 权限位。缺陷是
  `rename(2)` 换的是目录项指向的 inode：新 inode 由 `fopen(tmp, "wb")` 按
  `0666 & ~umask` 创建，与目标文件原来的权限无关。实测（umask 002）
  一个 `0600` 的文件被覆盖一次就变成 `0664`——原本只有所有者能读的导出内容，
  同组用户从此也能读，而函数返回 `MC_OK`、字节数也完全正确。
  这类偏差在功能测试里看不出来，只能靠 `stat` 发现。
- 修法：写入之前先 `stat(path)` 记下目标已有的权限位，`fchmod(fileno(fp), mode)`
  之后再写数据，最后 `rename` 覆盖。三处顺序都有理由，写进 README 3.14：
  `stat` 必须在 `rename` 之前（之后原 inode 已摘掉，没有来源）；
  `fchmod` 放在 `fwrite` 之前（刚创建的临时文件是空的，没有内容可泄露，
  否则会有一段"内容已落盘、权限还是 `0664`"的窗口）；
  只复制 `0777` 三段而不带 `setuid` / `setgid`——这两个位的语义是
  "执行时以文件所有者（或所属组）的身份运行"（`execve(2)`），
  而这里写进去的是一份全新的、未经审查的内容；内核在 `write(2)` 写已有文件时
  会清掉 setuid 位，但换的是新 inode，内核不会替调用方清。
- `fchmod` 失败时按 `MC_ERR_FILE_WRITE` 放弃这次写入，不继续写出一份权限
  对不上预期的文件后再返回 `MC_OK`。
- 顺带记录了一个此前没写下来的行为：`rename` 只看目录写权限、不看目标文件写权限，
  因此目标是 `0444` 时覆盖**仍然成功**（`fopen(path, "wb")` 会 `EACCES`）。
  既然"覆盖成功"，权限位就更必须保持。
- 新增 `tests/test_pure.c` 的"覆盖写的权限位"一节，37 项：`0600` / `0640` /
  `0444` / `0755` 四种起点各覆盖一次并 `stat` 核对，`04755` 一组验 setuid 不被继承，
  外加"目录不可写时返回 `FILE_OPEN` 且目标内容与权限都不变"。
  期望值不硬编码 `0664`，而是现场读一次 umask 算 `0666 & ~umask`，避免测试依赖环境。
- `tests/check_live.sh` 加 2 项：`blob-get` 覆盖一个已存在的 `0600` 文件之后，
  `stat -c %a` 仍是 `600`，验证驱动层真的走的是 `mc_file_write`。
- README：`2.6` 补权限契约与示例，新增 `3.14`（含 0600 → 0664 的实测输出），
  新增 `8.9`（属主 / 属组 / ACL / 扩展属性 / 硬链接都不保留，符号链接替换的是链接本身），
  待办里划掉这一条。头文件里 `mc_file_write` 的契约同步。

### 验证（Ubuntu 22.04 / gcc 11.4.0 / MySQL 8.0.46，服务端与客户端库均从 deb 解包到 /tmp）

- **先确认测试能抓到缺陷**：把 `file.c` 换回上一版提交的实现、其余不变重新编译，
  新单元测试报 5 项失败（`实际 0664，期望 0600` 等）；换回修复版后全绿。
- 三种构建各 **0 条警告**：默认 `-Wall -Wextra -Wconversion`、ASan+UBSan、
  追加 `-Wpedantic -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wcast-qual -Wundef`。
- 测试项数：单元 99（原 62）+ 接口 20 = 119；`make check` 41；`make check-live` 50（原 48）
  + 流式 24。全部 0 失败。
- 全仓 `make test` 68 + 136 + 119 + 54 + 40 = **417 项**（原 380），0 失败；
  全仓 `make check` 退出码 0、无 FAIL 行；全仓 `make sanitize` 各模块全绿，
  无 ASan / UBSan / LSan 报告。
- ASan 版 CLI 再跑一遍 `check_live.sh`：50 项 0 失败，无泄漏报告。
- `testdata` 字节数未改动。

---

## 2026-10-23

### mysql-client

- 新增流式取数接口 `mc_query_each(conn, sql, fn, ctx, out_rows)`：
  每行调一次回调，峰值内存只与最宽的一行有关，与总行数无关。
  这是 README"已知局限"与"待办"里排在第一位的那一条，今天做掉。
  实现上关键的一步是**不调用** `mysql_stmt_store_result`——它的作用正是
  "把剩下的行全读进客户端内存"，一旦调用，流式就没有意义了。
  同时它在预处理语句上禁用了 `mysql_stmt_data_seek`，所以 `mc_query` 那套
  "两遍遍历 + 一次分配"的优化在这里不成立，改成每列一块缓冲区逐行复用。
- 交付语义按"已处理"而不是"已读入"定义：`out_rows` 写入**已交给回调的行数**，
  包括触发提前停止的那一行与失败之前交付的那些行。回调返回非 0 表示主动停止，
  函数返回 `MC_OK`——`each -n 1` 是正常用法，不该用错误码表示。
- 三处细节是实现能否成立的分界：
  - 每行开始前清零 `is_null` / `error` / `length`。库只在这些字段需要变时写它们，
    不清零时"上一行是 NULL"会让这一行也报成 NULL，而 `fetch` 仍返回 0；
  - `buffer_length` 永远比分配长度少 1，末字节留给 `'\0'`。若两者相等，
    值正好填满缓冲区时 `fetch` 返回 0（不算截断），接着写 `buf[len] = '\0'`
    就越界一字节——ASan 能抓到，未插桩时不会崩；
  - 关闭语句之前必须 `mysql_stmt_free_result`。回调提前停止时结果集还有没读的行，
    连接处于"结果未读完"状态，下一条命令会得到 `Commands out of sync`
    （二进制协议是半双工的）。`test_stream.c` 有一条用例专门验它：
    第 3 行停下，再用同一连接执行 `SELECT 1`。
- 驱动层新增 `each` 子命令与 `-n N`（行数上限）。`-n` 用在别的子命令上直接报
  用法错误，不静默忽略：`sql -n 10` 看起来限制了行数而实际没有，是最难查的一类问题。
  `each` 不打印表头（回调拿不到列名），行的内容与 `sql` 逐字节相同，
  `check_live.sh` 用 `cmp` 比对这一点。
- 新增 `tests/test_stream.c`：24 项正确性用例（与 `mc_query` 逐格比对 NULL 性质 /
  长度 / 内容，7 行覆盖空串、全 NULL、内嵌 `'\0'`、100 KiB 值、UTF-8、负数），
  另有一个测量模式，输出行数 / 字节数 / FNV-1a 校验和 / 峰值 RSS / 耗时。
- 新增 `tests/check_scale.sh` 与 `make check-scale`：1048576 行、20 846 464 字节
  的结果集，两种取数方式各起一个进程测峰值内存
  （`ru_maxrss` 是进程级单调指标，同一进程里先后跑两次只能测到先跑的那个）。
  行数用服务器自己算的 `COUNT(*)` 核对，内容用校验和核对，
  不让两个实现互相比对——共同的错误会互相掩护。

### 验证（Ubuntu 22.04 / gcc 11.4.0 / MySQL 8.0.46，服务端与客户端库均从 deb 解包到 /tmp）

- 三种构建各 **0 条警告**：默认 `-Wall -Wextra -Wconversion`、ASan+UBSan、
  追加 `-Wpedantic -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wcast-qual -Wundef`。
- 测试项数：单元 62 + 接口 20 = 82；`make check` 41；`make check-live` 48 + 流式 24；
  `make check-scale` 5。全部 0 失败。
- 全仓 `make test` 68 + 136 + 82 + 54 + 40 = **380 项**，0 失败。
- ASan + UBSan 版本跑同一套（82 + 48 + 24）：0 失败，无 ASan / UBSan / LSan 报告；
  流式路径的额外退出路径（回调提前停止）也在其中被走到。
- 实测百万行（同机 loopback，5 轮内取一次）：

  | 方式 | 行数 | 峰值 RSS | 耗时 |
  |---|---|---|---|
  | `mc_query` | 1048576 | 161.9 MiB | 292.5 ms |
  | `mc_query_each` | 1048576 | 10.7 MiB | 211.8 ms |

  内存差 15.1 倍，流式一侧的量级与行数无关；两种方式的 FNV-1a 校验和与
  服务器 `COUNT(*)` 三者一致。流式快 28% 来自省掉本地那一段 24+24+20 MB 的
  分配与 `memcpy`，不是协议更高效——两者传输的字节数相同。

---

## 2026-10-22

### mysql-client

- 单文件 `mysql.c`（355 行，`main` 写死六步流程）改造为模块：
  `include/mysqlclient.h` + `src/{mysqlclient,options,file,status,main}.c` +
  `tests/{test_pure.c,test_db.c,check_cli.sh,check_live.sh,bench_file.c}` +
  `Makefile` + 十节 README。它是仓库里最后一个单文件模块，至此五个模块
  都进入根 `Makefile` 的自动发现范围。
- 接口重设，三处是为了"调用方能被独立使用"：
  - `mc_conn` 不透明。`MYSQL_BIND::is_null` 的类型在 8.0.1 从 `my_bool *`
    改成 `bool *`，`<mysql.h>` 一旦进头文件，调用方就被绑到具体库版本。
    现在版本差异只影响 `src/mysqlclient.c` 一个编译单元。
  - `mc_rows` 按行优先展开成 `cell[row * cols + col]`，另带 `length[]`。
    `length` 不能用 `strlen` 代替：BLOB 字节里可以含 `'\0'`。
    SQL NULL 用空指针表示，与空串区分开。
  - 十一个状态码，文件类与数据库类分开；容量不足是 `MC_ERR_TOOBIG` 而不是
    "返回前 N 字节"，截断后返回成功是 BLOB 代码里最难发现的错误。
- 修掉 14 处缺陷（README 7.2 有完整表）。三条值得单独记：
  - `mysql_stmt_fetch` 的返回值判断把 `MYSQL_NO_DATA`、`MYSQL_DATA_TRUNCATED`
    与真正的错误码混在一个 `break` 里，网络中断时函数会返回 0 字节并"成功"；
  - 多行结果的读回每轮都从头写同一块缓冲区，最后只剩最后一行的内容，
    返回值却完全正常；现在改成单行单列契约，多行返回 `MC_ERR_RESULT`；
  - `main` 的每条失败路径都 `return 0`，脚本无法感知失败。
- 写入改成"临时文件 + `rename`"：`fopen(path, "wb")` 先 truncate，
  此后的失败（`ENOSPC`/`EDQUOT`）会丢掉目标文件的原有内容。与 `contact-list`
  在同一个问题上给了同一个答案。
- 读文件不再用 `fseek`/`ftell` 取长度：`/proc` 伪文件报告长度为 0，
  FIFO 上 `fseek` 直接失败（`ESPIPE`）。改为读到 EOF，填满缓冲区后多读一字节判断越界。
- 取数从"每次 1 字节"改为"一次请求整段剩余长度"：64 KiB 从 65536 次
  `mysql_stmt_fetch_column` 降到 1 次。
- 驱动层从写死的流程改为 5 个子命令（`ping` / `sql` / `exec` / `blob-put` /
  `blob-get`），退出码 0/1/2 分层，`stdout` 只放数据、摘要走 `stderr`。
- `config.h` 不再是编译的必需条件：存在时才编进去，否则用内置的
  "本机、无密码"默认值。原实现无条件 `#include "config.h"`，
  新克隆的仓库编译必然失败。

### 构建系统

- 根 `Makefile` 新增 `SKIP`（空格分隔的模块名），`list` 目标给被跳过的模块标 `(SKIP)`。
  `mysql-client` 是唯一有外部依赖的模块（`libmysqlclient`），无头文件的机器上
  用 `make SKIP=mysql-client` 跳过其余照常构建。选显式跳过而不是"探测失败就不编"：
  静默少构建一个模块，最后看到的是"全部成功"，少掉的东西没有任何提示。
- `src/mysql-client/Makefile` 按 `mysql_config` → `pkg-config` →
  命令行变量三处定位客户端库，`sanitize` 递归调用时把 `MYSQL_CFLAGS`/`MYSQL_LIBS`
  一起透传（否则子 make 重新探测一遍，在"用命令行指定解包目录"时探测不到）。
- 库的四个实现文件按依赖分层：`file.c` / `options.c` / `status.c` 不引用任何
  `mysql_*`，因此 `test_pure` 链接后 `ldd` 里没有 libmysqlclient
  （实测 `ldd bin/test_pure | grep mysql` 无输出），可以在没装客户端库的机器上跑。

### 验证

- 环境：Ubuntu 22.04 / Linux 6.8.0-138 / gcc 11.4.0 / x86_64；
  MySQL 8.0.46（客户端库与服务端从 deb 解包到 `/tmp` 运行，无需 root 安装）。
- 三种构建各 **0 条警告**：默认、ASan+UBSan、追加
  `-Wpedantic -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wcast-qual -Wundef`。
- `make test` 62（纯逻辑，不链接 libmysqlclient）+ 17（接口层，含真实建连失败）= 79 项，
  0 失败；`make check` 33 项，0 失败。
- 新增 `tests/check_live.sh`（`make check-live`），对真实服务器 38 项 0 失败：
  64 KiB / 5 MiB / 0 字节三种长度的 BLOB 往返都 `cmp` 逐字节相同；
  容量不足报出 `5242880 bytes` 且不产生输出文件；多行/NULL/无行分别报
  `more than one row` / `SQL NULL` / `no row`；UTF-8 与含单引号的文本原样取回。
- ASan 版本跑同一套 38 项实测：0 失败，无 ASan/UBSan/LeakSanitizer 报告。
- 全仓 `make test`：68 + 136 + 79 + 54 + 40 = 377 项，0 失败。
- 性能（`make bench`，5 轮取最小值，页缓存内）：1 MiB 写 1702 MB/s、读 3498 MB/s；
  8 MiB 580 / 3547 MB/s；64 MiB 406 / 3376 MB/s。本地搬运不是瓶颈。

## 2026-10-21

### word-count

- 驱动层新增 `-j N`：处理多个文件时，每个文件作为一个任务提交给 `src/thread-pool`
  的线程池，由至多 N 个工作线程并行统计；工作线程数取 `min(JOBS, 文件数)`。
  这是两个模块第一次真正接起来——之前它们只是放在同一个仓库里。
  **依赖方向是刻意的单向**：只有 `src/main.c` 引用 `threadpool.h`，
  `libwordcount.a` 对 `threadpool_*` 零引用，`wordcount.h` 里也没有任何线程类型。
  只想数一个文件的调用方因此既不需要 pthread，也不需要 worker 池。
- 并行输出与顺序输出**逐字节相同**：每个任务只写自己那个 `file_slot`
  （槽位数 = 文件数），主线程在 `threadpool_wait` 之后按 argv 顺序统一打印。
  若让任务自己 `printf`，行序就取决于谁先读完——6 个大小不同的文件跑两遍，
  行序都可能不同，而数字全对，肉眼极难发现。
- `errno` 在任务线程内取值后存进槽位。POSIX.1-2008 规定 `errno` 是 thread-local，
  工作线程里的 `ENOENT` 不会出现在主线程那一份里；等到打印时再读，
  拿到的是主线程自己的残留值，错误信息会指向一个不相干的原因。
- `threadpool_wait` 的返回点构成 happens-before：工作线程在持锁状态下把 `running`
  减一并广播，主线程在同一个互斥量上等它归零，因此 `wait` 之后读槽位不需要额外同步。
- 建池失败直接报错退出，不静默退回串行：`-j 8` 悄悄变成单线程之后输出完全正常、
  只有耗时对不上，这种状态比一条明确的错误信息难查得多。
- 修掉一个只有加了选项才会暴露的缺陷：`total` 行的判定原本是 `argc > 2`，
  引入 `-j` 之后这个条件不再等于"有多个文件"，改为按 `optind` 之后的实际文件数判断。
- 加入 `getopt` 解析（`-j` / `-h`），`CPPFLAGS` 补 `-D_POSIX_C_SOURCE=200809L`：
  `-std=c11` 定义 `__STRICT_ANSI__` 会关掉 glibc 的默认扩展，不定义时 `getopt`
  退化成隐式声明。

### 构建系统

- `src/word-count/Makefile` 新增一条把 thread-pool 建到本模块 `bin/thread-pool/`
  下的规则（子 make 传绝对 `OUT`，`CFLAGS` 原样透传）。不直接链接
  `../thread-pool/bin/libthreadpool.a`：那样 `make -C src/word-count` 从干净工作树
  就会失败，而且 sanitize / tsan 变体会拿到未插桩的那份池——
  "测试跑过了，但池里发生的错误从没被检查过"。代价是根 `make` 编译 thread-pool 两遍。
- `make bench` 里原本有五行直接编译 `src/wordcount.c src/main.c` 生成不同块大小的变体。
  `main.c` 引用线程池之后这五行会链接失败，改为同时传 `-I../thread-pool/include`
  并链接 `$(POOLLIB)`。
- word-count 新增 `make tsan`（此前是纯单线程模块，没有这个目标）。
- 根 `Makefile` 顶部注释仍写着"thread-pool 与 mysql-client 没有 Makefile"，
  与 10-20 的模块化不符，改为只剩 mysql-client。

### 测试

- 新增 `tests/check_parallel.sh`：6 个长度递增的文件（118 B ~ 3.1 MB，短任务先结束，
  完成顺序必然与 argv 不同），用 `-j 1/2/3/4/8/16` 与顺序基线比对 **stdout、stderr、
  退出码**三个产物；另加单文件、中间夹不存在文件、全部不存在、`-j 0` / `-j abc`
  四组边界，共 28 项比对。`make check` 现在跑两段。
- 验证（Ubuntu 22.04 / gcc 11.4.0 / Ryzen 7 5700X）：
  默认、`-funsigned-char`、ASan+UBSan、TSan 四种构建各 **0 条警告**；
  `make test` 40 项、`make check` 6 + 28 项、`make sanitize` 40 项、`make tsan` 40 项
  全部 0 失败，无 sanitizer 报告（TSan 下并行驱动跑了 4 worker 与"含错误文件"两组）。
  全仓 `make test` 68 + 136 + 54 + 40 = 298 项。
- 性能（8 个文件合计 39 528 768 字节，5 轮合计，三次独立测量）：
  顺序 378~379 ms、`-j 1` 380 ms、`-j 2` 194~195 ms、`-j 4` 100 ms、`-j 8` 66~70 ms。
  `-j 8` 加速比 **5.4~5.7×**，吞吐从 ~523 MB/s 提到 ~2820~2990 MB/s。
  不足 8 倍的原因有三处：主线程的提交与汇总本身串行、文件长度不等造成尾部等待、
  8 条流共享内存带宽。`-j 1` 与顺序相差 1% 以内，那是每轮建池与停机的固定开销。
- 小文件对照：500 个 118 字节文件各跑 20 轮，顺序 67 ms、`-j 4` 41 ms、`-j 8` 36 ms，
  约 1.6~1.9×。此时时间几乎全在 500 次 `open` / `read` / `close` 上，
  并行的是系统调用而不是计算。
- `testdata` 字节数未变：118 / 617637 / 158 / 160 / 58。

### 文档

- `src/word-count/README.md` 补 2.7（跨模块依赖方向）、3.6（并行驱动的任务划分与顺序保证）、
  5.7（并行一致性验证）、5.8（TSan）、6.3（并行度实测）、7.4（第三轮改动的落点）、
  9.5 / 9.6（单文件不能并行、标准输入不并行），待办勾掉 `-h`。
- 根 `README.md` 更新模块表与 `make tsan` 一行，并注明 word-count 是唯一一处模块间接线。

---

## 2026-10-20

### 仓库结构

- 五个主题目录从 `NN-主题名` 改为 `src/英文模块名`：`01-concurrent-lock` →
  `src/concurrent-lock`、`02-thread-pool` → `src/thread-pool`、`03-mysql` →
  `src/mysql-client`、`04-contact-list` → `src/contact-list`、`05-word-count` →
  `src/word-count`。用 `git mv` 完成，历史按重命名保留。
  **原因**：带编号的顶层目录是练习合集的形态，模块平铺在 `src/` 下才是工程形态；
  编号还会让"按功能找模块"变成"按记忆中的序号找模块"。
- 三张笔记图移入 `docs/images/` 并改为英文名。图片不再散落在模块目录里，
  模块目录只留代码、测试与文档。
- 新增根 `README.md`（英文）、`LICENSE`（MIT）、根 `Makefile`（自动发现并转发到各模块）、
  本文件。根 README 换成项目门面式写法：一句话定位、模块表、目录树、快速开始、
  约定。**原因**：原 README 是一张"进度表"，读者看不出这是什么项目、怎么跑起来。
- 删除 `01-concurrent-lock/locks.c`（手写草稿，含拼写错误与语法错误，编译不过）
  与 `01-concurrent-lock/实验记录.md`（全部内容为"待填"）。这类文件留在仓库里
  会让人误以为它们是可用的代码。

### concurrent-lock

- 从 80 行单文件 `lock.c` 改造为模块：`include/counter.h` + `src/counter.c` +
  `src/main.c` + `tests/test_counter.c` + `Makefile`。
- 四种实现原本靠 `#if 0` 在编译期切换，现在变成 `counter_kind` 枚举在运行时选择，
  同一个二进制里五种实现并存。**这是模块化的实质收益**：只有它们同时存在于
  同一个进程，才能保证比较的是同一份 CPU、负载与调度。
- 对外用不透明句柄而不是公开结构体：内部要放 `pthread_mutex_t` 与
  `pthread_spinlock_t`，公开会强迫头文件 `include <pthread.h>` 并固定 ABI。
- 修正原实现的 `pthread_spin_init(..., PTHREAD_PROCESS_SHARED)`：锁在进程私有内存里，
  flag 应为 `PTHREAD_PROCESS_PRIVATE`。
- 修正内联汇编约束：`"m"(*value)` 改为 `"+m"(*value)`（xadd 会改写内存），
  `delta` 用 `"0"()` 显式绑到输出寄存器。
- 发现并记录：原程序在自增循环里的 `usleep(1)` **不是放大竞态而是掩盖它**。
  实测同样 10 线程，不 sleep 时 1000 万次丢 862 万次（86.2%）；
  每次后 sleep 1 ms 时 2000 次一次不丢。原因是自增的读-改-写窗口只有几纳秒，
  把访问间隔拉到毫秒级就等于让碰撞概率趋近于零。
- 验证：零警告（默认 / ASan+UBSan / TSan 三种构建）；
  `make test` 68 项 0 失败；`make tsan` 67 项 0 失败且无 data race 报告；
  TSan 下单独跑 raw 会报 `data race src/counter.c:227`。
- 基准（Ryzen 7 5700X，10 线程 × 100 万次 × 3 轮）：
  atomic 143~159 ms（63~70 Mops/s）、asm 152~162 ms、mutex 387~409 ms、
  spin 935~1011 ms、raw 54 ms 但只完成 13.6% 的工作。
  **spin 比 mutex 慢 2.3~2.4 倍**，原因是 10 线程争同一根缓存行造成 ping-pong。
  跨次运行波动可达 10%，因此表里只给区间，不给单次数值。

### 构建系统

- 三个模块的 Makefile 改为**变体构建使用独立输出目录**：产物统一落在 `$(OUT)`，
  默认 `bin/`；`sanitize` / `tsan` 递归调用自身把 `OUT` 覆盖为 `bin/sanitize`、
  `bin/tsan`。**原因是一个实际踩到的坑**：make 判断是否重建只比较时间戳，
  不比较编译选项，共用 `bin/` 时先 `make tsan` 再 `make`，普通构建认为
  `bin/counter` 已是最新而不重新链接，于是留下 TSan 插桩的二进制，
  一执行就报 `FATAL: ThreadSanitizer: unexpected memory mapping`。
  这个缺陷在单独构建时不会出现，只在"跑完检查再跑基准"的顺序里暴露，
  正是根 `Makefile` 把各模块串起来之后才被发现的。
  验证：`make tsan` → `make` → `make bench` 全序列通过（该序列在修复前失败）。

### thread-pool

- 从单文件程序改造为模块：`include/threadpool.h` + `src/threadpool.c` + `src/main.c` +
  `tests/test_threadpool.c`（54 项）+ `tests/check_cli.sh`（19 项）+
  `tests/bench_threadpool.c` + `Makefile` + 重写的 README（九节）。
  根 `Makefile` 的 `wildcard` 自动发现，`make list` 里已出现 `thread-pool`，
  根 Makefile 本身没有改动。**原因**：模块化之前它不在任何构建目标里，
  连"能不能编译"都没人验证。
- 接口重设，四处改变都有具体理由：
  - `nThreadPoolCreate(ThreadPool *pool, int n)` → `threadpool_create(int n, threadpool **out)`。
    旧接口要求调用方在栈上放一个含 `pthread_mutex_t` 的 `ThreadPool`，池内部再
    `memset` 清零；若该对象已被初始化过，`memset` 会抹掉同步原语的内部状态。
    改为池自己分配、不透明句柄对外。
  - 调用方不再 `malloc` 任务节点。旧设计要求任务函数自己 `free(task)`，
    漏一处就是泄漏；现在节点归池，任务返回后由池释放，`arg` 仍归调用方。
  - 新增 `threadpool_wait`。旧实现只能靠 `getchar()` 等任务做完，没有可编程的完成信号。
  - 队列从 LIFO 改 FIFO（尾插头取）。头插头取是栈，先提交的任务会被后来的不断压到队尾，
    在提交快于消费的负载下可能长期得不到执行——这是饥饿，不是"顺序不同"。
    现在"提交顺序 = 执行顺序"成为可以断言的保证。
- `destroy` 由"丢弃队列"改为"优雅停机"：置 closed → 等 `queued`/`running` 归零 →
  置 stop → join。旧实现直接 `free` 掉未执行的任务节点，调用方既不知道丢了哪些任务，
  也没有返回值可查。实测：200 个 1 ms 任务提交后不 wait 直接 destroy，
  200 个全部执行完，destroy 耗时 211 ms。
- 修 `create` 的失败路径：`pthread_create` 中途失败时旧代码直接返回，已创建的工作线程
  既没被置停机标志也没被 join，继续在一个即将被释放的池上等任务（线程泄漏 + 悬空指针）。
  现在按"置 stop → broadcast → join → 析构同步原语"的顺序回滚。
- `threadpool_wait` 检测工作线程自调用（`pthread_equal` 与 `tids[]` 逐个比较）并返回
  `TPOOL_ERR_BLOCKING`。不检测就是永久阻塞：它等 `running == 0`，而调用者自己
  就是一个 running 的任务。用 `pthread_equal` 而非 `==`，因为 POSIX 只规定
  `pthread_t` 是不透明类型，没有规定可比较大小。
- 旧目录里三个讲解版文件（`threadpool_annotated.c`、`threadpool_bug_demo.c`、
  `threadpool_win32.c`）移入 `notes/`，旧的 `threadpool.c` 删除（被 `src/threadpool.c` 取代）。
  三者都是模块化之前的形态（任务节点自释放、每个 worker 一份 terminate 标志），
  留在模块根目录会让人误以为它们是当前接口的实现。
- 验证：三种构建（默认 / ASan+UBSan / TSan）均 0 条警告；
  `make test` 54 项、`make check` 19 项、`make sanitize` 54 项、`make tsan` 54 项，
  全部 0 失败，无 sanitizer 报告。全仓 `make test` 合计 68 + 136 + 54 + 40 = 298 项。
- TSan 首次运行报告了一处 data race，位置在测试代码：压力测试第二轮让 100 个任务
  共用同一个 `slot`，多个工作线程并发写同一块内存。池无问题，是测试把
  "每个任务独占参数"这条约定用错了。改为每任务一个 `slot` 后 TSan 干净。
- 性能（Ryzen 7 5700X，8 核 16 线程，5 轮取最小值，两轮独立测量）：
  20 万个空任务的调度成本 1 线程 121~131 ns/任务、2 线程 146~154、
  4 线程 290~305、8 线程 637~654；对照"每任务新建线程再 join"约 16700~17130 ns/任务，
  单线程池约为它的 1/140。
  **空任务吞吐随线程数单调下降**：所有工作线程争同一把锁和同一条队列的
  `head`/`tail`（同一缓存行），空任务时缓存行 ping-pong 就是全部成本。
  任务粒度 100 µs 时 8 线程加速比 7.98（效率 100%），说明竞争在 100 µs 尺度上可忽略。

### 其他

- `.gitignore` 里 `01-concurrent-lock/lock`、`03-mysql/config.h` 两条路径随目录重命名更新为
  `src/...`，否则 `config.h` 会重新变成被追踪状态——它含真实数据库凭据。
- 发现并修复：`.gitattributes` 的两条 `-text` 规则在目录重命名后**静默失效**。
  规则原本写的是 `04-contact-list/testdata/*` 与 `05-word-count/testdata/*` 两条具体路径，
  搬到 `src/<模块>/testdata/` 之后不再匹配任何文件，而 git 对不匹配的规则
  不会有任何提示。后果不是仓库里的 blob 被改写（blob 仍是 158/160/58/118/617637），
  而是**检出与导出时按 `core.autocrlf=true` 加上 CR**：`git archive HEAD` 导出后
  同一份数据变成 165/165/60/120。只在"从远程重新取一份"时暴露，本机工作区看不出来。
  规则改为 `**/testdata/** -text`（`**` 跨目录，结构调整时不用再改），
  并注明 `*/testdata/*` 也不行——gitattributes 的 `*` 与 `.gitignore` 一样不跨 `/`。
  验证：修复后 `git archive HEAD` 导出的归档，五个数据文件字节数与 blob 完全一致。
- 同时发现换行符策略缺失：仓库里没有任何 `text` 属性，所有文本文件的检出形态
  由各人本地的 `core.autocrlf` 决定。在 `core.autocrlf=true` 的机器上导出，
  `tests/*.sh` 会变成 CRLF，在 Linux 上 `sh tests/check_cli.sh` 直接报
  `set: Illegal option -`（`-e` 后面跟了一个 CR）。这看起来像脚本写错，
  实际与脚本无关。**一个只能在 Linux 上构建的仓库，不该让构建结果取决于
  谁在哪台机器上 clone。**
  加 `* text=auto eol=lf`：文本文件在仓库里与检出后都是 LF，二进制仍走二进制判定；
  它与 `-text` 的顺序有意义，`-text` 写在后面才能覆盖全局规则。
  `git add --renormalize .` 确认仓库里原本就是 LF，blob 无一变更。
