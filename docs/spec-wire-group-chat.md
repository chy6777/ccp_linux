# CCP 线格式规格：群组(0x04xx) / 聊天(0x05xx) / 通用(0x07xx)

> 权威实现：`src/server.c`（2117 行）——群组带 `server.c:304-1143`，聊天带 `server.c:1145-1287`，通用带 `src/proto.c:48-85` + `server.c:139-149`，分发在 `server.c:1886-1897`；命令码/常量 `include/ccp.h:54-81,99-100,103-149`；TLV 原语 `include/tlv.h` + `src/tlv.c`；记录编码器 `src/proto.c:4-46`；持久层语义 `src/store_mysql.c:1232-2316,2331-2560`（只在 server.c 委托处引用，形如 `store_mysql.c:1801`）。
> 参考客户端：`src/client_gtk.c`（Linux/GTK 参考端，已逐条验证）、`src/gui_client.c`（Win32 参考端）。凡参考客户端的解析与 server.c 不一致处显式标 **【不一致】**；server.c 里根本没有的 tag 标 **【不存在该 tag】**，不按"常规协议"猜测补齐。
> 帧头、TLV 宽度、三种列表编码、分页预算（`LIST_PAGE_BUDGET=0xD000`）、seq 空间与 `has_more/next_offset` 拉全算法：**基础见 `spec-wire-auth-friend.md` §0**，本文不重复。

## 0. 本带必读的三条前置结论

1. **未登录时本带全部命令都被拒**：`state != CS_AUTHED` 时白名单只有 `0x0108/0x010C/0x0101/0x0105`，其余（含全部 0x04xx/0x05xx）回 `CMD_ERROR 0x0701 + 0x01 rc=RC_NOT_LOGIN(0x0005)`（`server.c:1862-1869`）。已登录连接上发本带之外的未知 cmd → `CMD_ERROR + RC_VERSION_UNSUPPORT`（`server.c:1906`）——**把 RESP 码当 REQ 码发出去，收到的就是这个错**。
2. **群组带的失败有两种投递方式**，客户端必须两条都处理：
   - 参数/权限/存在性失败 → **带内 rc**，即正常的 RESP 帧（`0x0402/0x0404/…`）里 `0x01 rc != RC_OK`（`send_result`，`server.c:145-149`）；
   - 列表编码超预算或存储故障（仅 `0x040D`/`0x040F`）→ **带外 `CMD_ERROR 0x0701`**，此时对应 RESP 帧根本不会出现（`server.c:1058/1081/1140`）。
3. **聊天带的失败永远带内**：`0x0501/0x0505` 的任何结果都走 `0x0502/0x0506`（`chat_ack`，`server.c:1168-1177`），参数非法时回 `0x01 rc=RC_BAD_PARAM + 0x02 msg_id=0 + 0x03 now_ms`，**不会**发 `0x0701`。

## 1. 0x04xx 群组管理

命令对（`ccp.h:54-73`，注意 `0x040F` 是**请求**、`0x0410` 才是响应；通知是 `0x0411/0x0412`，处理邀请是 `0x0413 → 0x0414`）：

| cmd | 名称 | 方向 | seq |
|---|---|---|---|
| 0x0401 / 0x0402 | 建群 REQ / RESP | C→S / S→C | 回显请求 seq |
| 0x0403 / 0x0404 | 改名 REQ / RESP | C→S / S→C | 回显 |
| 0x0405 / 0x0406 | 解散 REQ / RESP | C→S / S→C | 回显 |
| 0x0407 / 0x0408 | 邀请 REQ / RESP | C→S / S→C | 回显 |
| 0x0409 / 0x040A | 移出 REQ / RESP | C→S / S→C | 回显 |
| 0x040B / 0x040C | 退群 REQ / RESP | C→S / S→C | 回显 |
| 0x040D / 0x040E | 我的群列表 REQ / RESP | C→S / S→C | 回显 |
| 0x040F / 0x0410 | 群资料(成员分页) REQ / RESP | C→S / S→C | 回显 |
| 0x0411 | 群事件 NOTIFY | S→C 推送 | 服务端 `next_seq()` 自增 |
| 0x0412 | 入群邀请 NOTIFY | S→C 推送 | 自增 |
| 0x0413 / 0x0414 | 处理入群邀请 REQ / RESP | C→S / S→C | 回显 |

常量（`ccp.h`）：`CCP_MAX_GROUP_SIZE = 512`（ccp.h:15，含群主）；角色 `ROLE_OWNER 0x00 / ROLE_ADMIN 0x01 / ROLE_MEMBER 0x02`（ccp.h:141-143）——**群主是 0，不是 1**；群事件 `GE_JOIN 0x01 / GE_LEAVE 0x02 / GE_KICK 0x03 / GE_RENAME 0x04 / GE_DISBAND 0x05`（ccp.h:145-149）。

### 1.1 CMD_GROUP_CREATE_REQ = 0x0401 / RESP = 0x0402

请求（`on_group_create`，`server.c:830-872`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | str | 是 | 群名，**非空**且 ≤64 字节（栈上 `char name[65]`，838 行）。缺失、含 NUL、长度 ≥65、或只有空串 → `RC_BAD_PARAM` |
| 0x02 | list\<u64 定长\> | 二选一 | 初始成员 uid 列表，`count(2B)+8B 大端 u64×n`（§0.2 of 基础文档）。上限 `CCP_MAX_GROUP_SIZE-1 = 511` 项（`server.c:845-846`） |
| 0x03 | list\<str\> | 二选一 | 初始成员 account 列表，`count(2B)+len(2B)+字节串×n`（`tlv.c:115-137`）。每项服务端自己 `account_normalize`（`server.c:276`） |

- **0x02 与 0x03 必须恰好带一个**：入口条件 `!has_ids == !has_accounts` 因 C 的优先级实际是 `(!has_ids) == (!has_accounts)`（`server.c:839`），两者都缺或都带都判真 → `RC_BAD_PARAM`。**"带一个但 count=0 的空列表"是合法的**（此时另一个必须不带）。
- 0x02 列表的 value 长度必须精确等于 `2 + count*8`，否则 `parse_u64_list` 返回 -1 → `RC_BAD_PARAM`（`server.c:256`）。
- 0x03 列表里任一账号 >32 字节 → `tlv_str_list_get` 失败 → `parse_account_list` 返回 -1 → `RC_BAD_PARAM`；任一账号在库里查不到 → `missing=1` → `RC_GROUP_MEMBER_INVALID(0x0012)`；DB 读失败（`store_user_by_account<0`）→ `RC_BUSY`（`server.c:263-287,847-855`）。
- **【不存在该 tag】** 0x0401 没有"群头像/公告/建群时间/群类型"等 tag，读取侧只碰 0x01/0x02/0x03。
- 存储层还会再筛一遍：**初始成员必须全部是群主（=自己）的好友**，否则整笔回滚 → `RC_NOT_FRIEND(0x0006)`（`store_mysql.c:1420-1429`）；有 uid 不存在或去重后总数 >512 → `RC_GROUP_MEMBER_INVALID`（`store_mysql.c:1411-1419,1407`）。成员 uid 与群主重复会被静默去重（`store_mysql.c:1402-1409`）。

响应 `0x0402`（`server.c:864-869`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | `RC_OK` / `RC_BAD_PARAM` / `RC_GROUP_MEMBER_INVALID` / `RC_NOT_FRIEND` / `RC_BUSY`（映射见 §1.13） |
| 0x02 | u64 | 仅 RC_OK | 新分配的 `group_id`（MySQL 自增，`store_mysql.c:1445`） |

