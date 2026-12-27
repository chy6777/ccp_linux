#include "tlv.h"
#include "ccp.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

/* 初始化缓冲区为空，不预分配内存 */
void buf_init(buf_t *b) { b->data = NULL; b->len = 0; b->cap = 0; }
/* 释放缓冲区内存并复位长度与容量 */
void buf_free(buf_t *b) { free(b->data); b->data = NULL; b->len = b->cap = 0; }
/* 仅把长度清零以便复用，不释放已分配内存 */
void buf_reset(buf_t *b) { b->len = 0; }

/* 确保缓冲区还能再追加 need 字节；容量不足时按 2 倍扩容 */
int buf_ensure(buf_t *b, size_t need)
{
    if (need > SIZE_MAX - b->len) return -1;
    size_t total = b->len + need;
    if (total <= b->cap) return 0;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < total) {
        if (cap > SIZE_MAX / 2) { cap = total; break; }
        cap <<= 1;
    }
    uint8_t *p = (uint8_t *)realloc(b->data, cap);
    if (!p) return -1;
    b->data = p;
    b->cap = cap;
    return 0;
}

/* 从字节流按大端读取 16 位无符号整数 */
uint16_t rd_u16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
/* 从字节流按大端读取 32 位无符号整数 */
uint32_t rd_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
/* 从字节流按大端读取 64 位无符号整数 */
uint64_t rd_u64(const uint8_t *p)
{
    return ((uint64_t)rd_u32(p) << 32) | rd_u32(p + 4);
}
/* 按大端把 16 位无符号整数写入字节流 */
void wr_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
/* 按大端把 32 位无符号整数写入字节流 */
void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
/* 按大端把 64 位无符号整数写入字节流 */
void wr_u64(uint8_t *p, uint64_t v)
{
    wr_u32(p, (uint32_t)(v >> 32));
    wr_u32(p + 4, (uint32_t)v);
}

/* 追加一个 TLV 三元组：tag + 2 字节大端长度 + 值 */
static int tlv_put_raw(buf_t *b, uint8_t tag, const void *p, size_t n)
{
    if (n > 0xFFFFu || (n && !p)) return -1;
    if (buf_ensure(b, 3 + n) != 0) return -1;
    b->data[b->len++] = tag;
    wr_u16(b->data + b->len, (uint16_t)n);
    b->len += 2;
    if (n) memcpy(b->data + b->len, p, n);
    b->len += n;
    return 0;
}

/* 追加一个 8 位无符号整型 TLV */
int tlv_put_u8(buf_t *b, uint8_t tag, uint8_t v) { return tlv_put_raw(b, tag, &v, 1); }
/* 追加一个 16 位无符号整型 TLV */
int tlv_put_u16(buf_t *b, uint8_t tag, uint16_t v)
{
    uint8_t t[2]; wr_u16(t, v); return tlv_put_raw(b, tag, t, 2);
}
/* 追加一个 32 位无符号整型 TLV */
int tlv_put_u32(buf_t *b, uint8_t tag, uint32_t v)
{
    uint8_t t[4]; wr_u32(t, v); return tlv_put_raw(b, tag, t, 4);
}
/* 追加一个 64 位无符号整型 TLV */
int tlv_put_u64(buf_t *b, uint8_t tag, uint64_t v)
{
    uint8_t t[8]; wr_u64(t, v); return tlv_put_raw(b, tag, t, 8);
}
/* 追加字符串 TLV，长度不含结尾 NUL 字节 */
int tlv_put_str(buf_t *b, uint8_t tag, const char *s)
{
    if (!s) s = "";
    return tlv_put_raw(b, tag, s, strlen(s));
}
/* 追加任意字节块 TLV */
int tlv_put_bytes(buf_t *b, uint8_t tag, const void *p, size_t n)
{
    return tlv_put_raw(b, tag, p, n);
}

/* 直接追加 8 字节大端整数(不带 tag/长度，用于列表原始项) */
int buf_put_u64_raw(buf_t *b, uint64_t v)
{
    if (buf_ensure(b, 8) != 0) return -1;
    wr_u64(b->data + b->len, v);
    b->len += 8;
    return 0;
}

/* 预留列表头部(tag + 长度占位 + 元素个数占位)，回填个数位置指针 */
int tlv_put_list_hdr(buf_t *b, uint8_t tag, size_t *count_pos)
{
    if (buf_ensure(b, 5) != 0) return -1;
    b->data[b->len++] = tag;
    *count_pos = b->len;
    b->len += 2;
    b->data[b->len++] = 0;
    b->data[b->len++] = 0;
    return 0;
}

/* 回填列表的长度字段与元素个数 */
int tlv_list_set_count(buf_t *b, size_t count_pos, uint16_t n)
{
    if (count_pos > b->len || b->len - count_pos < 4) return -1;
    size_t vlen = b->len - count_pos - 2;
    if (vlen > 0xFFFFu) return -1;
    wr_u16(b->data + count_pos, (uint16_t)vlen);
    wr_u16(b->data + count_pos + 2, n);
    return 0;
}

