# CCP 线格式规格：文件传输 (0x06xx)

> 权威实现：`src/server.c`（2117 行，文件带 handler 在 `server.c:1289-1844`，dispatch 在 `server.c:1898-1905`）；参考客户端：`src/gui_client.c`；命令/常量 `include/ccp.h:83-97,103-125,151-164`；TLV 原语 `src/tlv.c`；持久层 `src/store_mysql.c:2633-2806` + `sql/schema_v2.sql:166-188`。
> 本文所有 tag / 宽度 / RC 均逐行核对 server.c 原文；与 gui_client.c 不一致处显式标 **【不一致】**；代码里不存在的东西标 **【不存在】**，禁止凭其它协议猜。
> 注：本仓库没有 `src/file.c`，文件带全部实现在 `src/server.c`，故引用形如 `server.c:1554`。

## 0. 地基（只列与 0x06xx 相关的部分）

### 0.1 TLV 与宽度

`tag(1B) + len(2B 大端) + value(len 字节)`（`tlv.c:51-61`）。整数一律大端、定宽：

| 写入函数 | value 宽度 | 出处 |
|---|---|---|
| `tlv_put_u8` | 1B | `tlv.c:63` |
| `tlv_put_u16` | 2B BE | `tlv.c:64-67` |
| `tlv_put_u32` | 4B BE | `tlv.c:68-71` |
| `tlv_put_u64` | 8B BE | `tlv.c:72-75` |
| `tlv_put_str` | UTF-8 原始字节，**不含 NUL 终止符**；`NULL` 按空串写 | `tlv.c:76-80` |
| `tlv_put_bytes` | 原样 n 字节 | `tlv.c:81-84` |

读取侧 `tlv_get_u8/u16/u32/u64` 会校验长度**必须精确等于 1/2/4/8**，否则返回 -1（`tlv.c:199-237`）；`tlv_get_str` 对含 `0x00` 的 value 返回 -1、`len >= cap` 返回 -2（`tlv.c:239-250`）。返回值语义：`1`=命中，`0`=不存在，`-1`=格式非法。服务端多处用 `< 0` / `== -1` 与 `!= 1` 区分「非法」和「缺失」——**同一个 tag 不能既当"没带"又当"带错了"**。

同一 body 内 tag 重复时 `tlv_get_*` 只取**第一个**命中（`tlv.c:183-197` 顺序扫描 return）。

**列表 TLV** 的 value 内部布局（`tlv.c:94-113`）：

```
value := count(2B 大端) + record[0] + record[1] + ...
record := len(2B 大端) + 该记录的若干 TLV（注意：记录本身没有 tag 字节）
```

写：`tlv_put_list_hdr` 预留 len+count 共 4 字节，`tlv_list_set_count` 回填 len 和 count（`tlv.c:94-113`）。记录用 `tlv_elem_begin`/`tlv_elem_end` 包（`tlv.c:304-320`，只写 2 字节长度前缀）。读：`tlv_list_count`（`tlv.c:258-262`）、`tlv_list_elem`（`tlv.c:322-341`）。**列表的 len 字段只有 16 位，整列表 ≤ 65535 字节**，超出时 `tlv_list_set_count` 返回 -1。

### 0.2 flag / NEED_ACK

`CCP_F_NEED_ACK = 0x01`（`ccp.h:18`）在整个 `src/` 目录里**从未被读取或写入**（全仓 grep 只有 `ccp.h:18` 这一处定义）。服务端只在 `flag & (CCP_F_ENCRYPTED|CCP_F_FRAGMENT)` 时回 `CMD_ERROR + RC_VERSION_UNSUPPORT` 并丢弃该帧（`server.c:1858-1861`）；0x01 位**被完全忽略**。所有文件带响应都用 `conn_send_buf(..., flag=0, ...)`（`server.c:131-137` → `server.c:134`）。
→ **结论：0x06xx 没有任何一个命令需要 NEED_ACK。客户端发帧 flag 一律置 0。**

### 0.3 seq 空间（本带最大的坑）

- 请求/应答回显：`on_file_offer` / `on_file_accept` / `on_file_complete` / `on_file_resume` / `on_file_pending` 都收到 `h->seq` 并原样回显（`server.c:1898,1899,1902,1904,1905`）。
- 服务端自增：`next_seq()` 取全局 `g_seq`（初值 1，`server.c:48,60`）。所有通知、以及 **0x0606 DATA_ACK** 用它。
- **【关键】dispatch 里 `CMD_FILE_DATA` 和 `CMD_FILE_ABORT` 没有传 `h->seq`**（`server.c:1900,1903` → `on_file_data(c, body, h->body_len)`），因此 0x0605→0x0606 的 seq **不回显**。0x0605/0x0606 只能靠 `file_id + direction + offset` 配对。

### 0.4 file_id 是什么

`v2_file.file_id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY`（`sql/schema_v2.sql:167,180`），由 MySQL 分配、`store_file_create` 用 `info.insert_id` 回填（`store_mysql.c:2667`）。`store_file_get(0)` 直接返回 0（`store_mysql.c:2681`）→ **file_id=0 永远不存在**。客户端只能在 0x0602 拿到它，不能自造、不能复用。

进度是两个独立字段：`upload_offset`（服务端已落盘字节）与 `download_offset`（接收端已确认字节），均为 `BIGINT UNSIGNED`，线格式上是 u64（`store.h:88-89`、`schema_v2.sql:175-176`）。每次 offset 更新都会把 `expire_ms` 续到 `now + 24h`（`store_mysql.c:2718`，`FILE_DEFAULT_EXPIRE_MS = 86400000`，`store_mysql.c:19`）→ 传输中的文件不会中途过期。

### 0.5 存储层返回值 → 线格式 RC 的收敛

客户端**看不到** `store_*` 的返回值，只看到 RC。映射关系（`store.h:8-14` 的 `-1 / STORE_NOT_FOUND` 等在服务端被折叠）：

| store 层 | 服务端处理 | 客户端看到的 |
|---|---|---|
| `store_file_get` 返回 `-1`（DB 错） | 多数 handler 直接 `return`，**不发包** | 无响应 → 客户端必须自己超时 |
| `store_file_get` 返回 `0`（不存在） | `RC_NO_FILE` | 0x000A |
| `store_file_*` 写失败（`!= 0`） | `RC_BUSY` | 0x000D |
| `store_file_set_state` 里 `state > FS_ABORTED` | 返回 -1 | 同上 `RC_BUSY`（`store_mysql.c:2746`） |

文件带可能收到的 RC（`ccp.h:103-125`）：`RC_OK 0x0000`、`RC_BAD_PARAM 0x0001`、`RC_NOT_FRIEND 0x0006`、`RC_BUSY 0x000D`、`RC_VERSION_UNSUPPORT 0x000E`、`RC_NO_FILE 0x000A`、`RC_DIGEST_MISMATCH 0x000B`、`RC_FILE_REJECTED 0x000C`、`RC_FILE_NOT_READY 0x0013`、`RC_FILE_OFFSET 0x0014`、`RC_FILE_STORAGE 0x0015`、`RC_FILE_TOO_LARGE 0x0016`。

### 0.6 file_record 记录布局（唯一一个被复用的记录）

`put_file_item`（`server.c:1289-1306`），出现在 0x0603 / 0x060A / 0x0612 的列表里：

| tag | 类型 | 含义 / 取值 |
|---|---|---|
| `0x01` | u64 | `file_id` |
| `0x02` | u64 | `from_uid`（发送方） |
| `0x03` | u64 | `to_uid`（接收方） |
| `0x04` | bytes，长度 = 名字实际字节数（**`tlv_put_bytes` 而非 `tlv_put_str`**，无 NUL；≤255） | 文件名（basename，UTF-8） |
| `0x05` | u64 | `size` 总字节数 |
| `0x06` | bytes(32) | 全文件 SHA-256 |
| `0x07` | u8 | `state`：`FS_UPLOADING 0` / `FS_READY 1` / `FS_DOWNLOADING 2` / `FS_COMPLETED 3` / `FS_ABORTED 4`（`ccp.h:152-156`） |
| `0x08` | u64 | `upload_offset` |
| `0x09` | u64 | `download_offset` |
| `0x0A` | u64 | `expire_ms`（服务端墙钟，过期即被 sweep 掉） |

`mode`（`FM_RELAY 0x01`，`ccp.h:151`）**不在记录里**，只在 0x0602 的 `0x03` 出现一次。