失败分支走 `send_result`，body **只有 `0x01`**，没有 0x02、也没有 server_time。成功 RESP 之后服务端立刻推 `0x0411`（`GE_JOIN`，见 §1.11）。
**参考端差异（这是最容易踩的坑）**：`client_gtk.c:622` 写成 `if (n > 0) tlv_put_str_list(&b, 0x03, …)` —— 成员数为 0 时**两个 list tag 都不发**，正好落进"两者皆缺"，服务端回 `RC_BAD_PARAM`；也就是说 GTK 端**建不出"只有自己的群"**。相反 `gui_client.c:1773-1807` 的 `put_account_csv` 即使 `count=0` 也会调 `tlv_put_str_list` 写出 `tag + len=2 + count=0` 的空列表（`gui_client.c:2191-2197` 不拦空），于是 Win32 端建群成功、成员只有群主。**要建"只有自己的群"，必须显式发一个 count=0 的 0x03（或 0x02）列表 tag**。kick/invite 则两个客户端都必须非空（`gui_client.c:2236` 本地拦 `!count`，服务端 `nm <= 0` 也会拦）。

### 1.2 CMD_GROUP_RENAME_REQ = 0x0403 / RESP = 0x0404

请求（`server.c:874-882`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 是 | gid；缺失或长度≠8 → `RC_BAD_PARAM`（服务端不校验 0，交给存储层：`gid==0` 直接返回 -1 → `RC_BUSY`，`store_mysql.c:1473`） |
| 0x02 | str | 是 | 新群名，非空且 ≤64 字节（`!name[0]` 判定在 879 行） |

响应 `0x0404`（`server.c:887`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | `RC_OK` / `RC_BAD_PARAM` / `RC_NO_GROUP(0x0008)` / `RC_NO_PERMISSION(0x0007)` / `RC_BUSY`。**只有这一个 tag**，新名字不回显 |

改名权限 = 群主或管理员（`group_has_permission`，`store_mysql.c:1261-1280`）；成功后推 `0x0411 event=GE_RENAME`（`server.c:888-889`），`0x05 new_name` 即新群名。

### 1.3 CMD_GROUP_DISBAND_REQ = 0x0405 / RESP = 0x0406

请求（`server.c:892-898`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 是 | gid |

响应 `0x0406`（`server.c:903`）：只有 `0x01 u16 rc`。权限：群主或管理员（`store_mysql.c:1537-1545`）；群不存在/已解散 → `STORE_NOT_FOUND` → `RC_NO_GROUP`。解散是软删除 `deleted=1` + 清空成员表（`store_mysql.c:1551-1561`），随后 `0x0411 event=GE_DISBAND` 推给全体原成员（`server.c:904-905`）。

### 1.4 CMD_GROUP_INVITE_REQ = 0x0407 / RESP = 0x0408

请求（`on_group_invite`，`server.c:908-955`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 是 | gid；`tlv_get_u64 != 1` → `RC_BAD_PARAM`（918 行） |
| 0x02 | list\<u64 定长\> | 二选一 | 被邀请人 uid 列表，上限 **512** 项（`CCP_MAX_GROUP_SIZE`，926-927 行） |
| 0x03 | list\<str\> | 二选一 | 被邀请人 account 列表，同上 |
| 0x04 | str | 否 | 附言 verify，≤128 字节（`char verify[129]`）。用 `< 0` 判非法，所以**缺失合法**、含 NUL 或超长 → `RC_BAD_PARAM`（920 行） |

- 与建群同款的"0x02 xor 0x03"规则（`server.c:919`），但**空列表不算合法**：`nm <= 0 → RC_BAD_PARAM`（`server.c:933-936`）。
- 邀请**不写成员表**，只在 `v2_group_invite` 挂一条待处理单（`server.c:937` 注释 + `store_mysql.c:1814-1831`）；被邀请人自己同意后才入群。
- 存储层过滤（务必按此实现 UI 提示）：已在群内的人（含群主、管理员）**不产生邀请**（`store_mysql.c:1767-1778`）；若过滤后为空 → 返回 1 → 见下面 `0x04=1`；同一 `(gid,to)` 已有未处理邀请时**复用旧单**、只刷新通知（`store_mysql.c:1814`）；入群资格同样要求"被邀请人是**群主**的好友"，不是"发起人的好友" → 否则 `RC_NOT_FRIEND`（`store_mysql.c:1800-1809`）；`当前成员数 + 待邀数 > 512` → `RC_GROUP_MEMBER_INVALID`（`store_mysql.c:1787-1790`）。
- 发起者权限：群主或管理员，否则 `RC_NO_PERMISSION`（`store_mysql.c:1754-1762`）。

响应 `0x0408`（`server.c:945-952`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | `RC_OK` / `RC_BAD_PARAM` / `RC_NOT_FRIEND` / `RC_GROUP_MEMBER_INVALID` / `RC_NO_GROUP` / `RC_NO_PERMISSION` / `RC_BUSY` |
| 0x02 | u64 | 仅 RC_OK | 回显 gid |
| 0x03 | u16 | 仅 RC_OK | 本次生成/复用的**待同意邀请条数**（`ninv`）；`0x04=1` 时恒为 0 |
| 0x04 | u8 | 仅 RC_OK | **`1 = 邀请对象全部已在群内，未产生任何邀请`**（存储层返回 r==1）；`0 = 至少发出了一条邀请` |

成功后服务端对每条邀请单发一帧 `0x0412`，**只发给当时在线的被邀请人**（`conn_by_user` 为空则不发，`server.c:953-954`）；离线的被邀请人下次登录时由 §1.6 的补推机制送达。
**【不一致】** `client_gtk.c:1325` 把 `0x04` 读成变量名 `partial` 并打印"（部分成员无效）"，语义正好说反——`store.h:131-135` 与 `gui_client.c:1568-1570` 都是"全部已在群内"。按 `gui_client.c` 的解释写 UI。
**【不一致】** `gui_client.c:2225-2243` 的"邀请"按钮复用 `do_group_members`，**从不发 0x04 附言**，被邀请端看到的附言恒为空串；`client_gtk.c:672` 会发。附言是可选 tag，两种做法都合规。

### 1.5 CMD_GROUP_INVITE_NOTIFY = 0x0412（S→C 推送，seq 自增）

`send_group_invite_notify`，`server.c:413-428`。**共 8 个 tag，全部由 `tlv_put_*` 无条件写入，恒存在**：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 恒有 | `invite_id`——处理邀请（0x0413）必须回填这个值 |
| 0x02 | u64 | 恒有 | `group_id` |
| 0x03 | str | 恒有 | 群名 |
| 0x04 | u64 | 恒有 | `from_uid`（邀请发起人，可能是管理员而非群主） |
| 0x05 | str | 恒有 | 发起人 account |
| 0x06 | str | 恒有 | 发起人 nickname |
| 0x07 | str | 恒有 | 附言 verify（库里的原值，可能为空串） |
| 0x08 | u64 | 恒有 | 邀请创建时间 created_ms（毫秒） |

