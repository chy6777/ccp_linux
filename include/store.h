#ifndef STORE_H
#define STORE_H

#include <stdint.h>
#include <stddef.h>

/* 单条消息正文的最大字节数；对应列 VARBINARY(8192)，
 * 也是 chat_msg_t.content[] 的长度；协议侧 0x0501 消息体 */
#define MAX_CONTENT 8192
/* store_* 返回值约定：-1 = 存储层错误（调用方必须按失败处理，不能当"不存在"）；
 * 其余取值见各函数注释。 */
#define STORE_NOT_FOUND 2
/* 成员非法：目标用户不存在、成员数超 CCP_MAX_GROUP_SIZE、建群/邀请时人数为负或去重后为 0 等 */
#define STORE_INVALID_MEMBER 3
/* 权限不足：群操作者不是群主/管理员，或处理申请/邀请的人不是收件方本人 */
#define STORE_NO_PERMISSION 4
/* 幂等冲突：client_msg_no 重复但正文/会话字段不一致，说明客户端复用了序号却发了不同内容，消息未写入 */
#define STORE_IDEM_CONFLICT 5
/* 关系不满足：建群初始成员里有人的不是群主好友、接受入群邀请时邀请人已与操作者解除好友 */
#define STORE_NOT_FRIEND 6

/* v2_user 表的一行 */
typedef struct {
    uint64_t user_id;/* 主键 */
    char account[33];/* 登录账号 */
    char nickname[65];/* 昵称 */
    uint8_t salt[16];/* 防彩虹表、防「相同密码产生相同哈希」，盐不需要保密 */
    uint8_t digest[32];/* 哈希(密码 + 盐) */
    uint8_t status;/* 在线状态 */
    uint64_t last_login_ms;/* 最近一次登录成功的时间戳 */
    uint64_t created_ms;/* 注册时间戳 */
} user_rec_t;

/* ---- 好友列表的一行：不是 v2_friend 的原始行，而是 JOIN v2_user 后的视图 ---- */
typedef struct {
    uint64_t user_id;/* 好友 id */
    char account[33];/* 对端账号 */
    char nickname[65];/* 对端昵称 */
    char alias[65];/* 我对该好友的备注 */
    uint8_t status;/* 对端持久状态 */
    uint64_t last_online;/* 对端 u.last_login_ms */
} friend_rec_t;

/* ---- v2_group 表的一行（群档案；成员关系在另一张表 v2_group_member） ---- */
typedef struct {
    uint64_t group_id;/* 群 ID，主键（v2_group.group_id） */
    char name[65];/* 群名称，对应 group_name VARCHAR(64)，多留 1 字节存 '\0' */
    uint64_t owner_uid;/* 群主 user_id，外键指向 v2_user.user_id */
    uint32_t member_count;/* 当前成员数，群档案中的冗余计数（v2_group.member_count） */
    int deleted;/* 是否已解散：0=正常，1=已解散（解散后保留档案行） */
    uint64_t created_ms;/* 建群时间戳（毫秒） */
} group_rec_t;

/* ---- v2_friend_request 表的一行：一条加好友申请 ---- */
typedef struct {
    uint64_t request_id;/* 申请单号，主键，自增 */
    uint64_t from_uid;/* 发起人 user_id（申请人） */
    uint64_t to_uid;/* 接收人 user_id（被申请人） */
    char verify_msg[129];/* 申请附言，对应 verify_msg VARCHAR(128)，多留 1 字节存 '\0' */
    uint8_t state;/* 处理状态：0=待处理，1=已同意，2=已拒绝 */
    uint64_t created_ms;/* 申请创建时间戳（毫秒） */
} friend_req_t;

