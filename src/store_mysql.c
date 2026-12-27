#include "store.h"
#include "util.h"
#include "ccp.h"

#include <mysql.h>
#include <mysqld_error.h>

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- 底层数据库封装（连接 / 事务 / 预处理 / 参数与结果绑定） ---------------- */

#define DB_MAX_PARAMS 24 /* 单条预编译语句最多绑定的参数个数，也是 db_param_t 绑定数组的容量 */
#define DB_MAX_COLS 16   /* 单条查询最多读取的结果列数，也是结果绑定数组的容量 */
#define OFFLINE_RETENTION_MS (7ULL * 24ULL * 60ULL * 60ULL * 1000ULL) /* 离线消息保留时长：7 天（毫秒），超期清理 */
#define FILE_DEFAULT_EXPIRE_MS (24ULL * 60ULL * 60ULL * 1000ULL) /* 文件任务默认有效期：24 小时（毫秒），传输中续期 */

static MYSQL *g_db = NULL;
static char g_db_host[128];
static char g_db_user[64];
static char g_db_pass[256];
static char g_db_name[64];
static unsigned int g_db_port = 3306;
static int g_in_tx;
static int g_db_broken;
static unsigned int g_last_errno;

/* SQL 参数类型：决定 db_param_t 的联合体中哪个成员有效，以及绑定时使用的 MySQL 类型 */
typedef enum {
    DB_PARAM_NULL, /* SQL NULL：不携带值 */
    DB_PARAM_U64,  /* 64 位无符号整数（BIGINT UNSIGNED） */
    DB_PARAM_U32,  /* 32 位无符号整数（INT UNSIGNED） */
    DB_PARAM_U8,   /* 8 位无符号整数（TINYINT UNSIGNED） */
    DB_PARAM_STR,  /* 变长字符串（VARCHAR/TEXT） */
    DB_PARAM_BLOB  /* 二进制数据块（VARBINARY/BLOB） */
} db_param_type_t;

typedef struct {
    db_param_type_t type;
    union {
        unsigned long long u64;
        unsigned long u32;
        uint8_t u8;
        struct {
            const char *data;
            size_t length;
        } str;
        struct {
            const void *data;
            size_t length;
        } blob;
    } value;
} db_param_t;

typedef struct {
    unsigned long long insert_id;
    unsigned long long affected_rows;
    unsigned int error_number;
} db_exec_info_t;

/* 结果列类型：决定把查询结果读入 buffer 时按哪种 C 类型和长度解释 */
typedef enum {
    DB_COL_U64, /* 结果按 64 位无符号整数写入 buffer */
    DB_COL_U32, /* 结果按 32 位无符号整数写入 buffer */
    DB_COL_U8,  /* 结果按 8 位无符号整数写入 buffer */
    DB_COL_STR, /* 结果按以 '\0' 结尾的字符串写入 buffer */
    DB_COL_BLOB /* 结果按原始字节块写入 buffer */
} db_col_type_t;

typedef struct {
    db_col_type_t type;
    void *buffer;
    size_t capacity;
} db_result_col_t;

typedef struct {
    MYSQL_BIND binds[DB_MAX_COLS];
    bool is_null[DB_MAX_COLS];
    bool error[DB_MAX_COLS];
    unsigned long lengths[DB_MAX_COLS];
    int count;
} db_result_binding_t;

#define RES_U64(ptr) ((db_result_col_t){DB_COL_U64, (void *)(ptr), sizeof(*(ptr))}) /* 把 ptr 声明为 64 位无符号结果列，容量取所指对象大小 */
#define RES_U32(ptr) ((db_result_col_t){DB_COL_U32, (void *)(ptr), sizeof(*(ptr))}) /* 把 ptr 声明为 32 位无符号结果列 */
#define RES_U8(ptr) ((db_result_col_t){DB_COL_U8, (void *)(ptr), sizeof(*(ptr))}) /* 把 ptr 声明为 8 位无符号结果列 */
#define RES_STR(ptr) ((db_result_col_t){DB_COL_STR, (void *)(ptr), sizeof(*(ptr))}) /* 把 ptr 声明为字符串结果列，容量取字符数组大小 */
#define RES_BLOB(ptr) ((db_result_col_t){DB_COL_BLOB, (void *)(ptr), sizeof(*(ptr))}) /* 把 ptr 声明为二进制结果列，容量取缓冲区大小 */

/* 构造一个 NULL 类型的 SQL 参数 */
static db_param_t param_null(void)
{
    db_param_t p;
    memset(&p, 0, sizeof(p));
    p.type = DB_PARAM_NULL;
    return p;
}

/* 构造一个 64 位无符号整型 SQL 参数 */
static db_param_t param_u64(uint64_t value)
{
    db_param_t p;
    memset(&p, 0, sizeof(p));
    p.type = DB_PARAM_U64;
    p.value.u64 = (unsigned long long)value;
    return p;
}

/* 构造一个 32 位无符号整型 SQL 参数 */
static db_param_t param_u32(uint32_t value)
{
    db_param_t p;
    memset(&p, 0, sizeof(p));
    p.type = DB_PARAM_U32;
    p.value.u32 = (unsigned long)value;
    return p;
}

/* 构造一个 8 位无符号整型 SQL 参数 */
static db_param_t param_u8(uint8_t value)
{
    db_param_t p;
    memset(&p, 0, sizeof(p));
    p.type = DB_PARAM_U8;
    p.value.u8 = value;
    return p;
}

/* 构造一个字符串 SQL 参数（NULL 按空串处理） */
static db_param_t param_str(const char *value)
{
    db_param_t p;
    memset(&p, 0, sizeof(p));
    p.type = DB_PARAM_STR;
    p.value.str.data = value ? value : "";
    p.value.str.length = strlen(p.value.str.data);
    return p;
}

/* 构造一个二进制大对象(BLOB) SQL 参数 */
static db_param_t param_blob(const void *value, size_t length)
{
    db_param_t p;
    memset(&p, 0, sizeof(p));
    p.type = DB_PARAM_BLOB;
    p.value.blob.data = value;
    p.value.blob.length = length;
    return p;
}

/* 按配置连接 MySQL 服务器 */
static int db_open(void)
{
    g_db = mysql_init(NULL);
    if (!g_db) return -1;
    mysql_options(g_db, MYSQL_SET_CHARSET_NAME, "utf8mb4");
    /* MySQL 8 默认 caching_sha2_password 走明文 TCP 首次认证会报"Authentication
     * requires secure connection"，允许向服务端取 RSA 公钥完成交换。 */
    bool get_pk = true;
    mysql_options(g_db, MYSQL_OPT_GET_SERVER_PUBLIC_KEY, &get_pk);
    if (!mysql_real_connect(g_db, g_db_host, g_db_user, g_db_pass, g_db_name,
                            g_db_port, NULL, CLIENT_FOUND_ROWS)) {
        LOGE("MySQL 连接失败: %s", mysql_error(g_db));
        mysql_close(g_db);
        g_db = NULL;
        return -1;
    }
    g_db_broken = 0;
    return 0;
}

/* 关闭 MySQL 连接 */
static void db_close(void)
{
    if (g_db) {
        mysql_close(g_db);
        g_db = NULL;
    }
}

/* 判断错误码是否属于连接断开类错误 */
static int db_is_conn_error(unsigned int err)
{
    return err == CR_CONNECTION_ERROR || err == CR_CONN_HOST_ERROR ||
           err == CR_SERVER_GONE_ERROR || err == CR_SERVER_HANDSHAKE_ERR ||
           err == CR_SERVER_LOST;
}

/* Reconnects only outside a transaction: the server already rolled an
 * interrupted one back, so re-running a single statement of it would persist
 * a partial change. */
static int db_simple(const char *sql);

/* 连接已断时在事务外重连并恢复字符集/自动提交设置 */
static int db_ready(void)
{
    if (!g_db_broken) return g_db ? 0 : -1;
    if (g_in_tx) return -1;
    db_close();
    if (db_open() != 0) return -1;
    if (db_simple("SET NAMES utf8mb4") != 0 || db_simple("SET autocommit=1") != 0) {
        db_close();
        return -1;
    }
    return 0;
}

/* 遇连接类错误时标记断开并尝试重连（事务内不重试） */
static int db_retry(void)
{
    if (g_in_tx || !db_is_conn_error(g_last_errno)) return -1;
    LOGW("MySQL 连接中断(errno=%u)，尝试重连", g_last_errno);
    g_db_broken = 1;
    return db_ready();
}

/* 执行一条不带参数的 SQL，失败时最多重连重试一次 */
static int db_simple(const char *sql)
{
    size_t length;
    int attempt;
    for (attempt = 0; attempt < 2; attempt++) {
        if (db_ready() != 0) return -1;
        if (!sql) return -1;
        length = strlen(sql);
        if (length > ULONG_MAX) return -1;
        if (mysql_real_query(g_db, sql, (unsigned long)length) != 0) {
            g_last_errno = mysql_errno(g_db);
            LOGE("MySQL 执行失败: %s", mysql_error(g_db));
            if (db_retry() != 0) return -1;
            continue;
        }
        return 0;
    }
    return -1;
}

/* 开始一个事务 */
static int db_begin(void)
{
    int r = db_simple("START TRANSACTION");
    if (r == 0) g_in_tx = 1;
    return r;
}

/* 提交当前事务 */
static int db_commit(void)
{
    int r = db_simple("COMMIT");
    g_in_tx = 0;
    return r;
}

/* 回滚当前事务 */
static int db_rollback(void)
{
    int r = db_simple("ROLLBACK");
    g_in_tx = 0;
    return r;
}

/* 预处理(编译)一条 SQL 语句 */
static int stmt_prepare(MYSQL_STMT *stmt, const char *sql)
{
    size_t length;
    if (!stmt || !sql) return -1;
    length = strlen(sql);
    if (length > ULONG_MAX) return -1;
    if (mysql_stmt_prepare(stmt, sql, (unsigned long)length) != 0) {
        LOGE("MySQL 语句准备失败: %s", mysql_stmt_error(stmt));
        return -1;
    }
    return 0;
}

/* 把参数数组绑定到预处理语句 */
static int bind_params(MYSQL_STMT *stmt, const db_param_t *params, int count)
{
    MYSQL_BIND binds[DB_MAX_PARAMS];
    int i;
    if (count < 0 || count > DB_MAX_PARAMS || (count > 0 && !params)) return -1;
    if (mysql_stmt_param_count(stmt) != (unsigned long)count) {
        LOGE("MySQL 参数数量不匹配: 实际=%lu 预期=%d", mysql_stmt_param_count(stmt), count);
        return -1;
    }
    if (count == 0) return 0;
    memset(binds, 0, sizeof(binds));
    for (i = 0; i < count; ++i) {
        const db_param_t *p = &params[i];
        binds[i].is_null = NULL;
        switch (p->type) {
        case DB_PARAM_NULL:
            binds[i].buffer_type = MYSQL_TYPE_NULL;
            break;
        case DB_PARAM_U64:
            binds[i].buffer_type = MYSQL_TYPE_LONGLONG;
            binds[i].buffer = (void *)&p->value.u64;
            binds[i].is_unsigned = 1;
            break;
        case DB_PARAM_U32:
            binds[i].buffer_type = MYSQL_TYPE_LONG;
            binds[i].buffer = (void *)&p->value.u32;
            binds[i].is_unsigned = 1;
            break;
        case DB_PARAM_U8:
            binds[i].buffer_type = MYSQL_TYPE_TINY;
            binds[i].buffer = (void *)&p->value.u8;
            binds[i].is_unsigned = 1;
            break;
        case DB_PARAM_STR:
            if (!p->value.str.data || p->value.str.length > ULONG_MAX) return -1;
            binds[i].buffer_type = MYSQL_TYPE_STRING;
            binds[i].buffer = (void *)p->value.str.data;
            binds[i].buffer_length = (unsigned long)p->value.str.length;
            break;
        case DB_PARAM_BLOB:
            if ((p->value.blob.length > 0 && !p->value.blob.data) ||
                p->value.blob.length > ULONG_MAX) return -1;
            binds[i].buffer_type = MYSQL_TYPE_BLOB;
            binds[i].buffer = (void *)p->value.blob.data;
            binds[i].buffer_length = (unsigned long)p->value.blob.length;
            break;
        default:
            return -1;
        }
    }
    if (mysql_stmt_bind_param(stmt, binds) != 0) {
        LOGE("MySQL 参数绑定失败: %s", mysql_stmt_error(stmt));
        return -1;
    }
    return 0;
}

/* 执行一次带参数的非查询语句(增/删/改) */
static int db_run_once(const char *sql, const db_param_t *params, int count,
                       db_exec_info_t *info)
{
    MYSQL_STMT *stmt;
    int ok = -1;
    if (info) memset(info, 0, sizeof(*info));
    stmt = mysql_stmt_init(g_db);
    if (!stmt) {
        g_last_errno = mysql_errno(g_db);
        LOGE("MySQL 语句初始化失败: %s", mysql_error(g_db));
        return -1;
    }
    if (stmt_prepare(stmt, sql) != 0) {
        g_last_errno = mysql_stmt_errno(stmt);
        goto done;
    }
    if (bind_params(stmt, params, count) != 0) {
        g_last_errno = mysql_stmt_errno(stmt);
        goto done;
    }
    if (mysql_stmt_execute(stmt) != 0) {
        g_last_errno = mysql_stmt_errno(stmt);
        if (info) info->error_number = g_last_errno;
        /* ER_DUP_ENTRY 是调用方按业务处理的预期结果（账号已存在等），不是存储故障。 */
        if (g_last_errno != ER_DUP_ENTRY)
            LOGE("MySQL 语句执行失败: %s", mysql_stmt_error(stmt));
        goto done;
    }
    if (info) {
        info->insert_id = mysql_stmt_insert_id(stmt);
        info->affected_rows = mysql_stmt_affected_rows(stmt);
    }
    ok = 0;
done:
    mysql_stmt_close(stmt);
    return ok;
}

