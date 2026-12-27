/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * fasthttp: minimal Intel igb-family (82576 / I210 / I211) network driver for
 * Unikraft uknetdev.
 *
 * Scope of this first version: one RX and one TX queue, advanced descriptors
 * (one buffer per RX descriptor, data-only TX descriptors), no checksum or
 * segmentation offload, legacy INTx interrupt. Register layout and init
 * sequence follow the 82576 / I210 datasheets and Linux' igb driver.
 */
#include <string.h>
#include <errno.h>
#include <uk/print.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/arch/util.h>
#include <uk/arch/types.h>
#include <uk/atomic.h>
#include <uk/netbuf.h>
#include <uk/netdev.h>
#include <uk/netdev_core.h>
#include <uk/netdev_driver.h>
#include <uk/bus/pci.h>
#include <uk/intctlr.h>
#include <uk/paging.h>
#include <uk/falloc.h>
#include <uk/vmem.h>
#include <uk/plat/time.h>

#define DRIVER_NAME "igb"
/* one-line boot summaries; err level so they show without debug printing */
#define igb_log(fmt, ...) uk_pr_err(DRIVER_NAME ": " fmt, ##__VA_ARGS__)

/* ---- registers (byte offsets in BAR0) ---------------------------------- */
#define IGB_CTRL	0x00000
#define IGB_STATUS	0x00008
#define IGB_CTRL_EXT	0x00018
/* interrupt cause/mask: the legacy offsets, used by Linux igb and the only
 * ones QEMU's igb model implements
 */
#define IGB_ICR		0x000C0
#define IGB_IMS		0x000D0
#define IGB_IMC		0x000D8
#define IGB_MDIC	0x00020
#define IGB_GPIE	0x01514
#define IGB_EIMC	0x01528
#define IGB_RCTL	0x00100
#define IGB_TCTL	0x00400
#define IGB_MTA(i)	(0x05200 + 4 * (i))
#define IGB_RAL0	0x05400
#define IGB_RAH0	0x05404
#define IGB_RDBAL0	0x0C000
#define IGB_RDBAH0	0x0C004
#define IGB_RDLEN0	0x0C008
#define IGB_SRRCTL0	0x0C00C
#define IGB_RDH0	0x0C010
#define IGB_RDT0	0x0C018
#define IGB_RXDCTL0	0x0C028
#define IGB_TDBAL0	0x0E000
#define IGB_TDBAH0	0x0E004
#define IGB_TDLEN0	0x0E008
#define IGB_TDH0	0x0E010
#define IGB_TDT0	0x0E018
#define IGB_TXDCTL0	0x0E028
/* statistics, clear on read */
#define IGB_MPC		0x04010	/* missed packets (no RX descriptor) */
#define IGB_GPRC	0x04074	/* good packets received */
#define IGB_GPTC	0x04080	/* good packets transmitted */

#define IGB_CTRL_SLU		(1U << 6)
#define IGB_CTRL_RST		(1U << 26)
#define IGB_STATUS_LU		(1U << 1)
#define IGB_MDIC_REG_SHIFT	16
#define IGB_MDIC_PHY_SHIFT	21
#define IGB_MDIC_OP_WRITE	(1U << 26)
#define IGB_MDIC_OP_READ	(2U << 26)
#define IGB_MDIC_READY		(1U << 28)
#define IGB_MDIC_ERROR		(1U << 30)
#define IGB_PHY_ADDR		1
#define IGB_PHY_BMCR		0
#define IGB_BMCR_ANENABLE	(1U << 12)
#define IGB_BMCR_ANRESTART	(1U << 9)
#define IGB_RCTL_EN		(1U << 1)
#define IGB_RCTL_BAM		(1U << 15)
#define IGB_RCTL_SECRC		(1U << 26)
#define IGB_TCTL_EN		(1U << 1)
#define IGB_TCTL_PSP		(1U << 3)
#define IGB_TCTL_CT		(0x0FU << 4)
#define IGB_TCTL_COLD		(0x3FU << 12)
#define IGB_RAH_AV		(1U << 31)
#define IGB_SRRCTL_BSIZE_2K	2U		/* in 1 KB units */
#define IGB_SRRCTL_ADV_1BUF	(1U << 25)
#define IGB_SRRCTL_DROP_EN	(1U << 31)
#define IGB_XDCTL_ENABLE	(1U << 25)

#define IGB_ICR_RXDMT0		(1U << 4)
#define IGB_ICR_RXO		(1U << 6)
#define IGB_ICR_RXDW		(1U << 7)
#define IGB_RX_INTR		(IGB_ICR_RXDW | IGB_ICR_RXO | IGB_ICR_RXDMT0)

