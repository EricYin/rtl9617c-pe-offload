/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared ucode library for RTL9617C PE0/PE1 orchestration and telemetry. */

import * as fs from 'fs';
import * as uci from 'uci';

const SYS_ROOT = '/sys/kernel/rtl9617c_pe';
const FW_OFFLOAD = 'rtl9617c/pe-offload.bin';
const FW_WFO_RADIO_RX = 'rtl9617c/pe-radio-rx.bin';
const FW_WFO_RADIO_TX = 'rtl9617c/pe-radio-tx.bin';
const FW_WFO_RADIO_SPLIT = 'rtl9617c/pe-radio-{rx,tx}.bin';
const FW_WFO_RADIO = 'rtl9617c/pe-radio.bin';
const FW_WFO_LEGACY = 'rtl9617c/pe-wfo.bin';
const FW_WFO = FW_WFO_RADIO_SPLIT;
const MODULES_CONF = '/etc/modules.conf';
const WFO_MOD_NAME = 'rtl9617c-wfo';
const WFO_BEGIN_MARK = '# BEGIN rtl9617c-pe wfo-mode';
const WFO_END_MARK = '# END rtl9617c-pe wfo-mode';
const WFO_RECOVER_PATHS = [
	'/sys/devices/platform/rtl9617c-pe-radio.0/recover',
	'/sys/devices/platform/rtl9617c-pe-radio.1/recover',
	'/sys/kernel/debug/rtl9617c_wfo/recover'
];
const LUCI_MENU_FILES = [
	'/usr/share/luci/menu.d/luci-app-rtl9617c-qos-v2.json',
	'/usr/share/luci/menu.d/luci-app-rtl9617c-qos.json',
	'/usr/share/luci/menu.d/luci-app-rtl9617c-pe.json',
	'/usr/share/luci/menu.d/luci-app-rtl9617c-iptv-v2.json'
];

export const FEATURES = [
	{
		id: 'fq_codel',
		bit: 0,
		name: 'Hardware FQ-CoDel Fair Queueing',
		desc: 'Runs 64-queue FQ-CoDel in PE bypass (with 1ns PTP-timed shaping and ECN marking) to eliminate uplink/proxy bufferbloat',
		module_title: 'Port Shaping & Queueing',
		module_url: 'admin/network/rtl9617c_qos_v2/ports',
		module_urls: [ 'admin/network/rtl9617c_qos_v2/ports', 'admin/network/rtl9617c_qos/ports', 'admin/network/rtl9617c_pe' ],
		default_pe: 0,
		hw_capable: true,
		note: 'Hooked into NI TX and DMA LSO VP direct-transmit engine; coexists with other wired offloads on the same core'
	},
	{
		id: 'ipsec',
		bit: 1,
		name: 'Hardware IPsec ESP Offload (PE + 0x90500000)',
		desc: 'Zero-CPU IPsec ESP (AES-GCM-16 / AES-CBC) via L3QM Direct-RX (LDPID 0x14/0x15), exclusive ATU[7] 0x90500000 Crypto DMA, and DMA LSO VP TX',
		module_title: 'VPN Hardware Offload',
		module_url: 'admin/network/rtl9617c_vpn',
		module_urls: [ 'admin/network/rtl9617c_vpn', 'admin/network/rtl9617c_pe' ],
		default_pe: 0,
		hw_capable: true,
		note: 'Bound to L3QM EPP_FIFO 4/5 Direct-RX + ATU[7] 0x90500000 Crypto DMA + DMA LSO VP; ARM seamlessly falls back to ARMv8 AES-CE while PE holds the engine'
	},
	{
		id: 'srv6',
		bit: 2,
		name: 'Hardware SRv6 (End / H.Encaps / End.DX)',
		desc: 'Zero-CPU IPv6 Segment Routing (End SL-decrement, H.Encaps SRH push, End.DX decap) via L3QM Direct-RX and DMA LSO VP direct TX',
		module_title: 'VPN Hardware Offload',
		module_url: 'admin/network/rtl9617c_vpn',
		module_urls: [ 'admin/network/rtl9617c_vpn', 'admin/network/rtl9617c_pe' ],
		default_pe: 1,
		hw_capable: true,
		note: 'Bound to L3QM EPP_FIFO 4/5 Direct-RX and DMA LSO VP TX; match policies via L3 CLS TCAM redirect to pe0/pe1'
	},
	{
		id: 'mcast',
		bit: 3,
		name: 'Hardware Multicast Queue Offload',
		desc: 'Takes over host-originated multicast/broadcast packets via PE and a dedicated DMA LSO VP with optional rate pacing',
		module_title: 'Hardware Offload',
		module_url: 'admin/network/rtl9617c_offload',
		module_urls: [ 'admin/network/rtl9617c_offload', 'admin/network/rtl9617c_pe' ],
		default_pe: 1,
		hw_capable: true,
		note: 'Hooked into NI TX and DMA LSO VP direct-transmit engine; coexists with other wired offloads on the same core'
	},
	{
		id: 'direct_rx',
		bit: 4,
		name: 'Direct ASIC RX Ring (L3QM EPP_FIFO 4/5)',
		desc: 'Hardware zero-copy RX-to-TX inner loop (L3FE -> L3QM EPP_FIFO 4/5 -> PE0/PE1 -> DMA LSO VP) bypassing Cortex-A55 completely',
		module_title: 'PE Coprocessor Dashboard',
		module_url: 'admin/network/rtl9617c_pe',
		module_urls: [ 'admin/network/rtl9617c_pe' ],
		default_pe: 0,
		hw_capable: true,
		note: 'LDPID 0x14 (PE0) / 0x15 (PE1) with dedicated 1 MiB non-ACE EQ3/13 & EQ14/15 pools; re-injects to L3FE (0x19) or configured egress LDPID'
	},
	{
		id: 'm2u',
		bit: 5,
		name: 'Hardware 0-CPU Multicast-to-Unicast (IPTV M2U)',
		desc: 'Zero-ARM-CPU 1-to-N UDP/RTP multicast-to-unicast conversion (L2/IPv4/UDP rewrite, RFC 1624 checksum, optional 12B RTP strip) via L3FE CLS -> L3QM Direct-RX -> PE -> DMA LSO',
		module_title: 'IPTV v2 (PE 0-CPU M2U)',
		module_url: 'admin/onu/iptv_v2/m2u',
		module_urls: [ 'admin/onu/iptv_v2/m2u', 'admin/network/rtl9617c_pe' ],
		default_pe: 1,
		hw_capable: true,
		note: 'Bound to L3QM EPP_FIFO 4/5 Direct-RX and DMA LSO VP TX; up to 16 hardware M2U rules with 12 coherent fan-out slots'
	}
];

const PARAM_DEFAULTS = {
	fq_rate_kbps:    { sec: 'fq_codel',  opt: 'rate_kbps',   def: 0,      min: 0,    max: 10000000 },
	fq_target_us:    { sec: 'fq_codel',  opt: 'target_us',   def: 5000,   min: 100,  max: 100000 },
	fq_interval_us:  { sec: 'fq_codel',  opt: 'interval_us', def: 100000, min: 1000, max: 400000 },
	fq_quantum:      { sec: 'fq_codel',  opt: 'quantum',     def: 1514,   min: 256,  max: 9000 },
	fq_limit:        { sec: 'fq_codel',  opt: 'limit',       def: 224,    min: 16,   max: 224 },
	fq_ecn:          { sec: 'fq_codel',  opt: 'ecn',         def: 1,      min: 0,    max: 1 },
	mcast_rate_kbps: { sec: 'mcast',     opt: 'rate_kbps',   def: 0,      min: 0,    max: 10000000 },
	direct_rx_ldpid: { sec: 'direct_rx', opt: 'ldpid',       def: 25,     min: 0,    max: 63 }
};

function clamp_int(v, spec) {
	let n = int(v);
	if (n < spec.min)
		return spec.min;
	if (n > spec.max)
		return spec.max;
	return n;
}

function is_dir(path) {
	let st = fs.stat(path);
	return !!(st && st.type == 'directory');
}

let _soc_name_cache = null;

function detect_soc_name() {
	if (_soc_name_cache != null)
		return _soc_name_cache;
	let m = trim(fs.readfile('/sys/devices/soc0/machine') || '');
	if (m != '' && m != 'unknown') {
		_soc_name_cache = m;
		return _soc_name_cache;
	}
	let compat = fs.readfile('/proc/device-tree/compatible') || '';
	if (index(compat, 'rtl9615c') >= 0)
		_soc_name_cache = 'RTL9615C';
	else if (index(compat, 'rtl9607dm') >= 0)
		_soc_name_cache = 'RTL9607DM';
	else if (index(compat, 'rtl9607ds') >= 0)
		_soc_name_cache = 'RTL9607DS';
	else if (index(compat, 'rtl9607dq') >= 0)
		_soc_name_cache = 'RTL9607DQ';
	else if (index(compat, 'rtl9619') >= 0)
		_soc_name_cache = 'RTL9619';
	else
		_soc_name_cache = 'RTL9617C';
	return _soc_name_cache;
}

