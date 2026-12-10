/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Realtek RTL9617C (Taurus) unified bare-metal Taroko MIPS32 PE firmware.
 *
 * Executes zero-wait in 32 KiB IMEM (0x8fc00400) with private 8 KiB DMEM stack.
 * Implements:
 *   - Hardware DMA LSO VP direct TX (VP4 on PE0, VP5 on PE1 via ATU 0xb3001000)
 *   - 64-queue RFC 8290 FQ-CoDel (1 ns PTP sojourn, ECN CE, optional shaper)
 *   - Multicast/broadcast FIFO with optional token-bucket pacer
 *   - Non-exclusive feature slots & clean DMA-reset resync via dp_seq/dp_ack_seq
 */

#include "rtl9617c-pe-abi.h"

#define PE_FW_VERSION		0x00040000U	/* v4.0.0 (+0-CPU M2U) */
#define PE_LOG_MASK		(RTL_PE_LOG_SIZE - 1U)

/*
 * ATU entry 1: 0x1000 -> 0xf430 (NE regs: L3QM 0x6000..0x7300, PTP timer 0xe01c)
 * ATU entry 2: 0x1100 -> 512 KiB coherent TX pool at 0xb1000000 + (pool_dma & 0xfffff)
 * ATU entry 3: 0x1200 -> 128 KiB PE SHM/rings at 0xb2000000 + (pe_dma & 0xfffff)
 * ATU entry 4: 0x1300 -> 0xf700 (DMA_LSO at 0xb3001000)
 * ATU entry 6: 0x1400 -> 1 MiB coherent L3QM Direct-RX pool at 0xb4000000
 * ATU entry 7: 0x1500 -> 0x9050 (IPsec HW Crypto Engine at 0xb5000000)
 */
#define PE_NE_BASE_VA		0xb0000000U
#define PE_PTP_TIMER_VA		0xb000e01cU
#define PE_PTP_NS_MASK		0x3fffffffU
#define PE_NS_PER_SEC		1000000000U
#define PE_WIN_TARGET_NS	200000000U	/* 200 ms sampling window */
#define PE_IDLE_PAUSE_ITERS	2000U		/* ~5 us pure-IMEM backoff */
#define PE_PTP_POLL_DIV		200U		/* ~1 ms NE APB read cadence */

/* L3QM Direct-RX registers via ATU[1] (0xb0000000 -> 0xf4300000) */
#define PE_QM_EPP_STATUS1_VA	(PE_NE_BASE_VA + 0x65a0U)
#define PE_QM_PUSH_RDY_VA(c)	(PE_NE_BASE_VA + 0x6368U + ((c) * 8U))
#define PE_QM_PUSH_PADDR_VA(c)	(PE_NE_BASE_VA + 0x636cU + ((c) * 8U))
#define PE_QM_EPP_WRPTR_VA(v)	(PE_NE_BASE_VA + 0x7000U + ((v) * 4U))
#define PE_QM_EPP_RDPTR_VA(v)	(PE_NE_BASE_VA + 0x7100U + ((v) * 4U))
#define PE_QM_RING_SIZE		1024U
#define PE_QM_RING_MASK		(PE_QM_RING_SIZE - 1U)
#define PE_QM_VOQS		8U
#define PE_QM_CMD_VALID		0x50U

/* Direct-RX 1 MiB pool via ATU[6] */
#define PE_RX_POOL_VA		0xb4000000U

/* Hardware IPsec Crypto DMA Engine via ATU[7] (0xb5000000 -> 0x90500000) */
#define PE_CRYPTO_VA		0xb5000000U
#define PE_CR_SRC_W0		0x004U
#define PE_CR_SRC_ADDR		0x008U
#define PE_CR_CTRL_STAT		0x010U
#define PE_CR_IRQ_CTRL		0x014U
#define PE_CR_DMA_BURST		0x018U
#define PE_CR_ERR_STAT		0x01cU
#define PE_CR_MODE_CTRL		0x030U
#define PE_CR_KEY_SLOT0		0x500U
#define PE_CR_REV		0x888U
#define PE_CR_DST_W0		0x1004U
#define PE_CR_DST_ADDR		0x1008U
#define PE_CR_REV_EXPECT	0x20200104U

#define PE_CR_OFF_CMD		0x000U
#define PE_CR_OFF_KEY		0x040U
#define PE_CR_OFF_IV		0x080U
#define PE_CR_OFF_AAD		0x0c0U
#define PE_CR_OFF_ICV		0x100U
#define PE_CR_OFF_ZERO		0x140U
#define PE_CR_OFF_KAT_SRC	0x180U
#define PE_CR_OFF_KAT_DST	0x200U

#define PE_POOL_KSEG1_BASE	0xb1000000U
#define PE_DMA_BASE_VA		0xb3001000U
#define PE_DMA_CTRL_OFF		0x000U
#define PE_DMA_VP_BASE(vp)	(PE_DMA_BASE_VA + 0x100U + ((vp) * 0xa0U))
#define PE_DMA_VP_WRITE_OFF	0x18U
#define PE_DMA_VP_READ_OFF	0x1cU
#define PE_DMA_VP_MISC_IRQ_OFF	0x68U
#define PE_DMA_VP_MISC_IRQ_TX	1U

#define PE_FQ_FLOWS		64U
#define PE_FQ_FLOW_MASK		(PE_FQ_FLOWS - 1U)
#define PE_SLOT_NONE		0xffffU
#define PE_M2U_SLOT_BASE	0x8000U
#define PE_FLOW_NONE		0xffU

#define PE_FLOW_IN_NONE		0U
#define PE_FLOW_IN_NEW		1U
#define PE_FLOW_IN_OLD		2U

#define PE_CODEL_ABOVE		(1U << 0)
#define PE_CODEL_DROPPING	(1U << 1)

#define PE_PKT_FLAG_MCAST	(1U << 0)
#define PE_PKT_FLAG_WAN		(1U << 1)

#define PE_ETH_P_IP		0x0800U
#define PE_ETH_P_IPV6		0x86ddU
#define PE_ETH_P_8021Q		0x8100U
#define PE_ETH_P_8021AD		0x88a8U
#define PE_ETH_P_QINQ_OLD	0x9100U
#define PE_ETH_P_PPP_SES	0x8864U
#define PE_PPP_IP		0x0021U
#define PE_PPP_IPV6		0x0057U

typedef signed int s32;
typedef signed short s16;

struct pe_dp_state {
	/* Per-slot packet metadata (256 slots * 10B = 2560B) */
	u16 pkt_next[RTL_PE_POOL_SLOTS];
	u32 pkt_enq_ns[RTL_PE_POOL_SLOTS];
	u32 pkt_desc_ctrl[RTL_PE_POOL_SLOTS];
	u8  pkt_prefix[RTL_PE_POOL_SLOTS];
	u8  pkt_flags[RTL_PE_POOL_SLOTS];

	/* 64-flow FQ-CoDel queues & DRR state (64 * 20B = 1280B) */
	u16 flow_head[PE_FQ_FLOWS];
	u16 flow_tail[PE_FQ_FLOWS];
	u16 flow_qlen[PE_FQ_FLOWS];
	s16 flow_deficit[PE_FQ_FLOWS];
	u8  flow_qnext[PE_FQ_FLOWS];
	u8  flow_list[PE_FQ_FLOWS];

	u32 codel_first_above[PE_FQ_FLOWS];
	u32 codel_drop_next[PE_FQ_FLOWS];
	u16 codel_count[PE_FQ_FLOWS];
	u16 codel_lastcount[PE_FQ_FLOWS];
	u8  codel_flags[PE_FQ_FLOWS];

	/* DMA LSO descriptor-to-slot completion tracking (512 * 2B = 1024B) */
	u16 dma_slot[RTL_PE_DMA_ENTRIES];

	/* DRR lists + mcast FIFO + token buckets */
	u8  new_head, new_tail, old_head, old_tail;
	u16 mcast_head, mcast_tail, mcast_qlen;
	u16 fq_total_q;
	u16 fq_wan_q;
	u8  dma_idle_cnt;
	u8  pad0;

	u32 tx_cons;
	u32 free_prod;
	u32 dma_head;
	u32 dma_tail;

	u32 fq_tb_ns;
	u8  fq_tb_valid;
	u32 mcast_tb_ns;
	u8  mcast_tb_valid;

	/* L3QM Direct-RX per-VoQ read pointers (16 bytes) + M2U copy-slot state */
	u16 rx_rd[PE_QM_VOQS];
	u32 m2u_copy_busy;
	u32 m2u_copy_next;
};

static inline u16 rd_be16(volatile const u8 *p)
{
	return ((u16)p[0] << 8) | (u16)p[1];
}

static inline u32 rd_be32(volatile const u8 *p)
{
	return ((u32)p[0] << 24) | ((u32)p[1] << 16) |
	       ((u32)p[2] << 8) | (u32)p[3];
}

static inline void wr_be16(volatile u8 *p, u16 v)
{
	p[0] = (u8)(v >> 8);
	p[1] = (u8)v;
}

static inline void wr_be32(volatile u8 *p, u32 v)
{
	p[0] = (u8)(v >> 24);
	p[1] = (u8)(v >> 16);
	p[2] = (u8)(v >> 8);
	p[3] = (u8)v;
}

static inline void wr_le32(volatile u8 *p, u32 v)
{
	p[0] = (u8)v;
	p[1] = (u8)(v >> 8);
	p[2] = (u8)(v >> 16);
	p[3] = (u8)(v >> 24);
}

static void pe_copy_bytes(volatile u8 *dst, volatile const u8 *src, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++)
		dst[i] = src[i];
}

static void pe_zero_bytes(volatile u8 *dst, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++)
		dst[i] = 0;
}

static int pe_mac_nonzero(volatile const u8 *m)
{
	return (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]) != 0;
}

static u16 pe_ip4_csum(volatile const u8 *hdr, u32 len)
{
	u32 sum = 0, i;

	for (i = 0; i + 1U < len; i += 2U)
		sum += rd_be16(hdr + i);
	while (sum >> 16)
		sum = (sum & 0xffffU) + (sum >> 16);
	return (u16)(~sum & 0xffffU);
}

static inline void pe_sync(void)
{
	__asm__ volatile(".word 0x0000000f" ::: "memory");
}

static inline void pe_idle_pause(u32 iters)
{
	while (iters--)
		__asm__ volatile("nop");
}

static inline u32 pe_rd32(u32 va)
{
	return *(volatile u32 *)va;
}

static inline void pe_wr32(u32 va, u32 val)
{
	*(volatile u32 *)va = val;
}

static inline u32 read_hw_ns(void)
{
	return (*(volatile u32 *)PE_PTP_TIMER_VA) & PE_PTP_NS_MASK;
}

static inline u32 delta_hw_ns(u32 now, u32 prev)
{
	return (now >= prev) ? (now - prev) : (now + PE_NS_PER_SEC - prev);
}

static inline s32 ptp_diff_ns(u32 a, u32 b)
{
	s32 d = (s32)a - (s32)b;

	if (d > (s32)(PE_NS_PER_SEC / 2U))
		d -= (s32)PE_NS_PER_SEC;
	else if (d < -(s32)(PE_NS_PER_SEC / 2U))
		d += (s32)PE_NS_PER_SEC;
	return d;
}

static inline u32 ptp_add_ns(u32 t, u32 delta)
{
	u32 r = t + delta;

	while (r >= PE_NS_PER_SEC)
		r -= PE_NS_PER_SEC;
	return r;
}

static inline u32 read_cp0_prid(void)
{
	u32 v;

	__asm__ volatile("mfc0 %0, $15" : "=r"(v));
	return v;
}

static inline void log_putc(volatile struct rtl_pe_shm *shm, volatile char *ring, char c)
{
	u32 wr = shm->log_wr;

	ring[wr & PE_LOG_MASK] = c;
	shm->log_wr = wr + 1U;
}

static void log_puts(volatile struct rtl_pe_shm *shm, volatile char *ring, const char *s)
{
	while (*s)
		log_putc(shm, ring, *s++);
}

static void log_hex32(volatile struct rtl_pe_shm *shm, volatile char *ring, u32 v)
{
	static const char hex[17] = "0123456789abcdef";
	int shift;

	log_putc(shm, ring, '0');
	log_putc(shm, ring, 'x');
	for (shift = 28; shift >= 0; shift -= 4)
		log_putc(shm, ring, hex[(v >> shift) & 0xfU]);
}

static void log_u32(volatile struct rtl_pe_shm *shm, volatile char *ring, u32 v)
{
	char tmp[12];
	int n = 0;

	if (!v) {
		log_putc(shm, ring, '0');
		return;
	}
	while (v && n < 11) {
		tmp[n++] = (char)('0' + (v % 10U));
		v /= 10U;
	}
	while (n--)
		log_putc(shm, ring, tmp[n]);
}

static u32 calc_permille(u32 busy, u32 total)
{
	u32 p;

	if (!total)
		return 0;
	if (busy >= total)
		return 1000;
	if (busy <= 0x00400000U) {
		p = (busy * 1000U) / total;
	} else {
		u32 t = total >> 8;

		p = t ? (((busy >> 8) * 1000U) / t) : 0;
	}
	return p > 1000U ? 1000U : p;
}

static u32 pe_fnv1a(volatile const u8 *buf, u32 len, u32 iter)
{
	u32 h = 0x811c9dc5U;
	u32 r, i;

	for (r = 0; r < iter; r++) {
		for (i = 0; i < len; i++) {
			h ^= buf[i];
			h *= 0x01000193U;
		}
	}
	return h;
}

static u32 pe_isqrt(u32 x)
{
	u32 res = 0;
	u32 bit = (x > 65535U) ? (1U << 30) : (1U << 14);

	while (bit > x)
		bit >>= 2;
	while (bit) {
		if (x >= res + bit) {
			x -= res + bit;
			res = (res >> 1) + bit;
		} else {
			res >>= 1;
		}
		bit >>= 2;
	}
	return res ? res : 1U;
}

static u32 calc_pkt_ns(u32 wire_len, u32 rate_kbps)
{
	u32 q, r;

	if (!rate_kbps)
		return 0;
	if (rate_kbps < 64U)
		rate_kbps = 64U;
	if (rate_kbps >= 100000U) {
		u32 kbps_div8 = rate_kbps >> 3;

		return kbps_div8 ? ((wire_len * 1000000U) / kbps_div8) : 0U;
	}
	q = 8000000U / rate_kbps;
	r = 8000000U % rate_kbps;
	return wire_len * q + (wire_len * r) / rate_kbps;
}

static inline u32 slot_wire_len(const struct pe_dp_state *dp, u16 slot_id)
{
	u32 len = (dp->pkt_desc_ctrl[slot_id] >> 8) & 0xffffU;

	return (len > RTL_PE_DMA_HDR_LEN) ? (len - RTL_PE_DMA_HDR_LEN) : len;
}