/* advanced RX descriptor, write-back status bits */
#define IGB_RXD_STAT_DD		(1U << 0)
#define IGB_RXD_STAT_EOP	(1U << 1)
/* advanced TX data descriptor */
#define IGB_TXD_DTYP_DATA	(3U << 20)
#define IGB_TXD_CMD_EOP		(1U << 24)
#define IGB_TXD_CMD_IFCS	(1U << 25)
#define IGB_TXD_CMD_RS		(1U << 27)
#define IGB_TXD_CMD_DEXT	(1U << 29)
#define IGB_TXD_PAYLEN_SHIFT	14
#define IGB_TXD_STAT_DD		(1U << 0)

#define IGB_BAR0_SIZE		0x20000
#define IGB_RX_BUFLEN		2048
#define IGB_NB_DESC_DEFAULT	1024	/* lib-lwip yields at a backlog of 512 */
#define IGB_NB_DESC_MAX		4096
#define IGB_RDT_BATCH		32
#define IGB_TX_MAXSEG		32

union igb_rx_desc {
	struct {
		__u64 pkt_addr;
		__u64 hdr_addr;
	} read;
	struct {
		__u32 info;
		__u32 rss;
		__u32 status_error;
		__u16 length;
		__u16 vlan;
	} wb;
};

struct igb_tx_desc {
	__u64 addr;
	__u32 cmd_type_len;
	__u32 olinfo_status;
};

UK_CTASSERT(sizeof(union igb_rx_desc) == 16);
UK_CTASSERT(sizeof(struct igb_tx_desc) == 16);

#define IGB_INTR_USR_EN	0x1	/* the stack wants interrupts */
#define IGB_INTR_EN	0x2	/* interrupts are currently on */

struct uk_netdev_rx_queue {
	struct uk_netdev *ndev;
	__u16 lqueue_id;
	__u16 nb_desc;
	volatile union igb_rx_desc *ring;
	struct uk_netbuf **bufs;
	__u16 next;		/* next descriptor the device writes back */
	__u16 unposted;		/* refilled but RDT not yet advanced */
	volatile int intr_enabled;	/* also changed by the IRQ handler */
	uk_netdev_alloc_rxpkts alloc_rxpkts;
	void *alloc_rxpkts_argp;
	__u64 drop_nomem, drop_noeop;
};

struct uk_netdev_tx_queue {
	struct uk_netdev *ndev;
	__u16 lqueue_id;
	__u16 nb_desc;
	volatile struct igb_tx_desc *ring;
	struct uk_netbuf **bufs;	/* packet, at its last descriptor */
	__u16 *last;			/* first descriptor -> last one */
	__u16 next;			/* next free descriptor */
	__u16 clean;			/* oldest in-flight descriptor */
};

struct igb_dev {
	struct uk_netdev netdev;
	struct pci_device *pdev;
	volatile __u8 *regs;
	struct uk_hwaddr hw_addr;
	struct uk_netdev_rx_queue rxq;
	struct uk_netdev_tx_queue txq;
	int rxq_ready, txq_ready;
	__u16 uid;
};

#define to_igbdev(n) __containerof(n, struct igb_dev, netdev)

static struct uk_alloc *a;

/* ---- low level helpers -------------------------------------------------- */
static inline __u32 igb_rd(struct igb_dev *d, __u32 reg)
{
	return *(volatile __u32 *)(d->regs + reg);
}

static inline void igb_wr(struct igb_dev *d, __u32 reg, __u32 val)
{
	*(volatile __u32 *)(d->regs + reg) = val;
}

static __u32 igb_pci_conf_addr(struct pci_device *p, __u32 off)
{
	return PCI_ENABLE_BIT | (p->addr.bus << PCI_BUS_SHIFT) |
	       (p->addr.devid << PCI_DEVICE_SHIFT) |
	       (p->addr.function << PCI_FUNCTION_SHIFT) | (off & 0xfc);
}

static __u32 igb_pci_read32(struct pci_device *p, __u32 off)
{
	uk_arch_x86_64_outl(PCI_CONFIG_ADDR, igb_pci_conf_addr(p, off));
	return uk_arch_x86_64_inl(PCI_CONFIG_DATA);
}

static void igb_pci_write32(struct pci_device *p, __u32 off, __u32 val)
{
	uk_arch_x86_64_outl(PCI_CONFIG_ADDR, igb_pci_conf_addr(p, off));
	uk_arch_x86_64_outl(PCI_CONFIG_DATA, val);
}

static void igb_udelay(__u64 us)
{
	__nsec end = ukplat_monotonic_clock() + us * 1000;

	while (ukplat_monotonic_clock() < end)
		;
}

