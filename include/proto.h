#ifndef PROTO_H
#define PROTO_H

#include "tlv.h"
#include "net.h"

typedef struct {
    uint64_t msg_id;/* 消息 ID（服务器分配，对应 v2_message.msg_id）*/
    uint64_t from_uid;/* 发送者 user_id*/
    uint8_t msg_type;/* 消息类型：MT_TEXT=1 文本，MT_EMOJI=2 表情，MT_FILE_REF=3 文件引用，MT_IMAGE_REF=4 图片引用*/
    const uint8_t *content;/* 消息正文指针（序列化时按 content_len 写出，结构体不持有内存）*/
    uint16_t content_len;/* 正文实际字节数*/
    uint64_t send_time;/* 发送时间戳（毫秒）*/
    uint64_t conv_id;/* 会话 ID：单聊为对方 uid，群聊为群 gid*/
    uint8_t conv_type;/* 会话类型：CT_P2P=1 单聊，CT_GROUP=2 群聊*/
} msg_item_t;

typedef struct {
    uint64_t user_id;/* 好友的 user_id*/
    const char *account;/* 好友登录账号（只读字符串指针）*/
    const char *nickname;/* 好友昵称（只读字符串指针）*/
    const char *alias;/* 我对该好友的备注（只读字符串指针，可为空）*/
    uint8_t status;/* 好友在线状态：ST_OFFLINE/ST_ONLINE/ST_BUSY/ST_AWAY/ST_HIDDEN*/
    uint64_t last_online;/* 好友最近一次登录/在线时间戳（毫秒）*/
} friend_item_t;

typedef struct {
    uint64_t group_id;/* 群 ID*/
    const char *group_name;/* 群名称（只读字符串指针）*/
    uint16_t member_count;/* 群成员数*/
    uint8_t my_role;/* 我在该群中的角色：ROLE_OWNER=0 群主，ROLE_ADMIN=1 管理员，ROLE_MEMBER=2 普通成员*/
} group_item_t;

typedef struct {
    uint64_t user_id;/* 成员的 user_id*/
    const char *account;/* 成员登录账号（只读字符串指针）*/
    const char *nickname;/* 成员昵称（只读字符串指针）*/
    uint8_t role;/* 成员角色：ROLE_OWNER=0 群主，ROLE_ADMIN=1 管理员，ROLE_MEMBER=2 普通成员*/
    uint64_t join_time;/* 入群时间戳（毫秒）*/
} member_item_t;

int proto_put_msg_item(buf_t *b, const msg_item_t *m);
int proto_put_friend_item(buf_t *b, const friend_item_t *f);
int proto_put_group_item(buf_t *b, const group_item_t *g);
int proto_put_member_item(buf_t *b, const member_item_t *m);
int proto_send_result(conn_t *c, uint16_t cmd, uint32_t seq, uint16_t rc);
int proto_send_error(conn_t *c, uint32_t seq, uint16_t rc, uint16_t cmd, const char *desc);
int proto_send_notice(conn_t *c, uint32_t seq, uint8_t type, const char *content);

#endif
