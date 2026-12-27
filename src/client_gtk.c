/* CCP v2 Linux 图形客户端（GTK3）
 *
 * 与 src/gui_client.c 的区别只在界面层：GTK3 取代 Win32，全部文本按 UTF-8 char*
 * 流转（gui_client.c 走 wchar_t/UTF-16），因此无法机械转换，重写更短也更稳。
 * 传输仍复用 src/net.c 的 conn_* 原语；线程模型为「GTK 主线程 + 一个 socket 工作线程」，
 * 两者用 GAsyncQueue 交换帧，界面只在主线程更新。 */

#include <gtk/gtk.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>
#include <time.h>
#include <sys/stat.h>

#include "ccp.h"
#include "net.h"
#include "tlv.h"
#include "util.h"

#define MAX_FRIENDS  512    /* 好友表 g_friends 的槽位容量上限 */
#define MAX_GROUPS   128    /* 群组表 g_groups 的槽位容量上限 */
#define MAX_SESSIONS (MAX_FRIENDS + MAX_GROUPS + 1) /* 会话表容量：好友私聊 + 群聊 + 1 个系统消息会话 */
#define NICK_CAP     64     /* 昵称/群名/备注字段的最大字节数（含结尾 '\0'） */
#define MAX_NICK_CACHE 4096 /* 非好友群成员昵称缓存上限（按 uid 索引） */
#define MAX_BG_INFO_REQ 256 /* 后台群资料（昵称）请求在途槽位上限 */
#define BG_INFO_TIMEOUT_MS  15000ULL /* 后台群资料请求超时毫秒数 */
#define BG_INFO_COOLDOWN_MS 10000ULL /* 同一群两轮后台昵称拉取的最小间隔 */
#define DEVICE_NAME  "gtk-linux" /* 登录时上报的设备标识，供服务端做多端/顶号判断 */
#define OFFLINE_BATCH 50    /* 每次拉取离线消息的条数（0x0201 分页批量） */

enum { SS_LOG, SS_FRIEND, SS_GROUP }; /* 会话类型（session_t.kind）：SS_LOG=系统消息, SS_FRIEND=私聊, SS_GROUP=群聊 */

typedef enum { EV_STATUS, EV_FRAME, EV_LINK, EV_IO } ev_type_t; /* 主线程事件类型：EV_STATUS=状态文本, EV_FRAME=协议帧, EV_LINK=链路变化, EV_IO=文件 IO 完成 */

typedef struct {
    ev_type_t t;        /* 事件类型，决定下面哪些字段有效 */
    uint16_t cmd;       /* 帧命令字（EV_FRAME），如 CMD_LOGIN_RESP */
    uint32_t seq;       /* 帧序号（EV_FRAME），与请求 seq 对应 */
    uint8_t *body;      /* 帧消息体/TLV 区或 IO 结果数据，堆分配，由 drain_events 统一释放 */
    size_t blen;        /* body 的有效字节数 */
    char text[256];     /* 状态栏文本（EV_STATUS），UTF-8 */
    int up;             /* 链路方向（EV_LINK）：1=已连接，0=已断开 */
    int io_kind;        /* IO 任务类型（EV_IO）：IO_HASH/IO_READ/IO_WRITE */
    int io_index;       /* 对应的 g_files 槽位下标 */
    uint64_t io_fid;    /* 对应的文件 file_id */
    uint64_t io_a;      /* IO 结果附加量：哈希=实际字节数，读=读到的长度，写=写入后的偏移 */
    int io_ok;          /* IO 是否成功：非 0 成功，0 失败 */
    size_t io_dlen;     /* 结果数据长度（读操作返回的字节数） */
} ev_t;

typedef struct {
    uint16_t cmd;       /* 待发送帧的命令字 */
    uint32_t seq;       /* 待发送帧的序号（next_seq 分配） */
    buf_t body;         /* 待发送的 TLV 消息体，堆分配，发送后释放 */
} out_t;

typedef struct {
    int used;           /* 槽位是否占用：1=有效好友，0=空闲 */
    uint64_t uid;       /* 用户唯一 ID（服务端分配） */
    char account[33];   /* 账号（4-32 位，含结尾 '\0'） */
    char nickname[NICK_CAP]; /* 昵称快照 */
    char alias[NICK_CAP];    /* 我给他设的备注名（空串表示未设置） */
    uint8_t status;     /* 在线状态：ST_ONLINE/ST_BUSY/ST_AWAY/ST_HIDDEN/ST_OFFLINE */
    uint64_t last_online; /* 最近一次在线时间戳（毫秒），离线时用于显示「最后在线」 */
} friend_t;

typedef struct {
    int used;           /* 槽位是否占用：1=有效群组，0=空闲 */
    uint64_t gid;       /* 群唯一 ID（服务端分配） */
    char name[NICK_CAP]; /* 群名 */
    uint16_t members;   /* 群成员人数 */
    uint8_t role;       /* 我在该群的角色：ROLE_OWNER/ROLE_ADMIN/普通成员 */
    int nicks_loaded;   /* 本群成员昵称是否已后台全量拉取过：1=是 */
    uint64_t nicks_req_ms; /* 最近一次发起后台昵称拉取的时间戳（冷却用） */
} group_t;

typedef struct {
    uint64_t uid;       /* 成员用户 ID */
    char account[33];   /* 成员账号 */
    char nickname[NICK_CAP]; /* 成员昵称 */
    uint8_t role;       /* 成员在该群的角色：ROLE_OWNER/ROLE_ADMIN/普通成员 */
} member_t;

typedef struct {
    uint64_t uid;       /* 用户 ID */
    char account[33];   /* 账号（昵称缺失时兜底） */
    char nickname[NICK_CAP]; /* 昵称（群成员资料里学到） */
} nick_cache_t;

typedef struct {
    uint32_t seq;       /* 后台请求占用的 seq，0 表示空闲槽 */
    uint64_t gid;       /* 目标群 gid */
    uint32_t offset;    /* 本次请求的页偏移（防止服务端游标不动导致死循环） */
    uint64_t sent_ms;   /* 发出时间（毫秒），超时回收槽位 */
} bg_info_req_t;

typedef struct {
    guint64 from_uid;   /* 发送者 uid（0 表示系统消息） */
    int offline;        /* 是否离线补投的消息：1=是 */
    char *body;         /* 消息正文（堆分配，随会话一起释放） */
    int self;           /* 是否本人发出：1=是 */
    int sys;            /* 是否系统提示行：1=是（无发送者抬头） */
    uint64_t ms;   /* 这条消息自己的时间，渲染时不再取系统当前时间 */
} line_t;

typedef struct {
    int used;           /* 槽位是否占用：1=有效会话，0=空闲 */
    int kind;           /* 会话类型：SS_LOG/SS_FRIEND/SS_GROUP */
    uint64_t key;       /* 会话键：好友=uid，群=gid，系统消息=0 */
    char title[128];    /* 会话标题（好友显示名或「群聊 · 群名」） */
    GPtrArray *lines;   /* 聊天记录数组（GPtrArray<line_t*>，最多保留 800 条） */
    guint unread;       /* 未读消息计数，进入该会话后清零 */
} session_t;

enum { FC_BADGE, FC_NICK, FC_ALIAS, FC_STATUS, FC_UID, N_FRIEND_COLS }; /* 好友表列：账号(含未读角标)/昵称/备注/状态/uid(隐藏,仅回查)/列数 */
enum { GC_NAME, GC_MEMBERS, GC_ROLE, GC_GID, N_GROUP_COLS };           /* 群组表列：群名(含未读角标)/人数/角色/gid(隐藏,仅回查)/列数 */

/* 把在线状态码翻译成中文文案（未知值一律按「离线」处理） */
static const char *status_name(uint8_t s)
{
    switch (s) {
    case ST_ONLINE: return "在线";
    case ST_BUSY:   return "忙碌";
    case ST_AWAY:   return "离开";
    case ST_HIDDEN: return "隐身";
    default:        return "离线";
    }
}

/* 把群成员角色码翻译成中文文案（未知值一律按「成员」处理） */
static const char *role_name(uint8_t r)
{
    switch (r) {
    case ROLE_OWNER:  return "群主";
    case ROLE_ADMIN:  return "管理员";
    default:          return "成员";
    }
}

/* ---------------- 全局状态 ---------------- */

static GtkWidget *g_win;    /* 主窗口 */
static GtkWidget *g_host, *g_port, *g_acc, *g_pass, *g_nick; /* 工具条输入框：主机/端口/账号/密码/昵称 */
static GtkWidget *g_btn_conn, *g_btn_reg, *g_btn_login, *g_btn_logout; /* 连接/注册/登录/登出按钮 */
static GtkWidget *g_profile, *g_status, *g_logview, *g_conv_title, *g_input; /* 登录信息标签/状态栏/聊天视图/会话标题/消息输入框 */
static GtkWidget *g_friend_view, *g_group_view; /* 好友列表、群组列表控件 */
static GtkWidget *g_left;   /* 左侧边栏：好友/群组列表和它们的操作按钮都在里面 */
static GtkWidget *g_btn_addf, *g_btn_delf, *g_btn_alias, *g_btn_refresh; /* 好友操作按钮：添加/删除/备注/刷新列表 */
static GtkWidget *g_btn_gnew, *g_btn_grename, *g_btn_ginvite, *g_btn_gmember; /* 群操作按钮：新建/改名/邀请/成员 */
static GtkWidget *g_btn_gleave, *g_btn_gdisband; /* 群操作按钮：退出/解散 */
static GtkWidget *g_btn_file, *g_btn_pending; /* 发送文件、待处理文件按钮 */
static GtkWidget *g_btn_syslog; /* 系统消息入口按钮 */
static GtkWidget *g_xfer_view;  /* 文件传输列表控件 */
static GtkListStore *g_xfer_store; /* 文件传输列表数据模型 */
static GtkWidget *g_member_dlg, *g_member_view; /* 群成员对话框及其列表控件 */
static GtkListStore *g_member_store; /* 群成员列表数据模型 */
static GtkWidget *g_btn_send;   /* 发送按钮 */
static GtkListStore *g_friend_store, *g_group_store; /* 好友/群组列表数据模型 */

static char g_host_text[64] = "127.0.0.1"; /* 目标服务器地址，工作线程连接时读取（受 g_link_mtx 保护） */
static int g_port_num = 9527;   /* 目标服务端口，默认 9527 */
static char g_login_account[33]; /* 登录/注册时暂存的账号（读自输入框） */
static char g_login_password[128]; /* 登录/注册时暂存的密码（读自输入框） */

static friend_t g_friends[MAX_FRIENDS]; /* 好友表，used 标记槽位，容量 MAX_FRIENDS */
static group_t g_groups[MAX_GROUPS];    /* 群组表，used 标记槽位，容量 MAX_GROUPS */
static member_t g_members[CCP_MAX_GROUP_SIZE]; /* 正在查看的群成员缓存（分页累积） */
static nick_cache_t g_nick_cache[MAX_NICK_CACHE]; /* 非好友群成员昵称缓存 */
static int g_nick_cache_n;      /* g_nick_cache 已使用的槽位数 */
static bg_info_req_t g_bg_info_reqs[MAX_BG_INFO_REQ]; /* 后台拉取群资料的在途请求表 */
static int g_nmembers;          /* g_members 中已加载的成员数 */
static uint64_t g_members_gid;  /* 当前成员列表所属群 gid */
static uint32_t g_members_next; /* 成员分页游标（下一页起始位置） */
static int g_members_more;      /* 成员是否还有下一页：1=有 */
static session_t g_sessions[MAX_SESSIONS]; /* 会话表（系统消息+好友+群聊），容量 MAX_SESSIONS */
static int g_cur_session;       /* 当前显示的会话下标（索引进 g_sessions） */

static uint64_t g_uid;          /* 登录后本用户 uid（0=未登录） */
static char g_account[33];      /* 登录后本用户账号 */
static char g_nickname[NICK_CAP]; /* 登录后本用户昵称 */
static uint8_t g_skey[32];      /* 会话密钥，登录时由服务端下发，用于消息加密与定位 */
static uint8_t g_salt[16];      /* 登录盐，取盐应答返回的 16 字节 */
static int g_salt_len;          /* 盐的实际长度（字节） */
static int g_waiting_login;     /* 是否已发出登录请求、正等待应答：1=等待中 */
static uint64_t g_client_msg_no = 1; /* 客户端消息序号，服务端按 (from_uid,client_msg_no) 去重 */
static uint64_t g_offline_cursor; /* 离线消息同步游标（上次拉取到的位置） */
static char g_auto_send_acct[33]; /* 无人值守脚本：自动发送的目标好友账号 */
static char g_auto_send_text[256]; /* 无人值守脚本：自动发送的消息内容 */

/* 无人值守取证脚本：--do 建群:名称|账号,… 按顺序执行群组操作，缺 gid 的下一步会等列表到位 */
enum { AA_CREATE, AA_RENAME, AA_INVITE, AA_GSEND, AA_INFO, AA_KICK, AA_LEAVE, AA_DISBAND,
       AA_SEND, AA_GFILE, AA_ADDF, AA_REG }; /* 脚本动作：建群/改名/邀请/群发/群资料/踢人/退群/解散/发消息/发群文件/加好友/注册 */
typedef struct {
    int kind;           /* 动作类型（AA_*） */
    char a[72];         /* 第一参数：账号/群名/消息内容等 */
    char b[512];   /* 第二参数：群成员账号列表／文件绝对路径都可能比 176 长 */
} act_t;
static act_t g_acts[16]; /* 脚本动作表，容量 16 */
static int g_nacts;         /* 已登记的动作数 */
static int g_act_cur;       /* 当前执行到第几个动作（下标） */
static int g_act_retry;     /* 当前动作的重试计数 */
static int g_auto_accept_invite; /* 是否自动同意入群邀请（脚本模式）：1=自动同意 */
static int g_no_login;   /* 只连接不登录，用于取证未鉴权分支（注册、受限命令） */

/* ---- 0x06xx 文件中转 ----
 * 一次传输 = 一个 file_t 槽。owner 侧（outgoing=1）走 offer→accept→分块上传→complete，
 * 接收侧（outgoing=0）走 offer_notify→accept→resume→收块写盘→ACK→服务端 complete。
 * 服务端的 0x0605/0x0606/0x060B/0x060C 用 next_seq() 发，请求方不能靠 seq 配对，
 * 只能按 file_id + 本端角色认领，所以每条记录都留 fid 做主键。 */
#define MAX_FILES   16      /* 同时在册的文件传输槽位上限 */
#define FCHUNK      CCP_CHUNK_SIZE /* 每块文件数据大小，与协议分片上限一致 */
/* XFER_* 是本端进度状态机；服务端记录里的 FS_* 是协议状态位（ccp.h），两者不能混用 */
enum { XFER_WAIT, XFER_OFFERING, XFER_TOUPLOAD, XFER_UPLOADING, XFER_SENTDONE,
       XFER_ACCEPTED, XFER_DOWNLOADING, XFER_VERIFY, XFER_DONE, XFER_DEAD };
       /* 本端传输进度：等待/提交中/待上传/上传中/发送完成；已同意/下载中/校验中/完成/失败终止 */

typedef struct {
    int used;           /* 槽位是否占用：1=有效传输，0=空闲 */
    uint64_t fid;       /* 服务端分配的文件 ID（主键，收发双方按它认领记录） */
    int outgoing;       /* 本端角色：1=发送方(owner)，0=接收方 */
    uint64_t peer;          /* 单聊：对方 uid；群文件：发送方 uid */
    uint8_t conv_type;      /* CT_P2P / CT_GROUP */
    uint64_t gid;           /* 群文件所属群 */
    uint8_t member_state;   /* 群文件：我在这个文件上的接收状态 FMS_* */
    char name[256];     /* 文件名（不含路径） */
    char path[512];     /* 本地绝对路径（发送=源文件，接收=落盘目标） */
    uint64_t size;      /* 文件总字节数 */
    uint8_t digest[32]; /* 文件 SHA-256 摘要（32 字节） */
    uint64_t offset;    /* 当前已确认的传输偏移（断点续传起点） */
    uint8_t state;      /* 服务端记录状态位 FS_*（协议状态） */
    int stage;          /* 本端进度状态机 XFER_* */
    int paused;         /* 是否暂停：1=已确认当前块但不再确认后续块 */
    int in_flight;      /* 是否有分块请求在途：1=已发未回 */
    uint64_t last_move; /* 最近一次进度变化时间戳（毫秒），用于超时判断 */
} file_t;
static file_t g_files[MAX_FILES]; /* 文件传输槽位表，容量 MAX_FILES */
static char g_recv_dir[512];      /* 接收文件强制目录（--recv-dir），优先于默认目录 */
static char g_last_dir[512];   /* 接收文件默认落到这个目录：--recv-dir > 上次目录 > ~/Downloads */
static int g_auto_accept_file;    /* 是否自动接收文件（脚本模式）：1=自动接收 */
static int g_stop_chunks;         /* 收满 N 块后断线用于测试续传：0=不停 */

enum { IO_HASH, IO_READ, IO_WRITE }; /* 工作线程 IO 任务类型：HASH=算摘要, READ=读块, WRITE=写块 */

typedef struct {
    int kind;           /* 任务类型（IO_HASH/IO_READ/IO_WRITE） */
    int index;          /* 对应的 g_files 槽位下标 */
    uint64_t fid;       /* 对应的文件 file_id */
    char path[512];     /* 目标文件路径 */
    uint64_t offset;    /* 读写起始偏移 */
    uint64_t want;      /* 期望读/哈希的字节数（读块长度或文件总长） */
    uint8_t *data;      /* 待写数据（读/哈希任务为空） */
    size_t dlen;        /* 待写数据长度 */
} iojob_t;

static GAsyncQueue *g_ioq; /* 主线程→工作线程的文件 IO 任务队列 */

static volatile int g_running = 1; /* 工作线程运行标志：0=请求退出 */
static volatile int g_want_link;   /* 期望链路状态：1=要连接，0=要断开 */
static volatile int g_connected;   /* 实际链路状态：1=TCP 已连接 */
static volatile int g_authed;      /* 是否已登录认证：1=已登录 */

static conn_t g_conn;       /* 工作线程持有的连接对象（socket + 收发缓冲） */
static GAsyncQueue *g_outq; /* 主线程→工作线程的待发送帧队列 */
static GAsyncQueue *g_evq;  /* 工作线程→主线程的事件队列 */
static pthread_t g_worker;  /* socket 工作线程句柄 */
static pthread_mutex_t g_link_mtx = PTHREAD_MUTEX_INITIALIZER; /* 保护 g_host_text/g_port_num 的互斥锁 */
static uint32_t g_seq = 1;  /* 出站帧序号分配器（单调递增） */

/* ---------------- 事件队列 ---------------- */

/* 功能：投递协议帧事件（一条完整的 CCP 协议报文）到事件队列 */
static void push_frame(uint16_t cmd, uint32_t seq, const uint8_t *body, size_t len)
{
    ev_t *e = g_new0(ev_t, 1);
    e->t = EV_FRAME;
    e->cmd = cmd;
    e->seq = seq;
    e->blen = len;
    if (len && body) {
        e->body = g_malloc(len);
        memcpy(e->body, body, len);
    }
    g_async_queue_push(g_evq, e);
}

// 属性宏
//（格式化字符串是函数第几个参数，第一个「可变参数」是第几个参数）
static void push_status(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
/* 功能：投递状态栏文本事件 */
static void push_status(const char *fmt, ...)
{
    va_list ap;
    ev_t *e = g_new0(ev_t, 1);
    e->t = EV_STATUS;
    va_start(ap, fmt);// fmt 是最后一个具名参数 → 定位可变参数起点
    g_vsnprintf(e->text, sizeof(e->text), fmt, ap);// 把变参连同格式串一起交给 vsnprintf 家族
    va_end(ap);// 清理
    g_async_queue_push(g_evq, e);
}

/* 功能：投递链路通断事件（TCP 连接建立/断开） */
static void push_link(int up)
{
    ev_t *e = g_new0(ev_t, 1);
    e->t = EV_LINK;
    e->up = up;
    g_async_queue_push(g_evq, e);
}

/* 文件 IO 全部丢给工作线程：哈希 100 MB 文件不能冻住 GTK 主线程 */
static void push_io(int kind, int index, uint64_t fid, const char *path,
                    uint64_t offset, uint64_t want, const uint8_t *data, size_t dlen)
{
    iojob_t *j = g_new0(iojob_t, 1);
    j->kind = kind;
    j->index = index;
    j->fid = fid;
    g_strlcpy(j->path, path, sizeof(j->path));
    j->offset = offset;
    j->want = want;
    if (dlen && data) {
        j->data = (uint8_t *)g_malloc(dlen);
        memcpy(j->data, data, dlen);
        j->dlen = dlen;
    }
    g_async_queue_push(g_ioq, j);
}

/* ---------------- 发送 ---------------- */

static uint32_t next_seq(void) { return g_seq++; }

/* 功能：投递待发送帧到发送队列 */
static void enqueue(uint16_t cmd, uint32_t seq, const buf_t *b)
{
    out_t *o = g_new0(out_t, 1);
    o->cmd = cmd;
    o->seq = seq;
    buf_init(&o->body);
    if (b && b->len && b->data) {
        if (buf_ensure(&o->body, b->len) == 0) {
            memcpy(o->body.data, b->data, b->len);
            o->body.len = b->len;
        }
    }
    g_async_queue_push(g_outq, o);
}

/* 功能：发送一个无 body 的帧 */
static void send_empty(uint16_t cmd)
{
    buf_t b;
    buf_init(&b);
    enqueue(cmd, next_seq(), &b);
    buf_free(&b);
}

/* ---------------- 工作线程 ---------------- */

/* 功能：重置并关闭当前连接状态 */
static void worker_reset_conn(void)
{
    conn_free(&g_conn);
    conn_init(&g_conn, SOCK_INVALID);
    g_connected = 0;
    g_authed = 0;
}

/* 功能：释放一个 IO 任务对象 */
static void iojob_free(iojob_t *j)
{
    g_free(j->data);
    g_free(j);
}

/* 结果里的 data 所有权交给事件，drain_events 统一 g_free(e->body) */
static void push_io_done(iojob_t *j, int ok, uint64_t a, uint8_t *data, size_t dlen)
{
    ev_t *e = g_new0(ev_t, 1);
    e->t = EV_IO;
    e->io_kind = j->kind;
    e->io_index = j->index;
    e->io_fid = j->fid;
    e->io_a = a;
    e->io_ok = ok;
    e->io_dlen = dlen;
    e->blen = dlen;
    e->body = data;
    g_async_queue_push(g_evq, e);
}

/* 功能：计算文件 SHA-256 摘要 */
static void worker_hash(iojob_t *j)
{
    FILE *fp = fopen(j->path, "rb");
    sha256_ctx ctx;
    uint8_t chunk[16384];
    uint8_t *out = NULL;
    uint64_t total = 0;
    int ok = fp != NULL;

    if (ok) sha256_init(&ctx);
    while (ok) {
        size_t n = fread(chunk, 1, sizeof(chunk), fp);
        if (n) {
            sha256_update(&ctx, chunk, n);
            total += n;
        }
        if (n < sizeof(chunk)) {
            ok = !ferror(fp);
            break;
        }
    }
    if (ok && j->want && total != j->want) ok = 0;
    if (ok) {
        out = (uint8_t *)g_malloc(32);
        sha256_final(&ctx, out);
    }
    if (fp) fclose(fp);
    push_io_done(j, ok, total, out, ok ? 32 : 0);
}

/* 功能：从文件读取一个数据块 */
static void worker_read(iojob_t *j)
{
    FILE *fp = fopen(j->path, "rb");
    uint8_t *out = NULL;
    size_t got = 0;
    int ok = fp != NULL;

    if (ok) ok = fseeko(fp, (off_t)j->offset, SEEK_SET) == 0;//移动文件流的读写位置指示器区分fseek
    if (ok) {
        out = (uint8_t *)g_malloc(j->want ? (size_t)j->want : 1);
        got = fread(out, 1, (size_t)j->want, fp);
        ok = got == (size_t)j->want && !ferror(fp);
    }
    if (fp) fclose(fp);
    if (!ok) {
        g_free(out);
        out = NULL;
        got = 0;
    }
    push_io_done(j, ok, got, out, got);
}

/* 功能：向文件写入一个数据块 */
static void worker_write(iojob_t *j)
{
    FILE *fp = fopen(j->path, j->offset == 0 ? "wb" : "r+b");
    int ok = fp != NULL;

    if (ok) ok = fseeko(fp, (off_t)j->offset, SEEK_SET) == 0;
    if (ok && j->dlen) ok = fwrite(j->data, 1, j->dlen, fp) == j->dlen;
    if (ok) ok = fflush(fp) == 0;//把 stdio 缓冲区里没写出去的字节立刻冲刷下去
    if (fp && fclose(fp) != 0) ok = 0;
    push_io_done(j, ok, j->offset + j->dlen, NULL, 0);
}

/* 功能：按 kind 分派 IO 任务 */
static void worker_io(iojob_t *j)
{
    switch (j->kind) {
    case IO_HASH:  worker_hash(j); break;
    case IO_READ:  worker_read(j); break;
    case IO_WRITE: worker_write(j); break;
    default: break;
    }
}

/* 功能：socket 工作线程主循环 */
static void *worker_main(void *arg)
{
    ccp_header_t h;
    const uint8_t *body;
    (void)arg;
    conn_init(&g_conn, SOCK_INVALID);//把一个连接对象 conn_t 初始化成「干净且未连接」的空状态

    while (g_running) {
        if (g_want_link && !g_connected) {// 想连、但还没连 → 尝试建立连接
            char host[64];
            int port;
            pthread_mutex_lock(&g_link_mtx);// 加锁拷贝目标 host/port
            g_strlcpy(host, g_host_text, sizeof(host));
            port = g_port_num;
            pthread_mutex_unlock(&g_link_mtx);
            int fd = tcp_connect(host, port);
            if (fd < 0) {// 连接失败
                push_status("连接 %s:%d 失败", host, port);
                g_want_link = 0;// 撤销意图，避免无限重试
                push_link(0);// 通知主线程：链路=断开（按钮弹回"连接"）
            } else {// 连接成功
                conn_init(&g_conn, (sock_t)fd);// 用真实 fd 初始化连接对象
                conn_set_nonblock((sock_t)fd);// 设非阻塞，后续读写不会卡住线程
                g_connected = 1;// 更新实际状态
                push_status("已连接 %s:%d", host, port);
                push_link(1);
            }
        } else if (!g_want_link && g_connected) {// 想断、但还连着 → 主动断开
            worker_reset_conn();// 关 socket、释放缓冲、清状态
            push_link(0);
        }

        if (g_connected) {
            iojob_t *j = g_async_queue_try_pop(g_ioq);//尝试从队列中取出一个数据，但不会阻塞等待
            if (j) {//处理一个文件 IO 任务
                worker_io(j);
                iojob_free(j);
            }
            for (;;) {//排空发送队列
                out_t *o = g_async_queue_try_pop(g_outq);
                if (!o) break;
                if (conn_send(&g_conn, o->cmd, o->seq, 0, o->body.data, o->body.len) != 0)
                    push_status("发送缓冲溢出，已丢弃 cmd=0x%04X", (unsigned)o->cmd);
                buf_free(&o->body);
                g_free(o);
            }
            conn_flush(&g_conn);//冲刷发送缓冲
            
            //收数据 + 拆帧
            int r = conn_recv(&g_conn);
            if (r == 0 || (r < 0 && r != -2)) {
                push_status(r == 0 ? "服务端关闭了连接" : "读取失败，连接已中断");
                worker_reset_conn();
                g_want_link = 0;
                push_link(0);//// 断线清理并通知主线程
            } else {
                while (g_connected && conn_frame_peek(&g_conn, &h, &body) == 1) {
                    push_frame(h.cmd, h.seq, body, h.body_len);// 每解析出一帧就投给主线程
                    conn_frame_consume(&g_conn, CCP_HDR_LEN + h.body_len);
                }
            }
        } else {//未连接时的作废清理
            for (;;) {
                out_t *o = g_async_queue_try_pop(g_outq);
                if (!o) break;
                buf_free(&o->body);
                g_free(o);
            }
            /* 断线后没有任何一块还能被确认，排队中的文件任务直接作废 */
            for (;;) {
                iojob_t *j = g_async_queue_try_pop(g_ioq);
                if (!j) break;
                iojob_free(j);
            }
        }
        ms_sleep(20);//// 每轮睡 20ms，降低 CPU 占用
    }

    conn_free(&g_conn);
    return NULL;
}

/* ---------------- 会话（客户端界面的「聊天对话」）模型 ---------------- */

static void sender_name(uint64_t uid, char *out, size_t cap);
static void ensure_group_nicks(uint64_t gid, int refresh);
static void render_session(void);
static int account_valid(const char *s);
static void open_member_dialog(uint64_t gid);
static GtkWidget *scroll_of(GtkWidget *child);
static void set_status(const char *text);
static void collect_login_fields(void);
static gboolean quit_tick(gpointer data);

/* 功能：释放一条聊天记录 */
static void line_free(gpointer p)
{
    line_t *ln = p;
    g_free(ln->body);
    g_free(ln);
}

/* 功能：查找或创建会话槽 */
static session_t *session_get(int kind, uint64_t key, int create)
{
    int i, free_slot = -1;// -1 = 尚未发现空闲槽
    for (i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].used && g_sessions[i].kind == kind && g_sessions[i].key == key)
            return &g_sessions[i]; // ① 命中已存在会话 → 直接返回
        if (!g_sessions[i].used && free_slot < 0) free_slot = i;// ② 记下第一个空闲槽（仅记一次）
    }
    if (free_slot < 0) return NULL;                          // ③ 整表占满，无处可建 → NULL
    if (!create) return NULL;                                // ④ 只查不建 → NULL
    session_t *s = &g_sessions[free_slot];                   // ⑤ 用记下的空槽新建会话
    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->kind = kind;
    s->key = key;
    s->lines = g_ptr_array_new_with_free_func(line_free);//每当你移除或销毁一个元素时，就调用这个回调去释放它
    return s;
}

