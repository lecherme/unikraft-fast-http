/* 极速药品查询：HTTP 解析 + 查表。Unikraft（drughttp.c）和 Linux（uringdrug.c）共用同一份代码。
 * 只认 GET、无正文的请求；响应都是预先拼好的整段内存，不拷贝。 */
#include <stdint.h>
#include <string.h>
#define REQ_MAX 4096	/* 请求头总长上限，超过回 431 */
#define KEY_MAX 512	/* 解码后的路径上限 */
struct slot { uint32_t hash, off; uint16_t klen, zlen; uint32_t rlen; };	/* off 处依次是：键、压缩响应、原文响应 */
struct res { const char *p; uint32_t len; int close; };
static const char *db_base;
static const struct slot *db_slot;
static uint32_t db_mask;

/* 固定响应：正文长度由宏算好，避免手写出错 */
static char fixed_buf[10][256];
static struct res fixed_res[10];
enum { R_NODRUG, R_UNSUP, R_NOPATH, R_BAD, R_METHOD, R_TOOLONG, R_BODY, R_VER, R_N };
static uint32_t put(char *d, const char *s) { uint32_t n = strlen(s); memcpy(d, s, n); return n; }
static void fixed(int i, const char *status, const char *body, int close)
{
	char *d = fixed_buf[i]; uint32_t n = 0, l = strlen(body); char num[4] = { '0' + l / 100, '0' + l / 10 % 10, '0' + l % 10, 0 };

	n += put(d + n, "HTTP/1.1 "); n += put(d + n, status);
	n += put(d + n, "\r\nServer: zero\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: ");
	n += put(d + n, l < 100 ? num + 1 : num);
	n += put(d + n, close ? "\r\nConnection: close\r\n\r\n" : "\r\nConnection: keep-alive\r\n\r\n");
	n += put(d + n, body);
	fixed_res[i] = (struct res){ d, n, close };
}

/* 成功返回 0。校验文件头和每个槽的范围，坏文件不会在查询时越界 */
static int db_init(const void *base, size_t len)
{
	uint32_t n, i;

	if (len < 16 || memcmp(base, "DRG2", 4)) return -1;
	memcpy(&n, (const char *)base + 4, 4);
	if (!n || (n & (n - 1)) || (uint64_t)n * 16 + 16 > len) return -1;
	db_base = base; db_slot = (const void *)((const char *)base + 16); db_mask = n - 1;
	uint32_t used = 0;
	for (i = 0; i < n; i++) {
		if ((uint64_t)db_slot[i].off + db_slot[i].klen + db_slot[i].zlen + db_slot[i].rlen > len) return -1;
		used += db_slot[i].klen != 0;
	}
	if (used == n) return -1;	/* 没有空槽，查不到时会死循环 */
	fixed(R_NODRUG, "404 Not Found", "{\"error\":\"没有这个医保编码\"}", 0);
	fixed(R_UNSUP, "501 Not Implemented", "{\"error\":\"暂不支持：这个词没有预先算好\"}", 0);
	fixed(R_NOPATH, "404 Not Found", "{\"error\":\"没有这个地址\"}", 0);
	fixed(R_BAD, "400 Bad Request", "{\"error\":\"请求格式不对\"}", 1);
	fixed(R_METHOD, "405 Method Not Allowed", "{\"error\":\"只支持 GET\"}", 1);
	fixed(R_TOOLONG, "431 Request Header Fields Too Large", "{\"error\":\"请求太长\"}", 1);
	fixed(R_BODY, "413 Content Too Large", "{\"error\":\"不接受请求正文\"}", 1);
	fixed(R_VER, "505 HTTP Version Not Supported", "{\"error\":\"只支持 HTTP/1.x\"}", 1);
	return 0;
}

