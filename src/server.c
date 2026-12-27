/* CCP v2 单线程服务端 */
#include "ccp.h"
#include "net.h"
#include "tlv.h"
#include "proto.h"
#include "store.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <errno.h>

#ifdef _WIN32
#  include <direct.h>
#  include <windows.h>
#  define mkdir_one(p) _mkdir(p)
#else
#  include <sys/stat.h>
#  define mkdir_one(p) mkdir(p, 0755)
#endif

#define MAX_CONN       64                    /* 最大并发连接数=连接表与下载表槽位数，满了直接 reject_busy */
#define HB_TIMEOUT_MS  90000                 /* 心跳超时 90s，超过此时间无心跳判掉线 */
#define MAX_BATCH      50                    /* 单批最大处理条数，防止单请求阻塞事件循环 */
#define FRIEND_CAP     1024                  /* 单个用户好友列表上限 */
#define FRIEND_REQ_CAP 256                   /* 单个用户待处理好友申请上限 */
#define GROUP_INVITE_CAP CCP_MAX_GROUP_SIZE  /* 群邀请上限=群最大成员数（邀请数不超过群容量） */
#define GROUP_LIST_CAP 1024                  /* 用户所在群列表上限 */
/* 列表 TLV 的长度字段只有 16 位。每页最多编码这么多字节的条目，
 * 剩下的通过 has_more/next_offset 让客户端续传，避免整包超长后永久 RC_BUSY。
 * 单条上限约 8.3KB（一条消息），0xD000 + 8.3KB 仍小于 0xFFFF。 */
#define LIST_PAGE_BUDGET 0xD000u             /* 单页编码字节预算≈53KB(53248)，超出即截断本页；余量 0xFFFF-0xD000=12287 够再放一条最大消息 */

/* ---------------- 全局状态与下载事务表 ---------------- */

typedef struct {
    int used;                                /* 槽位是否占用（0=空闲，1=使用中） */
    sock_t fd;                               /* 该下载绑定的客户端 socket */
    uint64_t user_id;                        /* 下载者用户 ID（做权限校验用） */
    uint64_t file_id;                        /* 正在下载的文件 ID */
    uint64_t acked;                          /* 对端已确认收到的字节数（滑动窗口下界） */
    uint64_t sent_end;                       /* 已发送到的数据偏移（已发数据上界），acked~sent_end 为在途数据 */
} download_tx_t;                             /* 单个文件下载事务的传输进度，用于流控与断点续传 */

static conn_t g_conns[MAX_CONN];             /* 连接表，每个槽位存放一个客户端连接状态 */
static download_tx_t g_downloads[MAX_CONN];  /* 下载事务表，与连接槽位一一对应（同下标） */
static int g_nconn;                          /* 当前活跃连接数（用于判满与遍历上界） */
static uint32_t g_seq = 1;                   /* 全局序列号发生器，起始 1，给请求/消息编号 */
static char g_data_dir[256] = "data";        /* 数据根目录 */
static char g_file_dir[300] = "data/files";  /* 文件存储目录（比根目录多 "/files"，故留 300） */

/* ---------------- 基础工具 ---------------- */

/* 功能：把控制台文本转换为 UTF-8 */
static void console_utf8(void)
{
#ifdef _WIN32
    SetConsoleOutputCP(65001);
    SetConsoleCP(65001);
#endif
}

static uint32_t next_seq(void) { return g_seq++; }

/* 功能：判断套接字是否可读/可写 */
static int socket_selectable(sock_t fd)
{
#ifdef _WIN32
    (void)fd;
    return 1;
#else
    return (uintptr_t)fd < (uintptr_t)FD_SETSIZE;
#endif
}

/* ---------------- 下载事务表（断点续传流控） ---------------- */

/* 功能：按连接清理其下载发送记录 */
static void download_clear_fd(sock_t fd)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (g_downloads[i].used && g_downloads[i].fd == fd)
            g_downloads[i].used = 0;
}

/* 功能：按 file_id 清理下载发送记录 */
static void download_clear_fid(conn_t *c, uint64_t fid)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (g_downloads[i].used && g_downloads[i].fd == c->fd &&
            g_downloads[i].file_id == fid)
            g_downloads[i].used = 0;
}

/* 功能：查找某 file_id 的下载发送记录 */
static download_tx_t *download_find(conn_t *c, uint64_t fid)
{
    for (int i = 0; i < MAX_CONN; i++) {
        if (g_downloads[i].used && g_downloads[i].fd == c->fd &&
            g_downloads[i].user_id == c->user_id &&
            g_downloads[i].file_id == fid) return &g_downloads[i];
    }
    return NULL;
}

/* 功能：登记一帧已发待确认的下载分片 */
//每发出一帧文件数据，就把“哪个连接、哪个用户、哪个文件、对端已确认到哪里、我已发送到哪里”记到全局表 g_downloads 里，
// 供后续 ACK 推进、超时重传、断点续传 查询。
static void download_track(conn_t *c, uint64_t fid, uint64_t acked, uint64_t sent_end)
{
    download_tx_t *tx = download_find(c, fid);
    if (!tx) {
        for (int i = 0; i < MAX_CONN; i++) {
            if (!g_downloads[i].used) { tx = &g_downloads[i]; break; }
        }
    }
    if (!tx) return;
    tx->used = 1;
    tx->fd = c->fd;
    tx->user_id = c->user_id;
    tx->file_id = fid;
    tx->acked = acked;
    tx->sent_end = sent_end;
}

/* ---------------- 连接查找与消息发送 ---------------- */

/* 功能：按用户 uid 查找在线连接 */
static conn_t *conn_by_user(uint64_t uid)
{
    if (!uid) return NULL;
    for (int i = 0; i < g_nconn; i++) {
        if (g_conns[i].state == CS_AUTHED && !g_conns[i].closed &&
            g_conns[i].user_id == uid) return &g_conns[i];
    }
    return NULL;
}

/* 在线返回该用户登录时选择的状态，离线返回 ST_OFFLINE。 */
static uint8_t conn_status(uint64_t uid)
{
    conn_t *c = conn_by_user(uid);
    return c ? c->status : ST_OFFLINE;
}

/* 功能：向连接发送一个 TLV 帧 */
static int send_buf(conn_t *c, uint16_t cmd, uint32_t seq, const buf_t *b)
{
    if (!c || c->closed) return -1;
    int r = conn_send_buf(c, cmd, seq, 0, b);
    conn_flush(c);
    return r;
}

/* 功能：发送错误应答 */
static void send_error(conn_t *c, uint32_t seq, uint16_t rc, uint16_t cmd)
{
    proto_send_error(c, seq, rc, cmd, ccp_rc_name(rc));
    conn_flush(c);
}

/* 功能：发送 rc 结果帧 */
static void send_result(conn_t *c, uint16_t cmd, uint32_t seq, uint16_t rc)
{
    proto_send_result(c, cmd, seq, rc);
    conn_flush(c);
}

/* 功能：向指定用户的在线连接发帧 */
static int send_to_user(uint64_t uid, uint16_t cmd, uint32_t seq, const buf_t *b)
{
    conn_t *c = conn_by_user(uid);
    if (!c) return 0;
    return send_buf(c, cmd, seq, b) == 0 ? 1 : 0;
}

/* 功能：常量时间比较两个摘要 */
static int digest_equal(const uint8_t a[32], const uint8_t b[32])
{
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

/* 功能：向好友广播在线状态变化 */
static void broadcast_status(uint64_t uid, uint8_t status)
{
    uint64_t peers[FRIEND_CAP];
    int n = store_friend_peers(uid, peers, FRIEND_CAP);
    if (n < 0) return;
    buf_t b;
    buf_init(&b);
    if (tlv_put_u64(&b, 0x01, uid) != 0 ||
        tlv_put_u8(&b, 0x02, status) != 0 ||
        tlv_put_u64(&b, 0x03, now_ms()) != 0) {
        buf_free(&b);
        return;
    }
    for (int i = 0; i < n; i++)
        send_to_user(peers[i], CMD_FRIEND_STATUS_NOTIFY, next_seq(), &b);
    buf_free(&b);
}

/* ---------------- 连接关闭与顶号 ---------------- */

/* 功能：清理连接关联的会话状态 */
static void drop_conn_state(conn_t *c, const char *why, int notify)
{
    if (c->closing || c->state == CS_CLOSED) return;
    LOGI("断开 fd=%d user=%llu (%s)", (int)c->fd,
         (unsigned long long)c->user_id, why ? why : "");
    if (c->state == CS_AUTHED && c->user_id) {
        uint64_t uid = c->user_id;
        uint8_t session[32];
        memcpy(session, c->skey, sizeof(session));
        //内存那份是“活连接的操作句柄”，MySQL 那份是“登录会话的持久记录”；
        // 一个负责现在怎么收发数据，一个负责以后还能查到这次登录。 
        store_session_delete(session);//删除 v2_session 中这一行：会话作废
        store_user_set_status(uid, ST_OFFLINE);//把 v2_user 中该用户状态改成“离线”
        c->state = CS_CLOSED;
        if (notify) broadcast_status(uid, ST_OFFLINE);
    }
    c->state = CS_CLOSED;
}

/* 功能：关闭并回收一个连接槽 */
static void drop_conn(conn_t *c, const char *why, int notify)
{
    drop_conn_state(c, why, notify);
    c->closed = 1;
    c->state = CS_CLOSED;
}

/* 功能：排空发送缓冲后再关闭连接 */
static void drop_conn_after_flush(conn_t *c, const char *why, int notify)
{
    drop_conn_state(c, why, notify);
    c->closing = 1;
    if (c->txlen == 0) c->closed = 1;
}

/* 顶号：旧连接的会话行已被新登录覆盖、在线状态属于新登录，
 * 所以这里只断开旧连接，不能再回写会话表和用户状态。 */
static void kick_conn(conn_t *c)
{
    /* 首次登录没有旧连接，conn_by_user 合法地返回 NULL。 */
    if (!c || c->closing || c->state == CS_CLOSED) return;

    LOGI("顶号断开 fd=%d user=%llu", (int)c->fd, (unsigned long long)c->user_id);
    buf_t kb;
    buf_init(&kb);
    if (tlv_put_u16(&kb, 0x01, RC_KICKED) == 0)
        send_buf(c, CMD_KICK_NOTIFY, next_seq(), &kb);//让旧客户端明确知道自己是被“顶号”踢下线的
    buf_free(&kb);
    c->state = CS_CLOSED;
    c->closing = 1;
    if (c->txlen == 0) c->closed = 1;
}

/* ---------------- 分页与 TLV 列表解析 ---------------- */

/* 在 [offset, total) 中还能继续编码时返回 1。list_pos 指向列表的 count 字段。 */
//好友列表、群列表、离线消息一次全塞进去，很容易超过 65535 字节
//所以用 page_room() 控制：每页列表 value 到 53KB 左右就截断，
// 剩下的通过 has_more/next_offset 让客户端分页续拉。
static int page_room(const buf_t *b, size_t list_pos, uint32_t offset, int total)
{
    return (int)offset < total && b->len - (list_pos + 2) < LIST_PAGE_BUDGET;
}

/* 功能：写入分页尾部标记 */
static int put_page_tail(buf_t *b, size_t list_pos, int encoded, uint32_t offset,
                         int total, uint8_t more_tag, uint8_t next_tag)
{
    return tlv_list_set_count(b, list_pos, (uint16_t)encoded) == 0 &&
           tlv_put_u8(b, more_tag, offset + (uint32_t)encoded < (uint32_t)total) == 0 &&
           tlv_put_u32(b, next_tag, offset + (uint32_t)encoded) == 0 ? 0 : -1;
}

/* 功能：取分页的 offset 参数 */
static uint32_t page_offset(const uint8_t *body, uint32_t blen, uint8_t tag)
{
    uint32_t offset = 0;
    return tlv_get_u32(body, blen, tag, &offset) == 1 ? offset : 0;//从请求 body 中取出这个 offset
}

/*
handle_frame() 的 switch
├── on_friend_list / on_group_list / on_group_info
│     page_offset() → 取 offset → clamp → page_room() 编码 → put_page_tail() → send_buf()
└── on_group_create / on_group_invite / on_group_kick
      tlv_get_list(0x02/0x03) → parse_u64_list() / parse_account_list()
      → 错误码分流 → store_group_*()
*/

//uid 入口属于“已实现但客户端未使用”的预留路径。
/* 功能：解析 u64 列表 TLV *///群成员（uid 方式）
static int parse_u64_list(const uint8_t *list, uint16_t len, uint64_t *out, int cap)
{
    if (!list && len) return -1;                                  // ① 有长度却没有数据指针：非法
    int count = list ? tlv_list_count(list, len) : 0;             // ② 取列表头里的元素个数
    if (count < 0 || count > cap) return -1;                      // ③ 条数超出输出数组容量：拒绝，防越界
    if (list && len != 2u + (size_t)count * 8u) return -1;        // ④ 长度必须严格等于 2 + count*8
    for (int i = 0; i < count; i++) {
        if (!tlv_list_u64(list, len, i, &out[i])) return -1;      // ⑤ 逐项读出 u64；任何一项失败即整体失败
    }
    return count;                                                 // ⑥ 返回成功解析的条数
}

/* 功能：解析账号列表 TLV *///群成员（账号方式）
static int parse_account_list(const uint8_t *list, uint16_t len, uint64_t *out,
                              int cap, int *missing)
{
    int count;
    if (missing) *missing = 0;                                    // ① 先清零“有账号不存在”的标志
    if (!list && len) return -1;                                  // ② 有长度却无数据：非法
    if (list && len < 2) return -1;                               // ③ 列表至少要有 2 字节 count
    count = list ? tlv_str_list_count(list, len) : 0;             // ④ 取字符串列表元素个数
    if (count < 0 || count > cap) return -1;                      // ⑤ 条数不能超过输出容量

    for (int i = 0; i < count; i++) {                             // ⑥ 逐项解析账号
        char raw[33], account[33];
        user_rec_t u;
        if (!tlv_str_list_get(list, len, i, raw, sizeof(raw)) ||  // ⑦ 取出第 i 个字符串到 raw
            account_normalize(raw, account) != 0) return -1;      // ⑧ 规范化/校验账号格式
        int found = store_user_by_account(account, &u);           // ⑨ 按账号查用户
        if (found < 0) return -2;                                 // ⑩ 数据库错误：单独返回 -2
        if (found == 0) {                                         // ⑪ 账号不存在
            out[i] = 0;
            if (missing) *missing = 1;                            //     置 missing 标志，但不中断
        } else {
            out[i] = u.user_id;                                   // ⑫ 找到：写入 user_id
        }
    }
    return count;                                                 // ⑬ 返回成功处理的条数
}

/* ---------------- 群错误码映射与群事件通知 ---------------- */

/* 功能：群存储错误码映射为 RC */
static uint16_t group_store_rc(int r)
{
    if (r == STORE_NOT_FOUND) return RC_NO_GROUP;
    if (r == STORE_NO_PERMISSION) return RC_NO_PERMISSION;
    if (r == STORE_INVALID_MEMBER) return RC_GROUP_MEMBER_INVALID;
    if (r == STORE_NOT_FRIEND) return RC_NOT_FRIEND;
    return RC_BUSY;
}

/* 功能：判断 u64 数组中是否含某值 */
static int contains_u64(const uint64_t *arr, int n, uint64_t value)
{
    for (int i = 0; i < n; i++) if (arr[i] == value) return 1;
    return 0;
}

/* 功能：向群成员推送群事件（加入、退出、被踢、改名、解散）通知 */
static void group_event_notify(uint64_t gid, uint8_t event, uint64_t op,
                               const uint64_t *targets, int ntargets,
                               const char *new_name,
                               const uint64_t *notify, int nnotify)
{
    buf_t b;
    buf_init(&b);
    size_t pos;
    if (tlv_put_u64(&b, 0x01, gid) != 0 ||
        tlv_put_u8(&b, 0x02, event) != 0 ||
        tlv_put_u64(&b, 0x03, op) != 0 ||
        tlv_put_list_hdr(&b, 0x04, &pos) != 0) {
        buf_free(&b);
        return;
    }
    for (int i = 0; i < ntargets; i++)
        if (buf_put_u64_raw(&b, targets[i]) != 0) { buf_free(&b); return; }
    if (tlv_list_set_count(&b, pos, (uint16_t)ntargets) != 0 ||
        tlv_put_str(&b, 0x05, new_name ? new_name : "") != 0 ||
        tlv_put_u64(&b, 0x06, now_ms()) != 0) {
        buf_free(&b);
        return;
    }
    for (int i = 0; i < nnotify; i++)
        send_to_user(notify[i], CMD_GROUP_EVENT_NOTIFY, next_seq(), &b);
    for (int i = 0; i < ntargets; i++)
        if (!contains_u64(notify, nnotify, targets[i]))
            send_to_user(targets[i], CMD_GROUP_EVENT_NOTIFY, next_seq(), &b);
    buf_free(&b);
}

/* ---------------- 认证：注册 / 取盐 ---------------- */

/* 功能：处理注册请求 */
static void on_register(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    char raw_account[33], account[33], nick[65] = {0}, device[64] = {0};
    const uint8_t *salt = NULL, *digest = NULL;
    uint16_t slen = 0, dlen = 0;
    uint16_t rc = RC_BAD_PARAM;
    uint64_t uid = 0;

    if (tlv_get_str(body, blen, 0x01, raw_account, sizeof(raw_account)) != 1 ||
        account_normalize(raw_account, account) != 0 ||
        tlv_get_bytes(body, blen, 0x03, &salt, &slen) != 1 || slen != 16 ||
        tlv_get_bytes(body, blen, 0x04, &digest, &dlen) != 1 || dlen != 32) {
        send_result(c, CMD_REGISTER_RESP, seq, RC_ACCOUNT_INVALID);
        return;
    }
    if (tlv_get_str(body, blen, 0x02, nick, sizeof(nick)) < 0 ||
        tlv_get_str(body, blen, 0x05, device, sizeof(device)) < 0) {
        send_result(c, CMD_REGISTER_RESP, seq, RC_BAD_PARAM);
        return;
    }
    int r = store_user_register(account, nick[0] ? nick : account,
                                salt, digest, &uid);
    if (r == 1) rc = RC_ACCOUNT_EXISTS;
    else if (r == 0) rc = RC_OK;
    else rc = RC_BUSY;

    buf_t b;
    buf_init(&b);
    if (tlv_put_u16(&b, 0x01, rc) != 0 ||
        (rc == RC_OK && tlv_put_u64(&b, 0x02, uid) != 0) ||
        tlv_put_u64(&b, 0x03, now_ms()) != 0 ||
        send_buf(c, CMD_REGISTER_RESP, seq, &b) != 0) {
        buf_free(&b);
        return;
    }
    buf_free(&b);
    LOGI("注册 account=%s uid=%llu rc=%s", account,
         (unsigned long long)uid, ccp_rc_name(rc));
}

/* 功能：处理取登录盐请求 */
static void on_salt(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    char raw[33], account[33];
    user_rec_t u;
    buf_t b;
    buf_init(&b);
    if (tlv_get_str(body, blen, 0x01, raw, sizeof(raw)) != 1 ||
        account_normalize(raw, account) != 0) {
        tlv_put_u16(&b, 0x01, RC_BAD_PARAM);
    } else {
        int found = store_user_by_account(account, &u);
        if (found < 0) tlv_put_u16(&b, 0x01, RC_BUSY);
        else if (found == 0) tlv_put_u16(&b, 0x01, RC_NO_USER);
        else {
            tlv_put_u16(&b, 0x01, RC_OK);
            tlv_put_bytes(&b, 0x02, u.salt, 16);
        }
    }
    send_buf(c, CMD_SALT_RESP, seq, &b);
    buf_free(&b);
}

/* ---------------- 好友申请与入群邀请通知推送 ---------------- */

/* 功能：推送好友申请通知 */
static void send_friend_add_notify(conn_t *target, const friend_req_t *req)
{
    user_rec_t from;
    buf_t b;
    if (!target || target->closed || store_user_by_id(req->from_uid, &from) != 1) return;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, req->from_uid);
    tlv_put_str(&b, 0x02, from.account);
    tlv_put_str(&b, 0x03, from.nickname);
    tlv_put_str(&b, 0x04, req->verify_msg);
    tlv_put_u64(&b, 0x05, req->request_id);
    tlv_put_u64(&b, 0x06, req->created_ms);
    send_buf(target, CMD_FRIEND_ADD_NOTIFY, next_seq(), &b);
    buf_free(&b);
}

