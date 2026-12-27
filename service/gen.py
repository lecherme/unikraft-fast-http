#!/usr/bin/env python3
"""把 q.db 预先算成内存表 drug.bin，并给 nginx 生成同样内容。
用法：gen.py 工作目录（里面要有 q.db、query.py，接口见 sample/query.py）
产物：drug.bin（我们的服务用）、www/（nginx 文件方案，*.gz）、map-*.conf（nginx 内存 map 方案，map-z.conf 是压缩内容）、keys-{drug,search}.txt（压测用的键）
收录：全部医保编码（含已下架的 gone），全部不同的注册药名（registeredProductName，≥2 字）各前 20 条。内容直接调用 query.py 得到。
drug.bin：16 字节头 {magic, 槽数, 0, 0}；槽 {u32 hash, u32 偏移, u16 键长, u16 压缩响应长, u32 原文响应长}；数据区依次是 键 + 压缩的完整响应 + 原文的完整响应。
三方用的是同一份 gzip 字节（zlib 9 级，每条单独压）。"""
import json, os, random, sqlite3, struct, sys, time, urllib.parse, zlib
w = sys.argv[1]; sys.path.insert(0, w); os.chdir(w)
import query
db = sqlite3.connect("file:q.db?mode=ro", uri=True)
J = lambda o: json.dumps(o, ensure_ascii=False, separators=(",", ":")).encode()
CT = "application/json; charset=utf-8"

def fnv(b):
    h = 2166136261
    for x in b: h = (h ^ x) * 16777619 & 0xffffffff
    return h

# 不写 Connection: keep-alive（HTTP/1.1 默认就是），否则客户端要求关闭时，预先拼好的头会自相矛盾
upd = db.execute("SELECT v FROM meta WHERE k='updated'").fetchone()[0]
t = time.time()
codes = [r[0] for r in db.execute("SELECT goodsCode FROM drugs UNION SELECT goodsCode FROM gone")]
names = [r[0] for r in db.execute("SELECT DISTINCT registeredProductName FROM drugs WHERE registeredProductName IS NOT NULL ORDER BY 1")]
skip = [n for n in names if n != n.strip() or "error" in query.search_drug(db, n)]
names = [n for n in names if n not in set(skip)]
print(f"编码 {len(codes)}，药名 {len(names)}，跳过 {len(skip)} 个：{skip[:5]}")
body = [("/drug/" + c, J(query.get_drug(db, c))) for c in codes]
body += [("/search/" + n, J(query.search_drug(db, n))) for n in names]
nd = len(codes)
# nginx 的 map 合并相同的值时用 strncmp，遇到 0 字节就停，会把长度相同的不同内容当成一条。
# 所以 gzip 头里不留 0：标志位置 1（只表示「内容是文本」），时间戳填每条不同的非零序号；解压结果不受影响
DIG = bytes(x for x in range(1, 256) if x not in b'$"\\')
def gz(b, i):
    c = zlib.compressobj(9, zlib.DEFLATED, 31, 9); z = c.compress(b) + c.flush(); assert z[:8] == b"\x1f\x8b\x08" + bytes(5)
    return z[:3] + b"\x01" + bytes(DIG[i // len(DIG) ** j % len(DIG)] for j in range(4)) + z[8:]
body = [(k, b, gz(b, i)) for i, (k, b) in enumerate(body)]
for nme, part in (("编码", body[:nd]), ("药名", body[nd:])):
    print(f"{nme}：平均 {sum(len(b) for _, b, _ in part)/len(part):.0f} -> 压缩后 {sum(len(z) for _, _, z in part)/len(part):.0f} 字节，变大的 {sum(len(z) >= len(b) for _, b, z in part)} 条")
print(f"算完用时 {time.time()-t:.0f} 秒")

slots = 1
while slots < len(body) * 1.5: slots *= 2
tab = [None] * slots; out = bytearray(); base = 16 + 16 * slots
for k, b, z in body:
    kb = k.encode(); head = lambda n, e="": f"HTTP/1.1 200 OK\r\nServer: zero\r\nContent-Type: {CT}\r\n{e}Vary: Accept-Encoding\r\nContent-Length: {n}\r\nX-Data-Updated: {upd}\r\n\r\n".encode()
    zr = head(len(z), "Content-Encoding: gzip\r\n") + z; r = head(len(b)) + b
    h = fnv(kb); i = h & (slots - 1)
    while tab[i]: i = (i + 1) & (slots - 1)
    tab[i] = (h, base + len(out), len(kb), len(zr), len(r)); out += kb + zr + r
with open("drug.bin", "wb") as f:
    f.write(struct.pack("<4sIII", b"DRG2", slots, 0, 0))
    f.write(b"".join(struct.pack("<IIHHI", *(s or (0, 0, 0, 0, 0))) for s in tab)); f.write(out)
print(f"drug.bin {os.path.getsize('drug.bin')/1e6:.0f} MB；编码正文 {sum(len(b) for _, b, _ in body[:nd])/1e6:.0f} MB；药名正文 {sum(len(b) for _, b, _ in body[nd:])/1e6:.0f} MB")

for k, b, z in body:
    if k.count("/") > 2: continue   # 药名里带 / 的不生成文件（会和目录重名），压测的键里也不用
    p = "www" + k + ".gz"; os.makedirs(os.path.dirname(p), exist_ok=True); open(p, "wb").write(z)
# nginx 配置里一个字符串最长约 4 KB，药名结果拆成几段；引号和反斜杠要转义
assert not any(b"$" in b for _, b, _ in body), "正文里有 $，nginx 会当成变量"
def cut(b, n=3700):
    s = b.decode(); o = [""]; size = 0
    for ch in s:
        e = {"\\": "\\\\", '"': '\\"'}.get(ch, ch); l = len(e.encode())
        if size + l > n: o.append(""); size = 0
        o[-1] += e; size += l
    return o
# nginx 的 map 不分大小写：只差大小写的药名放不进去，去掉（压测的键里也不用；我们的服务里都有）
from collections import Counter
low = Counter(k.lower() for k, _, _ in body); dup = {k for k, _, _ in body if low[k.lower()] > 1}
print(f"只差大小写、nginx map 放不下的 {len(dup)} 个：{sorted(dup)}")
json.dump(sorted(dup), open("nginx-skip.json", "w"), ensure_ascii=False)
parts = [cut(b) for _, b, _ in body]
np = 4; assert max(map(len, parts)) <= np   # nginx-map.conf 里固定 include 4 段
for i in range(np):
    with open(f"map-{i}.conf", "w") as f:
        for (k, _, _), p in zip(body, parts):
            if i < len(p) and k not in dup: f.write(f'"{k}" "{p[i]}";\n')
print("map 段数", np)
# 压缩内容是二进制：转义引号和反斜杠；nginx 没法转义 $，用值为 $ 的变量 ${d} 代替
with open("map-z.conf", "wb") as f:
    for k, _, z in body:
        e = z.replace(b"\\", b"\\\\").replace(b'"', b'\\"').replace(b"$", b"${d}"); assert len(e) < 3900
        if k not in dup: f.write(b'"' + k.encode() + b'" "' + e + b'";\n')
q = lambda s: urllib.parse.quote(s, safe="/")
random.seed(7)
for nme, part in (("drug", body[:nd]), ("search", body[nd:])):
    ks = [q(k) for k, _, _ in part if k.count('/') == 2 and k not in dup]; random.shuffle(ks); open(f"keys-{nme}.txt", "w").write("\n".join(ks) + "\n")