> 锚点里只列了 0x01/0x03/0x05/0x06/0x07，实际实现是 **0x01..0x08 全带**；`0x02 group_id`、`0x04 from_uid`、`0x08 created_ms` 不可省略，`gui_client.c:2560-2566` 正是靠 0x02/0x04 直接知道群和发起人。
> 触发点只有两处：`server.c:953-954`（发邀请时，仅在线者）与 `server.c:551-557`（登录成功后把全部待处理邀请逐条补推，上限 `GROUP_INVITE_CAP = CCP_MAX_GROUP_SIZE = 512`，`server.c:29`）。同一条邀请重复登录会重复收到通知，客户端**要按 invite_id 去重**。
> 所有 str 字段可能为空串（`tlv_put_str(NULL)` 也写 `len=0`，`tlv.c:76-80`），显示时按 昵称→账号→`未命名群` 逐级回落。
> **【不一致】** `client_gtk.c:1480-1484` 只读 0x01/0x03/0x05/0x06/0x07，不读 0x02/0x04/0x08，因此它的邀请弹窗拿不到 gid。功能不受影响（同意后靠 `0x0414` 的 0x02 补），但移植时别以为这两个 tag 不存在。
> `invite_id` 是 u64：`client_gtk.c:1503-1506` 特意用堆上 `uint64_t` + `g_object_set_data_full(..., g_free)`，`gui_client.c` 用 `LPARAM`。**任何 id 字段不要用 `GPOINTER_TO_UINT`/`atoi` 承载。**

### 1.6 CMD_GROUP_INVITE_RESULT = 0x0413 / RESP = 0x0414

请求（`server.c:957-966`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 是 | `invite_id`（来自 0x0412 的 0x01） |
| 0x02 | u8 | 是 | 1=同意，0=拒绝；**`>1` 判非法** → `RC_BAD_PARAM`（963 行） |

响应 `0x0414`（`server.c:979-985`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | 见下表 |
| 0x02 | u64 | 仅 RC_OK | `group_id` |
| 0x03 | u64 | 仅 RC_OK | 回显 `invite_id` |
| 0x04 | u8 | 仅 RC_OK | 回显本次的 accept 值（1 同意 / 0 拒绝） |

| rc | 触发条件（`server.c:973-978` + 存储层） |
|---|---|
| RC_OK | 邀请单已被本人处置完毕 |
| RC_BAD_PARAM | tag 缺失/长度错、`accept>1`；或存储层返回 1 = **该邀请此前已被处理 / 人已在群内**（幂等冲突，`store_mysql.c:1943-1956`、`store_mysql.c:2048-2051`） |
| RC_NO_GROUP | 邀请单不存在，或群已解散（`STORE_NOT_FOUND` → `group_store_rc`，`server.c:291`） |
| RC_NO_PERMISSION | `to_uid != 我`（`store_mysql.c:1923-1926`） |
| RC_NOT_FRIEND | 同意时二次校验：挂起期间被群主删了好友 → 不入群、不写成员表（`store_mysql.c:1975-1984`） |
| RC_GROUP_MEMBER_INVALID | 用户不存在或入群后超容量（`store_mysql.c:1957-1960,1971-1974`） |
| RC_BUSY | 存储层返回 -1 或其它未知值（`server.c:295`） |

成功后服务端连发（`server.c:987-998`，全是推送帧、seq 自增）：
1. 同意时 → `0x0411 event=GE_JOIN`，`targets = [我的 uid]`，`notify = 全部成员（含我自己）`；
2. 同意时给自己 `0x0702 notice {0x01=0x01, 0x02="已加入群聊"}`；
3. 给发起人（在线才发）`0x0702 {type = accept?0x01:0x02, content = "对方已同意入群邀请"/"对方已拒绝入群邀请"}`。
**拒绝时也会走第 3 条**（type=0x02），且**不会**发 `0x0411`。客户端别把 notice 当成功标志——入群与否以 `0x0414` 的 rc 为准。

### 1.7 CMD_GROUP_KICK_REQ = 0x0409 / RESP = 0x040A

请求（`server.c:1001-1026`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 是 | gid |
| 0x02 | list\<u64 定长\> | 二选一 | 被移出者 uid，上限 512 项 |
| 0x03 | list\<str\> | 二选一 | 被移出者 account，上限 512 项 |
| 0x04 | — | — | **【不存在该 tag】** kick 没有附言；只有 invite 有 0x04 |

同 invite 的规则：0x02/0x03 恰好带一个（`server.c:1010`），空列表（`nm<=0`）→ `RC_BAD_PARAM`（1023 行）。

响应 `0x040A`（`server.c:1031`）：只有 `0x01 u16 rc`。存储层硬约束（`store_mysql.c:2109-2121`）：
- 目标里含**群主** → `STORE_INVALID_MEMBER` → `RC_GROUP_MEMBER_INVALID(0x0012)`（管理员也不能踢群主）；
- 目标里有**不在群内的人**（含重复项去重后仍不在） → 同一 rc，整笔失败；
- 非群主/管理员 → `RC_NO_PERMISSION`；群不存在/已解散 → `RC_NO_GROUP`。
被移出者名下该群的**待处理邀请会被一并作废**（`store_mysql.c:2139`）。成功后 `0x0411 event=GE_KICK` 推给"留下的成员 + 每个被踢者各一帧"（`server.c:329-331` 的去重逻辑保证不漏也不重）。

### 1.8 CMD_GROUP_LEAVE_REQ = 0x040B / RESP = 0x040C

请求：`0x01 u64 gid`（必填，`server.c:1039`）。响应 `0x040C`：只有 `0x01 u16 rc`（`server.c:1047`）。
- **群主不能退群** → `STORE_NO_PERMISSION` → `RC_NO_PERMISSION`（`store_mysql.c:2177-2180`）；客户端 UI 应把"退出群聊"对群主置灰，引导用解散。
- 不在该群 → `STORE_INVALID_MEMBER` → `RC_GROUP_MEMBER_INVALID`；群不存在/已解散 → `RC_NO_GROUP`。
- 成功后 `0x0411 event=GE_LEAVE`，`targets = [我自己的 uid]`，`notify = 剩余成员`；我自己不在 notify 里，但 `server.c:329-331` 的补发循环会单独给我一帧。

### 1.9 CMD_GROUP_LIST_REQ = 0x040D / RESP = 0x040E

请求（`server.c:1052-1056`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u32 | 否 | offset（行偏移，非游标）；缺失或长度≠4 一律按 0（`page_offset` 只在返回 `==1` 时取值，`server.c:245-249`） |

响应 `0x040E`：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | 恒 `RC_OK`（DB 错/超预算不发本帧，改发 `0x0701 + RC_BUSY`，`server.c:1058/1081`） |
| 0x02 | list\<record\> | 恒有 | `group_item` 记录列表（每项 `tlv_elem_begin/end` 包裹，`server.c:1075-1077`） |
| 0x03 | u8 | 恒有 | `has_more = offset+encoded < total`（`put_page_tail`，`server.c:237-243`） |
| 0x04 | u32 | 恒有 | `next_offset = offset+encoded` |

一次最多取 `GROUP_LIST_CAP = 1024` 个群（`server.c:30,1056`）；`offset > total` 被钳到 total（`server.c:1061`）→ 空列表 + `has_more=0`，不报错。列表内容 = 我作为成员的、未解散的群，按 `group_id` 升序（`store_mysql.c:2304-2307`）。

`group_item` 内层（`proto_put_group_item`，`proto.c:29-36`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 恒有 | group_id |
| 0x02 | str | 恒有 | 群名 |
| 0x03 | u16 | 恒有 | member_count（库里 `v2_group.member_count` 被截成 u16，`server.c:1073`；512 上限下不溢出） |
| 0x04 | u8 | 恒有 | 我的角色，**现场查** `store_group_member_role`；查不到（<0）时兜底成 `ROLE_MEMBER`（`server.c:1069/1074`） |

