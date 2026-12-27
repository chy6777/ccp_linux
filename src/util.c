#include "util.h"
#include "ccp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

#ifdef _WIN32
#  include <windows.h>
#else
#  include <sys/time.h>
#  include <unistd.h>
#endif

/* ---------------- 日志 ---------------- */
static int g_log_level = 1;

/* 设置全局日志级别阈值 */
void log_set_level(int lv) { g_log_level = lv; }

/* 按级别与阈值格式化输出日志到 stderr，前缀包含时分秒与级别标签 */
void log_msg(int lv, const char *fmt, ...)
{
    static const char *TAG[] = { "DEBUG", "INFO ", "WARN ", "ERROR" };
    if (lv < g_log_level) return;
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    fprintf(stderr, "[%02d:%02d:%02d] %s ", tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
            TAG[lv < 0 ? 0 : (lv > 3 ? 3 : lv)]);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

/* ---------------- 时间 ---------------- */
/* 取当前时间的毫秒时间戳(跨平台实现) */
uint64_t now_ms(void)
{
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000ULL
           - 11644473600000ULL;
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000u + (uint64_t)(tv.tv_usec / 1000);
#endif
}

/* 休眠指定毫秒数 */
void ms_sleep(int ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep(ms * 1000);
#endif
}

/* ---------------- 随机 ---------------- */
/* 无系统随机源时的退化随机数：用时间与 clock 播种 rand */
static int rand_fallback(void)
{
    static int seeded = 0;
    if (!seeded) {
        srand((unsigned int)(now_ms() ^ ((uint64_t)clock() << 20)));
        seeded = 1;
    }
    return rand();
}

/* 填充 n 字节安全随机数，优先系统 CSPRNG，失败时退回 rand */
void rand_bytes(void *out, size_t n)
{
    uint8_t *p = (uint8_t *)out;
#ifdef _WIN32
    HCRYPTPROV h = 0;
    if (CryptAcquireContext(&h, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        int ok = CryptGenRandom(h, (DWORD)n, p);
        CryptReleaseContext(h, 0);
        if (ok) return;
    }
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(rand_fallback() & 0xFF);
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(p, 1, n, f) == n) { fclose(f); return; }
        fclose(f);
    }
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(rand_fallback() & 0xFF);
#endif
}

/* 生成一个 64 位随机数 */
uint64_t random_u64(void)
{
    uint64_t value;
    rand_bytes(&value, sizeof(value));
    return value;
}

/* ---------------- SHA-256 ---------------- */
static const uint32_t SHA_K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

/* 32 位循环右移 */
static uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

