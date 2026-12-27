/* 解析器随机测试：正常、变异、随机字节，随机切分；数据放在紧贴末尾的堆块里，配合 ASan/UBSan 查越界。
 * 同一串字节不论怎么切分，得到的响应序列必须相同。用法：fuzz drug.bin 轮数 */
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "drug.h"
static uint64_t x = 88172645463325252ull;
static uint32_t rnd(uint32_t n) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; return n ? x % n : 0; }
static int feed(const char *in, uint32_t len, int split, const char **out)	/* 和两个服务端同样的拼包逻辑 */
{
	char part[REQ_MAX]; uint32_t n = 0, scan = 0, pos = 0; int k = 0;
	while (pos < len) {
		uint32_t seg = split ? 1 + rnd(split) : len; if (seg > len - pos) seg = len - pos;
		char *b0 = malloc(seg), *b = b0; memcpy(b, in + pos, seg); pos += seg;
		while (seg) {
			struct res r; uint32_t used;
			if (!n && (used = http_next(b, seg, &scan, &r))) { b += used; seg -= used; }
			else {
				uint32_t old = n, c = seg < REQ_MAX - old ? seg : REQ_MAX - old;
				memcpy(part + old, b, c); char *t = malloc(old + c); memcpy(t, part, old + c);
				used = http_next(t, old + c, &scan, &r); free(t);
				if (!used) { n = old + c; b += c; seg -= c; continue; }
				if (used <= old) abort();
				b += used - old; seg -= used - old; n = 0; scan = 0;
			}
			out[k++] = r.p;
			if (r.close || k == 64) { free(b0); return k; }
		}
		free(b0);
	}
	return k;
}
int main(int c, char **v)
{
	int fd = open(v[1], O_RDONLY); struct stat sb; fstat(fd, &sb);
	if (db_init(mmap(0, sb.st_size, PROT_READ, MAP_SHARED, fd, 0), sb.st_size)) return 1;
	static char path[KEY_MAX], ok[KEY_MAX + 64]; uint32_t k0 = 0;	/* 数据里的第一个编码 */
	while (!db_slot[k0].klen || memcmp(db_base + db_slot[k0].off, "/drug/", 6)) k0++;
	memcpy(path, db_base + db_slot[k0].off, db_slot[k0].klen);
	snprintf(ok, sizeof(ok), "GET %s HTTP/1.1\r\nHost: a\r\n\r\n", path); const uint32_t okn = strlen(ok);
	const char *tok[] = { "GET ", "POST ", path, "/search/%E8%88%92", "%", "%zz", " HTTP/1.1\r\n", " HTTP/1.0\r\n", " HTTP/9.9\r\n", "Host: a\r\n", "host:\r\n", "Connection: close\r\n",
		"Accept-Encoding: gzip\r\n", "accept-encoding:", "gzip", ";q=0", ";q=", ",", " ", "Content-Length: 5\r\n", "Content-Length: 0\r\n", "Transfer-Encoding: chunked\r\n", ": x\r\n", " fold\r\n", "\r\n", "\r", "\n", "\0", "\xff", "?", "X-A: ", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" };
	long cnt = 0, hist[R_N + 1] = {0};
	for (long i = 0; i < atol(v[2]); i++) {
		static char in[20000]; uint32_t n = 0; int kind = rnd(4), m = 1 + rnd(kind == 3 ? 400 : 30);
		while (m-- && n < 19000) {
			if (kind == 0) in[n++] = rnd(256);
			else if (kind == 1 || (kind == 2 && rnd(3))) { memcpy(in + n, ok, okn); n += okn; }
			else { int t = rnd(sizeof(tok) / sizeof(*tok)); uint32_t l = strlen(tok[t]); if (!l) l = 1; memcpy(in + n, tok[t], l); n += l; }
		}
		if (kind == 1) for (m = rnd(4); m--;) in[rnd(n)] = rnd(256);
		const char *a[65], *b[65]; int ka = feed(in, n, 0, a), kb = feed(in, n, 1 + rnd(50), b);
		if (ka != kb || memcmp(a, b, ka * sizeof(*a))) { printf("切分结果不一致 轮 %ld：%d / %d\n", i, ka, kb); return 1; }
		for (int j = 0; j < ka; j++) { int f; for (f = 0; f < R_N && a[j] != fixed_res[f].p; f++); hist[f]++; cnt++; }
	}
	printf("%s 轮通过，响应 %ld 个；各类：", v[2], cnt); for (int f = 0; f <= R_N; f++) printf(" %ld", hist[f]); puts("（最后一个是 200）");
	return 0;
}