/* Wait until (reg & mask) == want, at most timeout_us. */
static int igb_wait(struct igb_dev *d, __u32 reg, __u32 mask, __u32 want,
		    __u64 timeout_us)
{
	__nsec end = ukplat_monotonic_clock() + timeout_us * 1000;

	do {
		if ((igb_rd(d, reg) & mask) == want)
			return 0;
	} while (ukplat_monotonic_clock() < end);
	return -ETIMEDOUT;
}

/* Read or write a PHY register through MDIC; returns the data or -errno. */
static int igb_mdic(struct igb_dev *d, __u32 op, __u32 reg, __u16 val)
{
	__u32 mdic;

	igb_wr(d, IGB_MDIC, op | (IGB_PHY_ADDR << IGB_MDIC_PHY_SHIFT) |
			    (reg << IGB_MDIC_REG_SHIFT) | val);
	if (igb_wait(d, IGB_MDIC, IGB_MDIC_READY, IGB_MDIC_READY, 100000))
		return -ETIMEDOUT;
	mdic = igb_rd(d, IGB_MDIC);
	if (mdic & IGB_MDIC_ERROR)
		return -EIO;
	return mdic & 0xffff;
}

/* Physically contiguous, zeroed, DMA-able memory for descriptor rings. */
static void *igb_dma_alloc(__sz size, __paddr_t *paddr_out)
{
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	__paddr_t paddr = UK_PAGING_PADDR_ANY;
	__vaddr_t vaddr = UK_PAGING_VADDR_ANY;
	int rc;

	size = UK_PAGING_PAGE_ALIGN_UP(size);
	rc = pt->fa->falloc(pt->fa, &paddr, size >> UK_PAGING_PAGE_SHIFT, 0);
	if (unlikely(rc))
		return NULL;
	rc = uk_vma_map_dma(uk_vas_get_active(), &vaddr, size,
			    UK_PAGING_PAGE_ATTR_PROT_RW, UK_VMA_MAP_POPULATE,
			    "igb-ring", paddr);
	if (unlikely(rc)) {
		pt->fa->ffree(pt->fa, paddr, size >> UK_PAGING_PAGE_SHIFT);
		return NULL;
	}
	memset((void *)vaddr, 0, size);
	*paddr_out = paddr;
	return (void *)vaddr;
}

/* Physical address of a heap buffer; touches it first so that a demand-paged
 * page is backed by a frame before the device writes into it.
 */
static inline __paddr_t igb_buf_phys(void *p)
{
	*(volatile __u8 *)p = *(volatile __u8 *)p;
	return uk_paging_virt_to_phys((__vaddr_t)p);
}

/* ---- RX ------------------------------------------------------------------ */
/* Count a dropped packet; log at 1, 2, 4, 8, ... so floods stay readable. */
static void igb_count_drop(__u64 *cnt, const char *why)
{
	++*cnt;
	if (!(*cnt & (*cnt - 1)))
		igb_log("dropped %lu packets: %s\n", (unsigned long)*cnt, why);
}

static inline void igb_rx_post(struct uk_netdev_rx_queue *rxq, __u16 i,
			       struct uk_netbuf *nb)
{
	rxq->bufs[i] = nb;
	rxq->ring[i].read.pkt_addr = igb_buf_phys(nb->data);
	rxq->ring[i].read.hdr_addr = 0;
}

static void igb_rx_flush_tail(struct igb_dev *d, struct uk_netdev_rx_queue *rxq)
{
	if (!rxq->unposted)
		return;
	uk_arch_wmb();
	/* RDT = one past the last descriptor handed back to the device */
	igb_wr(d, IGB_RDT0, (rxq->next + rxq->nb_desc - 1) % rxq->nb_desc);
	rxq->unposted = 0;
}

static inline int igb_rx_has_pkt(struct uk_netdev_rx_queue *rxq, __u16 i)
{
	return rxq->ring[i].wb.status_error & IGB_RXD_STAT_DD;
}

static unsigned int igb_rxq_pending(struct uk_netdev *n __unused,
				    struct uk_netdev_rx_queue *rxq)
{
	unsigned int cnt = 0;
	__u16 i = rxq->next;

	while (cnt < rxq->nb_desc && igb_rx_has_pkt(rxq, i)) {
		cnt++;
		i = (i + 1) % rxq->nb_desc;
	}
	return cnt;
}

/* Take one packet; returns NULL if there is none. */
static struct uk_netbuf *igb_rx_take(struct igb_dev *d,
				     struct uk_netdev_rx_queue *rxq)
{
	struct uk_netbuf *nb, *fresh;
	__u16 i;
	__u32 st;

