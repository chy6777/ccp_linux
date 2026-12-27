#ifndef CCP_H
#define CCP_H

#include <stdint.h>
#include <stddef.h>

#define CCP_VERSION         0x02    /* 协议版本号，当前为 CCP v2 */
#define CCP_MAGIC           0x4350u /* 帧魔数，0x43='C'、0x50='P'，用于识别帧起始并快速丢弃错位数据 */
#define CCP_HDR_LEN         14      /* 固定帧头长度（字节）：magic(2)+version(1)+flag(1)+cmd(2)+seq(4)+body_len(4) */
#define CCP_MAX_BODY        (1024u * 1024u) /* 消息体（TLV 区）最大字节数，1 MiB，超长帧视为非法并拒绝 */
#define CCP_MAX_FRAG        60000u  /* 单个分片负载的最大字节数，参与分片重组时的上限 */
#define CCP_CHUNK_SIZE      CCP_MAX_FRAG /* 文件传输的分块大小，与分片上限一致，每块对应一次 CMD_FILE_DATA */
#define CCP_WINDOW_DEF      1       /* 默认滑动窗口大小（允许未确认的在途报文数） */
#define CCP_MAX_FILE_SIZE   (100ULL * 1024ULL * 1024ULL) /* 单个文件最大字节数，100 MiB，超出返回 RC_FILE_TOO_LARGE */
#define CCP_MAX_GROUP_SIZE  512     /* 单个群的成员数上限，也是建群/邀请名单的数组容量 */
#define CCP_MAX_FILE_ITEMS  64      /* 一次文件列表应答最多携带的条目数，超出则分页或拒绝 */

#define CCP_F_NEED_ACK      0x01u   /* 帧标志位：需要应答，接收方处理完成后须回 ACK */
#define CCP_F_ENCRYPTED     0x02u   /* 帧标志位：消息体已加密（本实现未启用，置位即拒绝） */
#define CCP_F_FRAGMENT      0x04u   /* 帧标志位：消息体为分片，需按分片规则重组 */

/* 命令字（cmd 字段）：按 0x0X__ 功能段划分，请求 / 应答 / 通知成对出现 */
enum {
    CMD_LOGIN_REQ = 0x0101,          /* 登录请求：账号、密码哈希、设备标识 */
    CMD_LOGIN_RESP = 0x0102,         /* 登录应答：返回 uid、会话密钥及重定向信息 */
    CMD_LOGOUT_REQ = 0x0103,         /* 登出请求：主动结束当前会话 */
    CMD_LOGOUT_RESP = 0x0104,        /* 登出应答：确认会话已结束 */
    CMD_HEARTBEAT_REQ = 0x0105,      /* 心跳请求：客户端定时保活 */
    CMD_HEARTBEAT_RESP = 0x0106,     /* 心跳应答：服务端回显，维持连接活性 */
    CMD_KICK_NOTIFY = 0x0107,        /* 被踢下线通知：他端登录或会话失效时推送 */
    CMD_REGISTER_REQ = 0x0108,       /* 注册请求：账号、昵称、密码哈希与盐 */
    CMD_REGISTER_RESP = 0x0109,      /* 注册应答：返回新账号的 uid */
    CMD_SALT_REQ = 0x010C,           /* 取登录盐请求：按账号查询密码盐 */
    CMD_SALT_RESP = 0x010D,          /* 取登录盐应答：返回该账号的 16 字节盐 */

    CMD_OFFLINE_SYNC_REQ = 0x0201,   /* 离线消息同步请求：游标 + 本次拉取条数 */
    CMD_OFFLINE_SYNC_RESP = 0x0202,  /* 离线消息同步应答：消息列表 + has_more 标志 */
    CMD_OFFLINE_ACK = 0x0203,        /* 离线消息确认：客户端已收到，服务端可删除该记录 */

