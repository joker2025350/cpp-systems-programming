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
		/*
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
