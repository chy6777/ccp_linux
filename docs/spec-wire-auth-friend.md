# CCP 线格式规格：认证(0x01xx) / 离线同步(0x02xx) / 好友(0x03xx)

> 权威实现：`src/server.c`（2117 行）；参考客户端：`src/gui_client.c`；命令码 `include/ccp.h`；TLV 原语 `include/tlv.h` + `src/tlv.c`；`proto_send_*` 在 `src/proto.c:48-85`。
> 本文所有 tag/长度/RC 均逐行核对 server.c；与 gui_client.c 解析不一致处显式标注 **【不一致】**。

## 0. 帧与 TLV 基础

### 0.1 帧头（14 字节，全大端）

```
偏移 0  u16 magic   = 0x4350 ("CP")
偏移 2  u8  version = 0x02
偏移 3  u8  flag    位域：0x01 NEED_ACK / 0x02 ENCRYPTED / 0x04 FRAGMENT
偏移 4  u16 cmd
偏移 6  u32 seq
偏移 10 u32 body_len（≤ CCP_MAX_BODY=1048576，超出即非法帧断连，ccp_hdr_parse）
```

- 服务端收到 `flag & (ENCRYPTED|FRAGMENT)` 立即回 `CMD_ERROR + RC_VERSION_UNSUPPORT`（server.c:1858）。**客户端发帧 flag 一律置 0**。
- **seq 配对规则**：服务端对"请求/应答"类命令用 `h->seq`（回显请求 seq，见 `on_*` 全部传 `seq`）；对服务端主动推送的通知用全局自增 `next_seq()`（server.c:60，g_seq 从 1 起）——所以通知帧的 seq 与客户端发出的任何 seq 都对不上，**客户端不能只靠 seq 区分应答/通知，必须看 cmd**。
- body 为 TLV 序列：`tag(1B) + len(2B 大端) + value(len 字节)`（tlv.c:51-61）。同一 body 内 tag 不允许重复语义（`tlv_get_*` 只取第一个命中）。
- `tlv_get_str` 对含 NUL 的 value 返回 -1、`len >= cap` 返回 -2 —— server 用 `<0` 判"非法"（区别于 `!=1` 判"缺失"），客户端不要往 str 里塞 NUL。
- 通用应答骨架（`send_result`/`proto_send_result`，proto.c:48）：body 只有一个 `0x01 u16 rc`。
- 错误帧 `CMD_ERROR=0x0701`：`0x01 u16 rc` + `0x02 u16 出错的cmd` + `0x03 str 描述`（send_error 用它，如缺参数、未登录）。
- 提示帧 `CMD_NOTICE=0x0702`：`0x01 u8 type` + `0x02 str content`。服务端在好友同意/拒绝、入群等处发（如 `proto_send_notice(c, seq, 0x01, "已添加好友")`，server.c:751）。

### 0.2 列表 TLV 的嵌套字节布局

外层是普通 TLV：`tag + len(2B) + value`，value 内部：

```
value := count(2B 大端) + entries
```

entries 有三种编码（对应 tlv.c 三组函数）：

| 编码 | 写入函数 | 单项布局 | 读取函数 |
|---|---|---|---|
| u64 定长列表 | `buf_put_u64_raw`（循环内不写长度） | 8B 大端 u64，无逐项长度 | `tlv_list_u64`（偏移 = 2+idx*8） |
| 字符串列表 | `tlv_put_str_list` | len(2B)+字节串，无 NUL | `tlv_str_list_get` |
| 记录列表 | `tlv_elem_begin/end` | elem_len(2B)+若干内层 TLV | `tlv_list_elem` → 再对 elem 用 `tlv_iter` |

注意 `tlv_put_list_hdr` 先占 5 字节（tag+len 占位 2+count 占位 2 起 count 位置），**写完条目后必须调 `tlv_list_set_count` 回填 len 和 count**（tlv.c:94-113）。

### 0.3 分页约定（has_more / next_offset / LIST_PAGE_BUDGET）

`LIST_PAGE_BUDGET = 0xD000`（server.c:34；因 TLV len 只有 16 位，单页列表条目编码字节数封顶 0xD000）。

