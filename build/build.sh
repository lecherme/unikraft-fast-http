#!/bin/bash
# 编译内核到 build/out/kernel（IGB=1 时加上 igb 网卡驱动，输出 build/out/kernel-igb）
# 每次用全新的目录：在旧目录里改头文件不会触发重新编译
set -eu
cd "$(dirname "$0")"
n=kernel${IGB:+-igb}; w=work/$(date +%Y%m%d-%H%M%S); mkdir -p out $w; ln -s ../../src $w/src
cp src/catalog/library/nginx/1.25/Kraftfile $w/; [ -z "${IGB:-}" ] || sed -i "s/^    CONFIG_LIBPOSIX_FDTAB_MAXFDS:.*/&\n    CONFIG_LIBIGB: 'y'/" $w/Kraftfile
# LWIP_ZIP=文件：用已下载的 lwIP 源码包（fork-lwip 的 UNIKRAFT-2_1_x 分支），配合 NET=none 可离线编译
[ -z "${LWIP_ZIP:-}" ] || { mkdir -p $w/.unikraft/build/liblwip; cp "$LWIP_ZIP" $w/.unikraft/build/liblwip/UNIKRAFT-2_1_x.zip; }
docker run --rm --network ${NET:-bridge} -v "$PWD:/w" -w /w/$w ${IMG:-fast-http-build:1} \
  kraft build --no-prompt -K Kraftfile --log-type basic --no-cache --plat qemu --arch x86_64 -j ${J:-8} > $w/build.log 2>&1 || { tail -30 $w/build.log; exit 1; }
cp $w/.unikraft/build/nginx_qemu-x86_64 out/$n; cp $w/.unikraft/build/nginx_qemu-x86_64.dbg out/$n.dbg; ls -l out/$n
