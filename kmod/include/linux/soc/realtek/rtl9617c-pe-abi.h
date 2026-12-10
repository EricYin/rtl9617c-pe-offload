/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared ARM64 <-> Taroko MIPS32 PE mailbox & data-plane ABI for Realtek
 * RTL9617C (Taurus).
 *
 * Included by both the Linux kernel driver (rtl9617c-pe.c) and the bare-metal
 * MIPS32 PE firmware (pe-main.c). Keep layout strictly fixed-width, naturally
 * aligned, and little-endian.
 */
#ifndef _RTL9617C_PE_ABI_H
#define _RTL9617C_PE_ABI_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#endif

#define RTL_PE_SHM_MAGIC		0x50453936U /* "PE96" */
#define RTL_PE_ABI_VERSION		4U

/* Fixed offsets inside the 128 KiB DMA-coherent PE memory block */
#define RTL_PE_MEM_SIZE			0x20000U    /* 128 KiB */
#define RTL_PE_IMEM_MAX			0x08000U    /* 32 KiB: 0x00000..0x07FFF */
#define RTL_PE_DMEM_STACK_OFF		0x08000U    /* 8 KiB:  0x08000..0x09FFF */
#define RTL_PE_MAILBOX_OFF		0x0A000U    /* 8 KiB:  0x0A000..0x0BFFF */
#define RTL_PE_LOG_OFF			0x0C000U    /* 16 KiB: 0x0C000..0x0FFFF */
#define RTL_PE_LOG_SIZE			0x04000U
#define RTL_PE_RING_OFF			0x10000U    /* 64 KiB: 0x10000..0x1FFFF */

/* Sub-layout inside RTL_PE_RING_OFF (64 KiB coherent ring region) */
#define RTL_PE_DMA_DESC_OFF		0x10000U    /* 4 KiB: 512 * 8B DMA LSO desc */
#define RTL_PE_TX_RING_OFF		0x11000U    /* 8 KiB: 256 * 32B Host->PE ring */
#define RTL_PE_FREE_RING_OFF		0x13000U    /* 1 KiB: 256 * 4B PE->Host free */
#define RTL_PE_IPSEC_SA_OFF		0x14000U    /* 2 KiB: 16 * 128B IPsec SA tbl */
#define RTL_PE_CRYPTO_SCRATCH_OFF	0x14800U    /* 2 KiB: Crypto DMA CMD/KEY/IV/AAD/ICV */
#define RTL_PE_SRV6_TBL_OFF		0x15000U    /* 2 KiB: 16 * 128B SRv6 policy tbl */
#define RTL_PE_RX_TRACK_OFF		0x15800U    /* 2 KiB: 512 * 4B Direct-RX recycle */
#define RTL_PE_EPP_RING_OFF		0x16000U    /* 8 KiB: 8 VoQs * 1024B L3QM EPP */
#define RTL_PE_EPP_RING_BYTES		0x02000U
#define RTL_PE_CRYPTO_TMP_OFF		0x18000U    /* 2 KiB: Crypto/SRv6 non-overlap DMA buf */
#define RTL_PE_M2U_TBL_OFF		0x18800U    /* 1 KiB: 16 * 64B M2U unicast rule tbl */
#define RTL_PE_M2U_COPY_OFF		0x19000U    /* 24 KiB: 12 * 2 KiB 1->N fan-out slots */

/* Ring dimensions (strict powers of 2) */
#define RTL_PE_DMA_ORDER		9U
#define RTL_PE_DMA_ENTRIES		(1U << RTL_PE_DMA_ORDER) /* 512 */
#define RTL_PE_DMA_MASK			(RTL_PE_DMA_ENTRIES - 1U)
#define RTL_PE_DMA_GUARD		2U

#define RTL_PE_TX_RING_SIZE		256U
#define RTL_PE_TX_RING_MASK		(RTL_PE_TX_RING_SIZE - 1U)
#define RTL_PE_FREE_RING_SIZE		256U
#define RTL_PE_FREE_RING_MASK		(RTL_PE_FREE_RING_SIZE - 1U)

