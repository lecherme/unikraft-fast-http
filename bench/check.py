#!/usr/bin/env python3
"""端到端检查。用法：check.py 数据目录 主机 端口 [content]
内容：随机抽编码和药名各 1500 个，原文和压缩各取一次，解压后和 query.py 现算的结果逐条比对，压缩字节还要和 drug.bin 里的一样；再查各种 Accept-Encoding 写法（content = 只做这两项，用于 nginx）。健壮性：分段、流水线、超长、畸形、慢读、突然断开。"""
import gzip, json, mmap, os, random, socket, struct, sys, time, urllib.parse
w, host, port = sys.argv[1], sys.argv[2], int(sys.argv[3]); only = "content" in sys.argv
sys.path.insert(0, w); import sqlite3, query
db = sqlite3.connect(f"file:{w}/q.db?mode=ro&immutable=1", uri=True)
bad = 0
def ok(n, c, d=""):
    global bad
    if not c: bad += 1
    print("通过" if c else "失败", n, d, flush=True)
def con():
    s = socket.create_connection((host, port), 5); s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1); return s
class R:
    def __init__(s, k): s.k, s.b = k, b""
    def one(s):
        while b"\r\n\r\n" not in s.b:
            x = s.k.recv(65536)
            if not x: return None
            s.b += x
        h, s.b = s.b.split(b"\r\n\r\n", 1); n = int([l for l in h.split(b"\r\n") if l.lower().startswith(b"content-length:")][0].split(b":")[1])
        while len(s.b) < n:
            x = s.k.recv(65536)
            if not x: return None
            s.b += x
        r, s.b = s.b[:n], s.b[n:]; return int(h.split()[1]), h, r
    def eof(s):
        try: return s.b == b"" and s.k.recv(1) == b""
        except ConnectionResetError: return False
q = lambda p, ae=None: ("GET " + urllib.parse.quote(p) + " HTTP/1.1\r\nHost: a\r\n" + (f"Accept-Encoding: {ae}\r\n" if ae is not None else "") + "\r\n").encode()
BR = "gzip, deflate, br, zstd"; bin = mmap.mmap(os.open(w + "/drug.bin", os.O_RDONLY), 0, prot=mmap.PROT_READ); nslot = struct.unpack("<I", bin[4:8])[0]
def packed(p):   # drug.bin 里这个键的压缩正文
    k = p.encode(); h = 2166136261
    for x in k: h = (h ^ x) * 16777619 & 0xffffffff
    i = h & (nslot - 1)
    while True:
        a, off, kl, zl, rl = struct.unpack("<IIHHI", bin[16 + 16 * i:32 + 16 * i])
        if bin[off:off + kl] == k: return bin[off + kl:off + kl + zl].split(b"\r\n\r\n", 1)[1]
        i = (i + 1) & (nslot - 1)
def hd(h): return {l.split(b":", 1)[0].lower(): l.split(b":", 1)[1].strip() for l in h.split(b"\r\n")[1:]}
def plain(h, b): return b"content-encoding" not in hd(h) and hd(h).get(b"vary") == b"Accept-Encoding"
def zipped(h, b): return hd(h).get(b"content-encoding") == b"gzip" and hd(h).get(b"vary") == b"Accept-Encoding" and b[:2] == b"\x1f\x8b"
random.seed(int(os.environ.get("SEED", "20261227")))
codes = [r[0] for r in db.execute("SELECT goodsCode FROM drugs")]; names = [r[0] for r in db.execute("SELECT DISTINCT registeredProductName FROM drugs")]
skip = {x[8:] for x in json.load(open(w + "/nginx-skip.json"))} if only else set()
names = [n for n in names if n == n.strip() and n not in skip]
top = [r[0] for r in db.execute("SELECT registeredProductName FROM drugs GROUP BY 1 ORDER BY count(*) DESC LIMIT 100")]
cs = random.sample(codes, 1500) + [r[0] for r in db.execute("SELECT goodsCode FROM gone")]; ns = top + random.sample(names, 1400)
s = con(); r = R(s); diff = 0
for p, want in [("/drug/" + c, query.get_drug(db, c)) for c in cs] + [("/search/" + n, query.search_drug(db, n)) for n in ns]:
    s.sendall(q(p)); st, h, b = r.one()
    s.sendall(q(p, BR)); st2, h2, z = r.one()
    if st != 200 or not plain(h, b) or json.loads(b) != want or st2 != 200 or not zipped(h2, z) or json.loads(gzip.decompress(z)) != want or z != packed(p): diff += 1; print("不一致", p, st, st2) if diff < 5 else None
ok(f"内容一致（原文、压缩各一次）：编码 {len(cs)} 个 + 药名 {len(ns)} 个", diff == 0, f"不一致 {diff}")
G = q("/drug/" + codes[7]); W = query.get_drug(db, codes[7])
wrong = []
for ae, z in [(None, 0), ("gzip", 1), ("GZIP", 1), (BR, 1), ("br,gzip", 1), ("deflate, gzip;q=1.0, *;q=0.5", 1), ("gzip; q=0.5", 1), ("gzip;q=0.001", 1), (",,gzip,,", 1), ("gzip;q=0", 0), ("gzip;q=0.000", 0), ("gzip;q=0.0001", 0),
              ("gzip;q=2", 0), ("gzip;q=", 0), ("gzip;", 0), ("gzip;x=1", 0), ("identity", 0), ("*", 0), ("xgzip", 0), ("x-gzip", 0), ("gzipx", 0), ("gzip deflate", 0), ("", 0), ("br, zstd", 0)]:
    for p, v in (("/drug/" + codes[7], W), ("/search/" + ns[0], query.search_drug(db, ns[0]))):
        s.sendall(q(p, ae)); st, h, b = r.one()
        if st != 200 or not (zipped if z else plain)(h, b) or json.loads(gzip.decompress(b) if z else b) != v: wrong.append(ae)
