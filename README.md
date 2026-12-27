# CCP v2 网络聊天系统（C99 / MySQL 8.0）

实现课程要求的登录、离线消息、好友管理、群组、单聊/群聊和好友文件传输。服务端、图形客户端和协议库均为 C99；业务报文使用二进制帧头与 TLV，不使用 JSON/XML 等文本业务协议。

- 服务端：单线程非阻塞 `select`，TCP 长连接。
- 存储：MySQL 8.0 / InnoDB，事务保证消息、离线队列和群组变更一致性。
- Windows 客户端：原生 Win32 GUI（`src/gui_client.c`）。
- Linux 客户端：原生 GTK3 GUI（`src/client_gtk.c`），与 Win32 端复用同一套 `net/tlv/proto/util`。
- 文件传输：发送方上传到服务端缓存，校验大小和 SHA-256 后，接收方选择本地路径下载。

## 目录结构

```text
lab3/ccp/
├── include/            协议、网络、编解码和存储接口
├── src/
│   ├── tlv.c           TLV 与列表编解码、帧头读写
│   ├── proto.c         好友、群组、成员、消息等复合结构
│   ├── util.c          时间、日志、随机数、SHA-256、账号规范化
│   ├── net.c           跨平台 TCP 与帧缓冲
│   ├── store_mysql.c   MySQL 唯一运行时存储后端
│   ├── server.c        服务端业务与可靠投递
│   ├── gui_client.c    Win32 原生 GUI
│   └── client_gtk.c    GTK3 原生 GUI（Linux）
├── sql/schema_v2.sql   CCP v2 数据库结构
├── sql/migrate_group_file.sql  群聊与文件传输的增量迁移（幂等）
├── sql/seed_demo_users.sql  演示账号与好友关系（幂等）
├── docs/               线格式规格（按命令段拆分）
├── Makefile            MinGW / Linux 构建
└── run_server.sh       Linux 服务端启动脚本（自动加载 db.env 并幂等导表）
```

命令行客户端与旧的文件存储后端已移除，`store_*` 接口只由 `src/store_mysql.c` 实现（`store_file_*` 只是该层的函数名前缀，并不存在同名源文件）。

## 快速开始

### 1. 安装 MySQL 8.0 并导入表结构

默认数据库名为 `ccp`。请使用专门的测试账号或测试实例，不要直接在含业务数据的实例上做课程实验。

```bash
mysql -u root -p < sql/schema_v2.sql
```

Windows 示例：

```bat
"C:\Program Files\MySQL\MySQL Server 8.0\bin\mysql.exe" -u root -p < sql\schema_v2.sql
```

### 2. 配置连接

服务端从环境变量读取连接信息，源码中不含任何连接参数。

| 环境变量 | 默认值 |
|---|---|
| `CCP_MYSQL_HOST` | `127.0.0.1` |
| `CCP_MYSQL_PORT` | `3306` |
| `CCP_MYSQL_USER` | `root` |
| `CCP_MYSQL_PASS` | 空 |
| `CCP_MYSQL_DB` | `ccp` |

口令不写进仓库：Linux 侧由 `run_server.sh` 自动加载同目录 `db.env`（`chmod 600`，只存 `CCP_MYSQL_*`），已用环境变量给出时不覆盖。

### 3. 构建

Windows 安装 MinGW-w64 GCC 和 MySQL 8.0 客户端开发文件后运行 `make`。MySQL 头文件与 DLL 路径可用 `MYSQL_INC`、`MYSQL_DLL` 覆盖，默认取 `C:\Program Files\MySQL\MySQL Server 8.0`；导入库由 `gendef` + `dlltool` 自动生成：

```bat
make
```

生成：

- `build\server.exe`
- `build\gui_client.exe`
- `build\libmysql.dll`（另按需拷入 `libssl-3-x64.dll`、`libcrypto-3-x64.dll`）

构建全程开启 `-Wall -Wextra -Werror`。

### 3b. Linux 构建

依赖：GCC（C99）、pthread、MySQL 8.0 客户端开发包、GTK 3 开发包。

```bash
# Fedora / CentOS
sudo dnf install gcc make pkg-config mysql-devel gtk3-devel
# Debian / Ubuntu
sudo apt-get install build-essential pkg-config default-libmysqlclient-dev libgtk-3-dev
```

```bash
make                        # 服务端 + GTK 客户端
make build/server build/ccp_client_gtk
```