服务端编码循环（server.c:231-249）：
- `page_room(b, list_pos, offset, total)`：`offset < total` 且 **已编码条目字节数** `b->len-(list_pos+2) < 0xD000` 才继续编下一条；即"先塞满再停"，本页可能比预算多出最后一条的长度（单条上限约 8.3KB，仍在 16 位内）。
- `put_page_tail(b, list_pos, encoded, offset, total, more_tag, next_tag)`：回填 count 后追加
  `has_more: u8 = (offset+encoded < total)`，`next_offset: u32 = offset+encoded`。

**客户端拉全算法**（好友列表与离线消息同型）：
```
offset = 请求起始偏移（首包 0 或登录应答提示值）
loop:
  发 REQ(…, offset)
  收 RESP：遍历 list tag → 处理每条
  if has_more(tag) == 1: offset = next_offset(tag); continue
  else break
```
`has_more`/`next_offset` 的具体 tag 见各命令。截断不报错；若响应因编码失败只回 `CMD_ERROR + RC_BUSY`（list/friend/group 均是），客户端应指数退避重试而不是改 offset。

## 1. 0x01xx 认证 / 会话 / 心跳 / 顶号

未登录（state != CS_AUTHED）时服务端只接受 `0x0108 / 0x010C / 0x0101 / 0x0105` 四个 cmd，其余一律 `CMD_ERROR + RC_NOT_LOGIN(0x0005)`（server.c:1862-1869）。已登录连接上再发 LOGIN_REQ 得到 `0x01 u16 rc=RC_BUSY`（1875 行注释，on_login:442）。

### 1.1 CMD_SALT_REQ = 0x010C / CMD_SALT_RESP = 0x010D（取盐）

请求：
| tag | 类型 | 必填 | 说明 | 缺失/非法 |
|---|---|---|---|---|
| 0x01 | str | 是 | account（原文即可，服务端自己规范化） | 缺失或规范化失败 → resp `0x01 rc=RC_BAD_PARAM` |

响应（on_salt，server.c:375-395，**任何情况都走 0x010D，不发 CMD_ERROR**）：
| tag | 类型 | 存在条件 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | RC_OK / RC_BAD_PARAM / RC_NO_USER(账号不存在) / RC_BUSY(DB 错) |
| 0x02 | bytes(16) | 仅 RC_OK | 该账号的 16 字节原始二进制 salt |

账号不存在时返回 RC_NO_USER —— 可用来做"注册前查账号是否被占"。

### 1.2 CMD_REGISTER_REQ = 0x0108 / CMD_REGISTER_RESP = 0x0109（注册）

**注册所需的完整字段**（on_register，server.c:335-373；盐由**客户端自己生成**，服务端不为你生成）：

请求：
| tag | 类型 | 必填 | 说明 | 缺失/非法 |
|---|---|---|---|---|
| 0x01 | str | 是 | account，规范化后 4..32 字符 `[A-Za-z0-9_]`，服务端转小写存 | → resp rc=`RC_ACCOUNT_INVALID(0x0011)` |
| 0x03 | bytes(16) | 是 | 随机盐（客户端 `rand_bytes` 生成） | 长度≠16 或缺失 → `RC_ACCOUNT_INVALID` |
| 0x04 | bytes(32) | 是 | digest = `SHA-256(salt ‖ password)`，salt 为 16 字节原始二进制 | 长度≠32 或缺失 → `RC_ACCOUNT_INVALID` |
| 0x02 | str | 否 | nickname，≤64 字节 UTF-8（cap=65）；缺省服务端用 account 充当 | 存在但含 NUL/超长 → `RC_BAD_PARAM(0x0001)` |
| 0x05 | str | 否 | device，≤63 字节（cap=64） | 存在但含 NUL/超长 → `RC_BAD_PARAM` |

tag 顺序任意（服务端按 tag 查找），但 **0x01/0x03/0x04 任一非法就直接 RC_ACCOUNT_INVALID，不看 0x02/0x05**。

响应（0x0109，回显请求 seq）：
| tag | 类型 | 存在条件 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | RC_OK / RC_ACCOUNT_EXISTS(0x0010) / RC_BUSY / RC_ACCOUNT_INVALID / RC_BAD_PARAM |
| 0x02 | u64 | 仅 RC_OK | 新分配的 uid |
| 0x03 | u64 | 恒有 | 服务端 now_ms（毫秒） |

注意：register 的失败分支 `RC_ACCOUNT_INVALID`/`RC_BAD_PARAM` 走的是 `send_result`，即 0x0109 里同样只有 `0x01 rc` + `0x03 server_time` 吗？——**不是**：失败时先 return，响应只含 `0x01 u16 rc=…`？看代码：失败路径调 `send_result(CMD_REGISTER_RESP,…)`，其 body 只有 `0x01 rc`，**没有 0x03**。成功后才发 3-tag 版本。客户端解析失败分支时不要读 0x03。