/* ---- v2_group_invite 的一行，并 JOIN v2_group / v2_user 后组装的视图 ---- */
typedef struct {
    uint64_t invite_id;/* 邀请单号，主键，自增（v2_group_invite.invite_id） */
    uint64_t group_id;/* 目标群 ID（v2_group_invite.group_id） */
    uint64_t from_uid;/* 邀请人 user_id（v2_group_invite.from_uid） */
    uint64_t to_uid;/* 被邀请人 user_id（v2_group_invite.to_uid） */
    char group_name[65];/* 群名称，JOIN v2_group.group_name，多留 1 字节存 '\0' */
    char from_account[33];/* 邀请人账号，JOIN v2_user.account，多留 1 字节存 '\0' */
    char from_nickname[65];/* 邀请人昵称，JOIN v2_user.nickname，多留 1 字节存 '\0' */
    char verify_msg[129];/* 邀请附言，对应 verify_msg VARCHAR(128)，多留 1 字节存 '\0' */
    uint8_t state;/* 处理状态：0=待处理，1=已同意，2=已拒绝 */
    uint64_t created_ms;/* 邀请创建时间戳（毫秒） */
} group_invite_t;

/* ---- v2_message 表的一行：一条聊天消息（单聊/群聊共用同一张表） ---- */
typedef struct {
    uint64_t msg_id;/* 消息 ID，主键，自增 */
    uint8_t conv_type;/* 会话类型：CT_P2P=1 单聊，CT_GROUP=2 群聊 */
    uint64_t conv_id;/* 会话 ID：单聊为对方 user_id，群聊为 group_id */
    uint64_t from_uid;/* 发送者 user_id */
    uint8_t msg_type;/* 消息类型：MT_TEXT=1 文本，MT_EMOJI=2 表情，MT_FILE_REF=3 文件引用，MT_IMAGE_REF=4 图片引用 */
    uint8_t content[MAX_CONTENT];/* 消息正文原始字节，对应 content VARBINARY(8192) */
    uint16_t content_len;/* 正文实际字节数（非表列，= 实际写入 content[] 的长度） */
    uint64_t client_msg_no;/* 客户端消息序号，用于去重/幂等（唯一键 uk_message_idem：(from_uid,client_msg_no)） */
    uint64_t send_ms;/* 发送时间戳（毫秒） */
} chat_msg_t;

/* ---- v2_file 表的一行：一次文件传输任务的记录 ---- */
typedef struct {
    uint64_t file_id;/* 文件任务 ID，主键，自增 */
    uint64_t from_uid;/* 发送方 user_id */
    uint64_t to_uid;/* 接收方 user_id；群文件为 0（库里是 NULL） */
    uint8_t conv_type;/* 会话类型：CT_P2P 单聊 / CT_GROUP 群聊 */
    uint64_t group_id;/* 群 ID；单聊为 0 */
    char name[256];/* 文件名，对应 file_name VARCHAR(255)，多留 1 字节存 '\0' */
    uint64_t size;/* 文件总字节数，对应 file_size */
    uint8_t digest[32];/* 文件 SHA-256 摘要，对应 file_digest BINARY(32) */
    uint8_t mode;/* 传输模式：FM_RELAY=1 服务器中转 */
    uint8_t state;/* 传输状态：FS_UPLOADING=0 上传中，FS_READY=1 就绪，FS_DOWNLOADING=2 下载中，FS_COMPLETED=3 已完成，FS_ABORTED=4 已中止 */
    uint64_t upload_offset;/* 已上传字节数（断点续传用，不超过 size） */
    uint64_t download_offset;/* 单聊已下载字节数（断点续传用）；群文件不使用，进度在 file_member_t */
    char path[512];/* 服务器存储路径，对应 storage_path VARCHAR(512) */
    uint64_t expire_ms;/* 过期时间戳（毫秒），传输中会被续期到 now+24h */
} file_rec_t;

/* 群文件在某个成员名下的接收记录，state 取 FMS_*（FMS_OFFERED/ACCEPTED/DONE/REJECTED） */
typedef struct {
    uint64_t file_id;/* 文件 ID，对应 file_rec_t.file_id（复合主键之一） */
    uint64_t user_id;/* 成员用户 ID（复合主键之一），(file_id,user_id) 唯一确定一条记录 */
    uint8_t state;/* 成员接收状态，取值见 FMS_* */
    uint64_t download_offset;/* 该成员已下载到的字节偏移（续传进度），不超过文件总大小 */
    uint64_t updated_ms;/* 记录最后更新时间戳（毫秒），改状态或进度时刷新 */
} file_member_t;