/* 功能：设置会话标题 */
static void session_set_title(session_t *s, const char *title)
{
    if (title && *title) g_strlcpy(s->title, title, sizeof(s->title));
}

/* 功能：向会话追加一条聊天记录 */
static void session_add_line(session_t *s, guint64 from_uid, int offline,
                             const char *body, int self, int sys, uint64_t ms)
{
    line_t *ln = g_new0(line_t, 1);
    ln->from_uid = from_uid;
    ln->offline = offline;
    ln->body = g_strdup(body ? body : "");
    ln->self = self;
    ln->sys = sys;
    ln->ms = ms ? ms : now_ms();
    g_ptr_array_add(s->lines, ln);
    while (s->lines->len > 800)
        g_ptr_array_remove_index(s->lines, 0);//呼应g_ptr_array_new_with_free_func
}

/* 发送者名字在渲染时才解析：离线补投常常早于好友列表到达 */
//算出「这条聊天记录前面该显示谁发的」那一小段文字
/* UI：把一条聊天记录渲染成「发送者」抬头文本 */
static void line_head(const line_t *ln, char *out, size_t cap)
{
    out[0] = 0;
    if (ln->sys) return;
    if (ln->self) { g_strlcpy(out, "我", cap); return; }
    sender_name((uint64_t)ln->from_uid, out, cap);   /* 业务：uid 解析成显示名（备注/昵称/账号） */
    if (ln->offline) g_strlcat(out, " [离线]", cap);
}

/* UI：把一条记录按「时间戳+颜色标签」追加进聊天视图 */
static void log_view_append(const char *head, const char *body, int self, int sys, uint64_t ms)
{
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(g_logview));
    GtkTextIter end;
    char stamp[32];
    time_t t = (time_t)((ms ? ms : now_ms()) / 1000);
    struct tm tmv;

    localtime_r(&t, &tmv);
    strftime(stamp, sizeof(stamp), "%H:%M:%S", &tmv);
    gtk_text_buffer_get_end_iter(buf, &end);
    gtk_text_buffer_insert_with_tags_by_name(buf, &end, "[", -1, "dim", NULL);
    gtk_text_buffer_insert_with_tags_by_name(buf, &end, stamp, -1, "dim", NULL);
    gtk_text_buffer_insert_with_tags_by_name(buf, &end, "] ", -1, "dim", NULL);
    if (head && *head) {
        gtk_text_buffer_insert_with_tags_by_name(buf, &end, head, -1,
                                                 self ? "self" : (sys ? "sys" : "peer"), NULL);
        gtk_text_buffer_insert_with_tags_by_name(buf, &end, "  ", -1, "dim", NULL);
    }
    gtk_text_buffer_insert_with_tags_by_name(buf, &end, body, -1,
                                             self ? "self" : (sys ? "sys" : "peer"), NULL);
    gtk_text_buffer_insert(buf, &end, "\n", -1);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(g_logview),
                                       gtk_text_buffer_get_insert(buf));
}

/* 系统事件固定落在「系统消息」会话；当前正显示它时才即时刷新。 */
static void sys_line(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

/* 功能：向系统消息会话写一条提示 */
static void sys_line(const char *fmt, ...)
{
    char text[512];
    va_list ap;
    uint64_t ms = now_ms();
    va_start(ap, fmt);
    g_vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    session_t *s = session_get(SS_LOG, 0, 1);
    session_set_title(s, "系统消息");
    session_add_line(s, 0, 0, text, 0, 1, ms);
    if (g_cur_session == (int)(s - g_sessions)) log_view_append(NULL, text, 0, 1, ms);
    g_print("[ccp-gtk] %s\n", text);
}

static void refresh_friend_list(void);
static void refresh_group_list(void);

/* 会话连同聊天记录一起销毁；当前正停在这个会话上就退回系统消息 */
static void session_drop(int kind, uint64_t key)
{
    session_t *s = session_get(kind, key, 0);
    int idx;

    if (!s) return;
    idx = (int)(s - g_sessions);
    if (s->lines) g_ptr_array_unref(s->lines);
    memset(s, 0, sizeof(*s));
    if (g_cur_session == idx) {
        session_t *log = session_get(SS_LOG, 0, 1);
        g_cur_session = log ? (int)(log - g_sessions) : 0;
        render_session();
    }
}

/* 好友关系没了（我删的或对方删的）：好友行和私聊会话必须一起清掉，
 * 否则界面上会留下一个只有 uid 的私聊残留，对方也还能继续发消息。 */
static void friend_forget(uint64_t uid)
{
    int i;

    //找到会话槽位并删除这个好友
    for (i = 0; i < MAX_FRIENDS; i++)
        if (g_friends[i].used && g_friends[i].uid == uid) memset(&g_friends[i], 0, sizeof(g_friends[i]));
    session_drop(SS_FRIEND, uid);
    refresh_friend_list();
}

/* 功能：群消失时清理其会话与记录 */
static void group_forget(uint64_t gid)
{
    int i;

    for (i = 0; i < MAX_GROUPS; i++)
        if (g_groups[i].used && g_groups[i].gid == gid) memset(&g_groups[i], 0, sizeof(g_groups[i]));
    session_drop(SS_GROUP, gid);
    refresh_group_list();
}

/* UI：按当前会话缓存的 lines 重绘整个聊天视图，并清掉未读角标 */
static void render_session(void)
{
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(g_logview));
    session_t *s = &g_sessions[g_cur_session];
    guint i;

    gtk_text_buffer_set_text(buf, "", 0);
    if (s->used) {
        for (i = 0; i < s->lines->len; i++) {
            line_t *ln = g_ptr_array_index(s->lines, i);
            char head[128];
            line_head(ln, head, sizeof(head));
            log_view_append(head, ln->body, ln->self, ln->sys, ln->ms);
        }
        if (s->unread) {
            /* 已读后要把角标去掉，否则要等下一次列表事件才消失 */
            s->unread = 0;
            if (s->kind == SS_FRIEND) refresh_friend_list();
            else if (s->kind == SS_GROUP) refresh_group_list();
        }
        gtk_label_set_text(GTK_LABEL(g_conv_title), s->title);
    }
}

/* 功能：切换或创建会话并渲染 */
static void select_session(int kind, uint64_t key, const char *title)
{
    session_t *s = session_get(kind, key, 1);
    if (!s) return;
    session_set_title(s, title);
    g_cur_session = (int)(s - g_sessions);
    render_session();
    if (kind == SS_GROUP) ensure_group_nicks(key, 0);
}

/* 功能：统计有效好友数量 */
static int friend_count(void)
{
    int i, n = 0;
    for (i = 0; i < MAX_FRIENDS; i++) if (g_friends[i].used) n++;
    return n;
}

/* 功能：生成好友显示名 */
static void friend_label(const friend_t *f, char *out, size_t cap)
{
    const char *show = f->alias[0] ? f->alias : (f->nickname[0] ? f->nickname : f->account);
    g_snprintf(out, cap, "%s（%s）", show, f->account);
}

/* ---------------- 列表刷新 ---------------- */

/* 列表是整表重建的：重建期间会触发 cursor-changed，不拦住的话当前会话会被带回第一行，
 * 选中行也会在重建的一瞬间消失。重建完再把选中行放回去。 */
static int g_suppress_select;

/* 最近一次「删除好友」请求的 uid：0x0308 回来时据此清掉本端的私聊残留 */
static guint64 g_del_uid;

static guint64 selected_id(GtkWidget *view, int col);

/* 功能：恢复列表的选中项 */
static void restore_selection(GtkWidget *view, int col, guint64 id)
{
    GtkTreeModel *m;
    GtkTreeIter it;

    if (!id || !view) return;
    m = gtk_tree_view_get_model(GTK_TREE_VIEW(view));
    if (!m || !gtk_tree_model_get_iter_first(m, &it)) return;
    do {
        gint64 v = 0;
        gtk_tree_model_get(m, &it, col, &v, -1);
        if ((guint64)v == id) {
            gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(view)), &it);
            return;
        }
    } while (gtk_tree_model_iter_next(m, &it));
}

/* UI：整表重建左侧好友列表（账号/昵称/备注/状态，含未读角标） */
static void refresh_friend_list(void)
{
    int i;
    // ① 记住当前选中的好友 uid
    guint64 keep = g_friend_view ? selected_id(g_friend_view, FC_UID) : 0;

    g_suppress_select = 1;// ② 打开抑制：重建期间不切会话
    gtk_list_store_clear(g_friend_store);// ③ 清空整张好友表模型
    for (i = 0; i < MAX_FRIENDS; i++) {
        if (!g_friends[i].used) continue;// 只处理有效好友
        const friend_t *f = &g_friends[i];
        session_t *s = session_get(SS_FRIEND, f->uid, 0);// ④ 取该好友的私聊会话（create=0 只查不建）拿未读数
        char badge[128], line[128], last[64];
        if (s && s->unread) g_snprintf(badge, sizeof(badge), "[%u] %s", s->unread, f->account);
        else g_snprintf(badge, sizeof(badge), "%s", f->account);
        //标记离线等状态
        if (f->status == ST_OFFLINE && f->last_online) {
            time_t t = (time_t)(f->last_online / 1000);
            struct tm tmv;
            localtime_r(&t, &tmv);
            strftime(last, sizeof(last), "%m-%d %H:%M", &tmv);
        } else {
            g_strlcpy(last, "-", sizeof(last));
        }
        g_snprintf(line, sizeof(line), "%s", f->nickname[0] ? f->nickname : "-");
        GtkTreeIter it;
        gtk_list_store_append(g_friend_store, &it);// ⑤ 新增一行
        gtk_list_store_set(g_friend_store, &it,
                           FC_BADGE, badge, FC_NICK, line,
                           FC_ALIAS, f->alias[0] ? f->alias : "-",
                           FC_STATUS, status_name(f->status),
                           FC_UID, (gint64)f->uid, -1);//隐藏 ID 列
    }
    g_suppress_select = 0;// ⑦ 解除抑制
    restore_selection(g_friend_view, FC_UID, keep);//按 uid 恢复选中
}

/* UI：整表重建左侧群组列表（群名/人数/角色，含未读角标） */
static void refresh_group_list(void)
{
    int i;
    guint64 keep = g_group_view ? selected_id(g_group_view, GC_GID) : 0;// 记住选中的群 gid

    g_suppress_select = 1;
    gtk_list_store_clear(g_group_store);
    for (i = 0; i < MAX_GROUPS; i++) {
        if (!g_groups[i].used) continue;
        const group_t *gp = &g_groups[i];
        session_t *s = session_get(SS_GROUP, gp->gid, 0);   /* 业务：取该群的群聊会话，用于显示未读角标 */
        char badge[160], count[32];
        if (s && s->unread) g_snprintf(badge, sizeof(badge), "[%u] %s", s->unread, gp->name);
        else g_snprintf(badge, sizeof(badge), "%s", gp->name);
        g_snprintf(count, sizeof(count), "%u", (unsigned)gp->members);
        GtkTreeIter it;
        gtk_list_store_append(g_group_store, &it);
        gtk_list_store_set(g_group_store, &it,
                           GC_NAME, badge, GC_MEMBERS, count, GC_ROLE, role_name(gp->role),
                           GC_GID, (gint64)gp->gid, -1);
    }
    g_suppress_select = 0;
    restore_selection(g_group_view, GC_GID, keep);
}

/* 功能：按 uid 查找好友 */
static friend_t *friend_find(uint64_t uid)
{
    int i;
    if (!uid) return NULL;
    for (i = 0; i < MAX_FRIENDS; i++)
        if (g_friends[i].used && g_friends[i].uid == uid) return &g_friends[i];
    return NULL;
}

/* 服务端 0x0601 只认好友，账号一律先规范化再比对（本地列表存的也是小写） */
static friend_t *friend_by_account(const char *acct)
{
    char norm[33];
    int i;

    if (!acct || !acct[0]) return NULL;
    account_normalize(acct, norm);
    for (i = 0; i < MAX_FRIENDS; i++)
        if (g_friends[i].used && !strcmp(g_friends[i].account, norm)) return &g_friends[i];
    return NULL;
}

/* 功能：查找或新建好友槽 */
static friend_t *friend_upsert(uint64_t uid)
{
    friend_t *f = friend_find(uid);
    int i;
    if (f) return f;
    for (i = 0; i < MAX_FRIENDS; i++) {
        if (!g_friends[i].used) {
            memset(&g_friends[i], 0, sizeof(g_friends[i]));
            g_friends[i].used = 1;
            g_friends[i].uid = uid;
            return &g_friends[i];
        }
    }
    return NULL;
}

/* 功能：按 gid 查找群组 */
static group_t *group_find(uint64_t gid)
{
    int i;
    for (i = 0; i < MAX_GROUPS; i++)
        if (g_groups[i].used && g_groups[i].gid == gid) return &g_groups[i];
    return NULL;
}

/* 功能：查找或新建群组槽 */
static group_t *group_upsert(uint64_t gid)
{
    group_t *g = group_find(gid);
    int i;
    if (g) return g;
    for (i = 0; i < MAX_GROUPS; i++) {
        if (!g_groups[i].used) {
            memset(&g_groups[i], 0, sizeof(g_groups[i]));
            g_groups[i].used = 1;
            g_groups[i].gid = gid;
            return &g_groups[i];
        }
    }
    return NULL;
}

/* ---------------- 群成员昵称缓存与后台拉取 ---------------- */

static nick_cache_t *nick_cache_find(uint64_t uid)
{
    int i;
    if (!uid) return NULL;
    for (i = 0; i < g_nick_cache_n; i++)
        if (g_nick_cache[i].uid == uid) return &g_nick_cache[i];
    return NULL;
}

/* 写入/更新一条群成员昵称；昵称或账号发生变化时返回 1 */
static int nick_cache_put(uint64_t uid, const char *nick, const char *acct)
{
    nick_cache_t *e = nick_cache_find(uid);
    int changed = 0;

    if (!uid) return 0;
    if (!e) {
        if (g_nick_cache_n >= MAX_NICK_CACHE) return 0;
        e = &g_nick_cache[g_nick_cache_n++];
        memset(e, 0, sizeof(*e));
        e->uid = uid;
        changed = 1;
    }
    if (nick && nick[0] && strcmp(e->nickname, nick) != 0) {
        g_strlcpy(e->nickname, nick, sizeof(e->nickname));
        changed = 1;
    }
    if (acct && acct[0] && strcmp(e->account, acct) != 0) {
        g_strlcpy(e->account, acct, sizeof(e->account));
        if (e->nickname[0] == 0) changed = 1;
    }
    return changed;
}

/* 回收超时未完成的后台群资料请求槽，避免丢包后槽位永久占死 */
static void bg_info_gc(void)
{
    uint64_t now = now_ms();
    int i;
    for (i = 0; i < MAX_BG_INFO_REQ; i++) {
        if (g_bg_info_reqs[i].seq && now > g_bg_info_reqs[i].sent_ms &&
            now - g_bg_info_reqs[i].sent_ms > BG_INFO_TIMEOUT_MS) {
            g_bg_info_reqs[i].seq = 0;
            g_bg_info_reqs[i].gid = 0;
            g_bg_info_reqs[i].offset = 0;
        }
    }
}

static int bg_info_pending_gid(uint64_t gid)
{
    int i;
    bg_info_gc();
    for (i = 0; i < MAX_BG_INFO_REQ; i++)
        if (g_bg_info_reqs[i].seq && g_bg_info_reqs[i].gid == gid) return 1;
    return 0;
}

/* 后台发一页群资料请求（独立记录 seq，与「群成员」弹窗的请求互不干扰） */
static void bg_info_request(uint64_t gid, uint32_t offset)
{
    buf_t b;
    uint32_t seq;
    int i, free_slot = -1;

    for (i = 0; i < MAX_BG_INFO_REQ; i++) {
        if (!g_bg_info_reqs[i].seq) { free_slot = i; break; }
    }
    if (free_slot < 0) return;
    seq = next_seq();
    buf_init(&b);
    tlv_put_u64(&b, 0x01, gid);
    tlv_put_u32(&b, 0x02, offset);
    g_bg_info_reqs[free_slot].seq = seq;
    g_bg_info_reqs[free_slot].gid = gid;
    g_bg_info_reqs[free_slot].offset = offset;
    g_bg_info_reqs[free_slot].sent_ms = now_ms();
    enqueue(CMD_GROUP_INFO_REQ, seq, &b);
    buf_free(&b);
}

/* 确保本群成员昵称已拉取：已在拉取或冷却期内不重复发，refresh=1 强制重拉 */
static void ensure_group_nicks(uint64_t gid, int refresh)
{
    group_t *g = group_find(gid);
    uint64_t now = now_ms();

    if (!g || !g_authed || !g_connected || !gid) return;
    if (!refresh && g->nicks_loaded) return;
    if (bg_info_pending_gid(gid)) return;
    if (g->nicks_req_ms && now >= g->nicks_req_ms &&
        now - g->nicks_req_ms < BG_INFO_COOLDOWN_MS) return;
    g->nicks_req_ms = now;
    bg_info_request(gid, 0);
}

/* 处理后台群资料应答；返回 1 表示已认领，不再走成员弹窗逻辑 */
static int bg_info_handle_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY, ll = 0;
    const uint8_t *lv = NULL;
    uint8_t has_more = 0;
    uint32_t next = 0, cur_off = 0;
    uint64_t gid = 0;
    group_t *g;
    int i, slot = -1, n = 0, j, changed = 0;

    for (i = 0; i < MAX_BG_INFO_REQ; i++) {
        if (g_bg_info_reqs[i].seq && g_bg_info_reqs[i].seq == e->seq) { slot = i; break; }
    }
    if (slot < 0) return 0;

    gid = g_bg_info_reqs[slot].gid;
    cur_off = g_bg_info_reqs[slot].offset;
    g_bg_info_reqs[slot].seq = 0;
    g_bg_info_reqs[slot].gid = 0;
    g_bg_info_reqs[slot].offset = 0;

    g = group_find(gid);
    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    if (rc != RC_OK) {
        if (g) { g->nicks_loaded = 0; g->nicks_req_ms = now_ms(); }
        return 1;
    }

    tlv_get_u8(e->body, e->blen, 0x05, &has_more);
    tlv_get_u32(e->body, e->blen, 0x06, &next);
    if (tlv_get_list(e->body, e->blen, 0x04, &lv, &ll) == 1) {
        n = tlv_list_count(lv, ll);
        for (j = 0; j < n; j++) {
            const uint8_t *el = NULL;
            uint16_t elen = 0;
            uint64_t uid = 0;
            char account[33] = "", nickname[NICK_CAP] = "";
            if (tlv_list_elem(lv, ll, j, &el, &elen) != 1) continue;
            tlv_get_u64(el, elen, 0x01, &uid);
            tlv_get_str(el, elen, 0x02, account, sizeof(account));
            tlv_get_str(el, elen, 0x03, nickname, sizeof(nickname));
            if (nick_cache_put(uid, nickname, account)) changed = 1;
        }
    }
    if (has_more && next > cur_off) {
        bg_info_request(gid, next);
    } else if (g) {
        g->nicks_loaded = 1;
        g->nicks_req_ms = now_ms();
    }
    /* 离线补投或首帧群消息常先于昵称到达，缓存更新后重画当前会话把 uid 占位换成昵称 */
    if (changed && g_cur_session >= 0 && g_cur_session < MAX_SESSIONS &&
        g_sessions[g_cur_session].used) {
        render_session();
    }
    return 1;
}

/* 后台群资料请求收到 CMD_ERROR 时认领并释放槽位；返回 1 表示已处理 */
static int bg_info_handle_error(ev_t *e)
{
    int i;
    for (i = 0; i < MAX_BG_INFO_REQ; i++) {
        if (g_bg_info_reqs[i].seq && g_bg_info_reqs[i].seq == e->seq) {
            group_t *g = group_find(g_bg_info_reqs[i].gid);
            g_bg_info_reqs[i].seq = 0;
            g_bg_info_reqs[i].gid = 0;
            g_bg_info_reqs[i].offset = 0;
            if (g) { g->nicks_loaded = 0; g->nicks_req_ms = now_ms(); }
            return 1;
        }
    }
    return 0;
}

/* 发送者显示名：不管是不是好友都优先显示昵称；昵称未拉到再退账号，最后才是 uid 占位。 */
static void sender_name(uint64_t uid, char *out, size_t cap)
{
    friend_t *f;
    nick_cache_t *nc;

    if (uid && uid == g_uid) { g_snprintf(out, cap, "我"); return; }
    f = friend_find(uid);
    if (f) {
        const char *show = f->nickname[0] ? f->nickname : (f->alias[0] ? f->alias : f->account);
        g_snprintf(out, cap, "%s", show);
        return;
    }
    nc = nick_cache_find(uid);
    if (nc && nc->nickname[0]) { g_snprintf(out, cap, "%s", nc->nickname); return; }
    if (nc && nc->account[0]) { g_snprintf(out, cap, "%s", nc->account); return; }
    g_snprintf(out, cap, "uid=%" G_GUINT64_FORMAT, uid);
}

/* ---------------- 请求发送 ---------------- */