`make` 用 `mysql_config` 探测 MySQL 编译参数；`pkg-config` 检测不到 `gtk+-3.0` 时只构建服务端，不会让 `make` 失败。Linux 分支定义三个特性宏：`-std=c99` 会打开 `__STRICT_ANSI__`，从而隐藏 `localtime_r`、`usleep`、`fcntl`、`gethostbyname`、`fseeko` 等 POSIX 声明。`_DEFAULT_SOURCE` 是 glibc 2.20 才有的名字，glibc 2.17（CentOS 7）只认 `_BSD_SOURCE`；而 `fseeko`/`ftello`（断点续传定位文件用）在两个版本里都挂在 `__USE_XOPEN2K8` 下，必须显式要 `_POSIX_C_SOURCE=200809L`。三个一起定义才能同时覆盖 glibc 2.17 与 2.34。

### 3c. CentOS 7.9 真机实测记录

在一台 CentOS 7.9（kernel 3.10 / gcc 4.8.5 / glibc 2.17 / GNOME Classic）上完整跑通，与 Oracle Linux 9 容器互为交叉验证。两处发行版坑：

- **MySQL 头文件**：`mysql-community-devel` 装在 `/usr/include/mysql`，`mysql_config` 会探测到，无需改 Makefile。
- **yum 源**：CentOS 7 已 EOL，`mirrors.aliyun.com/centos/7` 下线后 `base` 报 `Damaged repomd.xml`，而 `gtk3-devel` 依赖的 `cairo-devel`、`pango-devel`、`atk-devel` 等全在 base 里。补一个 `enabled=0` 的独立 vault 源，只在本次安装临时启用，不动原有配置：

```ini
# /etc/yum.repos.d/CentOS-Vault7.repo
[vault7-os]
baseurl=https://mirrors.tuna.tsinghua.edu.cn/centos-vault/7.9.2009/os/$basearch/
gpgcheck=1
gpgkey=file:///etc/pki/rpm-gpg/RPM-GPG-KEY-CentOS-7
enabled=0
```

```bash
sudo yum -y --disablerepo='*' --enablerepo='vault7-*' \
    --enablerepo='mysql80-community' install gtk3-devel mysql-community-devel xorg-x11-server-Xvfb
```

该机 `gnome-session` 已在 `:0` 上运行，客户端不需要 Xvfb，直接 `DISPLAY=:0 ./build/ccp_client_gtk` 就能在真实桌面看到窗口。注意 `--shot` 的触发点是「自动登录延迟 + 9 + 2×动作数」秒，`--delay` 推迟的是**登录**而不是连接，单核机器上文件传输可能比截图点晚 1～2 秒完成，取证时应以客户端日志和 `sha256sum` 为准。

实测结论：`make` 零告警通过，服务端连 MySQL 8.0.45 起在 9527，alice↔ceshi 完成登录、单聊、离线补投（0x02xx）、文件要约→分块→服务端重算摘要→接收落盘，400000 字节文件两端 SHA-256 一致。

Linux 启动（一条指令）：

```bash
./run_server.sh          # 默认 9527；./run_server.sh 9600 换端口
./build/ccp_client_gtk   # 有真实 :0 桌面时直接起窗口
```

`run_server.sh` 依次做三件事：加载同目录 `db.env`（已用 `CCP_MYSQL_PASS` 环境变量时不覆盖）→ 幂等导入 `sql/schema_v2.sql`、`sql/migrate_group_file.sql`、`sql/seed_demo_users.sql` → `exec build/server --port N --data data`。导入失败只告警不中断；`MYSQL_ADMIN= ./run_server.sh` 跳过导表。手工启动等价于：

```bash
set -a; . ./db.env; set +a
CCP_MYSQL_HOST=127.0.0.1 ./build/server --port 9527 --data data
```

无显示环境（容器、CI）下用 Xvfb 跑真实界面并截图取证：

```bash
Xvfb :98 -screen 0 1280x860x24 &
DISPLAY=:98 ./build/ccp_client_gtk --user alice42484 --pass 123456 \
    --delay 2 --to bob42484 --text "单聊一条" \
    --do "建群:协议实验组" --do "群发:协议实验组|第一条群消息" --do "成员:协议实验组" \
    --accept-invite --shot /tmp/alice.png --quit 24
```