static void pe_qm_push(u32 cpu_port, u32 pa_eq)
{
	u32 tries = 4096U;

	while (tries--) {
		if (pe_rd32(PE_QM_PUSH_RDY_VA(cpu_port)) & 0x80000000U) {
			pe_wr32(PE_QM_PUSH_PADDR_VA(cpu_port), pa_eq);
			return;
		}
	}
}

static inline void dp_return_slot(volatile struct rtl_pe_shm *shm,
				  volatile u32 *free_ring,
				  struct pe_dp_state *dp, u16 slot_id)
{
	free_ring[dp->free_prod & RTL_PE_FREE_RING_MASK] = slot_id;
	pe_sync();
	dp->free_prod++;
	shm->free_prod = dp->free_prod;
}

static inline u32 dp_reclaim_one(volatile struct rtl_pe_shm *shm,
				 volatile u32 *free_ring,
				 volatile u32 *rx_track,
				 struct pe_dp_state *dp, u32 cpu_port)
{
	u16 slot_id = dp->dma_slot[dp->dma_tail];
	u32 rx_cmd = rx_track[dp->dma_tail];
	u32 got = 0;

	if (slot_id != PE_SLOT_NONE) {
		dp->dma_slot[dp->dma_tail] = PE_SLOT_NONE;
		if (slot_id >= PE_M2U_SLOT_BASE) {
			u32 c = (u32)(slot_id - PE_M2U_SLOT_BASE);

			if (c < RTL_PE_M2U_COPY_SLOTS)
				dp->m2u_copy_busy &= ~(1U << c);
		} else {
			dp_return_slot(shm, free_ring, dp, slot_id);
		}
		got = 1U;
	}
	if (rx_cmd) {
		rx_track[dp->dma_tail] = 0U;
		pe_qm_push(cpu_port, rx_cmd);
		shm->direct_rx_recycled = shm->direct_rx_recycled + 1U;
		got = 1U;
	}
	return got;
}

static u32 dp_reclaim_dma(volatile struct rtl_pe_shm *shm,
			  volatile u32 *free_ring,
			  volatile u32 *rx_track,
			  struct pe_dp_state *dp, u32 vp_va, u32 cpu_port)
{
	u32 hw = pe_rd32(vp_va + PE_DMA_VP_READ_OFF) & RTL_PE_DMA_MASK;
	u32 reclaimed = 0;

	while (((hw - dp->dma_tail) & RTL_PE_DMA_MASK) > RTL_PE_DMA_GUARD) {
		reclaimed += dp_reclaim_one(shm, free_ring, rx_track, dp, cpu_port);
		dp->dma_tail = (dp->dma_tail + 1U) & RTL_PE_DMA_MASK;
		dp->dma_idle_cnt = 0;
	}

	/* When DMA HW has caught up completely and remained idle, drain final <=2 guard slots */
	if (dp->dma_tail != dp->dma_head && hw == dp->dma_head) {
		if (++dp->dma_idle_cnt >= 40U) {
			while (dp->dma_tail != dp->dma_head) {
				reclaimed += dp_reclaim_one(shm, free_ring, rx_track, dp, cpu_port);
				dp->dma_tail = (dp->dma_tail + 1U) & RTL_PE_DMA_MASK;
			}
			dp->dma_idle_cnt = 0;
		}
	} else {
		dp->dma_idle_cnt = 0;
	}

	shm->dma_tx_tail = dp->dma_tail;
	return reclaimed;
}

static inline u32 dp_dma_avail(const struct pe_dp_state *dp)
{
	u32 free = (dp->dma_tail - dp->dma_head - 1U) & RTL_PE_DMA_MASK;

	return (free > RTL_PE_DMA_GUARD) ? (free - RTL_PE_DMA_GUARD) : 0U;
}

static int dp_submit_dma(volatile struct rtl_pe_shm *shm,
			 volatile struct rtl_pe_dma_desc *dma_desc,
			 volatile u32 *rx_track,
			 struct pe_dp_state *dp, u32 vp_va, u32 pool_dma,
			 u16 slot_id)
{
	u32 idx = dp->dma_head;
	u32 next_head;

	if (!dp_dma_avail(dp))
		return -1;

	dma_desc[idx].addr = pool_dma + ((u32)slot_id * RTL_PE_SLOT_SIZE);
	dma_desc[idx].ctrl = dp->pkt_desc_ctrl[slot_id];
	dp->dma_slot[idx] = slot_id;
	rx_track[idx] = 0U;

	next_head = (idx + 1U) & RTL_PE_DMA_MASK;
	pe_sync();
	dp->dma_head = next_head;
	pe_wr32(vp_va + PE_DMA_VP_WRITE_OFF, next_head);
	pe_wr32(vp_va + PE_DMA_VP_MISC_IRQ_OFF, PE_DMA_VP_MISC_IRQ_TX);
	shm->dma_tx_head = next_head;
	return 0;
}

static int dp_submit_direct_dma_slot(volatile struct rtl_pe_shm *shm,
				     volatile struct rtl_pe_dma_desc *dma_desc,
				     volatile u32 *rx_track,
				     struct pe_dp_state *dp, u32 vp_va,
				     u32 hdr_va, u32 hdr_pa, u32 wire_len,
				     u32 out_ldpid, u32 lspid, u32 pa_eq,
				     u16 track_slot)
{
	u32 idx = dp->dma_head;
	u32 next_head, hdr_hi;
	volatile u8 *h = (volatile u8 *)hdr_va;

	if (!dp_dma_avail(dp))
		return -1;

	if (wire_len < 60U) {
		pe_zero_bytes(h + RTL_PE_DMA_HDR_LEN + wire_len, 60U - wire_len);
		wire_len = 60U;
	}

	/* 16B DMA_LSO TX header: lso_para0=0, lso_para1=wire_len, header_a */
	hdr_hi = ((out_ldpid & 0x3fU) << 3) |
		 ((lspid & 0x3fU) << 9) |
		 ((wire_len & 0x3fffU) << 15) |
		 ((out_ldpid == 0x19U) ? 0U : (1U << 29));
	wr_le32(h + 0, 0U);
	wr_le32(h + 4, wire_len & 0xffffU);
	wr_le32(h + 8, 0U);
	wr_le32(h + 12, hdr_hi);

	dma_desc[idx].addr = hdr_pa;
	dma_desc[idx].ctrl = 0x61000002U | (((wire_len + RTL_PE_DMA_HDR_LEN) & 0xffffU) << 8);
	dp->dma_slot[idx] = track_slot;
	rx_track[idx] = pa_eq;

	next_head = (idx + 1U) & RTL_PE_DMA_MASK;
	pe_sync();
	dp->dma_head = next_head;
	pe_wr32(vp_va + PE_DMA_VP_WRITE_OFF, next_head);
	pe_wr32(vp_va + PE_DMA_VP_MISC_IRQ_OFF, PE_DMA_VP_MISC_IRQ_TX);
	shm->dma_tx_head = next_head;
	return 0;
}

static inline int dp_submit_direct_dma(volatile struct rtl_pe_shm *shm,
				       volatile struct rtl_pe_dma_desc *dma_desc,
				       volatile u32 *rx_track,
				       struct pe_dp_state *dp, u32 vp_va,
				       u32 hdr_va, u32 hdr_pa, u32 wire_len,
				       u32 out_ldpid, u32 lspid, u32 pa_eq)
{
	return dp_submit_direct_dma_slot(shm, dma_desc, rx_track, dp, vp_va,
					 hdr_va, hdr_pa, wire_len, out_ldpid,
					 lspid, pa_eq, PE_SLOT_NONE);
}

static void fq_list_push(struct pe_dp_state *dp, u8 f, u8 target_list)
{
	if (target_list == PE_FLOW_IN_NONE)
		return;
	dp->flow_qnext[f] = PE_FLOW_NONE;
	dp->flow_list[f] = target_list;
	if (target_list == PE_FLOW_IN_NEW) {
		if (dp->new_head == PE_FLOW_NONE)
			dp->new_head = f;
		else
			dp->flow_qnext[dp->new_tail] = f;
		dp->new_tail = f;
	} else {
		if (dp->old_head == PE_FLOW_NONE)
			dp->old_head = f;
		else
			dp->flow_qnext[dp->old_tail] = f;
		dp->old_tail = f;
	}
}

static u8 fq_list_pop(struct pe_dp_state *dp, u8 from_list)
{
	u8 f;

	if (from_list == PE_FLOW_IN_NEW) {
		f = dp->new_head;
		if (f != PE_FLOW_NONE) {
			dp->new_head = dp->flow_qnext[f];
			if (dp->new_head == PE_FLOW_NONE)
				dp->new_tail = PE_FLOW_NONE;
			dp->flow_qnext[f] = PE_FLOW_NONE;
			dp->flow_list[f] = PE_FLOW_IN_NONE;
		}
	} else {
		f = dp->old_head;
		if (f != PE_FLOW_NONE) {
			dp->old_head = dp->flow_qnext[f];
			if (dp->old_head == PE_FLOW_NONE)
				dp->old_tail = PE_FLOW_NONE;
			dp->flow_qnext[f] = PE_FLOW_NONE;
			dp->flow_list[f] = PE_FLOW_IN_NONE;
		}
	}
	return f;
}

static u16 fq_flow_pop_pkt(struct pe_dp_state *dp, u8 f)
{
	u16 slot = dp->flow_head[f];

	if (slot == PE_SLOT_NONE)
		return PE_SLOT_NONE;
	dp->flow_head[f] = dp->pkt_next[slot];
	if (dp->flow_head[f] == PE_SLOT_NONE)
		dp->flow_tail[f] = PE_SLOT_NONE;
	dp->pkt_next[slot] = PE_SLOT_NONE;
	dp->flow_qlen[f]--;
	dp->fq_total_q--;
	if (dp->pkt_flags[slot] & PE_PKT_FLAG_WAN)
		dp->fq_wan_q--;
	return slot;
}

/*
 * Parse optional VLAN / PPPoE L2 tags and set ECN Congestion Experienced (CE)
 * bit on IPv4/IPv6 ECT(0)/ECT(1) packets without unaligned loads.
 * Returns 1 if ECN-capable (already CE or newly marked CE), 0 if Not-ECT / non-IP.
 */
static int pe_try_ecn_mark(u32 pool_va, u16 slot_id, u32 wire_len, u32 prefix_len)
{
	volatile u8 *pkt = (volatile u8 *)(pool_va + ((u32)slot_id * RTL_PE_SLOT_SIZE) +
					   RTL_PE_DMA_HDR_LEN);
	u32 off = prefix_len + 12U;
	u16 proto;
	u32 tags = 0;

	if (wire_len < prefix_len + 14U)
		return 0;

	proto = ((u16)pkt[off] << 8) | pkt[off + 1U];
	off += 2U;

	while (proto == PE_ETH_P_8021Q || proto == PE_ETH_P_8021AD ||
	       proto == PE_ETH_P_QINQ_OLD) {
		if (wire_len < off + 4U || tags++ >= 2U)
			return 0;
		proto = ((u16)pkt[off + 2U] << 8) | pkt[off + 3U];
		off += 4U;
	}

	if (proto == PE_ETH_P_PPP_SES) {
		u16 ppp;

		if (wire_len < off + 8U)
			return 0;
		ppp = ((u16)pkt[off + 6U] << 8) | pkt[off + 7U];
		off += 8U;
		if (ppp == PE_PPP_IP)
			proto = PE_ETH_P_IP;
		else if (ppp == PE_PPP_IPV6)
			proto = PE_ETH_P_IPV6;
		else
			return 0;
	}

	if (proto == PE_ETH_P_IP) {
		u8 tos, ecn, new_tos;
		u16 old_csum, new_csum;
		u32 check;

		if (wire_len < off + 20U || (pkt[off] >> 4) != 4U)
			return 0;
		tos = pkt[off + 1U];
		ecn = tos & 0x03U;
		if (!ecn)
			return 0;
		if (ecn == 3U)
			return 1;
		new_tos = tos | 0x03U;
		old_csum = ((u16)pkt[off + 10U] << 8) | pkt[off + 11U];
		check = ((~old_csum) & 0xffffU) + (u32)(new_tos - tos);
		check = (check & 0xffffU) + (check >> 16);
		new_csum = (u16)((~check) & 0xffffU);
		pkt[off + 1U] = new_tos;
		pkt[off + 10U] = (u8)(new_csum >> 8);
		pkt[off + 11U] = (u8)new_csum;
		pe_sync();
		return 1;
	}

	if (proto == PE_ETH_P_IPV6) {
		u8 b1, ecn;

		if (wire_len < off + 40U || (pkt[off] >> 4) != 6U)
			return 0;
		b1 = pkt[off + 1U];
		ecn = (b1 >> 4) & 0x03U;
		if (!ecn)
			return 0;
		if (ecn == 3U)
			return 1;
		pkt[off + 1U] = b1 | 0x30U;
		pe_sync();
		return 1;
	}

	return 0;
}

static u8 pe_hash_slot(u32 pool_va, u16 slot_id, u32 wire_len, u32 prefix_len, u32 hint)
{
	if (hint) {
		u32 h = hint ^ (hint >> 6) ^ (hint >> 12);

		return (u8)(h & PE_FQ_FLOW_MASK);
	}
	{
		volatile u8 *pkt = (volatile u8 *)(pool_va +
						   ((u32)slot_id * RTL_PE_SLOT_SIZE) +
						   RTL_PE_DMA_HDR_LEN + prefix_len);
		u32 h = 0x811c9dc5U;
		u32 i, n = (wire_len > prefix_len + 14U) ? 14U :
			   ((wire_len > prefix_len) ? (wire_len - prefix_len) : 0U);

		for (i = 0; i < n; i++) {
			h ^= pkt[i];
			h *= 0x01000193U;
		}
		return (u8)((h ^ (h >> 6)) & PE_FQ_FLOW_MASK);
	}
}

static void fq_drop_fattest(volatile struct rtl_pe_shm *shm,
			    volatile u32 *free_ring,
			    struct pe_dp_state *dp)
{
	u8 f, best = 0;
	u16 best_len = 0;
	u16 dropped;

	for (f = 0; f < PE_FQ_FLOWS; f++) {
		if (dp->flow_qlen[f] > best_len) {
			best_len = dp->flow_qlen[f];
			best = f;
		}
	}
	if (!best_len)
		return;
	dropped = fq_flow_pop_pkt(dp, best);
	if (dropped != PE_SLOT_NONE) {
		dp_return_slot(shm, free_ring, dp, dropped);
		shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].drops++;
	}
}

