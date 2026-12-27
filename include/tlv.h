#ifndef TLV_H
#define TLV_H

#include <stdint.h>
#include <stddef.h>

/* 生命周期约定：buf_init 置空 → 若干 tlv_put_* 追加 → conn_send_buf 拷进连接 tx → buf_free 释放。
 * 规范要求编解码层"不打印、不阻塞、失败返回负值"，但缓冲区本身必须能增长，
 * 因此分配集中在 buf_ensure 一处，方便统一检查溢出与失败。 */
typedef struct {
    uint8_t *data;   // 指向已分配的字节区；未写入过时为 NULL（buf_init 只清零，不预分配，避免为每条消息都 malloc）。
    size_t len;      // 当前有效字节数 = 已写 TLV 的总长，也是下一次追加的写入偏移。
    size_t cap;      // data 实际分配的容量（≥len）。buf_ensure 用 128 起步按 2 倍扩容，
                     // 把 realloc 次数压到 O(log n)，同时保证 len 与 cap 永远是"真实值"而非估算值。
} buf_t;

void buf_init(buf_t *b);
void buf_free(buf_t *b);
void buf_reset(buf_t *b);
int buf_ensure(buf_t *b, size_t need);

int tlv_put_u8(buf_t *b, uint8_t tag, uint8_t v);
int tlv_put_u16(buf_t *b, uint8_t tag, uint16_t v);
int tlv_put_u32(buf_t *b, uint8_t tag, uint32_t v);
int tlv_put_u64(buf_t *b, uint8_t tag, uint64_t v);
int tlv_put_str(buf_t *b, uint8_t tag, const char *s);
int tlv_put_bytes(buf_t *b, uint8_t tag, const void *p, size_t n);

int buf_put_u64_raw(buf_t *b, uint64_t v);
int tlv_put_list_hdr(buf_t *b, uint8_t tag, size_t *count_pos);
int tlv_list_set_count(buf_t *b, size_t count_pos, uint16_t n);
int tlv_put_str_list(buf_t *b, uint8_t tag, const char *const *items, int count);

int tlv_elem_begin(buf_t *b, size_t *lenpos);
int tlv_elem_end(buf_t *b, size_t lenpos);

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t off;
} tlv_iter_t;

void tlv_iter_init(tlv_iter_t *it, const void *body, size_t len);
int tlv_next(tlv_iter_t *it, uint8_t *tag, const uint8_t **val, uint16_t *vlen);

uint16_t rd_u16(const uint8_t *p);
uint32_t rd_u32(const uint8_t *p);
uint64_t rd_u64(const uint8_t *p);
void wr_u16(uint8_t *p, uint16_t v);
void wr_u32(uint8_t *p, uint32_t v);
void wr_u64(uint8_t *p, uint64_t v);

int tlv_get_u8(const uint8_t *body, size_t blen, uint8_t tag, uint8_t *out);
int tlv_get_u16(const uint8_t *body, size_t blen, uint8_t tag, uint16_t *out);
int tlv_get_u32(const uint8_t *body, size_t blen, uint8_t tag, uint32_t *out);
int tlv_get_u64(const uint8_t *body, size_t blen, uint8_t tag, uint64_t *out);
int tlv_get_bytes(const uint8_t *body, size_t blen, uint8_t tag,
                  const uint8_t **val, uint16_t *vlen);
int tlv_get_str(const uint8_t *body, size_t blen, uint8_t tag, char *dst, size_t cap);
int tlv_get_list(const uint8_t *body, size_t blen, uint8_t tag,
                 const uint8_t **val, uint16_t *vlen);
int tlv_list_count(const uint8_t *listval, uint16_t listlen);
int tlv_list_u64(const uint8_t *listval, uint16_t listlen, int idx, uint64_t *out);
int tlv_str_list_count(const uint8_t *listval, uint16_t listlen);
int tlv_str_list_get(const uint8_t *listval, uint16_t listlen, int idx,
                     char *dst, size_t cap);
int tlv_list_elem(const uint8_t *listval, uint16_t listlen, int idx,
                  const uint8_t **elem, uint16_t *elen);

#endif
