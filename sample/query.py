"""示例查询模块，也说明 gen.py 和 check.py 需要的接口。换成自己的数据时，照这个接口写一份 query.py，和 q.db 放在一起。
q.db 至少要有：drugs(goodsCode, registeredProductName)、gone(goodsCode)（已下架的编码）、meta(k, v)（要有 k='updated'）。
get_drug / search_drug 返回可以转成 JSON 的字典；查不了的词返回带 "error" 的字典。"""

def _row(r): return {"goodsCode": r[0], "registeredProductName": r[1], "spec": r[2], "company": r[3]}

def get_drug(db, code):
    r = db.execute("SELECT * FROM drugs WHERE goodsCode = ?", (code.upper(),)).fetchone()
    if r: return {"drug": _row(r)}
    if db.execute("SELECT 1 FROM gone WHERE goodsCode = ?", (code.upper(),)).fetchone(): return {"drug": None, "gone": True}
    return {"error": "没有这个编码"}

def search_drug(db, name):
    if len(name) < 2: return {"error": "关键词至少 2 个字"}
    n = db.execute("SELECT count(*) FROM drugs WHERE registeredProductName = ?", (name,)).fetchone()[0]
    rows = db.execute("SELECT * FROM drugs WHERE registeredProductName = ? ORDER BY goodsCode LIMIT 20", (name,)).fetchall()
    return {"total": n, "results": [_row(r) for r in rows]}