/* 功能：请求好友列表 */
static void request_friends(uint32_t offset)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u32(&b, 0x01, offset);
    enqueue(CMD_FRIEND_LIST_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 功能：请求群组列表 */
static void request_groups(uint32_t offset)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u32(&b, 0x01, offset);
    enqueue(CMD_GROUP_LIST_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 好友申请：界面弹窗与 --do 加好友 脚本共用同一条发送路径 */
static void request_friend_add(const char *account, const char *verify)
{
    char norm[33];
    buf_t b;

    if (account_normalize(account, norm) != 0) {
        set_status("账号需为 4-32 位字母、数字或下划线");
        return;
    }
    buf_init(&b);
    tlv_put_str(&b, 0x03, norm);
    tlv_put_str(&b, 0x02, verify && verify[0] ? verify : "来自 Linux 客户端");
    enqueue(CMD_FRIEND_ADD_REQ, next_seq(), &b);
    buf_free(&b);
    sys_line("已向 %s 发送好友申请", norm);
}

/* 功能：请求群资料与成员列表 */
static void request_group_info(uint64_t gid, uint32_t offset)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, gid);
    tlv_put_u32(&b, 0x02, offset);
    enqueue(CMD_GROUP_INFO_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 建群/邀请的成员一律走 0x03 账号列表：0x02 uid 列表与 0x03 必须二选一 */
static void request_group_create(const char *name, const char *const *accts, int n)
{
    buf_t b;
    buf_init(&b);
    tlv_put_str(&b, 0x01, name);
    if (n > 0) tlv_put_str_list(&b, 0x03, accts, n);
    enqueue(CMD_GROUP_CREATE_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 功能：发送群改名请求 */
static void request_group_rename(uint64_t gid, const char *name)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, gid);
    tlv_put_str(&b, 0x02, name);
    enqueue(CMD_GROUP_RENAME_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 功能：发送解散群请求 */
static void request_group_disband(uint64_t gid)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, gid);
    enqueue(CMD_GROUP_DISBAND_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 功能：发送退群请求 */
static void request_group_leave(uint64_t gid)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, gid);
    enqueue(CMD_GROUP_LEAVE_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 功能：发送踢出成员请求 */
static void request_group_kick(uint64_t gid, const char *const *accts, int n)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, gid);
    tlv_put_str_list(&b, 0x03, accts, n);
    enqueue(CMD_GROUP_KICK_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 功能：发送邀请入群请求 */
static void request_group_invite(uint64_t gid, const char *const *accts, int n,
                                 const char *verify)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, gid);
    tlv_put_str_list(&b, 0x03, accts, n);
    if (verify && verify[0]) tlv_put_str(&b, 0x04, verify);
    enqueue(CMD_GROUP_INVITE_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 功能：回送入群邀请处理结果 */
static void request_group_invite_result(uint64_t invite_id, uint8_t accept)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, invite_id);
    tlv_put_u8(&b, 0x02, accept);
    enqueue(CMD_GROUP_INVITE_RESULT, next_seq(), &b);
    buf_free(&b);
}

/* 功能：按群名查找群组 */
static group_t *group_by_name(const char *name)
{
    int i;
    if (!name || !name[0]) return NULL;
    for (i = 0; i < MAX_GROUPS; i++)
        if (g_groups[i].used && !strcmp(g_groups[i].name, name)) return &g_groups[i];
    return NULL;
}

/* 功能：请求离线消息 */
static void request_offline(uint64_t cursor)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, cursor);
    tlv_put_u16(&b, 0x02, OFFLINE_BATCH);
    enqueue(CMD_OFFLINE_SYNC_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 功能：确认已收到离线消息 */
static void ack_offline(uint16_t cmd, uint64_t msg_id)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, msg_id);
    enqueue(cmd, next_seq(), &b);
    buf_free(&b);
}

/* 功能：计算 sha256(salt‖密码) */
static void digest_of(const uint8_t salt[16], const char *pass, uint8_t out[32])
{
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, salt, 16);
    sha256_update(&c, pass, strlen(pass));
    sha256_final(&c, out);
}

/* 功能：发送取登录盐请求 */
static void request_salt_login(void)
{
    buf_t b;
    buf_init(&b);
    if (tlv_put_str(&b, 0x01, g_login_account) == 0) {
        g_salt_len = 0;
        g_waiting_login = 1;
        enqueue(CMD_SALT_REQ, next_seq(), &b);
        sys_line("正在向服务端取盐 …");
    }
    buf_free(&b);
}

/* 功能：发送登录请求 */
static void do_login(void)
{
    uint8_t salt[16], digest[32];
    buf_t b;
    buf_init(&b);
    memcpy(salt, g_salt, 16);
    digest_of(salt, g_login_password, digest);
    tlv_put_str(&b, 0x01, g_login_account);
    tlv_put_bytes(&b, 0x02, digest, 32);
    tlv_put_str(&b, 0x03, DEVICE_NAME);
    tlv_put_u64(&b, 0x04, now_ms());
    tlv_put_u8(&b, 0x05, ST_ONLINE);
    enqueue(CMD_LOGIN_REQ, next_seq(), &b);
    buf_free(&b);
}

/* 功能：发送注册请求 */
static void do_register(void)
{
    uint8_t salt[16], digest[32];
    const char *nick = gtk_entry_get_text(GTK_ENTRY(g_nick));
    buf_t b;
    buf_init(&b);
    rand_bytes(salt, 16);
    digest_of(salt, g_login_password, digest);
    tlv_put_str(&b, 0x01, g_login_account);
    if (nick && nick[0]) tlv_put_str(&b, 0x02, nick);
    tlv_put_bytes(&b, 0x03, salt, 16);
    tlv_put_bytes(&b, 0x04, digest, 32);
    tlv_put_str(&b, 0x05, DEVICE_NAME);
    enqueue(CMD_REGISTER_REQ, next_seq(), &b);
    buf_free(&b);
    sys_line("注册请求已发出 …");
}

/* 功能：发送私聊消息 */
static void send_p2p(uint64_t to, const char *text)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, g_uid);
    tlv_put_u64(&b, 0x02, to);
    tlv_put_u8(&b, 0x03, MT_TEXT);
    tlv_put_bytes(&b, 0x04, (const uint8_t *)text, strlen(text));
    tlv_put_u64(&b, 0x06, g_client_msg_no++);
    enqueue(CMD_P2P_CHAT_SEND, next_seq(), &b);
    buf_free(&b);
}

/* 功能：发送群聊消息 */
static void send_group(uint64_t gid, const char *text)
{
    buf_t b;
    buf_init(&b);
    tlv_put_u64(&b, 0x01, gid);
    tlv_put_u64(&b, 0x02, gid);
    tlv_put_u8(&b, 0x03, MT_TEXT);
    tlv_put_bytes(&b, 0x04, (const uint8_t *)text, strlen(text));
    tlv_put_u64(&b, 0x06, g_client_msg_no++);
    enqueue(CMD_GROUP_CHAT_SEND, next_seq(), &b);
    buf_free(&b);
}

/* 功能：错误码 RC 转中文文案 */
static const char *rc_text(uint16_t rc)
{
    switch (rc) {
    case RC_OK: return "成功";
    case RC_BAD_PARAM: return "参数不合法";
    case RC_NO_USER: return "账号不存在";
    case RC_BAD_PASSWORD: return "密码错误";
    case RC_KICKED: return "账号在其它设备登录";
    case RC_NOT_LOGIN: return "尚未登录";
    case RC_NOT_FRIEND: return "对方不是你的好友";
    case RC_NO_PERMISSION: return "没有权限";
    case RC_NO_GROUP: return "群组不存在";
    case RC_ALREADY_FRIEND: return "已经是好友";
    case RC_NO_FILE: return "文件不存在";
    case RC_DIGEST_MISMATCH: return "摘要校验失败";
    case RC_FILE_REJECTED: return "对方拒绝接收";
    case RC_BUSY: return "服务端忙";
    case RC_VERSION_UNSUPPORT: return "协议版本不支持";
    case RC_RATE_LIMITED: return "操作过于频繁";
    case RC_ACCOUNT_EXISTS: return "账号已被占用";
    case RC_ACCOUNT_INVALID: return "账号不合法";
    case RC_GROUP_MEMBER_INVALID: return "成员不合法";
    case RC_FILE_NOT_READY: return "文件尚未就绪";
    case RC_FILE_OFFSET: return "续传偏移不匹配";
    case RC_FILE_STORAGE: return "服务端存储失败";
    case RC_FILE_TOO_LARGE: return "文件超出大小上限";
    default: return "未知错误";
    }
}

/* 功能：校验账号格式是否合法 */
static int account_valid(const char *s)
{
    char norm[33];
    return account_normalize(s, norm) == 0;
}

/* ---------------- 0x06xx 文件中转 / 断点续传 ---------------- */

static void file_upload_step(file_t *f);
static void file_download_begin(file_t *f);
static void request_file_pending(void);
static void file_stop_and_quit(void);

/* 功能：取路径中的文件名部分 */
static const char *path_tail(const char *p)
{
    const char *s = strrchr(p, '/');
    return (s && s[1]) ? s + 1 : p;
}

/* 功能：文件中止原因码转中文文案 */
static const char *fa_text(uint16_t reason)
{
    switch (reason) {
    case FA_USER:    return "对方或本端取消";
    case FA_DIGEST:  return "服务端摘要校验失败";
    case FA_STORAGE: return "服务端存储失败";
    case FA_TIMEOUT: return "缓存过期";
    default:         return "未知原因";
    }
}

/* 功能：按 fid 查找文件槽 */
static file_t *file_find(uint64_t fid, int outgoing)
{
    int i;

    if (!fid) return NULL;
    for (i = 0; i < MAX_FILES; i++)
        if (g_files[i].used && g_files[i].fid == fid && g_files[i].outgoing == outgoing)
            return &g_files[i];
    return NULL;
}

/* 功能：查找或分配收发文件槽 */
static file_t *file_slot(uint64_t fid, int outgoing)
{
    int i, empty = -1;
    file_t *f = file_find(fid, outgoing);

    if (f) return f;
    if (outgoing < 0) return NULL;
    for (i = 0; i < MAX_FILES; i++) {
        if (!g_files[i].used) { empty = i; break; }
    }
    if (empty < 0) return NULL;
    memset(&g_files[empty], 0, sizeof(g_files[empty]));
    g_files[empty].used = 1;
    g_files[empty].fid = fid;
    g_files[empty].outgoing = outgoing;
    return &g_files[empty];
}

/* 还没拿到 fid 的发送槽：0x0602 到达前只能靠「唯一一个 fid==0 的发送记录」认领 */
static file_t *file_offering_slot(void)
{
    int i;

    for (i = 0; i < MAX_FILES; i++)
        if (g_files[i].used && g_files[i].outgoing && !g_files[i].fid &&
            g_files[i].stage == XFER_OFFERING)
            return &g_files[i];
    return NULL;
}

/* 功能：按文件名查找接收槽 */
static file_t *file_named_slot(const char *name)
{
    int i;

    for (i = 0; i < MAX_FILES; i++)
        if (g_files[i].used && g_files[i].outgoing && !strcmp(g_files[i].name, name))
            return &g_files[i];
    return NULL;
}

/* 功能：释放一个文件槽位 */
static void file_drop(file_t *f)
{
    if (f) memset(f, 0, sizeof(*f));
}

/* 文件事件既进「系统消息」也进对应会话（私聊或群聊），界面上才看得出这是一次会话内传输 */
static void file_say(file_t *f, const char *fmt, ...) G_GNUC_PRINTF(2, 3);

/* 功能：写一条文件相关系统消息，文件传输的提示消息生成器 */
static void file_say(file_t *f, const char *fmt, ...)
{
    char text[512];
    char title[160];
    va_list ap;
    session_t *s = NULL;

    va_start(ap, fmt);
    g_vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    sys_line("%s", text);
    if (!f) return;
    if (f->conv_type == CT_GROUP && f->gid) {
        group_t *gp = group_find(f->gid);
        if (gp) g_snprintf(title, sizeof(title), "群聊 · %s", gp->name);
        else g_snprintf(title, sizeof(title), "群聊 #%" G_GUINT64_FORMAT, f->gid);
        s = session_get(SS_GROUP, f->gid, 1);
    
    } else if (f->peer) {
        friend_t *fr = friend_find(f->peer);
        if (fr) friend_label(fr, title, sizeof(title));
        else g_snprintf(title, sizeof(title), "私聊 #%" G_GUINT64_FORMAT, f->peer);
        s = session_get(SS_FRIEND, f->peer, 1);
    }
    if (!s) return;
    session_set_title(s, title);
    session_add_line(s, f->outgoing ? g_uid : f->peer, 0, text, f->outgoing, 1, now_ms());
    //把 text 追加进群聊/私聊会话的 lines
    if (g_cur_session == (int)(s - g_sessions)) render_session();
}

/* 功能：标记文件失败并给出提示 */
static void file_fail(file_t *f, const char *why)
{
    if (!f) {
        sys_line("文件传输失败：%s", why);
        return;
    }
    file_say(f, "文件 %s 传输失败：%s", f->name[0] ? f->name : "（未命名）", why);
    file_drop(f);
}

/* ---- 发送侧 ---- */

/* 功能：发送文件完成帧 */
static void file_send_complete(file_t *f)
{
    buf_t b;

    buf_init(&b);
    tlv_put_u64(&b, 0x01, f->fid);
    tlv_put_bytes(&b, 0x02, f->digest, 32);
    enqueue(CMD_FILE_COMPLETE, next_seq(), &b);
    buf_free(&b);
    f->in_flight = 1;
    f->last_move = now_ms();
    f->stage = XFER_SENTDONE;
    file_say(f, "已上传 %" G_GUINT64_FORMAT " 字节，请求服务端重算 SHA-256", f->size);
}

/* 功能：上传下一个文件分块 */
static void file_upload_step(file_t *f)
{
    uint64_t remain;

    if (f->offset >= f->size) { file_send_complete(f); return; }
    remain = f->size - f->offset;
    f->in_flight = 1;
    f->last_move = now_ms();
    push_io(IO_READ, (int)(f - g_files), f->fid, f->path, f->offset,
            remain > (uint64_t)FCHUNK ? (uint64_t)FCHUNK : remain, NULL, 0);
}

/* 发送侧公共部分：校验本地文件、占用槽位、把 SHA-256 丢给工作线程 */
static file_t *file_start(const char *path, uint8_t conv_type, uint64_t peer, uint64_t gid)
{
    file_t *f;
    struct stat st;

    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        sys_line("发文件失败：读不到本地文件 %s", path);
        return NULL;
    }
    if ((uint64_t)st.st_size > CCP_MAX_FILE_SIZE) {
        sys_line("发文件失败：%s 超过单文件上限", path);
        return NULL;
    }
    f = file_named_slot(path_tail(path));
    if (!f) f = file_slot(0, 1);
    if (!f) { sys_line("并发文件传输已达 %d 个上限", MAX_FILES); return NULL; }
    f->peer = peer;
    f->conv_type = conv_type;
    f->gid = gid;
    f->size = (uint64_t)st.st_size;
    f->offset = 0;
    f->stage = XFER_WAIT;
    g_strlcpy(f->name, path_tail(path), sizeof(f->name));
    g_strlcpy(f->path, path, sizeof(f->path));
    sys_line("正在本地计算 %s（%" G_GUINT64_FORMAT " 字节）的 SHA-256…",
             f->name, f->size);
    push_io(IO_HASH, (int)(f - g_files), 0, f->path, 0, f->size, NULL, 0);
    return f;
}

/* 功能：发起私聊文件发送 */
static void file_offer(const char *acct, const char *path)
{
    friend_t *fr = friend_by_account(acct);

    if (!fr) {
        sys_line("发文件失败：%s 不在好友列表里（单聊文件要求先加好友）", acct);
        return;
    }
    file_start(path, CT_P2P, fr->uid, 0);
}

/* [群文件专用] 发起群文件发送：校验群组有效后以 CT_GROUP 建传输槽；单聊走 file_offer */
static void file_offer_group(uint64_t gid, const char *path)
{
    if (!group_find(gid)) {
        sys_line("发文件失败：群组数据已失效，请先刷新列表");
        return;
    }
    file_start(path, CT_GROUP, 0, gid);
}

/* ---- 接收侧 ---- */

/* 同一目录已有同名文件就加 (1)(2)…，避免静默覆盖用户已有文件 */
static void pick_unique_path(const char *dir, const char *base, char *out, size_t cap)
{
    char stem[256], ext[64];
    const char *dot = strrchr(base, '.');   // ① 从右往左找最后一个 '.'（扩展名分界点）
    int n;

    if (dot && dot != base) {               // ② 有点，且点不在文件名开头 → 有扩展名
        size_t sl = (size_t)(dot - base);   // ③ 指针相减 = 点之前的字符数 = 主名长度
        if (sl >= sizeof(stem)) sl = sizeof(stem) - 1;  // ④ 截断保护，防止 stem 溢出
        memcpy(stem, base, sl);             // ⑤ 只拷贝前 sl 个字符（不是整串）
        stem[sl] = 0;                       //    手动补 '\0'，因为 memcpy 不补
        g_strlcpy(ext, dot, sizeof(ext));   // ⑥ ext = 从点开始，含 '.'，如 ".txt"
    } else {                                // ⑦ 没有扩展名
        g_strlcpy(stem, base, sizeof(stem));//    整个 base 作为主名
        ext[0] = 0;                         //    ext 置空
    }
    for (n = 0; n < 100; n++) {
        struct stat st;
        if (n == 0) g_snprintf(out, cap, "%s/%s%s", dir, stem, ext);
        else g_snprintf(out, cap, "%s/%s (%d)%s", dir, stem, n, ext);
        if (stat(out, &st) != 0) return;
    }
}

/* 功能：开始下载或断点续传 */
static void file_download_begin(file_t *f)
{
    struct stat st;
    uint64_t local_have = 0;
    buf_t b;

    if (!f->path[0]) {
        /* 路径还没定（自动接收、断线续传）：直接落到默认目录，同名自动加 (N)，路径显示在列表里 */
        char dir[512], base[256];
        if (g_recv_dir[0]) {//用户用 --recv-dir 指定的目录
            g_strlcpy(dir, g_recv_dir, sizeof(dir));
        } else if (g_last_dir[0]) {//上次用过的目录      
            g_strlcpy(dir, g_last_dir, sizeof(dir));
        } else {//用户主目录下的 Downloads
            const char *home = g_get_home_dir();
            g_snprintf(dir, sizeof(dir), "%s/Downloads", home ? home : ".");
            // 创建目录，失败退到当前目录
            if (g_mkdir_with_parents(dir, 0755) != 0) g_strlcpy(dir, ".", sizeof(dir));
        }
        g_strlcpy(g_last_dir, dir, sizeof(g_last_dir));// 记住本次目录，供下次沿用
        g_strlcpy(base, path_tail(f->name), sizeof(base)); // 取文件名的纯名字部分；空则用 "ccp-file"
        if (!base[0]) g_strlcpy(base, "ccp-file", sizeof(base));
        pick_unique_path(dir, base, f->path, sizeof(f->path));
    }
    /* 本地已有多少字节，就把服务端记录的进度向前对回到哪里——只回退，不前进 */
    if (stat(f->path, &st) == 0 && S_ISREG(st.st_mode)) local_have = (uint64_t)st.st_size;
    if (local_have > f->size) local_have = f->size;// 夹到文件总大小，防止越界
    //发送断点续传请求帧
    buf_init(&b);
    tlv_put_u64(&b, 0x01, f->fid);
    tlv_put_u8(&b, 0x02, FD_DOWNLOAD);
    tlv_put_str(&b, 0x03, f->path);
    tlv_put_u64(&b, 0x04, local_have);
    enqueue(CMD_FILE_RESUME_REQ, next_seq(), &b);
    buf_free(&b);
    //更新状态 + 提示
    f->in_flight = 1;
    f->last_move = now_ms();
    f->stage = XFER_DOWNLOADING;
    file_say(f, "请求从 %" G_GUINT64_FORMAT " 字节处下载到 %s", local_have, f->path);
}

/* 功能：发送接受/拒绝文件请求 */
static void request_file_accept(file_t *f, uint8_t accept)
{
    buf_t b;

    buf_init(&b);
    tlv_put_u64(&b, 0x01, f->fid);
    tlv_put_u8(&b, 0x02, accept);
    enqueue(CMD_FILE_ACCEPT_REQ, next_seq(), &b);
    buf_free(&b);
    if (accept && f->stage < XFER_ACCEPTED) f->stage = XFER_ACCEPTED;
}

/* 功能：发送中止文件请求 */
static void request_file_abort(file_t *f, uint16_t reason)
{
    buf_t b;

    buf_init(&b);
    tlv_put_u64(&b, 0x01, f->fid);
    tlv_put_u16(&b, 0x02, reason);
    enqueue(CMD_FILE_ABORT, next_seq(), &b);
    buf_free(&b);
}

/* 功能：请求待处理文件列表 */
static void request_file_pending(void)
{
    send_empty(CMD_FILE_PENDING_REQ);
}

/* 点「接收」先选保存位置：对话框预填默认目录和文件名，确认后才同意并下载；
 * 取消就什么都不做，文件仍留在列表里等下一次选择。 */
/* UI：保存位置对话框点确定：记录落盘路径并同意接收 */
static void file_save_response(GtkDialog *dlg, gint response, gpointer data)
{
    uint64_t fid = (uint64_t)(uintptr_t)data;
    char *path = NULL;
    const char *slash;
    file_t *f;

    if (response == GTK_RESPONSE_ACCEPT)
        path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
    gtk_widget_destroy(GTK_WIDGET(dlg));
    if (!path) return;

    /* 对话框开着的这段时间槽位可能已经没了（对端中止、缓存过期），按 fid 重新找 */
    f = file_find(fid, 0);   /* 业务：按 fid 重新找回文件槽 */
    if (!f) { g_free(path); return; }
    if (strlen(path) >= sizeof(f->path)) {
        file_say(f, "保存路径太长（超过 %d 字节），请换一个目录", (int)sizeof(f->path) - 1);   /* 业务：写文件系统提示 */
        g_free(path);
        return;
    }
    g_strlcpy(f->path, path, sizeof(f->path));
    /* 下次打开对话框时默认停在这个目录 */
    slash = strrchr(path, '/');
    if (slash && slash != path) {
        char dir[512];
        size_t n = (size_t)(slash - path);
        if (n >= sizeof(dir)) n = sizeof(dir) - 1;
        memcpy(dir, path, n);
        dir[n] = 0;
        g_strlcpy(g_last_dir, dir, sizeof(g_last_dir));
    }
    g_free(path);

    request_file_accept(f, 1);   /* 业务：发送同意接收请求(0x0604) */
    if (f->state == FS_READY || f->state == FS_DOWNLOADING) {
        file_say(f, "已同意接收 %s，开始下载到 %s", f->name, f->path);   /* 业务：写文件系统提示 */
        file_download_begin(f);   /* 业务：启动下载/续传 */
    } else {
        file_say(f, "已同意接收 %s，等对方上传完成后自动开始下载", f->name);   /* 业务：写文件系统提示 */
    }
}

/* UI：弹出接收文件的保存位置对话框（预填默认目录与文件名） */
static void file_save_dialog(file_t *f)
{
    GtkWidget *dlg;
    char dir[512], base[256];

    if (g_recv_dir[0]) {
        g_strlcpy(dir, g_recv_dir, sizeof(dir));
    } else if (g_last_dir[0]) {
        g_strlcpy(dir, g_last_dir, sizeof(dir));
    } else {
        const char *home = g_get_home_dir();
        g_snprintf(dir, sizeof(dir), "%s/Downloads", home ? home : ".");
        if (g_mkdir_with_parents(dir, 0755) != 0) g_strlcpy(dir, ".", sizeof(dir));
    }
    g_strlcpy(base, path_tail(f->name), sizeof(base));
    if (!base[0]) g_strlcpy(base, "ccp-file", sizeof(base));

    dlg = gtk_file_chooser_dialog_new("保存接收的文件", GTK_WINDOW(g_win),
                                      GTK_FILE_CHOOSER_ACTION_SAVE,
                                      "取消", GTK_RESPONSE_CANCEL,
                                      "保存", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), dir);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), base);
    g_signal_connect(dlg, "response", G_CALLBACK(file_save_response),
                     (gpointer)(uintptr_t)f->fid);
    gtk_widget_show_all(dlg);
}

/* 传输列表「操作」列里的两个动作：接收 = 选好保存位置后同意并下载；拒绝 = 丢弃这份缓存 */
/* UI：接收动作，转去弹出保存位置对话框 */
static void file_accept_now(file_t *f)
{
    if (!f || f->outgoing) return;
    file_save_dialog(f);
}

/* UI：拒绝动作，中止传输并丢弃缓存 */
static void file_reject_now(file_t *f)
{
    if (!f || f->outgoing) return;
    request_file_abort(f, FA_USER);   /* 业务：发送中止文件请求(0x0607) */
    file_say(f, "已拒绝 %s", f->name);   /* 业务：写文件系统提示 */
    file_drop(f);   /* 业务：释放该文件槽位 */
}

/* 0x0603 / 0x0612 共用的记录解析。outgoing 由 from_uid 判定，不靠调用方猜 */
/*
0x0603 CMD_FILE_OFFER_NOTIFY：S→C，别人给你发文件时的“到达通知”；
0x0612 CMD_FILE_PENDING_RESP：S→C，登录后拉「待处理文件列表」的应答（断线/重启后把没传完的文件补回来）。
*/
static void file_record(const uint8_t *el, uint16_t elen)
{
    //0x0603 CMD_FILE_OFFER_NOTIFY文件到达通知，推给接收方
    //0x0612 CMD_FILE_PENDING_RESP待处理文件列表应答
    uint64_t fid = 0, from = 0, to = 0, up = 0, down = 0, gid = 0;
    const uint8_t *name = NULL, *dig = NULL;
    uint16_t nlen = 0, dlen = 0;
    file_t *f;
    int outgoing;
    uint8_t state = 0;
    uint8_t conv_type = CT_P2P;
    uint8_t member_state = FMS_OFFERED;
    uint64_t size = 0;

    if (tlv_get_u64(el, elen, 0x01, &fid) != 1 || !fid) return;
    tlv_get_u64(el, elen, 0x02, &from);
    tlv_get_u64(el, elen, 0x03, &to);
    if (tlv_get_bytes(el, elen, 0x04, &name, &nlen) != 1) return;
    tlv_get_u64(el, elen, 0x05, &size);
    tlv_get_bytes(el, elen, 0x06, &dig, &dlen);
    tlv_get_u8(el, elen, 0x07, &state);
    tlv_get_u64(el, elen, 0x08, &up);
    tlv_get_u64(el, elen, 0x09, &down);
    if (tlv_get_u8(el, elen, 0x0B, &conv_type) != 1) conv_type = CT_P2P;
    tlv_get_u64(el, elen, 0x0C, &gid);
    tlv_get_u8(el, elen, 0x0D, &member_state);

    outgoing = (from == g_uid);// 发送者是我 → 我是发送方(1)，否则接收方(0)
    f = file_slot(fid, outgoing);// 按 fid + 角色 找/建槽位
    if (!f) {// 槽满(16)就不接管
        sys_line("文件记录已达 %d 条上限，fid=%" G_GUINT64_FORMAT " 暂未接管",
                 MAX_FILES, fid);
        return;
    }
    f->peer = outgoing ? to : from;// 单聊对端
    f->conv_type = conv_type;
    f->gid = conv_type == CT_GROUP ? gid : 0;
    f->member_state = member_state;
    f->size = size;
    if (nlen >= sizeof(f->name)) nlen = sizeof(f->name) - 1;
    memcpy(f->name, name, nlen);
    f->name[nlen] = 0;
    if (dlen == 32) memcpy(f->digest, dig, 32);
    f->state = state;
    f->offset = outgoing ? up : down;

    if (outgoing) {//我是上传者
        /* 重启后本地路径丢失：同名的 --do 发文件 记录还在，就把路径接回去 */
        file_t *old = file_named_slot(f->name);
        if (!f->path[0] && old && old != f) {
            g_strlcpy(f->path, old->path, sizeof(f->path));//把 old 的本地路径安全拷贝给 f。有了源文件路径，f 才能读取文件、续传上传。
            file_drop(old);//old 释放
        }
        if (state == FS_UPLOADING) {// 服务端还在接收这个文件的上传，尚未传完
            if (f->offset > 0)
                file_say(f, "服务端已收到 %" G_GUINT64_FORMAT " 字节，等待续传", f->offset);
            if (f->path[0] && f->stage < XFER_UPLOADING) {
                f->stage = XFER_TOUPLOAD;//待上传
                if (g_authed)
                    push_io(IO_HASH, (int)(f - g_files), f->fid, f->path, 0, f->size, NULL, 0);
            }
        //服务端已完整收到这份文件、就绪可下载），且本地阶段还没到 XFER_SENTDONE，单聊,群
        } else if (state == FS_READY && f->stage < XFER_SENTDONE) {
            f->stage = XFER_SENTDONE;
            file_say(f, "文件 %s 已在服务端就绪，等待群成员下载", f->name);
        } else if (state == FS_DOWNLOADING) {
            file_say(f, "对方正在下载 %s（已传 %" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT "）",
                     f->name, f->offset, f->size);
        }
        return;
    }

    /* 群文件里我自己已经下载完或拒绝过，就不再弹窗 */
    if (f->conv_type == CT_GROUP &&
        (member_state == FMS_DONE || member_state == FMS_REJECTED)) {
        file_drop(f);
        return;
    }

    if (state == FS_UPLOADING) {
        /* 发送端先整份传进服务端缓存，这时还不该让接收方表态 */
        char who[64];
        sender_name(f->peer, who, sizeof(who));
        file_say(f, "%s 正在上传文件 %s（%" G_GUINT64_FORMAT " 字节），上传完成后可在文件传输列表里接收或拒绝",
                 who, f->name, f->size);
    } else if (state == FS_READY) {//文件已完整到达服务端
        if (g_auto_accept_file || f->stage >= XFER_ACCEPTED ||
            (f->conv_type == CT_GROUP && member_state == FMS_ACCEPTED)) {
            if (f->stage < XFER_ACCEPTED) request_file_accept(f, 1);
            /* 已经在下/已下完就别再起一次续传，否则会和服务端重发同一批分块 */
            if (f->stage < XFER_DOWNLOADING && !f->in_flight) file_download_begin(f);
        } else {
            file_say(f, "文件 %s 已就绪，请在文件传输列表里点「接收」或「拒绝」", f->name);
        }
    } else if (state == FS_DOWNLOADING) {//之前下载过但没下完
        file_say(f, "检测到未完成的下载 %s，服务端记录 %" G_GUINT64_FORMAT " 字节",
                 f->name, f->offset);
        if (!f->in_flight && f->stage < XFER_DOWNLOADING) file_download_begin(f);
    }
}