### 1.3 CMD_LOGIN_REQ = 0x0101 / CMD_LOGIN_RESP = 0x0102（登录）

请求（on_login，server.c:430-560）：
| tag | 类型 | 必填 | 说明 | 缺失/非法 |
|---|---|---|---|---|
| 0x01 | str | 是 | account（自动规范化） | 缺失/非法 → resp `0x01 rc=RC_BAD_PARAM` |
| 0x02 | bytes(32) | 是 | digest=`SHA-256(salt‖password)`（salt 取 0x010D 的 16 字节原始值，**不是 hex 文本**） | 缺失或长度≠32 → `RC_BAD_PARAM` |
| 0x03 | str | 否 | device，≤63 字节（cap=64） | 含 NUL/超长 → `RC_BAD_PARAM` |
| 0x04 | u64 | 否 | client_time（毫秒）；缺失视为 0；仅当出现且长度≠8 才报错。非零且与服务端 now_ms 差 >300000ms 只打 WARN，不拒 | 解析返回 -1 → `RC_BAD_PARAM` |
| 0x05 | u8 | 否 | 初始状态；缺省 ST_ONLINE(0x01)；合法范围 0x01..0x04（ST_BUSY/ST_AWAY/ST_HIDDEN 可以，**0=ST_OFFLINE 不行**） | 缺失 OK；长度≠1 或 <0 或 >4 → `RC_BAD_PARAM` |

digest 比对：常数时间 `digest_equal`（server.c:158）。

响应 0x0102 —— **实测 9 个 tag 的确切含义**（成功路径 505-522 行）：

失败时 body 只有 `0x01 u16 rc` 一个 tag。成功时：

| tag | 类型 | 含义 |
|---|---|---|
| 0x01 | u16 | rc：RC_OK 或 RC_BUSY / RC_NO_USER(0x0002) / RC_BAD_PASSWORD(0x0003) / RC_BAD_PARAM |
| 0x02 | **bytes(32)** | **skey（会话令牌）**：服务端 `rand_bytes` 随机生成，写入会话表（24h 过期）。 |
| 0x03 | **u64** | **uid**（登录用户 ID） |
| 0x04 | str | 规范化后的 account（小写） |
| 0x05 | str | nickname |
| 0x06 | u64 | server_time（now_ms 毫秒），可用于校时 |
| 0x07 | list<u64>（u64 定长编码，见 §0.2） | 当前**在线好友** uid 列表（服务端现场用 conn_by_user 筛出） |
| 0x08 | u32 | 待拉取的离线消息条数 pending_count（>0xFFFFFFFF 饱和为 0xFFFFFFFF） |
| 0x09 | u8 | 是否还有离线消息：`pending_count > 0`。即"登录后应立即发 0x0201 同步"的提示位 |

**后续请求是否必须携带 skey？——不需要，用哪个 tag 都不需要。** server.c 全文只在 191/533 行读写 `c->skey`：登录成功把 skey 绑在连接上（`c->state=CS_AUTHED`），之后**所有请求都不校验 skey**，鉴权粒度是"连接"而非"报文"。0x02 供客户端持久化以便将来做多端/重连校验用（当前服务端仅用它删会话行）。**【与直觉不一致点】协议没有"带 skey 重连恢复会话"的命令——重连必须重新 LOGIN_REQ 拿新 skey。**

登录成功后服务端立即（同连接、不等客户端请求）推送（server.c:543-559）：
1. 每条待处理好友申请发一帧 `CMD_FRIEND_ADD_NOTIFY 0x0305`（见 §3.2）；
2. 每条待处理入群邀请发 `CMD_GROUP_INVITE_NOTIFY 0x0412`；
3. 向所有好友广播 `CMD_FRIEND_STATUS_NOTIFY 0x030B`（见 §3.6）。
客户端在 LOGIN_RESP 之后要能随时接收这批推送帧（seq 是服务端自增的，不能按 seq 配对丢帧）。

### 1.4 CMD_LOGOUT_REQ = 0x0103 / CMD_LOGOUT_RESP = 0x0104（登出）