gui_client 解析同一记录用 `tlv_get_str(0x04, name, 256)`（`gui_client.c:1330`）——能读 `tlv_put_bytes` 的产物，前提是没有 NUL；**反过来客户端往 0x04 塞 NUL 会让对端解析失败**。gui_client 要求 0x01~0x0A **十个 tag 全部存在**且 `file_id != 0`，否则整条记录丢弃（`gui_client.c:1327-1337`）。

### 0.7 常量

```
CCP_HDR_LEN        14
CCP_MAX_BODY       1048576          ccp.h:10
CCP_MAX_FRAG       60000            ccp.h:11
CCP_CHUNK_SIZE     = CCP_MAX_FRAG   ccp.h:12   ← 分片载荷上限，见 §6.1
CCP_WINDOW_DEF     1                ccp.h:13   ← 窗口恒为 1
CCP_MAX_FILE_SIZE  100 MiB          ccp.h:14
CCP_MAX_FILE_ITEMS 64               ccp.h:16
```

---

## 1. 命令逐条规格

### 1.1 `CMD_FILE_OFFER_REQ` = 0x0601 · C→S · 需要 NEED_ACK：**否**

handler `on_file_offer`（`server.c:1397`），dispatch `server.c:1898`（回显请求 seq）。

请求体（**tag 顺序无所谓，服务端按 tag 扫**；`server.c:1404-1408`）：

| tag | 类型 | 必填 | 含义 / 取值范围 | 缺失/非法时服务端行为 |
|---|---|---|---|---|
| `0x01` | u64 | **是** | `to_uid` 接收方，非 0 | `!=1` 或 `to==0` → `RC_BAD_PARAM`（`server.c:1404,1409`） |
| `0x02` | str | **是** | 文件名 basename，UTF-8，**1..255 字节**（缓冲 `name[256]`，`tlv_get_str` 对 `len>=256` 返回 -2） | 缺失/空/≥256 → `RC_BAD_PARAM` |
| `0x03` | u64 | **是** | `size` 总字节数，`0 .. 100 MiB` | 缺失 → `RC_BAD_PARAM`；`> CCP_MAX_FILE_SIZE` → `RC_FILE_TOO_LARGE`（`server.c:1412-1414`）。**size==0 被接受**，无 `!size` 校验 |
| `0x04` | bytes(32) | **是** | 全文件 SHA-256，**必须恰好 32 字节** | `dlen != 32` → `RC_BAD_PARAM`（`server.c:1407`） |
| `0x05` | u8 | 否 | 传输模式，客户端只会写 `FM_RELAY 0x01` | 用 `< 0` 判定，即只有**长度≠1**才 `RC_BAD_PARAM`；**值被完全忽略**——服务端硬写 `f.mode = FM_RELAY`（`server.c:1440`）。传 0x02 也照样按 relay 存 |

响应 `CMD_FILE_OFFER_RESP` = **0x0602**，S→C，seq 回显：

| tag | 类型 | 出现条件 | 含义 |
|---|---|---|---|
| `0x01` | u16 | 总是 | `rc` |
| `0x02` | u64 | 仅 `rc==RC_OK` | **`file_id`**，之后所有帧的关联键 |
| `0x03` | u8 | 仅 `RC_OK` | `mode`，恒 `FM_RELAY`（`server.c:1471`） |
| `0x04` | u64 | 仅 `RC_OK` | `expire_ms`（`server.c:1472`） |

`server.c:1467-1473`。失败路径 **只发 `0x01` 一个 tag**：`RC_BUSY`（`server.c:1450`，insert 失败）、`RC_FILE_STORAGE`（`server.c:1460`，`fopen(path,"wb")` 失败）。

错误码与客户端处置：

| rc | 触发 | 客户端应做 |
|---|---|---|
| `RC_BAD_PARAM` | tag 缺 / 长度错 / 名字非法 | 视为本地 bug，修参数再发，不重试 |
| `RC_FILE_TOO_LARGE` | size > 100 MiB | 直接失败，提示用户 |
| `RC_NOT_FRIEND` | `store_friend_exists != 1`（`server.c:1416-1419`） | 失败；**没有"给陌生人发文件"路径** |
| `RC_BUSY` | 好友查询 DB 错、`store_file_pending_count` 错（`server.c:1425`）、或对方待取列表已满 64 条（`server.c:1428-1430`） | 退避重试；列表满则提示"对方待取文件已满" |
| `RC_FILE_STORAGE` | 路径生成失败 / 落盘文件打不开 | 可重试一次，仍失败则放弃 |

副作用：成功后立即给接收方推 `0x0603`（`server.c:1475`），**不管对方在不在线、也不等 accept**。

参考客户端写入顺序：`0x01 peer_uid, 0x02 name, 0x03 size, 0x04 digest, 0x05 FM_RELAY`（`gui_client.c:2411-2413`）。应答处理要求 `0x02 fid` 存在且非 0（`gui_client.c:1627-1628`），拿到就直接开始上传（`gui_client.c:1631-1635`）。

---

### 1.2 `CMD_FILE_OFFER_NOTIFY` = 0x0603 · **S→C（通知，无请求）**

`send_file_summary`（`server.c:1308-1319`），seq = `next_seq()`（`server.c:1324`）。

| tag | 类型 | 含义 |
|---|---|---|
| `0x01` | list\<file_record\> | `count` 恒为 1（`tlv_list_set_count(...,1)`，`server.c:1315`）；记录布局见 §0.6 |
| `0x02` | u64 | 服务端 `now_ms()`（`server.c:1316`） |

**【注意 tag 不对称】** 这里列表在 `0x01`；而 0x0612 的列表在 `0x02`、0x060A 的列表在 `0x02`。别共用一个解析函数写死 tag。

发送时机共两次，接收方必须幂等去重：
1. offer 成功时，`state = FS_UPLOADING`（`server.c:1475`）。
2. 发送方 complete 校验通过时，`state = FS_READY`（`server.c:1728`）。

gui_client 用 `f->prompted` 标志保证只弹一次接受对话框（`gui_client.c:1997-1998`），第二次通知只更新状态（`gui_client.c:1993-1996`）。

---

### 1.3 `CMD_FILE_ACCEPT_REQ` = 0x0604 · C→S（只有接收方能发）· NEED_ACK：**否**

handler `on_file_accept`（`server.c:1488`），dispatch `server.c:1899`，回显 seq。

| tag | 类型 | 必填 | 含义 | 缺失/非法 |
|---|---|---|---|---|
| `0x01` | u64 | **是** | `file_id` | `!=1` → 回 `RC_BAD_PARAM`，且响应里 `0x02` 回显的是解析到的残值（未带上时是 **0**，`server.c:1490,1496`） |
| `0x02` | u8 | **是** | `accept`：**只允许 0 或 1** | `!=1` 或 `>1` → `RC_BAD_PARAM`（`server.c:1495`）。写 `0xFF` 表示"取消"是**无效**的 |

响应 `CMD_FILE_ACCEPT_RESP` = **0x060B**（**不是 0x0605**，见 §1 命令表）：

| tag | 类型 | 含义 |
|---|---|---|
| `0x01` | u16 | `rc` |
| `0x02` | u64 | `file_id` |

同一条 0x060B **会发给两个人**：
- 接收方：回显其请求 seq（`server.c:1517`）；
- **发送方**：`seq = next_seq()`，`rc` 恒 `RC_OK`（`server.c:1518-1519`），仅在发送方在线时。

拒绝路径（`accept == 0`）：置 `FS_ABORTED`（失败 → 只回 `0x01 RC_BUSY`，`server.c:1506-1508`）→ 删服务端暂存文件 `remove(f.path)`（`server.c:1510`）→ 清 download 记录 → 回 `rc = RC_FILE_REJECTED`（`server.c:1513`）→ 给发送方推 `0x0608`，`reason = FA_USER`，`both = 0`（`server.c:1514`）。

其它 rc：

| rc | 触发 | 客户端处置 |
|---|---|---|
| `RC_NO_FILE` | 记录不存在 / **本人不是 `to_uid`** / state 已是 `FS_COMPLETED` 或 `FS_ABORTED`（`server.c:1500-1502`） | 收尾，标记该传输已结束 |
| `RC_BUSY` | `store_file_get` 返回 <0（`server.c:1502`） | 重试 |
| `RC_FILE_REJECTED` | 正常结果，不是故障 | gui_client 专门白名单：不当错误（`gui_client.c:1405-1413`） |