/* 功能：解析文件记录列表 */
static void file_items(ev_t *e, uint8_t list_tag)
{
    const uint8_t *lv = NULL;
    uint16_t ll = 0;
    int n, i;

    if (tlv_get_list(e->body, e->blen, list_tag, &lv, &ll) != 1) return;
    n = tlv_list_count(lv, ll);
    for (i = 0; i < n; i++) {
        const uint8_t *el = NULL;
        uint16_t elen = 0;
        if (tlv_list_elem(lv, ll, i, &el, &elen) == 1) file_record(el, elen);
    }
}

/* 功能：处理文件发送应答（收到服务端对文件要约(offer)的应答） */
static void handle_file_offer_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;// 默认失败码（万一解析缺失，按失败处理，安全兜底）
    uint64_t fid = 0;
    file_t *f = file_offering_slot();//取「本端正处于要约中(XFER_OFFERING)」的那个发送槽

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    tlv_get_u64(e->body, e->blen, 0x02, &fid);
    if (rc != RC_OK) { file_fail(f, rc_text(rc)); return; }//失败：标记失败并释放槽
    if (!f || !fid) return;//没有槽 或 没拿到 fid → 放弃
    f->fid = fid;                 // 记下服务端分配的 fid（后续所有帧都用它认这个文件）
    f->state = FS_UPLOADING;      // 客户端镜像的服务端状态 = 上传中
    f->stage = XFER_UPLOADING;    // 本端阶段 = 上传中
    f->offset = 0;                // 上传偏移从 0 开始（全新上传，不是续传）
    if (f->conv_type == CT_GROUP) {//群文件提示
        file_say(f, "已向群 #%" G_GUINT64_FORMAT " 提交文件 %s（fid=%" G_GUINT64_FORMAT
                    "），开始上传到服务端缓存", f->gid, f->name, fid);
    } else {//单聊提示
        char who[64];
        sender_name(f->peer, who, sizeof(who));//把对方 uid 解析成名字
        file_say(f, "已向 %s 提交文件 %s（fid=%" G_GUINT64_FORMAT "），开始上传到服务端缓存",
                 who, f->name, fid);
    }
    file_upload_step(f);
}

/* 功能：处理文件接受应答 */
static void handle_file_accept_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    uint64_t fid = 0;
    file_t *f;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    tlv_get_u64(e->body, e->blen, 0x02, &fid);
    /* 0x060B 既是我发 0x0604 的应答，也是服务端在对方同意后推给我的通知，只能按 fid+角色分 */
    f = file_find(fid, 1);
    if (f) {
        if (rc != RC_OK) { file_fail(f, rc_text(rc)); return; }//失败：标记失败并释放槽
        /* 上传早在 0x0602 之后就开始了，这里只表示对方已同意；群成员的表态另有提示 */
        if (f->conv_type != CT_GROUP) file_say(f, "对方已同意接收 %s", f->name);//单聊才提示
        return;
    }
    f = file_find(fid, 0);
    if (!f) return;
    if (rc == RC_FILE_REJECTED) file_say(f, "已拒绝 %s 的文件传输", f->name);
    else if (rc == RC_OK) file_say(f, "已同意接收 %s", f->name);
    else file_fail(f, rc_text(rc));
}

/* 功能：处理断点续传应答 */
static void handle_file_resume_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY, window = 1;
    uint64_t offset = 0, fid = 0;
    uint8_t direction = 0;
    const uint8_t *lv = NULL;
    uint16_t ll = 0;
    file_t *f;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    tlv_get_u8(e->body, e->blen, 0x03, &direction);
    tlv_get_u64(e->body, e->blen, 0x04, &offset);
    tlv_get_u16(e->body, e->blen, 0x05, &window);
    /* 0x060A 不带 fid，只能从 0x02 的 file 记录里取——fid 才是本端认领传输的唯一主键 */
    if (tlv_get_list(e->body, e->blen, 0x02, &lv, &ll) == 1) {// 取 0x02 的 file 记录列表
        const uint8_t *el = NULL;
        uint16_t elen = 0;
        if (tlv_list_elem(lv, ll, 0, &el, &elen) == 1) tlv_get_u64(el, elen, 0x01, &fid);// 从元素里读出 0x01=fid
    }
    f = file_find(fid, direction == FD_UPLOAD ? 1 : 0);
    if (!f) return;
    if (rc != RC_OK) { file_fail(f, rc_text(rc)); return; }
    f->offset = offset;
    f->in_flight = 0;
    if (direction == FD_UPLOAD) {// 上传方向：我是发送方，继续续传上传
        f->stage = XFER_UPLOADING;
        file_say(f, "从 %" G_GUINT64_FORMAT " 字节处续传上传（窗口 %u）", offset, (unsigned)window);
        file_upload_step(f);
    } else {// 下载方向：我是接收方，服务端将主动下发
        f->stage = XFER_DOWNLOADING;
        file_say(f, "服务端从 %" G_GUINT64_FORMAT " 字节处开始下发（窗口 %u）",
                 offset, (unsigned)window);
    }
}

/* 功能：处理收到的文件分块 */
static void handle_file_data(ev_t *e)
{
    uint64_t fid = 0, offset = 0;
    uint8_t direction = 0, last = 0;
    const uint8_t *data = NULL;
    uint16_t dlen = 0;
    file_t *f;

    if (tlv_get_u64(e->body, e->blen, 0x01, &fid) != 1 ||
        tlv_get_u8(e->body, e->blen, 0x02, &direction) != 1 ||
        tlv_get_u64(e->body, e->blen, 0x03, &offset) != 1 ||
        tlv_get_u8(e->body, e->blen, 0x04, &last) != 1 ||
        tlv_get_bytes(e->body, e->blen, 0x05, &data, &dlen) != 1) return;
    if (direction != FD_DOWNLOAD) return;
    f = file_find(fid, 0);
    if (!f || f->paused) return;
    /* 一致性校验：阶段必须在"下载中"、offset 必须精确等于本地已确认偏移(连续)、不越界、
       last 标志必须与"本块是否正好到文件末尾(offset+dlen==size)"一致 */
    if (f->stage != XFER_DOWNLOADING || offset != f->offset || offset > f->size ||
        (uint64_t)dlen > f->size - offset || ((last != 0) != (offset + dlen == f->size))) {
        file_fail(f, "分块偏移与本地进度不一致，已中止本次下载");
        return;
    }
    f->in_flight = 1;// 标记"本块正在处理中"（写盘完成回 ACK 前不再处理新块）
    f->last_move = now_ms();// 更新活动时间戳（供超时判断）
    push_io(IO_WRITE, (int)(f - g_files), fid, f->path, offset, 0, data, dlen);
}

/* 功能：处理文件分块应答（上传） */

//CMD_FILE_DATA_ACK 不是「只有上传才有」，它是一个双向命令
// ——正常下载时客户端确实主要「收 data、发 ACK」，但服务端在下载方向也会反过来给客户端发一条 ACK，用来「纠正/暂停」。
// 这个函数保留 FD_DOWNLOAD 分支，就是为了收这种反向的纠正信号。
static void handle_file_data_ack(ev_t *e)
{
    uint64_t fid = 0, offset = 0;
    uint8_t direction = 0;
    uint16_t rc = RC_OK;
    file_t *f;

    if (tlv_get_u64(e->body, e->blen, 0x01, &fid) != 1 ||
        tlv_get_u8(e->body, e->blen, 0x02, &direction) != 1 ||
        tlv_get_u64(e->body, e->blen, 0x03, &offset) != 1) return;
    tlv_get_u16(e->body, e->blen, 0x05, &rc);
    f = file_find(fid, direction == FD_UPLOAD ? 1 : 0);
    if (!f) return;
    //下载方向
    if (direction == FD_DOWNLOAD) {
        if (rc == RC_OK) return;
        /* 服务端只会用 RC_FILE_OFFSET 纠正进度，不重发；留给下次 0x0611+0x0609 */
        f->in_flight = 0;// 清"在途"标志
        f->stage = XFER_ACCEPTED;// 阶段退回"已接受"，等重新登录后从待处理文件续传
        file_say(f, "下载被服务端暂停：%s，重新登录后可从待处理文件续传", rc_text(rc));
        return;
    }
    //上传方向
    if (!f->in_flight || f->stage != XFER_UPLOADING) return;//// 不在途/不在上传阶段 → 忽略（防过期/重复 ACK 误推进）
    f->in_flight = 0;// 本块已被确认，清在途标志
    if (rc != RC_OK || offset > f->size) { file_fail(f, rc_text(rc)); return; }// 失败或偏移越界 → 中止上传
    f->offset = offset;// 采用服务端确认的新偏移，推进断点
    {
        char st[96];
        g_snprintf(st, sizeof(st), "上传中 %" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT,
                   f->offset, f->size);
        set_status(st);
    }
    if (g_stop_chunks && f->offset / FCHUNK >= (uint64_t)g_stop_chunks) {//传到第 N 块就停
        file_say(f, "已按 --stop-chunks 停在 %" G_GUINT64_FORMAT " 字节处", f->offset);
        f->paused = 1;//标记暂停
        file_stop_and_quit();// 停止并退出
        return;
    }
    file_upload_step(f);
}

/* 功能：处理文件完成应答 */
static void handle_file_complete_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    uint64_t fid = 0;
    const uint8_t *calc = NULL;
    uint16_t clen = 0;
    uint8_t state = 0;
    file_t *f;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    tlv_get_u64(e->body, e->blen, 0x02, &fid);
    tlv_get_bytes(e->body, e->blen, 0x03, &calc, &clen);
    tlv_get_u8(e->body, e->blen, 0x04, &state);
    (void)calc;                    // 显式忽略：客户端此处不比对该摘要（结果已由 rc 体现）
    (void)clen;                    // 同上；用 (void) 消除"未使用变量"编译警告
    /* 同一个 0x060C 有两个身份：发送方的 complete 应答（带 0x04 state），
     * 以及接收方的下载完成通知（服务端在下最后一个块时主动发，只有 0x01..0x03）。 */
    f = file_find(fid, 1);
    if (f) {
        if (rc != RC_OK) { file_fail(f, rc_text(rc)); return; }
        f->state = state ? state : FS_READY;
        f->stage = XFER_SENTDONE;// 本端阶段=发送完成
        f->in_flight = 0;
        file_say(f, "服务端重算 SHA-256 通过，文件 %s 已可下载", f->name);
        return;
    }
    f = file_find(fid, 0);         // 发送方找不到，再按"我是接收方"找
    if (!f) return;                // 两个角色都没有 → 与本端无关，忽略
    if (rc != RC_OK) { file_fail(f, rc_text(rc)); return; }  // 有错误 → 失败收尾
    f->stage = XFER_VERIFY;        // 本端阶段=校验中（我要本地自校验）
    f->in_flight = 1;              // 标记在途（等本地重算完成再推进）
    f->last_move = now_ms();       // 更新活动时间戳（超时判断）
    push_io(IO_HASH, (int)(f - g_files), fid, f->path, 0, f->size, NULL, 0);
}

/* 功能：处理文件中止通知 */
static void handle_file_abort(ev_t *e)
{
    uint64_t fid = 0;
    uint16_t reason = FA_USER;
    file_t *f;

    tlv_get_u64(e->body, e->blen, 0x01, &fid);
    tlv_get_u16(e->body, e->blen, 0x02, &reason);
    f = file_find(fid, 1);
    if (!f) f = file_find(fid, 0);
    if (!f) return;
    file_say(f, "文件 %s 传输中止：%s", f->name, fa_text(reason));
    file_drop(f);
}

/* 功能：处理待处理文件列表应答 */
static void handle_file_pending_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    if (rc != RC_OK) { sys_line("待处理文件列表拉取失败：%s", rc_text(rc)); return; }
    file_items(e, 0x02);
    sys_line("待处理文件列表同步完成");
}

/* 功能：处理下载完成通知 */
static void handle_file_done(ev_t *e)
{
    uint64_t fid = 0, ms = 0, member = 0;
    file_t *f;

    tlv_get_u64(e->body, e->blen, 0x01, &fid);
    tlv_get_u64(e->body, e->blen, 0x02, &ms);
    tlv_get_u64(e->body, e->blen, 0x03, &member);
    f = file_find(fid, 1);
    if (!f) return;
    if (f->conv_type == CT_GROUP) {
        char who[64];
        if (!member) return;
        sender_name(member, who, sizeof(who));
        /* 群文件要等其他成员也处理完，槽位留着继续显示进度 */
        file_say(f, "群成员 %s 已下载完 %s（%" G_GUINT64_FORMAT "）", who, f->name, ms);
        return;
    }
    file_say(f, "对方已下载完 %s（服务端缓存已清理，%" G_GUINT64_FORMAT "）",
             f->name, ms);
    file_drop(f);
}

/* 服务端在多处分叉里「什么都不回」（见 docs/spec-wire-file.md），只能靠本端超时收尾。
 * 超时只丢本地槽位，不发 0x0608——服务端记录留在库里，重新登录还能续传。 */
static gboolean file_tick(gpointer data)
{
    uint64_t now = now_ms();
    int i;

    (void)data;
    for (i = 0; i < MAX_FILES; i++) {
        file_t *f = &g_files[i];
        if (f->used && f->in_flight && f->last_move && now - f->last_move > 20000) {
            file_say(f, "本地等待 %" G_GUINT64_FORMAT " 秒无响应，放弃本轮传输；"
                        "服务端记录仍在，重新登录可续传", (now - f->last_move) / 1000);
            f->in_flight = 0;
            file_drop(f);
        }
    }
    return G_SOURCE_CONTINUE;
}

/* ---------------- 文件传输列表 ---------------- */

enum { XC_NAME, XC_DIR, XC_STATE, XC_ACT, N_XFER_COLS };

/* 第 i 行对应 g_files 的哪个槽位：点「操作」列时据此找回文件 */
static int g_xfer_row_file[MAX_FILES];
static GtkTreeViewColumn *g_xfer_act_col;

/* UI：把文件传输状态机枚举翻成中文状态文案 */
static const char *stage_text(const file_t *f)
{
    if (f->outgoing) {
        switch (f->stage) {
        case XFER_OFFERING: return "提交中";
        case XFER_TOUPLOAD:
        case XFER_UPLOADING: return "上传中";
        case XFER_SENTDONE:
            return f->conv_type == CT_GROUP ? "已上传，等待群成员下载" : "已上传，等待对方下载";
        default: return "等待中";
        }
    }
    switch (f->stage) {
    case XFER_ACCEPTED: return "已同意，准备下载";
    case XFER_DOWNLOADING: return f->paused ? "已暂停" : "下载中";
    case XFER_VERIFY: return "校验中";
    case XFER_DONE: return "已完成";
    default: return f->state == FS_UPLOADING ? "对方上传中" : "等待接收或拒绝";
    }
}

/* 方向列要写清对象：发给哪个好友/哪个群；接收的是谁发来的、属于哪个群 */
/* UI：生成传输列表「方向」列文案（发给谁 / 谁发来） */
static void dir_text(const file_t *f, char *out, size_t cap)
{
    char who[96];

    if (f->conv_type == CT_GROUP) {
        group_t *gp = group_find(f->gid);   /* 业务：按 gid 查群组名 */
        const char *gn = gp ? gp->name : "群聊";
        if (f->outgoing) {
            g_snprintf(out, cap, "发给 群「%s」", gn);
        } else {
            sender_name(f->peer, who, sizeof(who));   /* 业务：uid 转显示名 */
            g_snprintf(out, cap, "接收 群「%s」里 %s 发来", gn, who);
        }
    } else if (f->outgoing) {
        friend_t *fr = friend_find(f->peer);   /* 业务：按 uid 查好友 */
        if (fr) friend_label(fr, who, sizeof(who));   /* 业务：生成好友显示名（备注/昵称/账号） */
        else g_snprintf(who, sizeof(who), "uid %" G_GUINT64_FORMAT, f->peer);
        g_snprintf(out, cap, "发给 %s", who);
    } else {
        sender_name(f->peer, who, sizeof(who));   /* 业务：uid 转显示名 */
        g_snprintf(out, cap, "接收 %s 发来", who);
    }
}

/* 只有「服务端已就绪、我还没表态」的接收文件才给按钮 */
/* UI：判断该文件是否应显示「接收/拒绝」操作 */
static int file_can_decide(const file_t *f)
{
    if (f->outgoing || f->stage >= XFER_ACCEPTED) return 0;
    return f->state == FS_READY || f->state == FS_DOWNLOADING;
}

/* UI：整表重建底部文件传输列表（文件名/方向/进度/操作） */
static void refresh_transfer_list(void)
{
    int i, row = 0;

    if (!g_xfer_store) return;
    gtk_list_store_clear(g_xfer_store);
    for (i = 0; i < MAX_FILES; i++) {
        file_t *f = &g_files[i];
        char dir[160], line[640];
        GtkTreeIter it;
        if (!f->used || !f->fid) continue;
        dir_text(f, dir, sizeof(dir));
        if (!f->outgoing && f->path[0])
            g_snprintf(line, sizeof(line),
                       "%s（%" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT " 字节）→ %s",
                       stage_text(f), f->offset, f->size, f->path);
        else
            g_snprintf(line, sizeof(line),
                       "%s（%" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT " 字节）",
                       stage_text(f), f->offset, f->size);
        gtk_list_store_append(g_xfer_store, &it);
        gtk_list_store_set(g_xfer_store, &it,
                           XC_NAME, f->name, XC_DIR, dir, XC_STATE, line,
                           XC_ACT, file_can_decide(f) ? "[接收]  [拒绝]" : "", -1);
        if (row < MAX_FILES) g_xfer_row_file[row] = i;
        row++;
    }
}

/* 点「操作」列：前半格是「接收」（先选保存位置再下载），后半格是「拒绝」 */
/* UI：点传输列表「操作」列，左半触发接收、右半触发拒绝 */
static gboolean on_xfer_button_press(GtkWidget *view, GdkEventButton *ev, gpointer data)
{
    GtkTreePath *path = NULL;
    GtkTreeViewColumn *col = NULL;
    gint cx = 0, cy = 0;
    int row, idx, width;
    file_t *f;

    (void)data;
    if (ev->type != GDK_BUTTON_PRESS || ev->button != 1) return FALSE;
    if (!g_xfer_act_col ||
        !gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(view), (gint)ev->x, (gint)ev->y,
                                       &path, &col, &cx, &cy) || col != g_xfer_act_col) {
        if (path) gtk_tree_path_free(path);
        return FALSE;
    }
    row = gtk_tree_path_get_indices(path)[0];
    gtk_tree_path_free(path);
    if (row < 0 || row >= MAX_FILES) return FALSE;
    idx = g_xfer_row_file[row];
    if (idx < 0 || idx >= MAX_FILES) return FALSE;
    f = &g_files[idx];
    if (!f->used || !file_can_decide(f)) return FALSE;
    width = gtk_tree_view_column_get_width(col);
    if (cx < width / 2) file_accept_now(f);
    else file_reject_now(f);
    refresh_transfer_list();
    return TRUE;
}

/* 功能：定时刷新传输列表 */
static gboolean xfer_tick(gpointer data)
{
    (void)data;
    refresh_transfer_list();
    return G_SOURCE_CONTINUE;
}

/* EV_IO：工作线程做完哈希/读块/写块后回到主线程推进状态机 */
/* 关连接必须排在最后一个 0x0606/0x0607 之后：worker 一旦发现 g_want_link=0 就先关 socket，
 * 同一批还没发出去的帧会被丢弃，服务端记录的进度就比本地少一块。 */
static gboolean stop_link_tick(gpointer data)
{
    (void)data;
    g_want_link = 0;
    return G_SOURCE_REMOVE;
}

/* 功能：中止所有文件并退出 */
static void file_stop_and_quit(void)
{
    static int armed;
    if (armed) return;
    armed = 1;
    g_timeout_add(700, stop_link_tick, NULL);
    g_timeout_add(1500, quit_tick, NULL);
}

/* 功能：处理工作线程 IO 完成事件 */
static void handle_io(ev_t *e)
{
    file_t *f = (e->io_index >= 0 && e->io_index < MAX_FILES && g_files[e->io_index].used)
                ? &g_files[e->io_index] : NULL;// 按事件里的槽位下标取 file_t；下标非法或槽位空闲则 NULL

    if (f && e->io_fid && f->fid != e->io_fid) f = NULL;// 二次核对：fid 对不上说明槽位已被别的传输占用 → 丢弃结果
    if (!e->io_ok) {
        if (e->io_kind == IO_WRITE) file_fail(f, "本地写盘或刷新失败，未确认该分块");
        else file_fail(f, e->io_kind == IO_HASH ? "本地文件读取失败，无法计算摘要"
                                                : "本地分块读取失败");
        return;
    }
    switch (e->io_kind) {
        /*
        发送方分两种——没有 fid 是「上传前算摘要→发 0x0601 要约」；已有 fid 是「续传前重算→比对一致才发 0x0609 续传」。
        接收方则是「下载完成后本地重算校验→一致就标记完成并释放槽位」。
        */
    case IO_HASH://摘要计算完成
        if (!f) return;
        if (f->outgoing) {// 我是发送方
            if (!f->fid) {// 还没有 fid → 这是"上传前本地算哈希"，接着发要约
                memcpy(f->digest, e->body, 32);// 存下摘要
                f->stage = XFER_OFFERING;
                buf_t b;
                buf_init(&b);
                if (f->conv_type == CT_GROUP) {
                    tlv_put_u8(&b, 0x06, CT_GROUP);
                    tlv_put_u64(&b, 0x07, f->gid);
                } else {
                    tlv_put_u64(&b, 0x01, f->peer);
                }
                tlv_put_str(&b, 0x02, f->name);
                tlv_put_u64(&b, 0x03, f->size);
                tlv_put_bytes(&b, 0x04, f->digest, 32);
                tlv_put_u8(&b, 0x05, FM_RELAY);
                enqueue(CMD_FILE_OFFER_REQ, next_seq(), &b);
                buf_free(&b);
                if (f->conv_type == CT_GROUP)
                    sys_line("摘要完成，已向群 #%" G_GUINT64_FORMAT " 发 0x0601 文件要约", f->gid);
                else
                    sys_line("摘要完成，已发 0x0601 要约给 uid=%" G_GUINT64_FORMAT, f->peer);
                return;// 要约已发，结束
            }
            /* 续传前必须确认本地文件还是当年那一份 */
            if (memcmp(f->digest, e->body, 32) != 0) {
                file_fail(f, "本地文件与要约摘要不一致，不能续传");
                return;
            }
            {
                buf_t b;
                buf_init(&b);
                tlv_put_u64(&b, 0x01, f->fid);
                tlv_put_u8(&b, 0x02, FD_UPLOAD);
                enqueue(CMD_FILE_RESUME_REQ, next_seq(), &b);
                buf_free(&b);
                f->stage = XFER_TOUPLOAD;// 阶段=待上传
                file_say(f, "摘要一致，发 0x0609 请求从服务端记录处续传上传");
            }
            return;
        }
        if (f->stage != XFER_VERIFY) return;// 我是接收方：只有"校验中"阶段才算合法
        f->in_flight = 0;// 校验完成，清在途标志
        if (memcmp(f->digest, e->body, 32) != 0) {// 本地重算哈希 vs 服务端摘要
            file_fail(f, "本地 SHA-256 与服务端摘要不一致，文件不可信");
            return;
        }
        f->stage = XFER_DONE;// 校验通过 → 完成
        f->state = FS_COMPLETED;// 状态镜像=完成
        file_say(f, "已保存 %s 到 %s（%" G_GUINT64_FORMAT " 字节，SHA-256 校验通过）",
                 f->name, f->path, f->size);
        set_status("文件接收完成");
        file_drop(f);
        break;
    case IO_READ: {//读到一个上传分块
        buf_t b;
        uint64_t next;
        uint8_t last;
        if (!f || f->stage != XFER_UPLOADING) return;// 不在上传阶段 → 忽略
        next = f->offset + e->io_dlen;// 读完后的偏移
        last = (next == f->size) ? 1 : 0;// 是否到达文件末尾（最后一块标志）
        buf_init(&b);
        tlv_put_u64(&b, 0x01, f->fid);
        tlv_put_u8(&b, 0x02, FD_UPLOAD);
        tlv_put_u64(&b, 0x03, f->offset);
        tlv_put_u8(&b, 0x04, last);
        tlv_put_bytes(&b, 0x05, e->body, e->io_dlen);
        enqueue(CMD_FILE_DATA, next_seq(), &b);// 发 0x0605 数据块
        buf_free(&b);
        f->last_move = now_ms();// 更新活动时间（超时判断）
        break;
    }
    case IO_WRITE: {//一个下载分块写盘完成
        buf_t b;
        if (!f || f->stage != XFER_DOWNLOADING) return;// 不在下载阶段 → 忽略
        f->offset = e->io_a;// 采用写入后的新偏移
        f->in_flight = 0;// 本块处理完，清在途
        buf_init(&b);
        tlv_put_u64(&b, 0x01, f->fid);
        tlv_put_u8(&b, 0x02, FD_DOWNLOAD);
        tlv_put_u64(&b, 0x03, f->offset);
        tlv_put_u16(&b, 0x04, CCP_WINDOW_DEF);
        tlv_put_u16(&b, 0x05, RC_OK);
        enqueue(CMD_FILE_DATA_ACK, next_seq(), &b);// 回 0x0606 ACK，向服务端要下一块
        buf_free(&b);
        {
            char st[96];
            g_snprintf(st, sizeof(st), "下载中 %" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT,
                       f->offset, f->size);
            set_status(st);
        }
        if (g_stop_chunks && f->offset / FCHUNK >= (uint64_t)g_stop_chunks) {
            f->paused = 1;   /* 已确认这一块，但不再确认后续块：服务端自然停下 */
            file_say(f, "已按 --stop-chunks 停在 %" G_GUINT64_FORMAT " 字节，保留部分文件用于续传",
                     f->offset);
            file_stop_and_quit();
            return;
        }
        break;
    }
    default:
        break;
    }
}



