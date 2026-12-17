# mysql-client

对 MySQL C API 的轻量封装，提供结果集查询、流式取数、参数绑定、预编译语句与 BLOB 读写。

## 功能

- 不透明连接句柄 `mc_conn`，公共头文件不暴露 `<mysql.h>`
- 缓冲查询：`mc_query` 取回完整结果集，支持列名
- 流式查询：`mc_query_each` / `mc_query_each_ex` 按行回调，内存占用与行数无关
- 参数绑定：`mc_exec_params`，支持有符号/无符号整数、浮点、文本、BLOB、NULL
- 预编译语句对象 `mc_stmt`：准备一次，可执行多次并复用参数
- BLOB 与文件辅助接口，错误号与 SQLSTATE 可直接查询

## 目录结构

```text
mysql-client/
├── include/mysqlclient.h   公开接口
├── src/                    实现与命令行工具
├── tests/                  单元测试、CLI 检查与数据库往返测试
├── config.h.example        本地凭据配置模板（config.h 被 .gitignore 忽略）
└── Makefile
```

## 接口

`include/mysqlclient.h` 主要提供：

- 连接：`mc_options_init` / `mc_options_check` / `mc_open` / `mc_close` / `mc_ping` /
  `mc_error` / `mc_errno` / `mc_sqlstate`
- 查询：`mc_exec` / `mc_query` / `mc_rows_free` / `mc_query_each` / `mc_query_each_ex` /
  `mc_exec_params`
- 语句对象：`mc_stmt_prepare` / `mc_stmt_param_count` / `mc_stmt_columns` /
  `mc_stmt_execute` / `mc_stmt_rows` / `mc_stmt_each` / `mc_stmt_close`
- 大字段与文件：`mc_blob_write` / `mc_blob_read` / `mc_file_read` / `mc_file_write`
- 状态说明：`mc_status_string`

## 快速开始

```c
#include "mysqlclient.h"

mc_options opt;
mc_options_init(&opt);
snprintf(opt.host, sizeof(opt.host), "%s", "127.0.0.1");
snprintf(opt.user, sizeof(opt.user), "%s", "root");
opt.port = 3306;

mc_conn *conn = NULL;
if (mc_open(&opt, &conn) == MC_OK) {
    mc_rows rows;
    if (mc_query(conn, "SELECT 1", &rows) == MC_OK) {
        for (size_t i = 0; i < rows.rows; i++) {
            /* MC_CELL(&rows, i, 0) */
        }
        mc_rows_free(&rows);
    }
    mc_close(conn);
}
```

命令行示例：

```bash
./bin/mysql-client -H 127.0.0.1 -u root sql -q 'SELECT 1'
./bin/mysql-client -u root each -q 'SELECT id FROM T' -n 100
./bin/mysql-client -u root stmt -q 'SELECT ?' -a int:42 -r 3
./bin/mysql-client -u root blob-put -q 'INSERT T(U_IMG) VALUES(?)' -f photo.jpg
```

## 设计要点

- 一条 `mc_conn` 同一时刻只允许一个线程使用；并发请为每个线程创建独立连接。
- `mc_query` 一次性取回结果集；`mc_query_each` 按行回调，不保存完整结果集。
- `mc_exec_params` 与 `mc_stmt_*` 使用参数绑定，不把值拼进 SQL；长数据走 `send_long_data`。
- 错误可通过 `mc_errno` 与 `mc_sqlstate` 判断，用于区分可重试错误。

## 构建

需要 `libmysqlclient-dev`；没有安装时可以跳过该模块：

```bash
make                    # 构建 libmysqlclient.a 与 bin/mysql-client
make test               # 不依赖数据库的单元测试
make check              # 命令行与纯函数检查
make check-live         # 连接真实 MySQL 的测试
make check-scale        # 百万行内存对比
make bench              # 文件辅助接口基准
make sanitize           # ASan + UBSan
make clean

# 仓库根目录跳过 mysql-client：
make SKIP=mysql-client
```

## 用法

```bash
./bin/mysql-client [OPTIONS] COMMAND [COMMAND-OPTIONS]

# 全局选项：-H 主机 -P 端口 -u 用户 -p 密码 -d 库名 -s blob 缓冲区大小

COMMAND:
  ping
  sql  -q SQL
  each -q SQL [-n N]
  exec -q SQL
  exec-params -q SQL -a TYPE:VALUE ...
  stmt -q SQL [-a TYPE:VALUE ...] [-r N]
  blob-put -q SQL -f FILE
  blob-get -q SQL -o FILE
```

参数类型：`int:`、`uint:`、`double:`、`text:`、`blob:@path`、`null`。

## 说明

- 连接参数按 `config.h`、环境变量 `MC_*`、命令行参数的顺序读取。
- 数据结果输出到 stdout，摘要信息输出到 stderr，可安全用于管道。
