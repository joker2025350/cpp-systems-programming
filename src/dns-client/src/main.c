/*
 * main.c —— 薄驱动
 *
 * 只做三件事：看命令行参数、调库、把结果留在屏幕上。报文构造、解析、
 * 连接管理全在 libdnsclient.a 里，本文件不重复编译任何模块源码——
 * 这样"库能被独立链接"每构建一次就被验证一次。
 *
 * 2026-11-29 起格式化输出在这里：库里只填 struct dns_item（域名、地址、TTL），
 * 想怎么打、打到哪，都由调用方决定。此前那两行 printf 在解析函数内部，
 * 库因此替调用方决定了输出流（README 第 8 节第 13 条）。
 *
 * 仍然保留的入库态行为：少参数时直接从 main 返回 -1，退出状态 255，且不打印
 * 任何东西；查询失败也照样以 0 退出。把"打印用法 + 返回 2"和"返回码反映查询
 * 结果"一起改掉属于另一件事，会和超时、错误码一起重新定义 CLI 契约。
 *
 * 另一处与入库态不同：原来 dns_client_commit 里有一行 `printf("connect : %d")`，
 * 那是调试输出，随第 13 条一起去掉，CLI 不再打印这一行。
 */

#include "dnsclient.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char *argv[]) {

	struct dns_item *items = NULL;
	int count = 0;
	int i;

	if (argc < 2) return -1;

	(void)dns_client_commit(argv[1], &items, &count);

	for (i = 0; i < count; i++) {
		/* 格式与入库态那两行逐字相同：域名取本条记录自己的 NAME，
		 * TTL 按"分 + 秒"拆开。ttl 是 uint32_t，%u 要的是 unsigned int，
		 * 显式转一次，免得换平台（uint32_t 不是 unsigned int 时）格式不匹配。 */
		(void)printf("%s has address %s\n", items[i].domain, items[i].ip);
		(void)printf("\tTime to live: %u minutes , %u seconds\n",
		             (unsigned)(items[i].ttl / 60U), (unsigned)(items[i].ttl % 60U));
	}

	/* 数组与每条字符串的所有权在这里结束。释放规则只有 dns_items_free
	 * 一处实现，驱动不自己写循环——写两遍就会有一遍用错条数。 */
	dns_items_free(items, count);

	return 0;
}