static void dp_reset_queues(volatile struct rtl_pe_shm *shm,
			    volatile u32 *free_ring,
			    volatile u32 *rx_track,
			    struct pe_dp_state *dp, u32 cpu_port,
			    int drop_queued)
{
	u32 i;

	for (i = 0; i < RTL_PE_DMA_ENTRIES; i++) {
		u16 s = dp->dma_slot[i];
		u32 rc = rx_track[i];

		if (s != PE_SLOT_NONE) {
			dp->dma_slot[i] = PE_SLOT_NONE;
			if (s < PE_M2U_SLOT_BASE)
				dp_return_slot(shm, free_ring, dp, s);
		}
		if (rc) {
			rx_track[i] = 0U;
			pe_qm_push(cpu_port, rc);
			shm->direct_rx_recycled = shm->direct_rx_recycled + 1U;
		}
	}
	dp->dma_head = 0;
	dp->dma_tail = 0;
	dp->fq_tb_valid = 0;
	dp->mcast_tb_valid = 0;
	dp->m2u_copy_busy = 0;
	dp->m2u_copy_next = 0;

	if (drop_queued) {
		for (i = 0; i < PE_FQ_FLOWS; i++) {
			while (dp->flow_head[i] != PE_SLOT_NONE) {
				u16 s = fq_flow_pop_pkt(dp, (u8)i);

				dp_return_slot(shm, free_ring, dp, s);
			}
		}
		while (dp->mcast_head != PE_SLOT_NONE) {
			u16 s = dp->mcast_head;

			dp->mcast_head = dp->pkt_next[s];
			dp->pkt_next[s] = PE_SLOT_NONE;
			dp->mcast_qlen--;
			dp_return_slot(shm, free_ring, dp, s);
		}
		dp->mcast_tail = PE_SLOT_NONE;
		shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].qdepth = 0;
		shm->feat[RTL_PE_FEAT_MCAST_BIT].qdepth = 0;
	}
}

static void dp_init(struct pe_dp_state *dp)
{
	u32 i;

	for (i = 0; i < RTL_PE_POOL_SLOTS; i++) {
		dp->pkt_next[i] = PE_SLOT_NONE;
		dp->pkt_enq_ns[i] = 0;
		dp->pkt_desc_ctrl[i] = 0;
		dp->pkt_prefix[i] = 0;
		dp->pkt_flags[i] = 0;
	}
	for (i = 0; i < PE_FQ_FLOWS; i++) {
		dp->flow_head[i] = PE_SLOT_NONE;
		dp->flow_tail[i] = PE_SLOT_NONE;
		dp->flow_qlen[i] = 0;
		dp->flow_deficit[i] = 0;
		dp->flow_qnext[i] = PE_FLOW_NONE;
		dp->flow_list[i] = PE_FLOW_IN_NONE;
		dp->codel_first_above[i] = 0;
		dp->codel_drop_next[i] = 0;
		dp->codel_count[i] = 0;
		dp->codel_lastcount[i] = 0;
		dp->codel_flags[i] = 0;
	}
	for (i = 0; i < RTL_PE_DMA_ENTRIES; i++)
		dp->dma_slot[i] = PE_SLOT_NONE;

	dp->new_head = PE_FLOW_NONE;
	dp->new_tail = PE_FLOW_NONE;
	dp->old_head = PE_FLOW_NONE;
	dp->old_tail = PE_FLOW_NONE;
	dp->mcast_head = PE_SLOT_NONE;
	dp->mcast_tail = PE_SLOT_NONE;
	dp->mcast_qlen = 0;
	dp->fq_total_q = 0;
	dp->fq_wan_q = 0;
	dp->dma_idle_cnt = 0;
	dp->tx_cons = 0;
	dp->free_prod = 0;
	dp->dma_head = 0;
	dp->dma_tail = 0;
	dp->fq_tb_ns = 0;
	dp->fq_tb_valid = 0;
	dp->mcast_tb_ns = 0;
	dp->mcast_tb_valid = 0;
	for (i = 0; i < PE_QM_VOQS; i++)
		dp->rx_rd[i] = 0;
	dp->m2u_copy_busy = 0;
	dp->m2u_copy_next = 0;
}

static u32 dp_drain_tx_ring(volatile struct rtl_pe_shm *shm,
			    volatile struct rtl_pe_tx_desc *tx_ring,
			    volatile u32 *free_ring,
			    struct pe_dp_state *dp, u32 pool_va,
			    u32 feature_mask, u32 fq_limit, u32 fq_quantum,
			    u32 now_ns)
{
	u32 prod = shm->tx_prod;
	u32 count = 0;

	while (dp->tx_cons != prod && count < 32U) {
		volatile struct rtl_pe_tx_desc *td = &tx_ring[dp->tx_cons & RTL_PE_TX_RING_MASK];
		u32 slot_id32 = td->slot_id;
		u32 desc_ctrl = td->desc_ctrl;
		u16 feat_id = td->feat_id;
		u16 prefix_len = td->prefix_len;
		u32 flow_hint = td->flow_hint;
		u32 flags = td->flags;
		u16 slot_id;

		dp->tx_cons++;
		count++;

		if (slot_id32 >= RTL_PE_POOL_SLOTS)
			continue;
		slot_id = (u16)slot_id32;
		dp->pkt_desc_ctrl[slot_id] = desc_ctrl;
		dp->pkt_enq_ns[slot_id] = now_ns;
		dp->pkt_prefix[slot_id] = (prefix_len <= 64U) ? (u8)prefix_len : 64U;
		dp->pkt_next[slot_id] = PE_SLOT_NONE;

		if (feat_id == RTL_PE_FEAT_MCAST_BIT &&
		    ((feature_mask & RTL_PE_FEAT_MCAST) || !dp->mcast_qlen)) {
			if (dp->mcast_qlen >= 64U) {
				dp_return_slot(shm, free_ring, dp, slot_id);
				shm->feat[RTL_PE_FEAT_MCAST_BIT].drops++;
				continue;
			}
			dp->pkt_flags[slot_id] = PE_PKT_FLAG_MCAST;
			if (dp->mcast_head == PE_SLOT_NONE)
				dp->mcast_head = slot_id;
			else
				dp->pkt_next[dp->mcast_tail] = slot_id;
			dp->mcast_tail = slot_id;
			dp->mcast_qlen++;
		} else {
			u32 wire_len = slot_wire_len(dp, slot_id);
			u8 f = pe_hash_slot(pool_va, slot_id, wire_len,
					    dp->pkt_prefix[slot_id], flow_hint);

			dp->pkt_flags[slot_id] = (flags & RTL_PE_TX_FLAG_WAN) ? PE_PKT_FLAG_WAN : 0U;
			if (dp->fq_total_q >= fq_limit)
				fq_drop_fattest(shm, free_ring, dp);

			if (dp->flow_head[f] == PE_SLOT_NONE)
				dp->flow_head[f] = slot_id;
			else
				dp->pkt_next[dp->flow_tail[f]] = slot_id;
			dp->flow_tail[f] = slot_id;
			dp->flow_qlen[f]++;
			dp->fq_total_q++;
			if (dp->pkt_flags[slot_id] & PE_PKT_FLAG_WAN)
				dp->fq_wan_q++;

			if (dp->flow_list[f] == PE_FLOW_IN_NONE) {
				dp->flow_deficit[f] = (s16)fq_quantum;
				fq_list_push(dp, f, PE_FLOW_IN_NEW);
			}
		}
	}

	if (count) {
		pe_sync();
		shm->tx_cons = dp->tx_cons;
	}
	return count;
}

static u32 dp_service_mcast(volatile struct rtl_pe_shm *shm,
			    volatile struct rtl_pe_dma_desc *dma_desc,
			    volatile u32 *rx_track,
			    struct pe_dp_state *dp, u32 vp_va, u32 pool_dma,
			    u32 mcast_rate_kbps, u32 now_ns)
{
	u32 sent = 0;

	while (dp->mcast_head != PE_SLOT_NONE && sent < 8U) {
		u16 slot_id = dp->mcast_head;
		u32 wire_len = slot_wire_len(dp, slot_id);
		u32 pkt_ns = calc_pkt_ns(wire_len, mcast_rate_kbps);

		if (pkt_ns) {
			if (!dp->mcast_tb_valid) {
				dp->mcast_tb_ns = now_ns;
				dp->mcast_tb_valid = 1;
			} else {
				s32 diff = ptp_diff_ns(now_ns, dp->mcast_tb_ns);

				if (diff < 0)
					break;
				if (diff > 500000)
					dp->mcast_tb_ns = ptp_add_ns(now_ns, PE_NS_PER_SEC - 500000U);
			}
		}

		if (dp_submit_dma(shm, dma_desc, rx_track, dp, vp_va, pool_dma, slot_id) < 0)
			break;

		dp->mcast_head = dp->pkt_next[slot_id];
		if (dp->mcast_head == PE_SLOT_NONE)
			dp->mcast_tail = PE_SLOT_NONE;
		dp->pkt_next[slot_id] = PE_SLOT_NONE;
		dp->mcast_qlen--;

		if (pkt_ns)
			dp->mcast_tb_ns = ptp_add_ns(dp->mcast_tb_ns, pkt_ns);

		shm->feat[RTL_PE_FEAT_MCAST_BIT].packets++;
		shm->feat[RTL_PE_FEAT_MCAST_BIT].bytes += wire_len;
		sent++;
	}
	return sent;
}

/* Dequeue one packet from flow f applying CoDel AQM + optional ECN CE */
static u16 fq_codel_dequeue_flow(volatile struct rtl_pe_shm *shm,
				 volatile u32 *free_ring,
				 struct pe_dp_state *dp, u8 f,
				 u32 pool_va, u32 target_ns, u32 interval_ns,
				 u32 ecn_en, u32 now_ns)
{
	u16 slot = fq_flow_pop_pkt(dp, f);
	u32 sojourn;
	u8 cflags;

	if (slot == PE_SLOT_NONE) {
		dp->codel_flags[f] &= ~(PE_CODEL_ABOVE | PE_CODEL_DROPPING);
		return PE_SLOT_NONE;
	}

	sojourn = delta_hw_ns(now_ns, dp->pkt_enq_ns[slot]);
	cflags = dp->codel_flags[f];

	if (sojourn < target_ns || dp->fq_total_q <= 1U) {
		dp->codel_flags[f] &= ~(PE_CODEL_ABOVE | PE_CODEL_DROPPING);
		return slot;
	}

	if (!(cflags & PE_CODEL_ABOVE)) {
		dp->codel_first_above[f] = ptp_add_ns(now_ns, interval_ns);
		dp->codel_flags[f] |= PE_CODEL_ABOVE;
		return slot;
	}

	if (ptp_diff_ns(now_ns, dp->codel_first_above[f]) < 0)
		return slot;

	if (cflags & PE_CODEL_DROPPING) {
		while (ptp_diff_ns(now_ns, dp->codel_drop_next[f]) >= 0) {
			u32 wlen = slot_wire_len(dp, slot);

			if (ecn_en && pe_try_ecn_mark(pool_va, slot, wlen,
						      dp->pkt_prefix[slot])) {
				dp->codel_count[f]++;
				dp->codel_drop_next[f] = ptp_add_ns(dp->codel_drop_next[f],
								    interval_ns / pe_isqrt(dp->codel_count[f]));
				shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].ecn_marks++;
				return slot;
			}

			dp_return_slot(shm, free_ring, dp, slot);
			shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].drops++;
			dp->codel_count[f]++;
			dp->codel_drop_next[f] = ptp_add_ns(dp->codel_drop_next[f],
							    interval_ns / pe_isqrt(dp->codel_count[f]));

			slot = fq_flow_pop_pkt(dp, f);
			if (slot == PE_SLOT_NONE) {
				dp->codel_flags[f] &= ~(PE_CODEL_ABOVE | PE_CODEL_DROPPING);
				return PE_SLOT_NONE;
			}
			sojourn = delta_hw_ns(now_ns, dp->pkt_enq_ns[slot]);
			if (sojourn < target_ns) {
				dp->codel_flags[f] &= ~(PE_CODEL_ABOVE | PE_CODEL_DROPPING);
				return slot;
			}
		}
		return slot;
	}

	/* Enter dropping state */
	{
		u32 delta;
		u32 wlen = slot_wire_len(dp, slot);

		if (ecn_en && pe_try_ecn_mark(pool_va, slot, wlen,
					      dp->pkt_prefix[slot])) {
			shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].ecn_marks++;
		} else {
			dp_return_slot(shm, free_ring, dp, slot);
			shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].drops++;
			slot = fq_flow_pop_pkt(dp, f);
			if (slot == PE_SLOT_NONE) {
				dp->codel_flags[f] &= ~(PE_CODEL_ABOVE | PE_CODEL_DROPPING);
				return PE_SLOT_NONE;
			}
		}

		dp->codel_flags[f] |= PE_CODEL_DROPPING;
		delta = (dp->codel_count[f] > dp->codel_lastcount[f]) ?
			(u32)(dp->codel_count[f] - dp->codel_lastcount[f]) : 1U;
		if (dp->codel_count[f] > 2U &&
		    ptp_diff_ns(now_ns, ptp_add_ns(dp->codel_drop_next[f], interval_ns << 2)) < 0)
			dp->codel_count[f] = (u16)((delta > 1U) ? delta : 1U);
		else
			dp->codel_count[f] = 1U;
		dp->codel_lastcount[f] = dp->codel_count[f];
		dp->codel_drop_next[f] = ptp_add_ns(now_ns,
						    interval_ns / pe_isqrt(dp->codel_count[f]));
		return slot;
	}
}

