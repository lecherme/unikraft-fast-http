#!/usr/bin/env python3
"""生成一份编造的示例数据，用来跑通流程，里面没有真实药品。用法：make_db.py 数据目录 [编码数=20000]
数据量和内容长短都和正式测试不同，跑出来的速度不能和 RESULTS.md 比。"""
import os, random, shutil, sqlite3, sys
w = sys.argv[1]; n = int(sys.argv[2]) if len(sys.argv) > 2 else 20000
os.makedirs(w, exist_ok=True); p = os.path.join(w, "q.db")
if os.path.exists(p): sys.exit(p + " 已存在")
random.seed(1); db = sqlite3.connect(p)
db.executescript("CREATE TABLE drugs(goodsCode TEXT PRIMARY KEY, registeredProductName TEXT, spec TEXT, company TEXT); CREATE INDEX n ON drugs(registeredProductName); CREATE TABLE gone(goodsCode TEXT); CREATE TABLE meta(k TEXT, v TEXT)")
names = [f"示例药{i:05d}{random.choice(['片', '注射液', '颗粒'])}" for i in range(max(2000, n // 10))]
rows = [(f"XDEMO{i:015d}", names[i] if i < len(names) else random.choice(names), f"{random.randint(1, 500)}mg×{random.randint(1, 100)}", f"示例企业{random.randint(1, 3000)}（编造的数据）") for i in range(n)]
db.executemany("INSERT INTO drugs VALUES (?,?,?,?)", rows)
db.executemany("INSERT INTO gone VALUES (?)", [(f"XGONE{i:015d}",) for i in range(10)])
db.execute("INSERT INTO meta VALUES ('updated', '2000-01-01')"); db.commit()
shutil.copy(os.path.join(os.path.dirname(os.path.abspath(__file__)), "query.py"), w)
print(f"{p}：{n} 个编码，{len(names)} 个药名")
