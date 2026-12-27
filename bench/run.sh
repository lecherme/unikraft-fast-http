#!/bin/bash
# 主机端：起隔离容器（--network none）跑 lab.sh，温度看门狗到 MAXT°C 就停容器。结果写到 bench/out/
#   SYS="unikraft iouring nginx"  要测的系统，说明见 lab.sh
#   FAVOR=1  偏袒 Linux：Linux 服务端的收包由压测那侧的 CPU 代劳；FAVOR=0  各付各的
#   DATA=数据目录  KERNEL=内核  ROOTFS=nginx 的根目录
# 要求：CPU 4、5 是同一个物理核的两个线程，CPU 8～15 给压测工具。会短时跑满多个核
set -eu
B=$(cd "$(dirname "$0")"; pwd)
DATA=$(realpath -e "${DATA:-$B/../data}"); KERNEL=$(realpath -e "${KERNEL:-$B/../build/out/kernel}"); ROOTFS=$(realpath -e "${ROOTFS:-$B/../build/src/rootfs}"); cd "$B"
MAXT=${MAXT:-75}; N=fast-http-bench
[ "$(cat /sys/devices/system/cpu/cpu4/topology/thread_siblings_list)" = 4-5 ] || echo "注意：CPU 4、5 不是同一个物理核，结果和文档里的不可比" >&2
T=; for h in /sys/class/hwmon/hwmon*; do case "$(cat $h/name)" in k10temp|coretemp) T=$h/temp1_input;; esac; done
[ -n "$T" ] || { echo "找不到 CPU 温度传感器，看门狗没法工作，不运行"; exit 1; }
! docker inspect $N >/dev/null 2>&1 || { echo "容器 $N 已存在，请先停掉"; exit 1; }
mkdir -p out; o=out/$(date +%Y%m%d-%H%M%S).log
docker run -d --rm --name $N --network none --cap-drop ALL --cap-add NET_ADMIN --cap-add SYS_ADMIN --cap-add SYS_CHROOT --cap-add NET_BIND_SERVICE \
  --security-opt apparmor=unconfined --security-opt seccomp=unconfined \
  --device /dev/kvm --device /dev/net/tun --device /dev/vhost-net --cpuset-cpus 4-15 --memory 6g --memory-swap 6g --pids-limit 256 \
  --ulimit nofile=300000:300000 --sysctl net.ipv4.ip_local_port_range="1024 65535" \
  -v "$PWD:/bench:ro" -v "$KERNEL:/uk/kernel:ro" -v "$ROOTFS:/rootfs:ro" -v "$DATA:/drug:ro" ${BENCH_IMG:-fast-http-bench:1} sleep infinity >/dev/null
trap 'docker rm -f $N >/dev/null 2>&1 || true' EXIT
( peak=0; while docker inspect $N >/dev/null 2>&1; do
    t=$(( $(cat $T) / 1000 )); [ $t -le $peak ] || { peak=$t; echo $peak > out/.peak; }
    if [ $t -ge $MAXT ]; then echo "看门狗：${t}°C ≥ ${MAXT}°C，停止容器" | tee -a "$o"; docker rm -f $N >/dev/null; fi
    sleep 0.5; done ) & w=$!
docker exec -e SYS -e FAVOR -e WRK_DUR -e PER_C -e MEM -e COOL -e KEYSETS -e HOLD -e VMMEM -e VHOST2 -e POLLUS $N bash /bench/lab.sh 2>&1 | tee -a "$o" || true
docker rm -f $N >/dev/null 2>&1 || true; wait $w || true
echo "峰值 $(cat out/.peak)°C" | tee -a "$o"; echo "日志：bench/$o"