static u32 dp_service_fq_codel(volatile struct rtl_pe_shm *shm,
			       volatile struct rtl_pe_dma_desc *dma_desc,
			       volatile u32 *free_ring,
			       volatile u32 *rx_track,
			       struct pe_dp_state *dp, u32 vp_va, u32 pool_dma,
			       u32 pool_va, u32 rate_kbps, u32 target_ns,
			       u32 interval_ns, u32 quantum, u32 ecn_en,
			       u32 now_ns)
{
	u32 sent = 0;
	u32 steps = 0;

	while (dp->fq_total_q && sent < 8U && steps++ < 128U) {
		u8 from_list, f;
		u16 slot_id, peek_slot;
		u32 wire_len, pkt_ns, is_wan;
		u32 wan_gated = 0;

		if (!dp_dma_avail(dp))
			break;

		/* WAN-only token bucket gate (leaves LAN download TX unthrottled) */
		if (rate_kbps && dp->fq_wan_q) {
			if (!dp->fq_tb_valid) {
				dp->fq_tb_ns = now_ns;
				dp->fq_tb_valid = 1;
			} else {
				s32 diff = ptp_diff_ns(now_ns, dp->fq_tb_ns);

				if (diff < 0)
					wan_gated = 1;
				else if (diff > 250000)
					dp->fq_tb_ns = ptp_add_ns(now_ns, PE_NS_PER_SEC - 250000U);
			}
		}

		if (wan_gated && dp->fq_wan_q >= dp->fq_total_q)
			break;

		from_list = (dp->new_head != PE_FLOW_NONE) ? PE_FLOW_IN_NEW : PE_FLOW_IN_OLD;
		if (from_list == PE_FLOW_IN_OLD && dp->old_head == PE_FLOW_NONE)
			break;

		f = fq_list_pop(dp, from_list);
		if (f == PE_FLOW_NONE)
			break;

		peek_slot = dp->flow_head[f];
		if (wan_gated && peek_slot != PE_SLOT_NONE &&
		    (dp->pkt_flags[peek_slot] & PE_PKT_FLAG_WAN)) {
			fq_list_push(dp, f, PE_FLOW_IN_OLD);
			continue;
		}

		if (dp->flow_deficit[f] <= 0) {
			dp->flow_deficit[f] += (s16)quantum;
			fq_list_push(dp, f, PE_FLOW_IN_OLD);
			continue;
		}

		slot_id = fq_codel_dequeue_flow(shm, free_ring, dp, f, pool_va,
						target_ns, interval_ns, ecn_en, now_ns);
		if (slot_id == PE_SLOT_NONE) {
			if (dp->flow_head[f] != PE_SLOT_NONE)
				fq_list_push(dp, f, PE_FLOW_IN_OLD);
			else if (from_list == PE_FLOW_IN_NEW)
				fq_list_push(dp, f, PE_FLOW_IN_OLD);
			continue;
		}

		wire_len = slot_wire_len(dp, slot_id);
		is_wan = dp->pkt_flags[slot_id] & PE_PKT_FLAG_WAN;
		dp->flow_deficit[f] -= (s16)wire_len;
		if (dp->flow_head[f] != PE_SLOT_NONE)
			fq_list_push(dp, f, from_list);
		else if (from_list == PE_FLOW_IN_NEW)
			fq_list_push(dp, f, PE_FLOW_IN_OLD);

		if (dp_submit_dma(shm, dma_desc, rx_track, dp, vp_va, pool_dma, slot_id) < 0) {
			dp_return_slot(shm, free_ring, dp, slot_id);
			shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].drops++;
			break;
		}

		if (is_wan && rate_kbps) {
			pkt_ns = calc_pkt_ns(wire_len, rate_kbps);
			if (pkt_ns)
				dp->fq_tb_ns = ptp_add_ns(dp->fq_tb_ns, pkt_ns);
		}

		shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].packets++;
		shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].bytes += wire_len;
		sent++;
	}
	return sent;
}

/* ===================== HW Crypto Engine (ATU[7] 0xb5000000) ===================== */

static void pe_crypto_hw_init(void)
{
	pe_wr32(PE_CRYPTO_VA + PE_CR_CTRL_STAT,
		pe_rd32(PE_CRYPTO_VA + PE_CR_CTRL_STAT) | 0x80000001U);
	pe_idle_pause(400U);
	pe_wr32(PE_CRYPTO_VA + PE_CR_CTRL_STAT,
		pe_rd32(PE_CRYPTO_VA + PE_CR_CTRL_STAT) & ~0x80U);
	pe_wr32(PE_CRYPTO_VA + PE_CR_MODE_CTRL,
		pe_rd32(PE_CRYPTO_VA + PE_CR_MODE_CTRL) | 0x0000061eU);
	pe_wr32(PE_CRYPTO_VA + PE_CR_DMA_BURST,
		pe_rd32(PE_CRYPTO_VA + PE_CR_DMA_BURST) | 0x01010000U);
	pe_wr32(PE_CRYPTO_VA + PE_CR_ERR_STAT, 0x0000ffffU);
	pe_wr32(PE_CRYPTO_VA + PE_CR_CTRL_STAT, 0x00000010U);
	pe_wr32(PE_CRYPTO_VA + PE_CR_IRQ_CTRL, 0x0000ffffU);
	pe_sync();
}

static inline void pe_cr_src(u32 w0, u32 addr)
{
	pe_sync();
	pe_wr32(PE_CRYPTO_VA + PE_CR_SRC_W0, w0);
	pe_wr32(PE_CRYPTO_VA + PE_CR_SRC_ADDR, addr);
}

static inline void pe_cr_dst(u32 w0, u32 addr)
{
	pe_sync();
	pe_wr32(PE_CRYPTO_VA + PE_CR_DST_W0, w0);
	pe_wr32(PE_CRYPTO_VA + PE_CR_DST_ADDR, addr);
}

static int pe_crypto_wait_done(void)
{
	u32 loops = 200000U;

	while (loops--) {
		u32 err = pe_rd32(PE_CRYPTO_VA + PE_CR_ERR_STAT);
		u32 st;

		if (err) {
			pe_wr32(PE_CRYPTO_VA + PE_CR_ERR_STAT, err);
			pe_crypto_hw_init();
			return -1;
		}
		st = pe_rd32(PE_CRYPTO_VA + PE_CR_CTRL_STAT);
		if (st & 0x10U) {
			pe_wr32(PE_CRYPTO_VA + PE_CR_CTRL_STAT, 0x10U);
			pe_sync();
			return 0;
		}
	}
	pe_crypto_hw_init();
	return -1;
}

static u32 pe_aes_kl(u32 keylen)
{
	if (keylen == 32U)
		return 2U;
	if (keylen == 24U)
		return 1U;
	return 0U;
}

static void pe_crypto_clear_key_slot(void)
{
	u32 i;

	for (i = 0; i < 8U; i++)
		pe_wr32(PE_CRYPTO_VA + PE_CR_KEY_SLOT0 + i * 4U, 0U);
	pe_sync();
}

static int pe_crypto_gcm(u32 sc_va, u32 sc_pa, u32 enc,
			 volatile const u8 *key, u32 keylen,
			 const u8 *iv12, const u8 *aad, u32 aad_len,
			 u32 src_pa, u32 dst_pa, u32 pt_len)
{
	volatile u32 *cmd = (volatile u32 *)(sc_va + PE_CR_OFF_CMD);
	volatile u8 *ivp = (volatile u8 *)(sc_va + PE_CR_OFF_IV);
	volatile u8 *aadp = (volatile u8 *)(sc_va + PE_CR_OFF_AAD);
	volatile u8 *zerop = (volatile u8 *)(sc_va + PE_CR_OFF_ZERO);
	u32 kl = pe_aes_kl(keylen);
	u32 aad_pad = (16U - (aad_len & 0xfU)) & 0xfU;
	u32 data_pad = (16U - (pt_len & 0xfU)) & 0xfU;
	u32 i;
	int rc;

	for (i = 0; i < 8U; i++) {
		u32 w = (i * 4U < keylen) ? rd_be32(key + i * 4U) : 0U;

		pe_wr32(PE_CRYPTO_VA + PE_CR_KEY_SLOT0 + i * 4U, w);
	}

	for (i = 0; i < 7U; i++)
		cmd[i] = 0U;
	cmd[0] = (enc ? 0x40000088U : 0x40000008U) | (kl << 8);
	cmd[1] = 0x00020000U | ((pt_len & 0xfU) << 4) | (aad_len & 0xfU);
	cmd[2] = ((((aad_len + 15U) >> 4) & 0x3fU) << 8) |
		 (((pt_len + 15U) >> 4) << 16);

	for (i = 0; i < 12U; i++)
		ivp[i] = iv12[i];
	ivp[12] = 0;
	ivp[13] = 0;
	ivp[14] = 0;
	ivp[15] = 1;

	for (i = 0; i < aad_len; i++)
		aadp[i] = aad[i];
	pe_zero_bytes(zerop, 16U);
	pe_sync();

	pe_cr_dst(0x68000000U | (pt_len & 0xffffffU), dst_pa);
	pe_cr_dst(0x50000000U | 16U, sc_pa + PE_CR_OFF_ICV);

	pe_cr_src(0x67008000U, sc_pa + PE_CR_OFF_CMD);
	pe_cr_src(0x64008040U, sc_pa + PE_CR_OFF_IV);
	if (aad_len) {
		pe_cr_src(0x40000000U | ((aad_len & 0x1fU) << 8),
			  sc_pa + PE_CR_OFF_AAD);
		if (aad_pad)
			pe_cr_src(0x40000000U | ((aad_pad & 0xfU) << 8),
				  sc_pa + PE_CR_OFF_ZERO);
	}
	pe_cr_src((data_pad ? 0x40000000U : 0x50000000U) |
		  ((pt_len & 0x3fffU) << 14), src_pa);
	if (data_pad)
		pe_cr_src(0x50000000U | ((data_pad & 0x3fffU) << 14),
			  sc_pa + PE_CR_OFF_ZERO);

	rc = pe_crypto_wait_done();
	pe_crypto_clear_key_slot();
	return rc;
}

/* NIST SP 800-38D AES-128-GCM KAT (encrypt + decrypt verify via ATU[7]) */
static u32 pe_crypto_run_kat(volatile struct rtl_pe_shm *shm,
			     u32 sc_va, u32 sc_pa)
{
	static const u8 kat_key[16] = {
		0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c,
		0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08
	};
	static const u8 kat_iv[12] = {
		0xca, 0xfe, 0xba, 0xbe, 0xfa, 0xce, 0xdb, 0xad,
		0xde, 0xca, 0xf8, 0x88
	};
	static const u8 kat_aad[20] = {
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
		0xab, 0xad, 0xda, 0xd2
	};
	static const u8 kat_pt[32] = {
		0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5,
		0xa5, 0x59, 0x09, 0xc5, 0xaf, 0xf5, 0x26, 0x9a,
		0x86, 0xa7, 0xa9, 0x53, 0x15, 0x34, 0xf7, 0xda,
		0x2e, 0x4c, 0x30, 0x3d, 0x8a, 0x31, 0x8a, 0x72
	};
	static const u8 kat_ct[32] = {
		0x42, 0x83, 0x1e, 0xc2, 0x21, 0x77, 0x74, 0x24,
		0x4b, 0x72, 0x21, 0xb7, 0x84, 0xd0, 0xd4, 0x9c,
		0xe3, 0xaa, 0x21, 0x2f, 0x2c, 0x02, 0xa4, 0xe0,
		0x35, 0xc1, 0x7e, 0x23, 0x29, 0xac, 0xa1, 0x2e
	};
	static const u8 kat_tag[16] = {
		0xe1, 0x3e, 0x14, 0x34, 0x28, 0x5a, 0x94, 0x26,
		0xad, 0xdf, 0xbf, 0xc2, 0x70, 0xd2, 0x7f, 0x16
	};
	volatile u8 *ksrc = (volatile u8 *)(sc_va + PE_CR_OFF_KAT_SRC);
	volatile u8 *kdst = (volatile u8 *)(sc_va + PE_CR_OFF_KAT_DST);
	volatile u8 *kicv = (volatile u8 *)(sc_va + PE_CR_OFF_ICV);
	u32 rev, i;

	rev = pe_rd32(PE_CRYPTO_VA + PE_CR_REV);
	shm->crypto_rev = rev;
	if (rev != PE_CR_REV_EXPECT)
		return 0U;

	pe_crypto_hw_init();
	for (i = 0; i < 32U; i++)
		ksrc[i] = kat_pt[i];
	if (pe_crypto_gcm(sc_va, sc_pa, 1U, kat_key, 16U, kat_iv, kat_aad, 20U,
			  sc_pa + PE_CR_OFF_KAT_SRC, sc_pa + PE_CR_OFF_KAT_DST,
			  32U) != 0)
		return 0U;
	for (i = 0; i < 32U; i++)
		if (kdst[i] != kat_ct[i])
			return 0U;
	for (i = 0; i < 16U; i++)
		if (kicv[i] != kat_tag[i])
			return 0U;

	for (i = 0; i < 32U; i++)
		ksrc[i] = kat_ct[i];
	if (pe_crypto_gcm(sc_va, sc_pa, 0U, kat_key, 16U, kat_iv, kat_aad, 20U,
			  sc_pa + PE_CR_OFF_KAT_SRC, sc_pa + PE_CR_OFF_KAT_DST,
			  32U) != 0)
		return 0U;
	for (i = 0; i < 32U; i++)
		if (kdst[i] != kat_pt[i])
			return 0U;
	for (i = 0; i < 16U; i++)
		if (kicv[i] != kat_tag[i])
			return 0U;

	shm->crypto_ops = shm->crypto_ops + 2U;
	return 1U;
}

/* ===================== HW IPsec ESP & SRv6 Data Plane ===================== */

/* RFC 4303 64-bit sliding anti-replay check (pure 32-bit ops for bare-metal MIPS-I) */
static int pe_ipsec_replay_check(volatile const struct rtl_pe_ipsec_sa *sa, u32 seq)
{
	u32 hi, diff;

	if (seq == 0U)
		return 0;
	hi = sa->replay_hi;
	if (seq > hi)
		return 1;
	diff = hi - seq;
	if (diff >= 64U)
		return 0;
	if (diff < 32U)
		return (sa->replay_win_lo & (1U << diff)) == 0U;
	return (sa->replay_win_hi & (1U << (diff - 32U))) == 0U;
}

/* Advance 64-bit anti-replay window ONLY after AEAD authentication succeeds */
static void pe_ipsec_replay_advance(volatile struct rtl_pe_ipsec_sa *sa, u32 seq)
{
	u32 hi = sa->replay_hi;
	u32 wlo = sa->replay_win_lo;
	u32 whi = sa->replay_win_hi;

	if (seq > hi) {
		u32 shift = seq - hi;

		if (hi == 0U || shift >= 64U) {
			wlo = 1U;
			whi = 0U;
		} else if (shift >= 32U) {
			whi = wlo << (shift - 32U);
			wlo = 1U;
		} else {
			whi = (whi << shift) | (wlo >> (32U - shift));
			wlo = (wlo << shift) | 1U;
		}
		hi = seq;
	} else {
		u32 diff = hi - seq;

		if (diff < 32U)
			wlo |= (1U << diff);
		else if (diff < 64U)
			whi |= (1U << (diff - 32U));
	}
	sa->replay_hi = hi;
	sa->replay_win_lo = wlo;
	sa->replay_win_hi = whi;
	sa->seq = hi;
}