/* 功能：推送入群邀请通知 */
static void send_group_invite_notify(conn_t *target, const group_invite_t *inv)
{
    buf_t b;
    if (!target || target->closed) return;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, inv->invite_id);
    tlv_put_u64(&b, 0x02, inv->group_id);
    tlv_put_str(&b, 0x03, inv->group_name);
    tlv_put_u64(&b, 0x04, inv->from_uid);
    tlv_put_str(&b, 0x05, inv->from_account);
    tlv_put_str(&b, 0x06, inv->from_nickname);
    tlv_put_str(&b, 0x07, inv->verify_msg);
    tlv_put_u64(&b, 0x08, inv->created_ms);
    send_buf(target, CMD_GROUP_INVITE_NOTIFY, next_seq(), &b);
    buf_free(&b);
}

/* ---------------- 登录与登出 ---------------- */

/* 功能：处理登录请求 */
static void on_login(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    //变量与入口
    char raw[33], account[33], device[64] = {0};
    const uint8_t *digest = NULL;
    uint16_t dlen = 0;
    uint64_t client_time = 0;
    uint8_t status = ST_ONLINE;
    int login_ok = 0;
    user_rec_t u;
    buf_t b;
    buf_init(&b);
    //禁止重复登录
    if (c->state == CS_AUTHED) {
        tlv_put_u16(&b, 0x01, RC_BUSY);
        goto out;
    }
    //参数解析与校验
    if (tlv_get_str(body, blen, 0x01, raw, sizeof(raw)) != 1 ||
        account_normalize(raw, account) != 0 ||
        tlv_get_bytes(body, blen, 0x02, &digest, &dlen) != 1 || dlen != 32 ||
        tlv_get_str(body, blen, 0x03, device, sizeof(device)) < 0 ||
        tlv_get_u8(body, blen, 0x05, &status) < 0) {
        tlv_put_u16(&b, 0x01, RC_BAD_PARAM);
        goto out;
    }
    if (tlv_get_u64(body, blen, 0x04, &client_time) == -1 ||
        status < ST_ONLINE || status > ST_HIDDEN) {
        tlv_put_u16(&b, 0x01, RC_BAD_PARAM);
        goto out;
    }
    //客户端时间只警告不拒绝
    if (client_time) {
        uint64_t now = now_ms();
        uint64_t delta = now > client_time ? now - client_time : client_time - now;
        if (delta > 300000ULL) LOGW("登录时间戳偏差 account=%s", account);
    }
    //查用户与验证密码摘要
    int found = store_user_by_account(account, &u);
    if (found < 0) {
        tlv_put_u16(&b, 0x01, RC_BUSY);
        goto out;
    }
    if (found == 0) {
        tlv_put_u16(&b, 0x01, RC_NO_USER);
        goto out;
    }
    if (!digest_equal(u.digest, digest)) {
        tlv_put_u16(&b, 0x01, RC_BAD_PASSWORD);
        goto out;
    }

    //先找旧连接、预读登录数据（还没写库）
    conn_t *old = conn_by_user(u.user_id);
    /* 先把登录要用的数据读出来，再写会话、再顶号：
     * 任何一步失败都直接回 RC_BUSY，旧连接和数据库保持原样。 */
    static friend_rec_t friends[FRIEND_CAP];
    uint64_t pending_count = 0;
    int nf = store_friend_list(u.user_id, friends, FRIEND_CAP);// ③ 预读好友列表
    if (nf < 0 || store_offline_count(u.user_id, &pending_count) != 0) {// ④ 预读离线消息数
        tlv_put_u16(&b, 0x01, RC_BUSY);
        goto out;
    }

    //写会话表
    uint8_t session[32];
    rand_bytes(session, sizeof(session));
    if (store_session_create(u.user_id, session, device,
                             now_ms() + 24ULL * 3600 * 1000) != 0) {
        tlv_put_u16(&b, 0x01, RC_BUSY);
        goto out;
    }
    //更新用户状态和最后登录时间
    if (store_user_set_status(u.user_id, status) != 0 ||
        store_user_touch_login(u.user_id, now_ms()) != 0) {
        store_session_delete(session);
        tlv_put_u16(&b, 0x01, RC_BUSY);
        goto out;
    }

    //组装登录应答
    size_t pos;
    uint16_t online_count = 0;
    int ok = tlv_put_u16(&b, 0x01, RC_OK) == 0 &&
             tlv_put_bytes(&b, 0x02, session, sizeof(session)) == 0 &&
             tlv_put_u64(&b, 0x03, u.user_id) == 0 &&
             tlv_put_str(&b, 0x04, account) == 0 &&
             tlv_put_str(&b, 0x05, u.nickname) == 0 &&
             tlv_put_u64(&b, 0x06, now_ms()) == 0 &&
             tlv_put_list_hdr(&b, 0x07, &pos) == 0;
    for (int i = 0; ok && i < nf; i++) {
        if (conn_by_user(friends[i].user_id)) {
            ok = buf_put_u64_raw(&b, friends[i].user_id) == 0;
            online_count++;
        }
    }
    if (ok) {
        ok = tlv_list_set_count(&b, pos, online_count) == 0 &&
             tlv_put_u32(&b, 0x08, pending_count > 0xFFFFFFFFu
                                      ? 0xFFFFFFFFu : (uint32_t)pending_count) == 0 &&
             tlv_put_u8(&b, 0x09, pending_count > 0) == 0;
    }
    if (!ok) {
        store_session_delete(session);
        tlv_put_u16(&b, 0x01, RC_BUSY);
        goto out;
    }

    //提交内存状态并顶号
    c->state = CS_AUTHED;
    c->user_id = u.user_id;
    c->status = status;
    memcpy(c->skey, session, sizeof(session));
    str_copy(c->device, sizeof(c->device), device);
    login_ok = 1;
    kick_conn(old);
    LOGI("登录成功 account=%s uid=%llu device=%s", account,
         (unsigned long long)u.user_id, device);

    //统一出口 out:
out:
    send_buf(c, CMD_LOGIN_RESP, seq, &b);
    buf_free(&b);
    if (login_ok) {//只有登录成功才做后续补推
        friend_req_t pending[FRIEND_REQ_CAP];
        int count = store_req_pending(c->user_id, pending, FRIEND_REQ_CAP);//待处理好友申请
        if (count < 0) LOGE("登录后读取待处理好友申请失败 uid=%llu",
                            (unsigned long long)c->user_id);
        else {
            for (int i = 0; i < count; i++) send_friend_add_notify(c, &pending[i]);//待处理入群邀请
        }
        static group_invite_t invites[GROUP_INVITE_CAP];
        int ninv = store_group_invite_pending(c->user_id, invites, GROUP_INVITE_CAP);//待处理入群邀请
        if (ninv < 0) LOGE("登录后读取待处理入群邀请失败 uid=%llu",
                           (unsigned long long)c->user_id);
        else {
            for (int i = 0; i < ninv; i++) send_group_invite_notify(c, &invites[i]);
        }
        broadcast_status(c->user_id, status);//向好友广播“我上线了”
    }
}

/* 功能：处理登出请求 */
static void on_logout(conn_t *c, uint32_t seq)
{
    send_result(c, CMD_LOGOUT_RESP, seq, RC_OK);
    /* 应答还在发送缓冲里时不能直接置 closed，否则应答会被丢掉。 */
    drop_conn_after_flush(c, "主动登出", 1);
}

/* ---------------- 离线消息同步与确认 ---------------- */

/* 功能：处理离线消息同步请求 */
static void on_offline_sync(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    //请求参数与校验
    uint64_t cursor = 0;
    uint16_t limit = MAX_BATCH;
    if (tlv_get_u64(body, blen, 0x01, &cursor) == -1 ||
        tlv_get_u16(body, blen, 0x02, &limit) == -1 ||
        limit == 0 || limit > MAX_BATCH) {
        send_error(c, seq, RC_BAD_PARAM, CMD_OFFLINE_SYNC_REQ);
        return;
    }
    //存储层分页查询
    static chat_msg_t batch[MAX_BATCH];
    int has_more = 0;
    int n = store_offline_fetch(c->user_id, cursor, limit, batch, limit, &has_more);
    if (n < 0) {
        send_error(c, seq, RC_BUSY, CMD_OFFLINE_SYNC_REQ);
        return;
    }
    //组应答：消息列表
    buf_t b;
    buf_init(&b);
    size_t pos;
    int ok = tlv_put_u16(&b, 0x01, RC_OK) == 0 &&
             tlv_put_list_hdr(&b, 0x02, &pos) == 0;
    int sent = 0;
    while (ok && sent < n && page_room(&b, pos, (uint32_t)sent, n)) {
        msg_item_t mi;
        mi.msg_id = batch[sent].msg_id;
        mi.conv_type = batch[sent].conv_type;
        mi.conv_id = batch[sent].conv_id;
        mi.from_uid = batch[sent].from_uid;
        mi.msg_type = batch[sent].msg_type;
        mi.content = batch[sent].content;
        mi.content_len = batch[sent].content_len;
        mi.send_time = batch[sent].send_ms;
        ok = proto_put_msg_item(&b, &mi) == 0;
        if (ok) sent++;
    }
    //收尾：has_more 与 next_cursor
    if (ok) ok = tlv_list_set_count(&b, pos, (uint16_t)sent) == 0 &&
                 tlv_put_u8(&b, 0x03, sent < n || has_more) == 0 &&
                 tlv_put_u64(&b, 0x04, sent ? batch[sent - 1].msg_id : cursor) == 0 &&
                 tlv_put_u64(&b, 0x05, now_ms()) == 0;
    if (!ok) send_error(c, seq, RC_BUSY, CMD_OFFLINE_SYNC_REQ);
    else send_buf(c, CMD_OFFLINE_SYNC_RESP, seq, &b);
    buf_free(&b);
}

