# ============================================================
# http-client 模块
#
# 目标：
#   make            构建静态库与命令行工具（默认）
#   make lib        只构建静态库 bin/libhttpclient.a
#   make cli        只构建命令行工具 bin/http-client
#   make test       构建并运行离线用例（接口 / 请求字节 / 收尾行为 / 描述符 / 分配容量 /
#                   标志字 / 空闲超时 / select 的返回值 / 短写续写，全部链接
#                   libhttpclient.a；带按秒计的用例，合计约 14 秒）
#   make check      跑命令行行为检查（缺参数、退出码、输出）
#   make sanitize   ASan + UBSan 重新构建并跑 test 与 check（产物在 bin/sanitize/）
#   make bench      暂无可量的吞吐，打印原因后正常退出
#   make clean      删除 bin/（含全部变体）
#
# 2026-12-05 拆库：报文拼接、连接建立、应答收集从原来的单文件程序里搬进
# libhttpclient.a，src/main.c 退化成薄驱动。驱动只链接静态库、不重复编译模块
# 源码——"库能被独立链接"因此每构建一次就被验证一次。
#
# test 与 check 的分工：test 是库的单元用例（进程内），check 是命令行这个交付物
# 的端到端行为。入库阶段两者混在一个 smoke.sh 里，拆库之后各归各位。
# ============================================================

CC       ?= cc
AR       ?= ar

CFLAGS   ?= -std=c11 -Wall -Wextra -Wconversion -O2 -g

# -Iinclude：httpclient.c 与 main.c 都用 #include "httpclient.h"，
# 不给这个目录就得写相对路径，两处写法迟早不一致。
CPPFLAGS += -Iinclude

# 这里**没有** feature test macro，与 dns-client 不同，是 2026-11-24 实测的结果：
# 本模块只用到 select / fd_set / struct timeval（由 <sys/select.h> 提供）与
# gethostbyname / inet_addr / inet_ntoa（glibc 2.35 的 <netdb.h>、<arpa/inet.h>
# 无条件声明它们，不受 __USE_MISC 控制）。三种组合在 gcc 11.4.0 上都是零警告：
# 不给宏、只给 _POSIX_C_SOURCE=200809L、给 _DEFAULT_SOURCE。
# dns-client 那边必须给 -D_DEFAULT_SOURCE，是因为它用的 random / srandom / bzero
# 确实藏在 __USE_MISC 之后；这条经验不能整体照搬。

# 变体构建通过命令行覆盖它。原因与其它模块相同：make 只比较时间戳、
# 不比较编译选项，共用 bin/ 会留下插桩过的二进制。
OUT      ?= bin

LIB      := $(OUT)/libhttpclient.a
CLI      := $(OUT)/http-client
TESTAPI  := $(OUT)/test_api
TESTWIRE := $(OUT)/test_wire
TESTFD   := $(OUT)/test_fd
TESTALLOC := $(OUT)/test_alloc
TESTFLAGS := $(OUT)/test_flags
TESTIDLE  := $(OUT)/test_idle
TESTSELECT := $(OUT)/test_select
TESTSEND  := $(OUT)/test_send

LIB_OBJ  := $(OUT)/httpclient.o
CLI_OBJ  := $(OUT)/main.o

.PHONY: all lib cli test check sanitize sanitize-run bench clean

all: lib cli

lib: $(LIB)

cli: $(CLI)

$(OUT):
	@mkdir -p $(OUT)

# 模式规则：src/*.c -> $(OUT)/*.o
$(OUT)/%.o: src/%.c | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

$(LIB): $(LIB_OBJ)
	$(AR) rcs $@ $^

# 命令行工具只链接静态库，不重复编译模块源码。
$(CLI): $(CLI_OBJ) $(LIB)
	$(CC) $(CFLAGS) $^ -o $@

$(TESTAPI): tests/test_api.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(LIB) -o $@

# test_wire 用到 socket / bind / listen / accept / setsockopt（回环上自建一对连接），
# 都是 <sys/socket.h> 里的核心 POSIX 声明，不需要 feature test macro；这一点与库本身
# 一致，所以两个测试二进制共用同一套 CPPFLAGS。
$(TESTWIRE): tests/test_wire.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(LIB) -o $@

# test_fd 数 /proc/self/fd、压 RLIMIT_NOFILE（<sys/resource.h>）、开 /dev/null。
# 这三样在 glibc 2.35 上不需要 feature test macro：/proc 是直接读目录，
# getrlimit / setrlimit 由 <sys/resource.h> 无条件声明（2026-12-08 实测，
# 与库本身一样不给宏，所以三个测试二进制共用同一套 CPPFLAGS）。
$(TESTFD): tests/test_fd.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(LIB) -o $@

# test_alloc 用链接期符号替换观测"向分配器要了多少字节"（第 5 条的观测面只有这一处）：
# --wrap 让 libhttpclient.a 里对 malloc / calloc / realloc 的未定义引用改指向
# tests/test_alloc.c 的 __wrap_*，再由它们转给 __real_*。calloc 必须一起拦——修复前
# 那对 `malloc` + `memset(0)` 在 -O2 下被 GCC 折成 `calloc`，只拦 malloc 会看不见它。
# --wrap 是 GNU ld 的功能，不是 C 或 POSIX 的东西；换到不支持它的链接器上这份二进制
# 编不过，而不是悄悄测了个空。
$(TESTALLOC): tests/test_alloc.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(LIB) \
		-Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -o $@