/* Returns: 1=transformed ready to TX, 0=no match, -1=matched but drop */
static int pe_try_ipsec(volatile struct rtl_pe_shm *shm,
			volatile struct rtl_pe_ipsec_sa *sas,
			u32 sc_va, u32 sc_pa, u32 tmp_va, u32 tmp_pa,
			u32 buf_va, u32 buf_pa, u32 pkt_off, u32 pkt_len,
			u32 *out_hdr_va, u32 *out_hdr_pa, u32 *out_len,
			u32 *out_ldpid)
{
	volatile u8 *pkt = (volatile u8 *)(buf_va + pkt_off);
	volatile u8 *tmp = (volatile u8 *)tmp_va;
	volatile u8 *icvp = (volatile u8 *)(sc_va + PE_CR_OFF_ICV);
	u16 etype;
	u32 i;

	if (pkt_len < 34U)
		return 0;
	etype = rd_be16(pkt + 12U);

	/* 1. ESP Decrypt path (IPv4 protocol 50) */
	if (etype == PE_ETH_P_IP && (pkt[14] >> 4) == 4U && pkt[23] == 50U) {
		u32 ihl = (u32)(pkt[14] & 0xfU) * 4U;
		u32 ip_tot = rd_be16(pkt + 16U);
		u32 pkt_sip, pkt_dip, esp_off, esp_len, spi, seq;
		volatile struct rtl_pe_ipsec_sa *sa = 0;

		if (ihl < 20U || ip_tot <= ihl + 16U || 14U + ip_tot > pkt_len)
			return 0;
		pkt_sip = rd_be32(pkt + 26U);
		pkt_dip = rd_be32(pkt + 30U);
		esp_off = 14U + ihl;
		esp_len = ip_tot - ihl;
		spi = rd_be32(pkt + esp_off);
		seq = rd_be32(pkt + esp_off + 4U);

		for (i = 0; i < RTL_PE_IPSEC_SA_MAX; i++) {
			u32 fl = sas[i].flags;

			if ((fl & RTL_PE_SA_F_ACTIVE) &&
			    !(fl & RTL_PE_SA_F_ENCRYPT) &&
			    sas[i].spi == spi &&
			    rd_be32((volatile const u8 *)&sas[i].src_ip) == pkt_sip &&
			    rd_be32((volatile const u8 *)&sas[i].dst_ip) == pkt_dip) {
				sa = &sas[i];
				break;
			}
		}
		if (!sa)
			return 0;

		{
			u8 saved_mac[12];
			u8 aad[8], iv12[12];
			u8 diff = 0;
			u32 ct_len, inner_len, min_inner;
			u8 pad_len, nh;
			int rc;

			/* Fail closed on unauthenticated non-GCM SAs */
			if (!(sa->flags & RTL_PE_SA_F_GCM)) {
				shm->crypto_errs = shm->crypto_errs + 1U;
				shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
				return -1;
			}

			/* Check 64-bit sliding anti-replay window before decrypt */
			if (!pe_ipsec_replay_check(sa, seq)) {
				shm->crypto_errs = shm->crypto_errs + 1U;
				shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
				return -1;
			}

			/* Minimum ESP: SPI(4) + SEQ(4) + IV(8) + IPv4(20) + PadHdr(2) + ICV(16) = 54B */
			if (esp_len < 54U || esp_len - 32U > RTL_PE_SLOT_SIZE) {
				shm->crypto_errs = shm->crypto_errs + 1U;
				shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
				return -1;
			}

			for (i = 0; i < 12U; i++)
				saved_mac[i] = pkt[i];

			ct_len = esp_len - 32U;
			for (i = 0; i < 8U; i++)
				aad[i] = pkt[esp_off + i];
			for (i = 0; i < 4U; i++)
				iv12[i] = sa->salt[i];
			for (i = 0; i < 8U; i++)
				iv12[4U + i] = pkt[esp_off + 8U + i];

			rc = pe_crypto_gcm(sc_va, sc_pa, 0U,
					   sa->key, sa->keylen, iv12,
					   aad, 8U,
					   buf_pa + pkt_off + esp_off + 16U,
					   tmp_pa, ct_len);
			if (rc != 0) {
				shm->crypto_errs = shm->crypto_errs + 1U;
				shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
				return -1;
			}
			for (i = 0; i < 16U; i++)
				diff |= icvp[i] ^ pkt[esp_off + 16U + ct_len + i];
			if (diff) {
				shm->crypto_errs = shm->crypto_errs + 1U;
				shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
				return -1;
			}

			/* Advance anti-replay window ONLY after AEAD authentication succeeded */
			pe_ipsec_replay_advance(sa, seq);

			pad_len = tmp[ct_len - 2U];
			nh = tmp[ct_len - 1U];
			if ((u32)pad_len + 2U >= ct_len || (nh != 4U && nh != 41U)) {
				shm->crypto_errs = shm->crypto_errs + 1U;
				shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
				return -1;
			}
			inner_len = ct_len - (u32)pad_len - 2U;
			min_inner = (nh == 41U) ? 40U : 20U;
			if (inner_len < min_inner ||
			    14U + inner_len + RTL_PE_DMA_HDR_LEN > RTL_PE_SLOT_SIZE ||
			    (nh == 4U && (tmp[0] >> 4) != 4U) ||
			    (nh == 41U && (tmp[0] >> 4) != 6U)) {
				shm->crypto_errs = shm->crypto_errs + 1U;
				shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
				return -1;
			}

			/* RFC 4303 section 2.4: validate sequential padding bytes 1..pad_len */
			for (i = 0; i < (u32)pad_len; i++) {
				if (tmp[inner_len + i] != (u8)(i + 1U)) {
					shm->crypto_errs = shm->crypto_errs + 1U;
					shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
					return -1;
				}
			}

			{
				volatile u8 *out = (volatile u8 *)(buf_va + RTL_PE_DMA_HDR_LEN);

				if (pe_mac_nonzero(sa->outer_dmac))
					pe_copy_bytes(out, sa->outer_dmac, 6U);
				else
					for (i = 0; i < 6U; i++)
						out[i] = saved_mac[i];
				if (pe_mac_nonzero(sa->outer_smac))
					pe_copy_bytes(out + 6U, sa->outer_smac, 6U);
				else
					for (i = 0; i < 6U; i++)
						out[6U + i] = saved_mac[6U + i];
				wr_be16(out + 12U, (nh == 41U) ? PE_ETH_P_IPV6 : PE_ETH_P_IP);
				pe_copy_bytes(out + 14U, tmp, inner_len);
			}

			sa->packets = sa->packets + 1U;
			shm->crypto_ops = shm->crypto_ops + 1U;
			*out_hdr_va = buf_va;
			*out_hdr_pa = buf_pa;
			*out_len = 14U + inner_len;
			*out_ldpid = sa->out_ldpid;
			return 1;
		}
	}

	/* 2. ESP Encrypt path (tunnel mode IPv4/IPv6 -> outer IPv4+ESP) */
	if (etype == PE_ETH_P_IP || etype == PE_ETH_P_IPV6) {
		volatile struct rtl_pe_ipsec_sa *sa = 0;
		u32 inner_len = pkt_len - 14U;
		u32 min_inner = (etype == PE_ETH_P_IPV6) ? 40U : 20U;
		u32 pt_len, pad_len, seq, esp_hdr_len, out_wire;
		u8 nh = (etype == PE_ETH_P_IPV6) ? 41U : 4U;
		u8 saved_mac[12], aad[8], iv12[12];
		volatile u8 *out = (volatile u8 *)(buf_va + RTL_PE_DMA_HDR_LEN);
		int rc;

		for (i = 0; i < RTL_PE_IPSEC_SA_MAX; i++) {
			u32 fl = sas[i].flags;

			if ((fl & (RTL_PE_SA_F_ACTIVE | RTL_PE_SA_F_ENCRYPT)) ==
			    (RTL_PE_SA_F_ACTIVE | RTL_PE_SA_F_ENCRYPT)) {
				sa = &sas[i];
				break;
			}
		}
		if (!sa || inner_len < min_inner || inner_len > 1440U) {
			/*
			 * Fail closed when IPsec is enabled: never fall through to
			 * plaintext Direct-RX or SRv6 forwarding on missing SA or
			 * oversized packet.
			 */
			shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
			return -1;
		}

		/* Fail closed on unauthenticated non-GCM SAs */
		if (!(sa->flags & RTL_PE_SA_F_GCM)) {
			shm->crypto_errs = shm->crypto_errs + 1U;
			shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
			return -1;
		}

		/* Refuse 32-bit ESP sequence wrap to prevent AES-GCM nonce reuse */
		seq = sa->seq;
		if (seq == 0U || seq == 0xffffffffU) {
			shm->crypto_errs = shm->crypto_errs + 1U;
			shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
			return -1;
		}
		sa->seq = seq + 1U;

		for (i = 0; i < 12U; i++)
			saved_mac[i] = pkt[i];

		pt_len = ((inner_len + 2U + 3U) & ~3U);
		pad_len = pt_len - inner_len - 2U;

		pe_copy_bytes(tmp, pkt + 14U, inner_len);
		for (i = 0; i < pad_len; i++)
			tmp[inner_len + i] = (u8)(i + 1U);
		tmp[pt_len - 2U] = (u8)pad_len;
		tmp[pt_len - 1U] = nh;
		pe_sync();

		if (pe_mac_nonzero(sa->outer_dmac))
			pe_copy_bytes(out, sa->outer_dmac, 6U);
		else
			for (i = 0; i < 6U; i++)
				out[i] = saved_mac[i];
		if (pe_mac_nonzero(sa->outer_smac))
			pe_copy_bytes(out + 6U, sa->outer_smac, 6U);
		else
			for (i = 0; i < 6U; i++)
				out[6U + i] = saved_mac[6U + i];
		wr_be16(out + 12U, PE_ETH_P_IP);

		/* ESP header at out + 34 */
		wr_be32(out + 34U, sa->spi);
		wr_be32(out + 38U, seq);

		esp_hdr_len = 16U; /* SPI(4) + SEQ(4) + IV(8) */
		wr_be32(out + 42U, 0U);
		wr_be32(out + 46U, seq);
		for (i = 0; i < 8U; i++)
			aad[i] = out[34U + i];
		for (i = 0; i < 4U; i++)
			iv12[i] = sa->salt[i];
		for (i = 0; i < 8U; i++)
			iv12[4U + i] = out[42U + i];

		rc = pe_crypto_gcm(sc_va, sc_pa, 1U, sa->key, sa->keylen,
				   iv12, aad, 8U, tmp_pa,
				   buf_pa + RTL_PE_DMA_HDR_LEN + 34U + esp_hdr_len,
				   pt_len);
		if (rc != 0) {
			shm->crypto_errs = shm->crypto_errs + 1U;
			shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
			return -1;
		}
		pe_copy_bytes(out + 34U + esp_hdr_len + pt_len, icvp, 16U);
		out_wire = 34U + esp_hdr_len + pt_len + 16U;

		/* Outer IPv4 header at out + 14 */
		out[14] = 0x45U;
		out[15] = 0x00U;
		wr_be16(out + 16U, (u16)(out_wire - 14U));
		wr_be16(out + 18U, (u16)seq);
		wr_be16(out + 20U, 0x4000U); /* DF */
		out[22] = 64U;
		out[23] = 50U; /* IPPROTO_ESP */
		out[24] = 0U;
		out[25] = 0U;
		pe_copy_bytes(out + 26U, (volatile const u8 *)&sa->src_ip, 4U);
		pe_copy_bytes(out + 30U, (volatile const u8 *)&sa->dst_ip, 4U);
		wr_be16(out + 24U, pe_ip4_csum(out + 14U, 20U));

		sa->packets = sa->packets + 1U;
		shm->crypto_ops = shm->crypto_ops + 1U;
		*out_hdr_va = buf_va;
		*out_hdr_pa = buf_pa;
		*out_len = out_wire;
		*out_ldpid = sa->out_ldpid;
		return 1;
	}

	return 0;
}

static int pe_v6_prefix_match(volatile const u8 *addr,
			      volatile const u8 *pfx, u32 plen)
{
	u32 full = plen >> 3;
	u32 rem = plen & 7U;
	u32 i;

	for (i = 0; i < full; i++)
		if (addr[i] != pfx[i])
			return 0;
	if (rem) {
		u8 mask = (u8)(0xffU << (8U - rem));

		if ((addr[full] & mask) != (pfx[full] & mask))
			return 0;
	}
	return 1;
}