拒绝时接收方**只拿到 `0x060B {0x01 RC_FILE_REJECTED, 0x02 fid}` 这一帧，不会再收到 0x0608**：`file_abort_notify(..., both=0)` 只向对端（发送方）推 abort（`server.c:1514` → `server.c:1378-1386`）。
**【易错】accept 不 gate 上传。** 服务端在 offer 成功那一刻就开始接收数据，对方接不接受只决定对方自己何时下载（`gui_client.c:1738` 注释）。发送方只有 `owner_is_self` 的 0x060B 会走 `fail_file`（`gui_client.c:1743-1747`）；此时服务端暂存文件已被删，后续上传分片会拿到 `RC_NO_FILE`。

gui_client 写序：`0x01 fid, 0x02 accept?1:0`（`gui_client.c:2013`）。

---

### 1.4 `CMD_FILE_DATA` = 0x0605 · **双向** · NEED_ACK：**否**（但每片必有 0x0606）

#### (a) C→S 上传方向（发送方 → 服务端）

handler `on_file_data`（`server.c:1536`），dispatch `server.c:1900`——**handler 签名里没有 seq**，故响应 seq 用 `next_seq()`，与请求 seq 无关。

| tag | 类型 | 必填 | 含义 / 取值 | 校验 |
|---|---|---|---|---|
| `0x01` | u64 | **是** | `file_id` | 任一 tag 缺失/长度错，或 `store_file_get != 1` → **直接 `return`，一个包都不发**（`server.c:1543-1548`） |
| `0x02` | u8 | **是** | `direction`，上传必须 `FD_UPLOAD = 0x01` | `!= FD_UPLOAD` → `0x0606 rc = RC_NO_FILE`（`server.c:1549-1552`） |
| `0x03` | u64 | **是** | **本片起点 offset**，必须**严格等于服务端记录的 `upload_offset`** | `offset != f.upload_offset` → `RC_FILE_OFFSET`（`server.c:1554-1556`）。**没有"客户端可自选位置"的余地** |
| `0x04` | u8 | **是** | `last`，只允许 0/1 | `>1` → 视为参数非法（走 `!=1`/`>1` 的 return 分支，`server.c:1546`）；`(last!=0) != (end==size)` → `RC_FILE_OFFSET`（`server.c:1560-1562`） |
| `0x05` | bytes | **是** | 载荷，`0 .. 60000` 字节 | `dlen > CCP_CHUNK_SIZE` 或 `offset > size` 或 `offset+dlen > size` → `RC_FILE_OFFSET`（`server.c:1554-1556`）。注意 `tlv_put_raw` 允许 `n=0`（`tlv.c:53`） |

落盘：`fopen(path, offset==0 ? "wb" : "r+b")` + `seek(offset)` + 写 + `fflush` + `fclose`（`server.c:1564-1577`）；失败 → `RC_FILE_STORAGE`；DB 进度写失败 → `RC_BUSY`（`server.c:1582-1584`）。成功 → `RC_OK`。
另外 4 个前置条件任一不满足都回 `RC_NO_FILE`（`server.c:1549-1551`）：不是 `from_uid`、`state != FS_UPLOADING`、`expire_ms <= now`。

#### (b) S→C 下载方向（服务端 → 接收方）

`send_file_chunk`（`server.c:1613-1655`），**同一组 5 个 tag，顺序一致**（`server.c:1646-1650`）：`0x01 file_id, 0x02 direction = FD_DOWNLOAD(0x02), 0x03 offset = f.download_offset, 0x04 last = (offset+want == size), 0x05 data`；seq = `next_seq()`（`server.c:1651`）。`want = min(size - offset, CCP_CHUNK_SIZE)`（`server.c:1622-1623`）。
前置：`state ∈ {FS_READY, FS_DOWNLOADING}` 否则不发（`server.c:1615`）；`offset == size` → 直接走完成流程（`server.c:1618-1620`）；读盘失败/内存不足 → `abort_file(..., FA_STORAGE, both=1)`（`server.c:1626,1640`）。

#### (c) 参考客户端

写序 `0x01 fid, 0x02 FD_UPLOAD, 0x03 offset, 0x04 last, 0x05 data`，`last` 由 `w->b + got == w->d` 算出（`gui_client.c:570-574`），载荷从 `CCP_CHUNK_SIZE` 大小的缓冲区读（`gui_client.c:549-550`）。
读下载分片要求五个 tag 全在（`gui_client.c:2427-2429`）并**逐条复算服务端的全部校验**：`direction==FD_DOWNLOAD`、`stage==RFS_DOWNLOADING`、`offset == 本地 download_offset`、`dlen <= CCP_CHUNK_SIZE`、`offset+dlen <= size`、`last` 与末片一致——任一不符就 `0x0608 reason=FA_STORAGE` 并失败（`gui_client.c:2433-2437`）。

---

### 1.5 `CMD_FILE_DATA_ACK` = 0x0606 · **双向** · 无请求应答 seq 关系

#### (a) S→C

`send_file_data_ack`（`server.c:1522-1534`），seq = `next_seq()`：

| tag | 类型 | 含义 |
|---|---|---|
| `0x01` | u64 | `file_id` |
| `0x02` | u8 | `direction`（`FD_UPLOAD` / `FD_DOWNLOAD`） |
| `0x03` | u64 | **该方向的"服务端累计已确认偏移"**，不是本片起点：`direction==FD_UPLOAD ? f.upload_offset : f.download_offset`（`server.c:1529`） |
| `0x04` | u16 | `CCP_WINDOW_DEF = 1`（`server.c:1530`） |
| `0x05` | u16 | `rc` |

上传各 rc：`RC_NO_FILE` / `RC_FILE_OFFSET` / `RC_FILE_STORAGE` / `RC_BUSY` / `RC_OK`（见 §1.4a）。

#### (b) C→S（接收方确认下载分片）

handler `on_file_data_ack`（`server.c:1657`），dispatch `server.c:1901`（无 seq，无响应）。

| tag | 类型 | 必填 | 含义 |
|---|---|---|---|
| `0x01` | u64 | **是** | `file_id` |
| `0x02` | u8 | **是** | `direction`，服务端只处理 `FD_DOWNLOAD` |
| `0x03` | u64 | **是** | **写完本片后的新累计偏移**（= 该片 offset + dlen），必须 **恰好等于服务端 `g_downloads[].sent_end`** |
| `0x04` | u16 | 否 | 写了也没人读（`server.c:1663-1666` 只取 0x01/0x02/0x03/0x05） |
| `0x05` | u16 | **是** | `rc`，**必须 `== RC_OK`** |

`0x01/0x02/0x03/0x05` 任一缺失或长度错，或 `rc != RC_OK`，或记录查不到 → **静默 return，整条下载永久停住**（`server.c:1663-1667`）。**【易错】省略 0x05 比写错 0x05 更糟：完全没反应。**

后续校验与副作用：
- `direction==FD_UPLOAD` 且本人是 `from_uid` → 忽略（`server.c:1668`）：发送方自己上传的 ack 回声不会被当成下载进度。
- 必须 `direction==FD_DOWNLOAD && f.to_uid == self && state == FS_DOWNLOADING`（`server.c:1670-1671`）。
- 无 in-flight 记录，或 `offset == tx->acked`（重复 ack）→ 忽略（`server.c:1672`）。
- `offset != tx->sent_end || offset <= f.download_offset || offset > f.size` → 若 `offset > f.download_offset` 则回一帧 `FD_DOWNLOAD + RC_FILE_OFFSET`，否则**静默**（`server.c:1673-1679`）。注释说明这多见于服务端重启丢了发送记录。
- 正常：`store_file_set_download(fid, offset, FS_DOWNLOADING)` → `offset == size` 则走完成（0x060C + 0x0613），否则**立刻推下一片 0x0605**（`server.c:1680-1688`）。这就是流水线驱动：**下一片只由上一片的 ack 触发**。

#### (c) 窗口 / 流控

`CCP_WINDOW_DEF = 1`（`ccp.h:13`）在两处硬编码发出（`server.c:1530`、`server.c:1806`），且服务端每帧只发一片、只在 ack 后发下一片。gui_client 因此用两个布尔量把每个文件槽变成串行状态机：上传 `awaiting_ack`（置 1 于 `gui_client.c:1843`，清零于 `gui_client.c:2509`）、下载 `awaiting_write`（置 1 于 `gui_client.c:2443`，清零于 `gui_client.c:2455/2499`）。**`queue_upload_next` 在 `awaiting_ack` 为真时直接返回**（`gui_client.c:1832`），不会双发。

---

