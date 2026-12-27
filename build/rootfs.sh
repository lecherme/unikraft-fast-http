#!/bin/bash
# 生成 build/src/rootfs：nginx 1.25.3 和它依赖的库。内核里要内嵌它，nginx 对照组也用它
set -eu
cd "$(dirname "$0")"
[ ! -e src/rootfs ] || { echo "build/src/rootfs 已存在，请先自己移走"; exit 1; }
docker build --output type=local,dest=src/rootfs src/catalog/library/nginx/1.25
chmod -R a+rX src/rootfs   # docker 导出的顶层目录是 700，压测容器去掉了特权，读不了