/* 追加字符串列表 TLV：头部含个数，每项为 2 字节长度 + 内容 */
int tlv_put_str_list(buf_t *b, uint8_t tag, const char *const *items, int count)
{
    if (count < 0 || count > 0xFFFF) return -1;
    size_t total = 2;
    for (int i = 0; i < count; i++) {
        size_t n = items[i] ? strlen(items[i]) : 0;
        if (n > 0xFFFFu || total > 0xFFFDu ||
            (size_t)n > 0xFFFFu - total - 2u) return -1;
        total += 2 + n;
    }
    size_t pos;
    if (tlv_put_list_hdr(b, tag, &pos) != 0) return -1;
    for (int i = 0; i < count; i++) {
        const char *s = items[i] ? items[i] : "";
        size_t n = strlen(s);
        if (buf_ensure(b, 2 + n) != 0) return -1;
        wr_u16(b->data + b->len, (uint16_t)n);
        b->len += 2;
        memcpy(b->data + b->len, s, n);
        b->len += n;
    }
    return tlv_list_set_count(b, pos, (uint16_t)count);
}

/* 初始化 TLV 迭代器，指向消息体起始位置 */
void tlv_iter_init(tlv_iter_t *it, const void *body, size_t len)
{
    it->p = (const uint8_t *)body;
    it->len = len;
    it->off = 0;
}

/* 取下一个 TLV 三元组；返回 1=取到，0=结束，-1=格式错误 */
int tlv_next(tlv_iter_t *it, uint8_t *tag, const uint8_t **val, uint16_t *vlen)
{
    if (!it->p || it->off > it->len || it->len - it->off < 3) return 0;
    uint8_t t = it->p[it->off];
    uint16_t l = rd_u16(it->p + it->off + 1);
    if ((size_t)l > it->len - it->off - 3) return -1;
    if (tag) *tag = t;
    if (val) *val = it->p + it->off + 3;
    if (vlen) *vlen = l;
    it->off += 3 + (size_t)l;
    return 1;
}

/* 把帧头结构体按大端写入 14 字节缓冲区 */
void ccp_hdr_write(uint8_t out[CCP_HDR_LEN], const ccp_header_t *h)
{
    wr_u16(out, h->magic);
    out[2] = h->version;
    out[3] = h->flag;
    wr_u16(out + 4, h->cmd);
    wr_u32(out + 6, h->seq);
    wr_u32(out + 10, h->body_len);
}

/* 从 14 字节解析帧头并校验魔数、版本、消息体长度；0=成功，负值=具体原因 */
int ccp_hdr_parse(const uint8_t in[CCP_HDR_LEN], ccp_header_t *h)
{
    h->magic = rd_u16(in);
    h->version = in[2];
    h->flag = in[3];
    h->cmd = rd_u16(in + 4);
    h->seq = rd_u32(in + 6);
    h->body_len = rd_u32(in + 10);
    if (h->magic != CCP_MAGIC) return -1;
    if (h->version != CCP_VERSION) return -2;
    if (h->body_len > CCP_MAX_BODY) return -3;
    return 0;
}

/* 在消息体中查找指定 tag，回填值指针与长度；1=找到，0=没有，-1=格式错误 */
int tlv_get_bytes(const uint8_t *body, size_t blen, uint8_t tag,
                  const uint8_t **val, uint16_t *vlen)
{
    tlv_iter_t it;
    uint8_t t; const uint8_t *v; uint16_t l; int r;
    tlv_iter_init(&it, body, blen);
    while ((r = tlv_next(&it, &t, &v, &l)) == 1) {
        if (t == tag) {
            if (val) *val = v;
            if (vlen) *vlen = l;
            return 1;
        }
    }
    return r < 0 ? -1 : 0;
}

/* 读取指定 tag 的 8 位整数，值长度不是 1 时返回 -1 */
int tlv_get_u8(const uint8_t *body, size_t blen, uint8_t tag, uint8_t *out)
{
    const uint8_t *v; uint16_t l;
    int r = tlv_get_bytes(body, blen, tag, &v, &l);
    if (r != 1) return r;
    if (l != 1) return -1;
    if (out) *out = v[0];
    return 1;
}

/* 读取指定 tag 的 16 位整数，值长度不是 2 时返回 -1 */
int tlv_get_u16(const uint8_t *body, size_t blen, uint8_t tag, uint16_t *out)
{
    const uint8_t *v; uint16_t l;
    int r = tlv_get_bytes(body, blen, tag, &v, &l);
    if (r != 1) return r;
    if (l != 2) return -1;
    if (out) *out = rd_u16(v);
    return 1;
}

