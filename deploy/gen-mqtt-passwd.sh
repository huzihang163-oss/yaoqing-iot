#!/usr/bin/env bash
# 生成 MQTT 账号密码 + ACL + .env（幂等：已存在就不覆盖，除非加 --force）
# 用法：bash deploy/gen-mqtt-passwd.sh [用户名] [--force]
set -euo pipefail

cd "$(dirname "$0")"

USER_NAME="${1:-yaoqing}"
FORCE="${2:-}"
DIR="deploy"
[ -d "$DIR" ] || DIR="."

PASSWD_FILE="$DIR/mosquitto/passwd"
ACL_FILE="$DIR/mosquitto/aclfile"
ENV_FILE="$DIR/.env"

if [ -f "$PASSWD_FILE" ] && [ "$FORCE" != "--force" ]; then
  echo "已存在 $PASSWD_FILE，跳过。要重设密码请加 --force"
  exit 0
fi

command -v docker >/dev/null 2>&1 || { echo "需要 docker"; exit 1; }

# 30 位随机密码（去掉容易看错的字符）
PASS="$(LC_ALL=C tr -dc 'A-Za-z0-9' </dev/urandom | head -c 30)"

mkdir -p "$DIR/mosquitto"
# 宿主机上先建空文件，容器写入才不会有权限问题
: > "$PASSWD_FILE"

docker run --rm -v "$(pwd)/$DIR/mosquitto:/work" eclipse-mosquitto:2 \
  mosquitto_passwd -b -c /work/passwd "$USER_NAME" "$PASS" >/dev/null

# ACL：账号只能读写自己前缀下的主题
cat > "$ACL_FILE" <<EOF
# 摇青机 ACL：每个账号只能碰自己前缀
user $USER_NAME
topic readwrite yaoqing/#

# 服务端账号（如果和服务端分开，可再加一个只读账号）
# user server
# topic read yaoqing/#
EOF

# JWT 密钥：不写进 .env 也行（服务端会自己生成到 data 卷），这里生成一份便于多实例共用
JWT_SECRET="$(LC_ALL=C tr -dc 'a-f0-9' </dev/urandom | head -c 96)"

cat > "$ENV_FILE" <<EOF
# 由 gen-mqtt-passwd.sh 生成，请勿提交到 git（.gitignore 已忽略 .env）
MQTT_USER=$USER_NAME
MQTT_PASS=$PASS
MQTT_PREFIX=yaoqing
JWT_SECRET=$JWT_SECRET
JWT_TTL_SEC=86400
# 站点域名，例如 https://yaoqing.example.com；留空则不校验 Origin
ALLOWED_ORIGIN=
EOF
chmod 600 "$ENV_FILE" "$PASSWD_FILE"

echo "✓ 已生成 $PASSWD_FILE / $ACL_FILE / $ENV_FILE"
echo "  MQTT 用户名：$USER_NAME"
echo "  MQTT 密码已写入 $ENV_FILE（设备配网页里要填同一组）"