/* 处理一个 64 字节数据块并压缩更新 SHA-256 链接变量 */
static void sha256_block(sha256_ctx *c, const uint8_t *p)
{
    uint32_t w[64], a, b, cc, d, e, f, g, hh, t1, t2;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4*i] << 24) | ((uint32_t)p[4*i+1] << 16) |
               ((uint32_t)p[4*i+2] << 8) | p[4*i+3];
    for (i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; hh = c->h[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        t1 = hh + S1 + ch + SHA_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += hh;
}

/* 初始化 SHA-256 上下文，写入 8 个初始 IV */
void sha256_init(sha256_ctx *c)
{
    c->h[0] = 0x6a09e667; c->h[1] = 0xbb67ae85; c->h[2] = 0x3c6ef372; c->h[3] = 0xa54ff53a;
    c->h[4] = 0x510e527f; c->h[5] = 0x9b05688c; c->h[6] = 0x1f83d9ab; c->h[7] = 0x5be0cd19;
    c->bitlen = 0; c->buflen = 0;
}/*√2 √3 √5 ···√19*/

/* 喂入数据，每攒满 64 字节块调用一次压缩函数 */
void sha256_update(sha256_ctx *c, const void *data, size_t n)
{
    const uint8_t *d = (const uint8_t *)data;
    size_t i;
    for (i = 0; i < n; i++) {
        c->buf[c->buflen++] = d[i];
        if (c->buflen == 64) {
            sha256_block(c, c->buf);
            c->bitlen += 512;
            c->buflen = 0;
        }
    }
}

/* 做末尾长度填充并输出 32 字节摘要 */
void sha256_final(sha256_ctx *c, uint8_t out[32])
{
    size_t i;
    uint64_t bits = c->bitlen + (uint64_t)c->buflen * 8;
    c->buf[c->buflen++] = 0x80;
    if (c->buflen > 56) {
        while (c->buflen < 64) c->buf[c->buflen++] = 0;
        sha256_block(c, c->buf);
        c->buflen = 0;
    }
    while (c->buflen < 56) c->buf[c->buflen++] = 0;
    for (i = 0; i < 8; i++) c->buf[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_block(c, c->buf);
    for (i = 0; i < 8; i++) {
        out[4*i]   = (uint8_t)(c->h[i] >> 24);
        out[4*i+1] = (uint8_t)(c->h[i] >> 16);
        out[4*i+2] = (uint8_t)(c->h[i] >> 8);
        out[4*i+3] = (uint8_t)(c->h[i]);
    }
}

/* 一次性计算整段数据的 SHA-256 摘要 */
void sha256_buf(const void *data, size_t n, uint8_t out[32])
{
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, data, n);
    sha256_final(&c, out);
}

/* ---------------- 雪花号 ---------------- */
#define SNOW_EPOCH 1700000000000ULL /* 雪花号时间起点（2023-11 的固定毫秒时点），减去后只保留 41 位时间差 */
static uint32_t g_machine = 1;
static uint16_t g_seq = 0;
static uint64_t g_last_ms = 0;

/* 设置雪花号的机器号(取低 10 位) */
void snowflake_init(uint32_t machine_id) { g_machine = machine_id & 0x3FFu; }

/* 生成下一个雪花号：41 位时间戳 + 10 位机器号 + 12 位序列 */
uint64_t snowflake_next(void)
{
    uint64_t ms = now_ms();
    if (ms <= g_last_ms) {
        g_seq = (uint16_t)((g_seq + 1) & 0xFFFu);
        if (g_seq == 0) ms = g_last_ms + 1;
    } else {
        g_seq = 0;
    }
    g_last_ms = ms;
    return (((ms - SNOW_EPOCH) & 0x1FFFFFFFFFFULL) << 22) |
           ((uint64_t)g_machine << 12) | (uint64_t)g_seq;
}

/* ---------------- 字符串 ---------------- */
/* 去除字符串首尾的空白字符(空格、制表、回车、换行) */
void str_trim(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n')) s[--n] = '\0';
}

/* 安全拷贝字符串到定长缓冲并保证 NUL 结尾，返回实际拷贝长度 */
int str_copy(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return -1;
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = '\0';
    return (int)n;
}

/* 校验并规范化账号：4~32 位字母/数字/下划线，大写统一转小写 */
int account_normalize(const char *src, char dst[33])
{
    size_t n;
    if (!src || !dst) return -1;
    n = strlen(src);
    if (n < 4 || n > 32) return -1;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_')) return -1;
        dst[i] = (char)((ch >= 'A' && ch <= 'Z') ? ch + ('a' - 'A') : ch);
    }
    dst[n] = '\0';
    return 0;
}

/* 以十六进制分行转储内存内容(调试用) */
void hexdump(const void *data, size_t n)
{
    const uint8_t *d = (const uint8_t *)data;
    size_t i, j;
    for (i = 0; i < n; i += 16) {
        fprintf(stderr, "%04X: ", (unsigned)i);
        for (j = 0; j < 16 && i + j < n; j++) fprintf(stderr, "%02X ", d[i + j]);
        fputc('\n', stderr);
    }
}