/* Dedicated Host->PE packet buffer pool per PE core (256 * 2 KiB = 512 KiB) */
#define RTL_PE_POOL_SLOTS		256U
#define RTL_PE_SLOT_SIZE		2048U
#define RTL_PE_POOL_BYTES		(RTL_PE_POOL_SLOTS * RTL_PE_SLOT_SIZE)
#define RTL_PE_DMA_HDR_LEN		16U

/* Dedicated L3QM Direct-RX coherent buffer pool (512 * 2 KiB = 1 MiB, ATU[6]) */
#define RTL_PE_RX_POOL_SLOTS		512U
#define RTL_PE_RX_POOL_BYTES		(RTL_PE_RX_POOL_SLOTS * RTL_PE_SLOT_SIZE)
#define RTL_PE_RX_HEADROOM		32U

/* Hardware IPsec SA, SRv6 & Multicast-to-Unicast (M2U) rule table capacities */
#define RTL_PE_IPSEC_SA_MAX		16U
#define RTL_PE_SRV6_RULE_MAX		16U
#define RTL_PE_M2U_RULE_MAX		16U
#define RTL_PE_M2U_COPY_SLOTS		12U

/* Non-exclusive wired offload feature bits (coexist inside unified PE image) */
#define RTL_PE_FEAT_FQ_CODEL_BIT	0
#define RTL_PE_FEAT_IPSEC_BIT		1
#define RTL_PE_FEAT_SRV6_BIT		2
#define RTL_PE_FEAT_MCAST_BIT		3
#define RTL_PE_FEAT_DIRECT_RX_BIT	4
#define RTL_PE_FEAT_M2U_BIT		5
#define RTL_PE_FEAT_MAX			6

#define RTL_PE_FEAT_FQ_CODEL		(1U << RTL_PE_FEAT_FQ_CODEL_BIT)
#define RTL_PE_FEAT_IPSEC		(1U << RTL_PE_FEAT_IPSEC_BIT)
#define RTL_PE_FEAT_SRV6		(1U << RTL_PE_FEAT_SRV6_BIT)
#define RTL_PE_FEAT_MCAST		(1U << RTL_PE_FEAT_MCAST_BIT)
#define RTL_PE_FEAT_DIRECT_RX		(1U << RTL_PE_FEAT_DIRECT_RX_BIT)
#define RTL_PE_FEAT_M2U			(1U << RTL_PE_FEAT_M2U_BIT)
#define RTL_PE_FEAT_VALID_MASK		((1U << RTL_PE_FEAT_MAX) - 1U)

/* Per-feature status flags */
#define RTL_PE_FEAT_FLAG_ACTIVE		(1U << 0)
#define RTL_PE_FEAT_FLAG_HW_BOUND	(1U << 1)

/* Operating modes reported/selected per PE core */
#define RTL_PE_MODE_OFF			0U
#define RTL_PE_MODE_OFFLOAD		1U
#define RTL_PE_MODE_WIFI_WFO		2U

/* Self-test commands (host <-> PE mailbox verification burst) */
#define RTL_PE_TEST_NONE		0U
#define RTL_PE_TEST_PING_CRC		1U
#define RTL_PE_TEST_CRYPTO_KAT		2U

/* Submission descriptor flags */
#define RTL_PE_TX_FLAG_OAM		(1U << 0)
#define RTL_PE_TX_FLAG_MCAST		(1U << 1)
#define RTL_PE_TX_FLAG_WAN		(1U << 2)

/* IPsec SA flags / modes */
#define RTL_PE_SA_F_ACTIVE		(1U << 0)
#define RTL_PE_SA_F_ENCRYPT		(1U << 1) /* 1=encap, 0=decap */
#define RTL_PE_SA_F_GCM			(1U << 2) /* 1=AES-GCM-16, 0=AES-CBC */

/* SRv6 rule actions */
#define RTL_PE_SRV6_ACT_NONE		0U
#define RTL_PE_SRV6_ACT_END		1U /* decrement SL, update IPv6 DA from SRH */
#define RTL_PE_SRV6_ACT_ENCAP		2U /* H.Encaps: push outer IPv6 + SRH */
#define RTL_PE_SRV6_ACT_DECAP		3U /* End.DX6/DX4: strip outer IPv6 + SRH */