ok("Accept-Encoding 24 种写法", not wrong, wrong)
if not only:
    def t(n, data, st, close=None):
        k = con(); k.sendall(data); x = R(k); got = x.one()
        ok(n, got and got[0] == st and (b"keep-alive" not in got[1] or not close) and (not close or x.eof()), got and (got[0], got[2][:60].decode()))
        k.close()
    t("小写编码", q("/drug/" + codes[7].lower()), 200, False); t("查不到的编码", q("/drug/XA00000000"), 404, False)
    t("没预先算的词", q("/search/胶囊"), 501, False); t("其他地址", q("/"), 404, False)
    t("接受 gzip 但查不到", q("/drug/XA00000000", BR), 404, False); t("接受 gzip 但没预先算", q("/search/胶囊", BR), 501, False)
    k = con(); x = R(k); k.sendall(b"".join(q("/drug/" + codes[i], BR if i % 2 else None) for i in range(50))); good = True
    for i in range(50): st, h, b = x.one(); good &= (zipped if i % 2 else plain)(h, b) and json.loads(gzip.decompress(b) if i % 2 else b) == query.get_drug(db, codes[i])
    ok("流水线里压缩和原文交替 50 个", good); k.close()
    t("Accept-Encoding 里有空字节", G[:-2] + b"Accept-Encoding: gz\0ip\r\n\r\n", 400, True)
    k = con(); x = R(k); k.sendall(G[:-2] + b"Accept-Encoding: br\r\naccept-encoding: gzip\r\n\r\n" + G[:-2] + b"Accept-Encoding: gzip\r\nAccept-Encoding: gzip;q=0\r\n\r\n"); a = x.one(); b = x.one()
    ok("分成两行的 Accept-Encoding；其中一行拒绝就不压缩", zipped(*a[1:]) and plain(*b[1:])); k.close()
    t("%zz", b"GET /drug/%zz HTTP/1.1\r\nHost: a\r\n\r\n", 400, True); t("乱码", bytes(range(128, 256)) * 3, 400, True)
    t("POST 带正文", b"POST /drug/x HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\n\r\nabc", 413, True); t("DELETE", b"DELETE / HTTP/1.1\r\nHost: a\r\n\r\n", 405, True)
    t("chunked", b"GET / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n", 413, True); t("缺 Host", b"GET / HTTP/1.1\r\n\r\n", 400, True)
    t("HTTP/2.0", b"GET / HTTP/2.0\r\nHost: a\r\n\r\n", 505, True); t("超长头部 10 KB", b"GET / HTTP/1.1\r\nHost: a\r\nX: " + b"a" * 10000, 431, True)
    t("超长地址 3 KB", b"GET /" + b"a" * 3000 + b" HTTP/1.1\r\nHost: a\r\n\r\n", 404, False); t("要求关闭", G[:-2] + b"Connection: close\r\n\r\n", 200, True); t("HTTP/1.0", b"GET / HTTP/1.0\r\n\r\n", 404)
    k = con(); x = R(k)
    for c in G: k.sendall(bytes([c])); time.sleep(.0005)
    a = x.one(); ok("逐字节到达", a[0] == 200 and json.loads(a[2]) == W)
    mix = [("/drug/" + codes[i], query.get_drug(db, codes[i])) for i in range(0, 5000, 100)]
    k.sendall(b"".join(q(p) for p, _ in mix)); ok("流水线 50 个，顺序和内容", all(json.loads(x.one()[2]) == w for _, w in mix))
    data = b"".join(q(p) for p, _ in mix); i = 0
    while i < len(data): n = random.randint(1, 90); k.sendall(data[i:i + n]); i += n; time.sleep(.0002)
    ok("流水线 + 随机切分", all(json.loads(x.one()[2]) == w for _, w in mix)); k.close()
    k = con(); k.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096); big = q("/search/" + top[0]); W2 = query.search_drug(db, top[0])
    k.sendall(big * 40); time.sleep(1.5); x = R(k); ok("慢读：先积压 40 个大响应再读", all(json.loads(x.one()[2]) == W2 for _ in range(40))); k.close()
    good = 0
    for i in range(12):   # 小接收缓冲 + 边停边读：逼出零窗口、丢段重传
        k = socket.socket(); k.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, [2048, 4096, 9000, 20000][i % 4]); k.settimeout(8); k.connect((host, port)); k.sendall(big * 25); x = R(k); g = 0
        for j in range(25):
            if j % 6 == 0: time.sleep(.15)
            g += json.loads(x.one()[2]) == W2
        good += g == 25; k.close()
    ok("小缓冲反复停顿 12 轮", good == 12, good)
    k = con(); k.sendall(G); k.shutdown(socket.SHUT_WR); x = R(k); a = x.one(); ok("客户端先关发送方向", a and a[0] == 200 and x.eof())
    k = con(); k.sendall(G * 3 + b"garbage\r\n\r\n" + G); x = R(k); a = [x.one() for _ in range(4)]; ok("好请求后跟坏请求", [y and y[0] for y in a] == [200, 200, 200, 400] and x.eof())
    for i in range(3000):
        k = con(); m = i % 4
        if m == 1: k.sendall(G[:20])
        elif m == 2: k.sendall(big * 5)
        elif m == 3: k.sendall(os.urandom(200))
        if i % 2: k.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        k.close()
    s.sendall(G); a = r.one(); ok("3000 次半途断开后，老连接仍正常", a and json.loads(a[2]) == W)
    k = con(); k.sendall(G); ok("新连接也正常", R(k).one()[0] == 200)
print("全部通过" if not bad else f"{bad} 项失败"); sys.exit(bool(bad))