static int pe_try_srv6(volatile struct rtl_pe_shm *shm,
		       volatile struct rtl_pe_srv6_rule *rules,
		       u32 tmp_va, u32 buf_va, u32 buf_pa,
		       u32 pkt_off, u32 pkt_len,
		       u32 *out_hdr_va, u32 *out_hdr_pa, u32 *out_len,
		       u32 *out_ldpid)
{
	volatile u8 *pkt = (volatile u8 *)(buf_va + pkt_off);
	volatile u8 *tmp = (volatile u8 *)tmp_va;
	volatile struct rtl_pe_srv6_rule *best = 0;
	u32 best_plen = 0;
	u16 etype;
	u32 i;

	if (pkt_len < 54U)
		return 0;
	etype = rd_be16(pkt + 12U);
	if (etype != PE_ETH_P_IPV6 || (pkt[14] >> 4) != 6U)
		return 0;

	/* Longest-prefix match on IPv6 destination address (pkt + 38) */
	for (i = 0; i < RTL_PE_SRV6_RULE_MAX; i++) {
		if (!rules[i].active)
			continue;
		if (pe_v6_prefix_match(pkt + 38U, rules[i].match_dst,
				       rules[i].prefix_len)) {
			if (!best || rules[i].prefix_len >= best_plen) {
				best = &rules[i];
				best_plen = rules[i].prefix_len;
			}
		}
	}
	if (!best)
		return 0;

	/* Action 1: SRv6 End (decrement SL, update IPv6 DA from SRH in-place) */
	if (best->action == RTL_PE_SRV6_ACT_END) {
		u32 srh_off = 54U;
		u32 srh_len, sl, le;

		/* RFC 8986: drop packet if Hop Limit <= 1 */
		if (pkt[21] <= 1U || pkt[20] != 43U || pkt_len < srh_off + 24U) {
			shm->feat[RTL_PE_FEAT_SRV6_BIT].drops++;
			return -1;
		}
		srh_len = ((u32)pkt[srh_off + 1U] + 1U) * 8U;
		sl = pkt[srh_off + 3U];
		le = pkt[srh_off + 4U];
		if (pkt[srh_off + 2U] != 4U || !sl || sl > le + 1U ||
		    srh_len < 24U ||
		    srh_off + srh_len > pkt_len ||
		    8U + (sl * 16U) > srh_len) {
			shm->feat[RTL_PE_FEAT_SRV6_BIT].drops++;
			return -1;
		}
		sl--;
		pkt[srh_off + 3U] = (u8)sl;
		pe_copy_bytes(pkt + 38U, pkt + srh_off + 8U + sl * 16U, 16U);
		pkt[21] = (u8)(pkt[21] - 1U);
		if (pe_mac_nonzero(best->outer_dmac))
			pe_copy_bytes(pkt, best->outer_dmac, 6U);
		if (pe_mac_nonzero(best->outer_smac))
			pe_copy_bytes(pkt + 6U, best->outer_smac, 6U);

		best->packets = best->packets + 1U;
		*out_hdr_va = buf_va + pkt_off - RTL_PE_DMA_HDR_LEN;
		*out_hdr_pa = buf_pa + pkt_off - RTL_PE_DMA_HDR_LEN;
		*out_len = pkt_len;
		*out_ldpid = best->out_ldpid;
		return 1;
	}

	/* Action 2: SRv6 H.Encaps (push outer IPv6 + SRH) */
	if (best->action == RTL_PE_SRV6_ACT_ENCAP) {
		u32 sc = best->sid_count;
		u32 srh_len = 8U + sc * 16U;
		u32 inner_len = pkt_len - 14U;
		u32 out_wire = 14U + 40U + srh_len + inner_len;
		volatile u8 *out = (volatile u8 *)(buf_va + RTL_PE_DMA_HDR_LEN);
		u8 saved_mac[12];

		if (!sc || sc > 2U || out_wire + RTL_PE_DMA_HDR_LEN > RTL_PE_SLOT_SIZE) {
			shm->feat[RTL_PE_FEAT_SRV6_BIT].drops++;
			return -1;
		}
		for (i = 0; i < 12U; i++)
			saved_mac[i] = pkt[i];
		pe_copy_bytes(tmp, pkt + 14U, inner_len);

		if (pe_mac_nonzero(best->outer_dmac))
			pe_copy_bytes(out, best->outer_dmac, 6U);
		else
			for (i = 0; i < 6U; i++)
				out[i] = saved_mac[i];
		if (pe_mac_nonzero(best->outer_smac))
			pe_copy_bytes(out + 6U, best->outer_smac, 6U);
		else
			for (i = 0; i < 6U; i++)
				out[6U + i] = saved_mac[6U + i];
		wr_be16(out + 12U, PE_ETH_P_IPV6);

		/* Outer IPv6 header (40B at out + 14) */
		out[14] = 0x60U;
		out[15] = 0U;
		out[16] = 0U;
		out[17] = 0U;
		wr_be16(out + 18U, (u16)(srh_len + inner_len));
		out[20] = 43U; /* Routing Header */
		out[21] = 64U; /* Hop Limit */
		pe_copy_bytes(out + 22U, best->outer_src, 16U);
		pe_copy_bytes(out + 38U, best->sid[sc - 1U], 16U);

		/* SRH at out + 54 */
		out[54] = 41U; /* inner IPv6 */
		out[55] = (u8)(sc * 2U);
		out[56] = 4U; /* SRH type */
		out[57] = (u8)(sc - 1U); /* Segments Left */
		out[58] = (u8)(sc - 1U); /* Last Entry */
		out[59] = 0U;
		out[60] = 0U;
		out[61] = 0U;
		for (i = 0; i < sc; i++)
			pe_copy_bytes(out + 62U + i * 16U, best->sid[i], 16U);

		pe_copy_bytes(out + 54U + srh_len, tmp, inner_len);
		best->packets = best->packets + 1U;
		*out_hdr_va = buf_va;
		*out_hdr_pa = buf_pa;
		*out_len = out_wire;
		*out_ldpid = best->out_ldpid;
		return 1;
	}

	/* Action 3: SRv6 End.DX6 / End.DX4 Decap */
	if (best->action == RTL_PE_SRV6_ACT_DECAP) {
		u32 off = 54U;
		u8 nh = pkt[20];
		u32 inner_len;
		u8 saved_mac[12];
		volatile u8 *out = (volatile u8 *)(buf_va + RTL_PE_DMA_HDR_LEN);

		if (nh == 43U) {
			u32 srh_len;

			if (pkt_len < off + 8U) {
				shm->feat[RTL_PE_FEAT_SRV6_BIT].drops++;
				return -1;
			}
			/* RFC 8754: require SRH Routing Type == 4 and Segments Left == 0 */
			if (pkt[off + 2U] != 4U || pkt[off + 3U] != 0U) {
				shm->feat[RTL_PE_FEAT_SRV6_BIT].drops++;
				return -1;
			}
			srh_len = ((u32)pkt[off + 1U] + 1U) * 8U;
			nh = pkt[off];
			off += srh_len;
		}
		if ((nh != 41U && nh != 4U) || off >= pkt_len) {
			shm->feat[RTL_PE_FEAT_SRV6_BIT].drops++;
			return -1;
		}
		inner_len = pkt_len - off;
		if (inner_len < ((nh == 41U) ? 40U : 20U) ||
		    14U + inner_len + RTL_PE_DMA_HDR_LEN > RTL_PE_SLOT_SIZE ||
		    (nh == 4U && (pkt[off] >> 4) != 4U) ||
		    (nh == 41U && (pkt[off] >> 4) != 6U)) {
			shm->feat[RTL_PE_FEAT_SRV6_BIT].drops++;
			return -1;
		}
		for (i = 0; i < 12U; i++)
			saved_mac[i] = pkt[i];
		pe_copy_bytes(tmp, pkt + off, inner_len);

		if (pe_mac_nonzero(best->outer_dmac))
			pe_copy_bytes(out, best->outer_dmac, 6U);
		else
			for (i = 0; i < 6U; i++)
				out[i] = saved_mac[i];
		if (pe_mac_nonzero(best->outer_smac))
			pe_copy_bytes(out + 6U, best->outer_smac, 6U);
		else
			for (i = 0; i < 6U; i++)
				out[6U + i] = saved_mac[6U + i];
		wr_be16(out + 12U, (nh == 41U) ? PE_ETH_P_IPV6 : PE_ETH_P_IP);
		pe_copy_bytes(out + 14U, tmp, inner_len);

		best->packets = best->packets + 1U;
		*out_hdr_va = buf_va;
		*out_hdr_pa = buf_pa;
		*out_len = 14U + inner_len;
		*out_ldpid = best->out_ldpid;
		return 1;
	}

	return 0;
}

/* ===================== Hardware 0-CPU Multicast-to-Unicast (M2U) ===================== */

static int m2u_alloc_copy_slot(struct pe_dp_state *dp)
{
	u32 i, c = dp->m2u_copy_next;

	for (i = 0; i < RTL_PE_M2U_COPY_SLOTS; i++) {
		if (!(dp->m2u_copy_busy & (1U << c))) {
			dp->m2u_copy_busy |= (1U << c);
			dp->m2u_copy_next = (c + 1U >= RTL_PE_M2U_COPY_SLOTS) ? 0U : (c + 1U);
			return (int)c;
		}
		if (++c >= RTL_PE_M2U_COPY_SLOTS)
			c = 0U;
	}
	return -1;
}

static int pe_try_m2u(volatile struct rtl_pe_shm *shm,
		      volatile struct rtl_pe_dma_desc *dma_desc,
		      volatile u32 *free_ring,
		      volatile u32 *rx_track,
		      volatile struct rtl_pe_m2u_rule *rules,
		      struct pe_dp_state *dp, u32 vp_va,
		      u32 cpu_port, u32 lspid,
		      u32 m2u_copy_va, u32 m2u_copy_pa,
		      u32 buf_va, u32 buf_pa, u32 pkt_off, u32 pkt_len,
		      u32 pa_eq, u32 *feat_hit)
{
	volatile u8 *pkt = (volatile u8 *)(buf_va + pkt_off);
	u32 l2_len = 14U;
	u16 etype, in_vid = 0U;
	u32 ihl, ip_tot, udp_len, pay_len, pkt_dip;
	u16 pkt_dport, old_ucsum;
	u8 hits[RTL_PE_M2U_RULE_MAX];
	u32 nhits = 0U, i, k;
	volatile u8 *ip, *udp;
	int eq_handed_off = 0;

	if (pkt_len < 42U)
		return 0;
	etype = rd_be16(pkt + 12U);
	if (etype == PE_ETH_P_8021Q) {
		if (pkt_len < 46U)
			return 0;
		in_vid = rd_be16(pkt + 14U) & 0x0fffU;
		etype = rd_be16(pkt + 16U);
		l2_len = 18U;
	}
	if (etype != PE_ETH_P_IP)
		return 0;

	ip = pkt + l2_len;
	if ((ip[0] >> 4) != 4U || ip[9] != 17U)
		return 0;
	ihl = (u32)(ip[0] & 0x0fU) * 4U;
	ip_tot = rd_be16(ip + 2U);
	if (ihl < 20U || ip_tot < ihl + 8U || l2_len + ip_tot > pkt_len)
		return 0;
	udp = ip + ihl;
	udp_len = rd_be16(udp + 4U);
	if (udp_len < 8U || ihl + udp_len > ip_tot)
		return 0;

	pkt_dip = rd_be32(ip + 16U);
	pkt_dport = rd_be16(udp + 2U);
	for (i = 0; i < RTL_PE_M2U_RULE_MAX; i++) {
		if (!rules[i].active)
			continue;
		if (rules[i].group_ip != pkt_dip)
			continue;
		if (rules[i].group_port && rules[i].group_port != pkt_dport)
			continue;
		if (rules[i].vid && rules[i].vid != in_vid)
			continue;
		hits[nhits++] = (u8)i;
	}
	if (!nhits)
		return 0;

	/* RFC 1812 TTL check */
	if (ip[8] <= 1U) {
		shm->feat[RTL_PE_FEAT_M2U_BIT].drops++;
		return -1;
	}

	pay_len = udp_len - 8U;
	old_ucsum = rd_be16(udp + 6U);

	for (k = 0; k < nhits; k++) {
		volatile struct rtl_pe_m2u_rule *r = &rules[hits[k]];
		int is_last = (k + 1U == nhits);
		int cslot = -1;
		u32 hdr_va, hdr_pa, out_l2, strip = 0U, new_ip_tot, new_udp_len, out_wire;
		u16 new_dport, new_ucsum;
		volatile u8 *out, *out_ip, *out_udp;
		u16 track_slot = PE_SLOT_NONE;

		if (r->flags & RTL_PE_M2U_F_STRIP_RTP) {
			volatile u8 *pay = udp + 8U;

			if (pay_len >= 12U && (pay[0] >> 6) == 2U) {
				u32 rtp_h = 12U + ((u32)(pay[0] & 0x0fU) * 4U);

				if ((pay[0] & 0x10U) && pay_len >= rtp_h + 4U)
					rtp_h += 4U + ((u32)rd_be16(pay + rtp_h + 2U) * 4U);
				if (rtp_h < pay_len)
					strip = rtp_h;
			}
		}

		out_l2 = r->out_vid ? 18U : 14U;
		new_ip_tot = ip_tot - strip;
		new_udp_len = udp_len - strip;
		out_wire = out_l2 + new_ip_tot;
		if (out_wire + RTL_PE_DMA_HDR_LEN > RTL_PE_SLOT_SIZE) {
			r->drops = r->drops + 1U;
			shm->feat[RTL_PE_FEAT_M2U_BIT].drops++;
			continue;
		}

		if (is_last) {
			/*
			 * Safe in-place forward copy: buf_va + 16 + out_l2 (<=34)
			 * is strictly before pkt (buf_va + 40 or 48).
			 */
			hdr_va = buf_va;
			hdr_pa = buf_pa;
		} else {
			cslot = m2u_alloc_copy_slot(dp);
			if (cslot < 0) {
				dp_reclaim_dma(shm, free_ring, rx_track, dp, vp_va, cpu_port);
				cslot = m2u_alloc_copy_slot(dp);
			}
			if (cslot < 0) {
				r->drops = r->drops + 1U;
				shm->feat[RTL_PE_FEAT_M2U_BIT].drops++;
				continue;
			}
			hdr_va = m2u_copy_va + ((u32)cslot * RTL_PE_SLOT_SIZE);
			hdr_pa = m2u_copy_pa + ((u32)cslot * RTL_PE_SLOT_SIZE);
			track_slot = (u16)(PE_M2U_SLOT_BASE + (u32)cslot);
		}

		out = (volatile u8 *)(hdr_va + RTL_PE_DMA_HDR_LEN);
		pe_copy_bytes(out, r->dst_mac, 6U);
		pe_copy_bytes(out + 6U, r->src_mac, 6U);
		if (r->out_vid) {
			wr_be16(out + 12U, PE_ETH_P_8021Q);
			wr_be16(out + 14U, r->out_vid & 0x0fffU);
			wr_be16(out + 16U, PE_ETH_P_IP);
		} else {
			wr_be16(out + 12U, PE_ETH_P_IP);
		}

		out_ip = out + out_l2;
		pe_copy_bytes(out_ip, ip, ihl);
		wr_be16(out_ip + 2U, (u16)new_ip_tot);
		out_ip[8] = (u8)(ip[8] - 1U);
		wr_be32(out_ip + 16U, r->dst_ip);
		wr_be16(out_ip + 10U, 0U);
		wr_be16(out_ip + 10U, pe_ip4_csum(out_ip, ihl));

		out_udp = out_ip + ihl;
		new_dport = ((r->flags & RTL_PE_M2U_F_REWRITE_PORT) && r->dst_port) ?
			    r->dst_port : pkt_dport;
		out_udp[0] = udp[0];
		out_udp[1] = udp[1];
		wr_be16(out_udp + 2U, new_dport);
		wr_be16(out_udp + 4U, (u16)new_udp_len);
		if (strip || !old_ucsum) {
			new_ucsum = 0U; /* RFC 768 valid IPv4 UDP no-checksum */
		} else {
			u32 s = (~(u32)old_ucsum) & 0xffffU;

			s += (~(pkt_dip >> 16) & 0xffffU) + (r->dst_ip >> 16);
			s += (~(pkt_dip & 0xffffU) & 0xffffU) + (r->dst_ip & 0xffffU);
			if (new_dport != pkt_dport)
				s += (~(u32)pkt_dport & 0xffffU) + (u32)new_dport;
			while (s >> 16)
				s = (s & 0xffffU) + (s >> 16);
			new_ucsum = (u16)(~s & 0xffffU);
			if (!new_ucsum)
				new_ucsum = 0xffffU;
		}
		wr_be16(out_udp + 6U, new_ucsum);
		pe_copy_bytes(out_udp + 8U, udp + 8U + strip, pay_len - strip);

		if (dp_submit_direct_dma_slot(shm, dma_desc, rx_track, dp, vp_va,
					      hdr_va, hdr_pa, out_wire,
					      r->out_ldpid & 0x3fU, lspid,
					      is_last ? pa_eq : 0U,
					      track_slot) < 0) {
			if (cslot >= 0)
				dp->m2u_copy_busy &= ~(1U << (u32)cslot);
			r->drops = r->drops + 1U;
			shm->feat[RTL_PE_FEAT_M2U_BIT].drops++;
		} else {
			if (is_last)
				eq_handed_off = 1;
			r->packets = r->packets + 1U;
			r->bytes = r->bytes + out_wire;
			shm->feat[RTL_PE_FEAT_M2U_BIT].packets++;
			shm->feat[RTL_PE_FEAT_M2U_BIT].bytes += out_wire;
			*feat_hit |= RTL_PE_FEAT_M2U;
		}
	}

	if (!eq_handed_off) {
		pe_qm_push(cpu_port, pa_eq);
		shm->direct_rx_recycled = shm->direct_rx_recycled + 1U;
	}
	return 2; /* M2U handled TX + EQ lifecycle completely */
}

/* ===================== Direct L3QM EPP_FIFO 4/5 RX Engine ===================== */