    CMD_FRIEND_LIST_REQ = 0x0301,    /* 好友列表请求 */
    CMD_FRIEND_LIST_RESP = 0x0302,   /* 好友列表应答：好友条目列表（支持分页） */
    CMD_FRIEND_ADD_REQ = 0x0303,     /* 加好友请求：目标账号 + 附言 */
    CMD_FRIEND_ADD_RESP = 0x0304,    /* 加好友应答：返回申请单号 */
    CMD_FRIEND_ADD_NOTIFY = 0x0305,  /* 加好友申请通知：推送给被申请人 */
    CMD_FRIEND_ADD_RESULT = 0x0306,  /* 加好友处理结果：同意或拒绝该申请 */
    CMD_FRIEND_ADD_RESULT_RESP = 0x0310, /* 加好友处理结果应答：确认申请人已记录结果 */
    CMD_FRIEND_DEL_REQ = 0x0307,     /* 删好友请求：目标 uid */
    CMD_FRIEND_DEL_RESP = 0x0308,    /* 删好友应答 */
    CMD_FRIEND_ALIAS_SET_REQ = 0x0309, /* 设置好友备注请求：目标 uid + 新备注 */
    CMD_FRIEND_ALIAS_SET_RESP = 0x030A, /* 设置好友备注应答 */
    CMD_FRIEND_STATUS_NOTIFY = 0x030B, /* 好友在线状态变化通知：推送给其好友 */
    CMD_FRIEND_STATUS_REQ = 0x030C,  /* 查询好友在线状态请求 */
    CMD_FRIEND_STATUS_RESP = 0x030D, /* 查询好友在线状态应答 */

    CMD_GROUP_CREATE_REQ = 0x0401,   /* 建群请求：群名 + 初始成员 uid 列表 */
    CMD_GROUP_CREATE_RESP = 0x0402,  /* 建群应答：返回新建群的 gid */
    CMD_GROUP_RENAME_REQ = 0x0403,   /* 群改名请求：gid + 新群名 */
    CMD_GROUP_RENAME_RESP = 0x0404,  /* 群改名应答 */
    CMD_GROUP_DISBAND_REQ = 0x0405,  /* 解散群请求：仅群主可操作 */
    CMD_GROUP_DISBAND_RESP = 0x0406, /* 解散群应答 */
    CMD_GROUP_INVITE_REQ = 0x0407,   /* 邀请入群请求：gid + 被邀请人列表 + 附言 */
    CMD_GROUP_INVITE_RESP = 0x0408,  /* 邀请入群应答：返回生成的邀请单号 */
    CMD_GROUP_KICK_REQ = 0x0409,     /* 踢出群成员请求：gid + 目标成员列表 */
    CMD_GROUP_KICK_RESP = 0x040A,    /* 踢出群成员应答 */
    CMD_GROUP_LEAVE_REQ = 0x040B,    /* 退群请求：本人主动退出指定群 */
    CMD_GROUP_LEAVE_RESP = 0x040C,   /* 退群应答 */
    CMD_GROUP_LIST_REQ = 0x040D,     /* 我的群列表请求 */
    CMD_GROUP_LIST_RESP = 0x040E,    /* 我的群列表应答：群条目列表 */
    CMD_GROUP_INFO_REQ = 0x040F,     /* 群资料请求：群信息 + 成员列表 */
    CMD_GROUP_INFO_RESP = 0x0410,    /* 群资料应答：群信息 + 成员列表 + 我的角色 */
    CMD_GROUP_EVENT_NOTIFY = 0x0411, /* 群事件通知：加入/退出/踢人/改名/解散等 */
    CMD_GROUP_INVITE_NOTIFY = 0x0412, /* 入群邀请通知：推送给被邀请人 */
    CMD_GROUP_INVITE_RESULT = 0x0413, /* 入群邀请处理结果：同意或拒绝该邀请 */
    CMD_GROUP_INVITE_RESULT_RESP = 0x0414, /* 入群邀请处理结果应答：确认邀请人已记录结果 */

    CMD_P2P_CHAT_SEND = 0x0501,      /* 私聊发送请求：对方 uid + 消息正文 + client_msg_no */
    CMD_P2P_CHAT_ACK = 0x0502,       /* 私聊发送应答：返回服务端分配的 msg_id */
    CMD_CHAT_DELIVER = 0x0503,       /* 私聊消息投递：把消息推给在线的接收方 */
    CMD_CHAT_RECV_ACK = 0x0504,      /* 私聊消息接收确认：接收方已收到投递 */
    CMD_GROUP_CHAT_SEND = 0x0505,    /* 群聊发送请求：gid + 消息正文 + client_msg_no */
    CMD_GROUP_CHAT_ACK = 0x0506,     /* 群聊发送应答：返回服务端分配的 msg_id */
    CMD_GROUP_CHAT_DELIVER = 0x0507, /* 群聊消息投递：把消息推给各群成员 */