- 请求 **body 完全被忽略**（`on_logout(c, seq)` 不接收 body，server.c:562/1876）——发空 body 即可，不需要任何 tag。
- 响应 0x0104：`0x01 u16 rc = RC_OK`（无条件）。
- 服务端发完 RESP 后 `drop_conn_after_flush`：删会话行、置 ST_OFFLINE、向好友广播离线，然后**关闭 TCP**。客户端收到 0x0104 后不要再发任何请求，直接关 socket。

### 1.5 CMD_HEARTBEAT_REQ = 0x0105 / CMD_HEARTBEAT_RESP = 0x0106（心跳）

- 请求 body 被忽略（`heartbeat(c, h->seq)` 不读 body），发空 body 即可；登录前登录后都受理（1867/1877 行）。
- 响应：`0x01 u64 = 服务端 now_ms`，seq 回显。
- **保活判定**：`handle_frame` 每收任意一帧都刷新 `c->last_ms = now_ms()`（1857 行）；主循环每轮扫描 `now - c->last_ms > HB_TIMEOUT_MS(90000)` 即断开（2105 行）。所以严格说任何请求都能续命，但客户端仍应定期发心跳（gui 参考实现约 30s 一次，需 <90s）。

### 1.6 CMD_KICK_NOTIFY = 0x0107（顶号）

- 同一 account 二次登录成功时：服务端先把新登录写库，再对旧连接发 `0x01 u16 rc = RC_KICKED(0x0004)`，随即关闭旧连接（kick_conn，server.c:216-229；注释明确：旧连接**不会**再回写会话表/状态）。
- seq 为服务端自增，与旧连接在途请求无关。
- **客户端反应**：收到 0x0107 视为终态——丢弃本地 CS_AUTHED 标记、停止心跳、关闭 socket、回到登录界面并提示"账号在其它设备登录"。**不要自动重登**（会反向踢掉对端，形成乒乓）。
- 若旧连接正被 `drop_conn_state` 断开（非顶号），客户端只会看到 TCP 断开或收到 `0x030B status=ST_OFFLINE` 给自己以外的人；自己侧没有专门帧。

### 1.7 最小报文示例（0x01xx）

```
SALT_REQ   0x010C seq=1  body: 0x01=str="alice01"
SALT_RESP  0x010D seq=1  body: 0x01=u16=0x0000, 0x02=bytes16(9A3F…16B)
REGISTER   0x0108 seq=2  body: 0x01=str="alice01", 0x02=str="爱丽丝", 0x03=bytes16(salt), 0x04=bytes32(sha256(salt||"p@ss")), 0x05=str="gtk-linux"
REGISTER_RESP 0x0109 seq=2  body: 0x01=u16=0x0000, 0x02=u64=10002, 0x03=u64=1735300000123
LOGIN_REQ  0x0101 seq=3  body: 0x01=str="alice01", 0x02=bytes32(digest), 0x03=str="gtk-linux", 0x04=u64=1735300000000, 0x05=u8=0x01
LOGIN_RESP 0x0102 seq=3  body: 0x01=u16=0x0000, 0x02=bytes32(skey), 0x03=u64=10002, 0x04=str="alice01", 0x05=str="爱丽丝", 0x06=u64=server_ms, 0x07=list{u64:10003,10007}, 0x08=u32=4, 0x09=u8=1
HEARTBEAT  0x0105 seq=4  body:(空)
HEARTBEAT_RESP 0x0106 seq=4  body: 0x01=u64=server_ms
LOGOUT_REQ 0x0103 seq=9  body:(空)
LOGOUT_RESP 0x0104 seq=9  body: 0x01=u16=0x0000   → 服务端随后关闭连接
KICK_NOTIFY 0x0107 seq=(服务端自增) body: 0x01=u16=0x0004
```

## 2. 0x02xx 离线同步与确认

`MAX_BATCH = 50`（server.c:26），`FRIEND_CAP = 1024`。离线队列在服务端是 `(user_id, msg_id)` 主键的一张表，**ACK 即删除**，所以"游标"用的是 **msg_id**，不是列表下标。

### 2.1 CMD_OFFLINE_SYNC_REQ = 0x0201

| tag | 类型 | 必填 | 说明 | 非法 |
|---|---|---|---|---|
| 0x01 | u64 | 否 | cursor：只返回 `msg_id > cursor` 的离线消息；缺省按 0 处理 | `tlv_get_u64` 返回 -1（存在但长度≠8）→ 见下 |
| 0x02 | u16 | 否 | limit，1..50；**缺省即 50** | 缺失合法；`0` 或 `>50` → 报错 |