/* 功能：处理离线消息确认 */
static void on_offline_ack(conn_t *c, const uint8_t *body, uint32_t blen)
{
    uint64_t msg_id = 0;
    if (tlv_get_u64(body, blen, 0x01, &msg_id) != 1 || !msg_id) return;
    int r = store_offline_ack(c->user_id, msg_id);
    if (r < 0)
        LOGW("离线 ACK 失败 uid=%llu msg_id=%llu",
             (unsigned long long)c->user_id, (unsigned long long)msg_id);
    else if (r == STORE_NOT_FOUND)
        LOGW("离线 ACK 重复或消息不存在 uid=%llu msg_id=%llu",
             (unsigned long long)c->user_id, (unsigned long long)msg_id);
}

/* ---------------- 好友管理 ---------------- */

/* 功能：处理好友列表请求 */
static void on_friend_list(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    static friend_rec_t friends[FRIEND_CAP];
    uint32_t offset = page_offset(body, blen, 0x01);
    int n = store_friend_list(c->user_id, friends, FRIEND_CAP);//先取全量好友
    if (n < 0) {
        send_error(c, seq, RC_BUSY, CMD_FRIEND_LIST_REQ);
        return;
    }
    if ((uint32_t)n < offset) offset = (uint32_t)n;
    buf_t b;
    buf_init(&b);
    size_t list_pos, elem_pos;
    int ok = tlv_put_u16(&b, 0x01, RC_OK) == 0 &&
             tlv_put_list_hdr(&b, 0x02, &list_pos) == 0;
    //好友列表分页
    uint32_t i = offset;
    while (ok && page_room(&b, list_pos, i, n)) {
        friend_item_t fi;
        fi.user_id = friends[i].user_id;
        fi.account = friends[i].account;
        fi.nickname = friends[i].nickname;
        fi.alias = friends[i].alias;
        fi.status = conn_status(fi.user_id);//实时在线状态，不是数据库里的旧 status
        fi.last_online = friends[i].last_online;
        ok = tlv_elem_begin(&b, &elem_pos) == 0;//好友条目是变长嵌套 TLV，先占元素长度
        if (ok) ok = proto_put_friend_item(&b, &fi) == 0 &&
                     tlv_elem_end(&b, elem_pos) == 0;
        if (ok) i++;
    }
    if (ok) ok = put_page_tail(&b, list_pos, (int)(i - offset), offset, n, 0x03, 0x04) == 0;
    if (!ok) send_error(c, seq, RC_BUSY, CMD_FRIEND_LIST_REQ);
    else send_buf(c, CMD_FRIEND_LIST_RESP, seq, &b);
    buf_free(&b);
}

/* 功能：处理加好友请求 */
static void on_friend_add(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t target = 0;
    char verify[129] = {0}, raw_account[33] = {0}, account[33] = {0};
    //支持 uid 或账号两种目标
    int has_target = tlv_get_u64(body, blen, 0x01, &target);
    int has_account = tlv_get_str(body, blen, 0x03, raw_account, sizeof(raw_account));
    if (has_target < 0 || has_account < 0 ||
        tlv_get_str(body, blen, 0x02, verify, sizeof(verify)) < 0 ||
        (!has_target && !has_account) || (has_target && target && has_account)) {
        send_result(c, CMD_FRIEND_ADD_RESP, seq, RC_BAD_PARAM);
        return;
    }
    user_rec_t tu;
    int found;
    //查目标用户
    if (has_target && target) {
        found = store_user_by_id(target, &tu);
    } else {
        if (account_normalize(raw_account, account) != 0) {
            send_result(c, CMD_FRIEND_ADD_RESP, seq, RC_ACCOUNT_INVALID);
            return;
        }
        found = store_user_by_account(account, &tu);
        if (found == 1) target = tu.user_id;
    }
    if (found < 0) {
        send_result(c, CMD_FRIEND_ADD_RESP, seq, RC_BUSY);
        return;
    }
    if (found == 0) {
        send_result(c, CMD_FRIEND_ADD_RESP, seq, RC_NO_USER);
        return;
    }
    // 业务前置校验
    if (target == c->user_id) {
        send_result(c, CMD_FRIEND_ADD_RESP, seq, RC_BAD_PARAM);
        return;
    }
    int is_friend = store_friend_exists(c->user_id, target);
    if (is_friend != 0) {
        send_result(c, CMD_FRIEND_ADD_RESP, seq,
                    is_friend == 1 ? RC_ALREADY_FRIEND : RC_BUSY);
        return;
    }
    uint64_t rid = 0;
    friend_req_t req;
    //创建申请单
    int created = store_req_create(c->user_id, target, verify, &rid);
    if (created < 0) {
        send_result(c, CMD_FRIEND_ADD_RESP, seq, RC_BUSY);
        return;
    }
    send_result(c, CMD_FRIEND_ADD_RESP, seq, RC_OK);

    /* 通知内容以库里的申请单为准：同一对用户的重复申请会复用旧单号，旧附言不会被覆盖，
     * 所以不能把本次请求里的附言发给对方，否则与对方重新登录后看到的待处理申请不一致。 */
    if (store_req_get(rid, &req) != 1) return;
    send_friend_add_notify(conn_by_user(target), &req);
}

/* 功能：处理加好友处理结果 */
static void on_friend_add_result(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t rid = 0;
    uint8_t accept = 0;
    friend_req_t req;
    if (tlv_get_u64(body, blen, 0x01, &rid) != 1 ||
        tlv_get_u8(body, blen, 0x02, &accept) != 1 || accept > 1) {
        send_result(c, CMD_FRIEND_ADD_RESULT_RESP, seq, RC_BAD_PARAM);
        return;
    }
    int found = store_req_get(rid, &req);
    if (found < 0) {//数据库错
        send_result(c, CMD_FRIEND_ADD_RESULT_RESP, seq, RC_BUSY);
        return;
    }
    if (found == 0 || req.to_uid != c->user_id || req.state != 0) {//不存在 / 不是收件人 / 已处理
        send_result(c, CMD_FRIEND_ADD_RESULT_RESP, seq, RC_BAD_PARAM);
        return;
    }
    int r = accept ? store_friend_accept(rid, c->user_id)
                   : store_friend_reject(rid, c->user_id);
    if (r != 0) {//0 表示成功；非 0 全部按失败处理
        uint16_t rc = RC_BUSY;
        if (r == 1 || r == STORE_NOT_FOUND) rc = RC_BAD_PARAM;//申请已处理 / 不存在 → 请求状态不对
        else if (r == STORE_NO_PERMISSION) rc = RC_NO_PERMISSION;//操作者不是处理人 → 无权限
        else if (r == STORE_INVALID_MEMBER) rc = RC_NO_USER;//涉及的用户不存在 → 用户无效
        send_result(c, CMD_FRIEND_ADD_RESULT_RESP, seq, rc);
        return;
    }
    //同意成功后的通知
    send_result(c, CMD_FRIEND_ADD_RESULT_RESP, seq, RC_OK);
    if (accept) {
        proto_send_notice(c, next_seq(), 0x01, "已添加好友");
        conn_flush(c);
        conn_t *peer = conn_by_user(req.from_uid);
        if (peer) {
            proto_send_notice(peer, next_seq(), 0x01, "对方已同意好友申请");
            conn_flush(peer);
        }
        broadcast_status(req.from_uid, conn_status(req.from_uid));//广播申请人的实时状态
        broadcast_status(req.to_uid, c->status);//广播同意人的实时状态
    } else {
        conn_t *peer = conn_by_user(req.from_uid);
        if (peer) {
            proto_send_notice(peer, next_seq(), 0x02, "对方已拒绝好友申请");
            conn_flush(peer);
        }
    }
}

/* 功能：处理删好友请求 */
static void on_friend_del(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t target = 0;
    if (tlv_get_u64(body, blen, 0x01, &target) != 1 || !target) {//目标 uid 必须存在且非 0
        send_result(c, CMD_FRIEND_DEL_RESP, seq, RC_BAD_PARAM);
        return;
    }
    int is_friend = store_friend_exists(c->user_id, target);
    if (is_friend <= 0) {
        send_result(c, CMD_FRIEND_DEL_RESP, seq, is_friend == 0 ? RC_NOT_FRIEND : RC_BUSY);
        return;//不是好友 / 查询失败
    }
    int r = store_friend_del(c->user_id, target);
    send_result(c, CMD_FRIEND_DEL_RESP, seq, r == 0 ? RC_OK : RC_BUSY);
    if (r != 0) return;//先回请求方
    /* 被删的一方必须收到通知：否则他的好友列表里还留着人，消息"发得出去"却永远没人收。 */
    conn_t *peer = conn_by_user(target);
    if (peer) {
        buf_t b;
        buf_init(&b);
        if (tlv_put_u8(&b, 0x01, 0x05) == 0 &&
            tlv_put_str(&b, 0x02, "对方已把你从好友列表中删除") == 0 &&
            tlv_put_u64(&b, 0x03, c->user_id) == 0)
            send_buf(peer, CMD_NOTICE, next_seq(), &b);
        buf_free(&b);
    }
}

/* 功能：处理设置好友备注请求 */
static void on_friend_alias(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t target = 0;
    char alias[65] = {0};
    if (tlv_get_u64(body, blen, 0x01, &target) != 1 ||
        tlv_get_str(body, blen, 0x02, alias, sizeof(alias)) != 1) {
        send_result(c, CMD_FRIEND_ALIAS_SET_RESP, seq, RC_BAD_PARAM);//target 和 alias 都必须提供
        return;
    }
    int is_friend = store_friend_exists(c->user_id, target);
    if (is_friend != 1) {
        send_result(c, CMD_FRIEND_ALIAS_SET_RESP, seq,
                    is_friend == 0 ? RC_NOT_FRIEND : RC_BUSY);//必须是好友
        return;
    }
    send_result(c, CMD_FRIEND_ALIAS_SET_RESP, seq,
                store_friend_set_alias(c->user_id, target, alias) == 0 ? RC_OK : RC_BUSY);
}

/* 功能：处理好友状态查询请求 */
static void on_friend_status(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t target = 0;
    if (tlv_get_u64(body, blen, 0x01, &target) != 1) {
        send_result(c, CMD_FRIEND_STATUS_RESP, seq, RC_BAD_PARAM);
        return;
    }
    int is_friend = store_friend_exists(c->user_id, target);
    if (is_friend != 1) {
        send_result(c, CMD_FRIEND_STATUS_RESP, seq,
                    is_friend == 0 ? RC_NOT_FRIEND : RC_BUSY);
        return;
    }
    user_rec_t u;
    uint64_t last_login = 0;
    if (store_user_by_id(target, &u) == 1) last_login = u.last_login_ms;
    buf_t b;
    buf_init(&b);
    tlv_put_u16(&b, 0x01, RC_OK);
    tlv_put_u64(&b, 0x02, target);
    tlv_put_u8(&b, 0x03, conn_status(target));
    tlv_put_u64(&b, 0x04, last_login);
    send_buf(c, CMD_FRIEND_STATUS_RESP, seq, &b);
    buf_free(&b);
}

/* ---------------- 群组管理 ---------------- */

/* 功能：处理建群请求 */
static void on_group_create(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    char name[65] = {0};
    const uint8_t *list = NULL, *accounts = NULL;
    uint16_t llen = 0, alen = 0;
    uint64_t members[CCP_MAX_GROUP_SIZE];
    int has_ids = tlv_get_list(body, blen, 0x02, &list, &llen);
    int has_accounts = tlv_get_list(body, blen, 0x03, &accounts, &alen);
    if (tlv_get_str(body, blen, 0x01, name, sizeof(name)) != 1 || !name[0] ||
        has_ids < 0 || has_accounts < 0 || !has_ids == !has_accounts) {
        send_result(c, CMD_GROUP_CREATE_RESP, seq, RC_BAD_PARAM);
        return;
    }
    int missing = 0;
    int nm = has_accounts ? parse_account_list(accounts, alen, members,
                                               CCP_MAX_GROUP_SIZE - 1, &missing)
                          : parse_u64_list(list, llen, members, CCP_MAX_GROUP_SIZE - 1);//解析账号列表
    if (nm == -2 || missing) {
        send_result(c, CMD_GROUP_CREATE_RESP, seq,
                    nm == -2 ? RC_BUSY : RC_GROUP_MEMBER_INVALID);
        return;
    }
    if (nm < 0) {// 报文格式错
        send_result(c, CMD_GROUP_CREATE_RESP, seq, RC_BAD_PARAM);
        return;
    }
    uint64_t gid = 0, notify[CCP_MAX_GROUP_SIZE];
    int nnotify = 0;
    int r = store_group_create(name, c->user_id, members, nm, &gid,
                               notify, CCP_MAX_GROUP_SIZE, &nnotify);
    if (r != 0) {
        send_result(c, CMD_GROUP_CREATE_RESP, seq, group_store_rc(r));
        return;
    }
    buf_t b;
    buf_init(&b);
    tlv_put_u16(&b, 0x01, RC_OK);
    tlv_put_u64(&b, 0x02, gid);
    send_buf(c, CMD_GROUP_CREATE_RESP, seq, &b);
    buf_free(&b);
    group_event_notify(gid, GE_JOIN, c->user_id, members, nm, NULL,
                       notify, nnotify);//给成员推“加入群”事件
}