| 参数 | 作用 |
|---|---|
| `--host/--port/--user/--pass` | 自动填表并连接、取盐、登录 |
| `--to/--text` | 好友列表到位后自动发一条单聊 |
| `--do 动作:参数[\|参数2]` | 按顺序执行动作：建群/改名/邀请/群发/成员/踢人/退群/解散/发文件 |
| `--do 发文件:好友账号\|本地路径` | 走 0x0601 要约 → 0x0604 同意 → 0x0605 分块 → 0x0607 完成，SHA-256 在 IO 线程算 |
| `--accept-invite` | 收到入群邀请时自动同意（用于验证 0x0412→0x0413→0x0414） |
| `--accept-file` | 收到文件要约时自动同意；不加则在界面弹窗里手选「接收/拒绝」 |
| `--recv-dir 目录` | 接收侧保存目录（不存在会自动创建）；不指定就只提示、不下载 |
| `--stop-chunks N` | 传满 N 块（每块 60000 字节）后主动断线，用来制造断点续传的现场 |
| `--shot 文件.png` | 抓取主窗口位图存盘，作为界面真实运行的证据 |
| `--delay/--quit` | 自动登录延迟秒数、自动退出秒数 |

文件收发与断点续传的取证跑法（两个 Xvfb 显示各跑一个客户端）：

```bash
# ① 中断下载：接收方收满 3 块就断线，本地与服务端都停在 180000 字节
DISPLAY=:99 ./build/ccp_client_gtk --user ceshi123 --pass ceshi123 \
    --recv-dir /tmp/recv --accept-file --stop-chunks 3 --quit 30
DISPLAY=:98 ./build/ccp_client_gtk --user alice42484 --pass 123456 \
    --do "发文件:ceshi123|/tmp/ccp-400k.bin" --quit 30

# ② 重新登录：0x0611 拉回未完成的下载 → 0x0609 从 180000 字节续传 → 本地 SHA-256 校验通过
DISPLAY=:99 ./build/ccp_client_gtk --user ceshi123 --pass ceshi123 \
    --recv-dir /tmp/recv --accept-file --quit 30

# ③ 中断上传：发送方传满 4 块断线，重新登录后先复核本地摘要，再从 240000 字节续传
DISPLAY=:98 ./build/ccp_client_gtk --user alice42484 --pass 123456 \
    --do "发文件:ceshi123|/tmp/ccp-500k.bin" --stop-chunks 4 --quit 25
DISPLAY=:98 ./build/ccp_client_gtk --user alice42484 --pass 123456 \
    --do "发文件:ceshi123|/tmp/ccp-500k.bin" --quit 25
```

界面上对应两个按钮：`发送文件…`（先选中好友，再挑本地文件）和 `待处理文件`（重发 0x0611）。

### 4. 启动

Linux 用 `./run_server.sh` 起服务端（脚本行为见 3c）。Windows 下先在会话里 `set` 好 `CCP_MYSQL_*`，再直接运行 `build\server.exe`；需要建表时手工导入 `sql\schema_v2.sql`、`sql\seed_demo_users.sql`。

客户端不使用脚本：Windows 双击 `build\gui_client.exe`，Linux 运行 `./build/ccp_client_gtk`，都可以多开窗口，每个窗口登录不同账号。

演示账号：`alice42484 / 123456`、`bob42484 / 123456`、`ceshi123 / ceshi123`。alice 与 bob、alice 与 ceshi123 已预置为双向好友——入群邀请要求「被邀请人是群主好友」，否则 0x0407 只会回 `RC_NOT_FRIEND`。

## 账号与登录

- 账号由 4–32 位 ASCII 字母、数字或下划线组成，统一按小写处理。
- 登录只使用账号和密码，不要求输入用户 ID。
- 客户端先取服务端盐值，再发送 `SHA-256(salt || password)`。
- 数据库只保存盐和摘要，不保存明文密码。
- 每个账号同时只有一个有效连接；新登录会踢掉旧连接。
- 登录后界面显示账号、掩码密码和昵称。

## 主要功能

- 登录、登出、心跳、顶号通知。
- 登录后分页拉取离线消息，收到消息后按 `(user_id, msg_id)` 精确确认。
- 好友列表、在线状态、上线/离线通知、申请/同意/拒绝、删除和备注。
- 建群、改名、邀请、踢人、退群、解散和群成员查询。初始成员与受邀账号必须是群主好友；邀请需被邀请人本人同意后才写入成员关系。
- 单聊、群聊、离线投递与 `(from_uid, client_msg_no)` 幂等去重。
- 服务端缓存文件、大小/SHA-256 校验、接收方选择保存路径、下载断点续传。

### 会话隔离

GUI 按 `(conv_type, conv_id)` 维护独立会话：