### 1.6 `CMD_FILE_COMPLETE` = 0x0607 · C→S（发送方）· NEED_ACK：**否**

handler `on_file_complete`（`server.c:1691`），dispatch `server.c:1902`，回显 seq。

| tag | 类型 | 必填 | 含义 | 校验 |
|---|---|---|---|---|
| `0x01` | u64 | **是** | `file_id` | 缺失 / 长度错 / 记录查不到 → `0x060C rc = RC_NO_FILE`（`server.c:1697-1701`） |
| `0x02` | bytes(32) | **是** | **声明的全文件摘要**，必须**恰好 32 字节** | `dlen != 32` → `RC_NO_FILE`（注意：不是 `RC_DIGEST_MISMATCH`，`server.c:1698-1700`） |

响应 `CMD_FILE_COMPLETE_RESP` = **0x060C**（回显 seq）：

| tag | 类型 | 出现条件 | 含义 |
|---|---|---|---|
| `0x01` | u16 | 总是 | `rc` ∈ `RC_OK / RC_NO_FILE / RC_FILE_NOT_READY / RC_DIGEST_MISMATCH / RC_BUSY` |
| `0x02` | u64 | `RC_OK/RC_DIGEST_MISMATCH/RC_BUSY` 路径 | `file_id`（`RC_NO_FILE` 路径只有 `0x01`，`server.c:1691-1701` 用 `send_result`） |
| `0x03` | bytes(32) | 同上 | **服务端重算**出的摘要；**重算失败时是全 0**（`calculated[32] = {0}`，`server.c:1708`） |
| `0x04` | u8 | 同上 | `state`，`FS_READY(1)` 或 `FS_ABORTED(4)`（`server.c:1716-1719`） |

服务端重算：`sha256_file(f.path, f.size, calculated)`——流式读整个暂存文件，**且要求实际字节数严格等于 `expected_size`，多一个字节都算失败**（`server.c:1334-1363`，尤其 `1345` 和 `1357-1360` 的 `fgetc != EOF` 判尾）。必须 `calculated == declared` **且** `calculated == 记录里的 f.digest` 才 `RC_OK`（`server.c:1710-1711`，`digest_equal` 是常量时间比较，`server.c:158-163`）。
非 `RC_OK` → `abort_file(..., FA_DIGEST 或 FA_STORAGE, both=1)`（`server.c:1714-1716`）：`RC_BUSY` 对应 `FA_STORAGE`，其余对应 `FA_DIGEST`。

前置条件（`server.c:1703-1706`）→ `RC_FILE_NOT_READY`：不是 `from_uid`、`state != FS_UPLOADING`、或 **`upload_offset != size`（还没传完）**。
`RC_OK` 后：state → `FS_READY`，并给接收方再推一帧 `0x0603`（`server.c:1728`）。

**【关键】0x060C 有第二个、语义完全不同的来源**：`file_download_complete` 在接收方收完最后一帧时给**接收方**也发一帧 0x060C，`seq = next_seq()`，只带 `0x01 rc=RC_OK, 0x02 file_id, 0x03 digest`，**没有 0x04 state**（`server.c:1595-1601`）。
→ 客户端必须按 **cmd + file_id + 自己是不是发送方** 三要素分流。gui_client 正是这么做的：`owner_is_self` 走 `RQ_FILE_COMPLETE` 应答（`gui_client.c:1648-1656`），`!owner_is_self` 走 unsolicited 分支（`gui_client.c:1748-1769`），并在 seq 匹配阶段用 `0x02 fid` 二次校验（`gui_client.c:2650-2659`）。

---

### 1.7 `CMD_FILE_ABORT` = 0x0608 · **双向，无响应**

#### (a) C→S

`on_file_abort`（`server.c:1731`），dispatch `server.c:1903`（无 seq，**不回任何东西**）。

| tag | 类型 | 必填 | 含义 | 缺失时 |
|---|---|---|---|---|
| `0x01` | u64 | **是** | `file_id` | 缺失/长度错 → 静默丢弃（`server.c:1736`） |
| `0x02` | u16 | **否** | 中止原因 `FA_*` | **默认 `FA_USER = 0x01`**（`server.c:1734` 先赋初值，且只在 `== -1` 即长度非法时丢弃；tag 完全不存在时保留默认值） |

其余静默丢弃条件（`server.c:1738-1740`）：记录查不到、本人既非 `from_uid` 也非 `to_uid`、`state == FS_COMPLETED`。
执行：`abort_file(&f, c->user_id, reason, both=0)`（`server.c:1742`）→ 置 `FS_ABORTED` + `remove(path)` + 清所有连接上该 fid 的 download 记录（`server.c:1388-1395`）→ **只给对端**推一帧 0x0608（`both=0` 时发起方自己不会收到回声，`server.c:1378-1386`）。

#### (b) S→C（通知）

`send_file_abort`（`server.c:1365-1375`），seq = `next_seq()`：`0x01 u64 file_id` + `0x02 u16 reason`。

服务端使用的 `FA_*`（`ccp.h:161-164`）：

| 值 | 名称 | 服务端发出点 |
|---|---|---|
| `0x01` | `FA_USER` | 接收方点"拒绝"（`server.c:1514`）；客户端缺省（`server.c:1734`） |
| `0x02` | `FA_DIGEST` | complete 校验失败（`server.c:1715`） |
| `0x03` | `FA_STORAGE` | 下载读盘/分配失败（`server.c:1626,1640`）；complete 时状态写库失败（`server.c:1715`） |
| `0x04` | `FA_TIMEOUT` | 过期清扫（`server.c:1952`） |

`both=1`（非本人操作导致的中止）时**发起方也会收到** 0x0608（`server.c:1385`）。gui_client 收到后把槽位置为 `LFS_FAILED`（自己发）或 `RFS_REJECTED`（对方发），清 `awaiting_ack/awaiting_write`（`gui_client.c:2693-2703`）。

---

### 1.8 `CMD_FILE_RESUME_REQ` = 0x0609 · C→S · NEED_ACK：**否**

handler `on_file_resume`（`server.c:1745`），dispatch `server.c:1904`，回显 seq。详见 §3。

| tag | 类型 | 必填 | 含义 |
|---|---|---|---|
| `0x01` | u64 | **是** | `file_id`；缺失/长度错 → `0x060A rc=RC_NO_FILE`（`server.c:1751-1755`） |
| `0x02` | u8 | **是** | `direction`：`FD_UPLOAD 0x01` 或 `FD_DOWNLOAD 0x02`；其它值 → `RC_BAD_PARAM`（`server.c:1792`） |
| `0x03` | str | **仅 FD_DOWNLOAD 必填** | 本地保存绝对路径，非空（`server.c:1771-1772`）。**服务端只用它做"存在性检查"，既不落库也不在任何响应里回显**——纯客户端元数据。缺失 → `RC_NO_FILE`/`RC_FILE_NOT_READY`（`server.c:1773-1774`） |
| `0x04` | u64 | 否（仅下载读） | `local_have` = 本地已有字节数。`> size` → `RC_BAD_PARAM`（`server.c:1765-1767`）。**缺失表示"不声明"，服务端保持自己记录的 offset**（`server.c:1764,1777-1785`，详见 §3）。上传方向完全不读这个 tag |

---

### 1.9 `CMD_FILE_RESUME_RESP` = 0x060A · S→C（回显 seq）

`server.c:1796-1808`：

| tag | 类型 | 含义 |
|---|---|---|
| `0x01` | u16 | `rc`，本帧恒 `RC_OK`（非 OK 时改发 `CMD_ERROR`） |
| `0x02` | list\<file_record\> | `count` 恒 1；记录里的 `upload_offset`/`download_offset`/`state` 即服务端权威进度 |
| `0x03` | u8 | 回显请求的 `direction` |
| `0x04` | u64 | **权威续传起点**：`direction==FD_UPLOAD ? f.upload_offset : f.download_offset`（`server.c:1804-1805`） |
| `0x05` | u16 | `CCP_WINDOW_DEF = 1`（`server.c:1806`） |
| `0x06` | u64 | 服务端 `now_ms()`（`server.c:1807`） |

编码失败 → `CMD_ERROR + RC_BUSY + cmd=0x0609`（`server.c:1808`）。
副作用：`direction==FD_DOWNLOAD` 时清掉旧 `download_tx` 并**立即推第一片 0x0605**（`server.c:1811-1815`）；`FD_UPLOAD` 无副作用，等客户端自己发 0x0605。

---

### 1.10 `CMD_FILE_PENDING_REQ` = 0x0611 · C→S · NEED_ACK：**否**

