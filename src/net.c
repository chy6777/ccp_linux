#include "net.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

#include <fcntl.h>
#ifndef _WIN32
#  include <netdb.h>
#endif

/* 按需扩展动态缓冲区：容量不足时从 4096 起按 2 倍增长并 realloc，成功返回 0、失败返回 -1 */
static int grow(uint8_t **p, size_t *cap, size_t need)
{
    if (need <= *cap) return 0;
    size_t c = *cap ? *cap : 4096;
    while (c < need) {
        if (c > SIZE_MAX / 2) { c = need; break; }
        c <<= 1;
    }
    uint8_t *q = (uint8_t *)realloc(*p, c);
    if (!q) return -1;
    *p = q;
    *cap = c;
    return 0;
}

/* 初始化网络库（Windows 下调用 WSAStartup），成功返回 0 */
int net_init(void)
{
#ifdef _WIN32
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return -1;
#endif
    return 0;
}

/* 清理网络库（Windows 下调用 WSACleanup） */
void net_cleanup(void)
{
#ifdef _WIN32
    WSACleanup();
#endif
}

/* 把套接字设为非阻塞模式 */
void conn_set_nonblock(sock_t fd)
{
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode);
#else
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
}

/* 创建监听套接字：绑定 ip:port 并开始监听，返回监听 fd，失败返回 -1 */
int tcp_listen(const char *ip, int port)
{
    sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == SOCK_INVALID) return -1;
#ifdef _WIN32
    /* Windows 上 SO_REUSEADDR 会允许端口被重复绑定，改用独占模式 */
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof(on));
#else
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
#endif

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = ip && *ip ? inet_addr(ip) : htonl(INADDR_ANY);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        LOGE("bind 失败: %d", errno);
        sock_close(fd);
        return -1;
    }
    if (listen(fd, 32) != 0) {
        LOGE("listen 失败");
        sock_close(fd);
        return -1;
    }
    return (int)fd;
}

/* 主动连接指定主机端口（点分 IP 或域名解析），返回连接 fd，失败返回 -1 */
int tcp_connect(const char *host, int port)
{
    sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == SOCK_INVALID) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = inet_addr(host && *host ? host : "127.0.0.1");
    if (addr.sin_addr.s_addr == INADDR_NONE) {
        struct hostent *he = gethostbyname(host && *host ? host : "127.0.0.1");
        if (!he || he->h_addrtype != AF_INET || he->h_length != 4) {
            sock_close(fd);
            return -1;
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], 4);
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        sock_close(fd);
        return -1;
    }
    return (int)fd;
}

/* 初始化连接对象：清空字段、绑定 fd、状态置 CS_INIT 并记录活动时间 */
void conn_init(conn_t *c, sock_t fd)
{
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->state = CS_INIT;
    c->last_ms = now_ms();
}

/* 释放连接对象：关闭套接字并释放收发缓冲区 */
void conn_free(conn_t *c)
{
    if (c->fd != SOCK_INVALID) sock_close(c->fd);
    c->fd = SOCK_INVALID;
    free(c->rx); c->rx = NULL; c->rxcap = c->rxlen = 0;
    free(c->tx); c->tx = NULL; c->txcap = c->txlen = 0;
}

/* 从套接字读取数据追加到 rx 缓冲；返回读到的字节数，0=对端关闭，-1=错误，-2=暂无数据 */
int conn_recv(conn_t *c)
{
    uint8_t tmp[65536];
    int n = (int)recv(c->fd, (char *)tmp, sizeof(tmp), 0);
    if (n == 0) return 0;
    if (n < 0) {
#ifdef _WIN32
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) return -2;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK) return -2;
#endif
        return -1;
    }
    if ((size_t)n > SIZE_MAX - c->rxlen ||
        grow(&c->rx, &c->rxcap, c->rxlen + (size_t)n) != 0) return -1;
    memcpy(c->rx + c->rxlen, tmp, (size_t)n);
    c->rxlen += (size_t)n;
    return n;
}

/* 查看 rx 缓冲是否已凑齐一个完整帧；1=完整(回填头与消息体指针)，0=数据不足，负值=帧头非法 */
int conn_frame_peek(conn_t *c, ccp_header_t *h, const uint8_t **body)
{
    if (c->rxlen < CCP_HDR_LEN) return 0;
    int rc = ccp_hdr_parse(c->rx, h);
    if (rc != 0) return rc;
    if (c->rxlen < CCP_HDR_LEN + h->body_len) return 0;
    if (body) *body = c->rx + CCP_HDR_LEN;
    return 1;
}

/* 从 rx 缓冲移除已处理的一个帧(framelen 字节)，把剩余数据前移 */
void conn_frame_consume(conn_t *c, size_t framelen)
{
    if (framelen >= c->rxlen) {
        c->rxlen = 0;
        return;
    }
    memmove(c->rx, c->rx + framelen, c->rxlen - framelen);
    c->rxlen -= framelen;
}

/* 把指定命令与消息体编码为完整帧追加到 tx 缓冲；返回 0 成功、-1 失败 */
int conn_send(conn_t *c, uint16_t cmd, uint32_t seq, uint8_t flag,
              const uint8_t *body, size_t blen)
{
    if (c->closed || c->fd == SOCK_INVALID) return -1;
    if (blen > CCP_MAX_BODY || (blen && !body) ||
        c->txlen > SIZE_MAX - CCP_HDR_LEN - blen) return -1;
    if (grow(&c->tx, &c->txcap, c->txlen + CCP_HDR_LEN + blen) != 0) return -1;
    ccp_header_t h;
    h.magic = CCP_MAGIC;
    h.version = CCP_VERSION;
    h.flag = flag;
    h.cmd = cmd;
    h.seq = seq;
    h.body_len = (uint32_t)blen;
    ccp_hdr_write(c->tx + c->txlen, &h);
    c->txlen += CCP_HDR_LEN;
    if (blen && body) memcpy(c->tx + c->txlen, body, blen);
    c->txlen += blen;
    return 0;
}

/* conn_send 的便捷封装，直接把 buf_t 的内容作为消息体发送 */
int conn_send_buf(conn_t *c, uint16_t cmd, uint32_t seq, uint8_t flag, const buf_t *b)
{
    return conn_send(c, cmd, seq, flag, b ? b->data : NULL, b ? b->len : 0);
}

/* 尽量把 tx 缓冲中的数据写往套接字；返回 1=已清空，0=仍有残留，-1=出错 */
int conn_flush(conn_t *c)
{
    while (c->txlen > 0 && c->fd != SOCK_INVALID) {
        size_t amount = c->txlen > (size_t)INT_MAX ? (size_t)INT_MAX : c->txlen;
        int n = (int)send(c->fd, (const char *)c->tx, (int)amount, 0);
        if (n <= 0) {
#ifdef _WIN32
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) return 0;
#else
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
#endif
            c->closed = 1;
            return -1;
        }
        if ((size_t)n == c->txlen) {
            c->txlen = 0;
            return 1;
        }
        memmove(c->tx, c->tx + n, c->txlen - (size_t)n);
        c->txlen -= (size_t)n;
    }
    return c->txlen == 0 ? 1 : 0;
}
