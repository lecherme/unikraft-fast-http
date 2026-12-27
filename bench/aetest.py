#!/usr/bin/env python3
"""Accept-Encoding 解析对照测试：drug.h 的 accept_gzip 与按 RFC 9110 语法独立写的正则逐条比对。
用法：aetest.py [轮数]。C 端每次放在紧贴末尾的堆块里，用 ASan / UBSan 编译，输入经管道传入。"""
import os, random, re, subprocess, sys, tempfile
here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../service"); n = int(sys.argv[1]) if len(sys.argv) > 1 else 1000000
C = '''#include <stdio.h>
#include <stdlib.h>
#include "drug.h"
int main(void){ int l; while ((l = getchar()) != EOF) { char *b = malloc(l ? l : 1); fread(b, 1, l, stdin); putchar('0' + accept_gzip(b, b + l)); free(b); } (void)request; (void)http_next; (void)db_init; return 0; }'''
exe = tempfile.mkdtemp() + "/ae"
subprocess.run(["gcc", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover", "-w", "-I", here, "-x", "c", "-", "-o", exe], input=C.encode(), check=True)
yes = re.compile(rb"gzip(?:[ \t]*;[ \t]*q=(?:0(?:\.(?=[0-9]*[1-9])[0-9]{1,3})|1(?:\.0{0,3})?))?\Z", re.I)
name = re.compile(rb"gzip(?:[ \t;]|\Z)", re.I)
def want(v):
    r = 0
    for e in v.split(b","):
        e = e.strip(b" \t")
        if name.match(e): r |= 1 if yes.match(e) else 2
    return r
tok = [b"gzip", b"GZip", b"gzip", b"br", b"*", b"identity", b"x-gzip", b"gzipx", b",", b",", b", ", b";", b";q=", b"; q=", b"q", b"=", b"0", b"1", b".", b"0.5", b"0.000", b"1.000", b"1.001", b"0.0001", b"9", b" ", b"\t", b"\xff", b"\x01", b"\"", b"Q=1"]
fix = [b"gzip", b"gzip, deflate, br, zstd", b"gzip;q=0", b"gzip;q=0.0", b"gzip;q=0.001", b"gzip;q=1", b"gzip;q=1.", b"gzip;q=0.", b"gzip ; q=1", b"", b",", b"*", b"gzip;", b"gzip;q", b"gzip;q=", b"gzip;q=0,gzip"]
random.seed(5); cs = fix + [b"".join(random.choice(tok) for _ in range(random.randint(0, 12))) for _ in range(n)]
cs = [c[:255] for c in cs]
out = subprocess.run([exe], input=b"".join(bytes([len(c)]) + c for c in cs), stdout=subprocess.PIPE, check=True).stdout
bad = [(c, o - 48, want(c)) for c, o in zip(cs, out) if o - 48 != want(c)]
assert len(out) == len(cs); print(f"{len(cs)} 条，接受 {out.count(b'1')}，拒绝 {out.count(b'2') + out.count(b'3')}，不一致 {len(bad)}", bad[:5]); sys.exit(bool(bad))
