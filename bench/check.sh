#!/bin/bash
# 主机端：启动一个系统，在同一个隔离网络里跑功能检查。DATA 等变量同 run.sh
#   check.sh unikraft|iouring|nginx|vm2-nginx-off 等            内容、压缩协商、健壮性检查（nginx 只查内容和压缩协商）
#   check.sh unikraft soak 70                  低负载稳定性测试 70 分钟
#   check.sh unikraft idle 310                 闲置 310 秒后恢复
set -eu
B=$(cd "$(dirname "$0")"; pwd); export DATA; DATA=$(realpath -e "${DATA:-$B/../data}")
[ -z "${KERNEL:-}" ] || export KERNEL=$(realpath -e "$KERNEL"); [ -z "${ROOTFS:-}" ] || export ROOTFS=$(realpath -e "$ROOTFS"); cd "$B"
s=$1; what=${2:-check}; arg=${3:-}; N=fast-http-bench
case $s in unikraft) u="198.18.0.2 82";; iouring) u="198.19.0.2 82";; nginx) u="198.19.0.2 80";; vm*-iouring-*) u="198.18.1.2 82";; vm*) u="198.18.1.2 80";; *) echo "未知系统 $s"; exit 1;; esac
if [[ $s = *nginx* ]]; then case $what in check) arg=content;; soak) echo "soak 连响应头一起比对，只支持 unikraft 和 iouring"; exit 1;; esac; fi
case $what in soak) h=$(( arg * 60 + 300 ));; idle) h=$(( arg + 300 ));; *) h=600;; esac
HOLD=$h SYS=$s ./run.sh </dev/null & r=$!
for i in $(seq 240); do docker exec $N test -e /tmp/ready 2>/dev/null && break; kill -0 $r 2>/dev/null || { echo "启动失败，看上面的输出"; exit 1; }; sleep 1; done
rc=0; docker run --rm --network container:$N --cpuset-cpus 8-9 --cpus 0.4 -v "$DATA:/d:ro" -v "$PWD:/b:ro" ${PY_IMG:-python:3.12-slim} python3 -B /b/$what.py /d $u $arg || rc=$?
docker rm -f $N >/dev/null 2>&1 || true; wait $r || true; exit $rc
