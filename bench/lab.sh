#!/bin/bash
# 容器内执行（由 run.sh 启动）。每个系统：启动 → 冷却 → 按编码、按药名各压一次 → 停止
#   unikraft       ：Unikraft 虚拟机，vCPU 在 CPU 4，主机转发线程（vhost）在 CPU 5
#   iouring        ：Linux io_uring 版，CPU 4、5 各一个进程
#   nginx          ：nginx 2 个 worker，内容全在 nginx 内存里（map + return），短测里最快的写法
#   nginx-file / nginx-sendfile ：nginx 2 个 worker，内存文件 + 句柄缓存，sendfile 关 / 开
#   nginx-bound    ：nginx 的速度上限对照，不能真用（内容是坏的，去掉了所有判断）
#   vm<N>-<程序>-<on|off>：Linux 虚拟机，N 个 vCPU，程序同上面的 iouring / nginx*，内核漏洞防护开 / 关，例如 vm2-nginx-off
#                    和 Unikraft 一样只用 CPU 4、5：1 个 vCPU 时 vCPU 在 4、转发线程在 5；2 个时 vCPU 在 4、5，网卡 2 个队列，转发线程按 VHOST2 放
#   压测：CPU 8～15 各一个单线程 wrk，8 份键合起来覆盖全部，随机取；请求头按浏览器写法带 Accept-Encoding
#   HOLD=秒：不压测，启动 SYS 后等着，给 check.sh 用
# 网络：虚拟机走 tap，主机上的 Linux 服务放进独立 netns 走 veth。压测客户端的收包都分流到 CPU 8～15；
#   FAVOR=1 时连 Linux 服务端的收包也由 CPU 8～15 代劳（偏袒 Linux），FAVOR=0 时固定在 CPU 4、5（各付各的）
set -eu
trap 'echo "lab.sh 第 $LINENO 行失败：$BASH_COMMAND" >&2' ERR
SYS=${SYS:-"unikraft iouring nginx nginx iouring unikraft"}; FAVOR=${FAVOR:-1}; WRK_DUR=${WRK_DUR:-8}; PER_C=${PER_C:-1000}; MEM=${MEM:-1024}; VMMEM=${VMMEM:-4096}; VHOST2=${VHOST2:-"5 4"}; POLLUS=${POLLUS:-20}; COOL=${COOL:-47}
CLI=(8 9 10 11 12 13 14 15); UK=198.18.0.2; VM=198.18.1.2; NA=198.19.0.2; NX="ip netns exec srv"
export AE="gzip, deflate, br, zstd"
log(){ echo "[$(date +%T)] $*" >&2; }
temp(){ local h; for h in /sys/class/hwmon/hwmon*; do case "$(cat $h/name)" in k10temp|coretemp) echo $(( $(cat $h/temp1_input) / 1000 )); return 0;; esac; done; }
cooldown(){ sleep 10; while [ "$(temp)" -ge "$COOL" ]; do log "$(temp)°C，等待降到 ${COOL}°C"; sleep 10; done; }

ip link set lo up; ip tuntap add tap0 mode tap; ip addr add 198.18.0.1/24 dev tap0
ip link set tap0 txqueuelen 10000 up   # 默认 1000 装不下 1000 个连接的请求加 ACK，会丢包重传
ip netns add srv; ip link add vc type veth peer name vs netns srv
ip addr add 198.19.0.1/24 dev vc; ip link set vc up
$NX ip addr add $NA/24 dev vs; $NX ip link set vs up; $NX ip link set lo up
mkdir -p /tmp/sys; mount -t sysfs sysfs /tmp/sys; mount -o remount,rw /tmp/sys
echo ff00 > /tmp/sys/class/net/tap0/queues/rx-0/rps_cpus
for q in /tmp/sys/class/net/vc/queues/rx-*; do echo ff00 > $q/rps_cpus; done
[ "$FAVOR" = 1 ] || $NX sh -c 'mount -o remount,rw /sys; for q in /sys/class/net/vs/queues/rx-*; do echo 30 > $q/rps_cpus; done'
echo "FAVOR=$FAVOR tap0=$(cat /tmp/sys/class/net/tap0/queues/rx-0/rps_cpus) vc=$(cat /tmp/sys/class/net/vc/queues/rx-0/rps_cpus) vs=$($NX cat /sys/class/net/vs/queues/rx-0/rps_cpus)"
mkdir -p /tmp/nr; cp -r /rootfs/. /tmp/nr/; mkdir -p /tmp/nr/{drug,dev/shm}; mount --bind /drug /tmp/nr/drug

