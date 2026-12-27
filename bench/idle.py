#!/usr/bin/env python3
"""闲置后恢复测试：50 条长连接各发一次，全部闲置若干秒，再同时发，看最慢的一条。用法：idle.py 数据目录 主机 端口 [闲置秒数=310]"""
import select, socket, sys, time
w, host, port = sys.argv[1], sys.argv[2], int(sys.argv[3]); idle = int(sys.argv[4]) if len(sys.argv) > 4 else 310
ks = open(w + "/keys-search.txt").read().split()[:50]; cs = [socket.create_connection((host, port), 5) for _ in ks]
def burst():
    t = time.time(); left = {}
    for c, k in zip(cs, ks): c.sendall(f"GET {k} HTTP/1.1\r\nHost: a\r\nAccept-Encoding: gzip\r\n\r\n".encode()); left[c] = 1
    lat = []
    while left:
        r = select.select(list(left), [], [], 10)[0]
        if not r: break
        for c in r: c.recv(65536); del left[c]; lat.append((time.time() - t) * 1000)
    return f"回应 {len(lat)}/50，超过 100 ms 的 {sum(x > 100 for x in lat)}，最慢 {max(lat):.1f} ms"
print("闲置前", burst(), flush=True); time.sleep(idle); print(f"闲置 {idle} 秒后", burst())
