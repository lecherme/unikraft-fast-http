# 压测容器：QEMU、网络工具、wrk；/opt/vmlinuz 是 Linux 虚拟机对照组用的 Ubuntu 内核，只取文件，不安装
#   固定用 6.8.0-124（和测试主机相同）：试过 6.8.0-163，它不让程序注册 io_uring 的共享缓冲环，io_uring 版起不来
FROM ubuntu:24.04
ARG KIMG=linux-image-6.8.0-124-generic
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get -y --no-install-recommends install \
      qemu-system-x86 iproute2 wrk busybox-static procps cpio e2fsprogs \
 && cd /tmp && apt-get download $KIMG && dpkg-deb -x linux-image-*.deb k && cp k/boot/vmlinuz-* /opt/vmlinuz \
 && echo $KIMG > /opt/vmlinuz.version && rm -rf /tmp/* /var/lib/apt/lists/*