/* Hardware Multicast-to-Unicast (M2U) rule flags */
#define RTL_PE_M2U_F_STRIP_RTP		(1U << 0) /* Strip 12B RTP v2 header (+CSRC/ext) */
#define RTL_PE_M2U_F_REWRITE_PORT	(1U << 1) /* Rewrite UDP dport to dst_port */

/* DMA LSO TX descriptor (8 bytes, matches hardware DMA LSO ring layout) */
struct rtl_pe_dma_desc {
	u32 addr;
	u32 ctrl;
};

/* Host -> PE packet submission descriptor (32 bytes, naturally aligned) */
struct rtl_pe_tx_desc {
	u32 slot_id;		/* +0x00: buffer slot index 0..255 */
	u32 wire_len;		/* +0x04: prefix_len + padded Ethernet len */
	u32 hdr_low;		/* +0x08: Header A high word */
	u32 hdr_high;		/* +0x0C: Header A low word */
	u32 desc_ctrl;		/* +0x10: pre-encoded DMA LSO ctrl word */
	u16 feat_id;		/* +0x14: RTL_PE_FEAT_*_BIT */
	u16 prefix_len;		/* +0x16: offset past 16B DMA hdr to Eth hdr */
	u32 flow_hint;		/* +0x18: optional host hash hint (0=PE hash) */
	u32 flags;		/* +0x1C: RTL_PE_TX_FLAG_* */
};

/* Hardware IPsec ESP SA entry (128 bytes, naturally aligned) */
struct rtl_pe_ipsec_sa {
	u32 flags;		/* +0x00: RTL_PE_SA_F_* */
	u32 spi;		/* +0x04: host-order ESP SPI */
	u32 seq;		/* +0x08: monotonic ESP sequence counter */
	u32 keylen;		/* +0x0C: 16, 24, or 32 */
	u32 src_ip;		/* +0x10: outer IPv4 src (big-endian) */
	u32 dst_ip;		/* +0x14: outer IPv4 dst (big-endian) */
	u32 out_ldpid;		/* +0x18: egress LDPID (0..63, 0x19=L3FE) */
	u32 packets;		/* +0x1C: PE-updated SA packet counter */
	u8  key[32];		/* +0x20: AES key bytes */
	u8  salt[4];		/* +0x40: 4B RFC4106 GCM salt */
	u8  outer_dmac[6];	/* +0x44: outer Ethernet DMAC (for encap) */
	u8  outer_smac[6];	/* +0x4A: outer Ethernet SMAC (for encap) */
	u32 replay_hi;		/* +0x50: highest authenticated ESP seq seen */
	u32 replay_win_lo;	/* +0x54: 64-bit anti-replay bitmap [31:0] */
	u32 replay_win_hi;	/* +0x58: 64-bit anti-replay bitmap [63:32] */
	u8  pad[36];		/* +0x5C..+0x7F */
};

/* Hardware SRv6 policy entry (128 bytes, naturally aligned) */
struct rtl_pe_srv6_rule {
	u32 active;		/* +0x00: 1=enabled */
	u32 action;		/* +0x04: RTL_PE_SRV6_ACT_* */
	u32 prefix_len;		/* +0x08: match prefix length (0..128) */
	u32 sid_count;		/* +0x0C: 1..2 SIDs for encap */
	u32 out_ldpid;		/* +0x10: egress LDPID (0..63, 0x19=L3FE) */
	u32 packets;		/* +0x14: PE-updated rule packet counter */
	u8  match_dst[16];	/* +0x18: IPv6 destination match prefix */
	u8  outer_src[16];	/* +0x28: outer IPv6 src for H.Encaps */
	u8  sid[2][16];		/* +0x38: SID list [0]=final, [1]=first */
	u8  outer_dmac[6];	/* +0x58 */
	u8  outer_smac[6];	/* +0x5E */
	u8  pad[28];		/* +0x64..+0x7F */
};

