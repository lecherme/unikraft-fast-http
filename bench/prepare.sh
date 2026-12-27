#!/bin/bash
# 由 $DATA/q.db 和 $DATA/query.py 生成三方共用的数据（接口见 sample/query.py）。没有自己的数据就先跑 python3 sample/make_db.py data
set -eu
cd "$(dirname "$0")/.."; DATA=$(realpath "${1:-data}")
[ -f "$DATA/q.db" ] && [ -f "$DATA/query.py" ] || { echo "$DATA 里要有 q.db 和 query.py"; exit 1; }
cp service/nginx-map.conf service/nginx-file.conf bench/keys.lua "$DATA/"
gcc -O2 -Wall -static -o "$DATA/uringdrug" service/uringdrug.c
python3 service/gen.py "$DATA"
tar -C "$DATA/www" -cf "$DATA/www.tar" .
