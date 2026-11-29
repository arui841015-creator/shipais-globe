# 备选：容器化部署（服务器已装 Docker 时用这个，免装 Node）
#
#   docker build -f relay/deploy/Dockerfile -t shipais-relay:1.0.0 .
#   docker run -d --name shipais-relay --restart unless-stopped \
#       -p 8765:8765 -p 8766:8766/udp shipais-relay:1.0.0
#
# 注意：构建上下文必须是工程根（要一并打包 docs/preview/ships_global.json）。
FROM node:22-alpine

# 中继只用 Node 内置模块，没有 npm install 这一步
WORKDIR /app
COPY relay/ ./relay/
COPY docs/preview/ships_global.json ./docs/preview/

ENV NODE_ENV=production \
    RELAY_PORT=8765 \
    RELAY_AUTO_OFFLINE=1

# 8765/TCP 取数；8766/UDP 局域网发现（容器内保留，跨网段无意义）
EXPOSE 8765/tcp 8766/udp

HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
  CMD node -e "require('http').get('http://127.0.0.1:8765/health',r=>process.exit(r.statusCode===200?0:1)).on('error',()=>process.exit(1))"

CMD ["node", "relay/server.js"]