/* 读取指定 tag 的 32 位整数，值长度不是 4 时返回 -1 */
int tlv_get_u32(const uint8_t *body, size_t blen, uint8_t tag, uint32_t *out)
{
    const uint8_t *v; uint16_t l;
    int r = tlv_get_bytes(body, blen, tag, &v, &l);
    if (r != 1) return r;
    if (l != 4) return -1;
    if (out) *out = rd_u32(v);
    return 1;
}

/* 读取指定 tag 的 64 位整数，值长度不是 8 时返回 -1 */
int tlv_get_u64(const uint8_t *body, size_t blen, uint8_t tag, uint64_t *out)
{
    const uint8_t *v; uint16_t l;
    int r = tlv_get_bytes(body, blen, tag, &v, &l);
    if (r != 1) return r;
    if (l != 8) return -1;
    if (out) *out = rd_u64(v);
    return 1;
}

/* 读取指定 tag 的字符串并复制到 dst；拒绝内嵌 NUL，超出容量返回 -2 */
int tlv_get_str(const uint8_t *body, size_t blen, uint8_t tag, char *dst, size_t cap)
{
    const uint8_t *v; uint16_t l;
    int r = tlv_get_bytes(body, blen, tag, &v, &l);
    if (r != 1) return r;
    if (memchr(v, '\0', l)) return -1;
    if (!dst || cap == 0) return 1;
    if (l >= cap) return -2;
    memcpy(dst, v, l);
    dst[l] = '\0';
    return 1;
}

/* 读取指定 tag 的列表原始值(等价于按 tag 取字节块) */
int tlv_get_list(const uint8_t *body, size_t blen, uint8_t tag,
                 const uint8_t **val, uint16_t *vlen)
{
    return tlv_get_bytes(body, blen, tag, val, vlen);
}

/* 读取列表头部中的元素个数 */
int tlv_list_count(const uint8_t *listval, uint16_t listlen)
{
    if (!listval || listlen < 2) return 0;
    return (int)rd_u16(listval);
}

/* 取列表中第 idx 个 64 位整数元素 */
int tlv_list_u64(const uint8_t *listval, uint16_t listlen, int idx, uint64_t *out)
{
    int n = tlv_list_count(listval, listlen);
    if (idx < 0 || idx >= n) return 0;
    size_t off = 2 + (size_t)idx * 8;
    if (off > listlen || listlen - off < 8) return 0;
    if (out) *out = rd_u64(listval + off);
    return 1;
}

/* 读取字符串列表的元素个数 */
int tlv_str_list_count(const uint8_t *listval, uint16_t listlen)
{
    if (!listval || listlen < 2) return 0;
    return (int)rd_u16(listval);
}

/* 取字符串列表中第 idx 项并复制到 dst */
int tlv_str_list_get(const uint8_t *listval, uint16_t listlen, int idx,
                     char *dst, size_t cap)
{
    int n = tlv_str_list_count(listval, listlen);
    if (idx < 0 || idx >= n) return 0;
    size_t off = 2;
    for (int i = 0; i <= idx; i++) {
        if (off > listlen || listlen - off < 2) return 0;
        uint16_t l = rd_u16(listval + off);
        off += 2;
        if ((size_t)l > listlen - off) return 0;
        if (i == idx) {
            if (memchr(listval + off, '\0', l)) return 0;
            if (!dst || cap == 0) return 1;
            if (l >= cap) return 0;
            memcpy(dst, listval + off, l);
            dst[l] = '\0';
            return 1;
        }
        off += l;
    }
    return 0;
}

/* 预留元素长度占位(2 字节)，供子结构写完后回填 */
int tlv_elem_begin(buf_t *b, size_t *lenpos)
{
    if (buf_ensure(b, 2) != 0) return -1;
    *lenpos = b->len;
    b->data[b->len++] = 0;
    b->data[b->len++] = 0;
    return 0;
}

/* 回填 tlv_elem_begin 预留的元素长度 */
int tlv_elem_end(buf_t *b, size_t lenpos)
{
    if (lenpos > b->len || b->len - lenpos < 2) return -1;
    size_t n = b->len - lenpos - 2;
    if (n > 0xFFFFu) return -1;
    wr_u16(b->data + lenpos, (uint16_t)n);
    return 0;
}

/* 取列表中第 idx 个原始元素(2 字节长度 + 内容)的指针与长度 */
int tlv_list_elem(const uint8_t *listval, uint16_t listlen, int idx,
                  const uint8_t **elem, uint16_t *elen)
{
    if (!listval || listlen < 2) return 0;
    size_t off = 2;
    int i = 0;
    while (off <= listlen && listlen - off >= 2) {
        uint16_t el = rd_u16(listval + off);
        off += 2;
        if ((size_t)el > listlen - off) return 0;
        if (i == idx) {
            if (elem) *elem = listval + off;
            if (elen) *elen = el;
            return 1;
        }
        off += el;
        i++;
    }
    return 0;
}