参数不合法或 cursor 解析失败时，服务端回的是 **`CMD_ERROR 0x0701`（`0x01 rc=RC_BAD_PARAM` + `0x02 cmd=0x0201` + `0x03 desc`）**，不是 0x0202（on_offline_sync:576）。DB 故障同理回 `CMD_ERROR + RC_BUSY`。客户端必须把 0x0701 当成"本次同步失败"，不能等一个永远不来的 0x0202。

### 2.2 CMD_OFFLINE_SYNC_RESP = 0x0202

| tag | 类型 | 说明 |
|---|---|---|
| 0x01 | u16 | 恒为 `RC_OK`（失败走 0x0701，本帧内不会出现非 0 rc） |
| 0x02 | list\<record\> | 记录列表编码（§0.2 第三行）：`count(2B) + 每项 elem_len(2B)+内层TLV`，内层即 §2.4 的 msg_item |
| 0x03 | u8 | `has_more = (sent < n ‖ 存储层 has_more)`（607 行）。注意是**两个来源取或**：本页被 `LIST_PAGE_BUDGET` 截断，或 DB 还有下一批 |
| 0x04 | u64 | `next_cursor` = 本页最后一条的 `msg_id`；**本页为空时原样回显请求里的 cursor**（608 行）→ 客户端可直接把它当下一轮的 cursor，不必自己记 |
| 0x05 | u64 | 服务端 now_ms，校时用 |

拉全循环与 §0.3 同型，但要把 `offset` 换成 `cursor`：

```
cursor = 0
loop:
  发 0x0201 {0x01 u64 cursor, 0x02 u16 50}
  收 0x0202：按 tag 0x02 逐条投递到会话；每条渲染后发 0x0203 {msg_id}
  if tag0x03 == 1: cursor = tag0x04; continue
  else break
```

**不要先发完 ACK 再决定是否续拉**：`has_more` 是服务端在应答生成时刻算好的，客户端边收边 ACK 不影响本帧结果。反过来，若在 `has_more=1` 时提前停手，剩余消息仍留在库里，下次登录还能拿到（不会丢），只是本次界面显示不全。

### 2.3 CMD_OFFLINE_ACK = 0x0203 / CMD_CHAT_RECV_ACK = 0x0504

两条命令共用 `on_offline_ack`（server.c:615，分发在 1879/1897 行）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 是 | msg_id；缺失、长度≠8 或值为 0 → **静默忽略** |

- **没有任何应答帧**，seq 被服务端完全丢弃（`on_offline_ack(c, body, blen)` 不接收 seq）。客户端不要为它配对。
- 失败也不报错：只有 `LOGW`（620-625 行）。因此 ACK 必须做成幂等 + 可重发（本地维护"已渲染但未确认"集合，收到后续应答或超时时重发）。
- 语义是删除该用户离线队列里 `msg_id` 那一行，按 `(user_id, msg_id)` 精确匹配，**不会误删同会话其它消息**，这也是"逐条确认"的实现基础。
- 0x0203 用于离线补投来的消息，0x0504 用于在线直投（`CMD_CHAT_DELIVER` / `CMD_GROUP_CHAT_DELIVER`）来的消息；两者线格式完全相同。

### 2.4 msg_item 记录内层（`proto_put_msg_item`，proto.c:4-16）

| tag | 类型 | 含义 |
|---|---|---|
| 0x01 | u64 | msg_id（全局递增，同时是离线游标） |
| 0x02 | u8 | conv_type：`CT_P2P=0x01` / `CT_GROUP=0x02` |
| 0x03 | u64 | conv_id：P2P 是**对方 uid**，群聊是 group_id |
| 0x04 | u64 | from_uid（发送者，可能不是 conv_id 那一位——自己发的消息补投时也带自己 uid） |
| 0x05 | u8 | msg_type（文本/文件等） |
| 0x06 | **bytes** | content，按 `content_len` 原样给出，**不保证以 NUL 结尾**，客户端要自己拷贝并补 0 |
| 0x07 | u64 | send_time（毫秒） |

**conv_type 决定会话归属**：`CT_P2P` 时用 `from_uid` 与"我自己"两个候选确定私聊对象，`conv_id` 只是提示；客户端若只按 `conv_id` 分组，会把"别人转发/自己多端"的消息塞错窗口（GTK 客户端已按 `(conv_type, conv_id)` 建会话键）。

