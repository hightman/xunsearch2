ARG APT_MIRROR=
FROM ubuntu:22.04 AS build
ARG DEBIAN_FRONTEND=noninteractive
ARG BUILD_JOBS=2
ARG XUNSEARCH2_VERSION=latest
ARG XUNSEARCH2_SHA256=
ARG SCWS2_VERSION=0.1.4
ARG SCWS2_SHA256=18ac6c5e2b41820e5810e8942179cf98aed15637ab236b6fa662306c0e0a4428
ARG XAPIAN_VERSION=2.1.0
ARG XAPIAN_SHA256=49f939b8d7ff1f6e60a11d90d885e979c5c83b1efd3c4ac37a2708dae0d743c8
ARG SCWS2_DICT_URL=https://github.com/hightman/scws2/releases/download/v0.1.2/scws2-dict-20261126.tar.gz
ARG SCWS2_DICT_SHA256=f022a0d88019021d9a24e798bcb3e4d2852d0d92f2393b0d6e70aece86a7b078
ARG APT_MIRROR
RUN if test -n "$APT_MIRROR"; then \
      sed -i "s|http://archive.ubuntu.com/ubuntu|${APT_MIRROR%/}|g; s|http://security.ubuntu.com/ubuntu|${APT_MIRROR%/}|g" /etc/apt/sources.list; \
    fi && apt-get update && apt-get install -y --no-install-recommends \
    build-essential pkg-config curl ca-certificates tzdata jq python3 \
    libevent-dev libsqlite3-dev libssl-dev zlib1g-dev uuid-dev \
    && rm -rf /var/lib/apt/lists/*
COPY docker/build.sh /tmp/build.sh
RUN sh /tmp/build.sh

FROM ubuntu:22.04
ARG DEBIAN_FRONTEND=noninteractive
ARG APT_MIRROR
RUN if test -n "$APT_MIRROR"; then \
      sed -i "s|http://archive.ubuntu.com/ubuntu|${APT_MIRROR%/}|g; s|http://security.ubuntu.com/ubuntu|${APT_MIRROR%/}|g" /etc/apt/sources.list; \
    fi && apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates tzdata python3 libstdc++6 libevent-2.1-7 libsqlite3-0 libssl3 zlib1g libuuid1 \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --gid 10001 xunsearch2 \
    && useradd --uid 10001 --gid 10001 --no-create-home --shell /usr/sbin/nologin xunsearch2 \
    && mkdir /data && chown 10001:10001 /data
COPY --from=build /opt/xunsearch2 /opt/xunsearch2
COPY docker/entrypoint.sh /usr/local/bin/docker-entrypoint.sh
ENV PATH=/opt/xunsearch2/bin:$PATH
RUN chmod 755 /usr/local/bin/docker-entrypoint.sh \
    && printf '%s\n' /opt/xunsearch2/lib > /etc/ld.so.conf.d/xunsearch2.conf && ldconfig
LABEL org.opencontainers.image.source="https://github.com/hightman/xunsearch2" \
      org.opencontainers.image.licenses="GPL-2.0-or-later" \
      org.opencontainers.image.description="Experimental HTTP full-text search server; not recommended for production"
USER 10001:10001
WORKDIR /data
VOLUME ["/data"]
EXPOSE 8380
STOPSIGNAL SIGTERM
ENTRYPOINT ["docker-entrypoint.sh"]
CMD ["xunsearch2"]