function read_str(path) {
	let s = fs.readfile(path);
	return s != null ? trim(s) : null;
}

function write_str(path, val) {
	let n = fs.writefile(path, sprintf('%s\n', val));
	return n != null && n > 0;
}

function find_feature(id) {
	for (let f in FEATURES) {
		if (f.id == id)
			return f;
	}
	return null;
}

function collect_luci_routes() {
	let routes = {};
	for (let path in LUCI_MENU_FILES) {
		let raw = fs.readfile(path);
		if (!raw)
			continue;
		let obj = null;
		try {
			obj = json(raw);
		} catch (e) {
			obj = null;
		}
		if (type(obj) == 'object') {
			for (let k in obj)
				routes[k] = true;
		}
	}
	return routes;
}

function resolve_feature_module(f, routes) {
	let candidates = f.module_urls || [ f.module_url ];
	for (let u in candidates) {
		if (u && routes[u]) {
			return {
				url: u,
				title: (u == 'admin/network/rtl9617c_pe' && f.module_url != u)
					? 'PE Coprocessor Dashboard' : f.module_title
			};
		}
	}
	return { url: f.module_url, title: f.module_title };
}

function parse_kv_tokens(rest) {
	let kv = {};
	if (!rest)
		return kv;
	for (let tok in split(trim(rest), /\s+/)) {
		let m = match(tok, /^([A-Za-z0-9_]+)=(.*)$/);
		if (m)
			kv[m[1]] = m[2];
	}
	return kv;
}

function clean_reason(s) {
	if (s == null)
		return '';
	let v = trim('' + s);
	if (v == '' || v == 'none' || v == '-' || v == 'n/a' || v == 'N/A')
		return '';
	return v;
}

function wd_state_rank(s) {
	if (s == 'degraded')
		return 3;
	if (s == 'recovering')
		return 2;
	if (s == 'ok')
		return 1;
	return 0;
}

function pick_wd_state(a, b) {
	return wd_state_rank(b) > wd_state_rank(a) ? b : a;
}

function parse_phy_driver(phy) {
	let uev = read_str('/sys/class/ieee80211/' + phy + '/device/uevent');
	if (!uev)
		return '';
	for (let line in split(uev, '\n')) {
		let m = match(line, /^DRIVER=(.*)$/);
		if (m)
			return trim(m[1]);
	}
	return '';
}

function parse_pe_status(phy) {
	let raw = read_str('/sys/kernel/debug/ieee80211/' + phy + '/pe_status');
	if (!raw)
		return null;

	let r = {
		phy: phy,
		driver: parse_phy_driver(phy),
		route_dev: '',
		slot: -1,
		attached: false,
		running: false,
		tx_active: false,
		rx_owned: false,
		ni_active: false,
		uplink_armed: false,
		cpu: -1,
		eq: -1,
		vp: -1,
		wifi_id: 0,
		events: 0,
		faults: 0,
		pe0_ul_en: false,
		pe0_cap: 0,
		pe0_ul_fwd: 0,
		pe0_ul_amsdu: 0,
		pe0_ul_fail: 0,
		pe0_ni_busy: 0,
		pe0_fault_cause: '00000000',
		pe1_ni_en: false,
		pe1_ni_sent: 0,
		pe1_ni_rec: 0,
		pe1_ni_pend: 0,
		pe1_mpdu: 0,
		pe1_amsdu: 0,
		pe1_drop: 0,
		pe1_ni_rep: 0,
		pe1_ni_fail: 0,
		pe1_fault_cause: '00000000',
		peers: 0,
		watchdog: null
	};

	for (let line in split(raw, '\n')) {
		let sm = match(line, /^slot:\s+([0-9]+)\s+(.*)$/);
		if (sm) {
			let kv = parse_kv_tokens(sm[2]);
			r.slot = int(sm[1]);
			r.attached = (kv.attached == '1');
			r.running = (kv.running == '1');
			r.tx_active = (kv.tx_active == '1');
			r.rx_owned = (kv.rx_owned == '1');
			continue;
		}
		if (match(line, /^peer\[[0-9]+\]:/)) {
			r.peers++;
			continue;
		}
		let lm = match(line, /^([a-z0-9_]+):\s+(.*)$/);
		if (!lm)
			continue;
		let sec = lm[1];
		let kv = parse_kv_tokens(lm[2]);
		if (sec == 'ni') {
			r.ni_active = (kv.active == '1');
			r.uplink_armed = (kv.uplink_armed == '1');
			if ('cpu' in kv) r.cpu = int(kv.cpu);
			if ('eq' in kv) r.eq = int(kv.eq);
			if ('vp' in kv) r.vp = int(kv.vp);
			if ('wifi_id' in kv) r.wifi_id = int(kv.wifi_id);
			if ('route_dev' in kv) r.route_dev = kv.route_dev;
		} else if (sec == 'irqs') {
			r.events = int(kv.event || 0);
			r.faults = int(kv.fault || 0);
		} else if (sec == 'pe1_tx_mb') {
			r.pe1_ni_en = (kv.ni_en == '1');
			r.pe1_ni_sent = int(kv.ni_sent || 0);
			r.pe1_ni_rec = int(kv.ni_rec || 0);
			r.pe1_ni_pend = int(kv.ni_pend || 0);
		} else if (sec == 'pe1_ni') {
			r.pe1_mpdu = int(kv.mpdu || 0);
			r.pe1_amsdu = int(kv.amsdu || 0);
			r.pe1_drop = int(kv.drop || 0);
			r.pe1_ni_rep = int(kv.ni_rep || 0);
			r.pe1_ni_fail = int(kv.ni_fail || 0);
		} else if (sec == 'pe1_fault') {
			r.pe1_fault_cause = kv.cause || '00000000';
			if ('badvaddr' in kv)
				r.pe1_fault_badvaddr = kv.badvaddr;
		} else if (sec == 'pe0_rx_mb') {
			r.pe0_ul_en = (kv.ul_en == '1');
			r.pe0_cap = int(kv.cap || 0);
			r.pe0_ul_fwd = int(kv.ul_fwd || 0);
		} else if (sec == 'pe0_ul') {
			r.pe0_ul_fail = int(kv.fail || 0);
			r.pe0_ni_busy = int(kv.ni_busy || 0);
			r.pe0_ul_amsdu = int(kv.amsdu || 0);
		} else if (sec == 'pe0_fault') {
			r.pe0_fault_cause = kv.cause || '00000000';
			if ('badvaddr' in kv)
				r.pe0_fault_badvaddr = kv.badvaddr;
		} else if (sec == 'watchdog') {
			let wd_st = trim(kv.state || kv.watchdog_state || '');
			r.watchdog = {
				state: wd_st || 'ok',
				recoveries: int(kv.recoveries || kv.recovery_count || kv.rec || 0),
				failures: int(kv.failures || kv.recovery_failures || kv.fail || 0),
				hangs: int(kv.hangs || kv.hang_count || 0),
				faults: int(kv.faults || kv.fault_count || 0),
				last_reason: clean_reason(kv.last_reason || kv.last_recovery_reason || kv.reason || ''),
				last_ms: int(kv.last_ms || kv.last_recovery_ms || kv.recovery_ms || 0),
				hb_interval_ms: int(kv.hb_interval_ms || kv.hb_ms || kv.interval_ms || 0)
			};
		} else if (sec == 'pe0_util' || sec == 'pe1_util') {
			r[sec] = {
				util_permille: int(kv.util_permille || 0),
				busy_ns: int(kv.busy_ns || 0),
				win_ns: int(kv.win_ns || 0),
				uptime_ms: int(kv.uptime_ms || 0),
				hb: int(kv.hb || 0),
				prid: kv.prid || ''
			};
		}
	}
	return r;
}

function is_wfo_kmod_present() {
	if (fs.stat('/etc/modules.d/61-rtl9617c-wfo'))
		return true;
	let rels = fs.lsdir('/lib/modules');
	if (rels) {
		for (let rel in rels) {
			if (rel == '.' || rel == '..')
				continue;
			if (fs.stat('/lib/modules/' + rel + '/rtl9617c-wfo.ko'))
				return true;
		}
	}
	return false;
}