/* ---------------- 界面刷新 ---------------- */

/* UI：更新底部状态栏文字 */
static void set_status(const char *text)
{
    if (g_status) gtk_label_set_text(GTK_LABEL(g_status), text);
}

/* UI：刷新顶部登录状态文字，并按登录态批量启用/禁用控件 */
static void refresh_profile(void)
{
    char line[256];
    if (g_authed)
        g_snprintf(line, sizeof(line), "已登录  uid=%" G_GUINT64_FORMAT "  账号=%s  昵称=%s",
                   g_uid, g_account, g_nickname);
    else if (g_connected)
        g_snprintf(line, sizeof(line), "已连接，未登录");
    else
        g_snprintf(line, sizeof(line), "未连接");
    gtk_label_set_text(GTK_LABEL(g_profile), line);
    gtk_widget_set_sensitive(g_btn_login, g_connected && !g_authed);
    gtk_widget_set_sensitive(g_btn_reg, g_connected && !g_authed);
    gtk_widget_set_sensitive(g_btn_logout, g_authed);
    gtk_widget_set_sensitive(g_btn_send, g_authed);
    gtk_widget_set_sensitive(g_btn_file, g_authed);
    gtk_widget_set_sensitive(g_btn_pending, g_authed);
    gtk_widget_set_sensitive(g_input, g_authed);
    gtk_widget_set_sensitive(g_btn_addf, g_authed);
    gtk_widget_set_sensitive(g_btn_delf, g_authed);
    gtk_widget_set_sensitive(g_btn_alias, g_authed);
    gtk_widget_set_sensitive(g_btn_refresh, g_authed);
    gtk_widget_set_sensitive(g_btn_gnew, g_authed);
    gtk_widget_set_sensitive(g_btn_grename, g_authed);
    gtk_widget_set_sensitive(g_btn_ginvite, g_authed);
    gtk_widget_set_sensitive(g_btn_gmember, g_authed);
    gtk_widget_set_sensitive(g_btn_gleave, g_authed);
    gtk_widget_set_sensitive(g_btn_gdisband, g_authed);
    gtk_widget_set_sensitive(g_acc, !g_authed);
    gtk_widget_set_sensitive(g_pass, !g_authed);
    gtk_widget_set_sensitive(g_nick, !g_authed);
}

/* UI：链路状态变化：刷新连接按钮与登录信息，并写系统消息 */
static void on_link_changed(int up)
{
    g_connected = up;
    g_authed = 0;
    memset(g_bg_info_reqs, 0, sizeof(g_bg_info_reqs));
    g_waiting_login = 0;
    gtk_widget_set_sensitive(g_btn_conn, TRUE);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g_btn_conn), up ? TRUE : FALSE);
    gtk_button_set_label(GTK_BUTTON(g_btn_conn), up ? "断开" : "连接");
    refresh_profile();
    sys_line(up ? "TCP 连接已建立" : "连接已断开");
}

/* 功能：显示一条消息条目 */
static void msg_item_show(const uint8_t *elem, uint16_t elen, int offline)
{
    uint64_t msg_id = 0, conv_id = 0, from_uid = 0, send_ms = 0;
    uint8_t conv_type = CT_P2P, msg_type = MT_TEXT;
    const uint8_t *content = NULL;
    uint16_t clen = 0;
    session_t *s;
    char head[128], body[4200], title[160];

    tlv_get_u64(elem, elen, 0x01, &msg_id);
    tlv_get_u8(elem, elen, 0x02, &conv_type);
    tlv_get_u64(elem, elen, 0x03, &conv_id);
    tlv_get_u64(elem, elen, 0x04, &from_uid);
    tlv_get_u8(elem, elen, 0x05, &msg_type);
    tlv_get_u64(elem, elen, 0x07, &send_ms);
    if (tlv_get_bytes(elem, elen, 0x06, &content, &clen) != 1 || !content) return;
    if (clen >= sizeof(body)) clen = sizeof(body) - 1;// 截断到缓冲上限
    memcpy(body, content, clen);// 拷入本地正文缓冲（TLV 字节串无 '\0'）
    body[clen] = 0;

    if (msg_type != MT_TEXT && msg_type != MT_EMOJI)// 非文本/表情类型（如文件、图片）
        g_snprintf(body + strlen(body), sizeof(body) - strlen(body), "（非文本消息 type=0x%02X）", msg_type);

    if (conv_type == CT_GROUP) {
        group_t *g = group_find(conv_id);
        if (g) g_snprintf(title, sizeof(title), "群聊 · %s", g->name);
        else g_snprintf(title, sizeof(title), "群聊 #%" G_GUINT64_FORMAT, conv_id);
        s = session_get(SS_GROUP, conv_id, 1);
        /* 发送者非好友且昵称缓存未命中时强制补拉，其余情况按群加载状态触发 */
        ensure_group_nicks(conv_id,
                           (from_uid != g_uid && !friend_find(from_uid) && !nick_cache_find(from_uid)) ? 1 : 0);
    } else {
        /* 私聊会话键与 Windows 参考端一致：自己发出的用 conv_id（对方），收到别人的用 from_uid */
        uint64_t peer = (from_uid == g_uid) ? conv_id : from_uid;
        friend_t *f = friend_find(peer);
        if (f) friend_label(f, title, sizeof(title));
        else g_snprintf(title, sizeof(title), "私聊 #%" G_GUINT64_FORMAT, peer);
        s = session_get(SS_FRIEND, peer, 1);
    }
    if (!s) return;// 会话槽满等 → 放弃
    session_set_title(s, title);// 更新会话标题
    session_add_line(s, from_uid, offline, body, 0, 0, send_ms);// 追加一条记录：发送者=from_uid、非自己发(self=0)、普通消息(sys=0)
    if (g_cur_session != (int)(s - g_sessions)) {// 当前显示的不是这个会话
        s->unread++;                                      //   未读数+1
        if (conv_type == CT_GROUP) refresh_group_list();  //   刷新群列表角标
        else                       refresh_friend_list(); //   刷新好友列表角标
        /* 还停在系统消息页时直接切进有消息的会话，否则新消息只体现为角标 */
        if (g_sessions[g_cur_session].kind == SS_LOG) {   //   若当前在"系统消息"页
            g_cur_session = (int)(s - g_sessions);        //     直接切到该会话
            render_session();
        }
    } else {                                              // 当前正显示这个会话 → 即时追加渲染
        line_t *ln = g_ptr_array_index(s->lines, s->lines->len - 1);  // 取刚加的最后一行
        line_head(ln, head, sizeof(head));                // 生成发送者抬头（"我"/张三/[离线]…）
        log_view_append(head, body, 0, 0, ln->ms);        // 追加到聊天视图
    }
    ack_offline(offline ? CMD_OFFLINE_ACK : CMD_CHAT_RECV_ACK, msg_id);  // 回执：在线消息回CHAT_RECV_ACK、离线补投回OFFLINE_ACK
}

/* 功能：处理消息列表元素 */
static void handle_list_items(ev_t *e, uint8_t list_tag, int offline)
{
    const uint8_t *lv = NULL;
    uint16_t ll = 0;
    int n, i;
    if (tlv_get_list(e->body, e->blen, list_tag, &lv, &ll) != 1) return;
    n = tlv_list_count(lv, ll);
    for (i = 0; i < n; i++) {
        const uint8_t *elem = NULL;
        uint16_t elen = 0;
        if (tlv_list_elem(lv, ll, i, &elem, &elen) != 1) continue;
        msg_item_show(elem, elen, offline);
    }
}

/*
request_salt_login()  → 发 CMD_SALT_REQ(0x010C, 带账号)
      ↓
【handle_salt_resp】  ← 收 CMD_SALT_RESP(0x010D, rc + 16字节盐)   ※本函数
      ↓ 保存 g_salt 后调用 do_login()
do_login()            → digest_of(salt, password) 算 32 字节摘要 → 发 CMD_LOGIN_REQ
      ↓
handle_login_resp()   ← 校验通过 → g_authed=1、拿会话密钥 skey
*/

/* 功能：处理取盐应答 */
static void handle_salt_resp(ev_t *e)
{
    uint16_t rc = RC_BAD_PARAM;      // 结果码（默认参数错误兜底）
    const uint8_t *salt = NULL;      // 指向应答里的盐值
    uint16_t slen = 0;               // 盐长度

    tlv_get_u16(e->body, e->blen, 0x01, &rc);   // 解析 0x01=结果码
    if (rc != RC_OK) {                          // ① 取盐失败
        g_waiting_login = 0;                    //    清"正在登录"标志（登录流程中止）
        g_snprintf(e->text, sizeof(e->text), "取盐失败：%s", rc_text(rc));  // 拼错误文案
        set_status(e->text);                    //    显示到状态栏
        return;
    }
    if (tlv_get_bytes(e->body, e->blen, 0x02, &salt, &slen) != 1 || slen != 16) {  // ② 解析 0x02=盐值，且必须恰好 16 字节
        g_waiting_login = 0;                    //    格式不对 → 清标志
        set_status("取盐响应缺少 16 字节盐值");    //    报错
        return;
    }
    memcpy(g_salt, salt, 16);   // ③ 保存盐到全局 g_salt[16]
    g_salt_len = 16;            //    记录盐长度
    do_login();                 // ④ 继续登录：用盐 + 密码算摘要，发登录请求
}

/* 功能：处理注册应答 */
static void handle_register_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    uint64_t uid = 0;
    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    if (rc == RC_OK) {
        tlv_get_u64(e->body, e->blen, 0x02, &uid);
        sys_line("注册成功，uid=%" G_GUINT64_FORMAT "，正在登录 …", uid);
        request_salt_login();
    } else {
        sys_line("注册失败：%s", rc_text(rc));
    }
}

/* 无人值守取证用：登录完成后自动给指定好友发一条消息（等好友列表到位再发）。 */
static int g_auto_send_tries;

/* 功能：无人值守自动发送定时 */
//这个函数是脚本专用的，普通用户界面不会走它
static gboolean auto_send_tick(gpointer data)   // GTK 定时器回调：返回 REMOVE 停、CONTINUE 继续
{
    (void)data;                                  // 回调参数用不到
    int i;
    for (i = 0; i < MAX_FRIENDS; i++) {          // 遍历好友表，找目标账号
        if (g_friends[i].used && !g_ascii_strcasecmp(g_friends[i].account, g_auto_send_acct)) {  // 命中：已占用且账号匹配（大小写不敏感）
            friend_t *f = &g_friends[i];
            char title[160];
            friend_label(f, title, sizeof(title));     // 拼好友显示名（备注/昵称/账号）
            select_session(SS_FRIEND, f->uid, title);  // 切到该好友的私聊会话
            send_p2p(f->uid, g_auto_send_text);        // 走协议真正发送这条私聊消息
            session_add_line(&g_sessions[g_cur_session], g_uid, 0, g_auto_send_text, 1, 0, now_ms());  // 本地会话追加一条：发送者=我(self=1)、普通消息(sys=0)
            log_view_append("我", g_auto_send_text, 1, 0, now_ms());  // 聊天视图立即显示"我: 内容"
            sys_line("已自动向 %s 发送：%s", f->account, g_auto_send_text);  // 系统消息里也记一笔
            return G_SOURCE_REMOVE;                    // 已发送 → 移除定时器（只发一次）
        }
    }
    if (++g_auto_send_tries > 20) {              // 连续 20 次都没找到目标好友
        sys_line("没有找到好友 %s，取消自动发送", g_auto_send_acct);  // 放弃自动发送
        return G_SOURCE_REMOVE;                  // 移除定时器
    }
    return G_SOURCE_CONTINUE;                    // 好友还没到但未超次数 → 保留定时器，下次再试
}

/* 功能：处理登录应答 */
static void handle_login_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    const uint8_t *lv = NULL;
    uint16_t ll = 0;
    uint32_t pending = 0;
    uint8_t has_offline = 0;
    uint64_t server_ms = 0;
    int i;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    if (rc != RC_OK) {
        g_waiting_login = 0;
        sys_line("登录失败：%s", rc_text(rc));
        return;
    }
    g_authed = 1;//标记已认证
    g_waiting_login = 0;//登录请求已应答，清等待标志
    if (tlv_get_bytes(e->body, e->blen, 0x02, &lv, &ll) == 1 && ll == 32)// 0x02=会话密钥 skey(必须 32 字节)
        memcpy(g_skey, lv, 32);
    tlv_get_u64(e->body, e->blen, 0x03, &g_uid);
    tlv_get_str(e->body, e->blen, 0x04, g_account, sizeof(g_account));
    tlv_get_str(e->body, e->blen, 0x05, g_nickname, sizeof(g_nickname));
    tlv_get_u64(e->body, e->blen, 0x06, &server_ms);
    tlv_get_u32(e->body, e->blen, 0x08, &pending);
    tlv_get_u8(e->body, e->blen, 0x09, &has_offline);

    /* 0x07 为在线好友 uid 定长列表；先把不在表里的朋友占位，等 0x0302 补全资料 （在线好友的 uid 列表）*/
    if (tlv_get_list(e->body, e->blen, 0x07, &lv, &ll) == 1) {
        int n = tlv_list_count(lv, ll);
        for (i = 0; i < n; i++) {
            uint64_t uid = 0;
            if (tlv_list_u64(lv, ll, i, &uid) == 1) {
                friend_t *f = friend_upsert(uid);
                if (f) f->status = ST_ONLINE;
            }
        }
    }
    refresh_profile();
    set_status("就绪：可发送消息、管理好友");//界面底部状态栏
    sys_line("登录成功：%s（%" G_GUINT64_FORMAT "），服务端时间 %" G_GUINT64_FORMAT,
             g_nickname[0] ? g_nickname : g_account, g_uid, server_ms);
    if (has_offline) {
        g_offline_cursor = 0;
        sys_line("有 %u 条离线消息待补投", (unsigned)pending);
        request_offline(0);
    }
    request_friends(0);
    request_groups(0);
    /* 0x0611 一次覆盖两种续传：to_uid=我 的待下载，和 from_uid=我 的没传完 */
    request_file_pending();
    if (g_auto_send_acct[0]) g_timeout_add(1200, auto_send_tick, NULL);
}

/* 功能：处理好友列表应答 */
static void handle_friend_list_resp(ev_t *e)
{
    const uint8_t *lv = NULL;
    uint16_t ll = 0;
    uint16_t rc = RC_BUSY;
    uint8_t has_more = 0;
    uint32_t next_off = 0;
    int n, i, changed = 0;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    if (rc != RC_OK) { sys_line("好友列表拉取失败：%s", rc_text(rc)); return; }
    tlv_get_u8(e->body, e->blen, 0x03, &has_more);
    tlv_get_u32(e->body, e->blen, 0x04, &next_off);
    if (tlv_get_list(e->body, e->blen, 0x02, &lv, &ll) != 1) goto done;// 解析失败 → 直接跳到 done
    n = tlv_list_count(lv, ll);
    for (i = 0; i < n; i++) {
        const uint8_t *el = NULL;
        uint16_t elen = 0;
        uint64_t uid = 0;
        if (tlv_list_elem(lv, ll, i, &el, &elen) != 1) continue;
        tlv_get_u64(el, elen, 0x01, &uid);
        friend_t *f = friend_upsert(uid);
        if (!f) continue;
        tlv_get_str(el, elen, 0x02, f->account, sizeof(f->account));
        tlv_get_str(el, elen, 0x03, f->nickname, sizeof(f->nickname));
        tlv_get_str(el, elen, 0x04, f->alias, sizeof(f->alias));
        tlv_get_u8(el, elen, 0x05, &f->status);
        tlv_get_u64(el, elen, 0x06, &f->last_online);
        changed = 1;
    }
done:
    if (changed) refresh_friend_list();//g_friends
    if (has_more) request_friends(next_off);
    else {
        /* 补投消息可能先于好友列表到达，那时显示的是裸 uid，现在按名字重画一次 */
        render_session();
        sys_line("好友列表同步完成：%d 人", friend_count());
    }
}

/* 功能：处理群组列表应答 */
static void handle_group_list_resp(ev_t *e)
{
    const uint8_t *lv = NULL;
    uint16_t ll = 0;
    uint16_t rc = RC_BUSY;
    uint8_t has_more = 0;
    uint32_t next_off = 0;
    int n, i, changed = 0;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    if (rc != RC_OK) { sys_line("群组列表拉取失败：%s", rc_text(rc)); return; }
    tlv_get_u8(e->body, e->blen, 0x03, &has_more);
    tlv_get_u32(e->body, e->blen, 0x04, &next_off);
    if (tlv_get_list(e->body, e->blen, 0x02, &lv, &ll) == 1) {
        n = tlv_list_count(lv, ll);
        for (i = 0; i < n; i++) {
            const uint8_t *el = NULL;
            uint16_t elen = 0;
            uint64_t gid = 0;
            if (tlv_list_elem(lv, ll, i, &el, &elen) != 1) continue;
            tlv_get_u64(el, elen, 0x01, &gid);
            group_t *g = group_upsert(gid);
            if (!g) continue;
            tlv_get_str(el, elen, 0x02, g->name, sizeof(g->name));
            { uint16_t mc = 0; tlv_get_u16(el, elen, 0x03, &mc); g->members = mc; }
            tlv_get_u8(el, elen, 0x04, &g->role);
            changed = 1;
            ensure_group_nicks(gid, 0);   /* 提前拉好本群成员昵称，非好友发言直接显示昵称 */
        }
    }
    if (changed) refresh_group_list();//g_groups
    if (has_more) request_groups(next_off);
}

/* ---------------- 群组操作 ---------------- */

static char g_split_buf[64][33];

/* 逗号/分号/空白分隔的账号串 → 指针数组；不合法项直接跳过，服务端只会认 4..32 位 [A-Za-z0-9_] */
static int split_accounts(const char *src, const char *out[], int cap)
{
    int n = 0;
    const char *p = src ? src : "";

    while (*p && n < cap) {
        const char *e;
        size_t len;
        while (*p == ' ' || *p == ',' || *p == ';' || *p == '\t' || *p == '\n') p++;
        if (!*p) break;
        e = p;
        while (*e && *e != ',' && *e != ';' && *e != ' ' && *e != '\t' && *e != '\n') e++;
        len = (size_t)(e - p);
        if (len >= sizeof(g_split_buf[0])) len = sizeof(g_split_buf[0]) - 1;
        memcpy(g_split_buf[n], p, len);
        g_split_buf[n][len] = 0;
        if (account_valid(g_split_buf[n])) {
            out[n] = g_split_buf[n];
            n++;
        }
        p = e;
    }
    return n;
}

/* 功能：取全部好友账号 */
static int friend_accounts(const char *out[], int cap)
{
    int i, n = 0;

    for (i = 0; i < MAX_FRIENDS && n < cap; i++)
        if (g_friends[i].used && g_friends[i].account[0] && g_friends[i].uid != g_uid)
            out[n++] = g_friends[i].account;
    return n;
}

/* ---------------- 无人值守脚本动作 ---------------- */

/* 需要 gid 的动作先等群组列表到位，超过重试次数就跳过，避免脚本卡死 */
static gboolean act_need_group(act_t *ac, uint64_t *gid)
{
    group_t *g = group_by_name(ac->a);

    if (g) {
        *gid = g->gid;
        return TRUE;
    }
    if (++g_act_retry > 6) {
        sys_line("[脚本] 没有找到群「%s」，跳过该动作", ac->a);
        g_act_retry = 0;
        g_act_cur++;
    }
    return FALSE;
}

/* 功能：为脚本动作选定群组 */
static void act_select_group(uint64_t gid, const char *name)
{
    char title[160];

    g_snprintf(title, sizeof(title), "群聊 · %s", name);
    select_session(SS_GROUP, gid, title);
}

/* 功能：无人值守群组动作定时驱动 */
static gboolean auto_act_tick(gpointer data)
{
    act_t *ac;
    uint64_t gid = 0;
    const char *accts[64];
    int n;

    (void)data;
    if (g_act_cur >= g_nacts) return G_SOURCE_REMOVE;
    if (!g_connected) return G_SOURCE_CONTINUE;
    ac = &g_acts[g_act_cur];
    /* 注册只在未鉴权连接上被服务端放行，其余动作都要等登录完成 */
    if (!g_authed && ac->kind != AA_REG) return G_SOURCE_CONTINUE;

    switch (ac->kind) {
    case AA_REG:
        if (!ac->a[0] || !ac->b[0]) { sys_line("[脚本] 注册需要 账号|密码，跳过"); break; }
        gtk_entry_set_text(GTK_ENTRY(g_acc), ac->a);
        gtk_entry_set_text(GTK_ENTRY(g_pass), ac->b);
        collect_login_fields();
        if (!account_valid(g_login_account)) { set_status("账号需为 4-32 位字母、数字或下划线"); break; }
        do_register();
        sys_line("[脚本] 以 %s 发起注册", ac->a);
        break;
    case AA_ADDF:
        if (!ac->a[0]) { sys_line("[脚本] 没有给出对方账号，跳过"); break; }
        request_friend_add(ac->a, ac->b);
        sys_line("[脚本] 申请添加 %s 为好友", ac->a);
        break;
    case AA_CREATE:
        if (!ac->a[0]) break;
        n = split_accounts(ac->b, accts, 64);
        if (n == 0) n = friend_accounts(accts, 64);
        request_group_create(ac->a, accts, n);
        sys_line("[脚本] 建群「%s」，初始成员 %d 人", ac->a, n);
        break;
    case AA_RENAME:
        if (!act_need_group(ac, &gid)) return G_SOURCE_CONTINUE;
        request_group_rename(gid, ac->b);
        sys_line("[脚本] 群改名为「%s」", ac->b);
        break;
    case AA_INVITE:
        if (!act_need_group(ac, &gid)) return G_SOURCE_CONTINUE;
        n = split_accounts(ac->b, accts, 64);
        if (n == 0) n = friend_accounts(accts, 64);
        if (n == 0) { sys_line("[脚本] 没有可邀请的账号，跳过"); break; }
        request_group_invite(gid, accts, n, "脚本邀请");
        sys_line("[脚本] 邀请 %d 人加入群「%s」", n, ac->a);
        break;
    case AA_GSEND: {
        session_t *s;
        if (!act_need_group(ac, &gid)) return G_SOURCE_CONTINUE;
        send_group(gid, ac->b);
        s = session_get(SS_GROUP, gid, 1);
        if (s) {
            session_add_line(s, g_uid, 0, ac->b, 1, 0, now_ms());
            log_view_append("我", ac->b, 1, 0, now_ms());
        }
        act_select_group(gid, ac->a);
        sys_line("[脚本] 已向群「%s」发送：%s", ac->a, ac->b);
        break;
    }
    case AA_INFO:
        if (!act_need_group(ac, &gid)) return G_SOURCE_CONTINUE;
        open_member_dialog(gid);
        sys_line("[脚本] 拉取群「%s」成员", ac->a);
        break;
    case AA_KICK:
        if (!act_need_group(ac, &gid)) return G_SOURCE_CONTINUE;
        n = split_accounts(ac->b, accts, 64);
        if (n == 0) { sys_line("[脚本] 没有可移出的账号，跳过"); break; }
        request_group_kick(gid, accts, n);
        sys_line("[脚本] 从群「%s」移出 %d 人", ac->a, n);
        break;
    case AA_LEAVE:
        if (!act_need_group(ac, &gid)) return G_SOURCE_CONTINUE;
        request_group_leave(gid);
        sys_line("[脚本] 退出群「%s」", ac->a);
        break;
    case AA_DISBAND:
        if (!act_need_group(ac, &gid)) return G_SOURCE_CONTINUE;
        request_group_disband(gid);
        sys_line("[脚本] 解散群「%s」", ac->a);
        break;
    case AA_SEND:
        /* 要约只认好友：好友列表可能还没回，先等两轮再判失败，避免脚本误跳 */
        if (!friend_by_account(ac->a)) {
            if (++g_act_retry > 8) {
                sys_line("[脚本] %s 不在好友列表里，跳过发文件", ac->a);
                g_act_retry = 0;
                g_act_cur++;
            }
            return G_SOURCE_CONTINUE;
        }
        if (!ac->b[0]) { sys_line("[脚本] 没有给出文件路径，跳过"); break; }
        file_offer(ac->a, ac->b);
        sys_line("[脚本] 已向 %s 发起文件传输：%s", ac->a, ac->b);
        break;
    case AA_GFILE:
        /* 群文件要约：a=群名，b=本地路径；群列表没到位时等下一轮 */
        if (!act_need_group(ac, &gid)) return G_SOURCE_CONTINUE;
        if (!ac->b[0]) { sys_line("[脚本] 没有给出文件路径，跳过"); break; }
        act_select_group(gid, ac->a);
        file_offer_group(gid, ac->b);
        sys_line("[脚本] 已向群「%s」发起文件传输：%s", ac->a, ac->b);
        break;
    }
    g_act_cur++;
    g_act_retry = 0;
    return G_SOURCE_CONTINUE;
}