/* ---------------- 名称表 ---------------- */
/* 命令字到可读名称的映射，未知命令返回 UNKNOWN */
const char *ccp_cmd_name(uint16_t cmd)
{
    switch (cmd) {
    case CMD_LOGIN_REQ: return "LOGIN_REQ";
    case CMD_LOGIN_RESP: return "LOGIN_RESP";
    case CMD_LOGOUT_REQ: return "LOGOUT_REQ";
    case CMD_LOGOUT_RESP: return "LOGOUT_RESP";
    case CMD_HEARTBEAT_REQ: return "HEARTBEAT_REQ";
    case CMD_HEARTBEAT_RESP: return "HEARTBEAT_RESP";
    case CMD_KICK_NOTIFY: return "KICK_NOTIFY";
    case CMD_REGISTER_REQ: return "REGISTER_REQ";
    case CMD_REGISTER_RESP: return "REGISTER_RESP";
    case CMD_SALT_REQ: return "SALT_REQ";
    case CMD_SALT_RESP: return "SALT_RESP";
    case CMD_OFFLINE_SYNC_REQ: return "OFFLINE_SYNC_REQ";
    case CMD_OFFLINE_SYNC_RESP: return "OFFLINE_SYNC_RESP";
    case CMD_OFFLINE_ACK: return "OFFLINE_ACK";
    case CMD_FRIEND_LIST_REQ: return "FRIEND_LIST_REQ";
    case CMD_FRIEND_LIST_RESP: return "FRIEND_LIST_RESP";
    case CMD_FRIEND_ADD_REQ: return "FRIEND_ADD_REQ";
    case CMD_FRIEND_ADD_RESP: return "FRIEND_ADD_RESP";
    case CMD_FRIEND_ADD_NOTIFY: return "FRIEND_ADD_NOTIFY";
    case CMD_FRIEND_ADD_RESULT: return "FRIEND_ADD_RESULT";
    case CMD_FRIEND_ADD_RESULT_RESP: return "FRIEND_ADD_RESULT_RESP";
    case CMD_FRIEND_DEL_REQ: return "FRIEND_DEL_REQ";
    case CMD_FRIEND_DEL_RESP: return "FRIEND_DEL_RESP";
    case CMD_FRIEND_ALIAS_SET_REQ: return "FRIEND_ALIAS_SET_REQ";
    case CMD_FRIEND_ALIAS_SET_RESP: return "FRIEND_ALIAS_SET_RESP";
    case CMD_FRIEND_STATUS_NOTIFY: return "FRIEND_STATUS_NOTIFY";
    case CMD_FRIEND_STATUS_REQ: return "FRIEND_STATUS_REQ";
    case CMD_FRIEND_STATUS_RESP: return "FRIEND_STATUS_RESP";
    case CMD_GROUP_CREATE_REQ: return "GROUP_CREATE_REQ";
    case CMD_GROUP_CREATE_RESP: return "GROUP_CREATE_RESP";
    case CMD_GROUP_RENAME_REQ: return "GROUP_RENAME_REQ";
    case CMD_GROUP_RENAME_RESP: return "GROUP_RENAME_RESP";
    case CMD_GROUP_DISBAND_REQ: return "GROUP_DISBAND_REQ";
    case CMD_GROUP_DISBAND_RESP: return "GROUP_DISBAND_RESP";
    case CMD_GROUP_INVITE_REQ: return "GROUP_INVITE_REQ";
    case CMD_GROUP_INVITE_RESP: return "GROUP_INVITE_RESP";
    case CMD_GROUP_KICK_REQ: return "GROUP_KICK_REQ";
    case CMD_GROUP_KICK_RESP: return "GROUP_KICK_RESP";
    case CMD_GROUP_LEAVE_REQ: return "GROUP_LEAVE_REQ";
    case CMD_GROUP_LEAVE_RESP: return "GROUP_LEAVE_RESP";
    case CMD_GROUP_LIST_REQ: return "GROUP_LIST_REQ";
    case CMD_GROUP_LIST_RESP: return "GROUP_LIST_RESP";
    case CMD_GROUP_INFO_REQ: return "GROUP_INFO_REQ";
    case CMD_GROUP_INFO_RESP: return "GROUP_INFO_RESP";
    case CMD_GROUP_EVENT_NOTIFY: return "GROUP_EVENT_NOTIFY";
    case CMD_GROUP_INVITE_NOTIFY: return "GROUP_INVITE_NOTIFY";
    case CMD_GROUP_INVITE_RESULT: return "GROUP_INVITE_RESULT";
    case CMD_GROUP_INVITE_RESULT_RESP: return "GROUP_INVITE_RESULT_RESP";
    case CMD_P2P_CHAT_SEND: return "P2P_CHAT_SEND";
    case CMD_P2P_CHAT_ACK: return "P2P_CHAT_ACK";
    case CMD_CHAT_DELIVER: return "CHAT_DELIVER";
    case CMD_CHAT_RECV_ACK: return "CHAT_RECV_ACK";
    case CMD_GROUP_CHAT_SEND: return "GROUP_CHAT_SEND";
    case CMD_GROUP_CHAT_ACK: return "GROUP_CHAT_ACK";
    case CMD_GROUP_CHAT_DELIVER: return "GROUP_CHAT_DELIVER";
    case CMD_FILE_OFFER_REQ: return "FILE_OFFER_REQ";
    case CMD_FILE_OFFER_RESP: return "FILE_OFFER_RESP";
    case CMD_FILE_OFFER_NOTIFY: return "FILE_OFFER_NOTIFY";
    case CMD_FILE_ACCEPT_REQ: return "FILE_ACCEPT_REQ";
    case CMD_FILE_ACCEPT_RESP: return "FILE_ACCEPT_RESP";
    case CMD_FILE_DATA: return "FILE_DATA";
    case CMD_FILE_DATA_ACK: return "FILE_DATA_ACK";
    case CMD_FILE_COMPLETE: return "FILE_COMPLETE";
    case CMD_FILE_COMPLETE_RESP: return "FILE_COMPLETE_RESP";
    case CMD_FILE_ABORT: return "FILE_ABORT";
    case CMD_FILE_RESUME_REQ: return "FILE_RESUME_REQ";
    case CMD_FILE_RESUME_RESP: return "FILE_RESUME_RESP";
    case CMD_FILE_PENDING_REQ: return "FILE_PENDING_REQ";
    case CMD_FILE_PENDING_RESP: return "FILE_PENDING_RESP";
    case CMD_FILE_DOWNLOAD_DONE_NOTIFY: return "FILE_DOWNLOAD_DONE_NOTIFY";
    case CMD_ERROR: return "ERROR";
    case CMD_NOTICE: return "NOTICE";
    default: return "UNKNOWN";
    }
}