/* 功能：处理群改名请求 */
static void on_group_rename(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t gid = 0;
    char name[65] = {0};
    if (tlv_get_u64(body, blen, 0x01, &gid) != 1 ||
        tlv_get_str(body, blen, 0x02, name, sizeof(name)) != 1 || !name[0]) {
        send_result(c, CMD_GROUP_RENAME_RESP, seq, RC_BAD_PARAM);
        return;
    }
    uint64_t notify[CCP_MAX_GROUP_SIZE];
    int nnotify = 0;
    int r = store_group_rename(gid, c->user_id, name,
                               notify, CCP_MAX_GROUP_SIZE, &nnotify);
    send_result(c, CMD_GROUP_RENAME_RESP, seq, r == 0 ? RC_OK : group_store_rc(r));
    if (r == 0) group_event_notify(gid, GE_RENAME, c->user_id, NULL, 0, name,
                                   notify, nnotify);
}

/* 功能：处理解散群请求 */
static void on_group_disband(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t gid = 0;
    if (tlv_get_u64(body, blen, 0x01, &gid) != 1) {
        send_result(c, CMD_GROUP_DISBAND_RESP, seq, RC_BAD_PARAM);
        return;
    }
    uint64_t notify[CCP_MAX_GROUP_SIZE];
    int nnotify = 0;
    int r = store_group_disband(gid, c->user_id,
                                notify, CCP_MAX_GROUP_SIZE, &nnotify);
    send_result(c, CMD_GROUP_DISBAND_RESP, seq, r == 0 ? RC_OK : group_store_rc(r));
    if (r == 0) group_event_notify(gid, GE_DISBAND, c->user_id, NULL, 0, NULL,
                                   notify, nnotify);
}

/* 功能：处理邀请入群请求 */
static void on_group_invite(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    static group_invite_t invites[GROUP_INVITE_CAP];
    uint64_t gid = 0;
    char verify[129] = {0};
    const uint8_t *list = NULL, *accounts = NULL;
    uint16_t llen = 0, alen = 0;
    uint64_t members[CCP_MAX_GROUP_SIZE];
    int has_ids = tlv_get_list(body, blen, 0x02, &list, &llen);
    int has_accounts = tlv_get_list(body, blen, 0x03, &accounts, &alen);
    if (tlv_get_u64(body, blen, 0x01, &gid) != 1 ||
        has_ids < 0 || has_accounts < 0 || !has_ids == !has_accounts ||
        tlv_get_str(body, blen, 0x04, verify, sizeof(verify)) < 0) {
        send_result(c, CMD_GROUP_INVITE_RESP, seq, RC_BAD_PARAM);//成员列表二选一；附言可选
        return;
    }
    int missing = 0;
    int nm = has_accounts ? parse_account_list(accounts, alen, members,
                                               CCP_MAX_GROUP_SIZE, &missing)
                          : parse_u64_list(list, llen, members, CCP_MAX_GROUP_SIZE);
    if (nm == -2 || missing) {
        send_result(c, CMD_GROUP_INVITE_RESP, seq,
                    nm == -2 ? RC_BUSY : RC_GROUP_MEMBER_INVALID);
        return;
    }
    if (nm <= 0) {
        send_result(c, CMD_GROUP_INVITE_RESP, seq, RC_BAD_PARAM);//邀请至少要有 1 个目标
        return;
    }
    /* 邀请只落 v2_group_invite，被邀请人本人同意后才写入成员表 */
    int ninv = 0;
    int r = store_group_invite_create(gid, c->user_id, members, nm, verify,
                                      invites, GROUP_INVITE_CAP, &ninv);
    if (r != 0 && r != 1) {
        send_result(c, CMD_GROUP_INVITE_RESP, seq, group_store_rc(r));
        return;
    }
    buf_t b;
    buf_init(&b);
    tlv_put_u16(&b, 0x01, RC_OK);
    tlv_put_u64(&b, 0x02, gid);
    tlv_put_u16(&b, 0x03, (uint16_t)ninv);
    tlv_put_u8(&b, 0x04, r == 1 ? 1 : 0);
    send_buf(c, CMD_GROUP_INVITE_RESP, seq, &b);
    buf_free(&b);
    for (int i = 0; i < ninv; i++)
        send_group_invite_notify(conn_by_user(invites[i].to_uid), &invites[i]);// 在线才推
}

/* 功能：处理入群邀请处理结果 */
static void on_group_invite_result(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    static group_invite_t inv;
    uint64_t invite_id = 0;
    uint8_t accept = 0;
    if (tlv_get_u64(body, blen, 0x01, &invite_id) != 1 ||
        tlv_get_u8(body, blen, 0x02, &accept) != 1 || accept > 1) {//解析是否同意
        send_result(c, CMD_GROUP_INVITE_RESULT_RESP, seq, RC_BAD_PARAM);
        return;
    }
    uint64_t notify[CCP_MAX_GROUP_SIZE];
    int nnotify = 0;
    memset(&inv, 0, sizeof(inv));
    int r = accept ? store_group_invite_accept(invite_id, c->user_id, &inv,
                                               notify, CCP_MAX_GROUP_SIZE, &nnotify)
                   : store_group_invite_reject(invite_id, c->user_id, &inv);
    if (r != 0) {
        /* 1=该邀请此前已被处理过，属于幂等冲突而不是存储故障 */
        if (r == 1) send_result(c, CMD_GROUP_INVITE_RESULT_RESP, seq, RC_BAD_PARAM);//邀请已被处理/人已在群：幂等冲突
        else send_result(c, CMD_GROUP_INVITE_RESULT_RESP, seq, group_store_rc(r));
        return;
    }
    buf_t b;
    buf_init(&b);
    tlv_put_u16(&b, 0x01, RC_OK);
    tlv_put_u64(&b, 0x02, inv.group_id);
    tlv_put_u64(&b, 0x03, inv.invite_id);
    tlv_put_u8(&b, 0x04, accept);
    send_buf(c, CMD_GROUP_INVITE_RESULT_RESP, seq, &b);
    buf_free(&b);
    if (accept) {//群消息/被邀请人消息
        group_event_notify(inv.group_id, GE_JOIN, inv.from_uid, &c->user_id, 1, NULL,
                           notify, nnotify);
        proto_send_notice(c, next_seq(), 0x01, "已加入群聊");
        conn_flush(c);
    }
    conn_t *peer = conn_by_user(inv.from_uid);//邀请人
    if (peer) {
        proto_send_notice(peer, next_seq(), accept ? 0x01 : 0x02,
                          accept ? "对方已同意入群邀请" : "对方已拒绝入群邀请");
        conn_flush(peer);
    }
}

/* 功能：处理踢出群成员请求 */
static void on_group_kick(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t gid = 0;
    const uint8_t *list = NULL, *accounts = NULL;
    uint16_t llen = 0, alen = 0;
    uint64_t targets[CCP_MAX_GROUP_SIZE];
    int has_ids = tlv_get_list(body, blen, 0x02, &list, &llen);//uid 列表
    int has_accounts = tlv_get_list(body, blen, 0x03, &accounts, &alen);//账号列表
    if (tlv_get_u64(body, blen, 0x01, &gid) != 1 ||
        has_ids < 0 || has_accounts < 0 || !has_ids == !has_accounts) {
        send_result(c, CMD_GROUP_KICK_RESP, seq, RC_BAD_PARAM);
        return;
    }
    int missing = 0;
    int nt = has_accounts ? parse_account_list(accounts, alen, targets,
                                               CCP_MAX_GROUP_SIZE, &missing)
                          : parse_u64_list(list, llen, targets, CCP_MAX_GROUP_SIZE);
    if (nt == -2 || missing) {
        send_result(c, CMD_GROUP_KICK_RESP, seq,
                    nt == -2 ? RC_BUSY : RC_GROUP_MEMBER_INVALID);
        return;
    }

    if (nt <= 0) {
        send_result(c, CMD_GROUP_KICK_RESP, seq, RC_BAD_PARAM);
        return;
    }
    uint64_t notify[CCP_MAX_GROUP_SIZE];
    int nnotify = 0;
    int r = store_group_kick(gid, c->user_id, targets, nt,
                             notify, CCP_MAX_GROUP_SIZE, &nnotify);
    send_result(c, CMD_GROUP_KICK_RESP, seq, r == 0 ? RC_OK : group_store_rc(r));
    if (r == 0) group_event_notify(gid, GE_KICK, c->user_id, targets, nt, NULL,
                                   notify, nnotify);
}

/* 功能：处理退群请求 */
static void on_group_leave(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t gid = 0;
    if (tlv_get_u64(body, blen, 0x01, &gid) != 1) {
        send_result(c, CMD_GROUP_LEAVE_RESP, seq, RC_BAD_PARAM);
        return;
    }
    uint64_t notify[CCP_MAX_GROUP_SIZE], target = c->user_id;
    int nnotify = 0;
    int r = store_group_leave(gid, c->user_id,
                              notify, CCP_MAX_GROUP_SIZE, &nnotify);
    send_result(c, CMD_GROUP_LEAVE_RESP, seq, r == 0 ? RC_OK : group_store_rc(r));
    if (r == 0) group_event_notify(gid, GE_LEAVE, c->user_id, &target, 1, NULL,
                                   notify, nnotify);
}

/* 功能：处理群列表请求 */
static void on_group_list(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    static group_rec_t groups[GROUP_LIST_CAP];
    uint32_t offset = page_offset(body, blen, 0x01);//分页偏移
    int n = store_group_list_of(c->user_id, groups, GROUP_LIST_CAP);
    if (n < 0) {
        send_error(c, seq, RC_BUSY, CMD_GROUP_LIST_REQ);
        return;
    }
    if ((uint32_t)n < offset) offset = (uint32_t)n;//越界保护
    buf_t b;
    buf_init(&b);
    size_t list_pos, elem_pos;
    int ok = tlv_put_u16(&b, 0x01, RC_OK) == 0 &&
             tlv_put_list_hdr(&b, 0x02, &list_pos) == 0;//群列表头，list_pos 记录长度字段位置
    uint32_t i = offset;//从 offset 这个群开始编码
    while (ok && page_room(&b, list_pos, i, n)) {
        int role = store_group_member_role(groups[i].group_id, c->user_id);//我在该群的角色
        group_item_t gi;
        gi.group_id = groups[i].group_id;
        gi.group_name = groups[i].name;
        gi.member_count = (uint16_t)groups[i].member_count;
        gi.my_role = (uint8_t)(role < 0 ? ROLE_MEMBER : role);//查不到角色时兜底为普通成员
        ok = tlv_elem_begin(&b, &elem_pos) == 0;//群条目是变长嵌套 TLV，先占元素长度
        if (ok) ok = proto_put_group_item(&b, &gi) == 0 &&
                     tlv_elem_end(&b, elem_pos) == 0;//写群字段并回填元素长度
        if (ok) i++;
    }
    if (ok) ok = put_page_tail(&b, list_pos, (int)(i - offset), offset, n, 0x03, 0x04) == 0;
    if (!ok) send_error(c, seq, RC_BUSY, CMD_GROUP_LIST_REQ);
    else send_buf(c, CMD_GROUP_LIST_RESP, seq, &b);
    buf_free(&b);
}

/* 功能：处理群资料请求 */
static void on_group_info(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t gid = 0;
    group_rec_t g;
    static uint64_t members[CCP_MAX_GROUP_SIZE];
    if (tlv_get_u64(body, blen, 0x01, &gid) != 1) {
        send_result(c, CMD_GROUP_INFO_RESP, seq, RC_BAD_PARAM);
        return;
    }
    int found = store_group_get(gid, &g);
    if (found != 1) {
        send_result(c, CMD_GROUP_INFO_RESP, seq, found == 0 ? RC_NO_GROUP : RC_BUSY);//群不存在 / 存储错误
        return;
    }
    if (store_group_member_role(gid, c->user_id) < 0) {
        send_result(c, CMD_GROUP_INFO_RESP, seq, RC_NO_PERMISSION);//不是群成员，不能看资料
        return;
    }
    int n = store_group_members(gid, members, CCP_MAX_GROUP_SIZE);
    if (n < 0) {
        send_result(c, CMD_GROUP_INFO_RESP, seq, RC_BUSY);//成员列表查询失败
        return;
    }
    uint32_t offset = page_offset(body, blen, 0x02);//分页偏移是 tag 0x02
    if ((uint32_t)n < offset) offset = (uint32_t)n;
    buf_t b;
    buf_init(&b);
    size_t list_pos, elem_pos;
    int ok = tlv_put_u16(&b, 0x01, RC_OK) == 0 &&
             tlv_put_str(&b, 0x02, g.name) == 0 &&
             tlv_put_u64(&b, 0x03, g.owner_uid) == 0 &&
             tlv_put_list_hdr(&b, 0x04, &list_pos) == 0;
    uint32_t i = offset;
    int count = 0;
    while (ok && page_room(&b, list_pos, i, n)) {
        user_rec_t u;
        int role = store_group_member_role(gid, members[i]);
        if (store_user_by_id(members[i], &u) != 1 || role < 0) { i++; continue; }//用户查不到/角色异常：跳过这个成员
        member_item_t mi;
        mi.user_id = members[i];
        mi.account = u.account;
        mi.nickname = u.nickname;
        mi.role = (uint8_t)role;
        mi.join_time = 0;//当前存储层没返回入群时间，先填 0
        ok = tlv_elem_begin(&b, &elem_pos) == 0;
        if (ok) ok = proto_put_member_item(&b, &mi) == 0 &&//把 mi 的成员字段逐个写成 TLV
                     tlv_elem_end(&b, elem_pos) == 0;// 回填这个元素的长度
        if (ok) { i++; count++; }
    }
    /* 跳过的成员不占页位置，next_offset 直接越过它们。 */
    if (ok) ok = tlv_list_set_count(&b, list_pos, (uint16_t)count) == 0 &&
                 tlv_put_u8(&b, 0x05, i < (uint32_t)n) == 0 &&
                 tlv_put_u32(&b, 0x06, i) == 0 &&
                 tlv_put_u32(&b, 0x07, (uint32_t)n) == 0;
    if (!ok) send_error(c, seq, RC_BUSY, CMD_GROUP_INFO_REQ);
    else send_buf(c, CMD_GROUP_INFO_RESP, seq, &b);
    buf_free(&b);
}

/* ---------------- 聊天消息收发 ---------------- */

/* 功能：投递聊天消息给接收方 */
static void deliver_chat(uint64_t to, const chat_msg_t *m)
{
    buf_t b;
    buf_init(&b);
    size_t pos;
    msg_item_t mi;
    mi.msg_id = m->msg_id;
    mi.conv_type = m->conv_type;
    mi.conv_id = m->conv_id;
    mi.from_uid = m->from_uid;
    mi.msg_type = m->msg_type;
    mi.content = m->content;
    mi.content_len = m->content_len;
    mi.send_time = m->send_ms;
    int ok = tlv_put_list_hdr(&b, 0x01, &pos) == 0 &&
             proto_put_msg_item(&b, &mi) == 0 &&
             tlv_list_set_count(&b, pos, 1) == 0 &&
             tlv_put_u64(&b, 0x02, now_ms()) == 0;
    if (ok) send_to_user(to, m->conv_type == CT_GROUP ?
                         CMD_GROUP_CHAT_DELIVER : CMD_CHAT_DELIVER, next_seq(), &b);
    buf_free(&b);
}

