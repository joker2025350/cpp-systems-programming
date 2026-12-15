# ============================================================
# tcp-server 模块
#
# 目标：
#   make            构建静态库与命令行工具（默认）
#   make lib        只构建静态库 bin/libtcpserver.a
#   make cli        只构建命令行工具 bin/tcp-server
#   make test       构建并运行离线用例（接口与监听链路 + 回环上的一对真实连接）
#   make check      跑命令行行为检查（缺参数、退出码、输出）
#   make sanitize   ASan + UBSan 重新构建并跑 test 与 check（产物在 bin/sanitize/）
#   make bench      暂无可比的吞吐，打印原因后正常退出（见 README 第 6 节）
#   make clean      删除 bin/（含全部变体）
#
# 2026-12-13 拆库：socket / bind / listen / accept / epoll_ctl / recv / close
# 从原来的单文件程序里搬进 libtcpserver.a，src/main.c 退化成薄驱动。
# 驱动只链接静态库、不重复编译模块源码——"库能被独立链接"因此每构建一次
# 就被验证一次。
#
# test 与 check 的分工：test 是库的单元用例（进程内，只用回环，不出网卡）；
# check 是命令行这个交付物的行为（缺参数、退出码、起来之后不自己退出）。
# 入库阶段两者混在一个 smoke.sh 里，拆库之后各归各位。
# ============================================================

CC       ?= cc
AR       ?= ar

CFLAGS   ?= -std=c11 -Wall -Wextra -Wconversion -O2 -g

# -Iinclude：tcpserver.c 与 main.c 都用 #include "tcpserver.h"，
# 不给这个目录就得写相对路径，两处写法迟早不一致。
CPPFLAGS += -Iinclude

# 这里**没有** feature test macro，是 2026-11-25 入库时实测、2026-12-13 拆库后
# 复测的结果，不是照搬：socket / bind / listen / accept / recv（<sys/socket.h>）、
# close（<unistd.h>）、epoll_*（<sys/epoll.h>）、htons（<arpa/inet.h>）在
# glibc 2.35 的头文件里都是无条件声明，不受 __USE_MISC 控制。
# test_api 同样不需要：它只用 socket / getsockopt / getsockname / fcntl / open。
# test_loop 是唯一例外，理由见下面的 POSIX_CPPFLAGS。
# dns-client 必须给 -D_DEFAULT_SOURCE 是因为它用的 random / bzero 在
# __USE_MISC 之后；那条经验不能整体照搬。

# 变体构建通过命令行覆盖它。原因与其它模块相同：make 只比较时间戳、
# 不比较编译选项，共用 bin/ 会留下插桩过的二进制。
OUT      ?= bin

LIB      := $(OUT)/libtcpserver.a
CLI      := $(OUT)/tcp-server
TESTAPI  := $(OUT)/test_api
TESTLOOP := $(OUT)/test_loop

LIB_OBJ  := $(OUT)/tcpserver.o
CLI_OBJ  := $(OUT)/main.o

.PHONY: all lib cli test check sanitize sanitize-run bench clean

all: lib cli

lib: $(LIB)

cli: $(CLI)

$(OUT):
	@mkdir -p $(OUT)

# 模式规则：src/*.c -> $(OUT)/*.o。main.c 与 tcpserver.c 都在 src/ 下，
# 靠这条规则各自出 .o，不需要为每个文件写一遍。
$(OUT)/%.o: src/%.c | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

# 2026-12-15：驱动在 EMFILE 时要退避，用了 nanosleep，需要
# _POSIX_C_SOURCE >= 199309L；-std=c11 打开 __STRICT_ANSI__，严格模式下
# glibc 不给这个声明。只加在 main.o 上，库（tcpserver.o）仍然零宏。
$(OUT)/main.o: CPPFLAGS += -D_POSIX_C_SOURCE=200809L

$(LIB): $(LIB_OBJ)
	$(AR) rcs $@ $^

# 命令行工具只链接静态库，不重复编译模块源码。
$(CLI): $(CLI_OBJ) $(LIB)
	$(CC) $(CFLAGS) $^ -o $@

# test_api 只调库，不碰网络：建 socket、绑端口 0、listen、往 epoll 里加一项，
# 每一项都只看返回值与 getsockname / getsockopt 读回的事实。
$(TESTAPI): tests/test_api.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(LIB) -o $@

# test_loop 在回环上自建一对连接（监听 fd 由库建，客户端直接 socket+connect），
# 用它验注册掩码、单次读的上限、FIN / EAGAIN / EBADF 的返回值，以及 close 的次序。
# 不需要 fork：两端都在同一个进程里，connect 在 backlog 里排着，accept 取走即可，
# 顺序完全确定。
#
# 它**要 feature test macro**：用例里有一次 100 毫秒的沉默期，用 nanosleep 实现，
# 而 nanosleep 与 struct timespec 要 _POSIX_C_SOURCE >= 199309L——-std=c11 打开
# __STRICT_ANSI__，glibc 在严格模式下不给任何 _POSIX_C_SOURCE，实测不定义这个宏
# 时 nanosleep 是隐式声明（C11 6.5.2.2p6 起不允许）。回环地址另用
# htonl(INADDR_LOOPBACK)，不碰 inet_pton（它也在 __USE_MISC 之后）。
# 这条宏只加在这个目标上，不要挪进全局 CPPFLAGS——库本身仍然零宏。
POSIX_CPPFLAGS := $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L

$(TESTLOOP): tests/test_loop.c $(LIB) | $(OUT)
	$(CC) $(CFLAGS) $(POSIX_CPPFLAGS) $< $(LIB) -o $@

test: $(TESTAPI) $(TESTLOOP)
	@echo
	@$(TESTAPI)
	@echo
	@$(TESTLOOP)

check: $(CLI)
	@sh tests/smoke.sh $(CLI)

SAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -O1

sanitize:
	@$(MAKE) --no-print-directory OUT=$(OUT)/sanitize \
		CFLAGS='$(CFLAGS) $(SAN_FLAGS)' sanitize-run

sanitize-run: all $(TESTAPI) $(TESTLOOP)
	@echo "\n--- 接口与监听链路用例（ASan + UBSan）---"
	@$(TESTAPI)
	@echo "\n--- 回环连接用例（ASan + UBSan）---"
	@$(TESTLOOP)
	@echo "\n--- 命令行行为（ASan + UBSan）---"
	@sh tests/smoke.sh $(CLI)

# 现在没有可比的吞吐。驱动每个事件只读 1024 字节、读完立刻 printf("%s")，
# 于是量出来的是 stdio 的格式化速度加"每事件一次 epoll_wait"的往返，
# 与网络栈无关（README 第 6 节）。可量的对象要等第 1、2、18 条改完——
# 那时读路径能读到 EAGAIN、输出搬出关键路径，单连接吞吐才有意义。
# 留这个目标是为了让根 Makefile 的 make bench 不必按模块写例外。
bench:
	@printf 'tcp-server：暂无可比的吞吐——驱动每事件只读 1024 字节，\n'
	@printf '  量出来的主要是 printf 的格式化速度（README 第 6 节）。\n'

clean:
	rm -rf $(OUT)