/* 带重连重试地执行非查询语句 */
static int db_run(const char *sql, const db_param_t *params, int count,
                  db_exec_info_t *info)
{
    int attempt, rc = -1;
    if (info) memset(info, 0, sizeof(*info));
    for (attempt = 0; attempt < 2; attempt++) {
        if (db_ready() != 0 || !sql || count < 0 || count > DB_MAX_PARAMS) return -1;
        rc = db_run_once(sql, params, count, info);
        if (rc == 0 || db_retry() != 0) break;
    }
    return rc;
}

/* 把结果集各列绑定到调用方提供的缓冲 */
static int bind_results(MYSQL_STMT *stmt, const db_result_col_t *cols, int count,
                        db_result_binding_t *binding)
{
    int i;
    if (!stmt || !binding || count <= 0 || count > DB_MAX_COLS || !cols) return -1;
    memset(binding, 0, sizeof(*binding));
    binding->count = count;
    for (i = 0; i < count; ++i) {
        MYSQL_BIND *b = &binding->binds[i];
        if (!cols[i].buffer || cols[i].capacity == 0 || cols[i].capacity > ULONG_MAX)
            return -1;
        b->buffer = cols[i].buffer;
        b->buffer_length = (unsigned long)cols[i].capacity;
        b->length = &binding->lengths[i];
        b->is_null = &binding->is_null[i];
        b->error = &binding->error[i];
        switch (cols[i].type) {
        case DB_COL_U64:
            b->buffer_type = MYSQL_TYPE_LONGLONG;
            b->is_unsigned = 1;
            break;
        case DB_COL_U32:
            b->buffer_type = MYSQL_TYPE_LONG;
            b->is_unsigned = 1;
            break;
        case DB_COL_U8:
            b->buffer_type = MYSQL_TYPE_TINY;
            b->is_unsigned = 1;
            break;
        case DB_COL_STR:
            b->buffer_type = MYSQL_TYPE_STRING;
            break;
        case DB_COL_BLOB:
            b->buffer_type = MYSQL_TYPE_BLOB;
            break;
        default:
            return -1;
        }
    }
    if (mysql_stmt_bind_result(stmt, binding->binds) != 0) {
        LOGE("MySQL 结果绑定失败: %s", mysql_stmt_error(stmt));
        return -1;
    }
    return 0;
}

/* 执行一次查询并绑定结果列 */
static MYSQL_STMT *db_query_once(const char *sql, const db_param_t *params,
                                 int param_count, const db_result_col_t *cols,
                                 int col_count, db_result_binding_t *binding)
{
    MYSQL_STMT *stmt;
    stmt = mysql_stmt_init(g_db);
    if (!stmt) {
        g_last_errno = mysql_errno(g_db);
        LOGE("MySQL 语句初始化失败: %s", mysql_error(g_db));
        return NULL;
    }
    if (stmt_prepare(stmt, sql) != 0) { g_last_errno = mysql_stmt_errno(stmt); goto fail; }
    if (bind_params(stmt, params, param_count) != 0) {
        g_last_errno = mysql_stmt_errno(stmt);
        goto fail;
    }
    if (mysql_stmt_execute(stmt) != 0) {
        g_last_errno = mysql_stmt_errno(stmt);
        LOGE("MySQL 查询执行失败: %s", mysql_stmt_error(stmt));
        goto fail;
    }
    if (mysql_stmt_store_result(stmt) != 0) {
        g_last_errno = mysql_stmt_errno(stmt);
        LOGE("MySQL 查询缓存失败: %s", mysql_stmt_error(stmt));
        goto fail;
    }
    g_last_errno = mysql_stmt_errno(stmt);
    if (mysql_stmt_field_count(stmt) != (unsigned long)col_count) goto fail;
    if (bind_results(stmt, cols, col_count, binding) != 0) goto fail;
    return stmt;
fail:
    mysql_stmt_free_result(stmt);
    mysql_stmt_close(stmt);
    return NULL;
}

/* 带重连重试地执行查询 */
static MYSQL_STMT *db_query(const char *sql, const db_param_t *params, int param_count,
                            const db_result_col_t *cols, int col_count,
                            db_result_binding_t *binding)
{
    MYSQL_STMT *stmt = NULL;
    int attempt;
    if (param_count < 0 || param_count > DB_MAX_PARAMS ||
        col_count <= 0 || col_count > DB_MAX_COLS || !cols || !binding) return NULL;
    for (attempt = 0; attempt < 2; attempt++) {
        if (db_ready() != 0 || !sql) return NULL;
        stmt = db_query_once(sql, params, param_count, cols, col_count, binding);
        if (stmt || db_retry() != 0) break;
    }
    return stmt;
}

/* 释放并关闭预处理语句 */
static void db_stmt_close(MYSQL_STMT *stmt)
{
    if (!stmt) return;
    mysql_stmt_free_result(stmt);
    mysql_stmt_close(stmt);
}

/* 读取结果集下一行到缓冲区；0=无更多数据 */
static int db_fetch_row(MYSQL_STMT *stmt, db_result_binding_t *binding)
{
    int rc;
    int i;
    if (!stmt || !binding) return -1;
    for (i = 0; i < binding->count; ++i) {
        memset(binding->binds[i].buffer, 0, (size_t)binding->binds[i].buffer_length);
        binding->is_null[i] = false;
        binding->error[i] = false;
    }
    rc = mysql_stmt_fetch(stmt);
    if (rc == MYSQL_NO_DATA) return 0;
    if (rc != 0) {
        g_last_errno = mysql_stmt_errno(stmt);
        if (db_is_conn_error(g_last_errno)) g_db_broken = 1;
        LOGE("MySQL 结果读取失败: %s", mysql_stmt_error(stmt));
        return -1;
    }
    for (i = 0; i < binding->count; ++i) {
        db_col_type_t type;
        if (binding->error[i]) return -1;
        type = binding->binds[i].buffer_type == MYSQL_TYPE_LONGLONG ? DB_COL_U64 :
               binding->binds[i].buffer_type == MYSQL_TYPE_LONG ? DB_COL_U32 :
               binding->binds[i].buffer_type == MYSQL_TYPE_TINY ? DB_COL_U8 :
               binding->binds[i].buffer_type == MYSQL_TYPE_STRING ? DB_COL_STR : DB_COL_BLOB;
        if (binding->is_null[i]) {
            if (type != DB_COL_STR) return -1;
            ((char *)binding->binds[i].buffer)[0] = '\0';
            continue;
        }
        if (type == DB_COL_STR) {
            char *buffer = (char *)binding->binds[i].buffer;
            unsigned long capacity = binding->binds[i].buffer_length;
            if (binding->lengths[i] >= capacity) return -1;
            buffer[binding->lengths[i]] = '\0';
        } else if (type == DB_COL_BLOB) {
            if (binding->lengths[i] > binding->binds[i].buffer_length) return -1;
        } else if (type == DB_COL_U32) {
            if (*(unsigned long *)binding->binds[i].buffer > UINT32_MAX) return -1;
        }
    }
    return 1;
}

/* ---------------- 通用辅助工具（SQL 拼接 / 存在性校验 / 去重） ---------------- */

/* 向 SQL 字符串缓冲区追加格式化文本 */
static int append_sql(char *sql, size_t capacity, size_t *used, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (!sql || !used || *used >= capacity || !fmt) return -1;
    va_start(ap, fmt);
    n = vsnprintf(sql + *used, capacity - *used, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= capacity - *used) return -1;
    *used += (size_t)n;
    return 0;
}

/* 检查给定的一批用户 ID 是否都真实存在 */
static int users_exist(const uint64_t *ids, int count)
{
    size_t capacity;
    size_t used = 0;
    char *sql;
    unsigned long long found = 0;
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    int i;
    if (count < 0 || (count > 0 && !ids)) return -1;
    if (count == 0) return 1;
    if ((size_t)count > (SIZE_MAX - 128) / 24) return -1;
    capacity = (size_t)count * 24 + 128;
    sql = (char *)malloc(capacity);
    if (!sql) return -1;
    if (append_sql(sql, capacity, &used, "SELECT COUNT(*) FROM v2_user WHERE user_id IN (") != 0) {
        free(sql);
        return -1;
    }
    for (i = 0; i < count; ++i) {
        if (append_sql(sql, capacity, &used, "%s%llu", i ? "," : "",
                       (unsigned long long)ids[i]) != 0) {
            free(sql);
            return -1;
        }
    }
    if (append_sql(sql, capacity, &used, ")") != 0) {
        free(sql);
        return -1;
    }
    cols[0] = RES_U64(&found);
    stmt = db_query(sql, NULL, 0, cols, 1, &binding);
    free(sql);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc != 1) return -1;
    return found == (unsigned long long)count;
}

/* 对 ID 数组去重并返回去重后的数量 */
static int dedup_ids(const uint64_t *src, int count, uint64_t *dst, int capacity)
{
    int n = 0;
    int i;
    int j;
    if (count < 0 || (count > 0 && (!src || !dst)) || capacity < 0) return -1;
    for (i = 0; i < count; ++i) {
        for (j = 0; j < n; ++j) {
            if (dst[j] == src[i]) break;
        }
        if (j < n) continue;
        if (n >= capacity) return -1;
        dst[n++] = src[i];
    }
    return n;
}

/* ---------------- 存储后端初始化（读取连接配置 / 建立与关闭连接） ---------------- */

/* 返回存储后端名称("mysql-v2") */
const char *store_backend_name(void)
{
    return "mysql-v2";
}

/* 读取连接配置并初始化数据库连接 */
int store_init(const char *data_dir)
{
    const char *host = getenv("CCP_MYSQL_HOST");
    const char *port_text = getenv("CCP_MYSQL_PORT");
    const char *user = getenv("CCP_MYSQL_USER");
    const char *pass = getenv("CCP_MYSQL_PASS");
    const char *database = getenv("CCP_MYSQL_DB");
    unsigned int port = 3306;
    (void)data_dir;
    if (g_db) return 0;
    if (!host) host = "127.0.0.1";
    if (!user) user = "root";
    if (!pass) pass = "";
    if (!database) database = "ccp";
    if (strlen(host) >= sizeof(g_db_host) || strlen(user) >= sizeof(g_db_user) ||
        strlen(pass) >= sizeof(g_db_pass) || strlen(database) >= sizeof(g_db_name))
        return -1;
    if (port_text) {
        char *end = NULL;
        unsigned long value;
        errno = 0;
        value = strtoul(port_text, &end, 10);
        if (errno || !end || *end != '\0' || value == 0 || value > 65535) return -1;
        port = (unsigned int)value;
    }
    str_copy(g_db_host, sizeof(g_db_host), host);
    str_copy(g_db_user, sizeof(g_db_user), user);
    str_copy(g_db_pass, sizeof(g_db_pass), pass);
    str_copy(g_db_name, sizeof(g_db_name), database);
    g_db_port = port;
    g_in_tx = 0;
    g_db_broken = 0;
    if (db_open() != 0) return -1;
    if (db_simple("SET NAMES utf8mb4") != 0 || db_simple("SET autocommit=1") != 0) {
        store_close();
        return -1;
    }
    return 0;
}

/* 关闭数据库连接 */
void store_close(void)
{
    db_close();
    g_in_tx = 0;
}

/* ---------------- 用户（注册 / 查询 / 状态 / 登录时间） ---------------- */

/* 配置查询用户时结果列到 user_rec_t 的映射 */
static int user_result_cols(user_rec_t *u, db_result_col_t *cols)
{
    cols[0] = RES_U64(&u->user_id);
    cols[1] = RES_STR(&u->account);
    cols[2] = RES_STR(&u->nickname);
    cols[3] = RES_BLOB(&u->salt);
    cols[4] = RES_BLOB(&u->digest);
    cols[5] = RES_U8(&u->status);
    cols[6] = RES_U64(&u->last_login_ms);
    cols[7] = RES_U64(&u->created_ms);
    return 8;
}

/* 注册新用户；账号重复返回 1 */
int store_user_register(const char *account, const char *nick,
                        const uint8_t salt[16], const uint8_t digest[32],
                        uint64_t *out_uid)
{
    const char *nickname = nick ? nick : "";
    uint64_t created = now_ms();
    db_param_t params[6];
    db_exec_info_t info;
    if (!account || !salt || !digest || strlen(account) > 32 || strlen(nickname) > 64)
        return -1;
    params[0] = param_str(account);
    params[1] = param_str(nickname);
    params[2] = param_blob(salt, 16);
    params[3] = param_blob(digest, 32);
    params[4] = param_u8(0);
    params[5] = param_u64(created);
    if (db_run("INSERT INTO v2_user(account,nickname,pwd_salt,pwd_digest,status,created_ms)"
               " VALUES(?,?,?,?,?,?)", params, 6, &info) != 0)
        return info.error_number == ER_DUP_ENTRY ? 1 : -1;
    if (out_uid) *out_uid = (uint64_t)info.insert_id;
    return 0;
}