int store_init(const char *data_dir);
void store_close(void);
const char *store_backend_name(void);

int store_user_register(const char *account, const char *nick,
                        const uint8_t salt[16], const uint8_t digest[32],
                        uint64_t *out_uid);
int store_user_by_account(const char *account, user_rec_t *out);
int store_user_by_id(uint64_t uid, user_rec_t *out);
int store_user_set_status(uint64_t uid, uint8_t status);
int store_user_touch_login(uint64_t uid, uint64_t ms);
int store_session_create(uint64_t uid, const uint8_t session_id[32],
                         const char *device, uint64_t expire_ms);
int store_session_delete(const uint8_t session_id[32]);

int store_friend_exists(uint64_t a, uint64_t b);
int store_friend_add(uint64_t a, uint64_t b);
int store_friend_del(uint64_t a, uint64_t b);
int store_friend_set_alias(uint64_t a, uint64_t b, const char *alias);
int store_friend_list(uint64_t uid, friend_rec_t *arr, int cap);
int store_friend_peers(uint64_t uid, uint64_t *arr, int cap);
/* 0=新建；1=同一对用户已有待处理申请，*out_rid 为已有申请号（内容不覆盖） */
int store_req_create(uint64_t from, uint64_t to, const char *verify, uint64_t *out_rid);
int store_req_get(uint64_t rid, friend_req_t *out);
int store_req_pending(uint64_t uid, friend_req_t *arr, int cap);
int store_friend_accept(uint64_t rid, uint64_t uid);
int store_friend_reject(uint64_t rid, uint64_t uid);

/* 初始成员必须全部是群主的好友，否则整笔建群回滚并返回 STORE_NOT_FRIEND */
int store_group_create(const char *name, uint64_t owner,
                       const uint64_t *members, int member_count,
                       uint64_t *out_gid, uint64_t *notify, int notify_cap,
                       int *notify_count);
int store_group_rename(uint64_t gid, uint64_t op, const char *name,
                       uint64_t *notify, int notify_cap, int *notify_count);
int store_group_disband(uint64_t gid, uint64_t op,
                        uint64_t *notify, int notify_cap, int *notify_count);
/* 只生成"待本人同意"的邀请，不写 v2_group_member：
 * 0=已生成 out_count 条待同意邀请（新建 + 复用同群同人的未处理邀请）；
 * 1=邀请对象全部已在群内，未产生邀请；
 * STORE_NOT_FRIEND=有人不是群主好友；STORE_INVALID_MEMBER=用户不存在或超出群容量；
 * STORE_NO_PERMISSION=操作者非群主/管理员；STORE_NOT_FOUND=群不存在或已解散 */
int store_group_invite_create(uint64_t gid, uint64_t op, const uint64_t *members,
                              int member_count, const char *verify,
                              group_invite_t *out, int out_cap, int *out_count);
int store_group_invite_pending(uint64_t uid, group_invite_t *arr, int cap);
/* 0=已入群，out 回填该邀请的关键字段；1=邀请已处理或人已在群内（幂等）；
 * 邀请挂起期间被群主删除好友时返回 STORE_NOT_FRIEND，且不会写入成员表 */
int store_group_invite_accept(uint64_t invite_id, uint64_t uid, group_invite_t *out,
                              uint64_t *notify, int notify_cap, int *notify_count);
/* 0=已拒绝，out 回填该邀请的关键字段；1=该邀请已被处理 */
int store_group_invite_reject(uint64_t invite_id, uint64_t uid, group_invite_t *out);
int store_group_kick(uint64_t gid, uint64_t op,
                     const uint64_t *targets, int target_count,
                     uint64_t *notify, int notify_cap, int *notify_count);