/* ---------------- 群组应答与事件处理 ---------------- */

/* 功能：处理建群应答 */
static void handle_group_create_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    uint64_t gid = 0;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    if (rc != RC_OK) { sys_line("建群失败：%s", rc_text(rc)); return; }
    tlv_get_u64(e->body, e->blen, 0x02, &gid);
    sys_line("已建群 #%llu，正在刷新群组列表", (unsigned long long)gid);
    memset(g_groups, 0, sizeof(g_groups));
    request_groups(0);
}

/* 功能：处理邀请入群应答 */
static void handle_group_invite_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY, n = 0;
    uint8_t partial = 0;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    //名单里重复的 uid，已经在群里的（含群主自己），已有待处理邀请的（之前邀过还没处理）。。。
    if (rc != RC_OK) { sys_line("入群邀请失败：%s", rc_text(rc)); return; }
    tlv_get_u16(e->body, e->blen, 0x03, &n);
    tlv_get_u8(e->body, e->blen, 0x04, &partial);
    sys_line("已发出 %u 条入群邀请%s", (unsigned)n, partial ? "（部分成员无效）" : "");
}

/* 功能：处理邀请结果应答 */
static void handle_group_invite_result_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    uint8_t accept = 0;
    uint64_t gid = 0;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    tlv_get_u64(e->body, e->blen, 0x02, &gid);
    tlv_get_u8(e->body, e->blen, 0x04, &accept);
    if (rc != RC_OK) { sys_line("处理入群邀请失败：%s", rc_text(rc)); return; }
    sys_line("%s入群邀请（群 #%llu）", accept ? "已同意" : "已拒绝", (unsigned long long)gid);
    if (accept) {
        memset(g_groups, 0, sizeof(g_groups));
        request_groups(0);
    }
}

/* 功能：向成员表追加一行 */
static void member_row_add(const member_t *m)
{
    GtkTreeIter it;
    char uid[32];

    if (!g_member_store) return;
    g_snprintf(uid, sizeof(uid), "%" G_GUINT64_FORMAT, m->uid);
    gtk_list_store_append(g_member_store, &it);
    gtk_list_store_set(g_member_store, &it, 0, uid, 1, m->account, 2, m->nickname,
                       3, role_name(m->role), -1);
}

/* 功能：处理群资料应答 */
static void handle_group_info_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    uint32_t total = 0;
    const uint8_t *lv = NULL;
    uint16_t ll = 0;
    uint8_t has_more = 0;
    uint32_t next = 0;
    int n, i;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    if (rc != RC_OK) {
        sys_line("群成员查询失败：%s", rc_text(rc));
        g_members_more = 0;
        return;
    }
    tlv_get_u8(e->body, e->blen, 0x05, &has_more);
    tlv_get_u32(e->body, e->blen, 0x06, &next);// 0x06=下一页游标
    tlv_get_u32(e->body, e->blen, 0x07, &total);
    if (tlv_get_list(e->body, e->blen, 0x04, &lv, &ll) == 1) {
        n = tlv_list_count(lv, ll);
        for (i = 0; i < n && g_nmembers < (int)G_N_ELEMENTS(g_members); i++) {
            const uint8_t *el = NULL;
            uint16_t elen = 0;
            member_t *m = &g_members[g_nmembers];
            if (tlv_list_elem(lv, ll, i, &el, &elen) != 1) continue;
            memset(m, 0, sizeof(*m));
            tlv_get_u64(el, elen, 0x01, &m->uid);
            tlv_get_str(el, elen, 0x02, m->account, sizeof(m->account));
            tlv_get_str(el, elen, 0x03, m->nickname, sizeof(m->nickname));
            tlv_get_u8(el, elen, 0x04, &m->role);
            member_row_add(m);
            g_nmembers++;
        }
    }
    g_members_next = next;
    g_members_more = has_more;
    if (has_more) {
        request_group_info(g_members_gid, next);
    } else {
        sys_line("群 #%llu 共 %u 人，已拉取 %d 人", (unsigned long long)g_members_gid, (unsigned)total, g_nmembers);
    }
}

/* 功能：处理群事件通知 */
static void handle_group_event(ev_t *e)
{
    uint64_t gid = 0, op = 0;
    uint8_t event = 0;
    const uint8_t *lv = NULL;
    uint16_t ll = 0;
    char newname[NICK_CAP] = "";
    char who[NICK_CAP] = "";
    int n, i, self = 0;

    tlv_get_u64(e->body, e->blen, 0x01, &gid);
    tlv_get_u8(e->body, e->blen, 0x02, &event);
    tlv_get_u64(e->body, e->blen, 0x03, &op);
    tlv_get_list(e->body, e->blen, 0x04, &lv, &ll);
    tlv_get_str(e->body, e->blen, 0x05, newname, sizeof(newname));
    sender_name(op, who, sizeof(who));
    n = lv ? tlv_list_count(lv, ll) : 0;
    for (i = 0; i < n; i++) {
        uint64_t t = 0;
        if (tlv_list_u64(lv, ll, i, &t) == 1 && t == g_uid) self = 1;
    }

    switch (event) {
    case GE_JOIN:
        sys_line(self ? "你被 %s 拉入群聊 #%llu" : "%s 加入了群聊 #%llu", who, (unsigned long long)gid);
        if (self) {
            memset(g_groups, 0, sizeof(g_groups));
            request_groups(0);
        } else {
            group_t *g = group_find(gid);
            if (g) {
                g->members = (uint16_t)(g->members + n);
                g->nicks_loaded = 0;
                ensure_group_nicks(gid, 1);   /* 有新成员入群，补拉成员昵称缓存 */
                refresh_group_list();
            }
        }
        break;
    case GE_LEAVE:
        if (self) {
            sys_line("你已离开群聊 #%llu", (unsigned long long)gid);
            group_forget(gid);
        } else {
            /* 别人退群时群还在，只是少一个人；这里以前无条件把群整个删掉，
             * 于是别的客户端上这个群会直接消失。 */
            group_t *g = group_find(gid);
            sys_line("%s 退出了群聊 #%llu", who, (unsigned long long)gid);
            if (g) {
                if (g->members > 0) g->members--;
                refresh_group_list();
            }
        }
        break;
    case GE_KICK:
        if (self) {
            sys_line("你被 %s 移出群聊 #%llu", who, (unsigned long long)gid);
            group_forget(gid);
        } else {
            group_t *g = group_find(gid);
            sys_line("%s 把 %d 人移出群聊 #%llu", who, n, (unsigned long long)gid);
            if (g) {
                g->members = (uint16_t)(g->members > n ? g->members - n : 0);
                refresh_group_list();
            }
        }
        break;
    case GE_RENAME: {
        group_t *g = group_find(gid);
        sys_line("%s 把群改名为「%s」", who, newname);
        if (g) {
            g_strlcpy(g->name, newname, sizeof(g->name));
            refresh_group_list();
            session_t *s = session_get(SS_GROUP, gid, 0);
            if (s) {
                char title[160];
                g_snprintf(title, sizeof(title), "群聊 · %s", g->name);
                session_set_title(s, title);
                if (g_cur_session == (int)(s - g_sessions))
                    gtk_label_set_text(GTK_LABEL(g_conv_title), s->title);
            }
        }
        break;
    }
    case GE_DISBAND:
        sys_line("%s 解散了群聊 #%llu", who, (unsigned long long)gid);
        group_forget(gid);
        break;
    default:
        sys_line("群事件 0x%02X（群 #%llu）", event, (unsigned long long)gid);
        break;
    }
}

/* UI：入群邀请对话框点同意/拒绝，回送处理结果 */
static void group_invite_response(GtkDialog *dlg, gint response, gpointer data)
{
    uint64_t invite_id = *(uint64_t *)data;

    request_group_invite_result(invite_id, response == GTK_RESPONSE_ACCEPT ? 1 : 0);   /* 业务：发送入群邀请处理结果(0x0316) */
    sys_line(response == GTK_RESPONSE_ACCEPT ? "正在同意入群邀请" : "正在拒绝入群邀请");
    gtk_widget_destroy(GTK_WIDGET(dlg));
}

/* 功能：处理入群邀请通知 */
static void handle_group_invite_notify(ev_t *e)
{
    uint64_t invite_id = 0;
    char gname[NICK_CAP] = "", from_acct[33] = "", from_nick[NICK_CAP] = "", verify[192] = "";
    char msg[512];
    uint64_t *box;
    GtkWidget *dlg, *area, *l;

    tlv_get_u64(e->body, e->blen, 0x01, &invite_id);
    tlv_get_str(e->body, e->blen, 0x03, gname, sizeof(gname));
    tlv_get_str(e->body, e->blen, 0x05, from_acct, sizeof(from_acct));
    tlv_get_str(e->body, e->blen, 0x06, from_nick, sizeof(from_nick));
    tlv_get_str(e->body, e->blen, 0x07, verify, sizeof(verify));
    g_snprintf(msg, sizeof(msg), "%s 邀请你加入群聊「%s」\n附言：%s",
               from_nick[0] ? from_nick : from_acct, gname, verify[0] ? verify : "（无）");
    sys_line("收到入群邀请：%s → %s", from_acct, gname);
    if (g_auto_accept_invite) {
        request_group_invite_result(invite_id, 1);
        sys_line("[脚本] 已自动同意入群邀请 %" G_GUINT64_FORMAT, invite_id);
        return;
    }

    dlg = gtk_dialog_new_with_buttons("入群邀请", GTK_WINDOW(g_win),
                                      GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                      "拒绝", GTK_RESPONSE_REJECT, "同意", GTK_RESPONSE_ACCEPT, NULL);
    gtk_window_set_resizable(GTK_WINDOW(dlg), FALSE);
    area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    l = gtk_label_new(msg);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(l), 44);
    gtk_container_add(GTK_CONTAINER(area), l);
    /* invite_id 是 u64，塞进 gpointer 会截断，挂在对象上由 GTK 负责释放 */
    box = g_new(uint64_t, 1);
    *box = invite_id;
    g_object_set_data_full(G_OBJECT(dlg), "ccp-invite-id", box, g_free);
    g_signal_connect(dlg, "response", G_CALLBACK(group_invite_response), box);//信息在这里发送
    gtk_widget_show_all(dlg);
}

/* ---------------- 好友通知与应答处理 ---------------- */

/* UI：好友申请对话框点同意/拒绝，回送处理结果 */
static void request_dialog_response(GtkDialog *dlg, gint response, gpointer data)
{
    uint64_t rid = *(uint64_t *)data;

    if (response == GTK_RESPONSE_ACCEPT) {
        buf_t b;
        buf_init(&b);
        tlv_put_u64(&b, 0x01, rid);
        tlv_put_u8(&b, 0x02, 1);
        enqueue(CMD_FRIEND_ADD_RESULT, next_seq(), &b);   /* 业务：发送同意好友申请结果(0x0304) */
        buf_free(&b);
        sys_line("已同意好友申请 %" G_GUINT64_FORMAT, rid);
        request_friends(0);   /* 业务：重新拉取好友列表(0x0301) */
    } else {
        buf_t b;
        buf_init(&b);
        tlv_put_u64(&b, 0x01, rid);
        tlv_put_u8(&b, 0x02, 0);
        enqueue(CMD_FRIEND_ADD_RESULT, next_seq(), &b);   /* 业务：发送拒绝好友申请结果(0x0304) */
        buf_free(&b);
        sys_line("已拒绝好友申请 %" G_GUINT64_FORMAT, rid);
    }
    gtk_widget_destroy(GTK_WIDGET(dlg));
}

/* 功能：处理好友申请通知 */
static void handle_friend_add_notify(ev_t *e)
{
    uint64_t from = 0, rid = 0;
    char account[33] = "", nick[NICK_CAP] = "", verify[192] = "";
    char msg[512];
    GtkWidget *dlg;

    tlv_get_u64(e->body, e->blen, 0x01, &from);
    tlv_get_str(e->body, e->blen, 0x02, account, sizeof(account));
    tlv_get_str(e->body, e->blen, 0x03, nick, sizeof(nick));
    tlv_get_str(e->body, e->blen, 0x04, verify, sizeof(verify));
    tlv_get_u64(e->body, e->blen, 0x05, &rid);
    g_snprintf(msg, sizeof(msg), "%s（%s）请求添加你为好友\n附言：%s",
               nick[0] ? nick : account, account, verify[0] ? verify : "（无）");
    sys_line("收到好友申请：%s", account);

    dlg = gtk_dialog_new_with_buttons("好友申请", GTK_WINDOW(g_win),
                                      GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                      "拒绝", GTK_RESPONSE_REJECT, "同意", GTK_RESPONSE_ACCEPT, NULL);
    gtk_window_set_resizable(GTK_WINDOW(dlg), FALSE);
    {
        GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
        GtkWidget *l = gtk_label_new(msg);
        uint64_t *box = g_new(uint64_t, 1);
        *box = rid;
        gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(l), 44);
        gtk_container_add(GTK_CONTAINER(area), l);
        g_object_set_data_full(G_OBJECT(dlg), "ccp-req-id", box, g_free);
        g_signal_connect(dlg, "response", G_CALLBACK(request_dialog_response), box);
    }
    gtk_widget_show_all(dlg);
}

/* 功能：处理好友在线状态通知 */
static void handle_friend_status(ev_t *e)
{
    uint64_t uid = 0;
    uint8_t st = ST_OFFLINE;
    friend_t *f;

    tlv_get_u64(e->body, e->blen, 0x01, &uid);
    tlv_get_u8(e->body, e->blen, 0x02, &st);
    f = friend_find(uid);
    if (!f) return;
    f->status = st;
    if (st == ST_OFFLINE) f->last_online = now_ms();
    refresh_friend_list();
}

/* 0x030C 的响应仍然要收：别的端或旧客户端可能还在发这个请求 *///兼容旧的客户端
static void handle_friend_status_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    uint64_t uid = 0, last = 0;
    uint8_t st = ST_OFFLINE;
    friend_t *f;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    tlv_get_u64(e->body, e->blen, 0x02, &uid);
    tlv_get_u8(e->body, e->blen, 0x03, &st);
    tlv_get_u64(e->body, e->blen, 0x04, &last);
    if (rc != RC_OK || !uid) {
        sys_line("查状态失败：%s", rc_text(rc));
        return;
    }
    f = friend_find(uid);
    if (f) {
        f->status = st;
        if (last) f->last_online = last;
        refresh_friend_list();
        sys_line("已查询 %s：%s", f->account, status_name(st));
    } else {
        sys_line("已查询 uid=%" G_GUINT64_FORMAT "：%s", uid, status_name(st));
    }
}

/* ---------------- 通用应答与通知 ---------------- */

/* 功能：处理简单的成功/失败应答 */
static void handle_simple_result(ev_t *e, const char *what)
{
    uint16_t rc = RC_BUSY;
    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    sys_line("%s：%s", what, rc == RC_OK ? "成功" : rc_text(rc));
}

/* 功能：处理私聊发送应答 */
static void handle_p2p_ack(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    uint64_t msg_id = 0;
    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    tlv_get_u64(e->body, e->blen, 0x02, &msg_id);
    if (rc != RC_OK) sys_line("消息发送失败：%s", rc_text(rc));
}

/* 功能：处理离线消息应答 */
static void handle_offline_resp(ev_t *e)
{
    uint16_t rc = RC_BUSY;
    uint8_t has_more = 0;
    uint64_t next = 0;

    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    if (rc != RC_OK) { sys_line("离线同步失败：%s", rc_text(rc)); return; }
    handle_list_items(e, 0x02, 1);
    tlv_get_u8(e->body, e->blen, 0x03, &has_more);
    tlv_get_u64(e->body, e->blen, 0x04, &next);
    g_offline_cursor = next;
    if (has_more) request_offline(next);
    else sys_line("离线消息补投完成");
}

/* 功能：处理被踢下线通知 */
static void handle_kick(ev_t *e)
{
    (void)e;
    g_want_link = 0;
    g_authed = 0;
    sys_line("收到顶号通知（0x0107）：账号在其它设备登录，本端下线");
    set_status("被顶号，连接即将关闭");
    refresh_profile();
}

/* 功能：处理错误应答 */
static void handle_error(ev_t *e)
{
    uint16_t rc = 0, cmd = 0;
    char desc[128] = "";
    char line[256];
    tlv_get_u16(e->body, e->blen, 0x01, &rc);
    tlv_get_u16(e->body, e->blen, 0x02, &cmd);
    tlv_get_str(e->body, e->blen, 0x03, desc, sizeof(desc));
    g_snprintf(line, sizeof(line), "协议错误 cmd=0x%04X：%s%s%s",
               (unsigned)cmd, rc_text(rc), desc[0] ? " / " : "", desc);
    sys_line("%s", line);
}

/* 功能：处理系统通知 */
static void handle_notice(ev_t *e)
{
    uint8_t type = 0;
    char text[192] = "";
    uint64_t uid = 0;
    tlv_get_u8(e->body, e->blen, 0x01, &type);
    tlv_get_str(e->body, e->blen, 0x02, text, sizeof(text));
    tlv_get_u64(e->body, e->blen, 0x03, &uid);
    sys_line("提示[0x%02X]：%s", type, text[0] ? text : "（空通知）");
    /* 0x01/0x02 是好友申请被同意/拒绝：本地好友列表不会自己变，得重新拉一次，
     * 否则要手动点「刷新列表」才看得到新好友。 */
    if (type == 0x01 || type == 0x02) {
        memset(g_friends, 0, sizeof(g_friends));
        request_friends(0);
    } else if (type == 0x05 && uid) {
        /* 对方把我删了：好友行和私聊会话一起清掉，再按服务端重拉一遍 */
        friend_forget(uid);
        request_friends(0);
    }
}

/* ---------------- 协议帧分派与事件泵 ---------------- */

/* 功能：协议帧总分发 */
static void handle_frame(ev_t *e)
{
    switch (e->cmd) {
    case CMD_SALT_RESP: handle_salt_resp(e); break;
    case CMD_LOGIN_RESP: handle_login_resp(e); break;
    case CMD_REGISTER_RESP: handle_register_resp(e); break;
    case CMD_LOGOUT_RESP:
        sys_line("已登出，服务端将关闭连接");
        g_want_link = 0;
        break;
    case CMD_HEARTBEAT_RESP:
        /* 左下角只留「心跳正常」，不再把服务端时间写进来 */
        set_status("心跳正常");
        break;
    case CMD_OFFLINE_SYNC_RESP: handle_offline_resp(e); break;
    case CMD_FRIEND_LIST_RESP: handle_friend_list_resp(e); break;
    case CMD_FRIEND_ADD_RESP: handle_simple_result(e, "好友申请"); break;
    case CMD_FRIEND_ADD_RESULT_RESP: handle_simple_result(e, "处理好友申请"); break;
    case CMD_FRIEND_DEL_RESP: {
        uint16_t rc = RC_BUSY;
        tlv_get_u16(e->body, e->blen, 0x01, &rc);
        sys_line("删除好友：%s", rc == RC_OK ? "成功" : rc_text(rc));
        /* 删成功就把我这边的私聊会话一起清掉，否则界面上会留下一个只有 uid 的残留 */
        if (rc == RC_OK && g_del_uid) friend_forget(g_del_uid);
        g_del_uid = 0;
        request_friends(0);
        break;
    }
    case CMD_FRIEND_ALIAS_SET_RESP:
        handle_simple_result(e, "设置备注");
        memset(g_friends, 0, sizeof(g_friends));
        request_friends(0);
        break;
    case CMD_GROUP_LIST_RESP: handle_group_list_resp(e); break;
    case CMD_GROUP_CREATE_RESP: handle_group_create_resp(e); break;
    case CMD_GROUP_RENAME_RESP: handle_simple_result(e, "群改名"); break;
    case CMD_GROUP_DISBAND_RESP: handle_simple_result(e, "解散群组"); break;
    case CMD_GROUP_KICK_RESP: handle_simple_result(e, "移出成员"); break;
    case CMD_GROUP_LEAVE_RESP: handle_simple_result(e, "退出群组"); break;
    case CMD_GROUP_INVITE_RESP: handle_group_invite_resp(e); break;
    case CMD_GROUP_INVITE_RESULT_RESP: handle_group_invite_result_resp(e); break;
    case CMD_GROUP_INFO_RESP:
        if (!bg_info_handle_resp(e)) handle_group_info_resp(e);
        break;
    case CMD_GROUP_EVENT_NOTIFY: handle_group_event(e); break;
    case CMD_GROUP_INVITE_NOTIFY: handle_group_invite_notify(e); break;
    case CMD_FRIEND_ADD_NOTIFY: handle_friend_add_notify(e); break;
    case CMD_FRIEND_STATUS_NOTIFY: handle_friend_status(e); break;
    case CMD_FRIEND_STATUS_RESP: handle_friend_status_resp(e); break;
    case CMD_P2P_CHAT_ACK: handle_p2p_ack(e); break;
    case CMD_GROUP_CHAT_ACK: handle_p2p_ack(e); break;
    case CMD_CHAT_DELIVER: handle_list_items(e, 0x01, 0); break;
    case CMD_GROUP_CHAT_DELIVER: handle_list_items(e, 0x01, 0); break;
    case CMD_FILE_OFFER_RESP: handle_file_offer_resp(e); break;
    case CMD_FILE_OFFER_NOTIFY: file_items(e, 0x01); break;
    case CMD_FILE_ACCEPT_RESP: handle_file_accept_resp(e); break;
    case CMD_FILE_RESUME_RESP: handle_file_resume_resp(e); break;
    case CMD_FILE_DATA: handle_file_data(e); break;
    case CMD_FILE_DATA_ACK: handle_file_data_ack(e); break;
    case CMD_FILE_COMPLETE_RESP: handle_file_complete_resp(e); break;
    case CMD_FILE_ABORT: handle_file_abort(e); break;
    case CMD_FILE_PENDING_RESP: handle_file_pending_resp(e); break;
    case CMD_FILE_DOWNLOAD_DONE_NOTIFY: handle_file_done(e); break;
    case CMD_KICK_NOTIFY: handle_kick(e); break;
    case CMD_ERROR:
        if (!bg_info_handle_error(e)) handle_error(e);
        break;
    case CMD_NOTICE: handle_notice(e); break;
    default:
        sys_line("未处理的通知 cmd=0x%04X（%s）", (unsigned)e->cmd, ccp_cmd_name(e->cmd));
        break;
    }
}

/* 功能：主线程事件泵：批量消费事件队列 */
static gboolean drain_events(gpointer data)
{
    (void)data;
    for (;;) {
        ev_t *e = g_async_queue_try_pop(g_evq);
        if (!e) break;
        switch (e->t) {
        case EV_STATUS: set_status(e->text); break;
        case EV_LINK: on_link_changed(e->up); break;
        case EV_FRAME: handle_frame(e); break;
        case EV_IO: handle_io(e); break;
        }
        g_free(e->body);
        g_free(e);
    }
    return G_SOURCE_CONTINUE;
}

/* ---------------- 界面回调 ---------------- */

/* UI：把账号/密码输入框内容读进全局登录缓冲 */
static void collect_login_fields(void)
{
    const char *a = gtk_entry_get_text(GTK_ENTRY(g_acc));    // 取"账号"输入框(g_acc)当前文字（返回 entry 内部指针）
    const char *p = gtk_entry_get_text(GTK_ENTRY(g_pass));   // 取"密码"输入框(g_pass)当前文字
    g_strlcpy(g_login_account,  a, sizeof(g_login_account));  // 安全拷贝到全局 g_login_account 缓冲
    g_strlcpy(g_login_password, p, sizeof(g_login_password)); // 安全拷贝到全局 g_login_password 缓冲
}

/* UI：点「连接/断开」：读取主机端口并置链路开关 g_want_link */
static void on_conn_clicked(GtkButton *b, gpointer data)
{
    (void)data;
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(b))) {
        const char *host = gtk_entry_get_text(GTK_ENTRY(g_host));
        const char *port_text = gtk_entry_get_text(GTK_ENTRY(g_port));
        pthread_mutex_lock(&g_link_mtx);
        g_strlcpy(g_host_text, host[0] ? host : "127.0.0.1", sizeof(g_host_text));
        g_port_num = atoi(port_text);
        if (g_port_num <= 0 || g_port_num > 65535) g_port_num = 9527;
        pthread_mutex_unlock(&g_link_mtx);
        g_want_link = 1;
        gtk_widget_set_sensitive(g_btn_conn, FALSE);
        set_status("正在连接 …");
    } else {
        g_want_link = 0;
    }
}

/* UI：点「登录」：校验输入后发起取盐登录流程 */
static void on_login_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    collect_login_fields();
    if (!account_valid(g_login_account)) {   /* 业务：校验账号格式（4-32 位字母/数字/下划线） */
        set_status("账号需为 4-32 位字母、数字或下划线");
        return;
    }
    if (!g_login_password[0]) { set_status("请输入密码"); return; }
    request_salt_login();   /* 业务：发送取盐请求(0x0101)，开始登录握手 */
}

/* UI：点「注册」：校验输入后发起注册 */
static void on_register_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    collect_login_fields();
    if (!account_valid(g_login_account)) {   /* 业务：校验账号格式 */
        set_status("账号需为 4-32 位字母、数字或下划线");
        return;
    }
    if (strlen(g_login_password) < 6) { set_status("密码至少 6 位"); return; }
    do_register();   /* 业务：构造并发送注册请求(0x0102) */
}

/* 登出后本端不能留着任何登录期的痕迹：账号/密码/昵称框、好友、群组、会话与聊天记录、
 * 文件传输、成员对话框全部清掉，回到刚打开程序时的样子。 */