function is_wfo_boot_disabled() {
	let raw = fs.readfile(MODULES_CONF);
	if (!raw)
		return false;
	for (let line in split(raw, '\n')) {
		let s = trim(line);
		if (s == '' || substr(s, 0, 1) == '#')
			continue;
		if (match(s, /^blacklist[ \t]+rtl9617c[-_]wfo([ \t]|#|$)/))
			return true;
	}
	return false;
}

function set_wfo_boot_disabled(disable) {
	let raw = fs.readfile(MODULES_CONF);
	if (raw == null)
		raw = '# examples:\n# options mod1 option=val\n# blacklist mod2\n';

	let kept = [];
	let in_block = false;
	for (let line in split(raw, '\n')) {
		let s = trim(line);
		if (s == WFO_BEGIN_MARK) {
			in_block = true;
			continue;
		}
		if (in_block) {
			if (s == WFO_END_MARK)
				in_block = false;
			continue;
		}
		if (match(s, /^blacklist[ \t]+rtl9617c[-_]wfo([ \t]|#|$)/))
			continue;
		push(kept, line);
	}

	while (length(kept) > 0 && trim(kept[length(kept) - 1]) == '')
		pop(kept);

	if (disable) {
		if (length(kept) > 0)
			push(kept, '');
		push(kept, WFO_BEGIN_MARK);
		push(kept, 'blacklist ' + WFO_MOD_NAME);
		push(kept, WFO_END_MARK);
	}

	let content = length(kept) > 0 ? (join('\n', kept) + '\n') : '';
	let tmp = sprintf('%s.tmp.%d', MODULES_CONF, time());
	let f = fs.open(tmp, 'w');
	if (!f)
		return false;
	let written = f.write(content);
	if (type(f.flush) == 'function')
		f.flush();
	f.close();
	if (written == null || written != length(content)) {
		fs.unlink(tmp);
		return false;
	}
	if (!fs.rename(tmp, MODULES_CONF)) {
		fs.unlink(tmp);
		return false;
	}
	return true;
}

function detect_wireless() {
	let phys = [];
	let entries = fs.lsdir('/sys/class/ieee80211');
	if (entries) {
		for (let e in entries) {
			if (match(e, /^phy[0-9]+$/))
				push(phys, e);
		}
	}
	phys = sort(phys);

	let has_split_fw = !!fs.access('/lib/firmware/' + FW_WFO_RADIO_RX, 'r') &&
			   !!fs.access('/lib/firmware/' + FW_WFO_RADIO_TX, 'r');
	let has_radio_fw = !!fs.access('/lib/firmware/' + FW_WFO_RADIO, 'r');
	let has_legacy_fw = !!fs.access('/lib/firmware/' + FW_WFO_LEGACY, 'r');
	let wfo_fw = has_split_fw ? FW_WFO_RADIO_SPLIT : (has_radio_fw ? FW_WFO_RADIO : (has_legacy_fw ? FW_WFO_LEGACY : null));
	let wfo_fw_rx = has_split_fw ? FW_WFO_RADIO_RX : wfo_fw;
	let wfo_fw_tx = has_split_fw ? FW_WFO_RADIO_TX : wfo_fw;
	let wfo_fw_present = has_split_fw || has_radio_fw || has_legacy_fw;
	let wfo_kmod_present = is_wfo_kmod_present();
	let wfo_boot_enabled = wfo_kmod_present && !is_wfo_boot_disabled();

	let pe_radio_cores = [];
	for (let c = 0; c < 2; c++) {
		if (is_dir('/sys/devices/platform/rtl9617c-pe-radio.' + c))
			push(pe_radio_cores, c);
	}

	let radios = [];
	let active_radios = 0;
	for (let phy in phys) {
		let st = parse_pe_status(phy);
		if (st) {
			if (st.attached && st.running)
				active_radios++;
			push(radios, st);
		}
	}

	let wfo_kernel_managed = (length(pe_radio_cores) > 0) || (active_radios > 0);
	let wfo_active = (active_radios > 0) || (length(pe_radio_cores) > 0);
	let wfo_available = (length(phys) > 0) && (wfo_kernel_managed || (wfo_fw_present && wfo_kmod_present));

	return {
		present: length(phys) > 0,
		phys: phys,
		wfo_fw: wfo_fw,
		wfo_fw_rx: wfo_fw_rx,
		wfo_fw_tx: wfo_fw_tx,
		wfo_fw_present: wfo_fw_present,
		wfo_kmod_present: wfo_kmod_present,
		wfo_boot_enabled: wfo_boot_enabled,
		wfo_available: wfo_available,
		wfo_kernel_managed: wfo_kernel_managed,
		wfo_active: wfo_active,
		pe_radio_cores: pe_radio_cores,
		active_radios: active_radios,
		radios: radios
	};
}

function load_cfg() {
	let cur = uci.cursor();
	let mode = cur.get('rtl9617c_pe', 'global', 'mode') || 'offload';
	if (mode != 'off' && mode != 'offload' && mode != 'wifi_wfo')
		mode = 'offload';
	let last_wired_mode = cur.get('rtl9617c_pe', 'global', 'last_wired_mode') || 'offload';
	if (last_wired_mode != 'off' && last_wired_mode != 'offload')
		last_wired_mode = 'offload';

	let feat_cfg = {};
	for (let f in FEATURES) {
		let en = cur.get('rtl9617c_pe', f.id, 'enabled');
		let pe = int(cur.get('rtl9617c_pe', f.id, 'pe') ?? f.default_pe);
		if (pe != 0 && pe != 1)
			pe = f.default_pe;
		feat_cfg[f.id] = {
			enabled: (en == '1' || en == 'true'),
			pe: pe
		};
	}

	let params = {};
	for (let k, spec in PARAM_DEFAULTS) {
		let raw = cur.get('rtl9617c_pe', spec.sec, spec.opt);
		params[k] = clamp_int(raw != null ? raw : spec.def, spec);
	}
	return { mode: mode, last_wired_mode: last_wired_mode, features: feat_cfg, params: params };
}

function save_cfg(cfg) {
	let cur = uci.cursor();
	if (!cur.get('rtl9617c_pe', 'global'))
		cur.set('rtl9617c_pe', 'global', 'global');
	cur.set('rtl9617c_pe', 'global', 'mode', cfg.mode);
	if (cfg.last_wired_mode == 'off' || cfg.last_wired_mode == 'offload')
		cur.set('rtl9617c_pe', 'global', 'last_wired_mode', cfg.last_wired_mode);

	for (let f in FEATURES) {
		let fc = cfg.features[f.id] || { enabled: false, pe: f.default_pe };
		if (!cur.get('rtl9617c_pe', f.id))
			cur.set('rtl9617c_pe', f.id, 'feature');
		cur.set('rtl9617c_pe', f.id, 'enabled', fc.enabled ? '1' : '0');
		cur.set('rtl9617c_pe', f.id, 'pe', sprintf('%d', fc.pe));
	}

	if (cfg.params) {
		for (let k, spec in PARAM_DEFAULTS) {
			if (!(k in cfg.params))
				continue;
			if (!cur.get('rtl9617c_pe', spec.sec))
				cur.set('rtl9617c_pe', spec.sec, 'feature');
			cur.set('rtl9617c_pe', spec.sec, spec.opt,
				sprintf('%d', clamp_int(cfg.params[k], spec)));
		}
	}
	cur.commit('rtl9617c_pe');
}

function merge_stats_raw(raw, out) {
	if (!raw)
		return out;

	for (let line in split(raw, '\n')) {
		let m = match(line, /^([a-z0-9_]+)=(.*)$/);
		if (!m)
			continue;
		let k = m[1], v = m[2];
		if (k == 'state' || k == 'mode' || k == 'cp0_prid' ||
		    k == 'exc_cause' || k == 'exc_epc' || k == 'exc_badvaddr' ||
		    k == 'test_crc' || k == 'rx_pool_dma' || k == 'crypto_rev' ||
		    k == 'watchdog_state') {
			out[k] = trim(v);
		} else if (k == 'last_recovery_reason') {
			out[k] = clean_reason(v);
		} else if (k == 'feature_mask') {
			out.feature_mask = hex(v);
		} else if (match(k, /^feat([0-9]+)$/)) {
			let fm = match(k, /^feat([0-9]+)$/);
			let p = split(v, ' ');
			if (length(p) >= 6) {
				let fl = hex(p[5]);
				out.feat_stats[int(fm[1])] = {
					util_permille: int(p[0]),
					cycles: int(p[1]),
					packets: int(p[2]),
					bytes: int(p[3]),
					qdepth: int(p[4]),
					flags: fl,
					hw_bound: (fl & 2) != 0,
					drops: length(p) >= 7 ? int(p[6]) : 0,
					ecn_marks: length(p) >= 8 ? int(p[7]) : 0
				};
			}
		} else if (k in out) {
			out[k] = int(v || 0);
		}
	}
	return out;
}

function parse_stats(core_id) {
	let raw = read_str(sprintf('%s/pe%d/stats', SYS_ROOT, core_id));
	let out = {
		core: core_id,
		state: 'unavailable',
		mode: 'off',
		feature_mask: 0,
		pe_clk_hz: 0,
		peaxi_clk_hz: 0,
		clk_gated: 1,
		util_permille: 0,
		heartbeat: 0,
		uptime_ms: 0,
		cp0_prid: '0x00000000',
		window_cycles: 0,
		busy_cycles: 0,
		exc_cause: '0x00000000',
		exc_epc: '0x00000000',
		exc_badvaddr: '0x00000000',
		watchdog_state: '',
		recovery_count: 0,
		recovery_failures: 0,
		hang_count: 0,
		fault_count: 0,
		last_recovery_reason: '',
		last_recovery_ms: 0,
		hb_interval_ms: 0,
		test_crc: '0x00000000',
		test_cycles: 0,
		dma_vp_id: 255,
		dma_vp_ready: 0,
		dma_tx_head: 0,
		dma_tx_tail: 0,
		dp_enq: 0,
		dp_bypass: 0,
		fq_rate_kbps: 0,
		fq_target_us: 5000,
		fq_interval_us: 100000,
		fq_quantum: 1514,
		fq_limit: 224,
		fq_ecn: 1,
		mcast_rate_kbps: 0,
		rx_ready: 0,
		rx_pool_dma: '0x00000000',
		direct_rx_ldpid: 25,
		direct_rx_recycled: 0,
		crypto_owned: 0,
		crypto_armed: 0,
		crypto_rev: '0x00000000',
		crypto_ops: 0,
		crypto_errs: 0,
		feat_stats: {}
	};
	return merge_stats_raw(raw, out);
}

function merge_wfo_core_stats(core_id, core, fallback_wfo_util) {
	let radio_raw = read_str(sprintf('/sys/devices/platform/rtl9617c-pe-radio.%d/stats', core_id));
	if (radio_raw) {
		merge_stats_raw(radio_raw, core);
		return true;
	}
	if (fallback_wfo_util) {
		core.util_permille = fallback_wfo_util.util_permille;
		core.busy_cycles = fallback_wfo_util.busy_ns;
		core.window_cycles = fallback_wfo_util.win_ns;
		core.uptime_ms = fallback_wfo_util.uptime_ms;
		core.heartbeat = fallback_wfo_util.hb;
		if (fallback_wfo_util.prid)
			core.cp0_prid = '0x' + fallback_wfo_util.prid;
	}
	return false;
}

function aggregate_radio_watchdog(radios) {
	let found = false;
	let out = {
		state: '',
		recoveries: 0,
		failures: 0,
		hangs: 0,
		faults: 0,
		last_reason: '',
		last_ms: 0,
		hb_interval_ms: 0
	};
	for (let r in (radios || [])) {
		if (!r.watchdog)
			continue;
		let rw = r.watchdog;
		found = true;
		out.state = pick_wd_state(out.state, rw.state || '');
		if (rw.recoveries > out.recoveries) out.recoveries = rw.recoveries;
		if (rw.failures > out.failures) out.failures = rw.failures;
		if (rw.hangs > out.hangs) out.hangs = rw.hangs;
		if (rw.faults > out.faults) out.faults = rw.faults;
		if (rw.last_ms > out.last_ms) {
			out.last_ms = rw.last_ms;
			if (rw.last_reason)
				out.last_reason = rw.last_reason;
		} else if (!out.last_reason && rw.last_reason) {
			out.last_reason = rw.last_reason;
		}
		if (rw.hb_interval_ms > out.hb_interval_ms)
			out.hb_interval_ms = rw.hb_interval_ms;
	}
	return found ? out : null;
}

function build_wfo_watchdog(cores, wifi) {
	let rwd = aggregate_radio_watchdog(wifi.radios);
	let state = rwd ? rwd.state : '';
	let recoveries = rwd ? rwd.recoveries : 0;
	let failures = rwd ? rwd.failures : 0;
	let hangs = rwd ? rwd.hangs : 0;
	let faults = rwd ? rwd.faults : 0;
	let last_reason = rwd ? rwd.last_reason : '';
	let last_ms = rwd ? rwd.last_ms : 0;
	let hb_interval_ms = rwd ? rwd.hb_interval_ms : 0;

	let has_core_wd = false;
	for (let c in cores) {
		if (!c)
			continue;
		if (c.owner == 'kernel_wfo' || c.watchdog_state != '' ||
		    c.recovery_count > 0 || c.recovery_failures > 0 ||
		    c.hang_count > 0 || c.fault_count > 0 || c.hb_interval_ms > 0) {
			has_core_wd = true;
			state = pick_wd_state(state, c.watchdog_state || '');
			if (c.recovery_count > recoveries) recoveries = c.recovery_count;
			if (c.recovery_failures > failures) failures = c.recovery_failures;
			if (c.last_recovery_ms > last_ms) {
				last_ms = c.last_recovery_ms;
				if (c.last_recovery_reason)
					last_reason = c.last_recovery_reason;
			} else if (!last_reason && c.last_recovery_reason) {
				last_reason = c.last_recovery_reason;
			}
			if (c.hb_interval_ms > hb_interval_ms)
				hb_interval_ms = c.hb_interval_ms;
		}
	}

	let c0 = cores[0], c1 = cores[1];
	if (has_core_wd && c0 && c1) {
		/* pe-core exposes the global WFO watchdog counters on both cores. */
		let c_hangs = c0.hang_count > c1.hang_count ? c0.hang_count : c1.hang_count;
		let c_faults = c0.fault_count > c1.fault_count ? c0.fault_count : c1.fault_count;

		if (!rwd || c_hangs > hangs)
			hangs = c_hangs;
		if (!rwd || c_faults > faults)
			faults = c_faults;
	}

	return {
		state: state || 'ok',
		recoveries: recoveries,
		failures: failures,
		hangs: hangs,
		faults: faults,
		last_reason: clean_reason(last_reason),
		last_ms: last_ms,
		hb_interval_ms: hb_interval_ms
	};
}

export function apply() {
	if (!is_dir(SYS_ROOT))
		return { ok: false, error: 'kernel driver rtl9617c-pe not loaded' };

	let cfg = load_cfg();
	let wifi = detect_wireless();

	/* Kernel built-in rtl9617c-pe-radio (pe-core + rtw89) exclusively owns PE0/PE1 */
	if (wifi.wfo_kernel_managed)
		return { ok: true, mode: 'wifi_wfo', owner: 'kernel_wfo' };

	if (cfg.mode == 'wifi_wfo' && (!wifi.wfo_available || !wifi.wfo_boot_enabled)) {
		cfg.mode = cfg.last_wired_mode || 'offload';
		save_cfg(cfg);
	}

	if (cfg.mode == 'off') {
		for (let c = 0; c < 2; c++) {
			write_str(sprintf('%s/pe%d/mode', SYS_ROOT, c), 'off');
			write_str(sprintf('%s/pe%d/feature_mask', SYS_ROOT, c), '0x0');
			write_str(sprintf('%s/pe%d/enable', SYS_ROOT, c), '0');
		}
		return { ok: true, mode: 'off' };
	}

	if (cfg.mode == 'wifi_wfo') {
		/* Kernel WFO is activated at boot via kmod-rtl9617c-wfo + rtw89, not
		 * directly through rtl9617c-pe.ko. Keep wired PE untouched while waiting
		 * for reboot, or keep PEs stopped if WFO driver did not claim them.
		 */
		let c0_run = read_str(SYS_ROOT + '/pe0/state') == 'running';
		let c1_run = read_str(SYS_ROOT + '/pe1/state') == 'running';
		let cur_mode = (c0_run || c1_run) ? 'offload' : (cfg.last_wired_mode || 'off');
		return {
			ok: true,
			mode: cur_mode,
			boot_mode: 'wifi_wfo',
			pending_mode: 'wifi_wfo',
			reboot_required: true
		};
	}

	/* General non-exclusive wired offload mode */
	let masks = [ 0, 0 ];
	for (let f in FEATURES) {
		let fc = cfg.features[f.id];
		if (fc && fc.enabled)
			masks[fc.pe] |= (1 << f.bit);
	}

	/* Pass 1: stop idle cores and release IPsec/crypto on any core losing it first
	 * so moving IPsec from PE1 -> PE0 never races on exclusive HW crypto ownership. */
	for (let c = 0; c < 2; c++) {
		let m = masks[c];
		let cur_state = read_str(sprintf('%s/pe%d/state', SYS_ROOT, c));
		if (m == 0) {
			/* Auto power-down idle PE clock to save energy */
			write_str(sprintf('%s/pe%d/feature_mask', SYS_ROOT, c), '0x0');
			write_str(sprintf('%s/pe%d/mode', SYS_ROOT, c), 'off');
			write_str(sprintf('%s/pe%d/enable', SYS_ROOT, c), '0');
		} else if (cur_state == 'running' && !(m & (1 << 1))) {
			let cur_mask_s = read_str(sprintf('%s/pe%d/feature_mask', SYS_ROOT, c));
			let cur_mask = cur_mask_s ? hex(cur_mask_s) : 0;
			if (cur_mask & (1 << 1)) {
				if (!write_str(sprintf('%s/pe%d/feature_mask', SYS_ROOT, c), sprintf('0x%x', cur_mask & ~(1 << 1))))
					return { ok: false, error: sprintf('failed to release ipsec on pe%d', c) };
			}
		}
	}

	/* Pass 2: configure parameters, feature masks, and start active cores */
	for (let c = 0; c < 2; c++) {
		let m = masks[c];
		if (m == 0)
			continue;
		let cur_state = read_str(sprintf('%s/pe%d/state', SYS_ROOT, c));
		let cur_fw = read_str(sprintf('%s/pe%d/firmware', SYS_ROOT, c));
		if (cur_state == 'running' && cur_fw != FW_OFFLOAD)
			write_str(sprintf('%s/pe%d/enable', SYS_ROOT, c), '0');

		write_str(sprintf('%s/pe%d/firmware', SYS_ROOT, c), FW_OFFLOAD);
		write_str(sprintf('%s/pe%d/mode', SYS_ROOT, c), 'offload');
		for (let pk, _spec in PARAM_DEFAULTS)
			write_str(sprintf('%s/pe%d/%s', SYS_ROOT, c, pk), sprintf('%d', cfg.params[pk]));
		if (!write_str(sprintf('%s/pe%d/feature_mask', SYS_ROOT, c), sprintf('0x%x', m)))
			return { ok: false, error: sprintf('failed to set feature_mask 0x%x on pe%d', m, c) };
		if (cur_state != 'running' || cur_fw != FW_OFFLOAD) {
			if (!write_str(sprintf('%s/pe%d/enable', SYS_ROOT, c), '1'))
				return { ok: false, error: sprintf('failed to start pe%d', c) };
		}
	}

	return { ok: true, mode: 'offload', masks: masks, params: cfg.params };
}

export function status() {
	let driver_loaded = is_dir(SYS_ROOT);
	let cfg = load_cfg();
	let wifi = detect_wireless();
	let pe_clk_hz = driver_loaded ? int(read_str(SYS_ROOT + '/pe_clk_hz') || 0) : 0;
	let peaxi_clk_hz = driver_loaded ? int(read_str(SYS_ROOT + '/peaxi_clk_hz') || 0) : 0;

	let cores = [ parse_stats(0), parse_stats(1) ];
	let any_core_offload = (cores[0].state == 'running' && cores[0].mode == 'offload') ||
			       (cores[1].state == 'running' && cores[1].mode == 'offload');
	let effective_mode = wifi.wfo_kernel_managed
		? 'wifi_wfo'
		: (cfg.mode == 'wifi_wfo' ? (any_core_offload ? 'offload' : cfg.last_wired_mode) : cfg.mode);

	let boot_mode = (wifi.present && wifi.wfo_boot_enabled)
		? 'wifi_wfo'
		: (cfg.mode == 'off' ? 'off' : 'offload');

	let pending_mode = null;
	let reboot_required = false;
	if (wifi.wfo_kernel_managed) {
		if (boot_mode != 'wifi_wfo') {
			reboot_required = true;
			pending_mode = boot_mode;
		}
	} else if (wifi.present && wifi.wfo_boot_enabled && wifi.wfo_fw_present) {
		reboot_required = true;
		pending_mode = 'wifi_wfo';
	}

	if (wifi.wfo_kernel_managed) {
		let pe0_cap = 0, pe0_ul_fwd = 0, pe0_ul_amsdu = 0, pe0_ni_busy = 0;
		let pe1_ni_sent = 0, pe1_ni_rec = 0, pe1_ni_pend = 0;
		let pe1_mpdu = 0, pe1_amsdu = 0, pe1_drop = 0, pe1_ni_fail = 0;
		let total_events = 0, total_faults = 0, total_peers = 0;
		let pe0_fault = false, pe1_fault = false;
		let vps = [], cpus = [];

		for (let r in wifi.radios) {
			pe0_cap += r.pe0_cap;
			pe0_ul_fwd += r.pe0_ul_fwd;
			pe0_ul_amsdu += r.pe0_ul_amsdu;
			pe0_ni_busy += r.pe0_ni_busy;
			pe1_ni_sent += r.pe1_ni_sent;
			pe1_ni_rec += r.pe1_ni_rec;
			pe1_ni_pend += r.pe1_ni_pend;
			pe1_mpdu += r.pe1_mpdu;
			pe1_amsdu += r.pe1_amsdu;
			pe1_drop += r.pe1_drop;
			pe1_ni_fail += r.pe1_ni_fail;
			total_events += r.events;
			total_faults += r.faults;
			total_peers += r.peers;
			if (r.pe0_fault_cause && r.pe0_fault_cause != '00000000')
				pe0_fault = true;
			if (r.pe1_fault_cause && r.pe1_fault_cause != '00000000')
				pe1_fault = true;
			if (r.vp >= 0)
				push(vps, 'VP' + r.vp);
			if (r.cpu >= 0)
				push(cpus, 'CPU' + r.cpu);
		}

		let fw_rx_name = wifi.wfo_fw_rx || FW_WFO_RADIO_RX;
		let fw_tx_name = wifi.wfo_fw_tx || FW_WFO_RADIO_TX;
		let fb_pe0 = length(wifi.radios) ? wifi.radios[0].pe0_util : null;
		let fb_pe1 = length(wifi.radios) ? wifi.radios[0].pe1_util : null;
		let fb_wd = aggregate_radio_watchdog(wifi.radios);
		if (cores[0].state != 'running') {
			cores[0].owner = 'kernel_wfo';
			cores[0].state = 'running';
			cores[0].mode = 'wifi_wfo';
			cores[0].clk_gated = 0;
			let has_stats0 = merge_wfo_core_stats(0, cores[0], fb_pe0);
			let wd0 = cores[0].watchdog_state || (fb_wd ? fb_wd.state : '');
			if (wd0 == 'degraded')
				cores[0].state = 'degraded';
			else if (wd0 == 'recovering')
				cores[0].state = 'recovering';
			else if (!has_stats0) {
				if (wd0 == 'ok' && wifi.active_radios > 0)
					cores[0].state = 'running';
				else if (pe0_fault || (!wd0 && total_faults > 0))
					cores[0].state = 'fault';
				else if (wd0 == 'ok')
					cores[0].state = 'running';
			}
			if (!cores[0].watchdog_state && fb_wd) {
				cores[0].watchdog_state = fb_wd.state || 'ok';
				if (!cores[0].recovery_count) cores[0].recovery_count = fb_wd.recoveries;
				if (!cores[0].recovery_failures) cores[0].recovery_failures = fb_wd.failures;
				if (!cores[0].hang_count) cores[0].hang_count = fb_wd.hangs;
				if (!cores[0].fault_count) cores[0].fault_count = fb_wd.faults;
				if (!cores[0].last_recovery_reason) cores[0].last_recovery_reason = fb_wd.last_reason;
				if (!cores[0].last_recovery_ms) cores[0].last_recovery_ms = fb_wd.last_ms;
				if (!cores[0].hb_interval_ms) cores[0].hb_interval_ms = fb_wd.hb_interval_ms;
			}
			if (!cores[0].watchdog_state)
				cores[0].watchdog_state = 'ok';
			if (!cores[0].pe_clk_hz) cores[0].pe_clk_hz = pe_clk_hz;
			if (!cores[0].peaxi_clk_hz) cores[0].peaxi_clk_hz = peaxi_clk_hz;
			cores[0].wfo = {
				role: 'rx_uplink',
				firmware: fw_rx_name,
				radios: wifi.active_radios,
				cap: pe0_cap,
				ul_fwd: pe0_ul_fwd,
				ul_amsdu: pe0_ul_amsdu,
				ni_busy: pe0_ni_busy,
				events: total_events,
				faults: total_faults,
				vps: vps,
				watchdog: {
					state: cores[0].watchdog_state,
					recoveries: cores[0].recovery_count,
					failures: cores[0].recovery_failures,
					hangs: cores[0].hang_count,
					faults: cores[0].fault_count,
					last_reason: cores[0].last_recovery_reason,
					last_ms: cores[0].last_recovery_ms,
					hb_interval_ms: cores[0].hb_interval_ms
				}
			};
		}
		if (cores[1].state != 'running') {
			cores[1].owner = 'kernel_wfo';
			cores[1].state = 'running';
			cores[1].mode = 'wifi_wfo';
			cores[1].clk_gated = 0;
			let has_stats1 = merge_wfo_core_stats(1, cores[1], fb_pe1);
			let wd1 = cores[1].watchdog_state || (fb_wd ? fb_wd.state : '');
			if (wd1 == 'degraded')
				cores[1].state = 'degraded';
			else if (wd1 == 'recovering')
				cores[1].state = 'recovering';
			else if (!has_stats1) {
				if (wd1 == 'ok' && wifi.active_radios > 0)
					cores[1].state = 'running';
				else if (pe1_fault || (!wd1 && total_faults > 0))
					cores[1].state = 'fault';
				else if (wd1 == 'ok')
					cores[1].state = 'running';
			}
			if (!cores[1].watchdog_state && fb_wd) {
				cores[1].watchdog_state = fb_wd.state || 'ok';
				if (!cores[1].recovery_count) cores[1].recovery_count = fb_wd.recoveries;
				if (!cores[1].recovery_failures) cores[1].recovery_failures = fb_wd.failures;
				if (!cores[1].hang_count) cores[1].hang_count = fb_wd.hangs;
				if (!cores[1].fault_count) cores[1].fault_count = fb_wd.faults;
				if (!cores[1].last_recovery_reason) cores[1].last_recovery_reason = fb_wd.last_reason;
				if (!cores[1].last_recovery_ms) cores[1].last_recovery_ms = fb_wd.last_ms;
				if (!cores[1].hb_interval_ms) cores[1].hb_interval_ms = fb_wd.hb_interval_ms;
			}
			if (!cores[1].watchdog_state)
				cores[1].watchdog_state = 'ok';
			if (!cores[1].pe_clk_hz) cores[1].pe_clk_hz = pe_clk_hz;
			if (!cores[1].peaxi_clk_hz) cores[1].peaxi_clk_hz = peaxi_clk_hz;
			cores[1].wfo = {
				role: 'tx_downlink',
				firmware: fw_tx_name,
				radios: wifi.active_radios,
				ni_sent: pe1_ni_sent,
				ni_rec: pe1_ni_rec,
				ni_pend: pe1_ni_pend,
				mpdu: pe1_mpdu,
				amsdu: pe1_amsdu,
				drop: pe1_drop,
				ni_fail: pe1_ni_fail,
				events: total_events,
				faults: total_faults,
				peers: total_peers,
				cpus: cpus,
				watchdog: {
					state: cores[1].watchdog_state,
					recoveries: cores[1].recovery_count,
					failures: cores[1].recovery_failures,
					hangs: cores[1].hang_count,
					faults: cores[1].fault_count,
					last_reason: cores[1].last_recovery_reason,
					last_ms: cores[1].last_recovery_ms,
					hb_interval_ms: cores[1].hb_interval_ms
				}
			};
		}
	}

	let feat_list = [];
	let luci_routes = collect_luci_routes();

	for (let f in FEATURES) {
		let fc = cfg.features[f.id] || { enabled: false, pe: f.default_pe };
		let core = cores[fc.pe];
		let fs_hw = core.feat_stats[f.bit] || {
			util_permille: 0, cycles: 0, packets: 0, bytes: 0,
			qdepth: 0, flags: 0, hw_bound: false, drops: 0, ecn_marks: 0
		};
		let active = (!wifi.wfo_kernel_managed) && (effective_mode == 'offload') && fc.enabled &&
			     (core.state == 'running') && ((core.feature_mask & (1 << f.bit)) != 0);
		let mod = resolve_feature_module(f, luci_routes);

		push(feat_list, {
			id: f.id,
			bit: f.bit,
			name: f.name,
			desc: f.desc,
			note: f.note,
			module_title: mod.title,
			module_url: mod.url,
			hw_capable: !!f.hw_capable,
			hw_bound: active && !!fs_hw.hw_bound,
			enabled: wifi.wfo_kernel_managed ? false : fc.enabled,
			active: active,
			pe: fc.pe,
			util_permille: active ? fs_hw.util_permille : 0,
			packets: active ? fs_hw.packets : 0,
			bytes: active ? fs_hw.bytes : 0,
			qdepth: active ? fs_hw.qdepth : 0,
			drops: active ? fs_hw.drops : 0,
			ecn_marks: active ? fs_hw.ecn_marks : 0
		});
	}

	let wfo_watchdog = build_wfo_watchdog(cores, wifi);

	/* Strip raw feat_stats map from core objects to keep JSON tidy */
	for (let c in cores)
		delete c.feat_stats;

	return {
		soc: detect_soc_name(),
		driver_loaded: driver_loaded || wifi.wfo_kernel_managed,
		arch: 'Taroko RX5281 (MIPS-I)',
		pe_clk_hz: pe_clk_hz,
		peaxi_clk_hz: peaxi_clk_hz,
		mode: effective_mode,
		boot_mode: boot_mode,
		pending_mode: pending_mode,
		reboot_required: reboot_required,
		wfo_locked: !!wifi.wfo_kernel_managed,
		wfo_watchdog: wfo_watchdog,
		params: cfg.params,
		wireless: wifi,
		cores: cores,
		features: feat_list
	};
}

export function set_mode(mode) {
	if (mode != 'off' && mode != 'offload' && mode != 'wifi_wfo')
		return { ok: false, error: 'invalid mode' };

	let wifi = detect_wireless();
	if (mode == 'wifi_wfo' && !wifi.wfo_available)
		return { ok: false, error: wifi.present ? 'WFO firmware or driver not installed' : 'no wireless hardware detected' };

	let cfg = load_cfg();

	/* While kernel WFO owns PE0/PE1, switching away updates /etc/modules.conf and UCI
	 * so PE0/PE1 are released cleanly on next boot without disrupting live radios.
	 */
	if (wifi.wfo_kernel_managed) {
		if (mode == 'wifi_wfo') {
			if (!set_wfo_boot_disabled(false))
				return { ok: false, error: 'failed to update /etc/modules.conf' };
			cfg.mode = 'wifi_wfo';
			save_cfg(cfg);
			return {
				ok: true,
				mode: 'wifi_wfo',
				boot_mode: 'wifi_wfo',
				pending_mode: null,
				reboot_required: false,
				wfo_boot_enabled: true,
				owner: 'kernel_wfo'
			};
		}

		if (!set_wfo_boot_disabled(true))
			return { ok: false, error: 'failed to update /etc/modules.conf' };
		cfg.mode = mode;
		cfg.last_wired_mode = mode;
		if (mode == 'off') {
			for (let f in FEATURES)
				cfg.features[f.id].enabled = false;
		}
		save_cfg(cfg);
		return {
			ok: true,
			mode: 'wifi_wfo',
			boot_mode: mode,
			pending_mode: mode,
			reboot_required: true,
			wfo_boot_enabled: false,
			owner: 'kernel_wfo'
		};
	}

	/* Currently running without kernel WFO (host Wi-Fi or wired-only model) */
	if (mode == 'wifi_wfo') {
		if (!set_wfo_boot_disabled(false))
			return { ok: false, error: 'failed to update /etc/modules.conf' };
		cfg.last_wired_mode = (cfg.mode == 'off') ? 'off' : 'offload';
		cfg.mode = 'wifi_wfo';
		save_cfg(cfg);
		return {
			ok: true,
			mode: cfg.last_wired_mode,
			boot_mode: 'wifi_wfo',
			pending_mode: 'wifi_wfo',
			reboot_required: true,
			wfo_boot_enabled: true
		};
	}

	if (wifi.present && !set_wfo_boot_disabled(true))
		return { ok: false, error: 'failed to update /etc/modules.conf' };

	cfg.mode = mode;
	cfg.last_wired_mode = mode;
	if (mode == 'off') {
		for (let f in FEATURES)
			cfg.features[f.id].enabled = false;
	}
	save_cfg(cfg);
	return apply();
}

export function set_feature(id, enabled, pe) {
	let f = find_feature(id);
	if (!f)
		return { ok: false, error: 'unknown feature: ' + (id || '') };

	let wifi = detect_wireless();
	let en = !!enabled;
	if (wifi.wfo_kernel_managed && en)
		return { ok: false, error: 'PE0/PE1 are actively managed by kernel Wi-Fi WFO (pe-radio-{rx,tx}.bin)' };

	let cfg = load_cfg();
	if (pe != null) {
		let p = int(pe);
		if (p != 0 && p != 1)
			return { ok: false, error: 'invalid PE core index' };
		cfg.features[f.id].pe = p;
	}
	cfg.features[f.id].enabled = en;
	if (en) {
		cfg.mode = 'offload';
		cfg.last_wired_mode = 'offload';
		if (wifi.present && !set_wfo_boot_disabled(true))
			return { ok: false, error: 'failed to update /etc/modules.conf' };
	}

	save_cfg(cfg);
	return apply();
}

export function set_params(params) {
	let cfg = load_cfg();
	let changed = false;

	if (params) {
		for (let k, spec in PARAM_DEFAULTS) {
			if (k in params && params[k] != null) {
				cfg.params[k] = clamp_int(params[k], spec);
				changed = true;
			}
		}
	}
	if (!changed)
		return { ok: false, error: 'no valid parameters provided' };

	save_cfg(cfg);
	return apply();
}

export function disable_all() {
	let wifi = detect_wireless();
	if (wifi.wfo_kernel_managed)
		return { ok: false, error: 'PE0/PE1 are actively managed by kernel Wi-Fi WFO (pe-radio-{rx,tx}.bin)' };

	if (wifi.present && !set_wfo_boot_disabled(true))
		return { ok: false, error: 'failed to update /etc/modules.conf' };

	let cfg = load_cfg();
	cfg.mode = 'off';
	cfg.last_wired_mode = 'off';
	for (let f in FEATURES)
		cfg.features[f.id].enabled = false;
	save_cfg(cfg);
	return apply();
}

export function run_selftest(core_id, iter, mode) {
	let wifi = detect_wireless();
	if (wifi.wfo_kernel_managed)
		return { ok: false, error: 'PE0/PE1 are actively managed by kernel Wi-Fi WFO (pe-radio-{rx,tx}.bin)' };

	let c = int(core_id);
	if (c != 0 && c != 1)
		return { ok: false, error: 'invalid core' };
	let path = sprintf('%s/pe%d/selftest', SYS_ROOT, c);
	if (mode == 'crypto' || iter == 'crypto') {
		if (!write_str(path, 'crypto'))
			return { ok: false, error: 'PE crypto KAT failed (ensure PE core is running and other PE does not hold crypto)' };
		let st = parse_stats(c);
		return {
			ok: true,
			core: c,
			mode: 'crypto',
			crypto_rev: st.crypto_rev,
			cycles_ns: st.test_cycles,
			util_permille: st.util_permille
		};
	}
	let n = int(iter || 5000);
	if (n < 100 || n > 30000)
		n = 5000;
	if (!write_str(path, sprintf('%d', n)))
		return { ok: false, error: 'selftest failed (ensure PE core is running)' };
	let st = parse_stats(c);
	return {
		ok: true,
		core: c,
		mode: 'crc',
		iter: n,
		crc: st.test_crc,
		cycles_ns: st.test_cycles,
		util_permille: st.util_permille
	};
}

export function get_rules(core_id) {
	let c = int(core_id);
	if (c != 0 && c != 1)
		return { ok: false, error: 'invalid core', ipsec_sas: [], srv6_rules: [], m2u_rules: [] };
	let sa_raw = fs.readfile(sprintf('%s/pe%d/ipsec_sa', SYS_ROOT, c)) || '';
	let s6_raw = fs.readfile(sprintf('%s/pe%d/srv6_rule', SYS_ROOT, c)) || '';
	let m2u_raw = fs.readfile(sprintf('%s/pe%d/m2u_rule', SYS_ROOT, c)) || '';
	let sas = [], s6s = [], m2us = [];
	for (let line in split(sa_raw, '\n')) {
		let s = trim(line);
		if (s != '')
			push(sas, s);
	}
	for (let line in split(s6_raw, '\n')) {
		let s = trim(line);
		if (s != '')
			push(s6s, s);
	}
	for (let line in split(m2u_raw, '\n')) {
		let s = trim(line);
		if (s != '')
			push(m2us, s);
	}
	return { ok: true, core: c, ipsec_sas: sas, srv6_rules: s6s, m2u_rules: m2us };
}

function is_valid_ipv4(ip) {
	if (!match(ip, /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/))
		return false;
	let octs = split(ip, '.');
	if (length(octs) != 4)
		return false;
	for (let o in octs) {
		if (length(o) > 3 || (length(o) > 1 && substr(o, 0, 1) == '0'))
			return false;
		let v = int(o);
		if (v < 0 || v > 255)
			return false;
	}
	return true;
}

function is_valid_ipv6_tok(addr) {
	if (length(addr) < 2 || length(addr) > 39)
		return false;
	if (!match(addr, /^[0-9a-fA-F:]+$/) || index(addr, ':') < 0)
		return false;
	return true;
}

function is_valid_mac_tok(mac) {
	return match(mac, /^[0-9a-fA-F]{2}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}$/) != null;
}

function is_valid_idx(tok) {
	return match(tok, /^([0-9]|1[0-5])$/) != null;
}

function is_valid_ldpid(tok) {
	return match(tok, /^([0-9]|[1-5][0-9]|6[0-3])$/) != null;
}

export function write_ipsec_sa(core_id, cmd) {
	let wifi = detect_wireless();
	if (wifi.wfo_kernel_managed)
		return { ok: false, error: 'PE0/PE1 are actively managed by kernel Wi-Fi WFO (pe-radio-{rx,tx}.bin)' };

	let c = int(core_id);
	let s = trim('' + (cmd || ''));
	if ((c != 0 && c != 1) || s == '' || length(s) > 300 || !match(s, /^[0-9a-zA-Z.:_ -]+$/))
		return { ok: false, error: 'invalid ipsec_sa command' };

	let tok = split(s, /[ \t]+/);
	let op = tok[0];
	if (op == 'flush') {
		if (length(tok) != 1)
			return { ok: false, error: 'flush takes no arguments' };
	} else if (op == 'del') {
		if (length(tok) != 2 || !is_valid_idx(tok[1]))
			return { ok: false, error: 'syntax: del <0..15>' };
	} else if (op == 'add') {
		if (length(tok) < 9 || length(tok) > 12)
			return { ok: false, error: 'syntax: add <idx> <enc|dec> gcm <spi_hex> <src_v4> <dst_v4> <ldpid> <key_hex> [salt_hex|-] [dmac|-] [smac|-]' };
		if (!is_valid_idx(tok[1]))
			return { ok: false, error: 'invalid SA index (0..15)' };
		if (tok[2] != 'enc' && tok[2] != 'dec')
			return { ok: false, error: 'direction must be enc or dec' };
		if (tok[3] != 'gcm')
			return { ok: false, error: 'only AEAD gcm mode is supported' };
		if (!match(tok[4], /^(0[xX])?[0-9a-fA-F]{1,8}$/) || match(tok[4], /^(0[xX])?0+$/))
			return { ok: false, error: 'invalid non-zero hex SPI' };
		if (!is_valid_ipv4(tok[5]) || !is_valid_ipv4(tok[6]))
			return { ok: false, error: 'invalid outer IPv4 address' };
		if (!is_valid_ldpid(tok[7]))
			return { ok: false, error: 'invalid egress LDPID (0..63)' };
		if (!match(tok[8], /^([0-9a-fA-F]{32}|[0-9a-fA-F]{48}|[0-9a-fA-F]{64})$/))
			return { ok: false, error: 'AES key must be 32, 48, or 64 hex chars' };
		if (length(tok) >= 10 && tok[9] != '-' && !match(tok[9], /^[0-9a-fA-F]{8}$/))
			return { ok: false, error: 'GCM salt must be 8 hex chars or -' };
		if (length(tok) >= 11 && tok[10] != '-' && !is_valid_mac_tok(tok[10]))
			return { ok: false, error: 'invalid outer DMAC' };
		if (length(tok) >= 12 && tok[11] != '-' && !is_valid_mac_tok(tok[11]))
			return { ok: false, error: 'invalid outer SMAC' };
	} else {
		return { ok: false, error: 'command must start with add, del, or flush' };
	}

	let norm = join(' ', tok);
	let path = sprintf('%s/pe%d/ipsec_sa', SYS_ROOT, c);
	if (!write_str(path, norm))
		return { ok: false, error: 'failed to program PE IPsec SA (check syntax and driver version)' };
	return { ok: true, core: c };
}

export function write_srv6_rule(core_id, cmd) {
	let wifi = detect_wireless();
	if (wifi.wfo_kernel_managed)
		return { ok: false, error: 'PE0/PE1 are actively managed by kernel Wi-Fi WFO (pe-radio-{rx,tx}.bin)' };

	let c = int(core_id);
	let s = trim('' + (cmd || ''));
	if ((c != 0 && c != 1) || s == '' || length(s) > 360 || !match(s, /^[0-9a-zA-Z.:/_ -]+$/))
		return { ok: false, error: 'invalid srv6_rule command' };

	let tok = split(s, /[ \t]+/);
	let op = tok[0];
	if (op == 'flush') {
		if (length(tok) != 1)
			return { ok: false, error: 'flush takes no arguments' };
	} else if (op == 'del') {
		if (length(tok) != 2 || !is_valid_idx(tok[1]))
			return { ok: false, error: 'syntax: del <0..15>' };
	} else if (op == 'add') {
		if (length(tok) < 5 || length(tok) > 10)
			return { ok: false, error: 'syntax: add <idx> <end|encap|decap> <dst_v6>[/<plen>] <ldpid> [src_v6|-] [sid0|-] [sid1|-] [dmac|-] [smac|-]' };
		if (!is_valid_idx(tok[1]))
			return { ok: false, error: 'invalid SRv6 rule index (0..15)' };
		if (tok[2] != 'end' && tok[2] != 'encap' && tok[2] != 'decap')
			return { ok: false, error: 'action must be end, encap, or decap' };
		let dst_parts = split(tok[3], '/');
		if (length(dst_parts) > 2 || !is_valid_ipv6_tok(dst_parts[0]))
			return { ok: false, error: 'invalid IPv6 destination prefix' };
		if (length(dst_parts) == 2) {
			if (!match(dst_parts[1], /^[0-9]{1,3}$/) || int(dst_parts[1]) < 0 || int(dst_parts[1]) > 128)
				return { ok: false, error: 'invalid IPv6 prefix length (0..128)' };
		}
		if (!is_valid_ldpid(tok[4]))
			return { ok: false, error: 'invalid egress LDPID (0..63)' };
		for (let i = 5; i <= 7 && i < length(tok); i++) {
			if (tok[i] != '-' && !is_valid_ipv6_tok(tok[i]))
				return { ok: false, error: 'invalid IPv6 address argument' };
		}
		if (tok[2] == 'encap' && (length(tok) < 7 || tok[6] == '-'))
			return { ok: false, error: 'encap requires at least sid0' };
		if (length(tok) >= 9 && tok[8] != '-' && !is_valid_mac_tok(tok[8]))
			return { ok: false, error: 'invalid outer DMAC' };
		if (length(tok) >= 10 && tok[9] != '-' && !is_valid_mac_tok(tok[9]))
			return { ok: false, error: 'invalid outer SMAC' };
	} else {
		return { ok: false, error: 'command must start with add, del, or flush' };
	}

	let norm = join(' ', tok);
	let path = sprintf('%s/pe%d/srv6_rule', SYS_ROOT, c);
	if (!write_str(path, norm))
		return { ok: false, error: 'failed to program PE SRv6 rule (check syntax and driver version)' };
	return { ok: true, core: c };
}

function is_valid_port_tok(tok) {
	if (!match(tok, /^[0-9]{1,5}$/))
		return false;
	let p = int(tok);
	return p >= 0 && p <= 65535;
}

function is_valid_vid_tok(tok) {
	if (!match(tok, /^[0-9]{1,4}$/))
		return false;
	let v = int(tok);
	return v >= 0 && v <= 4094;
}

export function write_m2u_rule(core_id, cmd) {
	let wifi = detect_wireless();
	if (wifi.wfo_kernel_managed)
		return { ok: false, error: 'PE0/PE1 are actively managed by kernel Wi-Fi WFO (pe-radio-{rx,tx}.bin)' };

	let c = int(core_id);
	let s = trim('' + (cmd || ''));
	if ((c != 0 && c != 1) || s == '' || length(s) > 300 || !match(s, /^[0-9a-zA-Z.:_ -]+$/))
		return { ok: false, error: 'invalid m2u_rule command' };

	let tok = split(s, /[ \t]+/);
	let op = tok[0];
	if (op == 'flush') {
		if (length(tok) != 1)
			return { ok: false, error: 'flush takes no arguments' };
	} else if (op == 'del') {
		if (length(tok) != 2 || !is_valid_idx(tok[1]))
			return { ok: false, error: 'syntax: del <0..15>' };
	} else if (op == 'add') {
		if (length(tok) < 9 || length(tok) > 12)
			return { ok: false, error: 'syntax: add <idx> <group_ip> <group_port> <dst_ip> <dst_port> <dmac> <smac> <ldpid> [strip_rtp] [vid] [out_vid]' };
		if (!is_valid_idx(tok[1]))
			return { ok: false, error: 'invalid M2U rule index (0..15)' };
		if (!is_valid_ipv4(tok[2]) || !is_valid_ipv4(tok[4]))
			return { ok: false, error: 'invalid IPv4 address' };
		if (!is_valid_port_tok(tok[3]) || !is_valid_port_tok(tok[5]))
			return { ok: false, error: 'invalid UDP port (0..65535)' };
		if (!is_valid_mac_tok(tok[6]) || !is_valid_mac_tok(tok[7]))
			return { ok: false, error: 'invalid Ethernet MAC address' };
		if (!is_valid_ldpid(tok[8]))
			return { ok: false, error: 'invalid egress LDPID (0..63)' };
		if (length(tok) >= 10 && tok[9] != '0' && tok[9] != '1')
			return { ok: false, error: 'strip_rtp must be 0 or 1' };
		if (length(tok) >= 11 && !is_valid_vid_tok(tok[10]))
			return { ok: false, error: 'invalid ingress VLAN ID (0..4094)' };
		if (length(tok) >= 12 && !is_valid_vid_tok(tok[11]))
			return { ok: false, error: 'invalid egress VLAN ID (0..4094)' };
	} else {
		return { ok: false, error: 'command must start with add, del, or flush' };
	}

	let norm = join(' ', tok);
	let path = sprintf('%s/pe%d/m2u_rule', SYS_ROOT, c);
	if (!write_str(path, norm))
		return { ok: false, error: 'failed to program PE M2U rule (check syntax and driver version)' };
	return { ok: true, core: c };
}

export function get_log(core_id) {
	let c = int(core_id);
	if (c != 0 && c != 1)
		return { ok: false, error: 'invalid core', log: '' };
	let s = fs.readfile(sprintf('%s/pe%d/log', SYS_ROOT, c)) || '';
	if (trim(s) == '') {
		let wifi = detect_wireless();
		if (wifi.wfo_kernel_managed && length(wifi.radios) > 0) {
			let lines = [];
			let core_fw = (c == 0) ? (wifi.wfo_fw_rx || FW_WFO_RADIO_RX) : (wifi.wfo_fw_tx || FW_WFO_RADIO_TX);
			push(lines, sprintf('# PE%d Kernel Wi-Fi WFO Telemetry (%s)', c, core_fw));
			for (let r in wifi.radios) {
				let raw = read_str('/sys/kernel/debug/ieee80211/' + r.phy + '/pe_status');
				if (!raw)
					continue;
				push(lines, sprintf('\n[%s · %s · %s]', r.phy, r.route_dev || '-', r.driver || 'rtw89'));
				for (let line in split(raw, '\n')) {
					if (c == 0) {
						if (match(line, /^(slot|ni|irqs|watchdog|rx|pe0_|peer\[)/))
							push(lines, line);
					} else {
						if (match(line, /^(slot|ni|irqs|watchdog|tx|pe1_|peer\[)/))
							push(lines, line);
					}
				}
			}
			s = join('\n', lines);
		}
	}
	return { ok: true, core: c, log: s };
}

export function recover_wfo() {
	let tried_any = false;
	let last_err = null;

	for (let path in WFO_RECOVER_PATHS) {
		if (!fs.stat(path))
			continue;
		tried_any = true;
		let n = fs.writefile(path, '1\n');
		if (n != null && n > 0)
			return { ok: true, path: path };
		last_err = (type(fs.error) == 'function' ? fs.error() : null) || ('failed to write ' + path);
	}

	if (!tried_any)
		return { ok: false, error: 'WFO recovery interface not available' };

	return { ok: false, error: 'WFO recovery failed: ' + last_err };
}
