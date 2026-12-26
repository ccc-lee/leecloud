# leecloud 映像：先編譯，再放進有 Node.js 的映像（跑 Worker 程式碼）
FROM ubuntu:24.04 AS build
ARG LEE_VERSION=v2.19.0
RUN apt-get update && apt-get install -y --no-install-recommends build-essential ca-certificates curl \
      libsqlite3-dev libssl-dev zlib1g-dev libbrotli-dev libpng-dev libjpeg-dev libwebp-dev libgif-dev \
 && rm -rf /var/lib/apt/lists/*
RUN curl -fsSL "https://github.com/ccc-lee/lee/releases/download/$LEE_VERSION/lee-$LEE_VERSION-$(uname -m)-unknown-linux-gnu.tar.gz" \
  | tar xz -C /usr/local/bin --strip-components=1 --wildcards '*/lee'
WORKDIR /src
COPY build.sh lee.toml ./
COPY tools tools
COPY native native
COPY src src
# 編譯時嵌進執行檔的檔案
COPY runtime runtime
COPY templates templates
COPY web web
RUN ./build.sh

FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates libstdc++6 \
      libsqlite3-0 libssl3t64 zlib1g libbrotli1 libpng16-16t64 libjpeg-turbo8 libwebp7 libgif7 \
 && rm -rf /var/lib/apt/lists/*
COPY --from=node:24-bookworm-slim /usr/local/bin/node /usr/local/bin/node
COPY --from=build /src/build/leecloud /usr/local/bin/leecloud
WORKDIR /srv
VOLUME /data
ENTRYPOINT ["leecloud"]
CMD ["serve", "/etc/leecloud/leecloud.toml"]