	for (;;) {
		i = rxq->next;
		st = rxq->ring[i].wb.status_error;
		if (!(st & IGB_RXD_STAT_DD))
			return NULL;
		uk_arch_rmb();	/* read the rest of the descriptor after DD */

		nb = rxq->bufs[i];
		nb->len = rxq->ring[i].wb.length;

		/* replace the buffer before passing the packet on; if we can't,
		 * drop the packet and reuse its buffer
		 */
		if (unlikely(rxq->alloc_rxpkts(rxq->alloc_rxpkts_argp,
					       &fresh, 1) != 1)) {
			fresh = nb;
			nb = NULL;
			igb_count_drop(&rxq->drop_nomem, "no memory for RX buffer");
		}
		igb_rx_post(rxq, i, fresh);
		rxq->next = (i + 1) % rxq->nb_desc;
		if (++rxq->unposted >= IGB_RDT_BATCH)
			igb_rx_flush_tail(d, rxq);

		if (!nb)
			continue;
		/* 2 KB buffers hold any standard frame; drop multi-buffer ones */
		if (unlikely(!(st & IGB_RXD_STAT_EOP))) {
			igb_count_drop(&rxq->drop_noeop, "multi-buffer frame");
			uk_netbuf_free(nb);
			continue;
		}
		return nb;
	}
}

/* Enable RX interrupts; returns 1 (and leaves them off) if packets wait.
 * The flag is set before unmasking so that an interrupt arriving right away
 * is not mistaken for someone else's; a spurious wakeup is harmless.
 */
static int igb_rx_intr_on(struct igb_dev *d, struct uk_netdev_rx_queue *rxq)
{
	igb_rx_flush_tail(d, rxq);
	rxq->intr_enabled |= IGB_INTR_EN;
	uk_arch_mb();
	igb_wr(d, IGB_IMS, IGB_RX_INTR);
	if (igb_rx_has_pkt(rxq, rxq->next)) {
		igb_wr(d, IGB_IMC, IGB_RX_INTR);
		rxq->intr_enabled &= ~IGB_INTR_EN;
		return 1;
	}
	return 0;
}

/*
 * lib-lwip stops polling when a call returns without UK_NETDEV_STATUS_SUCCESS,
 * so we may only do that once interrupts are back on (or in polling mode).
 * A packet that races in while we enable them is taken right here.
 */
static int igb_recv(struct uk_netdev *n, struct uk_netdev_rx_queue *rxq,
		    struct uk_netbuf **pkt)
{
	struct igb_dev *d = to_igbdev(n);
	int status = 0;

	UK_ASSERT(!(rxq->intr_enabled & IGB_INTR_EN));

	*pkt = NULL;
	for (;;) {
		if (!*pkt && (*pkt = igb_rx_take(d, rxq)))
			status |= UK_NETDEV_STATUS_SUCCESS;
		if (igb_rx_has_pkt(rxq, rxq->next)) {
			if (*pkt)
				return status | UK_NETDEV_STATUS_MORE;
			continue;
		}
		igb_rx_flush_tail(d, rxq);
		if (!(rxq->intr_enabled & IGB_INTR_USR_EN))
			return status;
		if (!igb_rx_intr_on(d, rxq))
			return status;
		/* a packet arrived meanwhile; interrupts are off again */
		if (*pkt)
			return status | UK_NETDEV_STATUS_MORE;
	}
}

static int igb_rx_intr_enable(struct uk_netdev *n,
			      struct uk_netdev_rx_queue *rxq)
{
	if (rxq->intr_enabled & IGB_INTR_EN)
		return 0;
	rxq->intr_enabled = IGB_INTR_USR_EN;
	return igb_rx_intr_on(to_igbdev(n), rxq);
}

static int igb_rx_intr_disable(struct uk_netdev *n,
			       struct uk_netdev_rx_queue *rxq)
{
	igb_wr(to_igbdev(n), IGB_IMC, IGB_RX_INTR);
	rxq->intr_enabled = 0;
	return 0;
}

static int igb_irq_handler(void *arg)
{
	struct igb_dev *d = arg;
	__u32 icr = igb_rd(d, IGB_ICR);	/* read clears */

	if (!icr)
		return 0;	/* shared line, not ours */
	if ((icr & IGB_RX_INTR) && (d->rxq.intr_enabled & IGB_INTR_EN)) {
		igb_wr(d, IGB_IMC, IGB_RX_INTR);
		d->rxq.intr_enabled &= ~IGB_INTR_EN;
		uk_netdev_drv_rx_event(&d->netdev, d->rxq.lqueue_id);
	}
	return 1;
}