/* 功能：回聊天发送 ACK */
static void chat_ack(conn_t *c, uint16_t cmd, uint32_t seq, uint16_t rc, uint64_t msg_id)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u16(&b, 0x01, rc);
    tlv_put_u64(&b, 0x02, msg_id);
    tlv_put_u64(&b, 0x03, now_ms());
    send_buf(c, cmd, seq, &b);
    buf_free(&b);
}

/* 功能：返回聊天投递结果 */
static uint16_t chat_deliver_rc(int r, uint16_t member_rc)
{
    if (r == STORE_IDEM_CONFLICT) return RC_BAD_PARAM;
    if (r == STORE_INVALID_MEMBER) return member_rc;
    return RC_BUSY;
}

/* 功能：处理私聊发送请求 */
static void on_p2p_send(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    //参数校验
    uint64_t to = 0, cmno = 0;
    uint8_t type = 0;
    const uint8_t *content = NULL;
    uint16_t clen = 0;
    if (tlv_get_u64(body, blen, 0x02, &to) != 1 || !to ||
        tlv_get_u8(body, blen, 0x03, &type) != 1 ||
        type < MT_TEXT || type > MT_IMAGE_REF ||
        tlv_get_bytes(body, blen, 0x04, &content, &clen) != 1 ||
        !clen || clen > MAX_CONTENT ||
        tlv_get_u64(body, blen, 0x06, &cmno) != 1 || !cmno) {
        chat_ack(c, CMD_P2P_CHAT_ACK, seq, RC_BAD_PARAM, 0);
        return;
    }
    //必须是好友
    int is_friend = store_friend_exists(c->user_id, to);
    if (is_friend != 1) {
        chat_ack(c, CMD_P2P_CHAT_ACK, seq,
                 is_friend == 0 ? RC_NOT_FRIEND : RC_BUSY, 0);//不是好友 / 查询失败
        return;
    }
    //对方离线只提示，不阻止发送
    if (!conn_by_user(to)) {
        proto_send_notice(c, next_seq(), 0x03, "对方当前离线，消息将在其登录后送达");
        conn_flush(c);
    }
    //填充 chat_msg_t
    chat_msg_t m;
    memset(&m, 0, sizeof(m));
    m.conv_type = CT_P2P;
    m.conv_id = to;
    m.from_uid = c->user_id;
    m.msg_type = type;
    m.content_len = clen;
    memcpy(m.content, content, clen);
    m.client_msg_no = cmno;
    m.send_ms = now_ms();
    //落库 + 投递
    uint64_t recipient = to;
    /*
    ① 往 v2_message 写消息本体
    ② 往 v2_offline 给每个收件人写一条“待投递记录”
    */
    int r = store_msg_deliver(&m, &recipient, 1);
    /* STORE_IDEM_CONFLICT 是正数，但同样代表“没有写入任何数据”，必须按失败应答；
     * 否则会回 RC_OK 且 msg_id=0，客户端既不显示也不恢复草稿，消息就这样丢了。 */
    if (r < 0 || r == STORE_IDEM_CONFLICT) {
        chat_ack(c, CMD_P2P_CHAT_ACK, seq, chat_deliver_rc(r, RC_NO_USER), 0);
        return;
    }
    chat_ack(c, CMD_P2P_CHAT_ACK, seq, RC_OK, m.msg_id);//发送方拿到正式 msg_id
    if (r == 0) deliver_chat(to, &m);//只有新消息才实时推给对方
}

/* 功能：处理群聊发送请求 */
static void on_group_send(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    //参数校验
    uint64_t gid = 0, cmno = 0;
    uint8_t type = 0;
    const uint8_t *content = NULL;
    uint16_t clen = 0;
    if (tlv_get_u64(body, blen, 0x02, &gid) != 1 || !gid ||
        tlv_get_u8(body, blen, 0x03, &type) != 1 ||
        type < MT_TEXT || type > MT_IMAGE_REF ||
        tlv_get_bytes(body, blen, 0x04, &content, &clen) != 1 ||
        !clen || clen > MAX_CONTENT ||
        tlv_get_u64(body, blen, 0x06, &cmno) != 1 || !cmno) {
        chat_ack(c, CMD_GROUP_CHAT_ACK, seq, RC_BAD_PARAM, 0);
        return;
    }
    //群存在 + 自己是群成员
    group_rec_t group;
    int found = store_group_get(gid, &group);
    if (found != 1) {
        chat_ack(c, CMD_GROUP_CHAT_ACK, seq, found == 0 ? RC_NO_GROUP : RC_BUSY, 0);
        return;
    }
    if (store_group_member_role(gid, c->user_id) < 0) {
        chat_ack(c, CMD_GROUP_CHAT_ACK, seq, RC_NO_PERMISSION, 0);
        return;
    }
    //取群成员并排除自己
    uint64_t members[CCP_MAX_GROUP_SIZE], recipients[CCP_MAX_GROUP_SIZE];
    int n = store_group_members(gid, members, CCP_MAX_GROUP_SIZE);
    if (n < 0) {
        chat_ack(c, CMD_GROUP_CHAT_ACK, seq, RC_BUSY, 0);
        return;
    }
    int nr = 0;
    for (int i = 0; i < n; i++)
        if (members[i] != c->user_id) recipients[nr++] = members[i];

    chat_msg_t m;
    memset(&m, 0, sizeof(m));
    //填充消息
    m.conv_type = CT_GROUP;
    m.conv_id = gid;
    m.from_uid = c->user_id;
    m.msg_type = type;
    m.content_len = clen;
    memcpy(m.content, content, clen);
    m.client_msg_no = cmno;
    m.send_ms = now_ms();
    //落库与投递
    int r = store_msg_deliver(&m, recipients, nr);
    /* STORE_IDEM_CONFLICT 是正数，但同样代表“没有写入任何数据”，必须按失败应答 */
    if (r < 0 || r == STORE_IDEM_CONFLICT) {
        chat_ack(c, CMD_GROUP_CHAT_ACK, seq, chat_deliver_rc(r, RC_NO_GROUP), 0);
        return;
    }
    chat_ack(c, CMD_GROUP_CHAT_ACK, seq, RC_OK, m.msg_id);
    //成功 ACK + 逐个投递
    if (r == 0)
        for (int i = 0; i < nr; i++) deliver_chat(recipients[i], &m);
}

/* ---------------- 文件中转：记录序列化与通知工具 ---------------- */

/* viewer 是这条记录要发给谁：群文件的下载进度与接收状态按成员各记一份，
 * 所以同一份文件记录发给不同成员时 0x09/0x0D 的取值不同。 */
static int put_file_item_for(buf_t *b, const file_rec_t *f, uint64_t viewer)
{
    size_t pos;
    size_t name_len = 0;
    uint8_t member_state = FMS_OFFERED;
    uint64_t member_offset = f->download_offset;

    while (name_len < sizeof(f->name) && f->name[name_len]) name_len++;
    if (name_len >= sizeof(f->name) || tlv_elem_begin(b, &pos) != 0) return -1;
    if (f->conv_type == CT_GROUP) {//只有群文件进这个分支
        file_member_t m;
        int found = viewer ? store_file_member_get(f->file_id, viewer, &m) : 0;//查"该成员"的记录:1有/0无/-1错
        if (found < 0) return -1;//查库出错→本条编码失败
        member_offset = 0;//群文件先归零：绝不沿用 f->download_offset
        if (found == 1) {//该成员已有记录→用他自己的状态与进度
            member_state = m.state;
            member_offset = m.download_offset;
        }
    }
    if (tlv_put_u64(b, 0x01, f->file_id) != 0) return -1;
    if (tlv_put_u64(b, 0x02, f->from_uid) != 0) return -1;
    if (tlv_put_u64(b, 0x03, f->to_uid) != 0) return -1;
    if (tlv_put_bytes(b, 0x04, f->name, name_len) != 0) return -1;
    if (tlv_put_u64(b, 0x05, f->size) != 0) return -1;
    if (tlv_put_bytes(b, 0x06, f->digest, 32) != 0) return -1;
    if (tlv_put_u8(b, 0x07, f->state) != 0) return -1;
    if (tlv_put_u64(b, 0x08, f->upload_offset) != 0) return -1;
    if (tlv_put_u64(b, 0x09, member_offset) != 0) return -1;
    if (tlv_put_u64(b, 0x0A, f->expire_ms) != 0) return -1;
    if (tlv_put_u8(b, 0x0B, f->conv_type) != 0) return -1;
    if (tlv_put_u64(b, 0x0C, f->group_id) != 0) return -1;
    if (tlv_put_u8(b, 0x0D, member_state) != 0) return -1;
    return tlv_elem_end(b, pos) == 0 ? 0 : -1;
}

/* 功能：推送文件到达摘要通知 */
static void send_file_summary(conn_t *c, uint16_t cmd, uint32_t seq, const file_rec_t *f)
{
    buf_t b;
    buf_init(&b);
    size_t pos;
    int ok = tlv_put_list_hdr(&b, 0x01, &pos) == 0 &&
             put_file_item_for(&b, f, c ? c->user_id : 0) == 0 &&
             tlv_list_set_count(&b, pos, 1) == 0 &&
             tlv_put_u64(&b, 0x02, now_ms()) == 0;
    if (ok) send_buf(c, cmd, seq, &b);
    buf_free(&b);
}

/* 功能：向某用户推送文件通知 */
static void notify_file_user(uint64_t uid, uint16_t cmd, const file_rec_t *f)
{
    conn_t *c = conn_by_user(uid);
    if (c) send_file_summary(c, cmd, next_seq(), f);
}

/* [群文件专用] 群文件没有唯一接收方：要约、就绪、中止都要推给群里除 exclude 之外的每个在线成员；单聊用 notify_file_user */
static void notify_file_group(const file_rec_t *f, uint16_t cmd, uint64_t exclude)
{
    static uint64_t members[CCP_MAX_GROUP_SIZE];
    int n = store_group_members(f->group_id, members, CCP_MAX_GROUP_SIZE);
    for (int i = 0; i < n; i++)
        if (members[i] != exclude) notify_file_user(members[i], cmd, f);
}

/* 功能：判断是否群文件 */
static int file_is_group(const file_rec_t *f)
{
    return f->conv_type == CT_GROUP;
}

/* 群文件只有仍在群里的成员才能接收；单聊文件没有这一步。 */
static int file_receiver_ok(const file_rec_t *f, uint64_t uid)
{
    if (!file_is_group(f)) return f->to_uid == uid;
    return store_group_member_role(f->group_id, uid) >= 0;
}

/* 功能：生成服务端暂存文件路径 */
static int make_file_path(uint64_t key, char *out, size_t cap)
{
    int n = snprintf(out, cap, "%s/upload_%016llx.bin", g_file_dir,
                     (unsigned long long)key);
    return n >= 0 && (size_t)n < cap ? 0 : -1;
}

/* 功能：计算整文件 SHA-256 */
static int sha256_file(const char *path, uint64_t expected_size, uint8_t out[32])
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    sha256_ctx ctx;
    sha256_init(&ctx);
    uint8_t buf[16384];
    uint64_t total = 0;
    for (;;) {
        size_t n = fread(buf, 1, sizeof(buf), fp);
        if (n) {
            if (total > expected_size || (uint64_t)n > expected_size - total) {
                fclose(fp);
                return -1;
            }
            sha256_update(&ctx, buf, n);
            total += n;
        }
        if (n < sizeof(buf)) {
            if (ferror(fp)) { fclose(fp); return -1; }
            break;
        }
    }
    int extra = fgetc(fp);
    if (extra != EOF || ferror(fp)) { fclose(fp); return -1; }
    fclose(fp);
    if (total != expected_size) return -1;
    sha256_final(&ctx, out);
    return 0;
}

/* 功能：发送文件中止通知 */
static void send_file_abort(conn_t *c, uint64_t fid, uint16_t reason)
{
    buf_t b;
    buf_init(&b);
    if (tlv_put_u64(&b, 0x01, fid) != 0 || tlv_put_u16(&b, 0x02, reason) != 0) {
        buf_free(&b);
        return;
    }
    send_buf(c, CMD_FILE_ABORT, next_seq(), &b);
    buf_free(&b);
}

/* both 非 0 表示中止不是发起方自己操作的（存储失败、校验失败、过期），发起方也要收到通知。 */
static void file_abort_notify(const file_rec_t *f, uint64_t initiator, uint16_t reason,
                              int both)
{
    if (file_is_group(f)) {//群文件：接收方是"群里所有人"，不是唯一一个
        static uint64_t members[CCP_MAX_GROUP_SIZE];
        int n = store_group_members(f->group_id, members, CCP_MAX_GROUP_SIZE);
        for (int i = 0; i < n; i++) {
            conn_t *mc = conn_by_user(members[i]);
            if (mc && (both || members[i] != initiator))
                send_file_abort(mc, f->file_id, reason);
        }
        return;
    }
    uint64_t peer = initiator == f->from_uid ? f->to_uid : f->from_uid;//单聊只有两方：取"对面那个人"
    conn_t *pc = conn_by_user(peer);
    if (pc) send_file_abort(pc, f->file_id, reason);//对端必然要知道（它得停止/删缓存）
    conn_t *ic = conn_by_user(initiator);
    if (both && ic && ic != pc) send_file_abort(ic, f->file_id, reason);//系统触发(both)且发起者≠对端，才补发给他，防重复
}

/* 功能：中止一个文件并清理暂存 */
static void abort_file(const file_rec_t *f, uint64_t initiator, uint16_t reason, int both)
{
    if (store_file_set_state(f->file_id, FS_ABORTED) != 0) return;
    remove(f->path);
    for (int i = 0; i < g_nconn; i++)
        if (g_conns[i].fd != SOCK_INVALID) download_clear_fid(&g_conns[i], f->file_id);
    file_abort_notify(f, initiator, reason, both);
}

/* ---------------- 文件要约与接收决策 ---------------- */