/* Hardware UDP/RTP Multicast-to-Unicast rule entry (64 bytes, naturally aligned) */
struct rtl_pe_m2u_rule {
	u32 active;		/* +0x00: 1=enabled */
	u32 flags;		/* +0x04: RTL_PE_M2U_F_* */
	u32 group_ip;		/* +0x08: IPv4 multicast group DA (host order) */
	u32 dst_ip;		/* +0x0C: target unicast IPv4 DA (host order) */
	u16 group_port;		/* +0x10: UDP multicast dport (host order, 0=any) */
	u16 dst_port;		/* +0x12: target unicast UDP dport (host order) */
	u32 out_ldpid;		/* +0x14: egress LDPID (0..63, 0x19=L3FE, 0..3=LAN) */
	u8  dst_mac[6];		/* +0x18: target unicast DMAC */
	u8  src_mac[6];		/* +0x1E: router LAN SMAC */
	u16 vid;		/* +0x24: optional ingress VLAN match (0=any) */
	u16 out_vid;		/* +0x26: optional egress 802.1Q VID (0=untagged) */
	u64 packets;		/* +0x28: PE-updated per-rule packet counter */
	u64 bytes;		/* +0x30: PE-updated per-rule byte counter */
	u32 drops;		/* +0x38: PE-updated per-rule drop counter */
	u32 pad;		/* +0x3C */
};

/* Per-feature live telemetry (48 bytes each, naturally 8-byte aligned) */
struct rtl_pe_feat_stat {
	u32 util_permille;	/* 0..1000 (0.0%..100.0%) */
	u32 cycles;		/* busy ns spent in last 200 ms window */
	u32 qdepth;		/* current queued packets */
	u32 flags;		/* RTL_PE_FEAT_FLAG_* */
	u64 packets;		/* cumulative packets transmitted */
	u64 bytes;		/* cumulative bytes transmitted */
	u64 drops;		/* cumulative AQM / tail drops */
	u64 ecn_marks;		/* cumulative ECN CE marks */
};

/*
 * Uncached mailbox at dma + RTL_PE_MAILBOX_OFF.
 * ARM writes ctrl_* / dp_cfg / tx_prod / free_cons; PE writes stat_* / tx_cons / free_prod.
 * Fixed header offsets +0x00..+0x28 MUST remain unchanged for pe-entry.S!
 */
struct rtl_pe_shm {
	/* +0x00: PE status header (fixed offsets matched by pe-entry.S) */
	u32 magic;		/* +0x00: RTL_PE_SHM_MAGIC once pe_main is up */
	u32 abi_version;	/* +0x04: RTL_PE_ABI_VERSION */
	u32 fw_version;		/* +0x08: 0xMMmmpp00 */
	u32 state;		/* +0x0C: 0=init, 1=running, 2=stopping, 3=fault */
	u32 cp0_prid;		/* +0x10: MIPS CP0 $15 PrId */
	u32 exc_cause;		/* +0x14: CP0 $13 Cause on exception */
	u32 exc_epc;		/* +0x18: CP0 $14 EPC on exception */
	u32 cp0_cctl_init;	/* +0x1C: CP0 $20 CCTL before init */
	u32 cp0_cctl_run;	/* +0x20: CP0 $20 CCTL after IMEM/DMEM init */
	u32 boot_sp;		/* +0x24: initial $sp */
	u32 boot_pc;		/* +0x28: entry jump target */
	u32 reserved_hdr;	/* +0x2C */

	/* +0x30: ARM -> PE control block */
	u32 core_id;		/* +0x30: 0 or 1 */
	u32 pe_clk_hz;		/* +0x34: PE core clock in Hz (e.g. 800000000) */
	u32 feature_mask;	/* +0x38: active non-exclusive feature bitmask */
	u32 mode;		/* +0x3C: RTL_PE_MODE_* */
	u32 cmd_seq;		/* +0x40: incremented by ARM on config change */
	u32 stop_req;		/* +0x44: 1 = ARM requests clean halt */
	u32 test_cmd;		/* +0x48: RTL_PE_TEST_* */
	u32 test_len;		/* +0x4C: payload length for self-test */
	u32 test_iter;		/* +0x50: iteration count for self-test */
	u32 test_seq;		/* +0x54: incremented by ARM to trigger self-test */
	u32 pe_dma;		/* +0x58: physical base of 128 KiB PE memory */
	u32 tbl_quiesce_req;	/* +0x5C: 1 = ARM requests pause of SA/SRv6 access */

