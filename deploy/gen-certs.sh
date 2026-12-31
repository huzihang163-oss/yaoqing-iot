#!/usr/bin/env bash
# 生成 MQTT TLS 自签证书（CA + 服务器证书）
# 用法：bash deploy/gen-certs.sh mqtt.example.com
# 有正式域名且能过 80 端口验证时，建议用 certbot 申请免费证书，把 fullchain.pem/privkey.pem
# 改名成 server.crt/server.key、把链证书当 ca.crt；自签证书只能用于"不校验证书"的模式。
set -euo pipefail

cd "$(dirname "$0")"

HOST="${1:-localhost}"
DIR="certs"
[ -d "$DIR" ] || DIR="deploy/certs"
mkdir -p "$DIR/deploy-placeholder" 2>/dev/null || true
rmdir "$DIR/deploy-placeholder" 2>/dev/null || true
mkdir -p "$DIR"

if [ -f "$DIR/server.crt" ]; then
  echo "已存在 $DIR/server.crt，跳过。要重签请先备份并删除该目录"
  exit 0
fi

# CA
openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
  -keyout "$DIR/ca.key" -out "$DIR/ca.crt" \
  -subj "/C=CN/O=YaoQing IoT/CN=YaoQing Local CA" >/dev/null 2>&1

# 服务器证书（带 SAN，现代客户端只认 SAN）
openssl req -newkey rsa:2048 -nodes \
  -keyout "$DIR/server.key" -out "$DIR/server.csr" \
  -subj "/C=CN/O=YaoQing IoT/CN=$HOST" >/dev/null 2>&1

cat > "$DIR/san.cnf" <<EOF
subjectAltName=DNS:$HOST,DNS:mosquitto,IP:127.0.0.1
extendedKeyUsage=serverAuth
EOF

openssl x509 -req -in "$DIR/server.csr" -CA "$DIR/ca.crt" -CAkey "$DIR/ca.key" \
  -CAcreateserial -days 825 -out "$DIR/server.crt" -extfile "$DIR/san.cnf" >/dev/null 2>&1

rm -f "$DIR/server.csr" "$DIR/san.cnf"
chmod 600 "$DIR"/*.key

echo "✓ 证书已生成在 $DIR/"
echo "  ca.crt / server.crt / server.key —— mosquitto 会挂载这个目录"
echo "  自签证书：设备端固件用 setInsecure（不校验证书），能防窃听但防不了中间人冒充；"
echo "  要严格校验，就把 ca.crt 内容粘进固件的根证书里并改成 setCACert。"
