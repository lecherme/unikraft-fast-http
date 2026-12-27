# 编译环境。先把 KraftKit 0.13.1 的 kraft_0.13.1_linux_amd64.tar.gz 下载成 build/kraft.tar.gz
FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get -y --no-install-recommends install \
      build-essential flex bison libncurses-dev git wget curl unzip ca-certificates python3 bc cpio \
 && rm -rf /var/lib/apt/lists/*
COPY kraft.tar.gz /tmp/
RUN tar xzf /tmp/kraft.tar.gz -C /usr/local/bin kraft && rm /tmp/kraft.tar.gz && kraft version
ENV KRAFTKIT_NO_CHECK_UPDATES=true KRAFTKIT_NO_WARN_SUDO=true
