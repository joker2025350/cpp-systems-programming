/*
 * main.c —— 薄驱动
 *
 * 只做三件事：看命令行参数、调库、把应答字节打到 stdout。报文拼接、连接建立、
 * 应答收集全在 libhttpclient.a 里，本文件不重复编译任何模块源码——
 * 这样"库能被独立链接"每构建一次就被验证一次。
 *
 * 2026-12-05 从 src/httprequest.c 搬出，行为逐字节不变：
 * 少参数时直接从 main 返回 -1（退出状态 255），不打印任何东西；
 * 拿到应答后按 "response : %s\n" 原样输出，随后 free，退出状态恒为 0
 * （请求失败也一样——返回值不反映结果，这是入库态的一部分）。
 *
 * 刻意没有动的两处：
 *   - main 末尾没有 return。按 C11 5.1.2.2.3p1，从 main 掉出去等价于 return 0，
 *     不是缺陷，也不产生警告。dns-client 的 main 里那个显式 return 是给"查询
 *     成功与否要反映到退出码"留的位置，本模块还没到那一步。
 *   - printf 的 %s 遇到应答里的 \0 会在那里截断（第 13 条）。改这个要先把应答
 *     换成 (buf, len) 二元组，与"收应答"那次改动一起做。
 */

#include "httpclient.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char *argv[]) {

	if (argc < 3) return -1;

	char *response = http_send_request(argv[1], argv[2]);
	(void)printf("response : %s\n", response);

	free(response);

}