/* ---- TX ------------------------------------------------------------------ */
static void igb_tx_reclaim(struct uk_netdev_tx_queue *txq)
{
	__u16 last;

	while (txq->clean != txq->next) {
		last = txq->last[txq->clean];
		if (!(txq->ring[last].olinfo_status & IGB_TXD_STAT_DD))
			break;
		uk_netbuf_free(txq->bufs[last]);
		txq->bufs[last] = NULL;
		txq->clean = (last + 1) % txq->nb_desc;
	}
}

static inline __u16 igb_tx_free(struct uk_netdev_tx_queue *txq)
{
	return (txq->clean + txq->nb_desc - txq->next - 1) % txq->nb_desc;
}

struct igb_seg {
	__paddr_t addr;
	__u32 len;
};

/* Split a netbuf chain into physically contiguous pieces. */
static int igb_tx_segments(struct uk_netbuf *pkt, struct igb_seg *seg,
			   __u32 *total)
{
	struct uk_netbuf *nb;
	__vaddr_t va, end, cut;
	int n = 0;

	*total = 0;
	UK_NETBUF_CHAIN_FOREACH(nb, pkt) {
		va = (__vaddr_t)nb->data;
		end = va + nb->len;
		while (va < end) {
			cut = MIN(end, UK_PAGING_PAGE_ALIGN_DOWN(va) +
				       UK_PAGING_PAGE_SIZE);
			if (n > 0 && seg[n - 1].addr + seg[n - 1].len ==
				     uk_paging_virt_to_phys(va)) {
				seg[n - 1].len += cut - va;
			} else {
				if (unlikely(n == IGB_TX_MAXSEG))
					return -ENOSPC;
				seg[n].addr = uk_paging_virt_to_phys(va);
				seg[n].len = cut - va;
				n++;
			}
			*total += cut - va;
			va = cut;
		}
	}
	return n;
}

static int igb_xmit(struct uk_netdev *n, struct uk_netdev_tx_queue *txq,
		    struct uk_netbuf *pkt)
{
	struct igb_dev *d = to_igbdev(n);
	struct igb_seg seg[IGB_TX_MAXSEG];
	__u32 total, cmd;
	__u16 first, i;
	int nseg, k;

	nseg = igb_tx_segments(pkt, seg, &total);
	if (unlikely(nseg <= 0)) {
		uk_pr_err(DRIVER_NAME ": cannot map packet (%d)\n", nseg);
		return -ENOTSUP;
	}

	igb_tx_reclaim(txq);
	while (unlikely(igb_tx_free(txq) < nseg)) {
		/* the device drains the ring by itself; just wait for it */
		igb_tx_reclaim(txq);
	}

	first = i = txq->next;
	for (k = 0; k < nseg; k++) {
		cmd = IGB_TXD_DTYP_DATA | IGB_TXD_CMD_DEXT | IGB_TXD_CMD_IFCS |
		      seg[k].len;
		if (k == nseg - 1)
			cmd |= IGB_TXD_CMD_EOP | IGB_TXD_CMD_RS;
		txq->ring[i].addr = seg[k].addr;
		txq->ring[i].cmd_type_len = cmd;
		txq->ring[i].olinfo_status = total << IGB_TXD_PAYLEN_SHIFT;
		if (k < nseg - 1)
			i = (i + 1) % txq->nb_desc;
	}
	txq->bufs[i] = pkt;
	txq->last[first] = i;
	txq->next = (i + 1) % txq->nb_desc;

	uk_arch_wmb();
	igb_wr(d, IGB_TDT0, txq->next);
	return UK_NETDEV_STATUS_SUCCESS;
}

/* ---- configuration ------------------------------------------------------- */
static __u16 igb_pick_nb_desc(__u16 nb_desc)
{
	if (!nb_desc)
		return IGB_NB_DESC_DEFAULT;
	/* ring length must be a multiple of 128 bytes = 8 descriptors */
	return MIN(ALIGN_UP(nb_desc, 8), IGB_NB_DESC_MAX);
}

static struct uk_netdev_rx_queue *
igb_rxq_configure(struct uk_netdev *n, __u16 queue_id, __u16 nb_desc,
		  struct uk_netdev_rxqueue_conf *conf)
{
	struct igb_dev *d = to_igbdev(n);
	struct uk_netdev_rx_queue *rxq = &d->rxq;
	struct uk_netbuf *nb;
	__paddr_t paddr;
	__u16 i;

	if (queue_id != 0 || d->rxq_ready)
		return ERR2PTR(-EINVAL);

