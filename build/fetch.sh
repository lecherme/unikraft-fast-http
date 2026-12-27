#!/bin/bash
# 取上游源码（固定版本）到 build/src/，打上 patches/ 里的补丁，放入服务代码和 igb 驱动。
# GIT=前缀 可以换成本地镜像。build/src/ 已存在就停下，不覆盖。
set -eu
cd "$(dirname "$0")"; top=$PWD/..; GIT=${GIT:-https://github.com/unikraft}
[ ! -e src ] || { echo "build/src 已存在，请先自己移走"; exit 1; }
mkdir src
get(){ git clone -q "$GIT/$1" src/$1; git -C src/$1 checkout -q $2; }
get unikraft      e5997419a9663a9595edf4aa57d721f37308fc8c
get lib-lwip      b12245d4a448f8aed069d28b1a9c27fdd72a6d25
get app-elfloader 0cd7a2b2c4d5ece85647c0c9903b50426e849420
get lib-libelf    c03d4ceb22a2b9e9799238f9c277a14284d313ad
get catalog       f1029456bf568ccce1d43912c00825b4e9fcefce
for d in unikraft lib-lwip; do for p in "$top"/patches/$d/*.patch; do echo "$d <- ${p##*/}"; git -C src/$d apply "$p"; done; done
cp "$top"/patches/lwip/*.patch src/lib-lwip/patches/   # lib-lwip 编译时会按文件名顺序打到 lwIP 源码上
cp "$top"/service/{drughttp.c,drug.h,rawhttp.h} src/lib-lwip/
mkdir src/unikraft/drivers/igb; cp "$top"/drivers/igb/* src/unikraft/drivers/igb/
# nginx 的编译配置和根目录配方：catalog 没有声明许可证，所以本仓库只放改动，原文件由使用者自己下载
git -C src/catalog apply --unidiff-zero "$top"/patches/catalog/*.patch
echo '<!doctype html><title>ok</title>ok' > src/catalog/library/nginx/1.25/wwwroot/index.html