/* UI：登出后把界面与内存模型重置到初始状态 */
static void client_reset_all(void)
{
    int i;

    if (g_member_dlg) gtk_widget_destroy(g_member_dlg);
    memset(g_members, 0, sizeof(g_members));
    g_nmembers = 0;
    g_members_gid = 0;
    g_members_next = 0;
    g_members_more = 0;

    for (i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].lines) g_ptr_array_unref(g_sessions[i].lines);
        memset(&g_sessions[i], 0, sizeof(g_sessions[i]));
    }
    memset(g_friends, 0, sizeof(g_friends));
    memset(g_groups, 0, sizeof(g_groups));
    memset(g_nick_cache, 0, sizeof(g_nick_cache));
    g_nick_cache_n = 0;
    memset(g_bg_info_reqs, 0, sizeof(g_bg_info_reqs));
    memset(g_files, 0, sizeof(g_files));
    g_del_uid = 0;

    g_uid = 0;
    g_account[0] = 0;
    g_nickname[0] = 0;
    memset(g_skey, 0, sizeof(g_skey));
    memset(g_salt, 0, sizeof(g_salt));
    g_salt_len = 0;
    g_waiting_login = 0;
    g_offline_cursor = 0;
    g_client_msg_no = 1;

    gtk_entry_set_text(GTK_ENTRY(g_acc), "");
    gtk_entry_set_text(GTK_ENTRY(g_pass), "");
    gtk_entry_set_text(GTK_ENTRY(g_nick), "");
    gtk_entry_set_text(GTK_ENTRY(g_input), "");

    {
        session_t *log = session_get(SS_LOG, 0, 1);   /* 业务：取「系统消息」会话槽 */
        if (log) {
            session_set_title(log, "系统消息");   /* 业务：把会话标题设为「系统消息」 */
            g_cur_session = (int)(log - g_sessions);
        }
    }
    refresh_friend_list();
    refresh_group_list();
    refresh_transfer_list();
    render_session();
    set_status("已登出，本端信息已清空");
}

/* UI：点「登出」：发送登出并清空本端登录态与界面 */
static void on_logout_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    if (!g_authed) return;
    send_empty(CMD_LOGOUT_REQ);   /* 业务：发送登出请求帧(CMD_LOGOUT_REQ) */
    g_authed = 0;
    client_reset_all();
    refresh_profile();
}

/* 功能：心跳发送定时器 */
static gboolean hb_tick(gpointer data)
{
    (void)data;
    if (g_connected) send_empty(CMD_HEARTBEAT_REQ);   /* 功能入口：定时发送心跳保活帧(CMD_HEARTBEAT_REQ) */
    return G_SOURCE_CONTINUE;
}

/* 功能：取列表当前选中行的迭代器 */
static GtkTreeIter *selected_iter(GtkWidget *view, GtkTreeModel **model_out)
{
    static GtkTreeIter it;
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(view));
    GtkTreeModel *m;
    if (!gtk_tree_selection_get_selected(sel, &m, &it)) return NULL;
    if (model_out) *model_out = m;
    return &it;
}

/* 功能：取列表当前选中行的 ID */
static guint64 selected_id(GtkWidget *view, int col)
{
    GtkTreeModel *m = NULL;
    GtkTreeIter *it = selected_iter(view, &m);
    GValue v = G_VALUE_INIT;
    guint64 id = 0;
    if (!it) return 0;
    gtk_tree_model_get_value(m, it, col, &v);
    if (G_VALUE_HOLDS_INT64(&v)) id = (guint64)g_value_get_int64(&v);
    g_value_unset(&v);
    return id;
}

/* UI：好友列表选中变化，切换到该好友的私聊会话 */
static void on_friend_selected(GtkTreeView *tv, gpointer data)
{
    (void)tv; (void)data;
    guint64 uid;
    friend_t *f;
    char title[160];
    if (g_suppress_select) return;
    uid = selected_id(GTK_WIDGET(tv), FC_UID);
    if (!uid) return;
    f = friend_find((uint64_t)uid);   /* 业务：按 uid 查好友记录 */
    if (f) friend_label(f, title, sizeof(title));   /* 业务：生成好友显示名 */
    else g_snprintf(title, sizeof(title), "私聊 #%" G_GUINT64_FORMAT, (uint64_t)uid);
    select_session(SS_FRIEND, (uint64_t)uid, title);   /* 业务：取/建私聊会话并渲染 */
}

/* UI：群组列表选中变化，切换到该群的群聊会话 */
static void on_group_selected(GtkTreeView *tv, gpointer data)
{
    (void)data;
    guint64 gid;
    group_t *g;
    char title[160];
    if (g_suppress_select) return;
    gid = selected_id(GTK_WIDGET(tv), GC_GID);
    if (!gid) return;
    g = group_find((uint64_t)gid);   /* 业务：按 gid 查群组记录 */
    if (g) g_snprintf(title, sizeof(title), "群聊 · %s", g->name);
    else g_snprintf(title, sizeof(title), "群聊 #%" G_GUINT64_FORMAT, (uint64_t)gid);
    select_session(SS_GROUP, (uint64_t)gid, title);   /* 业务：取/建群聊会话并渲染 */
}

/* UI：取当前选中的群组记录，未选中/失效时给出提示 */
static group_t *selected_group(void)
{
    guint64 gid = selected_id(g_group_view, GC_GID);
    group_t *g;

    if (!gid) { set_status("请先选中群组"); return NULL; }
    g = group_find((uint64_t)gid);   /* 业务：按 gid 查群组记录 */
    if (!g) { set_status("群组数据已失效，请刷新列表"); return NULL; }
    return g;
}

/* UI：点「刷新列表」：重新拉取好友与群组 */
static void on_refresh_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    memset(g_friends, 0, sizeof(g_friends));
    memset(g_groups, 0, sizeof(g_groups));
    request_friends(0);   /* 业务：发送好友列表请求(0x0301) */
    request_groups(0);   /* 业务：发送群组列表请求(0x0305) */
}

static GtkWidget *g_add_entry, *g_add_verify;

/* UI：添加好友对话框点发送：提交好友申请 */
static void add_friend_response(GtkDialog *dlg, gint response, gpointer data)
{
    (void)data;
    if (response == GTK_RESPONSE_ACCEPT) {
        const char *text = gtk_entry_get_text(GTK_ENTRY(g_add_entry));
        const char *verify = gtk_entry_get_text(GTK_ENTRY(g_add_verify));
        request_friend_add(text, verify);   /* 业务：规范化账号并发送好友申请(0x0302) */
    }
    gtk_widget_destroy(GTK_WIDGET(dlg));
}

/* UI：点「添加好友」：弹出账号/附言对话框 */
static void on_add_friend_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    GtkWidget *dlg = gtk_dialog_new_with_buttons("添加好友", GTK_WINDOW(g_win),
                                                 GTK_DIALOG_MODAL, "取消", GTK_RESPONSE_CANCEL,
                                                 "发送申请", GTK_RESPONSE_ACCEPT, NULL);
    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new("对方账号："), FALSE, FALSE, 0);
    g_add_entry = gtk_entry_new();
    gtk_box_pack_start(GTK_BOX(box), g_add_entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new("申请附言："), FALSE, FALSE, 0);
    g_add_verify = gtk_entry_new();
    gtk_box_pack_start(GTK_BOX(box), g_add_verify, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(area), box);
    g_signal_connect(dlg, "response", G_CALLBACK(add_friend_response), NULL);
    gtk_widget_show_all(dlg);
    gtk_widget_grab_focus(g_add_entry);
}

/* UI：点「删除」：对选中好友发送删除请求 */
static void on_del_friend_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    guint64 uid = selected_id(g_friend_view, FC_UID);
    buf_t b2;
    if (!uid) { set_status("请先选中好友"); return; }
    g_del_uid = uid;
    buf_init(&b2);
    tlv_put_u64(&b2, 0x01, uid);
    enqueue(CMD_FRIEND_DEL_REQ, next_seq(), &b2);   /* 业务：发送删除好友请求(0x0308) */
    buf_free(&b2);
}

static GtkWidget *g_alias_entry;

/* UI：备注对话框点保存：提交好友备注 */
static void alias_response(GtkDialog *dlg, gint response, gpointer data)
{
    guint64 uid = GPOINTER_TO_UINT(data);
    if (response == GTK_RESPONSE_ACCEPT) {
        const char *text = gtk_entry_get_text(GTK_ENTRY(g_alias_entry));
        buf_t b;
        buf_init(&b);
        tlv_put_u64(&b, 0x01, uid);
        tlv_put_str(&b, 0x02, text);
        enqueue(CMD_FRIEND_ALIAS_SET_REQ, next_seq(), &b);   /* 业务：发送设置备注请求(0x0309) */
        buf_free(&b);
    }
    gtk_widget_destroy(GTK_WIDGET(dlg));
}

/* UI：点「备注」：弹出备注输入对话框 */
static void on_alias_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    guint64 uid = selected_id(g_friend_view, FC_UID);
    GtkWidget *dlg, *area, *box;
    if (!uid) { set_status("请先选中好友"); return; }
    dlg = gtk_dialog_new_with_buttons("设置备注", GTK_WINDOW(g_win), GTK_DIALOG_MODAL,
                                      "取消", GTK_RESPONSE_CANCEL, "保存", GTK_RESPONSE_ACCEPT, NULL);
    area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new("备注名："), FALSE, FALSE, 0);
    g_alias_entry = gtk_entry_new();
    gtk_box_pack_start(GTK_BOX(box), g_alias_entry, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(area), box);
    g_signal_connect(dlg, "response", G_CALLBACK(alias_response), GUINT_TO_POINTER((guint)uid));
    gtk_widget_show_all(dlg);
}

/* ---------------- 群组对话框 ---------------- */

enum { DG_GROUP_NEW, DG_GROUP_RENAME, DG_GROUP_INVITE };

static GtkWidget *g_dlg_f1, *g_dlg_f2;
static guint64 g_dlg_gid;

/* UI：群新建/改名/邀请对话框点确定：按类型提交请求 */
static void group_dialog_response(GtkDialog *dlg, gint response, gpointer data)
{
    int kind = GPOINTER_TO_INT(data);
    char a[192] = "", b[192] = "";

    if (response == GTK_RESPONSE_ACCEPT) {
        g_strlcpy(a, gtk_entry_get_text(GTK_ENTRY(g_dlg_f1)), sizeof(a));
        if (g_dlg_f2) g_strlcpy(b, gtk_entry_get_text(GTK_ENTRY(g_dlg_f2)), sizeof(b));
        switch (kind) {
        case DG_GROUP_NEW: {
            const char *accts[64];
            int n;
            if (!a[0]) { set_status("群名不能为空"); break; }
            n = split_accounts(b, accts, 64);   /* 业务：把逗号分隔账号串拆成数组 */
            if (n == 0) n = friend_accounts(accts, 64);   /* 业务：留空则取全部好友账号 */
            request_group_create(a, accts, n);   /* 业务：发送建群请求(0x0310) */
            sys_line("正在建群「%s」，初始成员 %d 人", a, n);
            break;
        }
        case DG_GROUP_RENAME:
            if (!a[0]) { set_status("群名不能为空"); break; }
            request_group_rename(g_dlg_gid, a);   /* 业务：发送群改名请求(0x0312) */
            break;
        case DG_GROUP_INVITE: {
            const char *accts[64];
            int n = split_accounts(a, accts, 64);   /* 业务：拆分待邀请账号 */
            if (n == 0) { set_status("请填写要邀请的账号"); break; }
            request_group_invite(g_dlg_gid, accts, n, b);   /* 业务：发送邀请入群请求(0x0313) */
            sys_line("正在邀请 %d 人加入群 #%llu", n, (unsigned long long)g_dlg_gid);
            break;
        }
        }
    }
    g_dlg_f1 = NULL;
    g_dlg_f2 = NULL;
    gtk_widget_destroy(GTK_WIDGET(dlg));
}

/* UI：通用群操作对话框（建群/改名/邀请共用同一套输入框） */
static void group_dialog(const char *title, const char *label1, const char *v1,
                         const char *label2, const char *v2, int kind, guint64 gid)
{
    GtkWidget *dlg, *area, *box;

    g_dlg_gid = gid;
    dlg = gtk_dialog_new_with_buttons(title, GTK_WINDOW(g_win), GTK_DIALOG_MODAL,
                                      "取消", GTK_RESPONSE_CANCEL, "确定", GTK_RESPONSE_ACCEPT, NULL);
    gtk_window_set_resizable(GTK_WINDOW(dlg), FALSE);
    area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new(label1), FALSE, FALSE, 0);
    g_dlg_f1 = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(g_dlg_f1), v1 ? v1 : "");
    gtk_box_pack_start(GTK_BOX(box), g_dlg_f1, FALSE, FALSE, 0);
    if (label2) {
        gtk_box_pack_start(GTK_BOX(box), gtk_label_new(label2), FALSE, FALSE, 0);
        g_dlg_f2 = gtk_entry_new();
        gtk_entry_set_text(GTK_ENTRY(g_dlg_f2), v2 ? v2 : "");
        gtk_box_pack_start(GTK_BOX(box), g_dlg_f2, FALSE, FALSE, 0);
    } else {
        g_dlg_f2 = NULL;
    }
    gtk_container_add(GTK_CONTAINER(area), box);
    g_signal_connect(dlg, "response", G_CALLBACK(group_dialog_response), GINT_TO_POINTER(kind));
    gtk_widget_show_all(dlg);
}

/* UI：点「新建」：弹出建群对话框 */
static void on_group_new_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    if (!g_authed) { set_status("请先登录"); return; }
    group_dialog("新建群聊", "群名：", "", "初始成员账号（逗号分隔，留空=全部好友）：", "",
                 DG_GROUP_NEW, 0);
}

/* UI：点「改名」：弹出群改名对话框 */
static void on_group_rename_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    group_t *g = selected_group();
    if (!g) return;
    group_dialog("群改名", "新群名：", g->name, NULL, NULL, DG_GROUP_RENAME, g->gid);
}

/* UI：点「邀请」：弹出邀请入群对话框 */
static void on_group_invite_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    group_t *g = selected_group();
    if (!g) return;
    group_dialog("邀请入群", "账号（逗号分隔）：", "", "附言：", "一起来聊聊",
                 DG_GROUP_INVITE, g->gid);
}

/* UI：点「退出」：请求退出选中群 */
static void on_group_leave_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    group_t *g = selected_group();
    if (!g) return;
    request_group_leave(g->gid);   /* 业务：发送退群请求(0x0314) */
    sys_line("正在退出群聊「%s」", g->name);
}

/* UI：点「解散」：请求解散选中群 */
static void on_group_disband_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    group_t *g = selected_group();
    if (!g) return;
    request_group_disband(g->gid);   /* 业务：发送解散群请求(0x0311) */
    sys_line("正在解散群聊「%s」", g->name);
}

/* 功能：群成员对话框销毁回调 */
static void member_dialog_destroyed(GtkWidget *w, gpointer data)
{
    (void)w; (void)data;
    g_member_dlg = NULL;
    g_member_view = NULL;
    g_member_store = NULL;
}

static char g_kick_acct[33];

/* UI：群成员对话框点「踢出选中」：请求移出该成员 */
static void member_dialog_response(GtkDialog *dlg, gint response, gpointer data)
{
    (void)data;
    if (response == GTK_RESPONSE_APPLY) {
        GtkTreeModel *m;
        GtkTreeIter *it = g_member_view ? selected_iter(g_member_view, &m) : NULL;
        char *acct = NULL;
        if (!it) { set_status("请先选中要移出的成员"); return; }
        gtk_tree_model_get(m, it, 1, &acct, -1);
        if (!acct || !acct[0]) { g_free(acct); set_status("请先选中要移出的成员"); return; }
        g_strlcpy(g_kick_acct, acct, sizeof(g_kick_acct));
        g_free(acct);
        {
            /* 0x03 是「字符串指针数组」：把 char 数组的地址直接强转过去，
             * 数组里存的账号文字会被当成指针解引用，服务端还没收到请求本端就段错误。 */
            const char *accts[1];
            accts[0] = g_kick_acct;
            request_group_kick(g_members_gid, accts, 1);   /* 业务：发送移出成员请求(0x0315) */
        }
        gtk_widget_destroy(GTK_WIDGET(dlg));
        return;
    }
    gtk_widget_destroy(GTK_WIDGET(dlg));
}

/* UI：打开群成员列表对话框 */
static void open_member_dialog(uint64_t gid)
{
    GtkWidget *dlg, *area, *sw, *box;
    const char *names[4] = { "uid", "账号", "昵称", "角色" };
    int w[4] = { 70, 130, 120, 70 };
    int i;

    if (!gid) return;
    if (g_member_dlg) gtk_widget_destroy(g_member_dlg);

    dlg = gtk_dialog_new_with_buttons("群成员", GTK_WINDOW(g_win),
                                      GTK_DIALOG_DESTROY_WITH_PARENT,
                                      "踢出选中", GTK_RESPONSE_APPLY, "关闭", GTK_RESPONSE_CLOSE, NULL);
    gtk_window_set_default_size(GTK_WINDOW(dlg), 420, 360);
    g_member_dlg = dlg;
    g_member_store = gtk_list_store_new(4, G_TYPE_STRING, G_TYPE_STRING,
                                        G_TYPE_STRING, G_TYPE_STRING);
    g_member_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_member_store));
    for (i = 0; i < 4; i++) {
        GtkCellRenderer *cr = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(names[i], cr, "text", i, NULL);
        gtk_tree_view_column_set_sizing(col, GTK_TREE_VIEW_COLUMN_FIXED);
        gtk_tree_view_column_set_fixed_width(col, w[i]);
        gtk_tree_view_append_column(GTK_TREE_VIEW(g_member_view), col);
    }
    sw = scroll_of(g_member_view);
    /* 成员列表至少能看到 6 行：默认尺寸下撑满对话框，窗口缩小时也不低于 6 行 */
    gtk_widget_set_size_request(sw, -1, 240);
    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_container_set_border_width(GTK_CONTAINER(box), 8);
    gtk_box_pack_start(GTK_BOX(box), sw, TRUE, TRUE, 0);
    area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    /* 用 pack 而不是 add：add 默认不伸展，列表会停在自然高度（只有 2 行左右） */
    gtk_box_pack_start(GTK_BOX(area), box, TRUE, TRUE, 0);
    g_signal_connect(dlg, "response", G_CALLBACK(member_dialog_response), NULL);
    g_signal_connect(dlg, "destroy", G_CALLBACK(member_dialog_destroyed), NULL);
    gtk_widget_show_all(dlg);

    g_nmembers = 0;
    g_members_gid = gid;
    g_members_next = 0;
    request_group_info(gid, 0);   /* 业务：发送群信息请求(0x030F)，分页拉成员 */
}

/* UI：点「成员」：打开选中群的成员对话框 */
static void on_group_member_clicked(GtkButton *b, gpointer data)
{
    guint64 gid;

    (void)b; (void)data;
    gid = selected_id(g_group_view, GC_GID);
    if (!gid) { set_status("请先选中群组"); return; }
    open_member_dialog(gid);
}

/* UI：取输入框内容发到当前会话，并在本地回显 */
static void send_current(void)
{
    session_t *s = &g_sessions[g_cur_session];
    const char *text = gtk_entry_get_text(GTK_ENTRY(g_input));
    if (!g_authed || !text[0]) return;
    if (s->kind == SS_FRIEND) {
        send_p2p(s->key, text);   /* 业务：发送私聊消息(0x0501) */
        session_add_line(s, g_uid, 0, text, 1, 0, now_ms());   /* 业务：把消息追加进会话记录 */
        log_view_append("我", text, 1, 0, now_ms());
    } else if (s->kind == SS_GROUP) {
        send_group(s->key, text);   /* 业务：发送群聊消息(0x0503) */
        session_add_line(s, g_uid, 0, text, 1, 0, now_ms());   /* 业务：把消息追加进会话记录 */
        log_view_append("我", text, 1, 0, now_ms());
    } else {
        set_status("请先在左侧选择好友或群组");
        return;
    }
    gtk_entry_set_text(GTK_ENTRY(g_input), "");
}

/* UI：点「发送」 */
static void on_send_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    send_current();
}

/* UI：输入框回车发送 */
static gboolean on_input_activate(GtkEntry *e, gpointer data)
{
    (void)e; (void)data;
    send_current();
    return TRUE;
}

/* 发送侧入口：先选中好友，再挑本地文件；摘要与分块都在工作线程做，界面不会卡住 */
/* UI：点「发送文件」：选本地文件后按当前会话类型发起传输 */
static void on_file_clicked(GtkButton *b, gpointer data)
{
    session_t *s = &g_sessions[g_cur_session];
    friend_t *fr = NULL;
    group_t *gp = NULL;
    GtkWidget *dlg;
    char title[192];

    (void)b; (void)data;
    if (!g_authed) { set_status("请先登录"); return; }
    if (s->kind == SS_GROUP) {
        gp = group_find(s->key);   /* 业务：按 gid 查群组记录 */
        if (!gp) { set_status("该会话对应的群组记录已丢失，点“刷新”重新拉取"); return; }
        g_snprintf(title, sizeof(title), "选择要发到群「%s」的文件", gp->name);
    } else if (s->kind == SS_FRIEND) {
        fr = friend_find(s->key);   /* 业务：按 uid 查好友记录 */
        if (!fr) { set_status("该会话对应的好友记录已丢失，点“刷新”重新拉取"); return; }
        g_snprintf(title, sizeof(title), "选择要发给 %s 的文件",
                   fr->nickname[0] ? fr->nickname : fr->account);
    } else {
        set_status("请先在左侧选择好友或群聊，文件只在会话双方之间中转");
        return;
    }

    dlg = gtk_file_chooser_dialog_new(title, GTK_WINDOW(g_win),
                                      GTK_FILE_CHOOSER_ACTION_OPEN,
                                      "取消", GTK_RESPONSE_CANCEL, "发送", GTK_RESPONSE_ACCEPT, NULL);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *picked = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (picked) {
            if (gp) file_offer_group(s->key, picked);   /* 业务：发起群文件发送 */
            else if (fr) file_offer(fr->account, picked);   /* 业务：发起私聊文件发送 */
            g_free(picked);
        }
    }
    gtk_widget_destroy(dlg);
}

/* UI：点「待处理文件」：拉取待接收文件列表 */
static void on_pending_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    if (!g_authed) { set_status("请先登录"); return; }
    request_file_pending();   /* 业务：发送待处理文件请求(0x0611) */
    set_status("正在拉取待处理文件（0x0611）");
}

/* 系统消息单独占一个会话，点进好友或群聊后就回不去了，这里给一个入口 */
/* UI：点「系统消息」：切回系统消息会话 */
static void on_syslog_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    select_session(SS_LOG, 0, "系统消息");   /* 业务：切换到系统消息会话并渲染 */
    set_status("已切回系统消息");
}

/* UI：取消好友/群组列表的当前选中 */
static void unselect_all_lists(void)
{
    if (g_friend_view)
        gtk_tree_selection_unselect_all(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_friend_view)));
    if (g_group_view)
        gtk_tree_selection_unselect_all(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_group_view)));
}

/* 点列表以外的地方（聊天区、输入框、工具条、窗口空白处）就取消好友/群组行的选中。
 * 侧边栏里的按钮（删除、备注、成员…）要的正是当前选中项，所以点在侧边栏内不取消。 */
/* UI：点窗口空白处取消好友/群组列表的选中 */
static gboolean on_win_button_press(GtkWidget *w, GdkEventButton *ev, gpointer data)
{
    GtkAllocation a;
    gint lx = 0, ly = 0;

    (void)w; (void)data;
    if (ev->type != GDK_BUTTON_PRESS || ev->button != 1) return FALSE;
    if (g_left && gtk_widget_translate_coordinates(g_win, g_left, (gint)ev->x, (gint)ev->y,
                                                  &lx, &ly)) {
        gtk_widget_get_allocation(g_left, &a);
        if (lx >= 0 && ly >= 0 && lx < a.width && ly < a.height) return FALSE;
    }
    unselect_all_lists();
    return FALSE;
}

/* 点在列表里但没点中任何一行：同样取消选中 */
/* UI：点列表空白处取消选中 */
static gboolean on_list_button_press(GtkWidget *view, GdkEventButton *ev, gpointer data)
{
    GtkTreePath *path = NULL;

    (void)data;
    if (ev->type != GDK_BUTTON_PRESS || ev->button != 1) return FALSE;
    if (gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(view), (gint)ev->x, (gint)ev->y,
                                      &path, NULL, NULL, NULL))
        gtk_tree_path_free(path);
    else
        unselect_all_lists();
    return FALSE;
}

/* ---------------- 布局 ---------------- */

/* UI：在网格里放一个右对齐标签 */
static GtkWidget *add_label(GtkGrid *grid, const char *text, int col, int row)
{
    GtkWidget *l = gtk_label_new(text);
    gtk_widget_set_halign(l, GTK_ALIGN_END);
    gtk_grid_attach(grid, l, col, row, 1, 1);
    return l;
}

/* UI：在网格里放一个定宽输入框 */
static GtkWidget *add_entry(GtkGrid *grid, int col, int row, int w, const char *text)
{
    GtkWidget *e = gtk_entry_new();
    if (text) gtk_entry_set_text(GTK_ENTRY(e), text);
    gtk_widget_set_size_request(e, w, -1);
    gtk_grid_attach(grid, e, col, row, 1, 1);
    return e;
}

/* UI：给控件套一个无阴影标题框 */
static GtkWidget *frame_with(const char *title, GtkWidget *child)
{
    GtkWidget *f = gtk_frame_new(title);
    gtk_frame_set_shadow_type(GTK_FRAME(f), GTK_SHADOW_NONE);
    gtk_container_add(GTK_CONTAINER(f), child);
    return f;
}

/* UI：给控件套一个自动滚动窗口 */
static GtkWidget *scroll_of(GtkWidget *child)
{
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(sw), child);
    return sw;
}

