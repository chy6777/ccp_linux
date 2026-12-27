#include "proto.h"
#include "ccp.h"

/* 把一条消息条目序列化为 TLV 元素(各字段依次使用 0x01~0x07 标签) */
int proto_put_msg_item(buf_t *b, const msg_item_t *m)
{
    size_t lp;
    if (tlv_elem_begin(b, &lp) != 0) return -1;
    if (tlv_put_u64(b, 0x01, m->msg_id) != 0 ||
        tlv_put_u8(b, 0x02, m->conv_type) != 0 ||
        tlv_put_u64(b, 0x03, m->conv_id) != 0 ||
        tlv_put_u64(b, 0x04, m->from_uid) != 0 ||
        tlv_put_u8(b, 0x05, m->msg_type) != 0 ||
        tlv_put_bytes(b, 0x06, m->content, m->content_len) != 0 ||
        tlv_put_u64(b, 0x07, m->send_time) != 0) return -1;
    return tlv_elem_end(b, lp);
}

/* 把好友条目序列化为 TLV(账号、昵称、备注、状态、最近在线) */
int proto_put_friend_item(buf_t *b, const friend_item_t *f)
{
    if (tlv_put_u64(b, 0x01, f->user_id) != 0 ||
        tlv_put_str(b, 0x02, f->account) != 0 ||
        tlv_put_str(b, 0x03, f->nickname) != 0 ||
        tlv_put_str(b, 0x04, f->alias) != 0 ||
        tlv_put_u8(b, 0x05, f->status) != 0 ||
        tlv_put_u64(b, 0x06, f->last_online) != 0) return -1;
    return 0;
}

/* 把群条目序列化为 TLV(群名、成员数、我的角色) */
int proto_put_group_item(buf_t *b, const group_item_t *g)
{
    if (tlv_put_u64(b, 0x01, g->group_id) != 0 ||
        tlv_put_str(b, 0x02, g->group_name) != 0 ||
        tlv_put_u16(b, 0x03, g->member_count) != 0 ||
        tlv_put_u8(b, 0x04, g->my_role) != 0) return -1;
    return 0;
}

/* 把群成员条目序列化为 TLV(账号、昵称、角色、入群时间) */
int proto_put_member_item(buf_t *b, const member_item_t *m)
{
    if (tlv_put_u64(b, 0x01, m->user_id) != 0 ||
        tlv_put_str(b, 0x02, m->account) != 0 ||
        tlv_put_str(b, 0x03, m->nickname) != 0 ||
        tlv_put_u8(b, 0x04, m->role) != 0 ||
        tlv_put_u64(b, 0x05, m->join_time) != 0) return -1;
    return 0;
}

/* 发送通用结果应答：消息体只含 rc，使用指定 cmd 发出 */
int proto_send_result(conn_t *c, uint16_t cmd, uint32_t seq, uint16_t rc)
{
    buf_t b;
    buf_init(&b);
    if (tlv_put_u16(&b, 0x01, rc) != 0) { buf_free(&b); return -1; }
    int r = conn_send_buf(c, cmd, seq, 0, &b);
    buf_free(&b);
    return r;
}

/* 发送 CMD_ERROR 错误应答：携带 rc、原命令号与描述文本 */
int proto_send_error(conn_t *c, uint32_t seq, uint16_t rc, uint16_t cmd, const char *desc)
{
    buf_t b;
    buf_init(&b);
    if (tlv_put_u16(&b, 0x01, rc) != 0 ||
        tlv_put_u16(&b, 0x02, cmd) != 0 ||
        tlv_put_str(&b, 0x03, desc ? desc : "") != 0) {
        buf_free(&b);
        return -1;
    }
    int r = conn_send_buf(c, CMD_ERROR, seq, 0, &b);
    buf_free(&b);
    return r;
}

/* 发送 CMD_NOTICE 系统通知：携带通知类型与内容 */
int proto_send_notice(conn_t *c, uint32_t seq, uint8_t type, const char *content)
{
    buf_t b;
    buf_init(&b);
    if (tlv_put_u8(&b, 0x01, type) != 0 ||
        tlv_put_str(&b, 0x02, content ? content : "") != 0) {
        buf_free(&b);
        return -1;
    }
    int r = conn_send_buf(c, CMD_NOTICE, seq, 0, &b);
    buf_free(&b);
    return r;
}