/* 功能：处理文件发送请求 */
static void on_file_offer(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t to = 0, size = 0, gid = 0;
    char name[256] = {0};
    const uint8_t *digest = NULL;
    uint16_t dlen = 0;
    uint8_t mode = FM_RELAY;
    uint8_t conv_type = CT_P2P;

    /* ③ 解析必填：0x02 文件名、0x03 大小、0x04 摘要(必须32字节)、0x05 模式 */
    if (tlv_get_str(body, blen, 0x02, name, sizeof(name)) != 1 || !name[0] ||
        tlv_get_u64(body, blen, 0x03, &size) != 1 ||
        tlv_get_bytes(body, blen, 0x04, &digest, &dlen) != 1 || dlen != 32 ||
        tlv_get_u8(body, blen, 0x05, &mode) < 0) {
        send_result(c, CMD_FILE_OFFER_RESP, seq, RC_BAD_PARAM);
        return;
    }
    /* 0x06/0x07 是群文件扩展：不带就是原来的单聊要约，0x01 仍然是必填的接收方 */
    //校验发起者有没有资格发、接收方/群是否合法、容量够不够，然后建文件记录、预建暂存文件、回执并发通知
    if (tlv_get_u8(body, blen, 0x06, &conv_type) == -1) conv_type = CT_P2P;
    if (conv_type == CT_GROUP) {//群文件分支
        group_rec_t g;
        int found;
        if (tlv_get_u64(body, blen, 0x07, &gid) != 1 || !gid) {
            send_result(c, CMD_FILE_OFFER_RESP, seq, RC_BAD_PARAM);
            return;
        }
        found = store_group_get(gid, &g);
        if (found != 1) {
            send_result(c, CMD_FILE_OFFER_RESP, seq, found == 0 ? RC_NO_GROUP : RC_BUSY);
            return;
        }
        if (store_group_member_role(gid, c->user_id) < 0) {
            send_result(c, CMD_FILE_OFFER_RESP, seq, RC_NO_PERMISSION);
            return;
        }
    } else if (conv_type == CT_P2P) { // ⑩ 单聊分支：必须有合法接收方 to(0x01)
        if (tlv_get_u64(body, blen, 0x01, &to) != 1 || !to) {
            send_result(c, CMD_FILE_OFFER_RESP, seq, RC_BAD_PARAM);
            return;
        }
    } else {// ⑪ 其它 conv_type 一律非法
        send_result(c, CMD_FILE_OFFER_RESP, seq, RC_BAD_PARAM);
        return;
    }
    if (size > CCP_MAX_FILE_SIZE) {//超最大文件长度
        send_result(c, CMD_FILE_OFFER_RESP, seq, RC_FILE_TOO_LARGE);
        return;
    }
    /* 接收方的待处理列表一页最多放 CCP_MAX_FILE_ITEMS 条，超出的文件对方永远看不到。 */
    uint64_t pending_count = 0;
    if (conv_type == CT_GROUP) {//群文件按“群”统计活跃文件数
        if (store_file_group_active_count(gid, &pending_count) != 0) {
            send_result(c, CMD_FILE_OFFER_RESP, seq, RC_BUSY);
            return;
        }
    } else {//单聊：先校验好友，再统计对方待处理数
        int is_friend = store_friend_exists(c->user_id, to);
        if (is_friend != 1) {//0=不是好友 / -1=存储错
            send_result(c, CMD_FILE_OFFER_RESP, seq,
                        is_friend == 0 ? RC_NOT_FRIEND : RC_BUSY);
            return;
        }
        if (store_file_pending_count(to, &pending_count) != 0) {
            send_result(c, CMD_FILE_OFFER_RESP, seq, RC_BUSY);
            return;
        }
    }
    if (pending_count >= CCP_MAX_FILE_ITEMS) {//容量满
        send_result(c, CMD_FILE_OFFER_RESP, seq, RC_BUSY);
        return;
    }

    file_rec_t f;//组装文件记录
    memset(&f, 0, sizeof(f));
    f.from_uid = c->user_id;
    f.to_uid = to;//单聊接收方；群文件恒 0
    f.conv_type = conv_type;
    f.group_id = conv_type == CT_GROUP ? gid : 0;
    str_copy(f.name, sizeof(f.name), name);
    f.size = size;
    memcpy(f.digest, digest, 32);
    f.mode = FM_RELAY;
    f.state = FS_UPLOADING;
    f.expire_ms = now_ms() + 24ULL * 3600 * 1000;//暂存 24h 过期
    if (make_file_path(random_u64(), f.path, sizeof(f.path)) != 0) {//file_id 还没有，用随机数当路径 key
        send_result(c, CMD_FILE_OFFER_RESP, seq, RC_FILE_STORAGE);
        return;
    }
    if (store_file_create(&f) != 0) {//落库，成功后 f.file_id 才有值
        buf_t b;
        buf_init(&b);
        tlv_put_u16(&b, 0x01, RC_BUSY);
        send_buf(c, CMD_FILE_OFFER_RESP, seq, &b);
        buf_free(&b);
        return;
    }
    FILE *fp = fopen(f.path, "wb");//预建空暂存文件：fail-fast 探测存储可用
    if (!fp) {
        store_file_set_state(f.file_id, FS_ABORTED);
        buf_t b;
        buf_init(&b);
        tlv_put_u16(&b, 0x01, RC_FILE_STORAGE);
        send_buf(c, CMD_FILE_OFFER_RESP, seq, &b);
        buf_free(&b);
        return;
    }
    fclose(fp);

    buf_t b;//rc + file_id + mode + expire
    buf_init(&b);
    tlv_put_u16(&b, 0x01, RC_OK);
    tlv_put_u64(&b, 0x02, f.file_id);
    tlv_put_u8(&b, 0x03, f.mode);
    tlv_put_u64(&b, 0x04, f.expire_ms);
    send_buf(c, CMD_FILE_OFFER_RESP, seq, &b);
    buf_free(&b);
    if (conv_type == CT_GROUP) notify_file_group(&f, CMD_FILE_OFFER_NOTIFY, c->user_id);
    else notify_file_user(to, CMD_FILE_OFFER_NOTIFY, &f);
}

/* 功能：发送文件接受应答 */
static void send_file_accept_resp(conn_t *c, uint32_t seq, uint64_t fid, uint16_t rc)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u16(&b, 0x01, rc);
    tlv_put_u64(&b, 0x02, fid);
    send_buf(c, CMD_FILE_ACCEPT_RESP, seq, &b);
    buf_free(&b);
}

/* 群成员同意/拒绝只影响他自己那份记录，不能中止整份群文件，所以只给发送方一条提示。 */
static void notify_file_decision(const file_rec_t *f, uint64_t member, int accept)
{
    conn_t *sender = conn_by_user(f->from_uid);
    user_rec_t u;
    char text[320];

    if (!sender || store_user_by_id(member, &u) != 1) return;
    snprintf(text, sizeof(text), "%s %s接收群文件 %s",
             u.nickname[0] ? u.nickname : u.account, accept ? "同意" : "拒绝", f->name);
    proto_send_notice(sender, next_seq(), 0x04, text);
    conn_flush(sender);
}

static void group_file_settle(const file_rec_t *f);

/* 功能：处理文件接受/拒绝请求 */
static void on_file_accept(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t fid = 0;
    uint8_t accept = 0;
    file_rec_t f;
    int found;
    if (tlv_get_u64(body, blen, 0x01, &fid) != 1 ||
        tlv_get_u8(body, blen, 0x02, &accept) != 1 || accept > 1) {//accept 只能是 0/1，越界即非法
        send_file_accept_resp(c, seq, fid, RC_BAD_PARAM);
        return;
    }
    found = store_file_get(fid, &f);
    if (found != 1) {//三态：1有 / 0无 / <0存储错
        send_file_accept_resp(c, seq, fid, found < 0 ? RC_BUSY : RC_NO_FILE);
        return;
    }
    if (f.state == FS_COMPLETED || f.state == FS_ABORTED) {//已结束的文件不能再表态（防重放/迟到请求）
        send_file_accept_resp(c, seq, fid, RC_NO_FILE);
        return;
    }
    if (file_is_group(&f)) {
        conn_t *sender;
        if (!file_receiver_ok(&f, c->user_id)) {//确认 c 确是本群成员
            send_file_accept_resp(c, seq, fid, RC_NO_PERMISSION);
            return;
        }
        if (store_file_member_set_state(fid, c->user_id,//只记“这个成员”的表态
                                        accept ? FMS_ACCEPTED : FMS_REJECTED) != 0) {
            send_file_accept_resp(c, seq, fid, RC_BUSY);
            return;
        }
        send_file_accept_resp(c, seq, fid, accept ? RC_OK : RC_FILE_REJECTED);//回本人
        sender = conn_by_user(f.from_uid);
        if (accept && sender) send_file_accept_resp(sender, next_seq(), fid, RC_OK);
        notify_file_decision(&f, c->user_id, accept);//给发送方播一条人读通知：“张三 同意/拒绝接收群文件 xx”
        /* 拒绝同样算这个成员对这份文件的确认：全员都表过态就删掉服务端缓存 */
        if (!accept) group_file_settle(&f);//拒绝后尝试结算：全员处理完才收尾
        return;
    }
    if (f.to_uid != c->user_id) {
        send_file_accept_resp(c, seq, fid, RC_NO_FILE);
        return;
    }
    if (!accept) {//单聊拒绝 = 整份文件中止
        if (store_file_set_state(fid, FS_ABORTED) != 0) {
            send_file_accept_resp(c, seq, fid, RC_BUSY);
            return;
        }
        remove(f.path);
        download_clear_fid(c, fid);
        f.state = FS_ABORTED;
        send_file_accept_resp(c, seq, fid, RC_FILE_REJECTED);
        file_abort_notify(&f, c->user_id, FA_USER, 0);//通知发送方：用户主动拒绝(FA_USER)，both=0 不必回发给自己
        return;
    }
    send_file_accept_resp(c, seq, fid, RC_OK);//接受：回本人 OK
    conn_t *sender = conn_by_user(f.from_uid);
    if (sender) send_file_accept_resp(sender, next_seq(), fid, RC_OK);//通知发送方可开始传输
}

/* ---------------- 文件分块上传 ---------------- */

/* 功能：发送文件数据 ACK */
static void send_file_data_ack(conn_t *c, const file_rec_t *f, uint8_t direction,
                               uint16_t rc)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, f->file_id);
    tlv_put_u8(&b, 0x02, direction);
    tlv_put_u64(&b, 0x03, direction == FD_UPLOAD ? f->upload_offset : f->download_offset);
    tlv_put_u16(&b, 0x04, CCP_WINDOW_DEF);
    tlv_put_u16(&b, 0x05, rc);
    send_buf(c, CMD_FILE_DATA_ACK, next_seq(), &b);
    buf_free(&b);
}

/* 功能：处理文件数据分块 */
static void on_file_data(conn_t *c, const uint8_t *body, uint32_t blen)
{
    uint64_t fid = 0, offset = 0;
    uint8_t direction = 0, last = 0;
    const uint8_t *data = NULL;
    uint16_t dlen = 0;
    file_rec_t f;
    if (tlv_get_u64(body, blen, 0x01, &fid) != 1 ||
        tlv_get_u8(body, blen, 0x02, &direction) != 1 ||
        tlv_get_u64(body, blen, 0x03, &offset) != 1 ||
        tlv_get_u8(body, blen, 0x04, &last) != 1 || last > 1 ||
        tlv_get_bytes(body, blen, 0x05, &data, &dlen) != 1 ||
        store_file_get(fid, &f) != 1) return;//解析失败/文件不存在→静默丢弃(数据帧不回包)
    if (direction != FD_UPLOAD || f.from_uid != c->user_id ||
        f.state != FS_UPLOADING || f.expire_ms <= now_ms()) {
        send_file_data_ack(c, &f, FD_UPLOAD, RC_NO_FILE);
        return;//必须:上传方向+本人发送+上传中+未过期
    }
    if (dlen > CCP_CHUNK_SIZE || offset != f.upload_offset ||
        offset > f.size || (uint64_t)dlen > f.size - offset) {
        send_file_data_ack(c, &f, FD_UPLOAD, RC_FILE_OFFSET);
        return;//块≤上限、偏移==已确认位置(严格连续)、不越界
    }
    uint64_t end = offset + dlen;//last 标志必须与“正好到文件末尾”一致
    if ((last != 0) != (end == f.size)) {
        send_file_data_ack(c, &f, FD_UPLOAD, RC_FILE_OFFSET);
        return;
    }
    FILE *fp = fopen(f.path, offset == 0 ? "wb" : "r+b");//首块从头建，后续定位续写(无常驻句柄)
    if (!fp) {
        send_file_data_ack(c, &f, FD_UPLOAD, RC_FILE_STORAGE);
        return;
    }
    int ok = 1;
#ifdef _WIN32
    ok = _fseeki64(fp, (__int64)offset, SEEK_SET) == 0;//定位到 offset
#else
    ok = fseeko(fp, (off_t)offset, SEEK_SET) == 0;
#endif
    if (ok && dlen) ok = fwrite(data, 1, dlen, fp) == dlen;//写入本块
    if (ok) ok = fflush(fp) == 0;//刷盘
    if (fclose(fp) != 0) ok = 0;
    if (!ok) {
        send_file_data_ack(c, &f, FD_UPLOAD, RC_FILE_STORAGE);
        return;
    }
    if (store_file_set_upload(fid, end, FS_UPLOADING) != 0) {//落盘成功后才推进 DB 里的 upload_offset
        send_file_data_ack(c, &f, FD_UPLOAD, RC_BUSY);
        return;
    }
    f.upload_offset = end;
    send_file_data_ack(c, &f, FD_UPLOAD, RC_OK);//回 ACK：带上新的已确认 offset + 窗口
}

/* ---------------- 文件下载、完成与断点续传 ---------------- */

/* [群文件专用] 群文件要等所有成员都处理完（下载完或拒绝）才收尾：标记完成并清掉服务端缓存；单聊不走此函数 */
static void group_file_settle(const file_rec_t *f)
{
    uint64_t unfinished = 0;
    if (store_file_member_unfinished(f->file_id, f->group_id, f->from_uid, &unfinished) != 0)
        return;
    if (unfinished != 0) return;
    if (store_file_set_state(f->file_id, FS_COMPLETED) != 0) return;
    remove(f->path);
}

