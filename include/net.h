#ifndef NET_H
#define NET_H

#include <stdint.h>
#include <stddef.h>
#include "ccp.h"
#include "tlv.h"

#ifdef _WIN32
/* winsock 的 fd_set 是固定长度数组，FD_SET 在满了之后静默丢弃套接字；
 * 默认 64 放不下"监听套接字 + MAX_CONN 条连接"。 */
#  ifndef FD_SETSIZE
#    define FD_SETSIZE 128
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
typedef SOCKET sock_t; /* 套接字句柄类型：Windows 下为 SOCKET（无符号指针宽度） */
#  define SOCK_INVALID INVALID_SOCKET /* 无效套接字常量：Windows 用 INVALID_SOCKET(~0) 表示空闲或错误句柄 */
#  define sock_close closesocket /* 统一关闭套接字的封装：Windows 下映射到 closesocket */
#else
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <unistd.h>
typedef int sock_t; /* 套接字句柄类型：POSIX 下为 int 文件描述符 */
#  define SOCK_INVALID (-1) /* 无效套接字常量：POSIX 用 -1 表示空闲或错误句柄 */
#  define sock_close close /* 统一关闭套接字的封装：POSIX 下映射到 close */
#endif

typedef struct {
    sock_t fd;/* 套接字句柄；SOCK_INVALID 表示该连接槽位为空闲*/
    uint8_t *rx;/* 接收缓冲区指针（动态扩容），存放尚未解析的原始字节*/
    size_t rxlen;/* 接收缓冲区中已收到但未处理的字节数*/
    size_t rxcap;/* 接收缓冲区的已分配容量*/
    uint8_t *tx;/* 发送缓冲区指针（动态扩容），存放待发送的字节*/
    size_t txlen;/* 发送缓冲区中尚未发出的字节数*/
    size_t txcap;/* 发送缓冲区的已分配容量*/
    int state;/* 连接状态：CS_INIT=0 未认证，CS_AUTHED=1 已登录，CS_CLOSED=2 已关闭*/
    uint64_t user_id;/* 登录成功后绑定的用户 ID；未登录为 0*/
    uint8_t status;/* 用户在线状态：ST_OFFLINE/ST_ONLINE/ST_BUSY/ST_AWAY/ST_HIDDEN*/
    uint8_t skey[32];/* 会话密钥，登录时由会话 ID 拷贝而来，用于加密及定位会话*/
    char device[64];/* 客户端设备标识（登录时上报，用于多端/顶号判断）*/
    uint64_t last_ms;/* 最近一次活动时间戳（毫秒），用于心跳与空闲超时判断*/
    int closed;/* 是否已关闭：1=读侧遇 EOF 或发送失败，需回收该槽位*/
    int closing;/* 是否正在关闭：1=停止读，排空发送缓冲后再关闭（优雅关闭）*/
    uint32_t ip;/* 对端 IP 地址，已由网络字节序转为主机字节序*/
} conn_t;

int net_init(void);
void net_cleanup(void);
int tcp_listen(const char *ip, int port);
int tcp_connect(const char *host, int port);
void conn_init(conn_t *c, sock_t fd);
void conn_free(conn_t *c);
int conn_recv(conn_t *c);
int conn_frame_peek(conn_t *c, ccp_header_t *h, const uint8_t **body);
void conn_frame_consume(conn_t *c, size_t framelen);
int conn_send(conn_t *c, uint16_t cmd, uint32_t seq, uint8_t flag,
              const uint8_t *body, size_t blen);
int conn_flush(conn_t *c);
int conn_send_buf(conn_t *c, uint16_t cmd, uint32_t seq, uint8_t flag, const buf_t *b);
void conn_set_nonblock(sock_t fd);

#endif