handler `on_file_pending`（`server.c:1820`），dispatch `server.c:1905`，签名 `(conn_t *c, uint32_t seq)`——**请求体被完全忽略，一个 tag 都不读**。gui_client 发的是**空 body**（`gui_client.c:1250-1254`）。
**【不存在】本命令没有任何请求参数，也没有分页字段。** 见 §4。

---

### 1.11 `CMD_FILE_PENDING_RESP` = 0x0612 · S→C（回显 seq）

`server.c:1832-1842`：

| tag | 类型 | 含义 |
|---|---|---|
| `0x01` | u16 | `rc`：`RC_OK` 或 `RC_BUSY`（后者**只有这一个 tag**，`server.c:1829`） |
| `0x02` | list\<file_record\> | `count = n + m`，**两个来源拼在同一张列表里** |
| `0x03` | u64 | 服务端 `now_ms()` |

列表 = 前 `n` 条「我以 `to_uid` 身份待取」+ 后 `m` 条「我以 `from_uid` 身份未结束」，**没有分段 tag**，客户端必须按 `from_uid == 自己的 uid` 拆（`server.c:1822-1823` 注释；`gui_client.c:1974-1975` 正是这样分 `owner_is_self`）。
编码失败 → `CMD_ERROR + RC_BUSY + cmd=0x0611`（`server.c:1841`）。

---

### 1.12 `CMD_FILE_DOWNLOAD_DONE_NOTIFY` = 0x0613 · S→C（发给**发送方**）

`file_download_complete`（`server.c:1602-1609`），seq = `next_seq()`：

| tag | 类型 | 含义 |
|---|---|---|
| `0x01` | u64 | `file_id` |
| `0x02` | u64 | 完成时刻 `now_ms()` |

只在**发送方此刻在线**时才发（`conn_by_user` 查不到就跳过，`server.c:1602`）。紧跟着服务端 `remove(f.path)` 删掉暂存文件（`server.c:1610`），state 已是 `FS_COMPLETED` → **该文件永远无法二次下载**（0x0604/0x0609 都会拿到 `RC_NO_FILE`）。gui_client 收到只把槽位置 `LFS_DONE`（`gui_client.c:2704-2711`）。

### 1.13 命令总表

| cmd | 名称 | 方向 | 回显 seq | 对应命令 |
|---|---|---|---|---|
| `0x0601` | FILE_OFFER_REQ | C→S | — | → `0x0602` |
| `0x0602` | FILE_OFFER_RESP | S→C | 是 | |
| `0x0603` | FILE_OFFER_NOTIFY | S→C | 否（`next_seq`） | |
| `0x0604` | FILE_ACCEPT_REQ | C→S | — | → `0x060B` |
| `0x0605` | FILE_DATA | **双向** | **否**（ack 用 `next_seq`） | → `0x0606` |
| `0x0606` | FILE_DATA_ACK | **双向** | 否 | 驱动下一片 |
| `0x0607` | FILE_COMPLETE | C→S | — | → `0x060C` |
| `0x0608` | FILE_ABORT | **双向，无响应** | 否 | |
| `0x0609` | FILE_RESUME_REQ | C→S | — | → `0x060A` |
| `0x060A` | FILE_RESUME_RESP | S→C | 是 | |
| `0x060B` | FILE_ACCEPT_RESP | S→C | 接收方=是 / 发送方=否 | |
| `0x060C` | FILE_COMPLETE_RESP | S→C | 发送方=是 / 接收方=否 | 一个 cmd 两种布局 |
| `0x0611` | FILE_PENDING_REQ | C→S（空 body） | — | → `0x0612` |
| `0x0612` | FILE_PENDING_RESP | S→C | 是 | |
| `0x0613` | FILE_DOWNLOAD_DONE_NOTIFY | S→C | 否 | |
| `0x060E/0x060F/0x0610` | **未分配**（`ccp.h:83-97` 里没有） | | | 落到 dispatch `default` → `RC_VERSION_UNSUPPORT` |

**编号陷阱**：`ACCEPT_RESP = 0x060B`（不是 0x0606）、`DATA_ACK = 0x0606`、`COMPLETE_RESP = 0x060C`。应答号与请求号**不成 +1 关系**，别用 `cmd+1` 推。

---

## 2. 传输时序

### 2.1 发送方完整时序

```
[0] 本地 SHA-256（不在协议里，但 digest 来自这里）
[1] C→S 0x0601 seq=X  {0x01 to,0x02 name,0x03 size,0x04 digest,0x05 FM_RELAY}
[2] S→C 0x0602 seq=X  {0x01 RC_OK,0x02 fid,0x03 mode,0x04 expire_ms}
      rc!=RC_OK → 终止。记下 fid。state 本地置「上传中」
[3] 循环，一次一片，严格串行（窗口=1）：
    C→S 0x0605 seq=客户端自增（与服务端无关） {0x01 fid,0x02 FD_UPLOAD,0x03 off,0x04 last,0x05 data}
    S→C 0x0606 seq=next_seq()                 {0x01 fid,0x02 FD_UPLOAD,0x03 新累计偏移,0x04 win=1,0x05 rc}
      rc==RC_OK   → off = 0x03 值，发下一片
      rc==RC_FILE_OFFSET → 0x03 是服务端权威偏移；gui_client 选择直接失败（见 §3.4）
      rc==RC_NO_FILE / RC_FILE_STORAGE / RC_BUSY → 失败
      超时未收到 0x0606 → 必须自行失败（记录被删时服务端**一句都不回**）
[4] upload_offset == size 时：C→S 0x0607 seq=W {0x01 fid,0x02 digest32}
[5] S→C 0x060C seq=W {0x01 rc,0x02 fid,0x03 服务端算的digest,0x04 state}
      rc==RC_OK && 0x03 == 本地 digest && 0x04==FS_READY → 等对方下载
      rc==RC_DIGEST_MISMATCH → 已被服务端 abort，失败
      【注意】此帧的 seq 回显 W；接收方那帧 0x060C 的 seq 是 next_seq()，两者靠 fid+角色区分
[6] S→C 0x0606 之外的旁路通知（seq 均为 next_seq，与前面任何 seq 无关）：
      0x060B {0x01 RC_OK,0x02 fid}   对方点了接受（server.c:1519）
      0x060B {0x01 RC_FILE_REJECTED,0x02 fid} + 0x0608 {0x01 fid,0x02 FA_USER} 对方拒绝
      0x060C {0x01 RC_OK,0x02 fid,0x03 digest}  无 0x04，表示对方已收完
      0x0613 {0x01 fid,0x02 now_ms}  对方下载完成，服务端已删暂存
      0x0608 {0x01 fid,0x02 FA_*}    传输被中止
```

### 2.2 接收方时序

```
[1] S→C 0x0603 seq=next  {0x01 list[file_record] count=1, 0x02 now_ms}
      此时 state 多为 FS_UPLOADING（字节还在上传）——这是正常的，不代表可以下载
[2] 用户点接受 → C→S 0x0604 seq=Y {0x01 fid, 0x02 1}
[3] S→C 0x060B seq=Y {0x01 RC_OK, 0x02 fid}
      拒绝：0x0604 {0x02 = 0} → 0x060B {0x01 RC_FILE_REJECTED}，自己也会收到 0x0608? 不：
      both=0，只有发送方收到 0x0608（server.c:1385,1514）
[4] 用户选保存路径 → C→S 0x0609 seq=V {0x01 fid,0x02 FD_DOWNLOAD,0x03 本地绝对路径,0x04 local_have}
[5] S→C 0x060A seq=V {0x01 RC_OK,0x02 list,0x03 FD_DOWNLOAD,0x04 起始 offset,0x05 win=1,0x06 now}
      客户端必须把自己的 download_offset 强制对齐到 0x04
[6] 循环，严格串行（服务端每收一帧 ack 才发下一片）：
    S→C 0x0605 seq=next {0x01 fid,0x02 FD_DOWNLOAD,0x03 off,0x04 last,0x05 data}
      本地校验 off == 自己的 download_offset，落盘 + fflush + close
    C→S 0x0606 seq=客户端自增 {0x01 fid,0x02 FD_DOWNLOAD,0x03 off+len,0x04 win=1,0x05 RC_OK}
      【不能省 0x05，不能提前 ack（写盘失败就别 ack）】
[7] S→C 0x060C seq=next {0x01 RC_OK,0x02 fid,0x03 digest}（无 0x04）
      → 服务端已删暂存，此后不可重下
[8] 客户端**自己**对本地文件重算 SHA-256，与 [5] 记录里的 0x06 / [7] 的 0x03 比对
      （gui_client.c:2468-2473 触发重算，1757-1766 才认定 DONE）
```

