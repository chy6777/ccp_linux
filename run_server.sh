#!/bin/sh
# CCP v2 服务端启动脚本（Linux）
# 用法: ./run_server.sh [端口]     默认 9527
#       MYSQL_ADMIN= ./run_server.sh   跳过自动导入表结构
set -e
cd "$(dirname "$0")"

MYSQL_BIN="${MYSQL_BIN:-mysql}"
PORT="${1:-${PORT:-9527}}"
DATA="${DATA:-data}"
# build/server 在 store_init 里对 CCP_MYSQL_PASS 缺省是空串，连不上就拒绝启动，
# 所以口令必须在启动前进入环境；同目录 db.env（chmod 600）存在就自动加载。
ENV_FILE="${ENV_FILE:-db.env}"
if [ -z "${CCP_MYSQL_PASS:-}" ] && [ -r "$ENV_FILE" ]; then
    set -a; . "./$ENV_FILE"; set +a
    echo "[INFO] 已加载连接参数: $ENV_FILE"
fi
MYSQL_ADMIN="${MYSQL_ADMIN:-1}"

if [ ! -x build/server ]; then
    echo "[ERROR] build/server 不存在，先执行: make" >&2
    exit 1
fi

if [ -n "$MYSQL_ADMIN" ]; then
    CCP_MYSQL_HOST="${CCP_MYSQL_HOST:-127.0.0.1}"
    CCP_MYSQL_PORT="${CCP_MYSQL_PORT:-3306}"
    CCP_MYSQL_USER="${CCP_MYSQL_USER:-root}"
    CCP_MYSQL_PASS="${CCP_MYSQL_PASS}"
    CCP_MYSQL_DB="${CCP_MYSQL_DB:-ccp}"
    export CCP_MYSQL_HOST CCP_MYSQL_PORT CCP_MYSQL_USER CCP_MYSQL_PASS CCP_MYSQL_DB
    if ! command -v "$MYSQL_BIN" >/dev/null 2>&1; then
        echo "[WARN] 未找到 mysql 客户端（MYSQL_BIN=$MYSQL_BIN），跳过表结构自动导入。" >&2
        echo "       Debian/Ubuntu: apt install mysql-client ；容器内可 docker exec 另一个 mysql 容器导入。" >&2
    else
        m() { "$MYSQL_BIN" -h "$CCP_MYSQL_HOST" -P "$CCP_MYSQL_PORT" -u "$CCP_MYSQL_USER" \
                  --password="$CCP_MYSQL_PASS" --default-character-set=utf8mb4 "$@"; }
        # schema 用 CREATE IF NOT EXISTS、seed 用 INSERT IGNORE，重复执行安全
        m < sql/schema_v2.sql || echo "[WARN] schema 导入返回错误（原因见上方 mysql 输出）"
        # 群聊文件传输需要的列和表；老库靠这个补齐，脚本幂等
        m < sql/migrate_group_file.sql || echo "[WARN] 群文件增量迁移返回错误（原因见上方 mysql 输出）"
        m < sql/seed_demo_users.sql || echo "[WARN] 演示账号导入返回错误，继续启动（已有账号不受影响）"
    fi
else
    echo "[INFO] 已显式清空 MYSQL_ADMIN，跳过自动导入表结构。需要导入时执行:"
    echo "       mysql -u root -p < sql/schema_v2.sql && mysql -u root -p < sql/seed_demo_users.sql"
fi

mkdir -p "$DATA/files"
echo "[INFO] MySQL ${CCP_MYSQL_USER:-root}@${CCP_MYSQL_HOST:-127.0.0.1}:${CCP_MYSQL_PORT:-3306}/${CCP_MYSQL_DB:-ccp}"
echo "[INFO] 演示账号: alice42484/123456  bob42484/123456  ceshi123/ceshi123"
echo "[INFO] 监听端口 $PORT ..."
exec build/server --port "$PORT" --data "$DATA"
