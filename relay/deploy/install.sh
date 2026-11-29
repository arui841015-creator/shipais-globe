#!/usr/bin/env bash
# SHIPAIS relay 云端一键安装（systemd 直跑，无需 npm install —— 中继只用 Node 内置模块）
#
# 用法（在服务器上，root）：
#   bash install.sh                 # 默认 8765、装到 /opt/shipais
#   bash install.sh --port 9000     # 换端口
#   bash install.sh --skip-firewall # 不碰防火墙（云安全组自己开）
#
# 前置：解包后本脚本与 relay/ 同级，且 docs/preview/ships_global.json 在位。
set -euo pipefail

PORT=8765
SVC_USER=shipais
APP_DIR=/opt/shipais
UNIT=/etc/systemd/system/shipais-relay.service
SKIP_FW=0

while [ $# -gt 0 ]; do
  case "$1" in
    --port) PORT="$2"; shift 2 ;;
    --dir) APP_DIR="$2"; shift 2 ;;
    --skip-firewall) SKIP_FW=1; shift ;;
    -h|--help) sed -n '2,10p' "$0"; exit 0 ;;
    *) echo "未知参数：$1" >&2; exit 2 ;;
  esac
done

log() { printf '\033[36m[shipais]\033[0m %s\n' "$*"; }
die() { printf '\033[31m[shipais] %s\033[0m\n' "$*" >&2; exit 1; }

[ "$(id -u)" = "0" ] || die "请用 root 执行（或 sudo bash install.sh）"
SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[ -f "$SRC/relay/server.js" ] || die "找不到 relay/server.js —— 请在解包目录里执行"

# ---- Node 检查：>= 18（用到 node: 前缀模块与 url 新 API）----
command -v node >/dev/null 2>&1 || die "未安装 node。Debian/Ubuntu: curl -fsSL https://deb.nodesource.com/setup_20.x | bash - && apt install -y nodejs；或下载官方静态包解到 /usr/local"
NODE_BIN="$(command -v node)"
NODE_MAJOR="$("$NODE_BIN" -p 'process.versions.node.split(".")[0]')"
[ "$NODE_MAJOR" -ge 18 ] || die "node 版本过低（$("$NODE_BIN" -v)），需要 >= 18"
log "node: $NODE_BIN ($("$NODE_BIN" -v))"

# ---- 用户与目录 ----
if ! id "$SVC_USER" >/dev/null 2>&1; then
  useradd --system --no-create-home --shell /usr/sbin/nologin "$SVC_USER"
  log "已创建系统用户 $SVC_USER"
fi

mkdir -p "$APP_DIR/relay" "$APP_DIR/docs/preview"
install -m 0644 "$SRC"/relay/*.js "$APP_DIR/relay/"
[ -f "$SRC/relay/README.md" ] && install -m 0644 "$SRC/relay/README.md" "$APP_DIR/relay/"
if [ -f "$SRC/docs/preview/ships_global.json" ]; then
  install -m 0644 "$SRC/docs/preview/ships_global.json" "$APP_DIR/docs/preview/"
  log "离线快照已就位（$(du -h "$SRC/docs/preview/ships_global.json" | cut -f1)）"
else
  log "警告：没有 ships_global.json —— VOC 不可用时中继将无数据可回放"
fi
# 运行态目录（日志/pid 由 systemd 环境决定，这里只保证可写）
mkdir -p "$APP_DIR/relay/logs"
chown -R "$SVC_USER:$SVC_USER" "$APP_DIR"
chmod 0750 "$APP_DIR"

# ---- systemd unit ----
install -m 0644 "$SRC/shipais-relay.service" "$UNIT"
# ExecStart 用真实 node 路径（nvm / /usr/local/bin 都可能不是 /usr/bin/node）
sed -i "s#^ExecStart=.*#ExecStart=$NODE_BIN relay/server.js#" "$UNIT"
# 端口与用户
sed -i "s#^Environment=RELAY_PORT=.*#Environment=RELAY_PORT=$PORT#" "$UNIT"
sed -i "s#^User=.*#User=$SVC_USER#; s#^Group=.*#Group=$SVC_USER#" "$UNIT"
systemctl daemon-reload
systemctl enable shipais-relay >/dev/null

# ---- 防火墙（云服务器还要在控制台放通「入方向 TCP $PORT」）----
if [ "$SKIP_FW" = "0" ]; then
  if command -v ufw >/dev/null 2>&1 && ufw status 2>/dev/null | grep -q "Status: active"; then
    ufw allow "$PORT/tcp" >/dev/null && log "ufw 已放通 $PORT/tcp"
  elif command -v firewall-cmd >/dev/null 2>&1 && firewall-cmd --state >/dev/null 2>&1; then
    firewall-cmd --permanent --add-port="$PORT/tcp" >/dev/null
    firewall-cmd --reload >/dev/null
    log "firewalld 已放通 $PORT/tcp"
  else
    log "未检测到启用的 ufw/firewalld（若用 iptables/nft 请自行放通 TCP $PORT）"
  fi
fi

# ---- 启动 + 自检 ----
systemctl restart shipais-relay
sleep 2
if ! systemctl is-active --quiet shipais-relay; then
  journalctl -u shipais-relay -n 30 --no-pager || true
  die "服务未能启动，见上面 journal"
fi

HEALTH="$(curl -fsS --noproxy '*' --max-time 5 "http://127.0.0.1:$PORT/health" || true)"
if [ -z "$HEALTH" ]; then
  journalctl -u shipais-relay -n 30 --no-pager || true
  die "/health 无响应"
fi

echo
log "启动成功 ------------------------------------------------"
printf '%s\n' "$HEALTH" | head -c 600; echo
echo
IP="$(curl -fsS --noproxy '*' --max-time 5 https://api.ipify.org 2>/dev/null || true)"
log "本机公网 IP：${IP:-未取到}"
log "服务端点：http://${IP:-<公网IP>}:$PORT/ships?lat=26.6&lon=56.5&span=50"
log "自检：curl --noproxy '*' \"http://127.0.0.1:$PORT/health\""
log "日志：journalctl -u shipais-relay -f"
log "注意：还必须在云厂商控制台的「安全组/防火墙」放通入方向 TCP $PORT，否则公网仍不通"