/* 找回车，一次看 8 字节（Unikraft 自带的 memchr 是逐字节的）；不会读到 e 之后 */
static const char *find_cr(const char *p, const char *e)
{
	uint64_t w;

	for (; e - p >= 8; p += 8) {
		memcpy(&w, p, 8); w ^= 0x0d0d0d0d0d0d0d0dull;
		w = (w - 0x0101010101010101ull) & ~w & 0x8080808080808080ull;
		if (w) return p + (__builtin_ctzll(w) >> 3);
	}
	for (; p < e; p++) if (*p == '\r') return p;
	return 0;
}
static int same(const char *a, const char *b, uint32_t n)
{
	uint64_t x, y;

	for (; n >= 8; a += 8, b += 8, n -= 8) { memcpy(&x, a, 8); memcpy(&y, b, 8); if (x != y) return 0; }
	while (n--) if (*a++ != *b++) return 0;
	return 1;
}

static int hexv(unsigned char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	c |= 32;
	return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}
static int ieq(const char *a, uint32_t n, const char *low)	/* 不分大小写相等；low 是小写 */
{
	uint32_t i;

	for (i = 0; i < n; i++) if (!low[i] || (((unsigned char)a[i] | 32) != low[i] && a[i] != low[i])) return 0;
	return !low[n];
}

/* Accept-Encoding 的一行值 [v, e)：返回 1 = 接受 gzip，2 = 明确拒绝（q=0 或参数看不懂），0 = 没提。只认 gzip 这个名字，不认 * */
static int accept_gzip(const char *v, const char *e)
{
	int got = 0;

	while (v < e) {
		const char *c = memchr(v, ',', e - v), *p, *t; int d, nz;

		if (!c) c = e;
		t = c;
		while (v < t && (*v == ' ' || *v == '\t')) v++;
		while (t > v && (t[-1] == ' ' || t[-1] == '\t')) t--;
		for (p = v; p < t && *p != ';' && *p != ' ' && *p != '\t'; p++);
		if (ieq(v, p - v, "gzip")) {
			while (p < t && (*p == ' ' || *p == '\t')) p++;
			if (p == t) got |= 1;
			else {	/* 必须正好是 ;q=0[.ddd] 或 ;q=1[.000] */
				nz = 0;
				if (*p++ != ';') goto no;
				while (p < t && (*p == ' ' || *p == '\t')) p++;
				if (t - p < 3 || (*p | 32) != 'q' || p[1] != '=' || (p[2] != '0' && p[2] != '1')) goto no;
				d = p[2]; nz = d == '1'; p += 3;
				if (p < t && *p++ != '.') goto no;
				if (t - p > 3) goto no;
				for (; p < t; p++) {
					if (*p < '0' || *p > (d == '1' ? '0' : '9')) goto no;
					nz |= *p != '0';
				}
				if (nz) got |= 1; else {
no:					got |= 2;
				}
			}
		}
		v = c + 1;
	}
	return got;
}

static struct res lookup(const char *p, const char *e, int gz)	/* [p, e) 是原始目标 */
{
	char k[KEY_MAX]; uint32_t n = 0, h = 2166136261u, i; int drug;

	for (; p < e && *p != '?' && *p != '#'; p++) {
		unsigned char c = *p;
		if (c == '%') {
			int a, b;
			if (e - p < 3 || (a = hexv(p[1])) < 0 || (b = hexv(p[2])) < 0) return fixed_res[R_BAD];
			c = a << 4 | b; p += 2;
		}
		if (n == KEY_MAX) return fixed_res[R_NOPATH];
		k[n++] = c;
	}
	drug = n >= 6 && !memcmp(k, "/drug/", 6);
	if (!drug && !(n >= 8 && !memcmp(k, "/search/", 8))) return fixed_res[R_NOPATH];
	for (i = 0; i < n; i++) {
		if (drug && i >= 6 && k[i] >= 'a' && k[i] <= 'z') k[i] -= 32;	/* 编码不分大小写，同 query.py */
		h = (h ^ (unsigned char)k[i]) * 16777619u;
	}
	for (i = h & db_mask; db_slot[i].klen; i = (i + 1) & db_mask) {
		const struct slot *s = &db_slot[i];
		if (s->hash == h && s->klen == n && same(db_base + s->off, k, n)) {
			const char *a = db_base + s->off + n + (gz ? 0 : s->zlen); uint32_t l = gz ? s->zlen : s->rlen;
			for (i = 0; i < l; i += 64) __builtin_prefetch(a + i);	/* 后面马上要拷贝，先预读 */
			return (struct res){ a, l, 0 };
		}
	}
	return fixed_res[drug ? R_NODRUG : R_UNSUP];
}