    CMD_FILE_OFFER_REQ = 0x0601,     /* 文件发送请求：文件名、大小、SHA-256 摘要、发送模式 */
    CMD_FILE_OFFER_RESP = 0x0602,    /* 文件发送应答：返回 file_id 及是否允许传输 */
    CMD_FILE_OFFER_NOTIFY = 0x0603,  /* 文件到达通知：推送给接收方，等待其接受或拒绝 */
    CMD_FILE_ACCEPT_REQ = 0x0604,    /* 文件接受请求：接收方接受或拒绝 */
    CMD_FILE_ACCEPT_RESP = 0x060B,   /* 文件接受应答：确认接受结果 */
    CMD_FILE_DATA = 0x0605,          /* 文件分片数据：offset + 分片内容 */
    CMD_FILE_DATA_ACK = 0x0606,      /* 文件分片应答：返回已确认的下一偏移 */
    CMD_FILE_COMPLETE = 0x0607,      /* 文件传输完成：携带摘要做完整性校验 */
    CMD_FILE_COMPLETE_RESP = 0x060C, /* 文件传输完成应答：返回校验结果 */
    CMD_FILE_ABORT = 0x0608,         /* 文件传输中止：任一方取消传输 */
    CMD_FILE_RESUME_REQ = 0x0609,    /* 断点续传请求：查询已上传/已下载偏移 */
    CMD_FILE_RESUME_RESP = 0x060A,   /* 断点续传应答：返回已确认的偏移 */
    CMD_FILE_PENDING_REQ = 0x0611,   /* 待处理文件列表请求：接收方尚未处理的文件 */
    CMD_FILE_PENDING_RESP = 0x0612,  /* 待处理文件列表应答：文件条目列表 */
    CMD_FILE_DOWNLOAD_DONE_NOTIFY = 0x0613, /* 下载完成通知：接收方已落盘，服务端可清理 */

    CMD_ERROR = 0x0701,              /* 通用错误应答：返回 rc 错误码与描述 */
    CMD_NOTICE = 0x0702              /* 系统通知：向客户端推送提示性文本 */
};

#define RC_OK                  0x0000 /* 成功 */
#define RC_BAD_PARAM           0x0001 /* 参数非法：TLV 缺失、长度不符或取值越界 */
#define RC_NO_USER             0x0002 /* 用户不存在：账号或 uid 查不到 */
#define RC_BAD_PASSWORD        0x0003 /* 密码错误：密码哈希与库中摘要不一致 */
#define RC_KICKED              0x0004 /* 已被踢下线：会话在其他端登录而失效 */
#define RC_NOT_LOGIN           0x0005 /* 未登录：该命令要求连接已完成认证 */
#define RC_NOT_FRIEND          0x0006 /* 非好友：单聊、建群或邀请关系不满足 */
#define RC_NO_PERMISSION       0x0007 /* 权限不足：操作者不是群主或管理员 */
#define RC_NO_GROUP            0x0008 /* 群不存在或已解散 */
#define RC_ALREADY_FRIEND      0x0009 /* 已经是好友，无需重复添加 */
#define RC_NO_FILE             0x000A /* 文件不存在或 file_id 无效 */
#define RC_DIGEST_MISMATCH     0x000B /* 摘要不匹配：SHA-256 与登记值不一致 */
#define RC_FILE_REJECTED       0x000C /* 接收方拒绝接收该文件 */
#define RC_BUSY                0x000D /* 服务端繁忙：资源不足或暂时无法处理 */
#define RC_VERSION_UNSUPPORT   0x000E /* 协议版本不支持：version 字段与本服务端不符 */
#define RC_RATE_LIMITED        0x000F /* 请求过于频繁，被限流 */
#define RC_ACCOUNT_EXISTS      0x0010 /* 账号已存在，注册冲突 */
#define RC_ACCOUNT_INVALID     0x0011 /* 账号格式非法或已被占用 */
#define RC_GROUP_MEMBER_INVALID 0x0012 /* 群成员非法：用户不存在或超出群容量 */
#define RC_FILE_NOT_READY      0x0013 /* 文件未就绪：上传未完成前不允许下载 */
#define RC_FILE_OFFSET         0x0014 /* 文件偏移不符：续传 offset 与库中记录不一致 */
#define RC_FILE_STORAGE        0x0015 /* 文件存储失败：磁盘或数据库写入出错 */
#define RC_FILE_TOO_LARGE      0x0016 /* 文件过大：超过 CCP_MAX_FILE_SIZE */