### 2.3 seq 语义速查

| 帧 | seq |
|---|---|
| `0x0602 / 0x060B(→接收方) / 0x060C(→发送方) / 0x060A / 0x0612` | **回显请求 seq** |
| `0x0603 / 0x0606 / 0x0605(下载) / 0x0608(S→C) / 0x060B(→发送方) / 0x060C(→接收方) / 0x0613` | **服务端 `next_seq()` 自增** |
| `0x0605(上传) / 0x0606(接收方) / 0x0608(C→S)` | 客户端自己的计数器 |

推论：服务端通知的 seq 与客户端任何请求都对不上，但 `next_seq()` 的取值**可能与客户端某个 seq 数值巧合相等**——所以 **不能用「seq 命中」单独判定应答**。gui_client 的做法是「seq 命中 **且** `expected_response(kind) == cmd` **且**（对 0x060B/0x060C）`0x02 fid` 与角色匹配」三重校验（`gui_client.c:2645-2668`）。

---

## 3. 断点续传（0x0609 / 0x060A）

### 3.1 两个方向语义完全不同

| | `FD_UPLOAD = 0x01`（发送方） | `FD_DOWNLOAD = 0x02`（接收方） |
|---|---|---|
| 谁能发 | 只有 `from_uid`，且 `state` 必须是 `FS_UPLOADING`，否则 `RC_NO_FILE`（`server.c:1757-1760`） | 只有 `to_uid`，`state ∈ {FS_READY, FS_DOWNLOADING}`；否则 `FS_UPLOADING → RC_FILE_NOT_READY`，其余 → `RC_NO_FILE`（`server.c:1769-1775`） |
| `0x03` 路径 | **不读** | **必带且非空**，但内容不被使用（`server.c:1771`） |
| `0x04` local_have | **不读** | 读，可选（`server.c:1764`） |
| 服务端可否回退进度 | **不可以，任何情况下都不会改 `upload_offset`** | **只允许向前回退（往小调）**，见 §3.2 |
| 之后谁推动 | 客户端自己发 0x0605（起点 = 0x060A 的 `0x04`） | 服务端立即推 0x0605（`server.c:1814`） |

→ 发送方续传的 offset 协商是**单向宣告**：服务端给多少，客户端就从多少接着传，没有议价空间。
→ `FS_COMPLETED` / `FS_ABORTED` 的记录，两个方向都拿不到 resume（download 走 `RC_NO_FILE`，upload 走 `RC_NO_FILE`）。

### 3.2 偏移协商规则（下载方向，`server.c:1763-1790`）

```
has_local = tlv_get_u64(0x04)      // 1=带且合法, 0=没带, -1=带但长度≠8
if (has_local == -1 || local_have > f.size)  → RC_BAD_PARAM      // 1765-1767
if (has_local == 1 && local_have < f.download_offset)            // 1779
        store_file_set_download(fid, local_have, 原state)        // 成功则 f.download_offset = local_have
        // 写库失败 → RC_BUSY                                     // 1780-1782
// 其余情况（没带 0x04 / local_have >= 服务端记录）→ 服务端保持自己的 download_offset 不变
if (state != FS_DOWNLOADING) store_file_set_state(fid, FS_DOWNLOADING)  // 失败 → RC_BUSY // 1786-1788
```

三条要点：
1. **不带 `0x04` 是合法的**，含义是「我不声明本地长度，按你的记录续」。注释明说：只有明确声明更短时才回退，否则该文件永远传不完（`server.c:1777-1778`）。
2. **只能往小调，不能往大调。** 客户端报 `local_have = 999999`（超过服务端记录）不会让服务端前进，服务端仍从旧 `download_offset` 发——客户端若本地实际没那么多就会收到对不上号的分片。
3. `local_have > size` 是硬错误（`RC_BAD_PARAM`），不是 clamp。

gui_client 在**发请求前**就把 `local_have` 夹到 `[0, min(本地文件长度, 服务端 download_offset)]`，并且只在 `length <= f->size` 时才采用（`gui_client.c:1879-1897`）；`local_have == 0` 时先 `wb` 截断占位再请求（`gui_client.c:1887-1895`）。

### 3.3 拿到 0x060A 之后必须做什么

把 `0x04` 当作**唯一的权威起点**，无条件覆盖本地进度（gui_client：上传 `f->upload_offset = offset` 并清零 `awaiting_ack`，`gui_client.c:1663-1668`；下载 `f->download_offset = offset`，`gui_client.c:1669-1674`）。
下载侧还要额外检查 `offset <= 本地已有字节数`，否则本地文件根本读不到那个位置——gui_client 直接失败并让用户重选保存路径（`gui_client.c:1670-1672`）。
若 `offset == size`（本地其实已经全有了），跳过下载直接进入本地校验（`gui_client.c:1675-1682`）。

### 3.4 收到 `RC_FILE_OFFSET`（0x0014）怎么办

**上传方向**（0x0606，`server.c:1556` 或 `1561`）：`0x03` 携带服务端当前的真实 `upload_offset`。
- 理论最优处置：把本地进度设成 `0x03`，从那里重新发 0x0605。
- **【不一致】gui_client 不做重同步**：`handle_data_ack` 对任何 `rc != RC_OK` 一律 `fail_file`（`gui_client.c:2508-2512`），只提示"服务端报告上传偏移错误"。新客户端**可以**按 `0x03` 重同步并继续，这是纯改善、不违反协议（前提：本地文件与 digest 仍是同一个文件，否则改 `upload_offset` 会写出损坏文件）。

**下载方向**（0x0606，`server.c:1677`）：只在服务端丢了 in-flight 记录（典型是服务端重启）时发，`0x03` 是服务端权威 `download_offset`。
- gui_client 的做法是**暂停并等待用户重新登录后再 resume**（`gui_client.c:2498-2506`），因为服务端 `on_file_data_ack` 里那句 `if (!tx || offset == tx->acked) return;`（`server.c:1672`）意味着：**光靠 ack 无法重建发送记录，必须重发一次 0x0609** 才能重新 `download_track`。
- → 正确实现：收到下载方向的 `RC_FILE_OFFSET` → 停止发送 ack → 用 `0x03`（或本地实际长度）作 `local_have` **重新发 0x0609** → 等 0x060A 的 `0x04` 对齐 → 继续。

### 3.5 跨登录恢复

重新登录后客户端手里只有一份 `0x0612` 列表。发送方若 `from_uid==self && state==FS_UPLOADING`，服务端记录的 `upload_offset` 已在 `0x08`，但**本地源文件路径已经丢了**（路径只在客户端）。gui_client 的处理是把槽位置为 `LFS_LOST` 并弹窗让用户重新选中同一个文件（`gui_client.c:1981-1984, 1912-1959`），随后：
1. 先校验所选文件大小 == `f->size`（`gui_client.c:1941`）；
2. 再算 SHA-256 并**必须与记录里的 `0x06` digest 完全相同**才允许续传（`gui_client.c:2396-2398`）；
3. 才发 `0x0609 {0x01 fid, 0x02 FD_UPLOAD}`（**只有两个 tag**，`gui_client.c:2401`）。
**续传绝不能重新 offer**——服务端已有记录和已收字节（`gui_client.c:2395` 注释）。

---

## 4. 待取文件列表（0x0611 / 0x0612）

### 4.1 请求

`0x0611` body 为空（`server.c:1820` 签名不接收 body；`gui_client.c:1252-1254` 发 `buf_init` 后未写入任何 tag 的空缓冲）。
**【不存在】分页字段。** 0x0611/0x0612 里**没有** `offset`、`limit`、`has_more`、`next_offset` 任何 tag；服务端的 `LIST_PAGE_BUDGET = 0xD000` 分页机制（`server.c:31-34`）只用于好友/群/群成员/离线消息列表，`on_file_pending` 完全没有引用它。不要往这个命令塞 `0x01 u32 offset`——服务端不读，但会让你自己误以为分页生效。

唯一的容量约束：

```
store_file_pending  → LIMIT CCP_MAX_FILE_ITEMS(64)   server.c:1826, store_mysql.c:2770-2773
store_file_outgoing → LIMIT CCP_MAX_FILE_ITEMS(64)   server.c:1827, store_mysql.c:2796-2799
⇒ 一条 0x0612 最多 64 + 64 = 128 条记录，count 上限 128，无续页
```