int store_group_leave(uint64_t gid, uint64_t uid,
                      uint64_t *notify, int notify_cap, int *notify_count);
int store_group_get(uint64_t gid, group_rec_t *out);
int store_group_member_role(uint64_t gid, uint64_t uid);
int store_group_members(uint64_t gid, uint64_t *arr, int cap);
int store_group_list_of(uint64_t uid, group_rec_t *arr, int cap);

/* 0=已投递新消息；1=client_msg_no 重复且内容一致（幂等重发，*m->msg_id 为旧消息）；
 * STORE_IDEM_CONFLICT=client_msg_no 重复但内容不一致，未写入任何数据 */
int store_msg_deliver(chat_msg_t *m, const uint64_t *recipients, int recipient_count);
int store_msg_by_client_no(uint64_t from, uint64_t client_msg_no, uint64_t *out_msg_id);
int store_msg_get(uint64_t msg_id, chat_msg_t *out);
/* 只返回未过期的离线消息 */
int store_offline_fetch(uint64_t uid, uint64_t after, int limit,
                        chat_msg_t *arr, int cap, int *has_more);
/* 0=已删除；STORE_NOT_FOUND=该用户名下没有这条离线记录 */
int store_offline_ack(uint64_t uid, uint64_t msg_id);
int store_offline_count(uint64_t uid, uint64_t *out_count);
int store_offline_purge(uint64_t now_ms, int limit);

int store_file_create(file_rec_t *f);
int store_file_get(uint64_t fid, file_rec_t *out);
/* 进度更新会同时把 expire_ms 续期到 now+24h，传输中的文件不会中途过期 */
int store_file_set_upload(uint64_t fid, uint64_t offset, uint8_t state);
int store_file_set_download(uint64_t fid, uint64_t offset, uint8_t state);
int store_file_set_state(uint64_t fid, uint8_t state);
/* 接收方视角、未过期且未结束的文件 */
int store_file_pending(uint64_t uid, file_rec_t *arr, int cap);
/* 发送方视角、未过期且未结束（上传中/就绪/下载中）的文件，发送方重新登录后据此续传 */
int store_file_outgoing(uint64_t uid, file_rec_t *arr, int cap);
int store_file_pending_count(uint64_t uid, uint64_t *out_count);
/* 已过期、仍未结束（上传中/就绪/下载中）的文件，需要通知双方并清理磁盘文件 */
int store_file_expired(uint64_t now_ms, file_rec_t *arr, int cap);
/* 已结束（完成/中止）且过了保留期的文件记录，只剩数据库行可删 */
int store_file_garbage(uint64_t now_ms, file_rec_t *arr, int cap);
/* 只删除已结束的记录：0=删除；STORE_NOT_FOUND=不存在或仍未结束 */
int store_file_delete(uint64_t fid);

/* ---- 群文件：成员维度 ---- */
/* 1=查到；0=该成员还没有记录；-1=存储层错误 */
int store_file_member_get(uint64_t fid, uint64_t uid, file_member_t *out);
/* 不存在则插入：只改状态，保留已有下载进度 */
int store_file_member_set_state(uint64_t fid, uint64_t uid, uint8_t state);
/* 不存在则插入：同时写下载进度与状态；offset 不得超过文件大小 */
int store_file_member_set_offset(uint64_t fid, uint64_t uid, uint64_t offset, uint8_t state);
/* 群里除发送方之外、还没有处理完（无记录或 state IN (0,1)）的成员数；0 表示这份群文件可以收尾 */
int store_file_member_unfinished(uint64_t fid, uint64_t gid, uint64_t from_uid,
                                 uint64_t *out_count);
/* 群成员视角：我所在群、还没处理完（无记录或 state IN (0,1)）的群文件 */
int store_file_group_pending(uint64_t uid, file_rec_t *arr, int cap);
/* 某个群当前未结束（上传中/就绪）的群文件数，用于限制单个群的并发文件数 */
int store_file_group_active_count(uint64_t gid, uint64_t *out_count);

#endif