	rxq->ndev = n;
	rxq->lqueue_id = queue_id;
	rxq->nb_desc = igb_pick_nb_desc(nb_desc);
	rxq->alloc_rxpkts = conf->alloc_rxpkts;
	rxq->alloc_rxpkts_argp = conf->alloc_rxpkts_argp;
	rxq->ring = igb_dma_alloc(rxq->nb_desc * sizeof(union igb_rx_desc),
				  &paddr);
	rxq->bufs = uk_calloc(a, rxq->nb_desc, sizeof(*rxq->bufs));
	if (!rxq->ring || !rxq->bufs)
		return ERR2PTR(-ENOMEM);

	for (i = 0; i < rxq->nb_desc; i++) {
		if (rxq->alloc_rxpkts(rxq->alloc_rxpkts_argp, &nb, 1) != 1)
			return ERR2PTR(-ENOMEM);
		igb_rx_post(rxq, i, nb);
	}

	igb_wr(d, IGB_RXDCTL0, 0);
	igb_wait(d, IGB_RXDCTL0, IGB_XDCTL_ENABLE, 0, 10000);
	igb_wr(d, IGB_RDBAL0, (__u32)paddr);
	igb_wr(d, IGB_RDBAH0, (__u32)(paddr >> 32));
	igb_wr(d, IGB_RDLEN0, rxq->nb_desc * sizeof(union igb_rx_desc));
	igb_wr(d, IGB_SRRCTL0, IGB_SRRCTL_BSIZE_2K | IGB_SRRCTL_ADV_1BUF |
			       IGB_SRRCTL_DROP_EN);
	igb_wr(d, IGB_RDH0, 0);
	igb_wr(d, IGB_RDT0, 0);
	rxq->next = 0;
	rxq->unposted = 0;
	rxq->intr_enabled = 0;
	d->rxq_ready = 1;
	uk_pr_info(DRIVER_NAME ": rx ring %u descriptors at 0x%lx\n",
		   rxq->nb_desc, (unsigned long)paddr);
	return rxq;
}

static struct uk_netdev_tx_queue *
igb_txq_configure(struct uk_netdev *n, __u16 queue_id, __u16 nb_desc,
		  struct uk_netdev_txqueue_conf *conf __unused)
{
	struct igb_dev *d = to_igbdev(n);
	struct uk_netdev_tx_queue *txq = &d->txq;
	__paddr_t paddr;

	if (queue_id != 0 || d->txq_ready)
		return ERR2PTR(-EINVAL);

	txq->ndev = n;
	txq->lqueue_id = queue_id;
	txq->nb_desc = igb_pick_nb_desc(nb_desc);
	txq->ring = igb_dma_alloc(txq->nb_desc * sizeof(struct igb_tx_desc),
				  &paddr);
	txq->bufs = uk_calloc(a, txq->nb_desc, sizeof(*txq->bufs));
	txq->last = uk_calloc(a, txq->nb_desc, sizeof(*txq->last));
	if (!txq->ring || !txq->bufs || !txq->last)
		return ERR2PTR(-ENOMEM);

	igb_wr(d, IGB_TXDCTL0, 0);
	igb_wait(d, IGB_TXDCTL0, IGB_XDCTL_ENABLE, 0, 10000);
	igb_wr(d, IGB_TDBAL0, (__u32)paddr);
	igb_wr(d, IGB_TDBAH0, (__u32)(paddr >> 32));
	igb_wr(d, IGB_TDLEN0, txq->nb_desc * sizeof(struct igb_tx_desc));
	igb_wr(d, IGB_TDH0, 0);
	igb_wr(d, IGB_TDT0, 0);
	txq->next = txq->clean = 0;
	d->txq_ready = 1;
	uk_pr_info(DRIVER_NAME ": tx ring %u descriptors at 0x%lx\n",
		   txq->nb_desc, (unsigned long)paddr);
	return txq;
}

static int igb_start(struct uk_netdev *n)
{
	struct igb_dev *d = to_igbdev(n);

	if (!d->rxq_ready || !d->txq_ready)
		return -EINVAL;

	igb_wr(d, IGB_TXDCTL0, IGB_XDCTL_ENABLE);
	if (igb_wait(d, IGB_TXDCTL0, IGB_XDCTL_ENABLE, IGB_XDCTL_ENABLE, 10000))
		uk_pr_err(DRIVER_NAME ": tx queue did not enable\n");
	igb_wr(d, IGB_TCTL, IGB_TCTL_EN | IGB_TCTL_PSP | IGB_TCTL_CT |
			    IGB_TCTL_COLD);

	igb_wr(d, IGB_RXDCTL0, IGB_XDCTL_ENABLE);
	if (igb_wait(d, IGB_RXDCTL0, IGB_XDCTL_ENABLE, IGB_XDCTL_ENABLE, 10000))
		uk_pr_err(DRIVER_NAME ": rx queue did not enable\n");
	/* hand all but one descriptor to the device */
	igb_wr(d, IGB_RDT0, d->rxq.nb_desc - 1);
	igb_wr(d, IGB_RCTL, IGB_RCTL_EN | IGB_RCTL_BAM | IGB_RCTL_SECRC);

	igb_log("%u started, link %s\n", d->uid,
		   (igb_rd(d, IGB_STATUS) & IGB_STATUS_LU) ? "up" : "down");
	return 0;
}