两个查询的 SQL 过滤条件（`store_mysql.c:2772,2798`）：`state IN (0,1,2)`（即 `FS_UPLOADING/FS_READY/FS_DOWNLOADING`，**已排除 `FS_COMPLETED(3)` 与 `FS_ABORTED(4)`**）`AND expire_ms > now ORDER BY file_id`。

注意 `server.c:1827` 的 `int m = n < 0 ? -1 : store_file_outgoing(...)`：pending 查询失败时 outgoing 根本不会被调用，直接 `RC_BUSY`。

### 4.2 响应内层字节布局

```
body := TLV(0x01, u16 rc)
     + TLV(0x02, list)          // tag=0x02, len=2B BE
     + TLV(0x03, u64 now_ms)

list value := count(2B BE) = n + m
            + 记录1 .. 记录(n+m)

记录 := len(2B BE) + [ 0x01 u64 file_id
                      0x02 u64 from_uid
                      0x03 u64 to_uid
                      0x04 bytes(0..255) name
                      0x05 u64 size
                      0x06 bytes(32) digest
                      0x07 u8  state        // FS_*
                      0x08 u64 upload_offset
                      0x09 u64 download_offset
                      0x0A u64 expire_ms ]
```

`server.c:1835-1840`（写）/ `server.c:1289-1306`（记录）/ `gui_client.c:1685-1695`（读，`tlv_get_list` + `tlv_list_count` + `tlv_list_elem` + `parse_file_record`）。

### 4.3 列表拆分与排序

前 `n` 条是**接收方视角**（`to_uid == self`），后 `m` 条是**发送方视角**（`from_uid == self`），服务端**不打任何分段标记**（`server.c:1822-1823`）。客户端唯一可靠的判别是 `from_uid == my_uid`。
理论上可能出现 `from_uid == to_uid` 吗？不会：`store_file_create` 拒绝 `from_uid == to_uid`（`store_mysql.c:2640`）。
拼接后不再全局排序，但**每段内部按 `file_id` 升序**（SQL `ORDER BY file_id`）。

### 4.4 客户端如何消费

gui_client 把每条记录喂给同一个 `handle_file_record(r, from_pending=1)`（`gui_client.c:1691-1692, 1961-2021`），按 `state` + 角色分派：

| 角色 | `state` | 动作 |
|---|---|---|
| 发送方（`from_uid==self`） | `FS_COMPLETED` | `LFS_DONE` |
| | `FS_ABORTED` | `LFS_FAILED` |
| | 非 `FS_UPLOADING`（即 READY/DOWNLOADING） | `LFS_READY` |
| | `FS_UPLOADING` 且本地无此槽位 | **`LFS_LOST` → 弹「继续上传」**（§3.5） |
| 接收方 | `FS_ABORTED` | `RFS_REJECTED` |
| | `FS_COMPLETED` | `RFS_DONE` |
| | 其它，且**尚未 prompt 过** | `RFS_OFFERED` → 弹「是否接受」 |
| | 已 accepted 且 READY/DOWNLOADING | 直接 `begin_download`（§2.2 第 4 步） |

`0x0603` 通知走的是**同一个 record 解析函数**，只是外层 tag 是 `0x01` 而非 `0x02`（`gui_client.c:2677-2688` vs `1685-1695`）。

### 4.5 溢出边界

`0x0611` 拿不到超过 128 条的历史，且 `0x0601` 会在接收方待取数 ≥ 64 时直接 `RC_BUSY`（`server.c:1428`）。
另一个隐性上限：整个 list TLV 的 `len` 是 16 位（§0.1），`tlv_list_set_count` 在 `vlen > 0xFFFF` 时返回 -1 → `0x0612` 退化为 `CMD_ERROR + RC_BUSY`（`server.c:1841`）。128 条 × 约 (121 + name_len) 字节，name 取满 255 时约 48 KB，仍 < 64 KB，因此实践中不会触发；但**客户端不应假设这个响应一定装得下**。

---

## 5. RC 处置总表（客户端视角）

| RC | 出现的命令 | 客户端动作 |
|---|---|---|
| `RC_OK 0x0000` | 0x0602/0x060B/0x0606/0x060C/0x060A/0x0612 | 继续 |
| `RC_BAD_PARAM 0x0001` | 0x0602/0x060B/0x060A | 客户端 bug，**不重试** |
| `RC_NOT_LOGIN 0x0005` | `CMD_ERROR`（未登录时任何 0x06xx 都走 `server.c:1868`） | 先重新登录 |
| `RC_NOT_FRIEND 0x0006` | 0x0602 | 失败，提示需先加好友 |
| `RC_NO_FILE 0x000A` | 0x0602(0x0604/0x0607/0x0609)/0x0606 | 记录不存在或已结束；收尾，标记完成/失败 |
| `RC_DIGEST_MISMATCH 0x000B` | 0x060C | 服务端已 abort；提示"文件损坏，请对方重发"，**不要重试** |
| `RC_FILE_REJECTED 0x000C` | 0x060B | 正常结果（对方拒绝），不是错误 |
| `RC_BUSY 0x000D` | 0x0602/0x060B/0x0606/0x060A/0x0612 | 退避重试；`CMD_ERROR + RC_BUSY` 是**列表编码失败**（`server.c:1808,1841`） |
| `RC_VERSION_UNSUPPORT 0x000E` | `CMD_ERROR` | 通常是**发了 0x060E/0x060F/0x0610 这类未分配 cmd**，或 flag 带了 ENCRYPTED/FRAGMENT |
| `RC_FILE_NOT_READY 0x0013` | 0x060C / 0x060A | 字节还没传完 / 对方还在上传 → 等待，不算失败 |
| `RC_FILE_OFFSET 0x0014` | 0x0606 | 见 §3.4，用 `0x03` 重同步或重新 resume |
| `RC_FILE_STORAGE 0x0015` | 0x0602 / 0x0606 | 服务端盘错，可重试一次后放弃 |
| `RC_FILE_TOO_LARGE 0x0016` | 0x0602 | 直接失败，> 100 MiB |

---

## 6. 客户端实现要点（gui_client.c 的坑位清单）

### 6.1 chunk 大小：`CCP_CHUNK_SIZE == CCP_MAX_FRAG == 60000`

`ccp.h:11-12` 把两个宏绑成同一个值。`CCP_CHUNK_SIZE == CCP_MAX_FRAG == 60000`（`ccp.h:11-12` 把两个宏绑成同一个值）。**60000 约束的是 `0x05` TLV 的 value 字节数，不是整帧大小**——整帧 = 14 字节头 + body，body = 5×3 个 TLV 头字节 + (8+1+8+1+60000) = 60033，合计 **60047 字节**，远小于 `CCP_MAX_BODY` 1 MiB（`ccp.h:10`），所以分片**不需要**置 `CCP_F_FRAGMENT`（服务端见到该位反而直接丢帧，`server.c:1858`）。
- 服务端两处硬校验，超限一律 `RC_FILE_OFFSET`（不是 `RC_BAD_PARAM`）：`dlen > CCP_CHUNK_SIZE`（`server.c:1554`，上传侧）；接收侧自己也会拒绝（`gui_client.c:2435`）。
- `0x05` 的 len 字段是 u16，理论上限 65535，所以 60000 安全；**但别把它调到 65535 以上，`tlv_put_raw` 会直接失败**（`tlv.c:53`）。
- 服务端发下载分片用 `want = min(size - offset, 60000)`（`server.c:1623`）→ **除最后一片外，每片恒为 60000 字节**。客户端不要假设"一定是 60000"，要按 `0x05` 的实际长度读。
- 最后一个非满片之后仍可能有满片：**只有 `0x04 last == 1` 才代表结束**，而 `last` 必须与 `offset+len == size` 严格一致，否则被判非法。

### 6.2 digest 的输入到底是什么