## 3. 0x03xx 好友管理

命令对：`0x0301/02` 列表、`0x0303/04` 申请、`0x0305` 申请到达通知、`0x0306 → 0x0310` 处理申请、`0x0307/08` 删除、`0x0309/0A` 备注、`0x030B` 状态推送、`0x030C/0D` 单查状态。
**注意 `CMD_FRIEND_ADD_RESULT_RESP` 是 `0x0310` 而不是 `0x0307`**（ccp.h:45）——按段顺序猜号码会解析错。

### 3.1 CMD_FRIEND_LIST_REQ = 0x0301 / RESP = 0x0302

请求：| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u32 | 否 | offset（行偏移，非游标）；缺失→0，长度≠4→0（`page_offset` 只在 `==1` 时取值，245 行） |

响应 `0x0302`：

| tag | 类型 | 说明 |
|---|---|---|
| 0x01 | u16 | 恒 `RC_OK` |
| 0x02 | list\<record\> | friend_item 记录列表（每项外层 `tlv_elem_begin/end` 包裹，652-654 行） |
| 0x03 | u8 | has_more = `offset+encoded < n` |
| 0x04 | u32 | next_offset |

服务端一次最多取 `FRIEND_CAP=1024` 个好友（632 行），`offset` 大于总数时被钳到总数（637 行）→ 越界 offset 得到空列表 + `has_more=0`，不报错。DB 错误或编码超预算 → `CMD_ERROR + RC_BUSY`（不是 0x0302 里的 rc）。

friend_item 内层（proto.c:18-27）：

| tag | 类型 | 含义 |
|---|---|---|
| 0x01 | u64 | user_id |
| 0x02 | str | account（小写规范化后） |
| 0x03 | str | nickname |
| 0x04 | str | alias（备注）。**tag 恒存在**：`tlv_put_str` 把 NULL 当空串写入 `len=0`（tlv.c:76-80），所以"无备注"是空串而不是缺 tag；显示时 `alias` 为空要回落到 nickname→account |
| 0x05 | u8 | 在线状态：`ST_OFFLINE 0 / ST_ONLINE 1 / ST_BUSY 2 / ST_AWAY 3 / ST_HIDDEN 4`，由 `conn_status()` 现场计算（650 行），**不读库** |
| 0x06 | u64 | last_online（毫秒，来自 friend 行） |

`status` 只反映"本服务端实例上有没有该 uid 的连接"，单实例部署下等价于在线与否。

### 3.2 CMD_FRIEND_ADD_REQ = 0x0303 / RESP = 0x0304 / NOTIFY = 0x0305

请求（on_friend_add，server.c:663-718）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 二选一 | 目标 uid |
| 0x03 | str | 二选一 | 目标 account（服务端自己规范化） |
| 0x02 | str | 否 | 附言 verify，≤128 字节（栈上 cap=129） |

入口校验（669-674 行）逐条对应：`0x01`/`0x03`/`0x02` 任一长度非法 → `RC_BAD_PARAM`；两者都缺 → `RC_BAD_PARAM`；两者同时存在且 `target!=0` → `RC_BAD_PARAM`。**只给了 `0x01` 但值为 0** 会走到账号分支，空串规范化失败 → `RC_ACCOUNT_INVALID(0x0011)`。

`0x01` 与 `0x03` 应**二选一**（课程实验按账号发即可，UID 不要求用户手输）。

响应 `0x0304` 只有 `0x01 u16 rc`，可能值：

| rc | 触发条件 |
|---|---|
| RC_OK 0x0000 | 申请单已落库（新建或复用旧单都算 OK） |
| RC_BAD_PARAM 0x0001 | 参数非法，或目标就是自己（695 行） |
| RC_ACCOUNT_INVALID 0x0011 | 账号规范化失败 |
| RC_NO_USER 0x0002 | 账号/uid 查不到 |
| RC_ALREADY_FRIEND 0x0009 | 已是好友（701 行） |
| RC_BUSY 0x000D | DB 读或写失败 |

**幂等性提示**（714-715 行注释）：同一 `(from,to)` 重复申请会**复用旧 request_id，且不覆盖旧附言**。服务端随后从库里 `store_req_get(rid)` 取内容再发通知——所以客户端第二次发的新附言不会送达，界面别显示"已发送新验证消息"。目标离线时 `conn_by_user(target)` 为空 → 通知直接不发（`send_friend_add_notify` 首行 return），对方下次登录时在 0x0102 之后补推 0x0305。