/* 功能：处理下载完成收尾 */
static void file_download_complete(conn_t *receiver, file_rec_t *f)
{
    int group = file_is_group(f);

    if (group) {
        if (store_file_member_set_offset(f->file_id, receiver->user_id, f->size, FMS_DONE) != 0)
            return;
        f->download_offset = f->size;
    } else {//单聊
        if (store_file_set_state(f->file_id, FS_COMPLETED) != 0) return;
        f->state = FS_COMPLETED;
    }
    download_clear_fid(receiver, f->file_id);//关联接
    buf_t b;//回接收方 0x060C 完成应答(带摘要供本地校验)
    buf_init(&b);
    tlv_put_u16(&b, 0x01, RC_OK);
    tlv_put_u64(&b, 0x02, f->file_id);
    tlv_put_bytes(&b, 0x03, f->digest, 32);
    send_buf(receiver, CMD_FILE_COMPLETE_RESP, next_seq(), &b);//服务端主动帧→用 next_seq()
    buf_free(&b);
    conn_t *sender = conn_by_user(f->from_uid);
    if (sender) {//通知发送方“有人下载完了”
        buf_init(&b);
        tlv_put_u64(&b, 0x01, f->file_id);
        tlv_put_u64(&b, 0x02, now_ms());
        tlv_put_u64(&b, 0x03, group ? receiver->user_id : 0);//群文件带下载者uid；单聊只有唯一接收方→0
        send_buf(sender, CMD_FILE_DOWNLOAD_DONE_NOTIFY, next_seq(), &b);
        buf_free(&b);
    }
    if (group) group_file_settle(f);
    else remove(f->path);
}

/* 功能：发送一个下载分片 */
static void send_file_chunk(conn_t *receiver, file_rec_t *f)
{
    if (f->state != FS_READY && f->state != FS_DOWNLOADING) return;//只有“就绪/下载中”才发
    // uint64_t offset = f->download_offset;/本接收方视角已确认到的位置(群文件每成员一份)
    if (offset > f->size) return;//偏移越界：异常，直接不发
    if (offset == f->size) {//已经全传完→转收尾
        file_download_complete(receiver, f);
        return;
    }
    uint64_t remaining = f->size - offset;
    size_t want = remaining > CCP_CHUNK_SIZE ? CCP_CHUNK_SIZE : (size_t)remaining;//本块长度(末块可能更小)
    uint8_t *data = (uint8_t *)malloc(want);
    if (!data) {//内存不足=存储类故障，通知双方中止
        abort_file(f, f->from_uid, FA_STORAGE, 1);
        return;
    }
    FILE *fp = fopen(f->path, "rb");//只读打开暂存文件(无常驻句柄，每次定位读)
    int ok = fp != NULL;
#ifdef _WIN32
    if (ok) ok = _fseeki64(fp, (__int64)offset, SEEK_SET) == 0;
#else
    if (ok) ok = fseeko(fp, (off_t)offset, SEEK_SET) == 0;
#endif
    if (ok) ok = fread(data, 1, want, fp) == want;
    if (!ok) {
        if (fp) fclose(fp);
        free(data);
        abort_file(f, f->from_uid, FA_STORAGE, 1);
        return;
    }
    fclose(fp);
    buf_t b;//组 0x0605 分片帧
    buf_init(&b);
    tlv_put_u64(&b, 0x01, f->file_id);
    tlv_put_u8(&b, 0x02, FD_DOWNLOAD);
    tlv_put_u64(&b, 0x03, offset);
    tlv_put_u8(&b, 0x04, offset + want == f->size);
    tlv_put_bytes(&b, 0x05, data, want);
    if (send_buf(receiver, CMD_FILE_DATA, next_seq(), &b) == 0)
        download_track(receiver, f->file_id, offset, offset + want);
    buf_free(&b);
    free(data);
}

/* 功能：处理下载分片确认 */
static void on_file_data_ack(conn_t *c, const uint8_t *body, uint32_t blen)
{
    uint64_t fid = 0, offset = 0;
    uint8_t direction = 0;
    uint16_t rc = RC_OK;
    file_rec_t f;
    download_tx_t *tx;
    if (tlv_get_u64(body, blen, 0x01, &fid) != 1 ||
        tlv_get_u8(body, blen, 0x02, &direction) != 1 ||
        tlv_get_u64(body, blen, 0x03, &offset) != 1 ||
        tlv_get_u16(body, blen, 0x05, &rc) != 1 || rc != RC_OK ||
        store_file_get(fid, &f) != 1) return;
    if (direction == FD_UPLOAD && f.from_uid == c->user_id) return;
    if (direction != FD_DOWNLOAD) return;
    tx = download_find(c, fid);
    if (file_is_group(&f)) {
        file_member_t m;
        if (f.state != FS_READY || !file_receiver_ok(&f, c->user_id)) return;
        if (store_file_member_get(fid, c->user_id, &m) != 1 || m.state != FMS_ACCEPTED) return;
        if (!tx || offset == tx->acked) return;
        if (offset != tx->sent_end || offset <= m.download_offset || offset > f.size) {
            /* 确认的不是当前这一块：把该成员自己的进度告诉接收方，由它重新 resume */
            if (offset > m.download_offset) {
                file_rec_t tmp = f;
                tmp.download_offset = m.download_offset;
                send_file_data_ack(c, &tmp, FD_DOWNLOAD, RC_FILE_OFFSET);
            }
            return;
        }
        if (store_file_member_set_offset(fid, c->user_id, offset, FMS_ACCEPTED) != 0) return;
        tx->acked = offset;
        f.download_offset = offset;
        if (offset == f.size) {
            tx->used = 0;
            file_download_complete(c, &f);
        } else {
            send_file_chunk(c, &f);
        }
        return;
    }
    //单聊：c 必须是接收方且处于下载中
    if (f.to_uid != c->user_id || f.state != FS_DOWNLOADING) return;
    if (!tx || offset == tx->acked) return;
    if (offset != tx->sent_end || offset <= f.download_offset || offset > f.size) {
        /* 确认的不是当前这一块（多见于服务端重启后丢失发送记录）：
         * 把服务端记录的进度告诉接收方，由它重新 resume。 */
        if (offset > f.download_offset)
            send_file_data_ack(c, &f, FD_DOWNLOAD, RC_FILE_OFFSET);//回服务端记录的进度让客户端 resume
        return;
    }
    if (store_file_set_download(fid, offset, FS_DOWNLOADING) != 0) return;
    tx->acked = offset;//重复/无记录忽略
    f.download_offset = offset;
    //推进单聊下载偏移
    if (offset == f.size) {
        tx->used = 0;
        file_download_complete(c, &f);
    } else {
        send_file_chunk(c, &f);
    }
}

/* 功能：处理文件传输完成请求 */
static void on_file_complete(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t fid = 0;
    const uint8_t *declared = NULL;
    uint16_t dlen = 0;
    file_rec_t f;
    if (tlv_get_u64(body, blen, 0x01, &fid) != 1 ||
        tlv_get_bytes(body, blen, 0x02, &declared, &dlen) != 1 || dlen != 32 ||//摘要必须 32 字节
        store_file_get(fid, &f) != 1) {
        send_result(c, CMD_FILE_COMPLETE_RESP, seq, RC_NO_FILE);
        return;
    }
    //校验
    if (f.from_uid != c->user_id || f.state != FS_UPLOADING ||
        f.upload_offset != f.size) {//所有字节已收齐
        send_result(c, CMD_FILE_COMPLETE_RESP, seq, RC_FILE_NOT_READY);
        return;
    }
    uint8_t calculated[32] = {0};
    uint16_t rc = RC_DIGEST_MISMATCH;//判摘要三个互相比
    if (sha256_file(f.path, f.size, calculated) == 0 &&//服务端实测整文件 SHA-256
        digest_equal(calculated, declared) && digest_equal(calculated, f.digest)) {
        rc = store_file_set_state(fid, FS_READY) == 0 ? RC_OK : RC_BUSY;
    }
    if (rc != RC_OK) {
        abort_file(&f, f.from_uid, rc == RC_BUSY ? FA_STORAGE : FA_DIGEST, 1);
        f.state = FS_ABORTED;
    } else {
        f.state = FS_READY;
    }
    buf_t b;
    buf_init(&b);
    tlv_put_u16(&b, 0x01, rc);
    tlv_put_u64(&b, 0x02, fid);
    tlv_put_bytes(&b, 0x03, calculated, 32);
    tlv_put_u8(&b, 0x04, f.state);
    send_buf(c, CMD_FILE_COMPLETE_RESP, seq, &b);
    buf_free(&b);
    if (rc != RC_OK) return;//失败就不再通知接收方
    if (file_is_group(&f)) notify_file_group(&f, CMD_FILE_OFFER_NOTIFY, f.from_uid);//成功→通知可下载
    else notify_file_user(f.to_uid, CMD_FILE_OFFER_NOTIFY, &f);//“文件到达通知”
}

/* 功能：处理文件中止请求 */
static void on_file_abort(conn_t *c, const uint8_t *body, uint32_t blen)
{
    uint64_t fid = 0;
    uint16_t reason = FA_USER;
    file_rec_t f;
    if (tlv_get_u64(body, blen, 0x01, &fid) != 1 ||
        tlv_get_u16(body, blen, 0x02, &reason) == -1 ||
        store_file_get(fid, &f) != 1 || f.state == FS_COMPLETED) return;
    if (file_is_group(&f)) {
        /* 发送方中止整份群文件；成员中止只代表他自己不接收 */
        if (f.from_uid == c->user_id) {
            f.state = FS_ABORTED;
            abort_file(&f, c->user_id, reason, 0);
            return;
        }
        if (f.state == FS_ABORTED || !file_receiver_ok(&f, c->user_id)) return;
        if (store_file_member_set_state(fid, c->user_id, FMS_REJECTED) != 0) return;
        download_clear_fid(c, fid);
        notify_file_decision(&f, c->user_id, 0);
        group_file_settle(&f);
        return;
    }
    if (f.from_uid != c->user_id && f.to_uid != c->user_id) return;
    f.state = FS_ABORTED;
    abort_file(&f, c->user_id, reason, 0);
}

/* 功能：处理断点续传请求 */
static void on_file_resume(conn_t *c, uint32_t seq, const uint8_t *body, uint32_t blen)
{
    uint64_t fid = 0;
    uint8_t direction = 0;
    char local_path[512] = {0};
    file_rec_t f;
    if (tlv_get_u64(body, blen, 0x01, &fid) != 1 ||
        tlv_get_u8(body, blen, 0x02, &direction) != 1 ||
        store_file_get(fid, &f) != 1) {//解析 fid/方向 + 取文件记录
        send_result(c, CMD_FILE_RESUME_RESP, seq, RC_NO_FILE);
        return;
    }
    if (direction == FD_UPLOAD) {
        if (f.from_uid != c->user_id || f.state != FS_UPLOADING) {//必须是发送方且上传中
            send_result(c, CMD_FILE_RESUME_RESP, seq, RC_NO_FILE);
            return;
        }
    } else if (direction == FD_DOWNLOAD) {
        uint64_t local_have = 0;
        int has_local = tlv_get_u64(body, blen, 0x04, &local_have);
        if (has_local == -1 || local_have > f.size) {//解析错或超过文件大小→非法
            send_result(c, CMD_FILE_RESUME_RESP, seq, RC_BAD_PARAM);
            return;
        }
        if (tlv_get_str(body, blen, 0x03, local_path, sizeof(local_path)) != 1 ||
            !local_path[0]) {//本地落盘路径必填
            send_result(c, CMD_FILE_RESUME_RESP, seq, RC_BAD_PARAM);
            return;
        }
        if (file_is_group(&f)) {
            file_member_t m;
            int found;
            if (f.state != FS_READY || !file_receiver_ok(&f, c->user_id)) {//整体已就绪且 c 是群成员
                send_result(c, CMD_FILE_RESUME_RESP, seq,
                            f.state == FS_UPLOADING ? RC_FILE_NOT_READY : RC_NO_FILE);
                return;
            }
            found = store_file_member_get(fid, c->user_id, &m);
            if (found < 0) {
                send_result(c, CMD_FILE_RESUME_RESP, seq, RC_BUSY);
                return;
            }
            if (found == 1 && (m.state == FMS_DONE || m.state == FMS_REJECTED)) {
                send_result(c, CMD_FILE_RESUME_RESP, seq, RC_NO_FILE);
                return;
            }
            if (found != 1) {
                m.state = FMS_OFFERED;
                m.download_offset = 0;
            }
            /* 未携带 0x04 表示接收方没有声明本地长度，按服务端记录的进度续传；
             * 只有明确声明得更短时才回退，否则这个文件永远无法续传。 */
            if (has_local == 1 && local_have < m.download_offset) m.download_offset = local_have;
            if (store_file_member_set_offset(fid, c->user_id, m.download_offset,
                                             FMS_ACCEPTED) != 0) {
                send_result(c, CMD_FILE_RESUME_RESP, seq, RC_BUSY);
                return;
            }
            f.download_offset = m.download_offset;
            f.state = FS_READY;   /* 群文件整体保持就绪，下载进度只在成员行里 */
        } else {
            if (f.to_uid != c->user_id ||
                (f.state != FS_READY && f.state != FS_DOWNLOADING)) {//必须是接收方且就绪/下载中
                send_result(c, CMD_FILE_RESUME_RESP, seq,
                            f.state == FS_UPLOADING ? RC_FILE_NOT_READY : RC_NO_FILE);
                return;
            }
            if (has_local == 1 && local_have < f.download_offset) {//只回退不前移
                if (store_file_set_download(fid, local_have, f.state) != 0) {
                    send_result(c, CMD_FILE_RESUME_RESP, seq, RC_BUSY);
                    return;
                }
                f.download_offset = local_have;
            }
            if (f.state != FS_DOWNLOADING && store_file_set_state(fid, FS_DOWNLOADING) != 0) {//置下载中
                send_result(c, CMD_FILE_RESUME_RESP, seq, RC_BUSY);
                return;
            }
            f.state = FS_DOWNLOADING;
        }
    } else {
        send_result(c, CMD_FILE_RESUME_RESP, seq, RC_BAD_PARAM);
        return;
    }

    buf_t b;
    buf_init(&b);
    size_t pos;
    int ok = tlv_put_u16(&b, 0x01, RC_OK) == 0 &&
             tlv_put_list_hdr(&b, 0x02, &pos) == 0 &&
             put_file_item_for(&b, &f, c->user_id) == 0 &&
             tlv_list_set_count(&b, pos, 1) == 0 &&
             tlv_put_u8(&b, 0x03, direction) == 0 &&
             tlv_put_u64(&b, 0x04, direction == FD_UPLOAD ?
                         f.upload_offset : f.download_offset) == 0 &&
             tlv_put_u16(&b, 0x05, CCP_WINDOW_DEF) == 0 &&
             tlv_put_u64(&b, 0x06, now_ms()) == 0;
    if (!ok) send_error(c, seq, RC_BUSY, CMD_FILE_RESUME_REQ);
    else {
        send_buf(c, CMD_FILE_RESUME_RESP, seq, &b);//下载续传：立即开推
        if (direction == FD_DOWNLOAD) {
            download_tx_t *tx = download_find(c, fid);
            if (tx) tx->used = 0;
            send_file_chunk(c, &f);
        }
    }
    buf_free(&b);
}