/* UI：搭建整个控件树：顶部工具条、好友/群组侧栏、聊天区、文件传输表、状态栏，并连接信号 */
static void build_ui(void)
{
    GtkWidget *top, *paned, *left, *right, *box, *fbox;
    const char *fn[N_FRIEND_COLS] = { "账号", "昵称", "备注", "状态", "uid" };
    const char *gn[N_GROUP_COLS] = { "群名", "人数", "角色", "gid" };
    int fw[N_FRIEND_COLS] = { 140, 110, 90, 60, 90 };
    int gw[N_GROUP_COLS] = { 170, 60, 70, 90 };
    GType ft[N_FRIEND_COLS], gt[N_GROUP_COLS];
    int i;

    for (i = 0; i < N_FRIEND_COLS; i++) ft[i] = G_TYPE_STRING;
    ft[FC_UID] = G_TYPE_INT64;
    for (i = 0; i < N_GROUP_COLS; i++) gt[i] = G_TYPE_STRING;
    gt[GC_GID] = G_TYPE_INT64;

    g_win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(g_win), "CCP v2 聊天客户端（Linux / GTK3）");
    gtk_window_set_default_size(GTK_WINDOW(g_win), 1080, 760);
    g_signal_connect(g_win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(box), 8);
    gtk_container_add(GTK_CONTAINER(g_win), box);

    /* 两行工具条：一行链路参数，一行账号操作，避免把窗口撑得比屏幕还宽 */
    top = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(top), 6);
    gtk_grid_set_row_spacing(GTK_GRID(top), 6);
    add_label(GTK_GRID(top), "服务器", 0, 0);
    g_host = add_entry(GTK_GRID(top), 1, 0, 110, "127.0.0.1");
    add_label(GTK_GRID(top), "端口", 2, 0);
    g_port = add_entry(GTK_GRID(top), 3, 0, 56, "9527");
    g_btn_conn = gtk_toggle_button_new_with_label("连接");
    gtk_grid_attach(GTK_GRID(top), g_btn_conn, 4, 0, 1, 1);
    g_btn_refresh = gtk_button_new_with_label("刷新列表");
    gtk_grid_attach(GTK_GRID(top), g_btn_refresh, 5, 0, 1, 1);
    /* 系统消息入口放在「刷新列表」旁边，别的按钮位置不动 */
    g_btn_syslog = gtk_button_new_with_label("系统消息");
    gtk_grid_attach(GTK_GRID(top), g_btn_syslog, 6, 0, 1, 1);
    add_label(GTK_GRID(top), "账号", 0, 1);
    g_acc = add_entry(GTK_GRID(top), 1, 1, 110, "");
    add_label(GTK_GRID(top), "密码", 2, 1);
    g_pass = add_entry(GTK_GRID(top), 3, 1, 96, "");
    gtk_entry_set_visibility(GTK_ENTRY(g_pass), FALSE);
    add_label(GTK_GRID(top), "昵称", 4, 1);
    g_nick = add_entry(GTK_GRID(top), 5, 1, 96, "");
    g_btn_reg = gtk_button_new_with_label("注册");
    g_btn_login = gtk_button_new_with_label("登录");
    g_btn_logout = gtk_button_new_with_label("登出");
    gtk_grid_attach(GTK_GRID(top), g_btn_reg, 6, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(top), g_btn_login, 7, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(top), g_btn_logout, 8, 1, 1, 1);
    gtk_box_pack_start(GTK_BOX(box), top, FALSE, FALSE, 0);

    g_profile = gtk_label_new("未连接");
    gtk_widget_set_halign(g_profile, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(box), g_profile, FALSE, FALSE, 0);

    paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_position(GTK_PANED(paned), 380);
    gtk_box_pack_start(GTK_BOX(box), paned, TRUE, TRUE, 0);

    left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    g_left = left;

    g_friend_store = gtk_list_store_new(N_FRIEND_COLS, ft[0], ft[1], ft[2], ft[3], ft[4]);
    g_friend_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_friend_store));
    /* uid 列只用于回查数据，不生成可见列 */
    for (i = 0; i < FC_UID; i++) {
        GtkCellRenderer *cr = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(fn[i], cr, "text", i, NULL);
        gtk_tree_view_column_set_sizing(col, GTK_TREE_VIEW_COLUMN_FIXED);
        gtk_tree_view_column_set_fixed_width(col, fw[i]);
        gtk_tree_view_append_column(GTK_TREE_VIEW(g_friend_view), col);
    }
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_friend_view)),
                                GTK_SELECTION_SINGLE);

    fbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    g_btn_addf = gtk_button_new_with_label("添加好友");
    g_btn_delf = gtk_button_new_with_label("删除");
    g_btn_alias = gtk_button_new_with_label("备注");
    gtk_box_pack_start(GTK_BOX(fbox), g_btn_addf, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(fbox), g_btn_delf, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(fbox), g_btn_alias, TRUE, TRUE, 0);

    {
        GtkWidget *f1 = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        gtk_box_pack_start(GTK_BOX(f1), scroll_of(g_friend_view), TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(f1), fbox, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(left), frame_with("好友", f1), TRUE, TRUE, 0);
    }

    g_group_store = gtk_list_store_new(N_GROUP_COLS, gt[0], gt[1], gt[2], gt[3]);
    g_group_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_group_store));
    for (i = 0; i < GC_GID; i++) {
        GtkCellRenderer *cr = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(gn[i], cr, "text", i, NULL);
        gtk_tree_view_column_set_sizing(col, GTK_TREE_VIEW_COLUMN_FIXED);
        gtk_tree_view_column_set_fixed_width(col, gw[i]);
        gtk_tree_view_append_column(GTK_TREE_VIEW(g_group_view), col);
    }
    {
        GtkWidget *gbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        GtkWidget *gbtns = gtk_grid_new();
        gtk_grid_set_column_spacing(GTK_GRID(gbtns), 4);
        gtk_grid_set_row_spacing(GTK_GRID(gbtns), 4);
        g_btn_gnew = gtk_button_new_with_label("新建");
        g_btn_grename = gtk_button_new_with_label("改名");
        g_btn_ginvite = gtk_button_new_with_label("邀请");
        g_btn_gmember = gtk_button_new_with_label("成员");
        g_btn_gleave = gtk_button_new_with_label("退出");
        g_btn_gdisband = gtk_button_new_with_label("解散");
        gtk_grid_attach(GTK_GRID(gbtns), g_btn_gnew, 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(gbtns), g_btn_grename, 1, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(gbtns), g_btn_ginvite, 2, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(gbtns), g_btn_gmember, 0, 1, 1, 1);
        gtk_grid_attach(GTK_GRID(gbtns), g_btn_gleave, 1, 1, 1, 1);
        gtk_grid_attach(GTK_GRID(gbtns), g_btn_gdisband, 2, 1, 1, 1);
        /* 和上面那排好友按钮一样：列等宽，侧边栏拉宽时按钮等比例跟着变大 */
        gtk_grid_set_column_homogeneous(GTK_GRID(gbtns), TRUE);
        gtk_widget_set_hexpand(g_btn_gnew, TRUE);
        gtk_widget_set_hexpand(g_btn_grename, TRUE);
        gtk_widget_set_hexpand(g_btn_ginvite, TRUE);
        gtk_widget_set_hexpand(g_btn_gmember, TRUE);
        gtk_widget_set_hexpand(g_btn_gleave, TRUE);
        gtk_widget_set_hexpand(g_btn_gdisband, TRUE);
        gtk_box_pack_start(GTK_BOX(gbox), scroll_of(g_group_view), TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(gbox), gbtns, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(left), frame_with("群组", gbox), TRUE, TRUE, 0);
    }
    gtk_paned_add1(GTK_PANED(paned), left);

    right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    g_logview = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(g_logview), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(g_logview), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(g_logview), GTK_WRAP_WORD_CHAR);
    {
        GtkWidget *chat_frame = gtk_frame_new(NULL);
        GtkWidget *fl = gtk_label_new("系统消息");
        gtk_frame_set_label_widget(GTK_FRAME(chat_frame), fl);
        g_conv_title = fl;
        gtk_frame_set_shadow_type(GTK_FRAME(chat_frame), GTK_SHADOW_NONE);
        gtk_container_add(GTK_CONTAINER(chat_frame), scroll_of(g_logview));
        gtk_box_pack_start(GTK_BOX(right), chat_frame, TRUE, TRUE, 0);
    }

    {
        GtkWidget *in = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        g_input = gtk_entry_new();
        g_btn_send = gtk_button_new_with_label("发送");
        g_btn_file = gtk_button_new_with_label("发送文件…");
        g_btn_pending = gtk_button_new_with_label("待处理文件");
        gtk_entry_set_width_chars(GTK_ENTRY(g_input), 30);
        gtk_box_pack_start(GTK_BOX(in), g_input, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(in), g_btn_send, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(in), g_btn_file, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(in), g_btn_pending, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(right), in, FALSE, FALSE, 0);
    }

    {
        /* 文件传输列表：与 Windows 端右下角那张表一致，发送与接收都列在这里 */
        static const char *xn[N_XFER_COLS] = { "文件", "方向", "状态 / 进度", "操作" };
        static const int xw[N_XFER_COLS] = { 140, 160, 240, 120 };
        GType xt[N_XFER_COLS];
        GtkWidget *sw;
        for (i = 0; i < N_XFER_COLS; i++) xt[i] = G_TYPE_STRING;
        g_xfer_store = gtk_list_store_new(N_XFER_COLS, xt[0], xt[1], xt[2], xt[3]);
        g_xfer_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_xfer_store));
        gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(g_xfer_view), TRUE);
        for (i = 0; i < N_XFER_COLS; i++) {
            GtkCellRenderer *cr = gtk_cell_renderer_text_new();
            GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(xn[i], cr,
                                                                              "text", i, NULL);
            gtk_tree_view_column_set_sizing(col, GTK_TREE_VIEW_COLUMN_FIXED);
            gtk_tree_view_column_set_fixed_width(col, xw[i]);
            gtk_tree_view_append_column(GTK_TREE_VIEW(g_xfer_view), col);
            if (i == XC_ACT) g_xfer_act_col = col;
        }
        g_signal_connect(g_xfer_view, "button-press-event", G_CALLBACK(on_xfer_button_press), NULL);
        gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_xfer_view)),
                                    GTK_SELECTION_NONE);
        sw = gtk_scrolled_window_new(NULL, NULL);
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
                                       GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
        gtk_widget_set_size_request(sw, -1, 110);
        gtk_container_add(GTK_CONTAINER(sw), g_xfer_view);
        gtk_box_pack_start(GTK_BOX(right), frame_with("文件传输列表", sw), FALSE, FALSE, 0);
    }
    gtk_paned_add2(GTK_PANED(paned), right);

    g_status = gtk_label_new("请连接服务器并登录");
    gtk_widget_set_halign(g_status, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(box), g_status, FALSE, FALSE, 0);

    gtk_widget_set_sensitive(g_btn_login, FALSE);
    gtk_widget_set_sensitive(g_btn_reg, FALSE);
    gtk_widget_set_sensitive(g_btn_logout, FALSE);
    gtk_widget_set_sensitive(g_btn_send, FALSE);
    gtk_widget_set_sensitive(g_btn_file, FALSE);
    gtk_widget_set_sensitive(g_btn_pending, FALSE);
    gtk_widget_set_sensitive(g_input, FALSE);
    gtk_widget_set_sensitive(g_btn_addf, FALSE);
    gtk_widget_set_sensitive(g_btn_delf, FALSE);
    gtk_widget_set_sensitive(g_btn_alias, FALSE);
    gtk_widget_set_sensitive(g_btn_refresh, FALSE);
    gtk_widget_set_sensitive(g_btn_gnew, FALSE);
    gtk_widget_set_sensitive(g_btn_grename, FALSE);
    gtk_widget_set_sensitive(g_btn_ginvite, FALSE);
    gtk_widget_set_sensitive(g_btn_gmember, FALSE);
    gtk_widget_set_sensitive(g_btn_gleave, FALSE);
    gtk_widget_set_sensitive(g_btn_gdisband, FALSE);

    g_signal_connect(g_btn_conn, "clicked", G_CALLBACK(on_conn_clicked), NULL);
    g_signal_connect(g_btn_login, "clicked", G_CALLBACK(on_login_clicked), NULL);
    g_signal_connect(g_btn_reg, "clicked", G_CALLBACK(on_register_clicked), NULL);
    g_signal_connect(g_btn_logout, "clicked", G_CALLBACK(on_logout_clicked), NULL);
    g_signal_connect(g_btn_send, "clicked", G_CALLBACK(on_send_clicked), NULL);
    g_signal_connect(g_btn_file, "clicked", G_CALLBACK(on_file_clicked), NULL);
    g_signal_connect(g_btn_pending, "clicked", G_CALLBACK(on_pending_clicked), NULL);
    g_signal_connect(g_input, "activate", G_CALLBACK(on_input_activate), NULL);
    g_signal_connect(g_btn_addf, "clicked", G_CALLBACK(on_add_friend_clicked), NULL);
    g_signal_connect(g_btn_delf, "clicked", G_CALLBACK(on_del_friend_clicked), NULL);
    g_signal_connect(g_btn_alias, "clicked", G_CALLBACK(on_alias_clicked), NULL);
    g_signal_connect(g_btn_syslog, "clicked", G_CALLBACK(on_syslog_clicked), NULL);
    g_signal_connect(g_btn_refresh, "clicked", G_CALLBACK(on_refresh_clicked), NULL);
    g_signal_connect(g_btn_gnew, "clicked", G_CALLBACK(on_group_new_clicked), NULL);
    g_signal_connect(g_btn_grename, "clicked", G_CALLBACK(on_group_rename_clicked), NULL);
    g_signal_connect(g_btn_ginvite, "clicked", G_CALLBACK(on_group_invite_clicked), NULL);
    g_signal_connect(g_btn_gmember, "clicked", G_CALLBACK(on_group_member_clicked), NULL);
    g_signal_connect(g_btn_gleave, "clicked", G_CALLBACK(on_group_leave_clicked), NULL);
    g_signal_connect(g_btn_gdisband, "clicked", G_CALLBACK(on_group_disband_clicked), NULL);
    g_signal_connect(g_friend_view, "cursor-changed", G_CALLBACK(on_friend_selected), NULL);
    g_signal_connect(g_group_view, "cursor-changed", G_CALLBACK(on_group_selected), NULL);
    g_signal_connect(g_win, "button-press-event", G_CALLBACK(on_win_button_press), NULL);
    g_signal_connect(g_friend_view, "button-press-event", G_CALLBACK(on_list_button_press), NULL);
    g_signal_connect(g_group_view, "button-press-event", G_CALLBACK(on_list_button_press), NULL);

    gtk_widget_show_all(g_win);
}

/* UI：加载全局样式表，并给聊天视图创建颜色标签 */
static void apply_css(void)
{
    GtkCssProvider *p = gtk_css_provider_new();
    GtkTextBuffer *buf;
    const char *css =
        "window { background:#F5F7FA; }"
        "frame > label { color:#1F4E79; font-weight:bold; }"
        "button { padding:3px 10px; }"
        "treeview.view, textview { background-color:#FFFFFF; color:#202124; }"
        /* 上面那条白底会连选中行一起盖掉，主题的选中底色没了、字还是白字，
         * 选中哪一行哪一行就“消失”。这里把选中态的底色和字色都显式写死。 */
        "treeview.view:selected, treeview.view:selected:focus,"
        "treeview.view:selected:hover { background-color:#1F4E79; color:#FFFFFF; }"
        "treeview.view:selected cell { color:#FFFFFF; }"
        "entry { background-color:#FFFFFF; }";
    gtk_css_provider_load_from_data(p, css, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
                                             GTK_STYLE_PROVIDER(p),
                                             GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(p);

    buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(g_logview));
    gtk_text_buffer_create_tag(buf, "dim", "foreground", "#7A8699", NULL);
    gtk_text_buffer_create_tag(buf, "sys", "foreground", "#1F4E79", NULL);
    gtk_text_buffer_create_tag(buf, "self", "foreground", "#1B5E20", NULL);
    gtk_text_buffer_create_tag(buf, "peer", "foreground", "#202124", NULL);
}

/* ---------------- 入口 ---------------- */

/* [测试员专用] 仅用于无人值守自动连接/登录，普通客户端不使用 */
/* Xvfb 无人值守取证用：自动连接、自动登录、定时截图、定时退出。 */
static gboolean auto_tick(gpointer data)
{
    (void)data;
    if (!g_connected) {
        g_want_link = 1;
        return G_SOURCE_CONTINUE;
    }
    if (!g_no_login && !g_authed && !g_waiting_login) request_salt_login();
    return G_SOURCE_CONTINUE;
}

/* [测试员专用] 仅用于无人值守取证截图，普通客户端不使用 */
/* 功能：截图取证 */
static gboolean shot_grab(gpointer path)
{
    GdkWindow *win, *root;
    GdkPixbuf *pb = NULL;
    int w, h, ox = 0, oy = 0;

    win = gtk_widget_get_window(g_win);
    w = gtk_widget_get_allocated_width(g_win);
    h = gtk_widget_get_allocated_height(g_win);
    if (!win || w <= 0 || h <= 0) {
        g_print("[ccp-gtk] 窗口未就绪，无法截图\n");
        return G_SOURCE_REMOVE;
    }
    gdk_display_sync(gdk_window_get_display(win));
    /* 抓根窗口上本窗口占据的那块屏幕区域：合成器下这才是屏幕上真正刷出来的内容，
     * 直接抓窗口自己的位图有可能停在旧的一帧上。 */
    gdk_window_get_origin(win, &ox, &oy);
    root = gdk_get_default_root_window();
    if (ox >= 0 && oy >= 0)
        pb = gdk_pixbuf_get_from_window(root, ox, oy, w, h);
    if (!pb)
        pb = gdk_pixbuf_get_from_window(win, 0, 0, w, h);
    if (!pb) {
        g_print("[ccp-gtk] 抓取窗口位图失败\n");
        return G_SOURCE_REMOVE;
    }
    if (gdk_pixbuf_save(pb, (const char *)path, "png", NULL, NULL))
        g_print("[ccp-gtk] 截图已保存：%s (%dx%d @%d,%d)\n", (const char *)path, w, h, ox, oy);
    else
        g_print("[ccp-gtk] 截图保存失败：%s\n", (const char *)path);
    g_object_unref(pb);
    return G_SOURCE_REMOVE;
}

/* [测试员专用] 仅用于无人值守定时截图取证，普通客户端不使用 */
/* 功能：定时截图取证 */
static gboolean shot_tick(gpointer path)
{
    /* 窗口可能被别的客户端窗口遮住或还没映射，先提到最前，再等合成器刷新一帧 */
    gtk_window_present(GTK_WINDOW(g_win));
    while (gtk_events_pending()) gtk_main_iteration();
    g_timeout_add(400, shot_grab, path);
    return G_SOURCE_REMOVE;
}

/* [测试员专用] 仅用于无人值守定时退出，普通客户端不使用 */
/* 功能：定时退出程序 */
static gboolean quit_tick(gpointer data)
{
    (void)data;
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

/* [测试员专用] 仅用于解析 --do 无人值守脚本动作，普通客户端不使用 */
/* 动作脚本：--do 建群:名称|账号,账号，中文或英文关键字都接受 */
static void add_act(const char *spec)
{
    static const struct { const char *kw; int kind; } kw[] = {
        { "建群", AA_CREATE }, { "改名", AA_RENAME }, { "邀请", AA_INVITE },
        { "群发", AA_GSEND },   { "成员", AA_INFO },   { "踢人", AA_KICK },
        { "退群", AA_LEAVE },   { "解散", AA_DISBAND }, { "发文件", AA_SEND },
        { "群文件", AA_GFILE }, { "加好友", AA_ADDF }, { "注册", AA_REG },
        { "create", AA_CREATE }, { "rename", AA_RENAME }, { "invite", AA_INVITE },
        { "gsend", AA_GSEND },   { "info", AA_INFO },     { "kick", AA_KICK },
        { "leave", AA_LEAVE },   { "disband", AA_DISBAND }, { "sendfile", AA_SEND },
        { "gfile", AA_GFILE },   { "addf", AA_ADDF },     { "reg", AA_REG }
    };
    const char *colon = strchr(spec, ':');
    const char *rest, *bar;
    size_t klen, i;
    act_t *ac;

    if (!colon) {
        g_print("--do 需要写成 动作:参数[|参数2]，例如 --do 建群:实验小组\n");
        return;
    }
    if (g_nacts >= (int)G_N_ELEMENTS(g_acts)) {
        g_print("--do 动作最多 %d 条\n", (int)G_N_ELEMENTS(g_acts));
        return;
    }
    klen = (size_t)(colon - spec);
    ac = &g_acts[g_nacts];
    memset(ac, 0, sizeof(*ac));
    for (i = 0; i < G_N_ELEMENTS(kw); i++) {
        if (strlen(kw[i].kw) == klen && !strncmp(spec, kw[i].kw, klen)) {
            ac->kind = kw[i].kind;
            break;
        }
    }
    if (i == G_N_ELEMENTS(kw)) {
        g_print("未知的动作「%.*s」，可用：建群/改名/邀请/群发/成员/踢人/退群/解散/发文件/群文件/加好友/注册\n",
                (int)klen, spec);
        return;
    }
    rest = colon + 1;
    bar = strchr(rest, '|');
    if (bar) {
        g_strlcpy(ac->a, rest, (size_t)(bar - rest) + 1 < sizeof(ac->a)
                       ? (size_t)(bar - rest) + 1 : sizeof(ac->a));
        g_strlcpy(ac->b, bar + 1, sizeof(ac->b));
    } else {
        g_strlcpy(ac->a, rest, sizeof(ac->a));
    }
    g_nacts++;
}

/* 功能：程序入口：初始化并进入事件循环 */
int main(int argc, char **argv)
{
    int i, auto_delay = 3;
    const char *auto_host = "127.0.0.1", *auto_acc = NULL, *auto_pass = NULL, *shot = NULL;
    int auto_port = 9527, quit_after = 0, shot_at = 0;

    gtk_init(&argc, &argv);
    /* POSIX/C 语言环境下 printf 会把 UTF-8 中文替换成 '?'，取证日志需要真正的 UTF-8 输出 */
    setlocale(LC_ALL, "");
    if (!g_getenv("LC_ALL") && !g_getenv("LC_CTYPE") && !g_getenv("LANG"))
        setlocale(LC_ALL, "C.utf8");
    /* 服务端按 (from_uid, client_msg_no) 去重，固定起点会让重启后的第一条消息被判为重放 */
    g_client_msg_no = (now_ms() << 20) | (random_u64() & 0xFFFFFu);
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--host") && i + 1 < argc) auto_host = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) auto_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--user") && i + 1 < argc) auto_acc = argv[++i];
        else if (!strcmp(argv[i], "--pass") && i + 1 < argc) auto_pass = argv[++i];
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
        else if (!strcmp(argv[i], "--to") && i + 1 < argc)
            g_strlcpy(g_auto_send_acct, argv[++i], sizeof(g_auto_send_acct));
        else if (!strcmp(argv[i], "--text") && i + 1 < argc)
            g_strlcpy(g_auto_send_text, argv[++i], sizeof(g_auto_send_text));
        else if (!strcmp(argv[i], "--delay") && i + 1 < argc) auto_delay = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--do") && i + 1 < argc) add_act(argv[++i]);
        else if (!strcmp(argv[i], "--accept-invite")) g_auto_accept_invite = 1;
        else if (!strcmp(argv[i], "--no-login")) g_no_login = 1;
        else if (!strcmp(argv[i], "--accept-file")) g_auto_accept_file = 1;
        else if (!strcmp(argv[i], "--recv-dir") && i + 1 < argc)
            g_strlcpy(g_recv_dir, argv[++i], sizeof(g_recv_dir));
        else if (!strcmp(argv[i], "--stop-chunks") && i + 1 < argc)
            g_stop_chunks = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--shot-at") && i + 1 < argc) shot_at = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quit") && i + 1 < argc) quit_after = atoi(argv[++i]);
        else {
            g_print("用法: %s [--host H] [--port P] [--user 账号 --pass 密码]\n"
                    "         [--to 好友账号 --text 内容] [--shot 文件.png] [--delay 秒] [--quit 秒]\n"
                    "         [--do 建群:群名|账号,账号] [--do 群发:群名|内容] [--do 成员:群名] …\n"
                    "         [--do 加好友:账号|附言] [--do 注册:账号|密码] [--no-login] 只连接不登录\n"
                    "         [--do 发文件:好友账号|本地路径] [--recv-dir 下载目录] [--accept-file]\n"
                    "         [--shot-at 秒] 覆盖默认截图时刻 [--stop-chunks N] 收满 N 块后断线，用于验证 0x0611+0x0609 续传\n",
                    argv[0]);
            return 2;
        }
    }

    if (g_recv_dir[0] && g_mkdir_with_parents(g_recv_dir, 0755) != 0) {
        g_print("无法创建下载目录 %s\n", g_recv_dir);
        g_recv_dir[0] = 0;
    }

    if (g_nacts > 0)
        g_print("[ccp-gtk] 已登记 %d 个脚本动作\n", g_nacts);

    build_ui();
    apply_css();
    {
        session_t *s = session_get(SS_LOG, 0, 1);
        g_strlcpy(s->title, "系统消息", sizeof(s->title));
        g_cur_session = (int)(s - g_sessions);
        render_session();
    }

    g_outq = g_async_queue_new();
    g_evq = g_async_queue_new();
    g_ioq = g_async_queue_new();
    net_init();
    g_timeout_add(50, drain_events, NULL);
    g_timeout_add(25000, hb_tick, NULL);
    g_timeout_add(2000, file_tick, NULL);
    g_timeout_add(500, xfer_tick, NULL);
    if (pthread_create(&g_worker, NULL, worker_main, NULL) != 0)
        set_status("无法创建网络线程");

    if (auto_acc && auto_pass) {
        g_snprintf(g_host_text, sizeof(g_host_text), "%s", auto_host);
        g_port_num = auto_port;
        g_strlcpy(g_login_account, auto_acc, sizeof(g_login_account));
        g_strlcpy(g_login_password, auto_pass, sizeof(g_login_password));
        gtk_entry_set_text(GTK_ENTRY(g_acc), auto_acc);
        gtk_entry_set_text(GTK_ENTRY(g_pass), auto_pass);
        g_timeout_add(auto_delay * 1000, auto_tick, NULL);
    }
    if (g_nacts > 0) g_timeout_add((auto_delay + 2) * 1000, auto_act_tick, NULL);
    /* 脚本动作会拖后界面稳定时间，截图点按动作数顺延 */
    if (shot)
        g_timeout_add((shot_at > 0 ? shot_at : auto_delay + 9 + 2 * g_nacts) * 1000,
                      shot_tick, (gpointer)shot);
    if (quit_after > 0) g_timeout_add(quit_after * 1000, quit_tick, NULL);

    gtk_main();

    g_running = 0;
    pthread_join(g_worker, NULL);
    /* 工作线程退出时不再消费 IO 任务，这里把残留任务释放掉，取证日志的泄漏统计才干净 */
    {
        iojob_t *j;
        while ((j = g_async_queue_try_pop(g_ioq)) != NULL) iojob_free(j);
    }
    g_async_queue_unref(g_outq);
    g_async_queue_unref(g_evq);
    g_async_queue_unref(g_ioq);
    net_cleanup();
    return 0;
}