/* 解析一个完整请求头 [b, e)，e 指向结尾空行之后 */
static struct res request(const char *b, const char *e)
{
	const char *p = b, *t, *te; struct res r; int close, host = 0, gz = 0;

	while (p < e && *p >= 'A' && *p <= 'Z') p++;
	if (p == b || *p != ' ') return fixed_res[R_BAD];
	int get = p - b == 3 && !memcmp(b, "GET", 3);
	t = ++p;
	while ((unsigned char)*p > ' ' && *p != 127) p++;	/* 一定会停在 \r 上 */
	te = p;
	if (te == t || *t != '/' || *p != ' ') return fixed_res[R_BAD];
	p++;
	if (e - p < 10 || memcmp(p, "HTTP/", 5) || p[6] != '.' || p[7] < '0' || p[7] > '9' || p[8] != '\r' || p[9] != '\n') return fixed_res[R_BAD];
	if (p[5] != '1') return fixed_res[R_VER];
	close = p[7] == '0';
	int v11 = !close;
	p += 10;
	while (*p != '\r') {	/* 逐行头部；最后的空行保证能停 */
		const char *n = p, *v, *l = find_cr(p, e);
		if (l[1] != '\n') return fixed_res[R_BAD];
		while ((unsigned char)*p > ' ' && *p != ':' && *p != 127) p++;
		if (p == n || *p != ':') return fixed_res[R_BAD];	/* 没有冒号、名字后有空格、折行都拒绝 */
		v = p + 1;
		while (v < l && (*v == ' ' || *v == '\t')) v++;
		const char *ve = l;
		while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
		if (memchr(v, '\n', ve - v) || memchr(v, 0, ve - v)) return fixed_res[R_BAD];
		switch (p - n) {
		case 4: if (ieq(n, 4, "host") && host++) return fixed_res[R_BAD]; break;
		case 10: if (ieq(n, 10, "connection")) { if (ieq(v, ve - v, "close")) close = 1; } break;
		case 14: if (ieq(n, 14, "content-length") && !(ve - v == 1 && *v == '0')) return fixed_res[R_BODY]; break;
		case 15: if (ieq(n, 15, "accept-encoding")) gz |= accept_gzip(v, ve); break;
		case 17: if (ieq(n, 17, "transfer-encoding")) return fixed_res[R_BODY]; break;
		}
		p = l + 2;
	}
	if (p + 2 != e || p[1] != '\n') return fixed_res[R_BAD];
	if (v11 && !host) return fixed_res[R_BAD];
	if (!get) return fixed_res[R_METHOD];
	r = lookup(t, te, gz == 1);
	r.close |= close;
	return r;
}

/* 从 b[0..len) 取一个请求。返回用掉的字节数；0 表示还不完整。
 * *scan 记住已经找过的位置，逐字节到达时不会反复从头找。出错时 r->close = 1，其余输入应丢弃。 */
static uint32_t http_next(const char *b, uint32_t len, uint32_t *scan, struct res *r)
{
	uint32_t i = *scan > 3 ? *scan - 3 : 0, m = len < REQ_MAX ? len : REQ_MAX;

	if (len && (b[0] < 'A' || b[0] > 'Z')) { *r = fixed_res[R_BAD]; return len; }	/* 乱码尽早拒绝 */
	while (i + 4 <= m) {
		const char *q = find_cr(b + i, b + m - 3);
		if (!q) break;
		if (q[1] == '\n' && q[2] == '\r' && q[3] == '\n') {
			*scan = 0; *r = request(b, q + 4);
			return q + 4 - b;
		}
		i = q - b + 1;
	}
	*scan = len;
	if (len >= REQ_MAX) { *r = fixed_res[R_TOOLONG]; return len; }
	return 0;
}