#define ST_OFFLINE   0x00 /* 在线状态：离线 */
#define ST_ONLINE    0x01 /* 在线状态：在线 */
#define ST_BUSY      0x02 /* 在线状态：忙碌 */
#define ST_AWAY      0x03 /* 在线状态：离开 */
#define ST_HIDDEN    0x04 /* 在线状态：隐身（对好友不可见） */

#define MT_TEXT      0x01 /* 消息类型：纯文本 */
#define MT_EMOJI     0x02 /* 消息类型：表情 */
#define MT_FILE_REF  0x03 /* 消息类型：文件引用 */
#define MT_IMAGE_REF 0x04 /* 消息类型：图片引用 */

#define CT_P2P       0x01 /* 会话类型：单聊（conv_id 为对方 uid） */
#define CT_GROUP     0x02 /* 会话类型：群聊（conv_id 为群 gid） */

#define ROLE_OWNER   0x00 /* 群成员角色：群主 */
#define ROLE_ADMIN    0x01 /* 群成员角色：管理员 */
#define ROLE_MEMBER   0x02 /* 群成员角色：普通成员 */

#define GE_JOIN      0x01 /* 群事件：成员加入 */
#define GE_LEAVE     0x02 /* 群事件：成员退出 */
#define GE_KICK      0x03 /* 群事件：成员被踢 */
#define GE_RENAME    0x04 /* 群事件：群名变更 */
#define GE_DISBAND   0x05 /* 群事件：群解散 */

#define FM_RELAY     0x01 /* 文件传输模式：服务器中转（当前实现的唯一模式） */
#define FS_UPLOADING 0x00 /* 文件状态：上传中 */
#define FS_READY     0x01 /* 文件状态：已就绪（上传完成，可下载） */
#define FS_DOWNLOADING 0x02 /* 文件状态：下载中 */
#define FS_COMPLETED 0x03 /* 文件状态：传输完成 */
#define FS_ABORTED   0x04 /* 文件状态：已中止 */

#define FD_UPLOAD   0x01 /* 文件方向：上传（发送方 → 服务端） */
#define FD_DOWNLOAD 0x02 /* 文件方向：下载（服务端 → 接收方） */

#define FA_USER     0x01 /* 文件失败原因：接收方用户拒绝 */
#define FA_DIGEST   0x02 /* 文件失败原因：摘要校验不通过 */
#define FA_STORAGE  0x03 /* 文件失败原因：服务端存储错误 */
#define FA_TIMEOUT  0x04 /* 文件失败原因：传输超时 */

#define FMS_OFFERED   0x00 /* 文件成员状态：已推送待接收（群文件已到达，成员尚未处理） */
#define FMS_ACCEPTED  0x01 /* 文件成员状态：已接受（成员开始/续传下载） */
#define FMS_DONE      0x02 /* 文件成员状态：已完成（成员下载完毕） */
#define FMS_REJECTED  0x03 /* 文件成员状态：已拒绝（成员拒绝接收） */

#define CS_INIT     0 /* 连接状态：未认证，仅允许登录/注册/取盐等命令 */
#define CS_AUTHED   1 /* 连接状态：已认证，会话有效 */
#define CS_CLOSED   2 /* 连接状态：已关闭，等待回收槽位 */

typedef struct {
    uint16_t magic;/* 帧魔数，固定 CCP_MAGIC(0x4350)，用于识别帧起始、快速丢弃错位数据*/
    uint8_t version;/* 协议版本号，当前为 CCP_VERSION=0x02*/
    uint8_t flag;/* 帧标志位：CCP_F_NEED_ACK=0x01 需应答，CCP_F_ENCRYPTED=0x02 加密，CCP_F_FRAGMENT=0x04 分片*/
    uint16_t cmd;/* 命令字，取值见 CMD_*（如 0x0101 登录请求、0x0501 私聊发送）*/
    uint32_t seq;/* 报文序列号，用于请求/应答配对及乱序、重传识别*/
    uint32_t body_len;/* 消息体字节数（不含本 14 字节固定头）*/
} ccp_header_t;

void ccp_hdr_write(uint8_t out[CCP_HDR_LEN], const ccp_header_t *h);
int ccp_hdr_parse(const uint8_t in[CCP_HDR_LEN], ccp_header_t *h);
const char *ccp_cmd_name(uint16_t cmd);
const char *ccp_rc_name(uint16_t rc);

#endif