拉全循环与基础文档 §0.3 同型：`has_more==1 → offset = next_offset → 再发 0x040D`。`client_gtk.c:1129-1148`、`gui_client.c:1513-1514` 均如此。

### 1.10 CMD_GROUP_INFO_REQ = 0x040F / RESP = 0x0410（群资料 + 成员分页）

请求（`server.c:1086-1109`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 是 | gid；缺失或长度≠8 → **带内** `0x0410 {0x01 rc=RC_BAD_PARAM}`（此时 RESP 里没有 0x02..0x07） |
| 0x02 | u32 | 否 | 成员列表的 offset。**注意这个命令的 offset 是 tag 0x02，不是 0x01**——0x01 已被 gid 占掉（`server.c:1109`） |

响应 `0x0410` 成功时：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | `RC_OK`，或带内失败 `RC_BAD_PARAM / RC_NO_GROUP / RC_NO_PERMISSION / RC_BUSY`（`server.c:1091-1107`） |
| 0x02 | str | 仅 RC_OK | 群名（`g.name`） |
| 0x03 | u64 | 仅 RC_OK | 群主 uid（`g.owner_uid`） |
| 0x04 | list\<record\> | 仅 RC_OK | `member_item` 记录列表，本页条数 = 回填的 count |
| 0x05 | u8 | 仅 RC_OK | `has_more = i < n`（**用扫描指针 i 判定，不是编码条数**，`server.c:1137`） |
| 0x06 | u32 | 仅 RC_OK | **`next_offset`（4 字节）** |
| 0x07 | u32 | 仅 RC_OK | **`total`（4 字节）= 群成员总数** |

> **0x07 total 是 u32，不是 u16。** `server.c:1139` 调 `tlv_put_u32(&b, 0x07, (uint32_t)n)`；把它当 u16 读会因 `tlv_get_u16` 的"长度必须精确等于 2"检查（`tlv.c:209-217`）直接返回 -1，从而 total 永远取不到、群人数显示为 0/旧值——这是一个真实修过的 bug，`client_gtk.c:1364` 与 `gui_client.c:1534` 现在都用 `tlv_get_u32`。同理 0x06 也必须是 u32（`tlv.c:219-227`），翻页时用 u16 读会拿不到 next_offset 而停在第一页。
> 本页与 §0.3 略有不同：`0x05/0x06/0x07` 由 `server.c:1136-1139` 手写，而不是 `put_page_tail`——**tag 0x05 是 has_more、0x06 是 next_offset**（好友/群列表用的是 0x03/0x04），别套用。
> **跳过的成员不占页位置**：查不到用户资料或角色的人只 `i++`（`server.c:1123`），因此 `next_offset` 可能比本页条数大，`count` 也可能小于 `next_offset - offset`；翻页一律用服务端给的 `next_offset`，别自己加条数。
> 成员来源 = `v2_group_member` 按 `user_id` 升序（`store_mysql.c:2278-2280`），最多取 `CCP_MAX_GROUP_SIZE=512` 条（`server.c:1104`）。

`member_item` 内层（`proto_put_member_item`，`proto.c:38-46`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 恒有 | user_id |
| 0x02 | str | 恒有 | account |
| 0x03 | str | 恒有 | nickname |
| 0x04 | u8 | 恒有 | role：`ROLE_OWNER 0 / ROLE_ADMIN 1 / ROLE_MEMBER 2` |
| 0x05 | u64 | 恒有但**恒为 0** | join_time：tag 一定会出现在报文里，但服务端写死 `mi.join_time = 0`（`server.c:1129`），库里 `join_ms` 并未被带出来（`store_mysql.c:1295-1304` 只写不读）。**客户端不要显示"入群时间"**，会全是 1970-01-01 |

### 1.11 CMD_GROUP_EVENT_NOTIFY = 0x0411（S→C 推送，seq 自增）

`group_event_notify`，`server.c:304-333`。**6 个 tag 全部无条件写入**：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 恒有 | gid |
| 0x02 | u8 | 恒有 | event：`GE_JOIN 0x01 / GE_LEAVE 0x02 / GE_KICK 0x03 / GE_RENAME 0x04 / GE_DISBAND 0x05`（`ccp.h:145-149`，已核对） |
| 0x03 | u64 | 恒有 | operator uid（操作者＝当前连接的我；GE_JOIN 走邀请同意时是**发起人** `inv.from_uid`，不是新成员，`server.c:988`） |
| 0x04 | list\<u64 定长\> | 恒有（可为空列表） | 受影响成员 uid 集合，`count(2B) + 8B 大端 u64×n`（`buf_put_u64_raw` 循环，`server.c:319-320`）。GE_RENAME/GE_DISBAND 时 `count=0`，**tag 仍然存在**（315 行的 `tlv_put_list_hdr` 总是写头） |
| 0x05 | str | 恒有 | 新群名；**非改名事件时是空串**（`new_name ? new_name : ""`，`server.c:322`），别当"tag 不存在"来判断 |
| 0x06 | u64 | 恒有 | 服务端 now_ms（`server.c:323`） |

> 锚点只列到 0x05；实际实现还带 **0x06 时间戳**，缺它不算违规但客户端不能假定没有。

各事件的 tag 组合（逐条对回 handler）：

| 事件 | 触发处 | `0x03 operator` | `0x04 targets` | `0x05 new_name` | 谁会收到 |
|---|---|---|---|---|---|
| GE_JOIN(0x01) | 建群 `server.c:870-871` | 群主 | 请求里的初始成员（不含自动入群的群主本人） | 空串 | notify=全体成员（含群主） |
| GE_JOIN(0x01) | 同意邀请 `server.c:988-989` | 发起人 from_uid | `[新成员 uid]` 1 项 | 空串 | notify=全部成员（含新成员自己） |
| GE_RENAME(0x04) | `server.c:888-889` | 操作者 | 空列表 | **新群名** | 全体成员 |
| GE_DISBAND(0x05) | `server.c:904-905` | 操作者 | 空列表 | 空串 | 解散前的全体成员 |
| GE_KICK(0x03) | `server.c:1032-1033` | 操作者 | 被踢者列表 | 空串 | 留下的人 + 每个被踢的人（各一帧） |
| GE_LEAVE(0x02) | `server.c:1048-1049` | 离开者 | `[离开者 uid]` 1 项 | 空串 | 剩余成员 + 离开者本人 |

投递算法（`server.c:327-331`）：先给 `notify[]` 每人一帧，再给**不在 notify 里的** targets 各补一帧；同一个 buf 复用，所以**多人收到的 0x04/0x05 完全相同**，区分点只在 seq。离线收不到，且**群事件不补投**（无队列）——客户端重连后必须重拉 `0x040D`/`0x0410` 校准本地群状态。
处理建议（两个参考端一致）：`targets` 含自己 → 我"被踢/被拉/退群"，走 `group_drop(gid)` + 重拉群列表（`client_gtk.c:1407-1434`、`gui_client.c:2596-2607`）；`GE_RENAME` → 就地改名（`client_gtk.c:1436-1452`）；未知 event → 打日志丢弃，不要断言（`client_gtk.c:1457-1459`）。

### 1.12 群邀请状态机（0x0407 → 0x0412 → 0x0413 → 0x0414）

