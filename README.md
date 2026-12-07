<div align="center">

# ⚡ rtl9617c-pe-offload

**Realtek RTL9617C (Taurus) 双核 Taroko RX5281 (MIPS-I) 协处理器裸机卸载固件、树外驱动与编排引擎**

**简体中文** | [English](README_EN.md)

[![License: GPL-2.0](https://img.shields.io/badge/License-GPL--2.0-blue.svg)](LICENSE)
[![Target: RTL9617C](https://img.shields.io/badge/Target-RTL9617C%20(Taurus)-brightgreen.svg)](https://github.com/crysister/rtl9617c-packages)
[![Architecture: Dual 800 MHz MIPS-I](https://img.shields.io/badge/PE0%2FPE1-Dual%20800MHz%20Taroko%20MIPS--I-blueviolet.svg)](#核心卖点)
[![Zero Main-Tree Patches](https://img.shields.io/badge/Kernel%20Patches-Zero%20Required-success.svg)](#核心卖点)

*全面唤醒 RTL9617C 芯片内部沉睡的两颗 800 MHz Taroko MIPS-I 数据面协处理器（PE0 / PE1），零主树补丁、全源码可构建、支持空闲自动关钟省电与无线 WFO 无缝交接。*

</div>

---

## ✨ 核心卖点

- **💎 真正唤醒双核 800 MHz 隐藏算力**：RTL9617C 片上除四核 ARM64 主 CPU 外，还内建两颗主频 **800 MHz**（AXI 总线 400 MHz）的 **Taroko RX5281 (MIPS-I)** 协处理器。本项目通过纯开源裸机固件（仅 **3.8 KiB** 零等待 IMEM 指令内存）让两颗核心稳定承担数据面任务，主 CPU 保持 **0% 额外占用**。
- **🧩 零主树内核补丁，即插即用**：`kmod-rtl9617c-pe` 完全以树外模块（out-of-tree）实现 ATU 地址映射、SRAM/Reset 时序、看门狗故障自恢复与热重启静默退出，直接兼容原版 RTL9617C DTB，无需修改内核主树或 DTS。
- **🔀 非独占特性掩码，多业务并行共享**：支持在「通用数据面卸载」模式下按位掩码同时组合多项能力，无需互斥重启：
  - **PE FQ-CoDel 硬件公平队列 AQM**：在协处理器端完成低延迟队列整形与 ECN 标记
  - **IPSec ESP 密码引擎硬件卸载**：经由 `ATU[7]` 独占接管片上 Crypto Engine 执行零拷贝加解密
  - **SRv6 分段路由加速**：硬件封装/解封装与段转发
  - **IPTV 组播队列硬件直发**：大流量组播稳态转发不扰动单播
  - **ASIC L3QM 直通收包环路（EPP_FIFO 4/5）**：绕过常规中断开销实现直通收包
- **🌿 空闲核自动关钟省电（`PD_OFFLOAD`）**：当 PE0 或 PE1 未分配任何启用特性时，驱动自动将其复位并关断时钟门控，显著降低光猫发热与待机功耗。
- **📶 与 `rtl9617c-wfo` 无线卸载安全协同**：自动探测无线网卡（`RTL8852CE` / `RTL8192XBE`）并支持在「节能关闭」「通用有线数据面卸载」「Wi-Fi 硬件卸载（WFO）」三种角色间安全切换。

---

## 🖼️ 实机运行监控（配合 `luci-app-rtl9617c-pe`）

<div align="center">
  <img src="docs/images/pe-dashboard.png" alt="RTL9617C 双核 PE0/PE1 800MHz 协处理器看板" width="95%" />
  <br />
  <sub>实机展示 PE0（FQ-CoDel 硬件公平队列，2.28M 包）与 PE1（SRv6 + 组播直发 + L3QM 直通收包环路）双核 800 MHz 并行稳定运行</sub>
</div>

---

## 🏗️ 系统架构

```mermaid
flowchart LR
    ARM["ARM64 Linux 主核<br/>OpenWrt / ImmortalWrt 6.18"] -->|"sysfs / ubus / ATU"| KMOD["kmod-rtl9617c-pe<br/>(rtl9617c-pe.ko)"]
    KMOD -->|"3.8 KiB IMEM 裸机固件"| PE0["PE0 · Taroko MIPS-I<br/>800 MHz<br/>FQ-CoDel / 组播"]
    KMOD -->|"3.8 KiB IMEM 裸机固件"| PE1["PE1 · Taroko MIPS-I<br/>800 MHz<br/>IPSec / SRv6 / L3QM 直通"]
    PE0 <-->|"DMA VP4 / EPP_FIFO"| ASIC["RTL9617C L3FE / L3QM / Crypto ASIC"]
    PE1 <-->|"DMA VP5 / ATU[7]"| ASIC
    KMOD --> CTL["rtl9617c-pe-ctl &<br/>ubus luci.rtl9617c-pe"]
    CTL --> UI["luci-app-rtl9617c-pe<br/>Web 看板 & QoS 软联动"]
```

---

## 📦 包含软件包

| 软件包 | 分类 | 说明 |
| :--- | :--- | :--- |
| **`kmod-rtl9617c-pe`** | `Kernel modules → Other modules` | 树外内核驱动（`rtl9617c-pe.ko`，优先级 60 自动加载），导出 `/sys/kernel/rtl9617c_pe/` 接口 |
| **`rtl9617c-pe-offload`** | `Network` | 裸机固件 `pe-offload.bin`、UCI 配置 `/etc/config/rtl9617c_pe`、CLI 工具 `/usr/sbin/rtl9617c-pe-ctl`、`ucode` 编排库及 `rpcd/ubus` 服务 |

---

## 🚀 安装与编译

> [!IMPORTANT]
> **主仓库要求**：编译 **OpenWrt** 请务必使用 [**lyq1996/rtl9617c-openwrt**](https://github.com/lyq1996/rtl9617c-openwrt)（`refactor` 分支），编译 **ImmortalWrt** 请使用 [**crysister/rtl9617c-immortalwrt**](https://github.com/crysister/rtl9617c-immortalwrt)（两者均已内置 RTL9617C 内核驱动与 `rtl9617c-packages` 源；原版上游 OpenWrt 尚未包含 `rtl9617c` 平台）。

```text
src-git rtl9617c https://github.com/crysister/rtl9617c-packages.git
```

```sh
./scripts/feeds update rtl9617c
./scripts/feeds install -a -p rtl9617c
```

在 `make menuconfig` 中勾选：
- `Network → rtl9617c-pe-offload`（自动拉取 `kmod-rtl9617c-pe`）
- （推荐配套）`LuCI → Applications → luci-app-rtl9617c-pe`

> 裸机 MIPS-I 固件 `pe-offload.bin` 在构建阶段**强制由源码实时编译**（需宿主机安装 `clang`、`lld` 与 `llvm-objcopy`/`llvm-objdump`，例如 `clang-18 lld-18 llvm-18`），并自动执行 Taroko MIPS-I 指令集兼容性校验与 32 KiB IMEM 体积检查，仓库不再内置预编译二进制产物。

---

## 🔗 关联仓库

- 📦 统一软件源集合：[crysister/rtl9617c-packages](https://github.com/crysister/rtl9617c-packages)
- 📊 配套 LuCI 看板：[crysister/luci-app-rtl9617c-pe](https://github.com/crysister/luci-app-rtl9617c-pe)
- 📶 无线 Wi-Fi 硬件卸载（WFO）：[crysister/rtl9617c-wfo](https://github.com/crysister/rtl9617c-wfo)
- 🚀 智能硬件流控 v2：[crysister/luci-app-rtl9617c-qos-v2](https://github.com/crysister/luci-app-rtl9617c-qos-v2)

---

## 📄 开源协议

本项目基于 **GNU General Public License v2.0** 协议开源，详见 [LICENSE](LICENSE)。