`CMD_FRIEND_ADD_NOTIFY = 0x0305`（服务端推送，seq 自增）：

| tag | 类型 | 含义 |
|---|---|---|
| 0x01 | u64 | from_uid（申请人） |
| 0x02 | str | 申请人 account |
| 0x03 | str | 申请人 nickname |
| 0x04 | str | verify 附言（库里的原值，可能为空） |
| 0x05 | u64 | **request_id** —— 处理申请必须回填这个值 |
| 0x06 | u64 | created_ms（申请创建时间） |

`request_id` 是 64 位，GUI 侧若把它塞进 `gpointer` 会截断（32 位平台上更明显）。GTK 客户端改为堆上 `uint64_t` + `g_object_set_data_full(..., g_free)`，Win32 客户端用 `LPARAM`。**不要用 `GPOINTER_TO_UINT`/`atoi` 承载任何 id 字段。**

### 3.3 CMD_FRIEND_ADD_RESULT = 0x0306 / RESP = 0x0310

请求：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 是 | request_id（来自 0x0305 的 tag 0x05） |
| 0x02 | u8 | 是 | 1=同意，0=拒绝；**>1 视为非法** |

响应 `0x0310`：`0x01 u16 rc`。rc 映射（725-748 行）：

| rc | 条件 |
|---|---|
| RC_BAD_PARAM | tag 缺失/长度错、`accept>1`、申请单不存在、`to_uid != 我`、`state != 0`（已被处理过） |
| RC_BUSY | DB 事务失败，或 store 返回未知错误 |
| RC_NO_PERMISSION | 存储层判定无权处理该单 |
| RC_NO_USER | 存储层 `STORE_INVALID_MEMBER`（申请人已不存在等） |

**注意 `state != 0` 也回 RC_BAD_PARAM**——重复点击"同意"不会报"已处理"，客户端要自己把申请单从待处理列表里摘掉。

同意成功后服务端连发（750-759 行，全是推送帧，seq 自增）：
1. 给自己 `CMD_NOTICE 0x0702 {0x01 u8=0x01, 0x02 str="已添加好友"}`；
2. 给申请人 `0x0702 {0x01 u8=0x01, 0x02 str="对方已同意好友申请"}`；
3. 双向 `broadcast_status()` → 双方好友各收到 `0x030B`。
拒绝时只给申请人发 `0x0702 {0x01 u8=0x02, 0x02 str="对方已拒绝好友申请"}`。

`0x0702` 的 type 语义在实现里目前只用到 0x01（成功提示）/0x02（拒绝提示），客户端按 `type!=1 时用醒目样式` 渲染即可；**notice 不带 rc，不能当成功标志**，成功与否以 `0x0310` 为准。

### 3.4 CMD_FRIEND_DEL_REQ = 0x0307 / RESP = 0x0308

请求 `0x01 u64 target`（必填、非 0）。响应只有 `0x01 rc`：`RC_OK` / `RC_NOT_FRIEND(0x0006)` / `RC_BUSY` / `RC_BAD_PARAM`（772-783 行）。

**删除是单向的**：只删 `user_id=我 AND peer_id=对方` 一行，对端列表里仍有我，且**不会给对端发任何通知**。对端要等到下次 `0x0301` 拉列表才会发现变化——课程报告里"删除好友"不能声称是双向同步。

### 3.5 CMD_FRIEND_ALIAS_SET_REQ = 0x0309 / RESP = 0x030A

请求：`0x01 u64 target` + `0x02 str alias`（两者都必填）。

- alias 允许**空串**：`tlv_get_str` 对 `len==0` 返回 1（tlv.c:239-250），空串写库即"清除备注"。
- alias > 64 字节 → `tlv_get_str` 返回 -2 → `!=1` → `RC_BAD_PARAM`（不会出现 store 层的长度错误）。
- 响应 `0x01 rc`：`RC_OK` / `RC_NOT_FRIEND` / `RC_BUSY` / `RC_BAD_PARAM`。
- 备注只影响自己视图里的显示名，**不会推送给对方**，也不产生 notice。

### 3.6 CMD_FRIEND_STATUS_REQ = 0x030C / RESP = 0x030D / NOTIFY = 0x030B