/* 功能：处理待处理文件列表请求 */
static void on_file_pending(conn_t *c, uint32_t seq)
{
    /* 同一份列表里既有接收方的待处理文件，也有发送方自己没传完或对方还没下载的文件，
     * 客户端按 from_uid 是否等于自己区分。群文件按「我所在的群 + 我还没处理完」补进来。 */
    file_rec_t files[CCP_MAX_FILE_ITEMS];//待我接收的单聊文件
    file_rec_t sent[CCP_MAX_FILE_ITEMS];//我发出、还没结束的文件
    file_rec_t gfiles[CCP_MAX_FILE_ITEMS];//群文件里我还没处理完的
    int n = store_file_pending(c->user_id, files, CCP_MAX_FILE_ITEMS);
    int m = n < 0 ? -1 : store_file_outgoing(c->user_id, sent, CCP_MAX_FILE_ITEMS);
    int g = (n < 0 || m < 0) ? -1 : store_file_group_pending(c->user_id, gfiles,
                                                              CCP_MAX_FILE_ITEMS);
    if (n < 0 || m < 0 || g < 0) {
        send_result(c, CMD_FILE_PENDING_RESP, seq, RC_BUSY);
        return;
    }
    buf_t b;
    buf_init(&b);
    size_t pos;
    int ok = tlv_put_u16(&b, 0x01, RC_OK) == 0 &&
             tlv_put_list_hdr(&b, 0x02, &pos) == 0;
    for (int i = 0; ok && i < n; i++) ok = put_file_item_for(&b, &files[i], c->user_id) == 0;
    for (int i = 0; ok && i < g; i++) ok = put_file_item_for(&b, &gfiles[i], c->user_id) == 0;
    for (int i = 0; ok && i < m; i++) ok = put_file_item_for(&b, &sent[i], c->user_id) == 0;
    if (ok) ok = tlv_list_set_count(&b, pos, (uint16_t)(n + g + m)) == 0 &&
                 tlv_put_u64(&b, 0x03, now_ms()) == 0;
    if (!ok) send_error(c, seq, RC_BUSY, CMD_FILE_PENDING_REQ);
    else send_buf(c, CMD_FILE_PENDING_RESP, seq, &b);
    buf_free(&b);
}

/* ---------------- 心跳 ---------------- */

/* 功能：处理心跳请求 */
static void heartbeat(conn_t *c, uint32_t seq)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, now_ms());
    send_buf(c, CMD_HEARTBEAT_RESP, seq, &b);
    buf_free(&b);
}

/* ---------------- 协议帧分派 ---------------- */

/* 功能：协议帧总分发 */
static void handle_frame(conn_t *c, const ccp_header_t *h, const uint8_t *body)
{
    c->last_ms = now_ms();
    if (h->flag & (CCP_F_ENCRYPTED | CCP_F_FRAGMENT)) {
        send_error(c, h->seq, RC_VERSION_UNSUPPORT, h->cmd);
        return;
    }
    if (c->state != CS_AUTHED) {
        switch (h->cmd) {
        case CMD_REGISTER_REQ: on_register(c, h->seq, body, h->body_len); return;
        case CMD_SALT_REQ: on_salt(c, h->seq, body, h->body_len); return;
        case CMD_LOGIN_REQ: on_login(c, h->seq, body, h->body_len); return;
        case CMD_HEARTBEAT_REQ: heartbeat(c, h->seq); return;
        default: send_error(c, h->seq, RC_NOT_LOGIN, h->cmd); return;
        }
    }

    switch (h->cmd) {
    /* 已登录连接上再次登录：on_login 会回 RC_BUSY。不转交的话它会落到 default，
     * 对方收到的就是“协议版本不支持”，与实际情况不符。 */
    case CMD_LOGIN_REQ: on_login(c, h->seq, body, h->body_len); break;
    case CMD_LOGOUT_REQ: on_logout(c, h->seq); break;
    case CMD_HEARTBEAT_REQ: heartbeat(c, h->seq); break;
    case CMD_OFFLINE_SYNC_REQ: on_offline_sync(c, h->seq, body, h->body_len); break;
    case CMD_OFFLINE_ACK: on_offline_ack(c, body, h->body_len); break;
    case CMD_FRIEND_LIST_REQ: on_friend_list(c, h->seq, body, h->body_len); break;
    case CMD_FRIEND_ADD_REQ: on_friend_add(c, h->seq, body, h->body_len); break;
    case CMD_FRIEND_ADD_RESULT: on_friend_add_result(c, h->seq, body, h->body_len); break;
    case CMD_FRIEND_DEL_REQ: on_friend_del(c, h->seq, body, h->body_len); break;
    case CMD_FRIEND_ALIAS_SET_REQ: on_friend_alias(c, h->seq, body, h->body_len); break;
    case CMD_FRIEND_STATUS_REQ: on_friend_status(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_CREATE_REQ: on_group_create(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_RENAME_REQ: on_group_rename(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_DISBAND_REQ: on_group_disband(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_INVITE_REQ: on_group_invite(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_INVITE_RESULT: on_group_invite_result(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_KICK_REQ: on_group_kick(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_LEAVE_REQ: on_group_leave(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_LIST_REQ: on_group_list(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_INFO_REQ: on_group_info(c, h->seq, body, h->body_len); break;
    case CMD_P2P_CHAT_SEND: on_p2p_send(c, h->seq, body, h->body_len); break;
    case CMD_GROUP_CHAT_SEND: on_group_send(c, h->seq, body, h->body_len); break;
    case CMD_CHAT_RECV_ACK: on_offline_ack(c, body, h->body_len); break;
    case CMD_FILE_OFFER_REQ: on_file_offer(c, h->seq, body, h->body_len); break;
    case CMD_FILE_ACCEPT_REQ: on_file_accept(c, h->seq, body, h->body_len); break;
    case CMD_FILE_DATA: on_file_data(c, body, h->body_len); break;
    case CMD_FILE_DATA_ACK: on_file_data_ack(c, body, h->body_len); break;
    case CMD_FILE_COMPLETE: on_file_complete(c, h->seq, body, h->body_len); break;
    case CMD_FILE_ABORT: on_file_abort(c, body, h->body_len); break;
    case CMD_FILE_RESUME_REQ: on_file_resume(c, h->seq, body, h->body_len); break;
    case CMD_FILE_PENDING_REQ: on_file_pending(c, h->seq); break;
    default: send_error(c, h->seq, RC_VERSION_UNSUPPORT, h->cmd); break;
    }
}

/* ---------------- 连接槽管理与拒绝 ---------------- */

/* 功能：关闭并回收一个连接槽 */
static void close_slot(int i)
{
    download_clear_fd(g_conns[i].fd);
    drop_conn(&g_conns[i], "release", 1);
    conn_free(&g_conns[i]);
    g_conns[i] = g_conns[g_nconn - 1];
    g_nconn--;
}

/* 满员或套接字不可 select 时拒绝新连接。必须回一帧合法的 CCP ERROR：
 * 裸文本不是协议帧，客户端只会把它当成“非法帧”断开，无法知道是因为服务端忙。 */
static void reject_busy(sock_t fd)
{
    buf_t b;
    uint8_t frame[CCP_HDR_LEN + 64];
    ccp_header_t h;
    size_t total;
    buf_init(&b);
    if (tlv_put_u16(&b, 0x01, RC_BUSY) != 0 || tlv_put_u16(&b, 0x02, 0) != 0 ||
        tlv_put_str(&b, 0x03, "server busy") != 0 || b.len > sizeof(frame) - CCP_HDR_LEN) {
        buf_free(&b);
        return;
    }
    memset(&h, 0, sizeof(h));
    h.magic = CCP_MAGIC;
    h.version = CCP_VERSION;
    h.cmd = CMD_ERROR;
    h.body_len = (uint32_t)b.len;
    ccp_hdr_write(frame, &h);
    memcpy(frame + CCP_HDR_LEN, b.data, b.len);
    total = CCP_HDR_LEN + b.len;
    buf_free(&b);
    /* 套接字刚 accept，仍是阻塞模式，小帧一次就能发完 */
    send(fd, (const char *)frame, (int)total, 0);
}

/* ---------------- 过期文件清理 ---------------- */

/* 功能：清理过期文件与记录 */
static void expire_files(void)
{
    static file_rec_t files[CCP_MAX_FILE_ITEMS];
    uint64_t now = now_ms();
    int n = store_file_expired(now, files, CCP_MAX_FILE_ITEMS);
    for (int i = 0; i < n; i++)
        abort_file(&files[i], files[i].from_uid, FA_TIMEOUT, 1);
    n = store_file_garbage(now, files, CCP_MAX_FILE_ITEMS);
    for (int i = 0; i < n; i++) {
        remove(files[i].path);
        store_file_delete(files[i].file_id);
    }
    store_offline_purge(now, 500);
}

/* ---------------- 程序入口 ---------------- */

/* 功能：程序入口：初始化并进入 select 事件循环 */
int main(int argc, char **argv)
{
    int port = 9527;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--data") && i + 1 < argc)
            str_copy(g_data_dir, sizeof(g_data_dir), argv[++i]);
        else if (!strcmp(argv[i], "--quiet")) log_set_level(2);
        else if (!strcmp(argv[i], "--help")) {
            printf("用法: server [--port 9527] [--data data] [--quiet]\n");
            return 0;
        } else {
            fprintf(stderr, "未知参数: %s\n", argv[i]);
            return 2;
        }
    }
    if (port < 1 || port > 65535) {
        fprintf(stderr, "端口必须在 1-65535 之间\n");
        return 2;
    }
    int path_len = snprintf(g_file_dir, sizeof(g_file_dir), "%s/files", g_data_dir);
    if (path_len < 0 || (size_t)path_len >= sizeof(g_file_dir)) {
        fprintf(stderr, "缓存目录路径过长\n");
        return 2;
    }
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    console_utf8();
    if (net_init() != 0) {
        LOGE("网络初始化失败");
        return 1;
    }
    mkdir_one(g_data_dir);
    mkdir_one(g_file_dir);
    if (store_init(g_data_dir) != 0) {
        LOGE("MySQL 存储初始化失败");
        net_cleanup();
        return 1;
    }
    int lfd = tcp_listen("0.0.0.0", port);
    if (lfd < 0) {
        LOGE("监听失败，端口 %d 可能被占用", port);
        store_close();
        net_cleanup();
        return 1;
    }
    if (!socket_selectable((sock_t)lfd)) {
        LOGE("监听套接字不可用于 select");
        sock_close((sock_t)lfd);
        store_close();
        net_cleanup();
        return 1;
    }
    conn_set_nonblock((sock_t)lfd);
    LOGI("CCP v2 服务端已启动 端口=%d 缓存目录=%s 后端=%s",
         port, g_file_dir, store_backend_name());

    uint64_t last_tick = now_ms();
    for (;;) {
        fd_set rfds, wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_SET((sock_t)lfd, &rfds);
        sock_t maxfd = (sock_t)lfd;
        for (int i = 0; i < g_nconn; i++) {
            if (g_conns[i].fd == SOCK_INVALID) continue;
            if (!g_conns[i].closing) FD_SET(g_conns[i].fd, &rfds);
            if (g_conns[i].txlen > 0) FD_SET(g_conns[i].fd, &wfds);
            if (g_conns[i].fd > maxfd) maxfd = g_conns[i].fd;
        }
        struct timeval tv = {0, 200000};
        int nready = select((int)maxfd + 1, &rfds, &wfds, NULL, &tv);
        if (nready < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR) continue;
#else
            if (errno == EINTR) continue;
#endif
            break;
        }

        while (FD_ISSET((sock_t)lfd, &rfds)) {
            struct sockaddr_in peer;
            int plen = (int)sizeof(peer);
            sock_t cfd = accept((sock_t)lfd, (struct sockaddr *)&peer,
#ifdef _WIN32
                                &plen
#else
                                (socklen_t *)&plen
#endif
            );
            if (cfd == SOCK_INVALID) break;
            if (!socket_selectable(cfd) || g_nconn >= MAX_CONN) {
                reject_busy(cfd);
                sock_close(cfd);
            } else {
                conn_set_nonblock(cfd);
                download_clear_fd(cfd);
                conn_init(&g_conns[g_nconn], cfd);
                g_conns[g_nconn].ip = ntohl(peer.sin_addr.s_addr);
                g_nconn++;
            }
        }

        for (int i = 0; i < g_nconn;) {
            conn_t *c = &g_conns[i];
            if (c->fd == SOCK_INVALID || c->closed) { close_slot(i); continue; }
            if (c->closing) {// ① 处于优雅关闭状态
                if (c->txlen > 0 && FD_ISSET(c->fd, &wfds)) conn_flush(c); // ② 只要可写，就继续把 tx 往 socket 写
                if (c->closed || c->txlen == 0) close_slot(i);// ③ 真正关完：要么已标记关闭，要么 tx 已空
                else i++;
                continue;// ④ 跳过下面的读处理：closing 连接不再收新数据
            }
            if (FD_ISSET(c->fd, &wfds)) conn_flush(c);
            if (c->closed) { close_slot(i); continue; }
            if (!FD_ISSET(c->fd, &rfds)) { i++; continue; }
            int r = conn_recv(c);
            if (r == 0 || r == -1) { close_slot(i); continue; }
            for (;;) {
                ccp_header_t h;
                const uint8_t *body = NULL;
                int pr = conn_frame_peek(c, &h, &body);
                if (pr == 0) break;
                if (pr < 0) {
                    if (pr == -2) send_error(c, h.seq, RC_VERSION_UNSUPPORT, h.cmd);
                    drop_conn(c, "非法帧", 1);
                    break;
                }
                size_t total = CCP_HDR_LEN + h.body_len;
                handle_frame(c, &h, body);
                conn_frame_consume(c, total);
                if (c->closed || c->closing) break;
            }
            if (c->closed) { close_slot(i); continue; }
            i++;
        }

        uint64_t now = now_ms();
        if (now - last_tick >= 1000) {
            last_tick = now;
            expire_files();
            for (int i = g_nconn - 1; i >= 0; i--) {
                conn_t *c = &g_conns[i];
                if (c->fd != SOCK_INVALID && now - c->last_ms > HB_TIMEOUT_MS) {
                    LOGW("心跳超时 fd=%d user=%llu", (int)c->fd,
                         (unsigned long long)c->user_id);
                    close_slot(i);
                }
            }
        }
    }
    for (int i = g_nconn - 1; i >= 0; i--) close_slot(i);
    store_close();
    net_cleanup();
    return 0;
}
