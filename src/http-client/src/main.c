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
