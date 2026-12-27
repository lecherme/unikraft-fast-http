/* 极速药品查询（Unikraft 端）：直接用 lwIP 回调接口，跑在 lwIP 线程里，监听 82 口。
 * 数据 drug.bin 由 -initrd 传入，原地使用；响应不拷贝，直接引用这块内存。 */
#include <lwip/tcp.h>
#include <lwip/mem.h>
#include <uk/plat/memory.h>
#include <uk/print.h>
#include "rawhttp.h"
#include "drug.h"
#define POLL 20			/* tcp_poll 间隔，半秒一格：10 秒 */
#define IDLE_KEEP 60		/* 空闲长连接保留 600 秒 */
#define IDLE_PART 3		/* 请求只发一半、或等对方关闭：30 秒 */
struct conn {
	struct pbuf *rx; uint32_t off;	/* 收到还没处理的数据；处理完才归还接收窗口 */
	char *part; uint32_t n, scan;	/* 跨包的半个请求，需要时才分配 REQ_MAX */
	const char *out; uint32_t left;	/* 还没交给 TCP 的响应 */
	uint8_t close, shut, eof, idle;
};

static void conn_free(struct conn *c)
{
	if (c->rx) pbuf_free(c->rx);
	if (c->part) mem_free(c->part);
	mem_free(c);
}
static void d_err(void *arg, err_t err) { (void)err; if (arg) conn_free(arg); }

static err_t finish(struct conn *c, struct tcp_pcb *pcb, int abort)
{
	tcp_arg(pcb, NULL); tcp_recv(pcb, NULL); tcp_sent(pcb, NULL); tcp_poll(pcb, NULL, 0); tcp_err(pcb, NULL);
	conn_free(c);
	if (abort || tcp_close(pcb) != ERR_OK) { tcp_abort(pcb); return ERR_ABRT; }
	return ERR_OK;
}

static void eat(struct conn *c, struct tcp_pcb *pcb, uint32_t n)	/* 只在当前 pbuf 内前进 */
{
	struct pbuf *q = c->rx;

	tcp_recved(pcb, n);
	c->off += n;
	if (c->off < q->len) return;
	c->rx = q->next; c->off = 0;
	q->next = NULL; q->tot_len = q->len;	/* 断链：后续节点的引用转给 c->rx */
	pbuf_free(q);
}

static err_t run(struct conn *c, struct tcp_pcb *pcb)
{
	struct res r; uint32_t used = 0, k;

	for (;;) {
		if (c->left) {
			uint32_t w = tcp_sndbuf(pcb);

			if (w > c->left) w = c->left;
			if (w > 0xffff) w = 0xffff;
			if (!w || tcp_write(pcb, c->out, w, w < c->left ? TCP_WRITE_FLAG_MORE : 0) != ERR_OK)
				return ERR_OK;	/* 发送缓冲满了：等 sent / poll 再继续，期间不处理新请求 */
			c->out += w; c->left -= w;
			continue;
		}
		if (c->close) {	/* 先只关发送方向，丢弃后续输入，等对方关；否则对方可能收不到错误响应 */
			if (!c->shut) { if (tcp_shutdown(pcb, 0, 1) != ERR_OK) return ERR_OK; c->shut = 1; }
			while (c->rx) eat(c, pcb, c->rx->len - c->off);
			return c->eof ? finish(c, pcb, 0) : ERR_OK;
		}
		if (!c->rx) return c->eof ? finish(c, pcb, 0) : ERR_OK;
		if (c->off == c->rx->len) { eat(c, pcb, 0); continue; }	/* 空 pbuf */
		const char *b = (const char *)c->rx->payload + c->off; k = c->rx->len - c->off;
		if (!c->n) {
			used = http_next(b, k, &c->scan, &r);
			if (used) eat(c, pcb, used);
		}
		if (c->n || !used) {
			uint32_t old = c->n;

			if (!c->part && !(c->part = mem_malloc(REQ_MAX))) return finish(c, pcb, 1);
			if (k > REQ_MAX - old) k = REQ_MAX - old;
			memcpy(c->part + old, b, k);
			used = http_next(c->part, old + k, &c->scan, &r);
			if (!used) { if (!old) c->idle = 0; c->n = old + k; eat(c, pcb, k); continue; }
			c->n = 0; c->scan = 0;
			eat(c, pcb, used - old);
		}
		c->out = r.p; c->left = r.len; c->close = r.close;
	}
}

static err_t d_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
	struct conn *c = arg;

	(void)err;
	if (!c->n && !c->close) c->idle = 0;	/* 半个请求从头计时，慢慢挤字节不能续命 */
	if (!p) c->eof = 1;
	else if (c->rx) pbuf_cat(c->rx, p);
	else { c->rx = p; c->off = 0; }
	return run(c, pcb);
}
static err_t d_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
	struct conn *c = arg;

	(void)len;
	c->idle = 0;
	return c->left || c->close || c->eof ? run(c, pcb) : ERR_OK;
}
static err_t d_poll(void *arg, struct tcp_pcb *pcb)
{
	struct conn *c = arg;

	if (++c->idle >= (c->n || c->close || c->left ? IDLE_PART : IDLE_KEEP)) return finish(c, pcb, 1);
	return run(c, pcb);
}
static err_t d_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
	struct conn *c;

	(void)arg;
	if (err != ERR_OK || !pcb) return ERR_VAL;
	c = mem_malloc(sizeof(*c));
	if (!c) { tcp_abort(pcb); return ERR_ABRT; }
	memset(c, 0, sizeof(*c));
	tcp_arg(pcb, c); tcp_nagle_disable(pcb);
	tcp_recv(pcb, d_recv); tcp_sent(pcb, d_sent); tcp_poll(pcb, d_poll, POLL); tcp_err(pcb, d_err);
	return ERR_OK;
}

void rawhttp_start(void *arg)
{
	struct ukplat_memregion_desc *m; struct tcp_pcb *l;

	(void)arg;
	if (ukplat_memregion_find_initrd0(&m) < 0 || db_init((const void *)(m->vbase + m->pg_off), m->len)) {
		uk_pr_crit("drug: 没有找到有效的 drug.bin\n");
		return;
	}
	zl_rom_lo = db_base; zl_rom_hi = db_base + m->len;	/* 这段内存不变，网卡可以直接读 */
	l = tcp_new();
	if (!l || tcp_bind(l, IP_ADDR_ANY, 82) != ERR_OK) return;
	l = tcp_listen_with_backlog(l, 4096);
	if (l) tcp_accept(l, d_accept);
}