```
A(群主/管理员) ──0x0407 {gid, 0x03 accounts, 0x04 verify}──▶ 服务端
   服务端：过滤已在群内者 → 校验"是群主好友" → 写 v2_group_invite(state=0)
A ◀──0x0408 {rc, gid, ninv, all_in_already}──  服务端
B(在线时立即/离线时下次登录后补推) ◀──0x0412 {invite_id,gid,群名,from_uid,…}──  服务端
B ──0x0413 {invite_id, accept}──▶ 服务端
   同意：state=1 → 写 v2_group_member → 事件 GE_JOIN 广播给全体成员 + notice
   拒绝：state=2 → 只给 A 发 notice(type=0x02)
B ◀──0x0414 {rc, gid, invite_id, accept}──  服务端
```
- 邀请单 `state`：0=待处理，1=已同意，2=已拒绝（`store_mysql.c:1944/1985/2052`）。非 0 再处理一律 `RC_BAD_PARAM`——**客户端必须自己把已处置的邀请从待处理列表里摘掉**，重复点"同意"不会返回"已处理"。
- 0x0413 只能由**被邀请人本人**发（`to_uid != 我` → `RC_NO_PERMISSION`）。
- 邀请挂起期间群主把 B 删好友 → B 同意时 `RC_NOT_FRIEND`，且成员表不变（`store_mysql.c:1975-1984`）。
- 被踢时名下待处理邀请被作废（`store_mysql.c:2139`），之后 0x0413 得到 `RC_NO_GROUP`（邀请行已不在 pending 语义内，走 `STORE_NOT_FOUND`）。

### 1.13 存储层返回 → 线格式 RC 的收敛

`group_store_rc`，`server.c:289-296`（0x0402/0x0404/0x0406/0x0408/0x040A/0x040C/0x0414 全部经它）：

| store_* 返回 | 线格式 rc |
|---|---|
| 0 | `RC_OK 0x0000` |
| `STORE_NOT_FOUND (2)` | `RC_NO_GROUP 0x0008` |
| `STORE_NO_PERMISSION (4)` | `RC_NO_PERMISSION 0x0007` |
| `STORE_INVALID_MEMBER (3)` | `RC_GROUP_MEMBER_INVALID 0x0012` |
| `STORE_NOT_FRIEND (6)` | `RC_NOT_FRIEND 0x0006` |
| `-1`（DB/参数错误）及其它 | `RC_BUSY 0x000D` |
| `1` | 仅 `0x0407` 解释为"全部已在群内"并发 `RC_OK`；其它命令把 1 当未知值 → `RC_BUSY`（`server.c:941` 的 `r != 0 && r != 1` 是唯一放行 1 的地方） |

`RC_RATE_LIMITED(0x000F)`、`RC_DIGEST_MISMATCH(0x000B)` 在 0x04xx/0x05xx **没有任何触发点**（全文件仅 `server.c:1709` 在文件带用 RC_DIGEST_MISMATCH）。

## 2. 0x05xx 聊天

命令对（`ccp.h:75-81`）：`0x0501 → 0x0502`（私聊发/ACK）、`0x0503`（私聊投递）、`0x0504`（接收确认）、`0x0505 → 0x0506`（群聊发/ACK）、`0x0507`（群聊投递）。
分发：`0x0501/0x0505 → on_p2p_send/on_group_send`（`server.c:1895-1896`）、`0x0504 → on_offline_ack`（`server.c:1897`，与 `0x0203` 同一个函数）。

### 2.1 CMD_P2P_CHAT_SEND = 0x0501 / CMD_P2P_CHAT_ACK = 0x0502

请求（`on_p2p_send`，`server.c:1186-1231`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 否（**服务端不读**） | 约定语义是"发送方 uid"。`server.c` 全程只用 `c->user_id`（1215 行），**没有一处读取 0x01**；`client_gtk.c:783` 会带上自己 uid，`gui_client.c:2269-2270` 不带。带或不带都不影响结果 |
| 0x02 | u64 | 是 | 对方 uid（= 落库后的 `conv_id`）。缺失/长度≠8/为 0 → `RC_BAD_PARAM`（1192 行） |
| 0x03 | u8 | 是 | `msg_type`，合法范围 `MT_TEXT 0x01 … MT_IMAGE_REF 0x04`（`ccp.h:133-136`）；越界或缺失 → `RC_BAD_PARAM`（1193 行） |
| 0x04 | bytes | 是 | content 原始字节。缺失、`len==0`、或 `len > MAX_CONTENT(8192)` → `RC_BAD_PARAM`（1195-1196 行）。**必须用 `tlv_put_bytes`，不要用 `tlv_put_str`**：str 通道含 NUL 会被服务端判非法（`tlv.c:244`） |
| 0x05 | — | — | **【不存在该 tag】** 读取序列里没有 0x05（0x01 之后直接跳到 0x06）。send_time 由服务端 `now_ms()` 生成（1220 行），客户端传了也无效 |
| 0x06 | u64 | 是 | `client_msg_no`，**幂等键**，非 0；缺失/为 0 → `RC_BAD_PARAM`（1197 行） |

> **请求里没有 conv_type tag**：会话类型由 cmd 决定（`0x0501 ⇒ CT_P2P`、`0x0505 ⇒ CT_GROUP`，`server.c:1213/1270`）。锚点里"包括 conv_type"的说法在实现中对应的是**响应/投递里的 msg_item 内层 0x02**，不是请求 tag。

响应 `0x0502`（`chat_ack`，`server.c:1168-1177`；**三个 tag 恒存在**，seq 回显请求）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | 见下表 |
| 0x02 | u64 | 恒有 | `msg_id`；**失败时为 0**；幂等重发命中时为**首条消息的旧 msg_id** |
| 0x03 | u64 | 恒有 | 服务端 now_ms（毫秒），校时用 |

| rc（0x0502） | 触发条件 |
|---|---|
| RC_OK | 已入库并投递/入队（`r==0`），或幂等命中（`r==1`，msg_id 为旧值） |
| RC_BAD_PARAM | 0x02/0x03/0x04/0x06 任一非法（`1198`）；或 `client_msg_no` 重复但内容不一致（`STORE_IDEM_CONFLICT`，见 §2.5） |
| RC_NOT_FRIEND(0x0006) | 我和对方不是好友（`store_friend_exists==0`，`server.c:1203-1204`）——私聊没有"陌生人"通道 |
| RC_NO_USER(0x0002) | 好友表指向的 uid 在 v2_user 里已不存在（`chat_deliver_rc(r, RC_NO_USER)`，`server.c:1226`） |
| RC_BUSY | 存储层失败（好友查询、事务、INSERT 等） |

对方**离线**时服务端额外给自己推一帧 `0x0702 notice {0x01 type=0x03, 0x02 str="对方当前离线，消息将在其登录后送达"}`（`server.c:1207-1210`）——这是提示，不是错误；消息本身仍是 `RC_OK`。

### 2.2 CMD_GROUP_CHAT_SEND = 0x0505 / CMD_GROUP_CHAT_ACK = 0x0506

请求（`on_group_send`，`server.c:1233-1287`）：与 0x0501 同型，只把 `0x02` 的含义换成 gid。

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 否（服务端不读） | `client_gtk.c:796-797` 把 gid 同时写进 0x01 和 0x02（冗余），`gui_client.c:2269` 只写 0x02。服务端只读 0x02 |
| 0x02 | u64 | 是 | **gid**（= 落库后的 conv_id）；为 0 → `RC_BAD_PARAM` |
| 0x03 | u8 | 是 | msg_type，`MT_TEXT..MT_IMAGE_REF` |
| 0x04 | bytes | 是 | content，`0 < len ≤ 8192` |
| 0x05 | — | — | **【不存在该 tag】** |
| 0x06 | u64 | 是 | client_msg_no（幂等键） |

响应 `0x0506`：与 0x0502 完全同构（`0x01 rc / 0x02 msg_id / 0x03 now_ms`，`server.c:1245/1251/1255/1261/1281/1284`）。