- 私聊键为 `(CT_P2P, 对方用户ID)`。
- 群聊键为 `(CT_GROUP, 群ID)`。
- 每个会话独立保存消息、未读数、草稿、最后消息 ID 和文件上下文。
- 单条消息只进入对应会话，不混入其他私聊或群聊。

## 二进制协议

### 帧头（14 字节，大端）

| 偏移 | 长度 | 字段 |
|---|---|---|
| 0 | 2 | magic，固定 `0x4350` |
| 2 | 1 | version，固定 `0x02` |
| 3 | 1 | flag |
| 4 | 2 | cmd |
| 6 | 4 | seq |
| 10 | 4 | body_len，最大 1 MiB |

消息体由 TLV 组成：

```text
Tag(1 字节) + Length(2 字节) + Value(Length 字节)
```

用户、群组、消息和文件 ID 均使用 64 位无符号整数；ID 是协议内部定位字段，不要求普通用户手工输入。

### 命令分段

| 段 | 模块 |
|---|---|
| `0x01xx` | 注册、取盐、登录、登出、心跳、顶号 |
| `0x02xx` | 离线同步与确认 |
| `0x03xx` | 好友管理 |
| `0x04xx` | 群组管理 |
| `0x05xx` | 单聊、群聊、投递与确认 |
| `0x06xx` | 文件缓存、上传、下载、续传 |
| `0x07xx` | 通用错误与通知 |

## 文件传输流程

1. 发送方提交文件名、大小、SHA-256，服务端创建缓存文件与文件记录。
2. 接收方同意文件请求后，发送方按 60,000 字节分块上传，服务端逐块落盘并确认。
3. 上传完成后服务端重算大小和 SHA-256，校验成功才标记为可下载。
4. 接收方选择本地保存路径并请求下载。
5. 服务端从缓存分块发送，接收方写盘后确认；完成后通知发送方并清理缓存。

## 验证方式

命令行客户端与自动化测试工程已移除，端到端验证改为手工：

1. 起服务端，再开两个客户端窗口，分别登录 `alice42484` 和 `bob42484`，登录后自动拉好友列表与离线消息。
2. 互发单聊；让一方先登出，另一方再发消息，对方重新登录后检查离线补投与逐条确认。
3. 走一遍建群、邀请（需被邀请人本人同意）、改名、踢人、退群、解散。
4. 发送一个文件，确认分块上传、服务端 SHA-256 重算、接收方选路径下载与断点续传。

Linux 侧（`ccplinux` 容器 + `ccp-mysql`，服务端跑在容器里，客户端在 Xvfb 上跑真实界面）已实测通过，截图存于 `build/`：

1. `make build/server build/ccp_client_gtk` 在 `-Wall -Wextra -Werror` 下无告警。
2. 单聊/群聊/离线补投/群组全套（阶段①②，`a_*.png`、`c*.png`、`e*.png`）。
3. 文件收发（`f1_alice.png`、`f1_ceshi.png`）：300,000 字节文件按 5×60,000 上传，服务端重算 SHA-256 通过后下发，接收方落盘后本地 SHA-256 与原文件一致。
4. 下载断点续传（`f4a_ceshi.png` → `f4b_ceshi.png`）：`--stop-chunks 3` 停在 180,000 字节，`v2_file` 记录的 `download_offset` 同为 180,000；重新登录后 0x0611 找回记录，0x0609 从 180,000 续传，最终 400,000 字节校验通过。
5. 上传断点续传：`--stop-chunks 4` 停在 240,000 字节（`v2_file` 里 `state=0`、`upload_offset=240000`）；重新登录后先复核本地摘要与服务端摘要一致，再 0x0609 从 240,000 续传至完成（`f6a_alice.png`），接收方随后整文件下载并校验通过（`f6b_ceshi.png`）。
6. 本地字节数领先于服务端记录时（写盘成功但 0x0606 未达），服务端按协议只回退进度、不前进，重发那一块后摘要仍校验通过——即崩溃在两块之间的场景同样安全。

## 运行说明

- 服务端默认监听 `9527`，文件缓存位于 `data/files/`。
- 同一账号不能同时在两个窗口保持登录。
- MySQL 不可用时服务端会拒绝启动，不自动回退到文件存储。
- 当前单实例上限为 64 个连接，好友和群组列表有批量上限，未实现多机路由。
- 当前协议未实现 TLS 或业务帧加密；摘要登录可避免明文口令落库，但链路安全仍依赖受信内网或额外 TLS 代理。