static u32 dp_poll_direct_rx(volatile struct rtl_pe_shm *shm,
			     volatile struct rtl_pe_dma_desc *dma_desc,
			     volatile u32 *free_ring,
			     volatile u32 *rx_track,
			     volatile struct rtl_pe_ipsec_sa *ipsec_sas,
			     volatile struct rtl_pe_srv6_rule *srv6_rules,
			     volatile struct rtl_pe_m2u_rule *m2u_rules,
			     struct pe_dp_state *dp, u32 vp_va,
			     u32 core_id, u32 rx_pool_dma, u32 epp_va,
			     u32 sc_va, u32 sc_pa, u32 tmp_va, u32 tmp_pa,
			     u32 m2u_copy_va, u32 m2u_copy_pa,
			     u32 feature_mask, u32 direct_ldpid,
			     u32 crypto_ok, u32 *feat_hit)
{
	u32 cpu_port = 4U + core_id;
	u32 lspid = 0x14U + core_id;
	u32 st = (pe_rd32(PE_QM_EPP_STATUS1_VA) >> (core_id * 8U)) & 0xffU;
	u32 handled = 0;
	int voq;

	if (!st)
		return 0;

	for (voq = (int)PE_QM_VOQS - 1; voq >= 0 && handled < 16U; voq--) {
		u32 voq_id = cpu_port * PE_QM_VOQS + (u32)voq;
		u32 wr, full;

		if (!(st & (1U << (u32)voq)))
			continue;
		wr = pe_rd32(PE_QM_EPP_WRPTR_VA(voq_id)) & PE_QM_RING_MASK;
		full = (dp->rx_rd[voq] == wr) ? 1U : 0U;

		while ((dp->rx_rd[voq] != wr || full) && handled < 16U) {
			u32 cmd = pe_rd32(epp_va + ((u32)voq * PE_QM_RING_SIZE) +
					  dp->rx_rd[voq]);
			u32 eq = cmd & 0xfU;
			u32 dma = cmd & ~0x7fU;
			u32 pa_eq = dma | eq;
			u32 next_rd = (dp->rx_rd[voq] + 8U) & PE_QM_RING_MASK;

			full = 0U;
			dp->rx_rd[voq] = (u16)next_rd;
			pe_sync();
			pe_wr32(PE_QM_EPP_RDPTR_VA(voq_id), next_rd);
			handled++;

			if ((cmd & PE_QM_CMD_VALID) != PE_QM_CMD_VALID ||
			    dma < rx_pool_dma ||
			    dma >= rx_pool_dma + RTL_PE_RX_POOL_BYTES) {
				pe_qm_push(cpu_port, pa_eq);
				shm->direct_rx_recycled = shm->direct_rx_recycled + 1U;
				continue;
			}

			{
				u32 buf_va = PE_RX_POOL_VA + (dma - rx_pool_dma);
				volatile u8 *hptr = (volatile u8 *)(buf_va + RTL_PE_RX_HEADROOM);
				u32 h0 = rd_be32(hptr);
				u32 h1 = rd_be32(hptr + 4U);
				u32 hdr = (h0 & 0x80000000U) ? 16U : 8U;
				u32 pkt_len = (h1 >> 15) & 0x3fffU;
				u32 pkt_off = RTL_PE_RX_HEADROOM + hdr;
				u32 tx_hdr_va = buf_va + pkt_off - RTL_PE_DMA_HDR_LEN;
				u32 tx_hdr_pa = dma + pkt_off - RTL_PE_DMA_HDR_LEN;
				u32 tx_len = pkt_len;
				u32 tx_ldpid = direct_ldpid;
				u32 fbit = RTL_PE_FEAT_DIRECT_RX_BIT;
				int res = 0;

				if (h0 & 0x80000000U)
					pkt_len = (pkt_len >= 8U) ? (pkt_len - 8U) : 0U;
				if (pkt_len < 14U || pkt_off + pkt_len > RTL_PE_SLOT_SIZE) {
					pe_qm_push(cpu_port, pa_eq);
					shm->direct_rx_recycled = shm->direct_rx_recycled + 1U;
					continue;
				}
				tx_len = pkt_len;

				if (feature_mask & RTL_PE_FEAT_IPSEC) {
					if (!crypto_ok) {
						shm->crypto_errs = shm->crypto_errs + 1U;
						shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
						res = -1;
					} else {
						res = pe_try_ipsec(shm, ipsec_sas,
								   sc_va, sc_pa, tmp_va, tmp_pa,
								   buf_va, dma, pkt_off, pkt_len,
								   &tx_hdr_va, &tx_hdr_pa,
								   &tx_len, &tx_ldpid);
						if (res > 0) {
							fbit = RTL_PE_FEAT_IPSEC_BIT;
						} else if (res == 0) {
							/*
							 * Fail closed: while IPsec is enabled on this PE,
							 * never bypass unmatched frames to plaintext
							 * Direct-RX or SRv6.
							 */
							shm->feat[RTL_PE_FEAT_IPSEC_BIT].drops++;
							res = -1;
						}
					}
				}
				if (res == 0 && (feature_mask & RTL_PE_FEAT_M2U)) {
					res = pe_try_m2u(shm, dma_desc, free_ring, rx_track,
							 m2u_rules, dp, vp_va,
							 cpu_port, lspid,
							 m2u_copy_va, m2u_copy_pa,
							 buf_va, dma, pkt_off, pkt_len,
							 pa_eq, feat_hit);
					if (res == 2)
						continue;
				}
				if (res == 0 && (feature_mask & RTL_PE_FEAT_SRV6)) {
					res = pe_try_srv6(shm, srv6_rules,
							  tmp_va, buf_va, dma,
							  pkt_off, pkt_len,
							  &tx_hdr_va, &tx_hdr_pa,
							  &tx_len, &tx_ldpid);
					if (res > 0)
						fbit = RTL_PE_FEAT_SRV6_BIT;
				}
				if (res == 0 && (feature_mask & RTL_PE_FEAT_DIRECT_RX)) {
					res = 1;
					fbit = RTL_PE_FEAT_DIRECT_RX_BIT;
				}

				if (res <= 0) {
					pe_qm_push(cpu_port, pa_eq);
					shm->direct_rx_recycled = shm->direct_rx_recycled + 1U;
					continue;
				}

				if (dp_submit_direct_dma(shm, dma_desc, rx_track, dp,
							 vp_va, tx_hdr_va, tx_hdr_pa,
							 tx_len, tx_ldpid, lspid,
							 pa_eq) < 0) {
					shm->feat[fbit].drops++;
					pe_qm_push(cpu_port, pa_eq);
					shm->direct_rx_recycled = shm->direct_rx_recycled + 1U;
				} else {
					shm->feat[fbit].packets++;
					shm->feat[fbit].bytes += tx_len;
					*feat_hit |= (1U << fbit);
				}
			}
		}
	}
	return handled;
}

static void refresh_feature_flags(volatile struct rtl_pe_shm *shm,
				  u32 feature_mask, u32 vp_ready,
				  u32 rx_ready, u32 crypto_ok)
{
	u32 i;

	for (i = 0; i < RTL_PE_FEAT_MAX; i++) {
		u32 f = 0;

		if (feature_mask & (1U << i)) {
			f |= RTL_PE_FEAT_FLAG_ACTIVE;
			if (vp_ready && (i == RTL_PE_FEAT_FQ_CODEL_BIT ||
					 i == RTL_PE_FEAT_MCAST_BIT))
				f |= RTL_PE_FEAT_FLAG_HW_BOUND;
			if (vp_ready && rx_ready &&
			    (i == RTL_PE_FEAT_DIRECT_RX_BIT ||
			     i == RTL_PE_FEAT_SRV6_BIT ||
			     i == RTL_PE_FEAT_M2U_BIT))
				f |= RTL_PE_FEAT_FLAG_HW_BOUND;
			if (vp_ready && rx_ready && crypto_ok &&
			    i == RTL_PE_FEAT_IPSEC_BIT)
				f |= RTL_PE_FEAT_FLAG_HW_BOUND;
		}
		shm->feat[i].flags = f;
	}
}