| rc（0x0506） | 触发条件 |
|---|---|
| RC_OK | 已入库并向除自己外的成员投递 |
| RC_BAD_PARAM | 参数非法，或幂等冲突（内容不一致） |
| RC_NO_GROUP | gid 不存在/已解散（`server.c:1251`），或成员 uid 已失效（`chat_deliver_rc(r, RC_NO_GROUP)`，1281 行） |
| RC_NO_PERMISSION | 我不在该群（`store_group_member_role < 0`，`server.c:1254-1257`） |
| RC_BUSY | 成员列表读取失败等存储错误（`server.c:1261`） |

群发**没有**"对方离线"notice；收件人集合 = 全部成员去掉发送者自己（`server.c:1264-1266`），因此**自己的其它在线设备不会实时收到这条群消息**（私聊同理，`recipient = to` 只有一个，`server.c:1221-1222`）——多端同步需要客户端自己做，或改用文件带/重登补投之外的手段。若群只有我一人，`recipient_count = 0`，服务端仍会写消息并回 `RC_OK + msg_id`，只是无人投递（`store_mysql.c:543` 的 `count==0 → 1`）。

### 2.3 CMD_CHAT_DELIVER = 0x0503 / CMD_GROUP_CHAT_DELIVER = 0x0507（S→C 实时投递）

`deliver_chat`，`server.c:1145-1166`。两条命令**共用同一个 body 布局**，只靠 cmd 区分（`server.c:1163-1164`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | list\<record\> | 恒有 | **列表里固定只有 1 条** `msg_item`（`count=1`，`server.c:1161`），但外层仍是完整的列表 TLV：`count(2B) + elem_len(2B) + 内层 TLV`。解析要按列表遍历，别按"内层 TLV 直接跟在 body 后"读 |
| 0x02 | u64 | 恒有 | 服务端 now_ms |

seq 是服务端自增（`next_seq()`），**与请求 seq 无关**。`client_gtk.c:1695-1696`、`gui_client.c:2671-2672` 都调用同一个"列表→msg_item"解析入口（tag 传 0x01）。

`msg_item` 内层（`proto_put_msg_item`，`proto.c:4-16`；与 `spec-wire-auth-friend.md` §2.4 同一条记录）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 恒有 | msg_id（全局自增，同时是离线游标与 ACK 的键） |
| 0x02 | u8 | 恒有 | conv_type：`CT_P2P 0x01 / CT_GROUP 0x02` |
| 0x03 | u64 | 恒有 | conv_id：P2P 是**对方 uid**，群聊是 gid |
| 0x04 | u64 | 恒有 | from_uid（发送者） |
| 0x05 | u8 | 恒有 | msg_type |
| 0x06 | **bytes** | 恒有 | content，**不保证 NUL 结尾**，客户端要自己拷贝并补 0（`client_gtk.c:907-909`；同一注见 `spec-wire-auth-friend.md` §2.4） |
| 0x07 | u64 | 恒有 | send_time（服务端 now_ms，毫秒） |

会话键规则（两个参考端一致）：`CT_GROUP → key = conv_id`；`CT_P2P → key = (from_uid == 我 ? conv_id : from_uid)`（`gui_client.c:1279-1280`、`client_gtk.c:921`）。只按 `conv_id` 或只按 `from_uid` 分组都会把消息塞错窗口。

### 2.4 CMD_CHAT_RECV_ACK = 0x0504（C→S，无响应）

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u64 | 是 | 已渲染/已落盘的 `msg_id` |

- 与 `0x0203` 完全同一个处理函数 `on_offline_ack`（`server.c:615-626`，分发在 `server.c:1879` 与 `1897`）：只取 `0x01`，其它 tag 一律忽略；**没有应答帧**，seq 被丢弃（`on_offline_ack` 不接收 seq）。
- `0x01` 缺失、长度≠8 或值为 0 → **静默 return**，连日志都没有（`server.c:618`）；删除失败/记录不存在只打 `LOGW`（`server.c:620-625`）。**因此 0x0504 必须做成幂等 + 可重发**。
- **离线队列与 0x02xx 是同一张表**：`store_msg_deliver` 为**每一个收件人**（不管在线与否）在 `v2_offline` 插一行，`expire_ms = now + 7 天`（`store_mysql.c:2487` + `OFFLINE_RETENTION_MS`，`store_mysql.c:18`）；`0x0201` 拉的是这张表（`store_mysql.c:2548-2552`，`expire_ms > now` 才返回），`0x0203/0x0504` 都是"按 `(user_id, msg_id)` 删一行"。
  → **推论（必须实现）**：收到 `0x0503/0x0507` 实时投递后也要发 `0x0504`，否则同一条消息会在下次登录时经 `0x0201` 重复补投；7 天不确认则自动过期消失。

### 2.5 client_msg_no 幂等语义

`store_msg_deliver`（`store_mysql.c:2398-2500`）以 `(from_uid, client_msg_no)` 为唯一键去重（SQL 见 `store_mysql.c:2343-2344`，**不含 conv_type/conv_id**）：

| 情况 | 服务端行为 | 客户端看到的 ACK |
|---|---|---|
| 全新 | INSERT + 为每个收件人插离线行，返回 0 | `RC_OK + 新 msg_id`，并按 §2.3 实时投递 |
| `client_msg_no` 重复且 conv_type/conv_id/from_uid/msg_type/content 全一致 | 返回 1，**不再插入任何行、不再实时投递**（`server.c:1230` 的 `if (r == 0)`） | `RC_OK + 原来的 msg_id`（`store_mysql.c:2388-2393`） |
| `client_msg_no` 重复但内容不一致 | 返回 `STORE_IDEM_CONFLICT(5)`，未写入任何数据 | `RC_BAD_PARAM + msg_id=0`（`server.c:1179-1184,1225-1228`） |
| `client_msg_no == 0` | 服务端在解析阶段就拒（`server.c:1197`） | `RC_BAD_PARAM + msg_id=0` |

→ 客户端重发策略：**同一条待确认消息固定复用同一个 `client_msg_no`**（`gui_client.c:2264-2265` 用 `random_u64()` 且保证非 0，`client_gtk.c:787/800` 用自增 `g_client_msg_no++`）。超时未收到 `0x0502/0x0506` 就原样重发；改文字重发必须换一个新 `client_msg_no`，否则得到 `RC_BAD_PARAM`。收到 `RC_BAD_PARAM + msg_id=0` 时**必须恢复草稿**（`gui_client.c:1415-1420`），别静默丢消息。

### 2.6 与 0x02xx 的分工（同一批消息的三条通路）

```
A ──0x0501/0x0505──▶ 服务端 ──写 v2_message + v2_offline(每个收件人)──┐
   ◀──0x0502/0x0506 (RC_OK, msg_id)───────────────────────────────┘
   （B 在线）B ◀──0x0503/0x0507 (list{msg_item}, now_ms)──  服务端
             B ──0x0504 {msg_id}──▶ 服务端（删 v2_offline 行，无应答）
   （B 离线）B 登录后 ◀──0x0102{0x08 pending_count,0x09 has_more}──
             B ──0x0201 {cursor,msg_id 游标}──▶ 服务端 ◀──0x0202(list,has_more,next_cursor)
             B ──0x0203 {msg_id}──▶ 服务端（与 0x0504 同一函数）
```
`0x0503` 与 `0x0202` 里出现的是**同一条 msg_id**，去重责任在客户端（`gui_client.c:1309-1312` 注释明确：只有真正落盘的消息才 ACK，空间不足时不 ACK，留给下次同步重投）。

