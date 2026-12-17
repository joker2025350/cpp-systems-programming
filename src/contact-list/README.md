# contact-list

基于双向链表与动态哈希索引的通讯录，提供 C 库与命令行工具。

## 功能

- 按姓名增、删、查，按插入顺序遍历
- 动态哈希索引：随装载因子扩容与缩容，支持固定种子的可复现分布
- 按姓名排序输出（字节序）
- 文本文件保存与载入，支持原子写入与坏行跳过

## 目录结构

```text
contact-list/
├── include/contacts.h      公开接口
├── src/contacts.c          实现
├── src/main.c              命令行工具
├── tests/                  单元测试、注入测试与 CLI 检查
├── tests/bench_contacts.c  基准
└── Makefile
```

## 接口

`include/contacts.h` 提供 `contact_book`：

- 生命周期：`contacts_init` / `contacts_init_seeded` / `contacts_clear` / `contacts_destroy`
- 操作：`contacts_add` / `contacts_remove` / `contacts_find` / `contacts_count`
- 遍历与排序：`contacts_first` / `contacts_next` / `contacts_order`
- 持久化：`contacts_save` / `contacts_load`
- 辅助：`contacts_status_string` / `contacts_check_field` / `contacts_index_get` / `contacts_seed`

## 快速开始

```c
#include "contacts.h"

contact_book book;
contacts_init(&book);
contacts_add(&book, "Alice", "10086");

const contact *c = contacts_find(&book, "Alice");
if (c != NULL) {
    /* 使用 c->name / c->phone */
}
contacts_clear(&book);
```

命令行示例：

```bash
./bin/contacts -f contacts.txt add Alice 10086
./bin/contacts -f contacts.txt list --sort
```

## 设计要点

- 双向链表保证插入顺序；哈希索引按姓名定位，随装载因子扩容或收缩。
- 姓名是主键；字段长度受头文件常量限制。
- 默认使用随机哈希种子；`contacts_init_seeded` 与 `-s 0` 用于可复现的桶分布。
- 保存时先写临时文件再 `rename`，避免留下写了一半的文件。

## 构建

```bash
make                # 构建 libcontacts.a 与 bin/contacts
make test           # 单元测试与失败注入测试
make check          # 命令行端到端检查
make bench          # 基准
make sanitize       # ASan + UBSan
make clean
```

## 用法

```bash
./bin/contacts [-f FILE] [-s SEED] COMMAND [ARGS...]

COMMAND:
  add <name> <phone>     添加联系人
  del <name>             按姓名删除
  find <name>            按姓名查找
  list [--sort]          列出联系人，--sort 按姓名升序
  count                  输出联系人数量
  stats                  输出索引统计
  save <file>            保存到文件
  load <file> [-r]       从文件载入，-r 先清空
  menu                   交互式菜单
  help                   显示帮助
```

`-f FILE` 会把 FILE 作为工作文件：启动时载入，改动后自动写回。

## 说明

- 姓名和电话字段长度受 `CONTACT_NAME_MAX`、`CONTACT_PHONE_MAX` 限制，字段中不允许分隔符。
- 保存采用「写临时文件再 `rename`」的原子替换方式。
- 默认启动时使用随机哈希种子；`-s 0` 可关闭随机化。
