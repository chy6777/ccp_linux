/** util.h —— 时间 / 日志 / 随机数 / SHA-256 / 雪花号 */
#ifndef UTIL_H
#define UTIL_H

#include <stdint.h>
#include <stddef.h>

/* 日志：级别 0=DEBUG 1=INFO 2=WARN 3=ERROR */
void log_set_level(int lv);
void log_msg(int lv, const char *fmt, ...);
#define LOGD(...) log_msg(0, __VA_ARGS__)
#define LOGI(...) log_msg(1, __VA_ARGS__)
#define LOGW(...) log_msg(2, __VA_ARGS__)
#define LOGE(...) log_msg(3, __VA_ARGS__)

uint64_t now_ms(void);
void     ms_sleep(int ms);

/* 安全随机 */
void rand_bytes(void *out, size_t n);
uint64_t random_u64(void);

/* SHA-256 */
typedef struct {
    uint32_t h[8];      // 链接变量（初始 8 个 SHA-256 IV 常量，逐块迭代替换）。
                        // 定宽 uint32_t 是算法正确性的前提：sha256_block 里的移位/加法必须是 32 位环绕语义。
    uint64_t bitlen;    // 已喂入的总比特数，sha256_final 用它生成末尾的长度填充域（协议侧不需要，但摘要必须）。
    uint8_t  buf[64];   // 不足一个 64 字节块的残料缓存：update 每次攒满一块就调 sha256_block 处理一次。
    size_t   buflen;    // buf 中已积累的字节数（0~63），等于"下一块还差多少字节"。
} sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, size_t n);
void sha256_final(sha256_ctx *c, uint8_t out[32]);
void sha256_buf(const void *data, size_t n, uint8_t out[32]);

/* 雪花号：41bit 时间戳 + 10bit 机器号 + 12bit 序列 */
void     snowflake_init(uint32_t machine_id);
uint64_t snowflake_next(void);

/* 字符串小工具 */
void  str_trim(char *s);
int   str_copy(char *dst, size_t cap, const char *src);
int   account_normalize(const char *src, char dst[33]);
/* 十六进制转储（调试用） */
void  hexdump(const void *data, size_t n);

#endif /* UTIL_H */