## 3. 0x07xx 通用带

### 3.1 CMD_ERROR = 0x0701（S→C）

`send_error`（`server.c:139-143`）→ `proto_send_error`（`proto.c:58-71`）：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u16 | 恒有 | rc。本带出现过的取值：`RC_NOT_LOGIN(0x0005)`（未登录，`server.c:1868`）、`RC_VERSION_UNSUPPORT(0x000E)`（flag 带 ENCRYPTED/FRAGMENT，`server.c:1859`；未知 cmd，`server.c:1906`；帧头 version≠0x02 时回一帧后**立即断连**，`server.c:2085-2088`；magic 错则连 error 都不发，直接断）、`RC_BAD_PARAM`、`RC_BUSY`（列表/编码失败，`server.c:1058/1081/1140`） |
| 0x02 | u16 | 恒有 | **出错的请求 cmd**（`proto_send_error` 的 `cmd` 形参）。`reject_busy` 走裸帧时固定为 0（`server.c:1928`） |
| 0x03 | str | 恒有 | 描述文本；`send_error` 填的是 `ccp_rc_name(rc)`，即大写常量名去掉 `RC_` 前缀的字符串（`server.c:141` + `util.c:348-376`，例：`"NOT_LOGIN"`、`"BUSY"`、`"VERSION_UNSUPPORT"`）；`reject_busy` 填 `"server busy"`。未列入该 switch 的 rc 得到 `"UNKNOWN"`。可能为空串 |

- **seq 规则有两套**：因请求触发的 error 回显该请求 seq（可用 seq 配对）；而 `reject_busy`（连接满员/不可 select）用 `seq = 0` 且此时连接还没有任何在途请求（`server.c:1933-1943`）。
- **【不一致】** `gui_client.c:1701-1725` 的 `handle_error_response` 只读 `0x01 rc` 和 `0x03 desc`，**不读 0x02 cmd**，靠 seq 找回挂起请求；`client_gtk.c:1627-1638` 三个 tag 都读。自己实现时应读 0x02——`0x040D/0x040F` 的编码失败就是靠它才知道是哪一个列表请求失败了。

### 3.2 CMD_NOTICE = 0x0702（S→C 推送，seq 自增）

`proto_send_notice`（`proto.c:73-85`），调用处一律传 `next_seq()`：

| tag | 类型 | 必填 | 说明 |
|---|---|---|---|
| 0x01 | u8 | 恒有 | type。全实现只用到三个值：`0x01` 成功类提示、`0x02` 拒绝类提示、`0x03` 对方离线提示 |
| 0x02 | str | 恒有 | content 文本（UTF-8，可为空串） |

本带（0x04xx/0x05xx）实际发出的 notice 全表：

| type | content | 触发 | 位置 |
|---|---|---|---|
| 0x01 | `已加入群聊` | 同意入群邀请后发给本人 | `server.c:990` |
| 0x01 | `对方已同意入群邀请` | 发给邀请发起人 | `server.c:995-996` |
| 0x02 | `对方已拒绝入群邀请` | 发给邀请发起人 | `server.c:995-996` |
| 0x03 | `对方当前离线，消息将在其登录后送达` | 私聊发给离线对端，发给发送方自己 | `server.c:1208` |

（好友带的 `已添加好友 / 对方已同意好友申请 / 对方已拒绝好友申请` 见 `spec-wire-auth-friend.md` §3.3，type 值同上，不重复计。）
- **notice 不带 rc**，不能当成功标志；成功与否以对应 RESP 为准。
- notice 也可能发给**当前会话之外的连接**（如发起人），且 seq 与请求无关 → 客户端必须按 cmd 分派、按 type 决定样式（`type != 0x01` 用醒目样式）。
- **【不一致】** `gui_client.c:2712-2716` 的 `CMD_NOTICE` 分支只读 `0x02 content`，**完全忽略 0x01 type**，一律按普通通知打印；`client_gtk.c:1640-1647` 会打印 `提示[0x%02X]`。自己实现请读 type。

### 3.3 本带通用骨架

- `send_result` → `proto_send_result`（`proto.c:48-56`）：body 只有 `0x01 u16 rc`。0x0404/0x0406/0x040A/0x040C 四条响应就是它（`server.c:887/903/1031/1047`），**没有第二个 tag，不要试图解析 gid/名字回显**。
- `put_page_tail(b, list_pos, encoded, offset, total, more_tag, next_tag)`（`server.c:237-243`）：回填列表 count 后追加 `more_tag u8 = (offset+encoded < total)` 与 `next_tag u32 = offset+encoded`。群组带里 0x040E 用 `(0x03, 0x04)`，0x0410 **不走这个函数**而用 `(0x05, 0x06)` + 额外的 `0x07 u32 total`。
- `page_offset(body, blen, tag)`（`server.c:245-249`）：**只有 tag 存在且长度精确为 4 才取值**，否则按 0，且不会因此报错——客户端把 offset 误写成 u16/u64，服务端只会当成"从第 0 行开始"。
- `parse_u64_list` / `parse_account_list`（`server.c:251-287`）：前者要求 `len == 2 + count*8` 精确匹配；后者逐项 `account_normalize` 并查库，未知项置 0 并置 `*missing`。返回 `-2` 统一映射 `RC_BUSY`，`-1` 映射 `RC_BAD_PARAM`。
- `conn_status(uid)`（`server.c:125-129`）：在线返回该连接登录时选的状态，否则 `ST_OFFLINE`；群组带只在成员/好友视图的间接语义里用到，本身不输出在线状态字段——**0x0410 的 member_item 没有 status tag**。

## 4. 最小报文示例（0x04xx / 0x05xx / 0x07xx）