/* 按账号查询用户 */
int store_user_by_account(const char *account, user_rec_t *out)
{
    user_rec_t temporary;
    user_rec_t *u = out ? out : &temporary;
    db_param_t params[1];
    db_result_col_t cols[8];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (!account || strlen(account) > 32) return -1;
    memset(u, 0, sizeof(*u));
    params[0] = param_str(account);
    user_result_cols(u, cols);
    stmt = db_query("SELECT user_id,account,nickname,pwd_salt,pwd_digest,status,"
                    "last_login_ms,created_ms FROM v2_user WHERE account=? LIMIT 1",
                    params, 1, cols, 8, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    return rc;
}

/* 按用户 ID 查询用户 */
int store_user_by_id(uint64_t uid, user_rec_t *out)
{
    user_rec_t temporary;
    user_rec_t *u = out ? out : &temporary;
    db_param_t params[1];
    db_result_col_t cols[8];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (uid == 0) return 0;
    memset(u, 0, sizeof(*u));
    params[0] = param_u64(uid);
    user_result_cols(u, cols);
    stmt = db_query("SELECT user_id,account,nickname,pwd_salt,pwd_digest,status,"
                    "last_login_ms,created_ms FROM v2_user WHERE user_id=? LIMIT 1",
                    params, 1, cols, 8, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    return rc;
}

/* 更新用户在线状态 */
int store_user_set_status(uint64_t uid, uint8_t status)
{
    db_param_t params[2];
    db_exec_info_t info;
    if (uid == 0 || status > ST_HIDDEN) return -1;
    params[0] = param_u8(status);
    params[1] = param_u64(uid);
    if (db_run("UPDATE v2_user SET status=? WHERE user_id=?", params, 2, &info) != 0)
        return -1;
    return info.affected_rows > 0 ? 0 : -1;
}

/* 更新用户最近一次登录时间 */
int store_user_touch_login(uint64_t uid, uint64_t ms)
{
    db_param_t params[2];
    db_exec_info_t info;
    if (uid == 0) return -1;
    params[0] = param_u64(ms);
    params[1] = param_u64(uid);
    if (db_run("UPDATE v2_user SET last_login_ms=? WHERE user_id=?", params, 2, &info) != 0)
        return -1;
    return info.affected_rows > 0 ? 0 : -1;
}

/* ---------------- 登录会话（创建 / 删除） ---------------- */

/* 创建或更新用户登录会话 */
int store_session_create(uint64_t uid, const uint8_t session_id[32],
                         const char *device, uint64_t expire_ms)
{
    const char *device_id = device ? device : "";
    db_param_t params[4];
    if (uid == 0 || !session_id || strlen(device_id) > 64) return -1;
    params[0] = param_blob(session_id, 32);
    params[1] = param_u64(uid);
    params[2] = param_str(device_id);
    params[3] = param_u64(expire_ms);
    return db_run("INSERT INTO v2_session(session_id,user_id,device_id,expire_ms)"
                  " VALUES(?,?,?,?) ON DUPLICATE KEY UPDATE"
                  " session_id=VALUES(session_id),device_id=VALUES(device_id),"
                  " expire_ms=VALUES(expire_ms)", params, 4, NULL);
}

/* 删除指定会话 */
int store_session_delete(const uint8_t session_id[32])
{
    db_param_t params[1];
    if (!session_id) return -1;
    params[0] = param_blob(session_id, 32);
    return db_run("DELETE FROM v2_session WHERE session_id=?", params, 1, NULL);
}

/* ---------------- 好友关系（加好友 / 删好友 / 备注 / 列表） ---------------- */

/* 判断两人是否已是好友 */
int store_friend_exists(uint64_t a, uint64_t b)
{
    unsigned long long found = 0;
    db_param_t params[2];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (a == 0 || b == 0 || a == b) return 0;
    params[0] = param_u64(a);
    params[1] = param_u64(b);
    cols[0] = RES_U64(&found);
    stmt = db_query("SELECT 1 FROM v2_friend WHERE user_id=? AND peer_id=? LIMIT 1",
                    params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    return rc == 1 ? 1 : (rc == 0 ? 0 : -1);
}

/* 双向插入一对好友关系(重复则忽略) */
static int friend_insert_pair(uint64_t a, uint64_t b, uint64_t created_ms)
{
    db_param_t params[6];
    params[0] = param_u64(a);
    params[1] = param_u64(b);
    params[2] = param_u64(created_ms);
    params[3] = param_u64(b);
    params[4] = param_u64(a);
    params[5] = param_u64(created_ms);
    return db_run("INSERT INTO v2_friend(user_id,peer_id,alias,created_ms)"
                  " VALUES(?,?,NULL,?),(?,?,NULL,?)"
                  " ON DUPLICATE KEY UPDATE peer_id=peer_id", params, 6, NULL);
}

/* ids 里的每个人是否都是 owner 的好友：1=全是，0=有人不是，-1=存储层错误。
 * 好友关系按有向边成对写入，所以只查 owner 一侧即可。 */
static int friend_subset_exists(uint64_t owner, const uint64_t *ids, int count)
{
    size_t capacity;
    size_t used = 0;
    char *sql;
    unsigned long long found = 0;
    db_param_t params[1];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    int i;
    if (owner == 0 || count < 0 || (count > 0 && !ids)) return -1;
    if (count == 0) return 1;
    if ((size_t)count > (SIZE_MAX - 192) / 24) return -1;
    capacity = (size_t)count * 24 + 192;
    sql = (char *)malloc(capacity);
    if (!sql) return -1;
    if (append_sql(sql, capacity, &used,
                   "SELECT COUNT(DISTINCT peer_id) FROM v2_friend"
                   " WHERE user_id=? AND peer_id IN (") != 0) {
        free(sql);
        return -1;
    }
    for (i = 0; i < count; ++i) {
        if (append_sql(sql, capacity, &used, "%s%llu", i ? "," : "",
                       (unsigned long long)ids[i]) != 0) {
            free(sql);
            return -1;
        }
    }
    if (append_sql(sql, capacity, &used, ")") != 0) {
        free(sql);
        return -1;
    }
    params[0] = param_u64(owner);
    cols[0] = RES_U64(&found);
    stmt = db_query(sql, params, 1, cols, 1, &binding);
    free(sql);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc < 0) return -1;
    if (rc == 0) return 0;
    return found == (unsigned long long)count ? 1 : 0;
}

/* 加好友：校验双方存在后双向写入 */
int store_friend_add(uint64_t a, uint64_t b)
{
    uint64_t ids[2];
    int rc;
    if (a == 0 || b == 0 || a == b) return -1;
    ids[0] = a;
    ids[1] = b;
    if (db_begin() != 0) return -1;
    rc = users_exist(ids, 2);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_INVALID_MEMBER;
    }
    if (friend_insert_pair(a, b, now_ms()) != 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    return 0;
}

/* 删除好友：双向删除关系 */
int store_friend_del(uint64_t a, uint64_t b)
{
    db_param_t params[4];
    if (a == 0 || b == 0 || a == b) return -1;
    if (db_begin() != 0) return -1;
    params[0] = param_u64(a);
    params[1] = param_u64(b);
    params[2] = param_u64(b);
    params[3] = param_u64(a);
    if (db_run("DELETE FROM v2_friend WHERE (user_id=? AND peer_id=?)"
               " OR (user_id=? AND peer_id=?)", params, 4, NULL) != 0 ||
        db_commit() != 0) {
        db_rollback();
        return -1;
    }
    return 0;
}

/* 设置好友备注名 */
int store_friend_set_alias(uint64_t a, uint64_t b, const char *alias)
{
    const char *value = alias ? alias : "";
    db_param_t params[3];
    db_exec_info_t info;
    if (a == 0 || b == 0 || a == b || strlen(value) > 64) return -1;
    params[0] = param_str(value);
    params[1] = param_u64(a);
    params[2] = param_u64(b);
    if (db_run("UPDATE v2_friend SET alias=? WHERE user_id=? AND peer_id=?",
               params, 3, &info) != 0) return -1;
    return info.affected_rows > 0 ? 0 : -1;
}

/* 配置查询好友列表时结果列到 friend_rec_t 的映射 */
static int friend_result_cols(friend_rec_t *f, db_result_col_t *cols)
{
    cols[0] = RES_U64(&f->user_id);
    cols[1] = RES_STR(&f->account);
    cols[2] = RES_STR(&f->nickname);
    cols[3] = RES_STR(&f->alias);
    cols[4] = RES_U8(&f->status);
    cols[5] = RES_U64(&f->last_online);
    return 6;
}

/* 查询某用户的好友列表(联表用户信息) */
int store_friend_list(uint64_t uid, friend_rec_t *arr, int cap)
{
    db_param_t params[2];
    db_result_col_t cols[6];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    friend_rec_t row;
    int n = 0;
    int rc;
    if (uid == 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    params[0] = param_u64(uid);
    params[1] = param_u64((uint64_t)cap);
    friend_result_cols(&row, cols);
    stmt = db_query("SELECT f.peer_id,u.account,u.nickname,COALESCE(f.alias,''),"
                    "u.status,u.last_login_ms FROM v2_friend f"
                    " JOIN v2_user u ON u.user_id=f.peer_id"
                    " WHERE f.user_id=? ORDER BY f.peer_id LIMIT ?",
                    params, 2, cols, 6, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = row;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 只取某用户的好友 ID 列表 */
int store_friend_peers(uint64_t uid, uint64_t *arr, int cap)
{
    uint64_t peer = 0;
    db_param_t params[2];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (uid == 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    params[0] = param_u64(uid);
    params[1] = param_u64((uint64_t)cap);
    cols[0] = RES_U64(&peer);
    stmt = db_query("SELECT peer_id FROM v2_friend WHERE user_id=? ORDER BY peer_id LIMIT ?",
                    params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = peer;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* ---------------- 好友申请（创建 / 查询 / 接受 / 拒绝） ---------------- */

/* 创建好友申请(已有待处理申请则复用) */
int store_req_create(uint64_t from, uint64_t to, const char *verify, uint64_t *out_rid)
{
    const char *message = verify ? verify : "";
    uint64_t ids[2];
    uint64_t existing = 0;
    db_param_t params[5];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    db_exec_info_t info;
    int rc;
    if (from == 0 || to == 0 || from == to || strlen(message) > 128) return -1;
    ids[0] = from;
    ids[1] = to;
    rc = users_exist(ids, 2);
    if (rc < 0) return -1;
    if (rc == 0) return STORE_INVALID_MEMBER;
    params[0] = param_u64(from);
    params[1] = param_u64(to);
    cols[0] = RES_U64(&existing);
    stmt = db_query("SELECT request_id FROM v2_friend_request"
                    " WHERE from_uid=? AND to_uid=? AND state=0"
                    " ORDER BY request_id DESC LIMIT 1", params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc < 0) return -1;
    if (rc == 1) {
        if (out_rid) *out_rid = existing;
        return 1;
    }
    params[0] = param_u64(from);
    params[1] = param_u64(to);
    params[2] = param_str(message);
    params[3] = param_u8(0);
    params[4] = param_u64(now_ms());
    if (db_run("INSERT INTO v2_friend_request(from_uid,to_uid,verify_msg,state,created_ms)"
               " VALUES(?,?,?,?,?)", params, 5, &info) != 0) return -1;
    if (out_rid) *out_rid = (uint64_t)info.insert_id;
    return 0;
}

/* 按申请号查询好友申请 */
int store_req_get(uint64_t rid, friend_req_t *out)
{
    friend_req_t temporary;
    friend_req_t *r = out ? out : &temporary;
    db_param_t params[1];
    db_result_col_t cols[6];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (rid == 0) return 0;
    memset(r, 0, sizeof(*r));
    params[0] = param_u64(rid);
    cols[0] = RES_U64(&r->request_id);
    cols[1] = RES_U64(&r->from_uid);
    cols[2] = RES_U64(&r->to_uid);
    cols[3] = RES_STR(&r->verify_msg);
    cols[4] = RES_U8(&r->state);
    cols[5] = RES_U64(&r->created_ms);
    stmt = db_query("SELECT request_id,from_uid,to_uid,verify_msg,state,created_ms"
                    " FROM v2_friend_request WHERE request_id=? LIMIT 1",
                    params, 1, cols, 6, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    return rc;
}

/* 查询某用户收到的待处理好友申请 */
int store_req_pending(uint64_t uid, friend_req_t *arr, int cap)
{
    friend_req_t row;
    db_param_t params[2];
    db_result_col_t cols[6];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (uid == 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    memset(&row, 0, sizeof(row));
    params[0] = param_u64(uid);
    params[1] = param_u64((uint64_t)cap);
    cols[0] = RES_U64(&row.request_id);
    cols[1] = RES_U64(&row.from_uid);
    cols[2] = RES_U64(&row.to_uid);
    cols[3] = RES_STR(&row.verify_msg);
    cols[4] = RES_U8(&row.state);
    cols[5] = RES_U64(&row.created_ms);
    stmt = db_query("SELECT request_id,from_uid,to_uid,verify_msg,state,created_ms"
                    " FROM v2_friend_request WHERE to_uid=? AND state=0"
                    " ORDER BY request_id LIMIT ?",
                    params, 2, cols, 6, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = row;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 同意好友申请：写入好友关系并置为已同意 */
int store_friend_accept(uint64_t rid, uint64_t uid)
{
    uint64_t from = 0;
    uint64_t to = 0;
    uint8_t state = 0;
    uint64_t ids[2];
    db_param_t params[1];
    db_param_t update_params[2];
    db_result_col_t cols[3];
    db_result_binding_t binding;
    db_exec_info_t info;
    MYSQL_STMT *stmt;
    int rc;
    if (rid == 0 || uid == 0) return -1;
    if (db_begin() != 0) return -1;
    params[0] = param_u64(rid);
    cols[0] = RES_U64(&from);
    cols[1] = RES_U64(&to);
    cols[2] = RES_U8(&state);
    stmt = db_query("SELECT from_uid,to_uid,state FROM v2_friend_request"
                    " WHERE request_id=? FOR UPDATE", params, 1, cols, 3, &binding);
    if (!stmt) {
        db_rollback();
        return -1;
    }
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (to != uid) {
        db_rollback();
        return STORE_NO_PERMISSION;
    }
    if (state != 0) {
        db_rollback();
        return 1;
    }
    ids[0] = from;
    ids[1] = to;
    rc = users_exist(ids, 2);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_INVALID_MEMBER;
    }
    if (friend_insert_pair(from, to, now_ms()) != 0) {
        db_rollback();
        return -1;
    }
    update_params[0] = param_u8(1);
    update_params[1] = param_u64(rid);
    if (db_run("UPDATE v2_friend_request SET state=? WHERE request_id=? AND state=0",
               update_params, 2, &info) != 0 || info.affected_rows == 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    return 0;
}

/* 拒绝好友申请：置为已拒绝 */
int store_friend_reject(uint64_t rid, uint64_t uid)
{
    uint64_t to = 0;
    uint8_t state = 0;
    db_param_t select_params[1];
    db_param_t update_params[2];
    db_result_col_t cols[2];
    db_result_binding_t binding;
    db_exec_info_t info;
    MYSQL_STMT *stmt;
    int rc;
    if (rid == 0 || uid == 0) return -1;
    if (db_begin() != 0) return -1;
    select_params[0] = param_u64(rid);
    cols[0] = RES_U64(&to);
    cols[1] = RES_U8(&state);
    stmt = db_query("SELECT to_uid,state FROM v2_friend_request"
                    " WHERE request_id=? FOR UPDATE", select_params, 1, cols, 2, &binding);
    if (!stmt) {
        db_rollback();
        return -1;
    }
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (to != uid) {
        db_rollback();
        return STORE_NO_PERMISSION;
    }
    if (state != 0) {
        db_rollback();
        return 1;
    }
    update_params[0] = param_u8(2);
    update_params[1] = param_u64(rid);
    if (db_run("UPDATE v2_friend_request SET state=? WHERE request_id=? AND state=0",
               update_params, 2, &info) != 0 || info.affected_rows == 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    return 0;
}

/* ---------------- 群组（创建 / 改名 / 解散，含群基础读写） ---------------- */

/* 配置查询群时结果列到 group_rec_t 的映射 */
static int group_result_cols(group_rec_t *g, unsigned long *member_count,
                             uint8_t *deleted, db_result_col_t *cols)
{
    cols[0] = RES_U64(&g->group_id);
    cols[1] = RES_STR(&g->name);
    cols[2] = RES_U64(&g->owner_uid);
    cols[3] = RES_U32(member_count);
    cols[4] = RES_U8(deleted);
    cols[5] = RES_U64(&g->created_ms);
    return 6;
}

/* 加锁读取一个未解散的群 */
static int group_lock_active(uint64_t gid, group_rec_t *g)
{
    unsigned long member_count = 0;
    uint8_t deleted = 0;
    db_param_t params[1];
    db_result_col_t cols[6];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    memset(g, 0, sizeof(*g));
    params[0] = param_u64(gid);
    group_result_cols(g, &member_count, &deleted, cols);
    stmt = db_query("SELECT group_id,group_name,owner_uid,member_count,deleted,created_ms"
                    " FROM v2_group WHERE group_id=? AND deleted=0 FOR UPDATE",
                    params, 1, cols, 6, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc == 1) {
        g->member_count = (uint32_t)member_count;
        g->deleted = (int)deleted;
    }
    return rc;
}

/* 加锁读取群内所有成员 ID */
static int group_load_members(uint64_t gid, uint64_t *arr, int cap, int *count)
{
    uint64_t uid = 0;
    db_param_t params[1];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (cap < 0 || (cap > 0 && !arr) || !count) return -1;
    *count = 0;
    params[0] = param_u64(gid);
    cols[0] = RES_U64(&uid);
    stmt = db_query("SELECT user_id FROM v2_group_member WHERE group_id=?"
                    " ORDER BY user_id FOR UPDATE", params, 1, cols, 1, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) {
        if (n >= cap) {
            db_stmt_close(stmt);
            return -1;
        }
        arr[n++] = uid;
    }
    db_stmt_close(stmt);
    if (rc < 0) return -1;
    *count = n;
    return 0;
}

/* 判断操作者是否有管理员权限(群主或管理员) */
static int group_has_permission(const group_rec_t *g, uint64_t op)
{
    uint8_t role = 0;
    db_param_t params[2];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (op == g->owner_uid) return 1;
    params[0] = param_u64(g->group_id);
    params[1] = param_u64(op);
    cols[0] = RES_U8(&role);
    stmt = db_query("SELECT role FROM v2_group_member WHERE group_id=? AND user_id=?"
                    " FOR UPDATE", params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc < 0) return -1;
    return rc == 1 && role == ROLE_ADMIN;
}

/* 批量插入群成员(群主标记为 ROLE_OWNER) */
static int group_insert_members(uint64_t gid, const uint64_t *ids, int count,
                                uint64_t owner, uint64_t join_ms)
{
    size_t capacity;
    size_t used = 0;
    char *sql;
    int i;
    if (count < 0 || (count > 0 && !ids)) return -1;
    if (count == 0) return 0;
    if ((size_t)count > (SIZE_MAX - 128) / 96) return -1;
    capacity = (size_t)count * 96 + 128;
    sql = (char *)malloc(capacity);
    if (!sql) return -1;
    if (append_sql(sql, capacity, &used,
                   "INSERT INTO v2_group_member(group_id,user_id,role,join_ms) VALUES ") != 0) {
        free(sql);
        return -1;
    }
    for (i = 0; i < count; ++i) {
        unsigned int role = ids[i] == owner ? ROLE_OWNER : ROLE_MEMBER;
        if (append_sql(sql, capacity, &used, "%s(%llu,%llu,%u,%llu)", i ? "," : "",
                       (unsigned long long)gid, (unsigned long long)ids[i], role,
                       (unsigned long long)join_ms) != 0) {
            free(sql);
            return -1;
        }
    }
    i = db_run(sql, NULL, 0, NULL);
    free(sql);
    return i;
}

/* 批量删除群成员 */
static int group_delete_members(uint64_t gid, const uint64_t *ids, int count)
{
    size_t capacity;
    size_t used = 0;
    char *sql;
    int i;
    if (count <= 0 || !ids) return 0;
    if ((size_t)count > (SIZE_MAX - 128) / 24) return -1;
    capacity = (size_t)count * 24 + 128;
    sql = (char *)malloc(capacity);
    if (!sql) return -1;
    if (append_sql(sql, capacity, &used,
                   "DELETE FROM v2_group_member WHERE group_id=%llu AND user_id IN (",
                   (unsigned long long)gid) != 0) {
        free(sql);
        return -1;
    }
    for (i = 0; i < count; ++i) {
        if (append_sql(sql, capacity, &used, "%s%llu", i ? "," : "",
                       (unsigned long long)ids[i]) != 0) {
            free(sql);
            return -1;
        }
    }
    if (append_sql(sql, capacity, &used, ")") != 0) {
        free(sql);
        return -1;
    }
    i = db_run(sql, NULL, 0, NULL);
    free(sql);
    return i;
}

/* 记录一条群事件 */
static int group_add_event(uint64_t gid, uint8_t event, uint64_t op,
                           uint64_t target, uint64_t event_ms)
{
    db_param_t params[5];
    params[0] = param_u64(gid);
    params[1] = param_u8(event);
    params[2] = op ? param_u64(op) : param_null();
    params[3] = target ? param_u64(target) : param_null();
    params[4] = param_u64(event_ms);
    return db_run("INSERT INTO v2_group_event(group_id,event_type,operator_uid,target_uid,event_ms)"
                  " VALUES(?,?,?,?,?)", params, 5, NULL);
}

/* 按成员表重算并更新群的成员数 */
static int group_update_count(uint64_t gid)
{
    db_param_t params[2];
    db_exec_info_t info;
    params[0] = param_u64(gid);
    params[1] = param_u64(gid);
    if (db_run("UPDATE v2_group SET member_count="
               "(SELECT COUNT(*) FROM v2_group_member WHERE group_id=?)"
               " WHERE group_id=? AND deleted=0", params, 2, &info) != 0) return -1;
    return info.affected_rows > 0 ? 0 : -1;
}

/* 检查待通知 ID 数组容量是否够用 */
static int notify_capacity_ok(const uint64_t *notify, int notify_cap, int count)
{
    if (notify_cap < 0 || count < 0 || notify_cap < count) return 0;
    if (count > 0 && !notify) return 0;
    return 1;
}

/* 把待通知的 ID 列表拷贝到输出数组 */
static void notify_copy(uint64_t *notify, const uint64_t *ids, int count)
{
    if (notify && ids && count > 0) memcpy(notify, ids, (size_t)count * sizeof(*notify));
}

/* 建群：校验成员是群主好友后写入群与成员 */
int store_group_create(const char *name, uint64_t owner,
                       const uint64_t *members, int member_count,
                       uint64_t *out_gid, uint64_t *notify, int notify_cap,
                       int *notify_count)
{
    uint64_t ids[CCP_MAX_GROUP_SIZE];
    int total = 1;
    int i;
    int j;
    int rc;
    uint64_t created;
    uint64_t gid;
    db_param_t params[5];
    db_exec_info_t info;
    if (notify_count) *notify_count = 0;
    if (!name || strlen(name) > 64 || owner == 0 || member_count < 0 ||
        (member_count > 0 && !members) || notify_cap < 0) return -1;
    ids[0] = owner;
    for (i = 0; i < member_count; ++i) {
        for (j = 0; j < total; ++j) {
            if (ids[j] == members[i]) break;
        }
        if (j < total) continue;
        if (total >= CCP_MAX_GROUP_SIZE) return STORE_INVALID_MEMBER;
        ids[total++] = members[i];
    }
    if (db_begin() != 0) return -1;
    rc = users_exist(ids, total);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_INVALID_MEMBER;
    }
    /* ids[0] 是群主自己，其余初始成员必须是群主好友 */
    rc = friend_subset_exists(owner, ids + 1, total - 1);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FRIEND;
    }
    if (!notify_capacity_ok(notify, notify_cap, total)) {
        db_rollback();
        return -1;
    }
    created = now_ms();
    params[0] = param_str(name);
    params[1] = param_u64(owner);
    params[2] = param_u32(0);
    params[3] = param_u8(0);
    params[4] = param_u64(created);
    if (db_run("INSERT INTO v2_group(group_name,owner_uid,member_count,deleted,created_ms)"
               " VALUES(?,?,?,?,?)", params, 5, &info) != 0 || info.insert_id == 0) {
        db_rollback();
        return -1;
    }
    gid = (uint64_t)info.insert_id;
    if (group_insert_members(gid, ids, total, owner, created) != 0 ||
        group_update_count(gid) != 0 ||
        group_add_event(gid, GE_JOIN, owner, owner, created) != 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    if (out_gid) *out_gid = gid;
    notify_copy(notify, ids, total);
    if (notify_count) *notify_count = total;
    return 0;
}

/* 群改名(需管理员权限) */
int store_group_rename(uint64_t gid, uint64_t op, const char *name,
                       uint64_t *notify, int notify_cap, int *notify_count)
{
    uint64_t ids[CCP_MAX_GROUP_SIZE];
    group_rec_t g;
    db_param_t params[2];
    db_exec_info_t info;
    int count = 0;
    int permission;
    int rc;
    if (notify_count) *notify_count = 0;
    if (!name || strlen(name) > 64 || gid == 0 || op == 0 || notify_cap < 0) return -1;
    if (db_begin() != 0) return -1;
    rc = group_lock_active(gid, &g);
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    permission = group_has_permission(&g, op);
    if (permission < 0) {
        db_rollback();
        return -1;
    }
    if (!permission) {
        db_rollback();
        return STORE_NO_PERMISSION;
    }
    if (group_load_members(gid, ids, CCP_MAX_GROUP_SIZE, &count) != 0 ||
        !notify_capacity_ok(notify, notify_cap, count)) {
        db_rollback();
        return -1;
    }
    params[0] = param_str(name);
    params[1] = param_u64(gid);
    if (db_run("UPDATE v2_group SET group_name=? WHERE group_id=? AND deleted=0",
               params, 2, &info) != 0 || info.affected_rows == 0 ||
        group_add_event(gid, GE_RENAME, op, 0, now_ms()) != 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    notify_copy(notify, ids, count);
    if (notify_count) *notify_count = count;
    return 0;
}

/* 解散群(需权限，清空成员并标记已解散) */
int store_group_disband(uint64_t gid, uint64_t op,
                        uint64_t *notify, int notify_cap, int *notify_count)
{
    uint64_t ids[CCP_MAX_GROUP_SIZE];
    group_rec_t g;
    db_param_t params[1];
    db_exec_info_t info;
    int count = 0;
    int permission;
    int rc;
    if (notify_count) *notify_count = 0;
    if (gid == 0 || op == 0 || notify_cap < 0) return -1;
    if (db_begin() != 0) return -1;
    rc = group_lock_active(gid, &g);
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    permission = group_has_permission(&g, op);
    if (permission < 0) {
        db_rollback();
        return -1;
    }
    if (!permission) {
        db_rollback();
        return STORE_NO_PERMISSION;
    }
    if (group_load_members(gid, ids, CCP_MAX_GROUP_SIZE, &count) != 0 ||
        !notify_capacity_ok(notify, notify_cap, count)) {
        db_rollback();
        return -1;
    }
    if (group_add_event(gid, GE_DISBAND, op, 0, now_ms()) != 0 ||
        group_delete_members(gid, ids, count) != 0 || group_update_count(gid) != 0) {
        db_rollback();
        return -1;
    }
    params[0] = param_u64(gid);
    if (db_run("UPDATE v2_group SET deleted=1 WHERE group_id=? AND deleted=0",
               params, 1, &info) != 0 || info.affected_rows == 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    notify_copy(notify, ids, count);
    if (notify_count) *notify_count = count;
    return 0;
}

/* ---------------- 群组邀请（创建 / 待处理 / 接受 / 拒绝） ---------------- */

/* 配置查询群邀请时结果列到 group_invite_t 的映射 */
static int group_invite_cols(group_invite_t *r, db_result_col_t *cols)
{
    cols[0] = RES_U64(&r->invite_id);
    cols[1] = RES_U64(&r->group_id);
    cols[2] = RES_U64(&r->from_uid);
    cols[3] = RES_U64(&r->to_uid);
    cols[4] = RES_STR(&r->verify_msg);
    cols[5] = RES_U8(&r->state);
    cols[6] = RES_U64(&r->created_ms);
    return 7;
}

/* 查出 gid 下 to_uid IN (ids) 的未处理邀请，整行回填 arr。
 * 结果条数不会超过 ids 的个数，调用方保证 cap >= count 即可直接写入。 */
static int group_invite_select_pending(uint64_t gid, const uint64_t *ids, int count,
                                       group_invite_t *arr, int cap, int for_update)
{
    size_t capacity;
    size_t used = 0;
    char *sql;
    db_param_t params[1];
    db_result_col_t cols[7];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    group_invite_t row;
    int n = 0;
    int rc;
    int i;
    if (gid == 0 || count < 0 || (count > 0 && !ids) || count > cap ||
        (count > 0 && !arr)) return -1;
    if (count == 0) return 0;
    capacity = (size_t)count * 24 + 256;
    sql = (char *)malloc(capacity);
    if (!sql) return -1;
    if (append_sql(sql, capacity, &used,
                   "SELECT invite_id,group_id,from_uid,to_uid,verify_msg,state,created_ms"
                   " FROM v2_group_invite WHERE group_id=? AND state=0 AND to_uid IN (") != 0) {
        free(sql);
        return -1;
    }
    for (i = 0; i < count; ++i) {
        if (append_sql(sql, capacity, &used, "%s%llu", i ? "," : "",
                       (unsigned long long)ids[i]) != 0) {
            free(sql);
            return -1;
        }
    }
    if (append_sql(sql, capacity, &used, for_update ? ") FOR UPDATE" : ")") != 0) {
        free(sql);
        return -1;
    }
    params[0] = param_u64(gid);
    group_invite_cols(&row, cols);
    stmt = db_query(sql, params, 1, cols, 7, &binding);
    free(sql);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = row;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 批量插入待处理的入群邀请 */
static int group_invite_insert_many(uint64_t gid, uint64_t from, const uint64_t *ids,
                                    int count, const char *verify, uint64_t created_ms)
{
    /* 第五轮修复：旧实现把外部文本 verify_msg 以 '%s' 直接拼进一条多值 INSERT。
       邀请语是用户输入，只要含一个单引号就会破坏 SQL 语法，使本批邀请整体
       失败并回滚整个事务；未转义的外部文本同时构成 SQL 注入面。
       gid、from_uid、to_uid 与 created_ms 都由服务端自己生成，是纯数字，
       拼接本身安全；offline_insert_rows 的批量插入也只有数字，保持原样。
       这里没有改成“一条语句多组占位符”：DB_MAX_PARAMS=24，而名单上限
       CCP_MAX_GROUP_SIZE=512，占位符数量装不下，所以逐行绑定同一条语句。
       state=0 仍是字面量，它是协议规定的待处理初值，不是外部输入。
       调用方 store_group_invite_create 已开启事务并统一回滚，因此逐行执行
       与批量插入的原子性相同，代价是 n 次网络往返，而邀请名单实际很短。
       param_str 已把 NULL 视作空串，原来的 if (!verify) verify = "" 以及
       按 count 计算拼接缓冲区长度并防溢出的分支随拼接一起去掉。 */
    const char *sql =
        "INSERT INTO v2_group_invite"
        "(group_id,from_uid,to_uid,verify_msg,state,created_ms)"
        " VALUES(?,?,?,?,0,?)";
    db_param_t params[5];
    int i;
    int rc;
    if (gid == 0 || from == 0 || count < 0 || (count > 0 && !ids)) return -1;
    if (count == 0) return 0;
    params[0] = param_u64(gid);
    params[1] = param_u64(from);
    params[3] = param_str(verify);
    params[4] = param_u64(created_ms);
    for (i = 0; i < count; ++i) {
        params[2] = param_u64(ids[i]);
        rc = db_run(sql, params, 5, NULL);
        if (rc != 0) return rc;
    }
    return 0;
}

/* 被踢的人不能再凭尚未处理的邀请自己回群 */
static int group_invite_cancel(uint64_t gid, const uint64_t *ids, int count)
{
    size_t capacity;
    size_t used = 0;
    char *sql;
    db_param_t params[1];
    int i;
    int rc;
    if (gid == 0 || count < 0 || (count > 0 && !ids)) return -1;
    if (count == 0) return 0;
    capacity = (size_t)count * 24 + 192;
    sql = (char *)malloc(capacity);
    if (!sql) return -1;
    if (append_sql(sql, capacity, &used,
                   "DELETE FROM v2_group_invite WHERE group_id=? AND state=0"
                   " AND to_uid IN (") != 0) {
        free(sql);
        return -1;
    }
    for (i = 0; i < count; ++i) {
        if (append_sql(sql, capacity, &used, "%s%llu", i ? "," : "",
                       (unsigned long long)ids[i]) != 0) {
            free(sql);
            return -1;
        }
    }
    if (append_sql(sql, capacity, &used, ")") != 0) {
        free(sql);
        return -1;
    }
    params[0] = param_u64(gid);
    rc = db_run(sql, params, 1, NULL);
    free(sql);
    return rc;
}

/* 把邀请状态从待处理改为指定状态 */
static int group_invite_mark(uint64_t invite_id, uint8_t state)
{
    db_param_t params[2];
    db_exec_info_t info;
    params[0] = param_u8(state);
    params[1] = param_u64(invite_id);
    if (db_run("UPDATE v2_group_invite SET state=? WHERE invite_id=? AND state=0",
               params, 2, &info) != 0) return -1;
    return info.affected_rows == 1 ? 0 : 1;
}

/* 创建入群邀请(只给不在群且是群主好友的人) */
int store_group_invite_create(uint64_t gid, uint64_t op, const uint64_t *members,
                              int member_count, const char *verify,
                              group_invite_t *out, int out_cap, int *out_count)
{
    uint64_t invited[CCP_MAX_GROUP_SIZE];
    uint64_t current[CCP_MAX_GROUP_SIZE];
    uint64_t need[CCP_MAX_GROUP_SIZE];
    uint64_t fresh[CCP_MAX_GROUP_SIZE];
    group_rec_t g;
    user_rec_t from;
    char message[129];
    int invited_count;
    int current_count = 0;
    int need_count = 0;
    int known_count;
    int fresh_count = 0;
    int permission;
    int rc;
    int i;
    int j;
    uint64_t created;
    if (out_count) *out_count = 0;
    if (gid == 0 || op == 0 || member_count < 0 || (member_count > 0 && !members) ||
        out_cap < 1 || !out) return -1;
    if (verify && strlen(verify) > 128) return -1;
    str_copy(message, sizeof(message), verify ? verify : "");
    invited_count = dedup_ids(members, member_count, invited, CCP_MAX_GROUP_SIZE);
    if (invited_count < 0) return STORE_INVALID_MEMBER;
    if (db_begin() != 0) return -1;
    rc = group_lock_active(gid, &g);
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    permission = group_has_permission(&g, op);
    if (permission < 0) {
        db_rollback();
        return -1;
    }
    if (!permission) {
        db_rollback();
        return STORE_NO_PERMISSION;
    }
    if (group_load_members(gid, current, CCP_MAX_GROUP_SIZE, &current_count) != 0) {
        db_rollback();
        return -1;
    }
    /* 已在群内的人（含群主自己）不再产生邀请，只留下真正需要征求本人同意的 */
    for (i = 0; i < invited_count; ++i) {
        for (j = 0; j < current_count; ++j) {
            if (current[j] == invited[i]) break;
        }
        if (j < current_count) continue;
        if (need_count >= CCP_MAX_GROUP_SIZE) {
            db_rollback();
            return STORE_INVALID_MEMBER;
        }
        need[need_count++] = invited[i];
    }
    if (need_count == 0) {
        db_rollback();
        return 1;
    }
    if (out_cap < need_count) {
        db_rollback();
        return -1;
    }
    if (current_count + need_count > CCP_MAX_GROUP_SIZE) {
        db_rollback();
        return STORE_INVALID_MEMBER;
    }
    rc = users_exist(need, need_count);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_INVALID_MEMBER;
    }
    /* 入群资格：必须先是群主的好友 */
    rc = friend_subset_exists(g.owner_uid, need, need_count);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FRIEND;
    }
    if (store_user_by_id(op, &from) != 1) {
        db_rollback();
        return STORE_INVALID_MEMBER;
    }
    known_count = group_invite_select_pending(gid, need, need_count, out, out_cap, 1);
    if (known_count < 0) {
        db_rollback();
        return -1;
    }
    for (i = 0; i < need_count; ++i) {
        for (j = 0; j < known_count; ++j) {
            if (out[j].to_uid == need[i]) break;
        }
        if (j < known_count) continue;
        fresh[fresh_count++] = need[i];
    }
    created = now_ms();
    if (fresh_count > 0 &&
        group_invite_insert_many(gid, op, fresh, fresh_count, message, created) != 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    /* 邀请号在事务外统一回读，避免假设自增 ID 连续 */
    rc = group_invite_select_pending(gid, need, need_count, out, out_cap, 0);
    if (rc != need_count) return -1;
    for (i = 0; i < rc; ++i) {
        str_copy(out[i].group_name, sizeof(out[i].group_name), g.name);
        str_copy(out[i].from_account, sizeof(out[i].from_account), from.account);
        str_copy(out[i].from_nickname, sizeof(out[i].from_nickname), from.nickname);
    }
    if (out_count) *out_count = rc;
    return 0;
}

/* 查询某用户收到的待处理入群邀请 */
int store_group_invite_pending(uint64_t uid, group_invite_t *arr, int cap)
{
    group_invite_t row;
    db_param_t params[2];
    db_result_col_t cols[10];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (uid == 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    memset(&row, 0, sizeof(row));
    group_invite_cols(&row, cols);
    cols[7] = RES_STR(&row.group_name);
    cols[8] = RES_STR(&row.from_account);
    cols[9] = RES_STR(&row.from_nickname);
    params[0] = param_u64(uid);
    params[1] = param_u64((uint64_t)cap);
    stmt = db_query("SELECT i.invite_id,i.group_id,i.from_uid,i.to_uid,i.verify_msg,"
                    "i.state,i.created_ms,g.group_name,u.account,u.nickname"
                    " FROM v2_group_invite i"
                    " JOIN v2_group g ON g.group_id=i.group_id AND g.deleted=0"
                    " JOIN v2_user u ON u.user_id=i.from_uid"
                    " WHERE i.to_uid=? AND i.state=0 ORDER BY i.invite_id LIMIT ?",
                    params, 2, cols, 10, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = row;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 同意入群邀请：入群并更新成员数 */
int store_group_invite_accept(uint64_t invite_id, uint64_t uid, group_invite_t *out,
                              uint64_t *notify, int notify_cap, int *notify_count)
{
    group_invite_t rec;
    uint64_t ids[CCP_MAX_GROUP_SIZE];
    uint64_t joined[1];
    group_rec_t g;
    db_param_t params[1];
    db_result_col_t cols[6];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int current_count = 0;
    int total;
    int rc;
    int i;
    if (notify_count) *notify_count = 0;
    if (invite_id == 0 || uid == 0 || notify_cap < 0) return -1;
    if (db_begin() != 0) return -1;
    params[0] = param_u64(invite_id);
    memset(&rec, 0, sizeof(rec));
    rec.invite_id = invite_id;
    cols[0] = RES_U64(&rec.group_id);
    cols[1] = RES_U64(&rec.from_uid);
    cols[2] = RES_U64(&rec.to_uid);
    cols[3] = RES_STR(&rec.verify_msg);
    cols[4] = RES_U8(&rec.state);
    cols[5] = RES_U64(&rec.created_ms);
    stmt = db_query("SELECT group_id,from_uid,to_uid,verify_msg,state,created_ms"
                    " FROM v2_group_invite WHERE invite_id=? FOR UPDATE",
                    params, 1, cols, 6, &binding);
    if (!stmt) {
        db_rollback();
        return -1;
    }
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (rec.to_uid != uid) {
        db_rollback();
        return STORE_NO_PERMISSION;
    }
    rc = group_lock_active(rec.group_id, &g);
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (group_load_members(rec.group_id, ids, CCP_MAX_GROUP_SIZE, &current_count) != 0) {
        db_rollback();
        return -1;
    }
    for (i = 0; i < current_count; ++i) {
        if (ids[i] == uid) break;
    }
    if (rec.state != 0 || i < current_count) {
        if (rec.state == 0 && group_invite_mark(invite_id, 1) != 0) {
            db_rollback();
            return -1;
        }
        if (db_commit() != 0) {
            db_rollback();
            return -1;
        }
        rec.state = 1;
        str_copy(rec.group_name, sizeof(rec.group_name), g.name);
        if (out) *out = rec;
        return 1;
    }
    if (current_count + 1 > CCP_MAX_GROUP_SIZE) {
        db_rollback();
        return STORE_INVALID_MEMBER;
    }
    if (notify_cap < current_count + 1) {
        db_rollback();
        return -1;
    }
    joined[0] = uid;
    rc = users_exist(joined, 1);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_INVALID_MEMBER;
    }
    /* 同意时再校验一次：邀请挂起期间可能已被群主删除好友 */
    rc = friend_subset_exists(g.owner_uid, joined, 1);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FRIEND;
    }
    if (group_invite_mark(invite_id, 1) != 0) {
        db_rollback();
        return -1;
    }
    if (group_insert_members(rec.group_id, joined, 1, 0, now_ms()) != 0 ||
        group_update_count(rec.group_id) != 0 ||
        group_add_event(rec.group_id, GE_JOIN, rec.from_uid, uid, now_ms()) != 0) {
        db_rollback();
        return -1;
    }
    memcpy(notify, ids, (size_t)current_count * sizeof(*notify));
    notify[current_count] = uid;
    total = current_count + 1;
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    rec.state = 1;
    str_copy(rec.group_name, sizeof(rec.group_name), g.name);
    if (out) *out = rec;
    if (notify_count) *notify_count = total;
    return 0;
}

/* 拒绝入群邀请 */
int store_group_invite_reject(uint64_t invite_id, uint64_t uid, group_invite_t *out)
{
    group_invite_t rec;
    db_param_t params[1];
    db_result_col_t cols[5];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (invite_id == 0 || uid == 0) return -1;
    if (db_begin() != 0) return -1;
    params[0] = param_u64(invite_id);
    memset(&rec, 0, sizeof(rec));
    rec.invite_id = invite_id;
    cols[0] = RES_U64(&rec.group_id);
    cols[1] = RES_U64(&rec.from_uid);
    cols[2] = RES_U64(&rec.to_uid);
    cols[3] = RES_U8(&rec.state);
    cols[4] = RES_U64(&rec.created_ms);
    stmt = db_query("SELECT group_id,from_uid,to_uid,state,created_ms"
                    " FROM v2_group_invite WHERE invite_id=? FOR UPDATE",
                    params, 1, cols, 5, &binding);
    if (!stmt) {
        db_rollback();
        return -1;
    }
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (rec.to_uid != uid) {
        db_rollback();
        return STORE_NO_PERMISSION;
    }
    if (rec.state != 0) {
        db_rollback();
        return 1;
    }
    if (group_invite_mark(invite_id, 2) != 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    rec.state = 2;
    if (out) *out = rec;
    return 0;
}

/* ---------------- 群成员管理（踢人 / 退群 / 角色与成员查询） ---------------- */

/* 踢人(需权限，删成员并取消其未处理邀请) */
int store_group_kick(uint64_t gid, uint64_t op,
                     const uint64_t *targets, int target_count,
                     uint64_t *notify, int notify_cap, int *notify_count)
{
    uint64_t unique_targets[CCP_MAX_GROUP_SIZE];
    uint64_t current[CCP_MAX_GROUP_SIZE];
    uint64_t ids[CCP_MAX_GROUP_SIZE];
    group_rec_t g;
    int unique_count;
    int current_count = 0;
    int remaining = 0;
    int permission;
    int rc;
    int i;
    int j;
    int k;
    if (notify_count) *notify_count = 0;
    if (gid == 0 || op == 0 || target_count < 0 || (target_count > 0 && !targets) ||
        notify_cap < 0) return -1;
    unique_count = dedup_ids(targets, target_count, unique_targets, CCP_MAX_GROUP_SIZE);
    if (unique_count < 0) return STORE_INVALID_MEMBER;
    if (db_begin() != 0) return -1;
    rc = group_lock_active(gid, &g);
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    permission = group_has_permission(&g, op);
    if (permission < 0) {
        db_rollback();
        return -1;
    }
    if (!permission) {
        db_rollback();
        return STORE_NO_PERMISSION;
    }
    if (group_load_members(gid, current, CCP_MAX_GROUP_SIZE, &current_count) != 0) {
        db_rollback();
        return -1;
    }
    for (i = 0; i < unique_count; ++i) {
        if (unique_targets[i] == g.owner_uid) {
            db_rollback();
            return STORE_INVALID_MEMBER;
        }
        for (j = 0; j < current_count; ++j) {
            if (current[j] == unique_targets[i]) break;
        }
        if (j == current_count) {
            db_rollback();
            return STORE_INVALID_MEMBER;
        }
    }
    for (i = 0; i < current_count; ++i) {
        for (j = 0; j < unique_count; ++j) {
            if (current[i] == unique_targets[j]) break;
        }
        if (j == unique_count) ids[remaining++] = current[i];
    }
    if (!notify_capacity_ok(notify, notify_cap, remaining)) {
        db_rollback();
        return -1;
    }
    for (i = 0; i < unique_count; ++i) {
        if (group_add_event(gid, GE_KICK, op, unique_targets[i], now_ms()) != 0) {
            db_rollback();
            return -1;
        }
    }
    k = group_delete_members(gid, unique_targets, unique_count);
    if (k != 0 || group_invite_cancel(gid, unique_targets, unique_count) != 0 ||
        group_update_count(gid) != 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    notify_copy(notify, ids, remaining);
    if (notify_count) *notify_count = remaining;
    return 0;
}

/* 退出群(群主不能退) */
int store_group_leave(uint64_t gid, uint64_t uid,
                      uint64_t *notify, int notify_cap, int *notify_count)
{
    uint64_t current[CCP_MAX_GROUP_SIZE];
    uint64_t ids[CCP_MAX_GROUP_SIZE];
    uint64_t target[1];
    group_rec_t g;
    int current_count = 0;
    int remaining = 0;
    int rc;
    int i;
    int found = 0;
    if (notify_count) *notify_count = 0;
    if (gid == 0 || uid == 0 || notify_cap < 0) return -1;
    if (db_begin() != 0) return -1;
    rc = group_lock_active(gid, &g);
    if (rc == 0) {
        db_rollback();
        return STORE_NOT_FOUND;
    }
    if (rc < 0) {
        db_rollback();
        return -1;
    }
    if (uid == g.owner_uid) {
        db_rollback();
        return STORE_NO_PERMISSION;
    }
    if (group_load_members(gid, current, CCP_MAX_GROUP_SIZE, &current_count) != 0) {
        db_rollback();
        return -1;
    }
    for (i = 0; i < current_count; ++i) {
        if (current[i] == uid) {
            found = 1;
            continue;
        }
        ids[remaining++] = current[i];
    }
    if (!found) {
        db_rollback();
        return STORE_INVALID_MEMBER;
    }
    if (!notify_capacity_ok(notify, notify_cap, remaining)) {
        db_rollback();
        return -1;
    }
    target[0] = uid;
    if (group_add_event(gid, GE_LEAVE, uid, uid, now_ms()) != 0 ||
        group_delete_members(gid, target, 1) != 0 || group_update_count(gid) != 0) {
        db_rollback();
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        return -1;
    }
    notify_copy(notify, ids, remaining);
    if (notify_count) *notify_count = remaining;
    return 0;
}

/* 按 ID 查询未解散的群信息 */
int store_group_get(uint64_t gid, group_rec_t *out)
{
    group_rec_t temporary;
    group_rec_t *g = out ? out : &temporary;
    unsigned long member_count = 0;
    uint8_t deleted = 0;
    db_param_t params[1];
    db_result_col_t cols[6];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (gid == 0) return 0;
    memset(g, 0, sizeof(*g));
    params[0] = param_u64(gid);
    group_result_cols(g, &member_count, &deleted, cols);
    stmt = db_query("SELECT group_id,group_name,owner_uid,member_count,deleted,created_ms"
                    " FROM v2_group WHERE group_id=? AND deleted=0 LIMIT 1",
                    params, 1, cols, 6, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc == 1) {
        g->member_count = (uint32_t)member_count;
        g->deleted = (int)deleted;
    }
    return rc;
}

/* 查询某人在群内的角色 */
int store_group_member_role(uint64_t gid, uint64_t uid)
{
    uint8_t role = 0;
    db_param_t params[2];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (gid == 0 || uid == 0) return -1;
    params[0] = param_u64(gid);
    params[1] = param_u64(uid);
    cols[0] = RES_U8(&role);
    stmt = db_query("SELECT m.role FROM v2_group_member m JOIN v2_group g"
                    " ON g.group_id=m.group_id WHERE m.group_id=? AND m.user_id=?"
                    " AND g.deleted=0 LIMIT 1", params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    return rc == 1 ? (int)role : -1;
}

/* 查询群成员 ID 列表 */
int store_group_members(uint64_t gid, uint64_t *arr, int cap)
{
    uint64_t uid = 0;
    db_param_t params[2];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (gid == 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    params[0] = param_u64(gid);
    params[1] = param_u64((uint64_t)cap);
    cols[0] = RES_U64(&uid);
    stmt = db_query("SELECT m.user_id FROM v2_group_member m JOIN v2_group g"
                    " ON g.group_id=m.group_id WHERE m.group_id=? AND g.deleted=0"
                    " ORDER BY m.user_id LIMIT ?", params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = uid;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 查询某用户加入的所有群 */
int store_group_list_of(uint64_t uid, group_rec_t *arr, int cap)
{
    group_rec_t row;
    unsigned long member_count = 0;
    uint8_t deleted = 0;
    db_param_t params[2];
    db_result_col_t cols[6];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (uid == 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    params[0] = param_u64(uid);
    params[1] = param_u64((uint64_t)cap);
    memset(&row, 0, sizeof(row));
    group_result_cols(&row, &member_count, &deleted, cols);
    stmt = db_query("SELECT g.group_id,g.group_name,g.owner_uid,g.member_count,g.deleted,"
                    "g.created_ms FROM v2_group_member m JOIN v2_group g"
                    " ON g.group_id=m.group_id WHERE m.user_id=? AND g.deleted=0"
                    " ORDER BY g.group_id LIMIT ?", params, 2, cols, 6, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) {
        row.member_count = (uint32_t)member_count;
        row.deleted = (int)deleted;
        arr[n++] = row;
    }
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* ---------------- 聊天消息（投递 / 幂等 / 读取） ---------------- */

/* 配置查询消息时结果列到 chat_msg_t 的映射 */
static int message_result_cols(chat_msg_t *m, db_result_col_t *cols)
{
    cols[0] = RES_U64(&m->msg_id);
    cols[1] = RES_U8(&m->conv_type);
    cols[2] = RES_U64(&m->conv_id);
    cols[3] = RES_U64(&m->from_uid);
    cols[4] = RES_U8(&m->msg_type);
    cols[5] = RES_BLOB(&m->content);
    cols[6] = RES_U64(&m->client_msg_no);
    cols[7] = RES_U64(&m->send_ms);
    return 8;
}

/* 按(发送者,客户端序号)查消息 ID(幂等用) */
int store_msg_by_client_no(uint64_t from, uint64_t client_msg_no, uint64_t *out_msg_id)
{
    unsigned long long msg_id = 0;
    db_param_t params[2];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (from == 0 || client_msg_no == 0) return 0;
    params[0] = param_u64(from);
    params[1] = param_u64(client_msg_no);
    cols[0] = RES_U64(&msg_id);
    stmt = db_query("SELECT msg_id FROM v2_message WHERE from_uid=? AND client_msg_no=?"
                    " LIMIT 1", params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc == 1 && out_msg_id) *out_msg_id = (uint64_t)msg_id;
    return rc;
}

/* 批量插入离线消息记录 */
static int offline_insert_rows(const uint64_t *recipients, int count,
                               uint64_t msg_id, uint64_t expire_ms)
{
    size_t capacity;
    size_t used = 0;
    char *sql;
    int i;
    if (count < 0 || (count > 0 && !recipients)) return -1;
    if (count == 0) return 0;
    if ((size_t)count > (SIZE_MAX - 128) / 96) return -1;
    capacity = (size_t)count * 96 + 128;
    sql = (char *)malloc(capacity);
    if (!sql) return -1;
    if (append_sql(sql, capacity, &used,
                   "INSERT INTO v2_offline(user_id,msg_id,expire_ms) VALUES ") != 0) {
        free(sql);
        return -1;
    }
    for (i = 0; i < count; ++i) {
        if (append_sql(sql, capacity, &used, "%s(%llu,%llu,%llu)", i ? "," : "",
                       (unsigned long long)recipients[i], (unsigned long long)msg_id,
                       (unsigned long long)expire_ms) != 0) {
            free(sql);
            return -1;
        }
    }
    i = db_run(sql, NULL, 0, NULL);
    free(sql);
    return i;
}

/* 幂等命中判断：内容相同则复用已有消息号 */
static int idem_hit(chat_msg_t *m, uint64_t msg_id)
{
    chat_msg_t stored;
    int rc = store_msg_get(msg_id, &stored);
    if (rc < 0) return -1;
    if (rc == 1 && stored.conv_type == m->conv_type && stored.conv_id == m->conv_id &&
        stored.from_uid == m->from_uid && stored.msg_type == m->msg_type &&
        stored.content_len == m->content_len &&
        memcmp(stored.content, m->content, m->content_len) == 0) {
        m->msg_id = msg_id;
        return 1;
    }
    return STORE_IDEM_CONFLICT;
}

/* 投递消息：写消息并给收件人写离线队列 */
int store_msg_deliver(chat_msg_t *m, const uint64_t *recipients, int recipient_count)
{
    uint64_t *unique = NULL;
    uint64_t existing = 0;
    uint64_t send_ms;
    uint64_t expire_base;
    uint64_t expire_ms;
    uint64_t msg_id;
    int unique_count;
    int found;
    int rc;
    db_param_t params[7];
    db_exec_info_t info;
    if (!m || m->client_msg_no == 0) return -1;
    if (m->content_len > MAX_CONTENT || m->from_uid == 0 ||
        (m->conv_type != CT_P2P && m->conv_type != CT_GROUP) ||
        (m->msg_type < MT_TEXT || m->msg_type > MT_IMAGE_REF) ||
        recipient_count < 0 || (recipient_count > 0 && !recipients)) return -1;
    found = store_msg_by_client_no(m->from_uid, m->client_msg_no, &existing);
    if (found < 0) return -1;
    if (found == 1) return idem_hit(m, existing);
    if (recipient_count > 0) {
        if ((size_t)recipient_count > SIZE_MAX / sizeof(*unique)) return -1;
        unique = (uint64_t *)malloc((size_t)recipient_count * sizeof(*unique));
        if (!unique) return -1;
    }
    unique_count = dedup_ids(recipients, recipient_count, unique,
                             recipient_count > 0 ? recipient_count : 0);
    if (unique_count < 0) {
        free(unique);
        return -1;
    }
    if (db_begin() != 0) {
        free(unique);
        return -1;
    }
    found = store_msg_by_client_no(m->from_uid, m->client_msg_no, &existing);
    if (found < 0) {
        db_rollback();
        free(unique);
        return -1;
    }
    if (found == 1) {
        db_rollback();
        free(unique);
        return idem_hit(m, existing);
    }
    rc = users_exist(unique, unique_count);
    if (rc < 0) {
        db_rollback();
        free(unique);
        return -1;
    }
    if (rc == 0) {
        db_rollback();
        free(unique);
        return STORE_INVALID_MEMBER;
    }
    send_ms = m->send_ms ? m->send_ms : now_ms();
    expire_base = now_ms();
    if (expire_base > UINT64_MAX - OFFLINE_RETENTION_MS) {
        db_rollback();
        free(unique);
        return -1;
    }
    expire_ms = expire_base + OFFLINE_RETENTION_MS;
    params[0] = param_u8(m->conv_type);
    params[1] = param_u64(m->conv_id);
    params[2] = param_u64(m->from_uid);
    params[3] = param_u8(m->msg_type);
    params[4] = param_blob(m->content, m->content_len);
    params[5] = param_u64(m->client_msg_no);
    params[6] = param_u64(send_ms);
    rc = db_run("INSERT INTO v2_message(conv_type,conv_id,from_uid,msg_type,content,"
                "client_msg_no,send_ms) VALUES(?,?,?,?,?,?,?)", params, 7, &info);
    if (rc != 0 && info.error_number == ER_DUP_ENTRY) {
        db_rollback();
        free(unique);
        found = store_msg_by_client_no(m->from_uid, m->client_msg_no, &existing);
        if (found < 0) return -1;
        if (found == 1) return idem_hit(m, existing);
        return -1;
    }
    if (rc != 0 || info.insert_id == 0) {
        db_rollback();
        free(unique);
        return -1;
    }
    msg_id = (uint64_t)info.insert_id;
    if (offline_insert_rows(unique, unique_count, msg_id, expire_ms) != 0) {
        db_rollback();
        free(unique);
        return -1;
    }
    if (db_commit() != 0) {
        db_rollback();
        free(unique);
        return -1;
    }
    free(unique);
    m->msg_id = msg_id;
    m->send_ms = send_ms;
    return 0;
}

/* 按消息 ID 查询消息 */
int store_msg_get(uint64_t msg_id, chat_msg_t *out)
{
    chat_msg_t temporary;
    chat_msg_t *m = out ? out : &temporary;
    db_param_t params[1];
    db_result_col_t cols[8];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (msg_id == 0) return 0;
    memset(m, 0, sizeof(*m));
    params[0] = param_u64(msg_id);
    message_result_cols(m, cols);
    stmt = db_query("SELECT msg_id,conv_type,conv_id,from_uid,msg_type,content,"
                    "client_msg_no,send_ms FROM v2_message WHERE msg_id=? LIMIT 1",
                    params, 1, cols, 8, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc == 1) m->content_len = (uint16_t)binding.lengths[5];
    return rc;
}

/* ---------------- 离线消息（拉取 / 确认 / 计数 / 过期清理） ---------------- */

/* 拉取收件人的离线消息(分页，只看未过期) */
int store_offline_fetch(uint64_t uid, uint64_t after, int limit,
                        chat_msg_t *arr, int cap, int *has_more)
{
    chat_msg_t row;
    db_param_t params[4];
    db_result_col_t cols[8];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int output_limit;
    uint64_t fetch_limit;
    int n = 0;
    int rc;
    if (has_more) *has_more = 0;
    if (uid == 0 || limit < 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    output_limit = limit > 0 && limit < cap ? limit : cap;
    fetch_limit = (uint64_t)output_limit + 1;
    params[0] = param_u64(uid);
    params[1] = param_u64(after);
    params[2] = param_u64(now_ms());
    params[3] = param_u64(fetch_limit);
    memset(&row, 0, sizeof(row));
    message_result_cols(&row, cols);
    stmt = db_query("SELECT m.msg_id,m.conv_type,m.conv_id,m.from_uid,m.msg_type,"
                    "m.content,m.client_msg_no,m.send_ms FROM v2_offline o"
                    " JOIN v2_message m ON m.msg_id=o.msg_id"
                    " WHERE o.user_id=? AND o.msg_id>? AND o.expire_ms>?"
                    " ORDER BY o.msg_id LIMIT ?",
                    params, 4, cols, 8, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) {
        row.content_len = (uint16_t)binding.lengths[5];
        if (n < output_limit) arr[n++] = row;
        else {
            if (has_more) *has_more = 1;
            break;
        }
    }
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 确认并删除某条离线消息 */
int store_offline_ack(uint64_t uid, uint64_t msg_id)
{
    db_param_t params[2];
    db_exec_info_t info;
    if (uid == 0 || msg_id == 0) return -1;
    params[0] = param_u64(uid);
    params[1] = param_u64(msg_id);
    if (db_run("DELETE FROM v2_offline WHERE user_id=? AND msg_id=?", params, 2, &info) != 0)
        return -1;
    return info.affected_rows > 0 ? 0 : STORE_NOT_FOUND;
}

/* 统计某用户未过期的离线消息数 */
int store_offline_count(uint64_t uid, uint64_t *out_count)
{
    unsigned long long count = 0;
    db_param_t params[2];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (uid == 0 || !out_count) return -1;
    *out_count = 0;
    params[0] = param_u64(uid);
    params[1] = param_u64(now_ms());
    cols[0] = RES_U64(&count);
    stmt = db_query("SELECT COUNT(*) FROM v2_offline WHERE user_id=? AND expire_ms>?",
                    params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc != 1) return -1;
    *out_count = (uint64_t)count;
    return 0;
}

/* 清理已过期的离线消息(限量) */
int store_offline_purge(uint64_t now_ms_value, int limit)
{
    db_param_t params[2];
    db_exec_info_t info;
    if (limit <= 0) return 0;
    params[0] = param_u64(now_ms_value);
    params[1] = param_u64((uint64_t)limit);
    if (db_run("DELETE FROM v2_offline WHERE expire_ms<=? ORDER BY expire_ms LIMIT ?",
               params, 2, &info) != 0)
        return -1;
    return (int)(info.affected_rows > (unsigned long long)limit
                     ? (unsigned long long)limit : info.affected_rows);
}

/* ---------------- 文件传输（单聊 / 群文件主体：创建 / 偏移 / 状态 / 清理） ---------------- */

/* 群文件的 to_uid 在库里是 NULL，而 db_fetch_row 遇到 NULL 的非字符串列会直接判失败，
 * 所以统一用 IFNULL 取 0。 */
#define FILE_COLS 14
#define FILE_COL_LIST "file_id,from_uid,IFNULL(to_uid,0) AS to_uid,conv_type,group_id," \
                      "file_name,file_size,file_digest,mode,state,upload_offset," \
                      "download_offset,storage_path,expire_ms"

/* 配置查询文件时结果列到 file_rec_t 的映射 */
static int file_result_cols(file_rec_t *f, db_result_col_t *cols)
{
    cols[0] = RES_U64(&f->file_id);
    cols[1] = RES_U64(&f->from_uid);
    cols[2] = RES_U64(&f->to_uid);
    cols[3] = RES_U8(&f->conv_type);
    cols[4] = RES_U64(&f->group_id);
    cols[5] = RES_STR(&f->name);
    cols[6] = RES_U64(&f->size);
    cols[7] = RES_BLOB(&f->digest);
    cols[8] = RES_U8(&f->mode);
    cols[9] = RES_U8(&f->state);
    cols[10] = RES_U64(&f->upload_offset);
    cols[11] = RES_U64(&f->download_offset);
    cols[12] = RES_STR(&f->path);
    cols[13] = RES_U64(&f->expire_ms);
    return FILE_COLS;
}

/* 创建一条文件传输记录 */
int store_file_create(file_rec_t *f)
{
    const char *path = f ? f->path : NULL;
    uint64_t created;
    uint64_t expire;
    db_param_t params[14];
    db_exec_info_t info;
    int group_file;
    if (!f || f->from_uid == 0 ||
        strlen(f->name) > 255 || strlen(path) > 512 ||
        f->size > CCP_MAX_FILE_SIZE || f->upload_offset > f->size ||
        f->download_offset > f->size || f->state > FS_ABORTED ||
        (f->mode != FM_RELAY)) return -1;
    /* 单聊必须有接收方且不能是自己；群文件没有单一接收方，to_uid 落库为 NULL */
    group_file = f->conv_type == CT_GROUP;
    if (group_file) {
        if (f->group_id == 0 || f->to_uid != 0) return -1;
    } else if (f->conv_type != CT_P2P || f->to_uid == 0 || f->to_uid == f->from_uid ||
               f->group_id != 0) {
        return -1;
    }
    created = now_ms();
    expire = f->expire_ms ? f->expire_ms : created;
    if (!f->expire_ms) {
        if (created > UINT64_MAX - FILE_DEFAULT_EXPIRE_MS) return -1;
        expire = created + FILE_DEFAULT_EXPIRE_MS;
    }
    params[0] = param_u64(f->from_uid);
    params[1] = group_file ? param_null() : param_u64(f->to_uid);
    params[2] = param_u8(f->conv_type);
    params[3] = param_u64(f->group_id);
    params[4] = param_str(f->name);
    params[5] = param_u64(f->size);
    params[6] = param_blob(f->digest, 32);
    params[7] = param_u8(f->mode);
    params[8] = param_u8(f->state);
    params[9] = param_u64(f->upload_offset);
    params[10] = param_u64(f->download_offset);
    params[11] = param_str(path);
    params[12] = param_u64(expire);
    params[13] = param_u64(created);
    if (db_run("INSERT INTO v2_file(from_uid,to_uid,conv_type,group_id,file_name,file_size,"
               "file_digest,mode,state,upload_offset,download_offset,storage_path,expire_ms,"
               "created_ms) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)", params, 14, &info) != 0 ||
        info.insert_id == 0) return -1;
    f->file_id = (uint64_t)info.insert_id;
    f->expire_ms = expire;
    return 0;
}

/* 按文件 ID 查询文件记录 */
int store_file_get(uint64_t fid, file_rec_t *out)
{
    file_rec_t temporary;
    file_rec_t *f = out ? out : &temporary;
    db_param_t params[1];
    db_result_col_t cols[FILE_COLS];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (fid == 0) return 0;
    memset(f, 0, sizeof(*f));
    params[0] = param_u64(fid);
    file_result_cols(f, cols);
    stmt = db_query("SELECT " FILE_COL_LIST " FROM v2_file WHERE file_id=? LIMIT 1",
                    params, 1, cols, FILE_COLS, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    return rc;
}

/* 更新上传/下载进度并把过期时间续期 */
static int file_set_offset(uint64_t fid, uint64_t offset, uint8_t state, int upload)
{
    unsigned long long size = 0;
    unsigned long long changed = 0;
    uint64_t now = now_ms();
    db_param_t select_params[1];
    db_param_t update_params[4];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    db_exec_info_t info;
    MYSQL_STMT *stmt;
    int rc;
    if (fid == 0 || state > FS_ABORTED || now > UINT64_MAX - FILE_DEFAULT_EXPIRE_MS)
        return -1;
    select_params[0] = param_u64(fid);
    cols[0] = RES_U64(&size);
    stmt = db_query("SELECT file_size FROM v2_file WHERE file_id=? LIMIT 1",
                    select_params, 1, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc != 1 || offset > size) return -1;
    update_params[0] = param_u64(offset);
    update_params[1] = param_u8(state);
    update_params[2] = param_u64(now + FILE_DEFAULT_EXPIRE_MS);
    update_params[3] = param_u64(fid);
    if (upload) {
        rc = db_run("UPDATE v2_file SET upload_offset=?,state=?,expire_ms=? WHERE file_id=?",
                    update_params, 4, &info);
    } else {
        rc = db_run("UPDATE v2_file SET download_offset=?,state=?,expire_ms=? WHERE file_id=?",
                    update_params, 4, &info);
    }
    if (rc != 0) return -1;
    changed = info.affected_rows;
    return changed > 0 ? 0 : -1;
}

/* 更新上传进度 */
int store_file_set_upload(uint64_t fid, uint64_t offset, uint8_t state)
{
    return file_set_offset(fid, offset, state, 1);
}

/* 更新下载进度 */
int store_file_set_download(uint64_t fid, uint64_t offset, uint8_t state)
{
    return file_set_offset(fid, offset, state, 0);
}

/* 只更新文件状态 */
int store_file_set_state(uint64_t fid, uint8_t state)
{
    db_param_t params[2];
    db_exec_info_t info;
    if (fid == 0 || state > FS_ABORTED) return -1;
    params[0] = param_u8(state);
    params[1] = param_u64(fid);
    if (db_run("UPDATE v2_file SET state=? WHERE file_id=?", params, 2, &info) != 0)
        return -1;
    return info.affected_rows > 0 ? 0 : -1;
}

/* 查询接收方未完成且未过期的文件 */
int store_file_pending(uint64_t uid, file_rec_t *arr, int cap)
{
    file_rec_t row;
    db_param_t params[3];
    db_result_col_t cols[FILE_COLS];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (uid == 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    params[0] = param_u64(uid);
    params[1] = param_u64(now_ms());
    params[2] = param_u64((uint64_t)cap);
    memset(&row, 0, sizeof(row));
    file_result_cols(&row, cols);
    stmt = db_query("SELECT " FILE_COL_LIST " FROM v2_file"
                    " WHERE to_uid=? AND conv_type=1 AND state IN (0,1,2) AND expire_ms>?"
                    " ORDER BY file_id LIMIT ?", params, 3, cols, FILE_COLS, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = row;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 查询发送方未完成且未过期的文件 */
int store_file_outgoing(uint64_t uid, file_rec_t *arr, int cap)
{
    file_rec_t row;
    db_param_t params[3];
    db_result_col_t cols[FILE_COLS];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (uid == 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    params[0] = param_u64(uid);
    params[1] = param_u64(now_ms());
    params[2] = param_u64((uint64_t)cap);
    memset(&row, 0, sizeof(row));
    file_result_cols(&row, cols);
    stmt = db_query("SELECT " FILE_COL_LIST " FROM v2_file"
                    " WHERE from_uid=? AND state IN (0,1,2) AND expire_ms>?"
                    " ORDER BY file_id LIMIT ?", params, 3, cols, FILE_COLS, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = row;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 查询已过期但未结束的文件 */
int store_file_expired(uint64_t now_ms_value, file_rec_t *arr, int cap)
{
    file_rec_t row;
    db_param_t params[2];
    db_result_col_t cols[FILE_COLS];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    params[0] = param_u64(now_ms_value);
    params[1] = param_u64((uint64_t)cap);
    memset(&row, 0, sizeof(row));
    file_result_cols(&row, cols);
    stmt = db_query("SELECT " FILE_COL_LIST " FROM v2_file"
                    " WHERE state IN (0,1,2) AND expire_ms<=?"
                    " ORDER BY expire_ms,file_id LIMIT ?", params, 2, cols, FILE_COLS, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = row;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 统计接收方未完成文件数 */
int store_file_pending_count(uint64_t uid, uint64_t *out_count)
{
    unsigned long long count = 0;
    db_param_t params[2];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (uid == 0 || !out_count) return -1;
    *out_count = 0;
    params[0] = param_u64(uid);
    params[1] = param_u64(now_ms());
    cols[0] = RES_U64(&count);
    stmt = db_query("SELECT COUNT(*) FROM v2_file WHERE to_uid=? AND state IN (0,1,2)"
                    " AND expire_ms>?", params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc != 1) return -1;
    *out_count = (uint64_t)count;
    return 0;
}

/* 查询已结束且过了保留期的文件记录 */
int store_file_garbage(uint64_t now_ms_value, file_rec_t *arr, int cap)
{
    file_rec_t row;
    db_param_t params[2];
    db_result_col_t cols[FILE_COLS];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    params[0] = param_u64(now_ms_value);
    params[1] = param_u64((uint64_t)cap);
    memset(&row, 0, sizeof(row));
    file_result_cols(&row, cols);
    stmt = db_query("SELECT " FILE_COL_LIST " FROM v2_file"
                    " WHERE state IN (3,4) AND expire_ms<=?"
                    " ORDER BY expire_ms,file_id LIMIT ?", params, 2, cols, FILE_COLS, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = row;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* 删除已结束的文件记录 */
int store_file_delete(uint64_t fid)
{
    db_param_t params[1];
    db_exec_info_t info;
    if (fid == 0) return -1;
    params[0] = param_u64(fid);
    if (db_run("DELETE FROM v2_file WHERE file_id=? AND state IN (3,4)",
               params, 1, &info) != 0)
        return -1;
    return info.affected_rows > 0 ? 0 : STORE_NOT_FOUND;
}

/* ---------------- 群文件：成员维度 ---------------- */

/* [群文件专用] 配置查询群文件成员记录时结果列到 file_member_t 的映射 */
static int file_member_cols(file_member_t *m, db_result_col_t *cols)
{
    cols[0] = RES_U64(&m->file_id);
    cols[1] = RES_U64(&m->user_id);
    cols[2] = RES_U8(&m->state);
    cols[3] = RES_U64(&m->download_offset);
    cols[4] = RES_U64(&m->updated_ms);
    return 5;
}

/* [群文件专用] 查询某成员对某群文件的处理记录 */
int store_file_member_get(uint64_t fid, uint64_t uid, file_member_t *out)
{
    file_member_t temporary;
    file_member_t *m = out ? out : &temporary;
    db_param_t params[2];
    db_result_col_t cols[5];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (fid == 0 || uid == 0) return 0;
    memset(m, 0, sizeof(*m));
    params[0] = param_u64(fid);
    params[1] = param_u64(uid);
    file_member_cols(m, cols);
    stmt = db_query("SELECT file_id,user_id,state,download_offset,updated_ms"
                    " FROM v2_file_member WHERE file_id=? AND user_id=? LIMIT 1",
                    params, 2, cols, 5, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    return rc;
}

/* [群文件专用] 设置某成员对某群文件的状态(无记录则插入) */
int store_file_member_set_state(uint64_t fid, uint64_t uid, uint8_t state)
{
    db_param_t params[4];
    db_exec_info_t info;
    if (fid == 0 || uid == 0 || state > FMS_REJECTED) return -1;
    params[0] = param_u64(fid);
    params[1] = param_u64(uid);
    params[2] = param_u8(state);
    params[3] = param_u64(now_ms());
    if (db_run("INSERT INTO v2_file_member(file_id,user_id,state,download_offset,updated_ms)"
               " VALUES(?,?,?,0,?)"
               " ON DUPLICATE KEY UPDATE state=VALUES(state),updated_ms=VALUES(updated_ms)",
               params, 4, &info) != 0)
        return -1;
    return 0;
}

/* [群文件专用] 更新某成员的群文件下载进度与状态 */
int store_file_member_set_offset(uint64_t fid, uint64_t uid, uint64_t offset, uint8_t state)
{
    unsigned long long size = 0;
    db_param_t select_params[1];
    db_param_t params[5];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    db_exec_info_t info;
    MYSQL_STMT *stmt;
    int rc;
    if (fid == 0 || uid == 0 || state > FMS_REJECTED) return -1;
    select_params[0] = param_u64(fid);
    cols[0] = RES_U64(&size);
    stmt = db_query("SELECT file_size FROM v2_file WHERE file_id=? LIMIT 1",
                    select_params, 1, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc != 1 || offset > size) return -1;
    params[0] = param_u64(fid);
    params[1] = param_u64(uid);
    params[2] = param_u8(state);
    params[3] = param_u64(offset);
    params[4] = param_u64(now_ms());
    if (db_run("INSERT INTO v2_file_member(file_id,user_id,state,download_offset,updated_ms)"
               " VALUES(?,?,?,?,?)"
               " ON DUPLICATE KEY UPDATE state=VALUES(state),"
               " download_offset=VALUES(download_offset),updated_ms=VALUES(updated_ms)",
               params, 5, &info) != 0)
        return -1;
    return 0;
}

/* [群文件专用] 统计某群文件尚未处理完的群成员数 */
int store_file_member_unfinished(uint64_t fid, uint64_t gid, uint64_t from_uid,
                                 uint64_t *out_count)
{
    unsigned long long count = 0;
    db_param_t params[3];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (fid == 0 || gid == 0 || !out_count) return -1;
    *out_count = 0;
    params[0] = param_u64(fid);
    params[1] = param_u64(gid);
    params[2] = param_u64(from_uid);
    cols[0] = RES_U64(&count);
    /* 按「现在还在群里的成员」算，而不是按已有记录算：从未表态的成员也要等，
     * 否则文件会在还有人没下载时就被收尾删掉缓存。发送方自己不算。 */
    stmt = db_query("SELECT COUNT(*) FROM v2_group_member gm"
                    " LEFT JOIN v2_file_member fm ON fm.file_id=? AND fm.user_id=gm.user_id"
                    " WHERE gm.group_id=? AND gm.user_id<>?"
                    " AND (fm.user_id IS NULL OR fm.state IN (0,1))",
                    params, 3, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc != 1) return -1;
    *out_count = (uint64_t)count;
    return 0;
}

/* [群文件专用] 查询某用户待处理的群文件 */
int store_file_group_pending(uint64_t uid, file_rec_t *arr, int cap)
{
    file_rec_t row;
    db_param_t params[4];
    db_result_col_t cols[FILE_COLS];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int n = 0;
    int rc;
    if (uid == 0 || cap < 0 || (cap > 0 && !arr)) return -1;
    if (cap == 0) return 0;
    params[0] = param_u64(uid);
    params[1] = param_u64(uid);
    params[2] = param_u64(now_ms());
    params[3] = param_u64((uint64_t)cap);
    memset(&row, 0, sizeof(row));
    file_result_cols(&row, cols);
    /* 我还在群里 + 文件未结束 + 我没处理完（没有记录，或记录仍是待处理/下载中） */
    stmt = db_query("SELECT f.file_id,f.from_uid,IFNULL(f.to_uid,0) AS to_uid,f.conv_type,"
                    "f.group_id,f.file_name,f.file_size,f.file_digest,f.mode,f.state,"
                    "f.upload_offset,f.download_offset,f.storage_path,f.expire_ms"
                    " FROM v2_file f"
                    " JOIN v2_group_member gm ON gm.group_id=f.group_id AND gm.user_id=?"
                    " LEFT JOIN v2_file_member fm ON fm.file_id=f.file_id AND fm.user_id=?"
                    " WHERE f.conv_type=2 AND f.state IN (0,1) AND f.expire_ms>?"
                    " AND (fm.user_id IS NULL OR fm.state IN (0,1))"
                    " ORDER BY f.file_id LIMIT ?", params, 4, cols, FILE_COLS, &binding);
    if (!stmt) return -1;
    while ((rc = db_fetch_row(stmt, &binding)) == 1) arr[n++] = row;
    db_stmt_close(stmt);
    return rc < 0 ? -1 : n;
}

/* [群文件专用] 统计某群进行中的群文件数 */
int store_file_group_active_count(uint64_t gid, uint64_t *out_count)
{
    unsigned long long count = 0;
    db_param_t params[2];
    db_result_col_t cols[1];
    db_result_binding_t binding;
    MYSQL_STMT *stmt;
    int rc;
    if (gid == 0 || !out_count) return -1;
    *out_count = 0;
    params[0] = param_u64(gid);
    params[1] = param_u64(now_ms());
    cols[0] = RES_U64(&count);
    stmt = db_query("SELECT COUNT(*) FROM v2_file WHERE conv_type=2 AND group_id=?"
                    " AND state IN (0,1) AND expire_ms>?", params, 2, cols, 1, &binding);
    if (!stmt) return -1;
    rc = db_fetch_row(stmt, &binding);
    db_stmt_close(stmt);
    if (rc != 1) return -1;
    *out_count = (uint64_t)count;
    return 0;
}
