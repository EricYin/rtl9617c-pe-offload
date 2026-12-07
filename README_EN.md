<div align="center">

# ⚡ rtl9617c-pe-offload

**Dual 800 MHz Taroko RX5281 (MIPS-I) Coprocessor Out-of-Tree Driver, Bare-Metal Offload Firmware & Orchestrator for Realtek RTL9617C (Taurus)**

[简体中文](README.md) | **English**

[![License: GPL-2.0](https://img.shields.io/badge/License-GPL--2.0-blue.svg)](LICENSE)
[![Target: RTL9617C](https://img.shields.io/badge/Target-RTL9617C%20(Taurus)-brightgreen.svg)](https://github.com/crysister/rtl9617c-packages/blob/main/README_EN.md)
[![Architecture: Dual 800 MHz MIPS-I](https://img.shields.io/badge/PE0%2FPE1-Dual%20800MHz%20Taroko%20MIPS--I-blueviolet.svg)](#key-highlights)
[![Zero Main-Tree Patches](https://img.shields.io/badge/Kernel%20Patches-Zero%20Required-success.svg)](#key-highlights)

*Unlocks the two dormant 800 MHz Taroko MIPS-I Packet Engines (PE0 / PE1) inside RTL9617C with zero main-tree kernel patches, open-source 3.8 KiB bare-metal IMEM firmware, automatic idle clock power-gating, and clean Wi-Fi WFO handoff.*

</div>

---

## ✨ Key Highlights

- **💎 Unlocks Dual 800 MHz Hidden Silicon**: Alongside its quad-core ARM64 CPU, RTL9617C integrates two **800 MHz Taroko RX5281 (MIPS-I)** Packet Engines (400 MHz PE AXI bus). Our open-source **3.8 KiB** zero-wait IMEM bare-metal firmware lets both cores execute real-time dataplane offload with **0% ARM64 overhead**.
- **🧩 Zero Main-Tree Kernel Patches Required**: `kmod-rtl9617c-pe` runs completely out-of-tree on stock RTL9617C DTBs — managing ATU address translation, SRAM/reset sequencing, watchdog recovery, and warm-reboot quiescing cleanly.
- **🔀 Non-Exclusive Bitmask Feature Sharing**: Combine multiple wired dataplane features simultaneously on PE0 / PE1 without exclusive lockouts:
  - **PE FQ-CoDel AQM**: Bare-metal fair queueing & CoDel active queue management with ECN marking
  - **IPSec ESP Crypto Offload**: Zero-copy hardware crypto engine takeover via `ATU[7]`
  - **SRv6 Segment Routing**: Hardware IPv6 Segment Routing encap/decap acceleration
  - **IPTV Hardware Multicast Pacing**: Dedicated hardware multicast replication queue
  - **ASIC L3QM Direct-RX Loop (`EPP_FIFO 4/5`)**: Low-overhead direct hardware receive loop
- **🌿 Automatic Idle Clock Power-Gating (`PD_OFFLOAD`)**: Whenever PE0 or PE1 has no active features assigned, the driver automatically holds it in reset and gates its clock domain to save power and reduce thermals.
- **📶 Seamless Coordination with `rtl9617c-wfo`**: Auto-detects wireless radios (`RTL8852CE` / `RTL8192XBE`) and cleanly coordinates switching between Power-Off, General Wired Offload, and Wireless WFO modes.

---

## 🖼️ Live Hardware Showcase (with `luci-app-rtl9617c-pe`)

<div align="center">
  <img src="docs/images/en/pe-dashboard.png" alt="RTL9617C Dual 800 MHz PE0/PE1 Coprocessor Dashboard" width="95%" />
  <br />
  <sub>Live Youhua PT1500-H10 capture: PE0 (FQ-CoDel hardware fair queueing, 2.28M packets) and PE1 (SRv6 + Multicast + L3QM Direct-RX) running concurrently at 800 MHz</sub>
</div>

---

## 🏗️ Architecture

```mermaid
flowchart LR
    ARM["ARM64 Linux Host<br/>OpenWrt / ImmortalWrt 6.18"] -->|"sysfs / ubus / ATU"| KMOD["kmod-rtl9617c-pe<br/>(rtl9617c-pe.ko)"]
    KMOD -->|"3.8 KiB IMEM Bare-Metal FW"| PE0["PE0 · Taroko MIPS-I<br/>800 MHz<br/>FQ-CoDel / Multicast"]
    KMOD -->|"3.8 KiB IMEM Bare-Metal FW"| PE1["PE1 · Taroko MIPS-I<br/>800 MHz<br/>IPSec / SRv6 / L3QM Direct-RX"]
    PE0 <-->|"DMA VP4 / EPP_FIFO"| ASIC["RTL9617C L3FE / L3QM / Crypto ASIC"]
    PE1 <-->|"DMA VP5 / ATU[7]"| ASIC
    KMOD --> CTL["rtl9617c-pe-ctl &<br/>ubus luci.rtl9617c-pe"]
    CTL --> UI["luci-app-rtl9617c-pe<br/>Dashboard & QoS Hooks"]
```

---

## 📦 Packages Included

| Package | Category | Description |
| :--- | :--- | :--- |
| **`kmod-rtl9617c-pe`** | `Kernel modules → Other modules` | Out-of-tree kernel driver (`rtl9617c-pe.ko`, autoloaded at priority 60) exposing `/sys/kernel/rtl9617c_pe/` |
| **`rtl9617c-pe-offload`** | `Network` | Bare-metal firmware `pe-offload.bin`, UCI config `/etc/config/rtl9617c_pe`, CLI `/usr/sbin/rtl9617c-pe-ctl`, `ucode` orchestrator, and `rpcd/ubus` backend |

---

## 🚀 Installation & Build

> [!IMPORTANT]
> **Required Main Tree**: To build **OpenWrt**, you **must** use [**lyq1996/rtl9617c-openwrt**](https://github.com/lyq1996/rtl9617c-openwrt) (`refactor` branch). To build **ImmortalWrt**, use [**crysister/rtl9617c-immortalwrt**](https://github.com/crysister/rtl9617c-immortalwrt). Both trees include the RTL9617C SoC kernel drivers and pre-configure `rtl9617c-packages` (vanilla upstream OpenWrt does not yet include the `rtl9617c` target).

```text
src-git rtl9617c https://github.com/crysister/rtl9617c-packages.git
```

```sh
./scripts/feeds update rtl9617c
./scripts/feeds install -a -p rtl9617c
```

Select `Network → rtl9617c-pe-offload` (and recommended UI `LuCI → Applications → luci-app-rtl9617c-pe`) in `make menuconfig`.

> The bare-metal MIPS-I firmware (`pe-offload.bin`) is **always compiled from source** during package build (requires host `clang`, `lld`, `llvm-objcopy`, and `llvm-objdump`, e.g., `clang-18 lld-18 llvm-18`), with automatic Taroko MIPS-I ISA validation and 32 KiB IMEM size verification; no prebuilt binary is tracked in git.

---

## 🔗 Related Repositories

- 📦 Unified Package Feed: [crysister/rtl9617c-packages](https://github.com/crysister/rtl9617c-packages/blob/main/README_EN.md)
- 📊 Companion LuCI Dashboard: [crysister/luci-app-rtl9617c-pe](https://github.com/crysister/luci-app-rtl9617c-pe/blob/main/README_EN.md)
- 📶 Wireless WFO Accelerator: [crysister/rtl9617c-wfo](https://github.com/crysister/rtl9617c-wfo/blob/main/README_EN.md)
- 🚀 Smart Hardware SQM v2: [crysister/luci-app-rtl9617c-qos-v2](https://github.com/crysister/luci-app-rtl9617c-qos-v2/blob/main/README_EN.md)

---

## 📄 License

Licensed under the **GNU General Public License v2.0 (GPL-2.0)** — see [LICENSE](LICENSE) for full details.
