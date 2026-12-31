FROM node:22-alpine
WORKDIR /app
COPY server/package.json ./server/package.json
COPY server/src ./server/src
# 平台页面由服务端直接托管，改前端不用重建镜像（卷挂载更方便）
COPY platform/index.html ./platform/index.html
ENV PORT=8787 DATA_DIR=/app/data PLATFORM_FILE=/app/platform/index.html
RUN mkdir -p /app/data
EXPOSE 8787
CMD ["node", "server/src/index.js"]