`0x030C` 主动单查（on_friend_status，804-828 行）：请求 `0x01 u64 target`（缺失或长度≠8 → `0x01 rc=RC_BAD_PARAM`，此时**响应里没有 0x02..0x04**）。非好友 → `RC_NOT_FRIEND`，DB 异常 → `RC_BUSY`。成功时：

| tag | 类型 | 含义 |
|---|---|---|
| 0x01 | u16 | RC_OK |
| 0x02 | u64 | 被查 target（回显） |
| 0x03 | u8 | `conn_status(target)` |
| 0x04 | u64 | last_login_ms（来自 `v2_user.last_login_ms`；查不到用户时为 0） |

`0x030B` 状态推送（broadcast_status，server.c:165-181）：**每个好友一帧**，body = `0x01 u64 uid` + `0x02 u8 status` + `0x03 u64 now_ms`。触发点：该 uid 登录成功、登出（`drop_conn_after_flush` 里的离线路径）、以及 §3.3 同意好友后的双向广播。

- 推送对象是 `store_friend_peers(uid)` 的结果，即"uid 的好友"，因此 A 加 B 后 B 上线，A 会收到 0x030B；反之亦然。
- `0x030B` 只带 uid，不带 account/nickname —— 客户端**必须先有好友列表**才能把状态映射到行；收到列表外的 uid 直接丢弃（GTK 客户端即如此）。
- 登录瞬间服务端会给每个在线好友推一帧 0x030B（1.3 节第 3 条），客户端要能在"刚登录、好友列表还没回"的窗口里安全处理这些帧。

### 3.7 最小报文示例（0x02xx / 0x03xx）

```
OFFLINE_SYNC_REQ  0x0201 seq=11 body: 0x01=u64=0, 0x02=u16=50
OFFLINE_SYNC_RESP 0x0202 seq=11 body: 0x01=u16=0, 0x02=list(2){record{0x01=90011,0x02=01,0x03=10002,0x04=10002,0x05=01,0x06=bytes"在吗",0x07=1735300123000},
                 record{...}}, 0x03=u8=1, 0x04=u64=90018, 0x05=u64=1735300124000
OFFLINE_ACK       0x0203 seq=(任意) body: 0x01=u64=90011      → 无应答
OFFLINE_SYNC_REQ  0x0201 seq=12 body: 0x01=u64=90018          → has_more=0 时结束

FRIEND_LIST_REQ   0x0301 seq=13 body: 0x01=u32=0
FRIEND_LIST_RESP  0x0302 seq=13 body: 0x01=u16=0, 0x02=list(2){record{0x01=10002,0x02=str"bob42484",0x03=str"鲍勃",0x04=str"",0x05=u8=0x01,0x06=u64=1735299000000}, ...},
                  0x03=u8=0, 0x04=u32=2
FRIEND_ADD_REQ    0x0303 seq=14 body: 0x03=str"ceshi123", 0x02=str"我是爱丽丝"
FRIEND_ADD_RESP   0x0304 seq=14 body: 0x01=u16=0x0000
FRIEND_ADD_NOTIFY 0x0305 seq=(服务端) body: 0x01=u64=10001, 0x02=str"alice42484", 0x03=str"爱丽丝", 0x04=str"我是爱丽丝", 0x05=u64=5001, 0x06=u64=1735300200000
FRIEND_ADD_RESULT 0x0306 seq=15 body: 0x01=u64=5001, 0x02=u8=1
FRIEND_ADD_RESULT_RESP 0x0310 seq=15 body: 0x01=u16=0x0000
                  →随后 0x0702 notice "已添加好友" 与若干 0x030B
FRIEND_ALIAS_REQ  0x0309 seq=16 body: 0x01=u64=10003, 0x02=str"测试同学"
FRIEND_ALIAS_RESP 0x030A seq=16 body: 0x01=u16=0x0000
FRIEND_STATUS_REQ 0x030C seq=17 body: 0x01=u64=10003
FRIEND_STATUS_RESP 0x030D seq=17 body: 0x01=u16=0, 0x02=u64=10003, 0x03=u8=0x01, 0x04=u64=1735300201000
FRIEND_DEL_REQ    0x0307 seq=18 body: 0x01=u64=10003
FRIEND_DEL_RESP   0x0308 seq=18 body: 0x01=u16=0x0000
STATUS_NOTIFY     0x030B seq=(服务端) body: 0x01=u64=10003, 0x02=u8=0x00, 0x03=u64=1735300300000
```