# test_flags 用 socketpair（<sys/socket.h>）与普通文件验标志字，只需要 fcntl / open
# / unlink，都是无条件声明的，所以与其他测试二进制共用 CPPFLAGS。
$(TESTFLAGS): tests/test_flags.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(LIB) -o $@

# test_idle 与 test_select 都用 fork / waitpid / kill / nanosleep / clock_gettime，
# 全部是 POSIX 接口；`usleep` 不走（它在 glibc 里藏在 __USE_MISC 之后，-std=c11 下
# 不声明）。但**这两份二进制要 feature test macro**：-std=c11 打开了 __STRICT_ANSI__，
# glibc 在严格模式下不给任何 _POSIX_C_SOURCE，于是 nanosleep / clock_gettime /
# CLOCK_MONOTONIC / kill / fork / waitpid 全都不声明（实测：编译期 4 条 error）。
# `-D_POSIX_C_SOURCE=200809L` 把它们放出来，而库本身仍然一个宏都不要——
# 这条宏只加在这两个测试目标上，不要挪进全局 CPPFLAGS。
# test_select 另外还要 sigaction / setitimer / struct itimerval（<signal.h>、
# <sys/time.h> 里，同样在 _POSIX_C_SOURCE 之后）。
# 代价：这两份二进制按秒计（test_idle 约 11 秒，test_select 约 1 秒，
# 见各自文件头）。
POSIX_CPPFLAGS := $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L

$(TESTIDLE): tests/test_idle.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(POSIX_CPPFLAGS) $< $(LIB) -o $@

# test_select 钉第 16 条：EINTR 之后必须重来（装无 SA_RESTART 的 SIGALRM 处理函数
# + 200 ms 重复定时器），真出错（EBADF）必须返回 -1。第 16 条是"`select` 返回 -1
# 与返回 0 走同一条路"，唯一确定的观测面是"打断之后还能不能收全"。
$(TESTSELECT): tests/test_select.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(POSIX_CPPFLAGS) $< $(LIB) -o $@

# test_send 钉第 11 条（`send` 的短写）：靶子要把两端内核缓冲压到 4 KiB 再写
# 128 KiB，"一次写不完"才是必然的；读端必须是独立执行体（否则父进程在"等可写"
# 上停住，而那正是被测行为），所以也 fork。fork / waitpid / nanosleep /
# clock_gettime / sigaction / setitimer 全在 POSIX_CPPFLAGS 之后，与另外两份共用。
$(TESTSEND): tests/test_send.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(POSIX_CPPFLAGS) $< $(LIB) -o $@

test: $(TESTAPI) $(TESTWIRE) $(TESTFD) $(TESTALLOC) $(TESTFLAGS) $(TESTIDLE) $(TESTSELECT) \
	$(TESTSEND)
	@echo
	@$(TESTAPI)
	@echo
	@$(TESTWIRE)
	@echo
	@$(TESTFD)
	@echo
	@$(TESTALLOC)
	@echo
	@$(TESTFLAGS)
	@echo
	@$(TESTIDLE)
	@echo
	@$(TESTSELECT)
	@echo
	@$(TESTSEND)

check: $(CLI)
	@sh tests/smoke.sh $(CLI)

SAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -O1

sanitize:
	@$(MAKE) --no-print-directory OUT=$(OUT)/sanitize \
		CFLAGS='$(CFLAGS) $(SAN_FLAGS)' sanitize-run

sanitize-run: all $(TESTAPI) $(TESTWIRE) $(TESTFD) $(TESTALLOC) $(TESTFLAGS) $(TESTIDLE) $(TESTSELECT) \
	$(TESTSEND)
	@echo "\n--- 接口与名字解析用例（ASan + UBSan）---"
	@$(TESTAPI)
	@echo "\n--- 请求字节与收尾行为用例（ASan + UBSan）---"
	@$(TESTWIRE)
	@echo "\n--- 描述符与 errno 用例（ASan + UBSan）---"
	@$(TESTFD)
	@echo "\n--- 分配容量用例（ASan + UBSan）---"
	@$(TESTALLOC)
	@echo "\n--- 标志字用例（ASan + UBSan）---"
	@$(TESTFLAGS)
	@echo "\n--- 空闲超时用例（ASan + UBSan）---"
	@$(TESTIDLE)
	@echo "\n--- select 返回值用例（ASan + UBSan）---"
	@$(TESTSELECT)
	@echo "\n--- 短写续写用例（ASan + UBSan）---"
	@$(TESTSEND)
	@echo "\n--- 命令行行为（ASan + UBSan）---"
	@sh tests/smoke.sh $(CLI)

# 现在没有可量的东西：单次请求的墙钟时间由两段 RTT 主导（DNS 解析、TCP 握手）
# 加上对端生成应答的时间，程序自身只有几次 memcpy 与 realloc，量出来的是网络噪声。
# 可量的入口 12-06 已经存在了（http_collect_response，回环上喂固定长度即可），
# 但要量的是"追加 n 字节一共拷贝了多少字节"，那得先把它改成 (buf, len, cap)
# 三元组（README 第 6 节），否则量出来的仍是 O(n²) 的现状而不是可比的数字。
# 留这个目标是为了让根 Makefile 的 make bench 不必按模块写例外。
bench:
	@printf 'http-client：暂无可量的吞吐——单次请求的耗时由 RTT 主导；\n'
	@printf '  收应答的 O(n^2) 追加要等它改成 (buf, len, cap) 之后才有可比的数字（README 第 6 节）。\n'

clean:
	rm -rf $(OUT)