static int igb_configure(struct uk_netdev *n __unused,
			 const struct uk_netdev_conf *conf)
{
	if (conf->nb_rx_queues > 1 || conf->nb_tx_queues > 1)
		return -ENOTSUP;
	return 0;
}

static void igb_info_get(struct uk_netdev *n __unused,
			 struct uk_netdev_info *info)
{
	info->max_rx_queues = 1;
	info->max_tx_queues = 1;
	info->in_queue_pairs = 0;
	info->max_mtu = 1500;
	info->nb_encap_tx = 0;
	info->nb_encap_rx = 0;
	/* page-aligned buffers: a 2 KB RX buffer never crosses a page */
	info->ioalign = UK_PAGING_PAGE_SIZE;
#ifndef IGB_POLL_ONLY
	info->features = UK_NETDEV_F_RXQ_INTR;
#else
	info->features = 0;	/* debug: let lib-lwip poll */
#endif
}

static int igb_queue_info(struct uk_netdev *n __unused, __u16 queue_id,
			  struct uk_netdev_queue_info *qinfo)
{
	if (queue_id != 0)
		return -EINVAL;
	qinfo->nb_min = 8;
	qinfo->nb_max = IGB_NB_DESC_MAX;
	qinfo->nb_align = 8;
	qinfo->nb_is_power_of_two = 0;
	return 0;
}

static const struct uk_hwaddr *igb_mac_get(struct uk_netdev *n)
{
	return &to_igbdev(n)->hw_addr;
}

static __u16 igb_mtu_get(struct uk_netdev *n __unused)
{
	return 1500;
}

static unsigned igb_promisc_get(struct uk_netdev *n __unused)
{
	return 0;
}