```
# ---- 群组带 ----
GROUP_CREATE_REQ  0x0401 seq=21 body: 0x01=str"实验一组", 0x03=list(str){ "bob42484", "carol77" }
GROUP_CREATE_RESP 0x0402 seq=21 body: 0x01=u16=0x0000, 0x02=u64=1001                  # 失败时只有 0x01
GROUP_EVENT       0x0411 seq=(服务端自增) body: 0x01=u64=1001, 0x02=u8=0x01(GE_JOIN), 0x03=u64=10002,
                  0x04=list{u64:10003,10004}, 0x05=str"", 0x06=u64=1735300500000
GROUP_RENAME_REQ  0x0403 seq=22 body: 0x01=u64=1001, 0x02=str"网络实验二组"
GROUP_RENAME_RESP 0x0404 seq=22 body: 0x01=u16=0x0000                                  # send_result，仅此一个 tag
GROUP_EVENT       0x0411 body: 0x01=1001, 0x02=0x04(GE_RENAME), 0x03=10002, 0x04=list{count=0},
                  0x05=str"网络实验二组", 0x06=u64=now_ms
GROUP_INVITE_REQ  0x0407 seq=23 body: 0x01=u64=1001, 0x03=list(str){"dave09"}, 0x04=str"一起来做实验"
GROUP_INVITE_RESP 0x0408 seq=23 body: 0x01=u16=0x0000, 0x02=u64=1001, 0x03=u16=1, 0x04=u8=0   # 0x04=1 → 对象全在群内
GROUP_INVITE_NOTIFY 0x0412 seq=(服务端) body: 0x01=u64=5007, 0x02=u64=1001, 0x03=str"网络实验二组",
                  0x04=u64=10002, 0x05=str"alice42484", 0x06=str"爱丽丝", 0x07=str"一起来做实验", 0x08=u64=1735300510000
GROUP_INVITE_RESULT 0x0413 seq=41(dave 侧) body: 0x01=u64=5007, 0x02=u8=1
GROUP_INVITE_RESULT_RESP 0x0414 seq=41 body: 0x01=u16=0x0000, 0x02=u64=1001, 0x03=u64=5007, 0x04=u8=1
                  → 随后 0x0411 GE_JOIN(targets=[10005]) 与若干 0x0702 notice
GROUP_KICK_REQ    0x0409 seq=24 body: 0x01=u64=1001, 0x03=list(str){"carol77"}
GROUP_KICK_RESP   0x040A seq=24 body: 0x01=u16=0x0000
GROUP_LEAVE_REQ   0x040B seq=25 body: 0x01=u64=1001        # 群主发 → 0x040C body: 0x01=u16=0x0007(RC_NO_PERMISSION)
GROUP_DISBAND_REQ 0x0405 seq=26 body: 0x01=u64=1001
GROUP_DISBAND_RESP 0x0406 seq=26 body: 0x01=u16=0x0000

GROUP_LIST_REQ    0x040D seq=27 body: 0x01=u32=0
GROUP_LIST_RESP   0x040E seq=27 body: 0x01=u16=0x0000,
                  0x02=list{ elem{0x01=u64:1002,0x02=str"网络实验二组",0x03=u16:3,0x04=u8:0x00},
                             elem{...} }, 0x03=u8=0, 0x04=u32=2

GROUP_INFO_REQ    0x040F seq=28 body: 0x01=u64=1002, 0x02=u32=0     # offset 是 0x02，不是 0x01！
GROUP_INFO_RESP   0x0410 seq=28 body: 0x01=u16=0x0000, 0x02=str"网络实验二组", 0x03=u64=10002,
                  0x04=list{ elem{0x01=u64:10002,0x02=str"alice42484",0x03=str"爱丽丝",0x04=u8:0x00,0x05=u64:0}, ... },
                  0x05=u8=1, 0x06=u32=2, 0x07=u32=3                 # 0x06/0x07 必须是 u32
GROUP_INFO_REQ    0x040F seq=29 body: 0x01=u64=1002, 0x02=u32=2     # 用 0x06 的值续拉，直到 0x05==0

# ---- 聊天带 ----
P2P_CHAT_SEND     0x0501 seq=30 body: 0x01=u64=10002, 0x02=u64=10003, 0x03=u8=0x01(MT_TEXT),
                  0x04=bytes"在吗"(len=6), 0x06=u64=8801
P2P_CHAT_ACK      0x0502 seq=30 body: 0x01=u16=0x0000, 0x02=u64=90031, 0x03=u64=1735300600000
                  →（若 10003 离线）0x0702 seq=(服务端) body: 0x01=u8=0x03, 0x02=str"对方当前离线，消息将在其登录后送达"
CHAT_DELIVER      0x0503 seq=(服务端) body: 0x01=list{ elem{0x01=u64:90031,0x02=u8:0x01,0x03=u64:10002,
                  0x04=u64:10002,0x05=u8:0x01,0x06=bytes"在吗",0x07=u64:1735300600000} }, 0x02=u64=1735300600001
CHAT_RECV_ACK     0x0504 seq=(任意) body: 0x01=u64=90031            → 无任何应答
P2P_CHAT_SEND     0x0501 seq=31 body: 同上 0x06=u64=8801（重发同一个 client_msg_no）
P2P_CHAT_ACK      0x0502 seq=31 body: 0x01=u16=0x0000, 0x02=u64=90031, 0x03=u64=…   # 幂等：旧 msg_id，不再二次投递
GROUP_CHAT_SEND   0x0505 seq=32 body: 0x02=u64=1002, 0x03=u8=0x01, 0x04=bytes"提交时间定了", 0x06=u64=8802
GROUP_CHAT_ACK    0x0506 seq=32 body: 0x01=u16=0x0000, 0x02=u64=90032, 0x03=u64=1735300610000
GROUP_CHAT_DELIVER 0x0507 seq=(服务端) body: 0x01=list{ elem{0x01=90032,0x02=0x02,0x03=1002,0x04=10002,
                  0x05=0x01,0x06=bytes"提交时间定了",0x07=1735300610000} }, 0x02=u64=…
                  → 每个收件人各回 0x0504 {0x01=u64:90032}

# ---- 通用带（异常路径示例）----
GROUP_LIST_REQ    0x040D seq=33 body: 0x01=u64=0            # offset 宽度写错（应为 u32）→ 被当成 0，不报错
ERROR             0x0701 seq=34 body: 0x01=u16=0x0005, 0x02=u16=0x040D, 0x03=str"NOT_LOGIN"   # 未登录时发本带命令
ERROR             0x0701 seq=35 body: 0x01=u16=0x000D, 0x02=u16=0x0410, 0x03=str"BUSY"         # 0x0410 编码超预算/DB 错，此时没有 0x0410
NOTICE            0x0702 seq=(服务端) body: 0x01=u8=0x01, 0x02=str"已加入群聊"
```

## 5. 重实现清单（易错点速查）

| # | 易错点 | 正确做法（出处） |
|---|---|---|
| 1 | 把 `0x040F` 当响应 | 0x040F 是 REQ，RESP 是 0x0410（`ccp.h:68-69`） |
| 2 | 群资料 `0x07 total` / `0x06 next_offset` 按 u16 读 | 两者都是 u32（`server.c:1138-1139`）；u16 读会返回 -1，翻页直接卡死 |
| 3 | 群资料续拉时用"0x05/0x06"以外的 tag 约定 | 本命令 has_more=0x05、next_offset=0x06（好友/群列表才是 0x03/0x04） |
| 4 | 建群/邀请两个成员列表都发或都不发 | 恰好一个（`server.c:839/919/1010`）；空列表：建群允许、邀请/踢人不允许 |
| 5 | 把 `0x0408` 的 `0x04` 读成"部分无效" | 它是"邀请对象全部已在群内"（`store.h:131-135`；GTK 端命名误导，见 §1.4） |
| 6 | 显示 `member_item 0x05 join_time` | 服务端写死 0（`server.c:1129`），别显示 |
| 7 | 以为 `ROLE_OWNER` 是 1 | 是 0（`ccp.h:141`）；用 `role>2` 判非法可以，用 `role!=0` 判"非群主"是错的 |
| 8 | 群主点"退群" | 存储层直接 `RC_NO_PERMISSION`（`store_mysql.c:2177-2180`），UI 应置灰 |
| 9 | 只 ACK `0x0503`，不 ACK 离线补投 | 实时投递也要 `0x0504`，否则下次登录重复（`v2_offline` 与 0x02xx 同表） |
| 10 | 重发消息换新 `client_msg_no` | 复用同一个才能幂等；改内容才换新号（§2.5） |
| 11 | 把 content 当 C 字符串塞进 `0x04` | 用 `tlv_put_bytes`，长度可含任意字节（`server.c:1195` 用 `tlv_get_bytes`） |
| 12 | 期望 `0x0504`/`0x0203` 有响应 | 无应答帧，seq 被丢弃（`server.c:615`）；自己做超时重发 |
| 13 | 用 `0x0411` 补投推断离线期间的群变化 | 群事件无队列，离线期间的推送永久丢失 → 重连后重拉 `0x040D/0x0410` |
| 14 | 0x0701 只按 seq 配对 | 通知类 error/notice 的 seq 是自增的，必须按 cmd 分派；`0x02 cmd` 要读（`proto.c:62-64`） |
