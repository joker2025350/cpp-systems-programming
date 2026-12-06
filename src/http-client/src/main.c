/*
 * main.c —— 薄驱动
 *
 * 只做三件事：看命令行参数、调库、把应答字节打到 stdout。报文拼接、连接建立、
 * 应答收集全在 libhttpclient.a 里，本文件不重复编译任何模块源码——
 * 这样"库能被独立编译"每构建一次就被验证一次。
 *
 * 2026-12-05 从 src/httprequest.c 搬出。2026-12-06 起 `http_send_request` 失败时
 * 返回 NULL（第四条的修法之一：失败终于能被表示出来），所以这里多了一个分支：
 * 失败打一行到 stderr、退出状态 2，不再把 NULL 交给 printf 的 %s——按 C11
 * 7.21.6.1p8，%s 要求参数指向以 NUL 结尾的字符数组，NULL 不满足这个要求。
 *
 * 缺参数时仍然直接从 main 返回 -1（退出状态 255），不打印任何东西。
 *
 * 刻意没有动的一处：main 末尾没有 return。按 C11 5.1.2.2.3p1，从 main 掉出去
 * 等价于 return 0。失败路径上的 2 是显式 return，与它不冲突。
 */

#include "httpclient.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char *argv[]) {

	if (argc < 3) return -1;

	char *response = http_send_request(argv[1], argv[2]);
	if (response == NULL) {
		(void)fprintf(stderr, "http-client: 请求失败（域名解析、连接、缓冲区或对端异常）\n");
		return 2;
	}

	(void)printf("response : %s\n", response);

	free(response);

}