/* 返回码到可读名称的映射，未知返回码返回 UNKNOWN */
const char *ccp_rc_name(uint16_t rc)
{
    switch (rc) {
    case RC_OK: return "OK";
    case RC_BAD_PARAM: return "BAD_PARAM";
    case RC_NO_USER: return "NO_USER";
    case RC_BAD_PASSWORD: return "BAD_PASSWORD";
    case RC_KICKED: return "KICKED";
    case RC_NOT_LOGIN: return "NOT_LOGIN";
    case RC_NOT_FRIEND: return "NOT_FRIEND";
    case RC_NO_PERMISSION: return "NO_PERMISSION";
    case RC_NO_GROUP: return "NO_GROUP";
    case RC_ALREADY_FRIEND: return "ALREADY_FRIEND";
    case RC_NO_FILE: return "NO_FILE";
    case RC_DIGEST_MISMATCH: return "DIGEST_MISMATCH";
    case RC_FILE_REJECTED: return "FILE_REJECTED";
    case RC_BUSY: return "BUSY";
    case RC_VERSION_UNSUPPORT: return "VERSION_UNSUPPORT";
    case RC_RATE_LIMITED: return "RATE_LIMITED";
    case RC_ACCOUNT_EXISTS: return "ACCOUNT_EXISTS";
    case RC_ACCOUNT_INVALID: return "ACCOUNT_INVALID";
    case RC_GROUP_MEMBER_INVALID: return "GROUP_MEMBER_INVALID";
    case RC_FILE_NOT_READY: return "FILE_NOT_READY";
    case RC_FILE_OFFSET: return "FILE_OFFSET";
    case RC_FILE_STORAGE: return "FILE_STORAGE";
    case RC_FILE_TOO_LARGE: return "FILE_TOO_LARGE";
    default: return "UNKNOWN";
    }
}