/* Map the registers, reset the chip, read the MAC and bring the link up. */
static int igb_probe(struct uk_netdev *n)
{
	struct igb_dev *d = to_igbdev(n);
	struct pci_device *p = d->pdev;
	__vaddr_t vaddr = UK_PAGING_VADDR_ANY;
	__paddr_t bar;
	__u32 bar0, ral, rah, cmd;
	int rc, i;

	bar0 = igb_pci_read32(p, 0x10);
	if (bar0 & 0x1) {
		uk_pr_err(DRIVER_NAME ": BAR0 is not a memory BAR\n");
		return -ENODEV;
	}
	bar = bar0 & ~0xfULL;
	if (((bar0 >> 1) & 0x3) == 0x2)	/* 64-bit BAR */
		bar |= (__paddr_t)igb_pci_read32(p, 0x14) << 32;

	/* memory space + bus master */
	cmd = igb_pci_read32(p, 0x04);
	igb_pci_write32(p, 0x04, (cmd & 0xffff) | 0x6);

	rc = uk_vma_map_dma(uk_vas_get_active(), &vaddr, IGB_BAR0_SIZE,
			    UK_PAGING_PAGE_ATTR_PROT_RW, UK_VMA_MAP_POPULATE,
			    "igb-mmio", bar);
	if (rc) {
		uk_pr_err(DRIVER_NAME ": cannot map BAR0 at 0x%lx: %d\n",
			  (unsigned long)bar, rc);
		return rc;
	}
	d->regs = (volatile __u8 *)vaddr;

	/* quiesce, then reset the MAC */
	igb_wr(d, IGB_IMC, 0xffffffff);
	igb_wr(d, IGB_EIMC, 0xffffffff);
	igb_wr(d, IGB_RCTL, 0);
	igb_wr(d, IGB_TCTL, IGB_TCTL_PSP);
	igb_udelay(10000);
	igb_wr(d, IGB_CTRL, igb_rd(d, IGB_CTRL) | IGB_CTRL_RST);
	igb_udelay(1000);
	if (igb_wait(d, IGB_CTRL, IGB_CTRL_RST, 0, 100000))
		uk_pr_err(DRIVER_NAME ": reset did not complete\n");
	igb_udelay(10000);
	igb_wr(d, IGB_IMC, 0xffffffff);
	igb_wr(d, IGB_EIMC, 0xffffffff);
	igb_rd(d, IGB_ICR);
	igb_wr(d, IGB_GPIE, 0);	/* legacy (non MSI-X) interrupt mode */

	/* the MAC address is loaded from NVM into receive address 0 */
	ral = igb_rd(d, IGB_RAL0);
	rah = igb_rd(d, IGB_RAH0);
	for (i = 0; i < 4; i++)
		d->hw_addr.addr_bytes[i] = (ral >> (8 * i)) & 0xff;
	d->hw_addr.addr_bytes[4] = rah & 0xff;
	d->hw_addr.addr_bytes[5] = (rah >> 8) & 0xff;
	igb_wr(d, IGB_RAH0, rah | IGB_RAH_AV);
	for (i = 0; i < 128; i++)
		igb_wr(d, IGB_MTA(i), 0);

	/* link: set link up, then (re)start PHY auto-negotiation */
	igb_wr(d, IGB_CTRL, igb_rd(d, IGB_CTRL) | IGB_CTRL_SLU);
	rc = igb_mdic(d, IGB_MDIC_OP_READ, IGB_PHY_BMCR, 0);
	if (rc >= 0)
		rc = igb_mdic(d, IGB_MDIC_OP_WRITE, IGB_PHY_BMCR,
			      rc | IGB_BMCR_ANENABLE | IGB_BMCR_ANRESTART);
	if (rc < 0)
		uk_pr_err(DRIVER_NAME ": PHY access failed: %d\n", rc);
	if (igb_wait(d, IGB_STATUS, IGB_STATUS_LU, IGB_STATUS_LU, 5000000))
		uk_pr_err(DRIVER_NAME ": link is down after 5 s\n");

	rc = uk_intctlr_irq_register(p->irq, igb_irq_handler, d);
	if (rc) {
		uk_pr_err(DRIVER_NAME ": cannot register irq %lu: %d\n",
			  p->irq, rc);
		return rc;
	}

	igb_log("%04x:%04x BAR0 0x%lx irq %lu mac %02x:%02x:%02x:%02x:%02x:%02x\n",
		   p->id.vendor_id, p->id.device_id, (unsigned long)bar, p->irq,
		   d->hw_addr.addr_bytes[0], d->hw_addr.addr_bytes[1],
		   d->hw_addr.addr_bytes[2], d->hw_addr.addr_bytes[3],
		   d->hw_addr.addr_bytes[4], d->hw_addr.addr_bytes[5]);
	return 0;
}

static const struct uk_netdev_ops igb_ops = {
	.probe = igb_probe,
	.configure = igb_configure,
	.rxq_configure = igb_rxq_configure,
	.txq_configure = igb_txq_configure,
	.start = igb_start,
	.rxq_intr_enable = igb_rx_intr_enable,
	.rxq_intr_disable = igb_rx_intr_disable,
	.rxq_pending = igb_rxq_pending,
	.info_get = igb_info_get,
	.promiscuous_get = igb_promisc_get,
	.hwaddr_get = igb_mac_get,
	.mtu_get = igb_mtu_get,
	.txq_info_get = igb_queue_info,
	.rxq_info_get = igb_queue_info,
};

static int igb_add_dev(struct pci_device *pdev)
{
	struct igb_dev *d;
	int rc;

	d = uk_calloc(a, 1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	d->pdev = pdev;
	d->netdev.rx_one = igb_recv;
	d->netdev.tx_one = igb_xmit;
	d->netdev.ops = &igb_ops;

	rc = uk_netdev_drv_register(&d->netdev, a, DRIVER_NAME);
	if (rc < 0) {
		uk_pr_err(DRIVER_NAME ": failed to register: %d\n", rc);
		uk_free(a, d);
		return rc;
	}
	d->uid = rc;
	return 0;
}

static int igb_drv_init(struct uk_alloc *drv_allocator)
{
	a = drv_allocator;
	return 0;
}

static const struct pci_device_id igb_pci_ids[] = {
	{PCI_DEVICE_ID(0x8086, 0x10c9)},	/* 82576 (QEMU igb) */
	{PCI_DEVICE_ID(0x8086, 0x1533)},	/* I210 copper */
	{PCI_DEVICE_ID(0x8086, 0x157b)},	/* I210 copper, flashless */
	{PCI_DEVICE_ID(0x8086, 0x1539)},	/* I211 copper */
	{PCI_ANY_DEVICE_ID},
};

static struct pci_driver igb_pci_drv = {
	.device_ids = igb_pci_ids,
	.init = igb_drv_init,
	.add_dev = igb_add_dev,
};

PCI_REGISTER_DRIVER(&igb_pci_drv);