QPID=; SPID=; URL=; TAP=tap0
wget_ok(){ busybox wget -q --header 'Accept-Encoding: gzip' -O /tmp/one -T 1 http://$URL$(head -1 /drug/keys-drug.txt) 2>/dev/null; }
uncache(){ local f; for f in /drug/* /tmp/vm.img; do [ ! -f $f ] || dd if=$f iflag=nocache count=0 2>/dev/null; done; }   # 只丢掉数据文件自己的缓存，让主机有整块内存可分配大页；三方启动前都做
slow(){ while kill -STOP $1 2>/dev/null; do sleep 0.12; kill -CONT $1 2>/dev/null; sleep 0.06; [ -e /tmp/fast ] && return; done; return 0; }   # 加载数据时限到约 1/3 速度，避免单核冲高频升温
start_unikraft(){
  local i t
  taskset -c 4 qemu-system-x86_64 -enable-kvm -cpu host,+x2apic,-pmu -smp 1 -m $MEM -nodefaults -display none -no-reboot \
    -serial file:/tmp/uk.serial -netdev tap,id=n0,ifname=tap0,script=no,downscript=no,vhost=on \
    -device virtio-net-pci,netdev=n0,rx_queue_size=1024,mac=52:54:00:12:34:60 -kernel /uk/kernel -initrd /drug/drug.bin \
    -append "netdev.ip=$UK/24:198.18.0.1 -- /usr/bin/nginx" 2>>/tmp/qemu.log & QPID=$!
  for i in $(seq 3000); do busybox wget -q -O /dev/null -T 1 http://$UK/ 2>/dev/null && break; kill -0 $QPID 2>/dev/null || return 1; sleep 0.01; done
  for t in /proc/$QPID/task/*; do case "$(cat $t/comm)" in vhost-*) taskset -pc 5 ${t##*/} >/dev/null;; esac; done   # 网卡初始化后才有这个线程
  URL=$UK:82
}
prep_linuxvm(){   # 虚拟机的文件：启动盘 = 同一份 nginx 根目录 + busybox；数据放只读磁盘，虚拟机里读进内存后就不再碰
  [ ! -e /tmp/vm.img ] || return 0
  mkdir -p /tmp/lx/bin /tmp/lx/proc /tmp/lx/sys /tmp/lx/dev /tmp/lx/drug; cp -r /rootfs/. /tmp/lx/
  cp /bin/busybox /tmp/lx/bin/; cp /bench/guest-init /tmp/lx/init; chmod 755 /tmp/lx/init
  ( cd /tmp/lx; find . | cpio -o -H newc -R 0:0 --quiet ) > /tmp/lx.cpio
  local f=(/drug/drug.bin /drug/map-*.conf /drug/nginx-*.conf /drug/uringdrug /drug/www.tar)
  mkdir /tmp/vmd; local x; for x in "${f[@]}"; do touch /tmp/vmd/${x##*/}; mount --bind $x /tmp/vmd/${x##*/}; done
  mke2fs -q -t ext4 -O ^has_journal -m 0 -d /tmp/vmd /tmp/vm.img $(( $(du -cm "${f[@]}" | tail -1 | cut -f1) * 11 / 10 + 32 ))M
  for x in "${f[@]}"; do umount /tmp/vmd/${x##*/}; done
  echo "Linux 虚拟机内核：$(cat /opt/vmlinuz.version)"
}
# 给 Linux 虚拟机的优化（短测选出，nginx 和 io_uring 各快约四成）：推迟网卡中断、发包完成不发中断、用便宜的端口通知、
#   转发线程短暂轮询（POLLUS 微秒）、内存预先分好大页、分配内存时不清零
start_linuxvm(){ # $1=vCPU 数 $2=程序 $3=on|off
  local n=$1 i t q mq=; prep_linuxvm
  ip tuntap add tapv mode tap $([ $n = 1 ] || echo multi_queue); ip addr add 198.18.1.1/24 dev tapv; ip link set tapv txqueuelen 10000 up; TAP=tapv
  [ $n = 1 ] || mq=",queues=$n"
  taskset -c 4-$((3 + n)) qemu-system-x86_64 -name vm,debug-threads=on -enable-kvm -cpu host,+x2apic,-pmu,+topoext -smp $n,sockets=1,cores=1,threads=$n -m $VMMEM \
    -nodefaults -display none -no-reboot -serial file:/tmp/vm.serial -netdev tap,id=n0,ifname=tapv,script=no,downscript=no,vhost=on$mq,poll-us=$POLLUS \
    -device virtio-net-pci,netdev=n0,rx_queue_size=1024,mac=52:54:00:12:34:61,modern-pio-notify=on$([ $n = 1 ] || echo ",mq=on,vectors=$((2 * n + 2))") \
    -mem-prealloc -drive file=/tmp/vm.img,format=raw,if=none,id=d0,readonly=on -device virtio-blk-pci,drive=d0 -kernel /opt/vmlinuz -initrd /tmp/lx.cpio \
    -append "console=ttyS0 quiet panic=-1 transparent_hugepage=always init_on_alloc=0 virtio_net.napi_tx=0 fh_napi=20:500000 $([ $3 = on ] || echo mitigations=off) fh=$2" 2>>/tmp/qemu.log & QPID=$!
  slow $QPID &
  for i in $(seq 300); do grep -q READY /tmp/vm.serial 2>/dev/null && break; kill -0 $QPID 2>/dev/null || return 1; sleep 0.1; done
  for q in /tmp/sys/class/net/tapv/queues/rx-*; do echo ff00 > $q/rps_cpus; done
  i=0; for t in /proc/$QPID/task/*; do case "$(cat $t/comm)" in
    "CPU "*) q=$(cat $t/comm); q=${q#CPU }; taskset -pc $(( 4 + ${q%%/*} )) ${t##*/} >/dev/null ;;
    vhost-*) if [ $n = 1 ]; then q=5; else q=$(echo $VHOST2 | cut -d' ' -f$((i + 1))); fi; taskset -pc $q ${t##*/} >/dev/null; i=$((i + 1)) ;; esac; done
  echo "VM $n vCPU $2 防护=$3 转发线程 $i 个：$(tr -d '\r' < /tmp/vm.serial | grep -a '^INFO' | tr '\n' ' ')"
  case $2 in iouring) URL=$VM:82;; *) URL=$VM:80;; esac
}
start(){ # $1=系统；设置 URL
  rm -f /tmp/fast; local c=/tmp/nr/etc/nginx/drug.conf i
  case $1 in
    vm*) i=${1#vm}; start_linuxvm ${i%%-*} "$(echo ${i#*-} | sed 's/-o[nf]*$//')" ${i##*-} || { tail -5 /tmp/qemu.log /tmp/vm.serial >&2; return 1; } ;;
    unikraft) start_unikraft || { tail -5 /tmp/qemu.log /tmp/uk.serial >&2; return 1; } ;;
    iouring) $NX /drug/uringdrug /drug/drug.bin 82 4 5 & SPID=$!; URL=$NA:82 ;;
    nginx*)
      case $1 in
        nginx) cp /drug/nginx-map.conf $c ;;
        nginx-bound) cp /drug/nginx-map.conf $c; sed 's/${d}/####/g' /drug/map-z.conf > /tmp/nr/map-zx.conf
          sed -i -E "s|/drug/map-z.conf|/map-zx.conf|; /location .(drug|search)/s/if \([^)]*\) \{ return [0-9]+( '[^']*')?; \}//g" $c ;;
        nginx-file|nginx-sendfile)
          [ -d /tmp/nr/dev/shm/www ] || { mount -t tmpfs -o size=2g tmpfs /tmp/nr/dev/shm; mkdir /tmp/nr/dev/shm/www; tar -C /tmp/nr/dev/shm/www --no-same-owner -xf /drug/www.tar & slow $!; wait $! || true; }
          sed "s/SENDFILE/$([ $1 = nginx-sendfile ] && echo on || echo off)/" /drug/nginx-file.conf > $c ;;
        *) echo "未知系统 $1" >&2; return 1 ;;
      esac
      $NX chroot /tmp/nr /usr/bin/nginx -c /etc/nginx/drug.conf 2>>/tmp/nginx.log & SPID=$!; URL=$NA:80; slow $SPID & ;;
    *) echo "未知系统 $1" >&2; return 1 ;;
  esac
  for i in $(seq 600); do wget_ok && { touch /tmp/fast; sleep 0.3; [ -z "$SPID" ] || kill -CONT $SPID; [ -z "$QPID" ] || kill -CONT $QPID; return 0; }; sleep 0.2; done
  echo "RESULT $1 start_failed"; tail -5 /tmp/nginx.log /tmp/uk.serial /tmp/vm.serial >&2 2>/dev/null || true; return 1
}
stop(){ local p; for p in $QPID $SPID; do kill $p 2>/dev/null || true; wait $p 2>/dev/null || true; done; QPID=; SPID=; ip neigh flush dev tap0; [ $TAP = tap0 ] || { ip link del $TAP; TAP=tap0; rm -f /tmp/vm.serial; }; }
srvpids(){ [ -n "$QPID" ] && echo $QPID || echo $SPID $(pgrep -P $SPID); }
mem(){ local p; for p in $(srvpids); do awk '/^Pss:/{print $2}' /proc/$p/smaps_rollup; done | awk '{s+=$1} END{printf "%d", s/1024}'; }   # 各进程按比例分摊后的内存，MB；虚拟机算整个 QEMU 进程
drops(){ cat /sys/class/net/$TAP/statistics/tx_dropped; }
cpus(){ awk '/^cpu[0-9]/{t=0; for(i=2;i<=9;i++) t+=$i; print substr($1,4), t-$5-$6, t}' /proc/stat; }   # 每个 CPU 的忙时和总时
nst0(){ nstat -n >/dev/null; }
retr(){ nstat -z 2>/dev/null | awk -v r=$1 '$1=="TcpRetransSegs" && r>0 {printf "%.4f", $2/r}'; }   # 客户端每请求重传数
bench(){ # $1=系统 $2=键集
  local j pids=() k=${#CLI[@]} t d0; local c=$(( PER_C / k )); cooldown; t=$(temp); nst0; d0=$(drops)
  for ((j = 0; j < k; j++)); do J=$j KEYS=/drug/keys-$2.txt taskset -c ${CLI[$j]} wrk -t1 -c$c -d${WRK_DUR}s --timeout 5s --latency -s /drug/keys.lua http://$URL/ > /tmp/w$j 2>&1 & pids+=($!); done
  ( sleep 2; cpus > /tmp/c0; sleep $(( WRK_DUR - 4 )); cpus > /tmp/c1; temp > /tmp/mid
    paste -d' ' /tmp/c0 /tmp/c1 | awk '$1>=4 {printf "%d=%d ", $1, 100*($5-$2)/($6-$3)}' > /tmp/cpu ) & pids+=($!)
  for j in "${pids[@]}"; do wait $j || true; done
  local req=$(cat /tmp/w? | awk '/requests in/{s+=$1} END{print s+0}') rps=$(cat /tmp/w? | awk '/Requests\/sec/{s+=$2} END{printf "%.0f", s}')
  local p99=$(cat /tmp/w? | awk '$1=="99%"{print $2}' | tr '\n' ',') p50=$(cat /tmp/w? | awk '$1=="50%"{print $2}' | tr '\n' ',') err=$(cat /tmp/w? | grep -hE 'Socket errors|Non-2xx' | tr '\n' ';')
  local cu=$(awk -v r=$rps '{for(i=1;i<=NF;i++){split($i,a,"="); if(a[1]<=5)s+=a[2]; if(a[1]>=8)c+=a[2]}} END{if(r>0) printf "cpu_us_server=%.2f cpu_us_all=%.2f", s*1e4/r, (s+c)*1e4/r}' /tmp/cpu)
  echo "RESULT $1 $2 rps=$rps p50=[$p50] p99=[$p99] $cu mem_mb=$(mem) cpu=[$(cat /tmp/cpu)] req=$req retrans_per_req=$(retr $req) tap_drop=$(( $(drops) - d0 )) err=[$err] t0=$t t1=$(cat /tmp/mid)"
}
if [ -n "${HOLD:-}" ]; then
  start $SYS && echo "HOLD $SYS $URL mem_mb=$(mem)"; touch /tmp/ready; sleep $HOLD; stop; exit 0
fi
for s in $SYS; do
  uncache; cooldown; start $s || { stop; continue; }
  for ks in ${KEYSETS:-drug search}; do bench $s $ks; done
  stop
done