	/* +0x60: PE -> ARM live telemetry */
	u32 ack_seq;		/* +0x60: mirrors cmd_seq when applied */
	u32 stopped_ack;	/* +0x64: 1 when PE entered clean halt loop */
	u32 heartbeat;		/* +0x68: incremented every ~200 ms window */
	u32 uptime_ms;		/* +0x6C: monotonic PE uptime in ms */
	u32 count_now;		/* +0x70: latest hardware 1 ns PTP timer sample */
	u32 count_rate_hz;	/* +0x74: timer rate in Hz (1000000000) */
	u32 window_cycles;	/* +0x78: elapsed ns in last ~200 ms window */
	u32 busy_cycles;	/* +0x7C: total work ns in last window */
	u32 util_permille;	/* +0x80: 0..1000 total PE utilization */
	u32 log_wr;		/* +0x84: monotonic write cursor into log ring */
	u32 test_ack_seq;	/* +0x88: mirrors test_seq on completion */
	u32 test_crc;		/* +0x8C: FNV-1a digest or KAT result (1=pass) */
	u32 test_cycles;	/* +0x90: ns spent in self-test */
	u32 dp_ack_seq;		/* +0x94: mirrors dp_seq after DMA VP reset */
	u32 dma_tx_head;	/* +0x98: diagnostic PE DMA TX head */
	u32 dma_tx_tail;	/* +0x9C: diagnostic PE DMA TX tail */

	/* +0xA0: Per-feature telemetry array (6 * 48 = 288 bytes, +0xA0..+0x1BF) */
	struct rtl_pe_feat_stat feat[RTL_PE_FEAT_MAX];

	/* +0x190: Data-plane ring pointers & FQ-CoDel / Mcast / Direct-RX params */
	u32 dma_vp_id;		/* DMA LSO VP index (4=PE0, 5=PE1, 0xff=none) */
	u32 dma_vp_ready;	/* 1 when Host armed DMA VP & NI TX hook */
	u32 pool_dma;		/* physical base of 512 KiB Host->PE TX pool */
	u32 pool_slots;		/* number of 2 KiB slots (256) */
	u32 dp_seq;		/* incremented by ARM on DMA VP / L3QM RX reset */
	u32 fq_rate_kbps;	/* 0=unshaped FQ-CoDel, >0=token bucket kbps */
	u32 fq_target_us;	/* CoDel sojourn target us (default 5000) */
	u32 fq_interval_us;	/* CoDel interval us (default 100000) */
	u32 fq_quantum;		/* DRR quantum bytes (default 1514) */
	u32 fq_limit;		/* max queued packets (default 224) */
	u32 fq_ecn;		/* 1=ECN CE mark ECT packets before drop */
	u32 mcast_rate_kbps;	/* 0=unpaced, >0=mcast pacer kbps */
	u32 tx_prod;		/* Host -> PE submission producer cursor */
	u32 tx_cons;		/* PE -> Host submission consumer cursor */
	u32 free_prod;		/* PE -> Host reclaimed slot producer cursor */
	u32 free_cons;		/* PE -> Host reclaimed slot consumer cursor */

	/* Track 1 & 2 Direct L3QM RX Ring + ATU[7] Crypto Engine */
	u32 rx_pool_dma;	/* 1 MiB 1M-aligned L3QM RX pool PA (ATU[6]) */
	u32 rx_ready;		/* 1 when L3QM EPP_FIFO 4/5 is armed */
	u32 direct_rx_ldpid;	/* default egress LDPID for direct RX (0x19=L3FE) */
	u32 crypto_armed;	/* 1 when ARM granted exclusive 0x90500000 (ATU[7]) */
	u32 crypto_rev;		/* PE readback of 0xb5000888 (expect 0x20200104) */
	u32 direct_rx_recycled;	/* cumulative RX buffers pushed back to EQ */
	u32 crypto_ops;		/* cumulative HW crypto DMA operations on PE */
	u32 crypto_errs;	/* cumulative HW crypto errors/timeouts on PE */

	/* Small 1 KiB self-test scratch payload */
	u8 test_buf[1024];

	/* Table-quiesce handshake ack (appended after test_buf to keep offsets stable) */
	u32 tbl_quiesce_ack;	/* 1 when PE paused outside SA/SRv6 datapath */
};

#endif /* _RTL9617C_PE_ABI_H */