void __attribute__((section(".text.pe_main"), noreturn))
pe_main(volatile struct rtl_pe_shm *shm)
{
	volatile char *ring = (volatile char *)((u32)shm + (RTL_PE_LOG_OFF - RTL_PE_MAILBOX_OFF));
	volatile struct rtl_pe_dma_desc *dma_desc =
		(volatile struct rtl_pe_dma_desc *)((u32)shm + (RTL_PE_DMA_DESC_OFF - RTL_PE_MAILBOX_OFF));
	volatile struct rtl_pe_tx_desc *tx_ring =
		(volatile struct rtl_pe_tx_desc *)((u32)shm + (RTL_PE_TX_RING_OFF - RTL_PE_MAILBOX_OFF));
	volatile u32 *free_ring =
		(volatile u32 *)((u32)shm + (RTL_PE_FREE_RING_OFF - RTL_PE_MAILBOX_OFF));
	volatile struct rtl_pe_ipsec_sa *ipsec_sas =
		(volatile struct rtl_pe_ipsec_sa *)((u32)shm + (RTL_PE_IPSEC_SA_OFF - RTL_PE_MAILBOX_OFF));
	volatile struct rtl_pe_srv6_rule *srv6_rules =
		(volatile struct rtl_pe_srv6_rule *)((u32)shm + (RTL_PE_SRV6_TBL_OFF - RTL_PE_MAILBOX_OFF));
	volatile struct rtl_pe_m2u_rule *m2u_rules =
		(volatile struct rtl_pe_m2u_rule *)((u32)shm + (RTL_PE_M2U_TBL_OFF - RTL_PE_MAILBOX_OFF));
	volatile u32 *rx_track =
		(volatile u32 *)((u32)shm + (RTL_PE_RX_TRACK_OFF - RTL_PE_MAILBOX_OFF));
	u32 epp_va = (u32)shm + (RTL_PE_EPP_RING_OFF - RTL_PE_MAILBOX_OFF);
	u32 sc_va = (u32)shm + (RTL_PE_CRYPTO_SCRATCH_OFF - RTL_PE_MAILBOX_OFF);
	u32 tmp_va = (u32)shm + (RTL_PE_CRYPTO_TMP_OFF - RTL_PE_MAILBOX_OFF);
	u32 m2u_copy_va = (u32)shm + (RTL_PE_M2U_COPY_OFF - RTL_PE_MAILBOX_OFF);
	u32 pe_dma = shm->pe_dma;
	u32 sc_pa = pe_dma + RTL_PE_CRYPTO_SCRATCH_OFF;
	u32 tmp_pa = pe_dma + RTL_PE_CRYPTO_TMP_OFF;
	u32 m2u_copy_pa = pe_dma + RTL_PE_M2U_COPY_OFF;

	struct pe_dp_state dp;
	u32 core_id = shm->core_id & 1U;
	u32 cpu_port = 4U + core_id;
	u32 prid = read_cp0_prid();
	u32 pe_clk = shm->pe_clk_hz ? shm->pe_clk_hz : 800000000U;
	u32 feature_mask = shm->feature_mask & RTL_PE_FEAT_VALID_MASK;
	u32 last_cmd_seq = shm->cmd_seq;
	u32 last_dp_seq = shm->dp_seq;
	u32 last_test_seq = shm->test_seq;
	u32 vp_id = shm->dma_vp_id;
	u32 vp_ready = shm->dma_vp_ready;
	u32 vp_va = (vp_id < 12U) ? PE_DMA_VP_BASE(vp_id) : 0U;
	u32 pool_dma = shm->pool_dma;
	u32 pool_va = pool_dma ? (PE_POOL_KSEG1_BASE | (pool_dma & 0xfffffU)) : 0U;
	u32 rx_pool_dma = shm->rx_pool_dma;
	u32 rx_ready = shm->rx_ready;
	u32 direct_ldpid = shm->direct_rx_ldpid ? (shm->direct_rx_ldpid & 0x3fU) : 0x19U;
	u32 crypto_armed = shm->crypto_armed;
	u32 crypto_ok = 0U;
	u32 fq_rate_kbps = shm->fq_rate_kbps;
	u32 fq_target_ns, fq_interval_ns, fq_quantum, fq_limit, fq_ecn;
	u32 mcast_rate_kbps = shm->mcast_rate_kbps;
	u32 win_start, prev_ns, now_ns;
	u32 win_busy = 0;
	u32 feat_busy[RTL_PE_FEAT_MAX];
	u32 fallback_loops = 0;
	u32 idle_ticks = 0;
	u32 i;

	dp_init(&dp);
	if (vp_ready && vp_va) {
		u32 hw_rd = pe_rd32(vp_va + PE_DMA_VP_READ_OFF) & RTL_PE_DMA_MASK;

		dp.dma_head = hw_rd;
		dp.dma_tail = hw_rd;
	}
	if (rx_ready && rx_pool_dma) {
		for (i = 0; i < PE_QM_VOQS; i++)
			dp.rx_rd[i] = (u16)(pe_rd32(PE_QM_EPP_RDPTR_VA(cpu_port * PE_QM_VOQS + i)) &
					    PE_QM_RING_MASK);
	}
	if (crypto_armed && pe_dma) {
		u32 rev = pe_rd32(PE_CRYPTO_VA + PE_CR_REV);

		shm->crypto_rev = rev;
		if (rev == PE_CR_REV_EXPECT) {
			pe_crypto_hw_init();
			crypto_ok = 1U;
		}
	}

	fq_target_ns = (shm->fq_target_us ? shm->fq_target_us : 5000U) * 1000U;
	fq_interval_ns = (shm->fq_interval_us ? shm->fq_interval_us : 100000U) * 1000U;
	if (fq_target_ns < 100000U)
		fq_target_ns = 100000U;
	if (fq_target_ns > 100000000U)
		fq_target_ns = 100000000U;
	if (fq_interval_ns < 1000000U)
		fq_interval_ns = 1000000U;
	if (fq_interval_ns > 400000000U)
		fq_interval_ns = 400000000U;
	fq_quantum = shm->fq_quantum ? shm->fq_quantum : 1514U;
	if (fq_quantum < 256U)
		fq_quantum = 256U;
	fq_limit = shm->fq_limit ? shm->fq_limit : 224U;
	if (fq_limit > 224U)
		fq_limit = 224U;
	fq_ecn = shm->fq_ecn;

	for (i = 0; i < RTL_PE_FEAT_MAX; i++) {
		feat_busy[i] = 0;
		shm->feat[i].util_permille = 0;
		shm->feat[i].cycles = 0;
		shm->feat[i].qdepth = 0;
		shm->feat[i].packets = 0;
		shm->feat[i].bytes = 0;
		shm->feat[i].drops = 0;
		shm->feat[i].ecn_marks = 0;
	}
	refresh_feature_flags(shm, feature_mask, vp_ready && vp_va && pool_va,
			      rx_ready && rx_pool_dma, crypto_ok);

	shm->abi_version = RTL_PE_ABI_VERSION;
	shm->fw_version = PE_FW_VERSION;
	shm->cp0_prid = prid;
	shm->count_rate_hz = PE_NS_PER_SEC;
	shm->ack_seq = last_cmd_seq;
	shm->dp_ack_seq = last_dp_seq;
	shm->stopped_ack = 0;
	shm->tbl_quiesce_ack = 0;
	shm->heartbeat = 1;
	shm->uptime_ms = 0;
	shm->util_permille = 0;
	shm->tx_cons = 0;
	shm->free_prod = 0;
	shm->dma_tx_head = dp.dma_head;
	shm->dma_tx_tail = dp.dma_tail;
	shm->direct_rx_recycled = 0;
	shm->crypto_ops = 0;
	shm->crypto_errs = 0;
	shm->state = 1; /* running */
	pe_sync();

	log_puts(shm, ring, "PE");
	log_u32(shm, ring, core_id);
	log_puts(shm, ring, " Taroko v3 prid=");
	log_hex32(shm, ring, prid);
	log_puts(shm, ring, " clk=");
	log_u32(shm, ring, pe_clk / 1000000U);
	log_puts(shm, ring, "MHz mask=");
	log_hex32(shm, ring, feature_mask);
	log_puts(shm, ring, " vp=");
	log_u32(shm, ring, vp_id);
	log_puts(shm, ring, " rx=");
	log_u32(shm, ring, rx_ready);
	log_puts(shm, ring, " cr=");
	log_u32(shm, ring, crypto_ok);
	log_putc(shm, ring, '\n');

	/* Publish magic last so host observes fully initialized SHM */
	shm->magic = RTL_PE_SHM_MAGIC;
	pe_sync();

	win_start = read_hw_ns();
	prev_ns = win_start;

	for (;;) {
		u32 did_work = 0;

		/* 1. Handle clean stop request from host */
		if (shm->stop_req) {
			if (vp_ready && vp_va) {
				u32 wait_it = 10000U;

				while (wait_it--) {
					u32 hw = pe_rd32(vp_va + PE_DMA_VP_READ_OFF) & RTL_PE_DMA_MASK;

					if (hw == dp.dma_head)
						break;
					pe_idle_pause(50U);
				}
			}
			dp_reset_queues(shm, free_ring, rx_track, &dp, cpu_port, 1);
			if (crypto_ok)
				pe_crypto_clear_key_slot();
			pe_zero_bytes((volatile u8 *)sc_va, 2048U);
			pe_zero_bytes((volatile u8 *)tmp_va, 2048U);
			log_puts(shm, ring, "PE");
			log_u32(shm, ring, core_id);
			log_puts(shm, ring, " clean stop ack\n");
			shm->state = 2;
			pe_sync();
			shm->stopped_ack = 1;
			pe_sync();
			for (;;)
				__asm__ volatile("nop");
		}

		/* 1b. Quiesce SA/SRv6 datapath during host table updates */
		if (shm->tbl_quiesce_req) {
			if (crypto_ok)
				pe_crypto_clear_key_slot();
			pe_sync();
			shm->tbl_quiesce_ack = 1U;
			pe_sync();
			while (shm->tbl_quiesce_req && !shm->stop_req)
				pe_idle_pause(40U);
			shm->tbl_quiesce_ack = 0U;
			pe_sync();
			continue;
		}

		/* 2. Hot-apply live feature_mask, shaper / CoDel, Direct-RX & Crypto handover */
		if (shm->cmd_seq != last_cmd_seq) {
			u32 new_seq = shm->cmd_seq;
			u32 new_crypto = shm->crypto_armed;

			feature_mask = shm->feature_mask & RTL_PE_FEAT_VALID_MASK;
			fq_rate_kbps = shm->fq_rate_kbps;
			fq_target_ns = (shm->fq_target_us ? shm->fq_target_us : 5000U) * 1000U;
			fq_interval_ns = (shm->fq_interval_us ? shm->fq_interval_us : 100000U) * 1000U;
			if (fq_target_ns < 100000U)
				fq_target_ns = 100000U;
			if (fq_target_ns > 100000000U)
				fq_target_ns = 100000000U;
			if (fq_interval_ns < 1000000U)
				fq_interval_ns = 1000000U;
			if (fq_interval_ns > 400000000U)
				fq_interval_ns = 400000000U;
			fq_quantum = shm->fq_quantum ? shm->fq_quantum : 1514U;
			if (fq_quantum < 256U)
				fq_quantum = 256U;
			fq_limit = shm->fq_limit ? shm->fq_limit : 224U;
			if (fq_limit > 224U)
				fq_limit = 224U;
			fq_ecn = shm->fq_ecn;
			mcast_rate_kbps = shm->mcast_rate_kbps;
			direct_ldpid = shm->direct_rx_ldpid & 0x3fU;
			rx_ready = shm->rx_ready;
			dp.fq_tb_valid = 0;
			dp.mcast_tb_valid = 0;

			if (new_crypto && !crypto_armed && pe_dma) {
				u32 rev = pe_rd32(PE_CRYPTO_VA + PE_CR_REV);

				shm->crypto_rev = rev;
				if (rev == PE_CR_REV_EXPECT) {
					pe_crypto_hw_init();
					crypto_ok = 1U;
				} else {
					crypto_ok = 0U;
				}
			} else if (!new_crypto) {
				if (crypto_ok)
					pe_crypto_clear_key_slot();
				crypto_ok = 0U;
			}
			crypto_armed = new_crypto;

			refresh_feature_flags(shm, feature_mask,
					      vp_ready && vp_va && pool_va,
					      rx_ready && rx_pool_dma, crypto_ok);
			for (i = 0; i < RTL_PE_FEAT_MAX; i++) {
				if (!(feature_mask & (1U << i))) {
					shm->feat[i].util_permille = 0;
					shm->feat[i].cycles = 0;
					shm->feat[i].qdepth = 0;
					feat_busy[i] = 0;
				}
			}
			last_cmd_seq = new_seq;
			shm->ack_seq = new_seq;
			pe_sync();
			did_work = 1;

			log_puts(shm, ring, "PE");
			log_u32(shm, ring, core_id);
			log_puts(shm, ring, " cfg seq=");
			log_u32(shm, ring, new_seq);
			log_puts(shm, ring, " mask=");
			log_hex32(shm, ring, feature_mask);
			log_puts(shm, ring, " cr=");
			log_u32(shm, ring, crypto_ok);
			log_putc(shm, ring, '\n');
		}

		/* 3. Handle DMA VP / L3QM Direct-RX arm / reset notification */
		if (shm->dp_seq != last_dp_seq) {
			u32 new_dp = shm->dp_seq;

			if (rx_ready)
				dp_reset_queues(shm, free_ring, rx_track, &dp, cpu_port, 0);

			vp_id = shm->dma_vp_id;
			vp_ready = shm->dma_vp_ready;
			vp_va = (vp_id < 12U) ? PE_DMA_VP_BASE(vp_id) : 0U;
			pool_dma = shm->pool_dma;
			pool_va = pool_dma ? (PE_POOL_KSEG1_BASE | (pool_dma & 0xfffffU)) : 0U;
			rx_pool_dma = shm->rx_pool_dma;
			rx_ready = shm->rx_ready;
			direct_ldpid = shm->direct_rx_ldpid & 0x3fU;

			dp_init(&dp);
			if (vp_ready && vp_va) {
				u32 hw_rd = pe_rd32(vp_va + PE_DMA_VP_READ_OFF) & RTL_PE_DMA_MASK;

				dp.dma_head = hw_rd;
				dp.dma_tail = hw_rd;
			}
			if (rx_ready && rx_pool_dma) {
				for (i = 0; i < PE_QM_VOQS; i++)
					dp.rx_rd[i] = (u16)(pe_rd32(PE_QM_EPP_RDPTR_VA(cpu_port * PE_QM_VOQS + i)) &
							    PE_QM_RING_MASK);
			}
			shm->tx_cons = 0;
			shm->free_prod = 0;
			shm->dma_tx_head = dp.dma_head;
			shm->dma_tx_tail = dp.dma_tail;
			shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].qdepth = 0;
			shm->feat[RTL_PE_FEAT_MCAST_BIT].qdepth = 0;
			refresh_feature_flags(shm, feature_mask,
					      vp_ready && vp_va && pool_va,
					      rx_ready && rx_pool_dma, crypto_ok);

			last_dp_seq = new_dp;
			shm->dp_ack_seq = new_dp;
			pe_sync();
			did_work = 1;

			log_puts(shm, ring, "PE");
			log_u32(shm, ring, core_id);
			log_puts(shm, ring, " dp seq=");
			log_u32(shm, ring, new_dp);
			log_puts(shm, ring, " vp=");
			log_u32(shm, ring, vp_ready);
			log_puts(shm, ring, " rx=");
			log_u32(shm, ring, rx_ready);
			log_putc(shm, ring, '\n');
		}

		/* 4. On-demand host <-> PE verification burst (FNV-1a CRC or HW Crypto KAT) */
		if (shm->test_seq != last_test_seq) {
			u32 tseq = shm->test_seq;
			u32 t0 = read_hw_ns();
			u32 len = shm->test_len;
			u32 iter = shm->test_iter;
			u32 crc = 0;
			u32 dt;

			if (shm->test_cmd == RTL_PE_TEST_CRYPTO_KAT) {
				if (shm->crypto_armed && pe_dma)
					crc = pe_crypto_run_kat(shm, sc_va, sc_pa);
			} else if (shm->test_cmd == RTL_PE_TEST_PING_CRC) {
				if (len > sizeof(shm->test_buf))
					len = sizeof(shm->test_buf);
				if (len && iter)
					crc = pe_fnv1a(shm->test_buf, len, iter);
			}

			dt = delta_hw_ns(read_hw_ns(), t0);
			win_busy += dt;
			shm->test_crc = crc;
			shm->test_cycles = dt;
			pe_sync();
			shm->test_ack_seq = tseq;
			last_test_seq = tseq;
			pe_sync();
			did_work = 1;
		}

		/* 5. Real HW Data Plane: reclaim -> direct-RX -> Host TX -> mcast -> fq_codel */
		if (vp_ready && vp_va && pool_va) {
			u32 has_tx = (shm->tx_prod != dp.tx_cons);
			u32 has_dma = (dp.dma_head != dp.dma_tail);
			u32 has_q = (dp.fq_total_q || dp.mcast_qlen);
			u32 has_rx = (rx_ready && rx_pool_dma &&
				      (feature_mask & (RTL_PE_FEAT_DIRECT_RX |
						       RTL_PE_FEAT_IPSEC |
						       RTL_PE_FEAT_SRV6 |
						       RTL_PE_FEAT_M2U))) ?
				     ((pe_rd32(PE_QM_EPP_STATUS1_VA) >> (core_id * 8U)) & 0xffU) : 0U;

			if (has_tx || has_dma || has_q || has_rx) {
				u32 t0 = read_hw_ns();
				u32 rx_n = 0, drx_n = 0, mc_n = 0, fq_n = 0, rec_n = 0;
				u32 drx_hit = 0U;

				if (has_dma)
					rec_n = dp_reclaim_dma(shm, free_ring, rx_track,
							       &dp, vp_va, cpu_port);
				if (has_rx)
					drx_n = dp_poll_direct_rx(shm, dma_desc, free_ring,
								  rx_track, ipsec_sas,
								  srv6_rules, m2u_rules,
								  &dp, vp_va, core_id,
								  rx_pool_dma, epp_va,
								  sc_va, sc_pa, tmp_va, tmp_pa,
								  m2u_copy_va, m2u_copy_pa,
								  feature_mask, direct_ldpid,
								  crypto_ok, &drx_hit);
				if (has_tx)
					rx_n = dp_drain_tx_ring(shm, tx_ring, free_ring, &dp,
								pool_va, feature_mask,
								fq_limit, fq_quantum, t0);
				if (dp.mcast_qlen)
					mc_n = dp_service_mcast(shm, dma_desc, rx_track, &dp, vp_va,
								pool_dma, mcast_rate_kbps, t0);
				if (dp.fq_total_q)
					fq_n = dp_service_fq_codel(shm, dma_desc, free_ring, rx_track,
								   &dp, vp_va, pool_dma, pool_va,
								   fq_rate_kbps, fq_target_ns,
								   fq_interval_ns, fq_quantum,
								   fq_ecn, t0);

				shm->feat[RTL_PE_FEAT_FQ_CODEL_BIT].qdepth = dp.fq_total_q;
				shm->feat[RTL_PE_FEAT_MCAST_BIT].qdepth = dp.mcast_qlen;

				if (rx_n || drx_n || mc_n || fq_n || rec_n) {
					u32 dt = delta_hw_ns(read_hw_ns(), t0);

					win_busy += dt;
					if (mc_n)
						feat_busy[RTL_PE_FEAT_MCAST_BIT] += dt;
					if (fq_n || rx_n)
						feat_busy[RTL_PE_FEAT_FQ_CODEL_BIT] += dt;
					if (drx_hit & RTL_PE_FEAT_IPSEC)
						feat_busy[RTL_PE_FEAT_IPSEC_BIT] += dt;
					if (drx_hit & RTL_PE_FEAT_SRV6)
						feat_busy[RTL_PE_FEAT_SRV6_BIT] += dt;
					if (drx_hit & RTL_PE_FEAT_M2U)
						feat_busy[RTL_PE_FEAT_M2U_BIT] += dt;
					if (drx_hit & RTL_PE_FEAT_DIRECT_RX)
						feat_busy[RTL_PE_FEAT_DIRECT_RX_BIT] += dt;
					did_work = 1;
				}
			}
		}

		/*
		 * 6. Pure-IMEM idle backoff when queues are completely empty, OR
		 *    short IMEM yield while waiting on shaper / DMA TX completion.
		 */
		if (!did_work) {
			if (dp.fq_total_q || dp.mcast_qlen || dp.dma_head != dp.dma_tail) {
				pe_idle_pause(40U);
				if (++idle_ticks < 200U)
					continue;
			} else {
				pe_idle_pause(PE_IDLE_PAUSE_ITERS);
				if (++idle_ticks < PE_PTP_POLL_DIV)
					continue;
			}
			idle_ticks = 0;
		}

		/* 7. Publish 200 ms telemetry window + watchdog heartbeat */
		now_ns = read_hw_ns();
		if (now_ns == prev_ns) {
			if (++fallback_loops >= 200U) {
				shm->heartbeat = shm->heartbeat + 1U;
				shm->uptime_ms = shm->uptime_ms + 200U;
				shm->count_now = now_ns;
				fallback_loops = 0;
				pe_sync();
			}
		} else {
			u32 elapsed = delta_hw_ns(now_ns, win_start);

			prev_ns = now_ns;
			fallback_loops = 0;
			if (elapsed >= PE_WIN_TARGET_NS) {
				shm->count_now = now_ns;
				shm->window_cycles = elapsed;
				shm->busy_cycles = win_busy;
				shm->util_permille = calc_permille(win_busy, elapsed);

				for (i = 0; i < RTL_PE_FEAT_MAX; i++) {
					if (feature_mask & (1U << i)) {
						shm->feat[i].cycles = feat_busy[i];
						shm->feat[i].util_permille =
							calc_permille(feat_busy[i], elapsed);
					}
					feat_busy[i] = 0;
				}

				shm->uptime_ms = shm->uptime_ms + (elapsed / 1000000U);
				shm->heartbeat = shm->heartbeat + 1U;
				pe_sync();

				win_busy = 0;
				win_start = now_ns;
			}
		}
	}
}