**纯文件原始字节流的 SHA-256，逐段 update，不加任何前缀。**
`worker_hash_file` 用 16 KiB 缓冲 `fread` → `sha256_update`，累计 `total` 必须等于请求的 size 才 `sha256_final`（`gui_client.c:506-531`）。
- **没有 salt。** `salt` 只参与口令摘要（`sha256(salt ‖ password)`，`gui_client.c:2078-2080` / `1436-1438`），与文件摘要无关。
- **没有 u64 长度前缀、没有 TLV 框架字节、没有文件名**，服务端侧同样只是把整个暂存文件的原始字节喂给 SHA-256（`sha256_file`，`server.c:1334-1363`）。
- 上线是**32 个裸二进制字节**（`tlv_put_bytes(...,digest,32)`，`gui_client.c:2412`），**不是 64 字符的十六进制文本**。写错成 hex 会让 `dlen != 32` 直接 `RC_BAD_PARAM`。
- 服务端要求 0x0607 的声明摘要、0x0601 存入的记录摘要、重算结果**三者一致**（`server.c:1710-1711`）。
- **0 字节文件**：`sha256(空)` = `e3b0c442...`，合法且被接受（§1.1 size==0 无校验）。注意 gui_client 在 `size==0` 时**跳过 DATA 直接发 COMPLETE**（`queue_upload_next` 先判 `upload_offset == size`，`gui_client.c:1833`），服务端也允许（`upload_offset(0) == size(0)` 成立，`server.c:1704`）。

### 6.3 落盘路径

- 服务端暂存路径是 `data/files/upload_%016llx.bin`，`%016llx` 填的是 `random_u64()`（**不是 file_id**），`server.c:1327-1332, 1443`；`g_file_dir = "<data_dir>/files"`（`server.c:50, 1981`）。**客户端永远看不到这个路径**（`file_rec_t.path` 不在线格式里出现，`put_file_item` 没有它）。
- 接收方的保存路径：gui_client 用系统「另存为」对话框让用户挑（`gui_client.c:1865-1874`），并把 basename 里的 `\ / : * ? " < > |` 全替成 `_` 作为默认名（`gui_client.c:1860-1863`）；`0x04` 文件名只是**默认名/展示名，不是落盘目录**。
- 写盘策略：`offset == 0` 用 `"wb"`（截断），否则 `"r+b"`，写完 `fflush` + `fclose`（`worker_write_chunk`，`gui_client.c:582-594`）。服务端上传侧一模一样（`server.c:1564-1577`）。**`local_have == 0` 时要先 `wb` 占位创建**，否则 `r+b` 打不开（`gui_client.c:1887-1895`）。
- **写盘失败绝对不能 ack**（`gui_client.c:2456-2459`：ack 只在 `e->status == 0` 分支里发），否则服务端会认为那批字节已安全落地。
- GTK/Linux 移植注意：gui_client 全程是 UTF-16 `wchar_t` + `_wfopen`；Linux 侧改成 UTF-8 `char*` + `fopen` 即可，但 `0x03 local_path` 的 **str TLV 不能有 NUL**、且服务端要求 `len < 512`（`char local_path[512]` + `tlv_get_str` 的 `-2`，`server.c:1749,1771`）——**长路径必须在客户端先拦掉**，否则会拿到语义不相关的 `RC_NO_FILE`。

### 6.4 状态机（两套，靠 `owner_is_self` 选）

gui_client 的本地枚举（**仅客户端内部，不上线**，`gui_client.c:108-113`）：

```
发送方：LFS_NONE → LFS_HASHING → LFS_OFFERING → LFS_UPLOADING → LFS_VERIFYING → LFS_READY → LFS_DONE
                                        ↘ LFS_FAILED        ↘ LFS_LOST(重登后丢路径)
接收方：RFS_OFFERED → RFS_WAIT_READY → RFS_DOWNLOADING → RFS_VERIFYING → RFS_DONE
              ↘ RFS_REJECTED
```

与服务端 `FS_*`（`ccp.h:152-156`）的对应：

| 服务端 `FS_*` | 发送方本地 | 接收方本地 |
|---|---|---|
| `FS_UPLOADING 0` | `LFS_UPLOADING`（自己传）/ `LFS_LOST`（重登恢复） | `RFS_OFFERED`（只能等） |
| `FS_READY 1` | `LFS_READY`（等对方取） | `accepted` → `begin_download` |
| `FS_DOWNLOADING 2` | `LFS_READY` | `RFS_DOWNLOADING` |
| `FS_COMPLETED 3` | `LFS_DONE` | `RFS_DONE` |
| `FS_ABORTED 4` | `LFS_FAILED` | `RFS_REJECTED` |

易错点：
- **`LFS_VERIFYING`（发送方）与 `RFS_VERIFYING`（接收方）名字像但触发点不同**：前者在发完最后一片、发 0x0607 之前置位（`gui_client.c:1834`）；后者在最后一帧**本地写盘完成**、开始重算 SHA-256 时置位（`gui_client.c:2469`）。
- 两个"等待态"都由**在途请求槽位**驱动：`awaiting_ack`（上传）/`awaiting_write`（下载）等价于窗口=1 的令牌，务必成对置/清，异常路径（IO 失败、断开、收到 abort）也要清（`gui_client.c:1815, 2499, 2699`）。
- 摘要校验完成与 `server_done` 到达**顺序不确定**（0x060C 可能在本地 hash 之前或之后到），gui_client 用 `server_done` + `hash_checked` 两个标志做"与"判定（`gui_client.c:1757-1767` / `2383-2390`）。**任一侧先到都不能宣布 DONE。**
- 连接断开时把所有未到 `DONE` 的槽位统一收尾为 FAILED/REJECTED（`gui_client.c:2355-2360`）。
- 0x060A 的 `0x04` 与 `0x0606` 的 `0x03` 都会**改写本地 offset**，改之前必须 clamp 到 `[0, size]`，否则后续 `offset != f.upload_offset` 会连续 `RC_FILE_OFFSET`（gui_client 的检查：`gui_client.c:1665, 1670`）。

### 6.5 abort 原因码使用

发 0x0608 时（`gui_client.c:1821-1828`）：
- 用户主动取消 → `FA_USER 0x01`（`gui_client.c:1922`）。
- **本地 IO 失败（读不到源文件、写盘失败、路径编码失败、入队失败）→ `FA_STORAGE 0x03`**（`gui_client.c:2437, 2441, 2445, 2459, 2485`）。注意语义：`FA_STORAGE` 不专指"服务端存储坏了"，客户端本地盘错也用它。
- 摘要不一致（下载完校验失败）→ gui_client 已经收完、服务端已删暂存，**只 fail_file 不再发 abort**（`gui_client.c:2379-2382`）。
- 拒绝接收：不要自己发 0x0608，**发 `0x0604 {0x02 = 0}`**，由服务端去 abort 并通知对方（`gui_client.c:2013-2016`）。

### 6.6 其它必须自己实现的东西

1. **超时**。多处失败路径服务端**故意不发包**：0x0605 缺 tag 或记录查不到（`server.c:1543-1548`）、0x0606 校验不过（`server.c:1663-1672`）、0x0608 任何静默丢弃分支（`server.c:1736-1740`）。协议**没有 file 层重传/心跳**，客户端必须自建 per-file 计时器。
2. **单片在途**。窗口恒 1（§1.5c），不要指望 `0x04 window` 会变化——它是常量 `CCP_WINDOW_DEF=1`（`server.c:1530, 1806`），且**双方都不读它**（服务端 `on_file_data_ack` 只取 0x01/0x02/0x03/0x05）。
3. **登录/顶号竞态**。gui_client 在所有对话框返回后重新检查 `g_authed && f->used && f->fid == 原fid && f->stage == 原stage`（`gui_client.c:2008-2010, 1951`、事件回调里 `gui_client.c:2453, 2483`），并在 `g_net_open` 为 0 时丢弃待发帧（`gui_client.c:575`）。GTK 侧对应 g_idle/主循环回调，同样需要 fid 代次校验（槽位会被复用）。
4. **槽位复用代次**。hash 任务不带 fid，gui_client 用 `hash_token = ++g_hash_token` 拒绝过期结果（`gui_client.c:2371-2373`）——异步哈希/写盘回调**必须带 token 或 fid 双校验**。
5. **`0x0606` 一定带 `0x05 rc`**（§1.5b），漏了下载会永久卡死且**毫无错误提示**。
6. **未分配命令**。`0x060E/0x060F/0x0610` 不存在（`ccp.h:83-97`），发出即落 `default` → `CMD_ERROR + RC_VERSION_UNSUPPORT`（`server.c:1906`）。
7. **`CCP_MAX_FILE_ITEMS = 64`** 是硬配额（`ccp.h:16`）：对方待取满 64 时 offer 直接 `RC_BUSY`（`server.c:1428`），客户端应给出可读提示而不是"网络错误"。
8. **文件带宽是 P2P only**。`on_file_offer` 只校验好友关系、0x0611 只列点对点记录，`file_rec_t` 没有 group_id ——**不存在群文件**，别为群聊设计 0x06xx 流程。
