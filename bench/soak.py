#!/usr/bin/env python3
"""低负载稳定性测试。用法：soak.py 数据目录 主机 端口 分钟
50 条长连接各自随机停顿后发请求（约 500 次/秒），另外每秒新建 5 条短连接；每 5 分钟全部静默 40 秒再恢复，专门试「闲下来之后还收不收包」。
每个响应都和 drug.bin 里的字节逐一比对；5 秒没回应、断开或内容不符都算失败。每分钟打印一行。"""
import asyncio, mmap, os, random, struct, sys, time, urllib.parse
w, host, port, mins = sys.argv[1], sys.argv[2], int(sys.argv[3]), float(sys.argv[4])
f = os.open(w + "/drug.bin", os.O_RDONLY); m = mmap.mmap(f, 0, prot=mmap.PROT_READ); n = struct.unpack("<I", m[4:8])[0]
random.seed(1); t0 = time.time(); end = t0 + mins * 60; st = dict(ok=0, bad=0, slow=0.0, new=0); tot = [0, 0]
def quiet(): return (time.time() - t0) % 300 > 260
def pick():
    while True:
        i = random.randrange(n); _, off, kl, zl, rl = struct.unpack("<IIHHI", m[16 + 16 * i:32 + 16 * i])
        if kl: break
    z = random.random() < .8; k = m[off:off + kl]; a = off + kl + (0 if z else zl); want = m[a:a + (zl if z else rl)]
    return b"GET " + urllib.parse.quote(k).encode() + b" HTTP/1.1\r\nHost: a\r\n" + (b"Accept-Encoding: gzip, deflate, br, zstd\r\n" if z else b"") + b"\r\n", want
async def ask(r, wr):
    q, want = pick(); t = time.time(); wr.write(q); got = await asyncio.wait_for(r.readexactly(len(want)), 5)
    st["slow"] = max(st["slow"], time.time() - t)
    if got != want: raise ValueError("内容不符 " + q[:80].decode())
    st["ok"] += 1
def fail(who, e): st["bad"] += 1; print(f"{time.time()-t0:.0f}s 失败 {who} {type(e).__name__} {e}", flush=True)
async def once(count):
    wr = None
    try:
        r, wr = await asyncio.wait_for(asyncio.open_connection(host, port), 5); st["new"] += 1
        while count and time.time() < end:
            if quiet(): await asyncio.sleep(1); continue
            await ask(r, wr); count -= 1
            if count: await asyncio.sleep(random.expovariate(10))
    except Exception as e: fail("长连接" if count > 1 else "短连接", e); await asyncio.sleep(1)
    finally:
        if wr: wr.close()
async def keep():
    while time.time() < end: await once(1 << 40)
async def short():
    while time.time() < end:
        if not quiet(): asyncio.create_task(once(1))
        await asyncio.sleep(.2)
async def report():
    i = 0
    while time.time() < end:
        await asyncio.sleep(60); i += 1; tot[0] += st["ok"]; tot[1] += st["bad"]
        print(f"第 {i} 分钟：成功 {st['ok']}，失败 {st['bad']}，新建连接 {st['new']}，最慢 {st['slow']*1000:.1f} ms", flush=True); st.update(ok=0, bad=0, slow=0.0, new=0)
async def main(): await asyncio.gather(*[keep() for _ in range(50)], short(), report())
asyncio.run(main()); tot[0] += st["ok"]; tot[1] += st["bad"]
print(f"合计：{(time.time()-t0)/60:.0f} 分钟，成功 {tot[0]}，失败 {tot[1]}"); sys.exit(bool(tot[1]))
