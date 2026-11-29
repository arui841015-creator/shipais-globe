# 云端部署（SHIPAIS relay）

把中继从「本机局域网」搬到「有公网 IP 的服务器」，设备在任何网络下都能取到船位。

## 部署前必须知道的三件事

1. **设备现在靠 UDP 广播找中继**（`8766`），公网广播不成立。服务端上线后，设备端还要能
   指向固定地址 —— 本版本固件只支持发现或 NVS 里已有的 host，**尚未提供手动设置命令**，
   所以服务端就绪后设备仍然连的是局域网那台。（下一版固件加 `S<host>:<port>` 串口命令即可切。）
2. **VOC 鉴权在部分出口被 WAF 拦成 405**（`POST /mda/oauth/tk/ftprint`，`Server: Tengine`）。
   换服务器出口**有可能**恢复，但不保证。若仍 405，中继会自动切到离线快照
   （`RELAY_AUTO_OFFLINE=1`），此时设备上显示的是**快照时刻**的船位，不是实时。
3. **明文无鉴权**：8765 暴露到公网后，任何扫到端口的人都能拉数据（单次约 30 KB）。
   当前是内网协议，没有 token。要收紧就在前面挂反向代理加 IP 白名单/基本认证 ——
   但设备端也要跟着带上凭证，属下一轮的事。

## 一条命令部署（systemd）

服务器要求：Linux + systemd + root + Node ≥ 18（中继**没有第三方依赖**，不需要 `npm install`）。

```bash
# 1) 本机打包（Windows 也能跑）
python relay/deploy/pack.py
#    → dist/shipais-relay-1.0.0.tar.gz（含离线快照）

# 2) 上传
scp dist/shipais-relay-1.0.0.tar.gz root@<服务器>:/root/

# 3) 安装（解包 + 建用户 + systemd + 防火墙 + 自检）
ssh root@<服务器> 'mkdir -p /root/sr && tar xzf /root/shipais-relay-1.0.0.tar.gz -C /root/sr \
  && bash /root/sr/shipais-relay-1.0.0/install.sh'
```

脚本会：建系统用户 `shipais` → 装到 `/opt/shipais` → 写 `shipais-relay.service`
（`Restart=always`、`ProtectSystem=strict`）→ 放通本机防火墙 → 启服务 → 打 `/health`。

**还必须在云厂商控制台的「安全组 / 防火墙」放通入方向 `TCP 8765`** —— 这一步脚本做不了，
漏了就会出现「服务器上 curl 通、公网 curl 不通」。

## 验证

```bash
# 服务器本机
curl --noproxy '*' http://127.0.0.1:8765/health

# 公网（在另一台机器上）
curl "http://<公网IP>:8765/health"
curl -o /tmp/s.bin "http://<公网IP>:8765/ships?lat=26.6&lon=56.5&span=50" && ls -l /tmp/s.bin
```

`/health` 里要看三个字段：

| 字段 | 期望 | 说明 |
|---|---|---|
| `appVersion` | `1.0.0` | 与固件同源，读工程根 `version.txt` |
| `offline.active` | `true` = 走快照，`false` = VOC 实时 | 405 未解时恒为 true |
| `offline.snapshot.ships` | 25661 | 快照条数，为 null 说明包没带 JSON |

## 运维

```bash
systemctl status shipais-relay
journalctl -u shipais-relay -f          # 日志
systemctl restart shipais-relay
```

改端口：`bash install.sh --port 9000`（会重写 unit 并重启）。

## 容器化（备选）

服务器已有 Docker 时可以不装 Node：

```bash
docker build -f relay/deploy/Dockerfile -t shipais-relay:1.0.0 .
docker run -d --name shipais-relay --restart unless-stopped \
  -p 8765:8765 shipais-relay:1.0.0
```

## 回滚

```bash
systemctl disable --now shipais-relay
rm /etc/systemd/system/shipais-relay.service
systemctl daemon-reload
rm -rf /opt/shipais
userdel shipais
```
