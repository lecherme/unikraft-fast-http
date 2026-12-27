/* 极速药品查询（Linux io_uring 对照）：和 drughttp.c 共用 drug.h。每个 CPU 一个进程，SO_REUSEPORT，数据读进内存后共享。
 * 用法：uringdrug drug.bin 端口 CPU...
 * 用到：multishot accept / recv、共享缓冲环、注册文件、DEFER_TASKRUN（内核 ≥ 6.1）。同一连接同时只有一个 send，保证流水线响应不串。
 * 只作测速对照：没有空闲超时；一条连接积压超过 64 个响应就断开。 */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/io_uring.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "drug.h"
#define SQN 4096
#define NFILE 16384
#define NBUF 1024	/* 必须是 2 的幂 */
#define BUFSZ 2048
#define QN 64
enum { ACCEPT, RECV, SEND, CLOSE };	/* CLOSE 也用于 shutdown，完成事件都忽略 */
struct lc { char *part; uint32_t n, scan; struct res q[QN]; uint8_t qh, qn, busy, close, shut, eof; };
static struct lc *cn[NFILE];
static char bufs[NBUF][BUFSZ];
static int rfd;
static unsigned *sqhead, *sqtail, *cqhead, *cqtail, sqmask, cqmask, tail, submitted;
static struct io_uring_sqe *sqes;
static struct io_uring_cqe *cqes;
static void die(const char *m) { perror(m); exit(1); }
static void enter(unsigned wait)
{
	__atomic_store_n(sqtail, tail, __ATOMIC_RELEASE);
	int r = syscall(__NR_io_uring_enter, rfd, tail - submitted, wait, IORING_ENTER_GETEVENTS, 0, 0);
	if (r >= 0) submitted += r;
	else if (errno != EINTR && errno != EAGAIN && errno != EBUSY) die("io_uring_enter");
}
static struct io_uring_sqe *sqe(int op, int fd, int kind)
{
	while (tail - __atomic_load_n(sqhead, __ATOMIC_ACQUIRE) == SQN) enter(0);
	struct io_uring_sqe *s = &sqes[tail++ & sqmask];
	memset(s, 0, sizeof(*s));
	s->opcode = op; s->fd = fd; s->user_data = (unsigned long)kind << 32 | (unsigned)fd;
	return s;
}
static void arm_accept(int l)
{
	struct io_uring_sqe *s = sqe(IORING_OP_ACCEPT, l, ACCEPT);
	s->ioprio = IORING_ACCEPT_MULTISHOT; s->file_index = IORING_FILE_INDEX_ALLOC;
}
static void arm_recv(int slot)
{
	struct io_uring_sqe *s = sqe(IORING_OP_RECV, slot, RECV);
	s->ioprio = IORING_RECV_MULTISHOT; s->flags = IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
}
static void ring_init(void)
{
	struct io_uring_params p = { .cq_entries = 4 * SQN, .flags = IORING_SETUP_CQSIZE | IORING_SETUP_SINGLE_ISSUER |
		IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_NO_SQARRAY };
	rfd = syscall(__NR_io_uring_setup, SQN, &p);
	if (rfd < 0) die("io_uring_setup");
	char *r = mmap(0, p.cq_off.cqes + p.cq_entries * sizeof(*cqes), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, rfd, IORING_OFF_SQ_RING);
	sqes = mmap(0, SQN * sizeof(*sqes), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, rfd, IORING_OFF_SQES);
	if (r == MAP_FAILED || sqes == MAP_FAILED) die("mmap");
	sqhead = (void *)(r + p.sq_off.head); sqtail = (void *)(r + p.sq_off.tail); sqmask = SQN - 1;
	cqhead = (void *)(r + p.cq_off.head); cqtail = (void *)(r + p.cq_off.tail); cqmask = p.cq_entries - 1;
	cqes = (void *)(r + p.cq_off.cqes);
	struct io_uring_rsrc_register f = { .nr = NFILE, .flags = IORING_RSRC_REGISTER_SPARSE };
	if (syscall(__NR_io_uring_register, rfd, IORING_REGISTER_FILES2, &f, sizeof(f))) die("register files");
}
static void kick(int slot)	/* 有积压就发下一个；都发完了再处理关闭 */
{
	struct lc *c = cn[slot]; struct io_uring_sqe *s;

	if (c->busy) return;
	if (c->qn) {
		struct res *r = &c->q[c->qh];
		s = sqe(IORING_OP_SEND, slot, SEND);
		s->addr = (unsigned long)r->p; s->len = r->len; s->msg_flags = MSG_NOSIGNAL | MSG_WAITALL; s->flags = IOSQE_FIXED_FILE;
		c->busy = 1;
	} else if (c->eof) {
		/* 注册文件的真正关闭会被内核推迟，先 shutdown 让对方立刻看到断开 */
		s = sqe(IORING_OP_SHUTDOWN, slot, CLOSE); s->len = SHUT_RDWR; s->flags = IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
		s = sqe(IORING_OP_CLOSE, 0, CLOSE); s->file_index = slot + 1;
		free(c->part); free(c); cn[slot] = 0;
	} else if (c->close && !c->shut) {
		s = sqe(IORING_OP_SHUTDOWN, slot, CLOSE); s->len = c->close == 2 ? SHUT_RDWR : SHUT_WR; s->flags = IOSQE_FIXED_FILE;
		c->shut = 1;
	}
}
static void input(struct lc *c, const char *b, uint32_t len)
{
	struct res r; uint32_t used, k;

	while (len && !c->close) {
		if (!c->n && (used = http_next(b, len, &c->scan, &r))) { b += used; len -= used; }
		else {
			uint32_t old = c->n;
			if (!c->part && !(c->part = malloc(REQ_MAX))) die("malloc");
			k = len < REQ_MAX - old ? len : REQ_MAX - old;
			memcpy(c->part + old, b, k);
			used = http_next(c->part, old + k, &c->scan, &r);
			if (!used) { c->n = old + k; b += k; len -= k; continue; }
			b += used - old; len -= used - old; c->n = 0; c->scan = 0;
		}
		if (c->qn == QN) { c->close = 2; c->qn = c->busy; return; }
		c->q[(c->qh + c->qn++) % QN] = r;
		c->close = r.close;
	}
}
static void serve(int port, int cpu)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	int one = 1, l; cpu_set_t cs;
	struct rlimit rl = { NFILE * 2, NFILE * 2 };
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	CPU_ZERO(&cs); CPU_SET(cpu, &cs);
	if (sched_setaffinity(0, sizeof(cs), &cs)) die("affinity");
	setrlimit(RLIMIT_NOFILE, &rl);
	l = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(l, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
	setsockopt(l, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));	/* 新连接会继承 */
	if (bind(l, (void *)&a, sizeof(a)) || listen(l, 4096)) die("listen");
	ring_init();
	struct io_uring_buf_ring *br = mmap(0, NBUF * sizeof(struct io_uring_buf), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct io_uring_buf_reg reg = { .ring_addr = (unsigned long)br, .ring_entries = NBUF };
	if (syscall(__NR_io_uring_register, rfd, IORING_REGISTER_PBUF_RING, &reg, 1)) die("register buffers");
	unsigned short bt = 0;
#define GIVE(id) do { struct io_uring_buf *b = &br->bufs[bt++ & (NBUF - 1)]; b->addr = (unsigned long)bufs[id]; b->len = BUFSZ; b->bid = (id); } while (0)
	for (int i = 0; i < NBUF; i++) GIVE(i);
	__atomic_store_n(&br->tail, bt, __ATOMIC_RELEASE);
	arm_accept(l);
	for (;;) {
		enter(1);
		unsigned h = *cqhead, t = __atomic_load_n(cqtail, __ATOMIC_ACQUIRE);
		for (; h != t; h++) {
			struct io_uring_cqe *c = &cqes[h & cqmask];
			int kind = c->user_data >> 32, slot = (int)c->user_data;
			if (kind == ACCEPT) {
				if (c->res >= 0) { if (!(cn[c->res] = calloc(1, sizeof(struct lc)))) die("calloc"); arm_recv(c->res); }
				if (!(c->flags & IORING_CQE_F_MORE)) arm_accept(l);
			} else if (kind == RECV) {
				if (c->flags & IORING_CQE_F_BUFFER) {
					int id = c->flags >> IORING_CQE_BUFFER_SHIFT;
					if (c->res > 0) input(cn[slot], bufs[id], c->res);
					GIVE(id);
				}
				if (!(c->flags & IORING_CQE_F_MORE)) {
					if (c->res > 0 || c->res == -ENOBUFS) arm_recv(slot);
					else cn[slot]->eof = 1;
				}
				kick(slot);
			} else if (kind == SEND) {
				struct lc *n = cn[slot];
				n->busy = 0;
				if (c->res == (int)n->q[n->qh].len) { n->qh = (n->qh + 1) % QN; n->qn--; }
				else { n->qn = 0; n->close = 2; n->shut = 0; }	/* 发送失败：断开，等 RECV 收尾 */
				kick(slot);
			}
		}
		__atomic_store_n(cqhead, h, __ATOMIC_RELEASE);
		__atomic_store_n(&br->tail, bt, __ATOMIC_RELEASE);
	}
}
int main(int c, char **v)
{
	struct stat sb; int fd = open(v[1], O_RDONLY);
	if (c < 4 || fd < 0 || fstat(fd, &sb)) die("用法：uringdrug drug.bin 端口 CPU...");
	/* 读进大页内存再 fork：各进程只读共享，和虚拟机内存一样能用上大页 */
	char *m = mmap(0, sb.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); off_t o = 0; ssize_t r;
	if (m == MAP_FAILED) die("mmap");
	madvise(m, sb.st_size, MADV_HUGEPAGE);
	while (o < sb.st_size && (r = read(fd, m + o, sb.st_size - o)) > 0) o += r;
	if (o != sb.st_size || db_init(m, o)) die("drug.bin");
	for (int i = 3; i < c; i++) if (!fork()) serve(atoi(v[2]), atoi(v[i]));
	while (wait(0) > 0);
	return 0;
}
