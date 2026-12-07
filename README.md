# 中兴 SR7410（BE7200 Pro+）ImmortalWrt 25.12.1 最终优化修复版

[![Target](https://img.shields.io/badge/Device-ZTE%20SR7410%20(BE7200%20Pro%2B)-blue)](#硬件规格与实测支持状态)
[![OS](https://img.shields.io/badge/ImmortalWrt-25.12.1%20%7C%20Linux%206.18.38%2B-brightgreen)](#最新最终版核心优化与修复v5r13--kernel-2258)
[![Release](https://img.shields.io/badge/Release-V5R15%20%2B%20SSH%20Flasher-success)](https://github.com/OYang66/zte-sr7410-openwrt/releases/tag/v5r15-2258)
[![License](https://img.shields.io/badge/License-GPL--2.0--only-orange)](LICENSE)

面向 **中兴问天 BE7200 Pro+（型号 `ZTE SR7410`，SoC `ZX279133`）** 的 **ImmortalWrt 25.12.1 / Linux 6.18.38+** 最终优化修复版源码与板级集成仓库（最新公开最终版：**Kernel `#2258` + RootFS `V5R15`**（集成全部最新防断流/自愈/低延迟优化，配套免拆机 Windows SSH 刷机工具））。

本仓库完整收录最新最终版的内核驱动修复、设备树（DTS）、系统守护脚本、LuCI 硬件监控面板、LuCI/CLI 一键切回原厂 A 系统功能、SyncDial 多线多拨修复、双系统防变砖准入机制、公共默认配置模板及 FIT 构建/校验工具，**已彻底清除所有个人私有信息（无个人 Wi-Fi 密码、无个人 SSH 密钥、无本机 MAC/射频校准及宽带凭据）**，方便社区用户直接参考、构建与部署。

> ⚠️ **原厂版本测试范围声明**
> - 本项目全部适配、刷机流程、B 槽分区布局与实机验收，均**仅基于原厂系统版本 `V1.0.0.6B3.8000`**（硬件/Boot 版本 `V1.0.0`，原厂 U-Boot `2021.01 (May 27 2025 - 22:22:05 +0800)`，原厂内核 `5.4.196`）实机测试通过。
> - **其他原厂系统版本均未测试**（不同版本的 U-Boot 口令、分区偏移、校验头或安全启动策略可能存在差异），刷机前请务必先确认本机版本并做好完整备份。

---

## 目录

- [免拆机 SSH 一键刷机与固件下载（推荐 · V5R15 / Kernel #2258）](#免拆机-ssh-一键刷机与固件下载推荐--v5r15--kernel-2258)
- [实机运行截图](#实机运行截图)
- [无线测速对比（ImmortalWrt vs 原厂系统）](#无线测速对比immortalwrt-vs-原厂系统)
- [默认访问地址与密码（刷机后必看）](#默认访问地址与密码刷机后必看)
- [硬件规格与实测支持状态](#硬件规格与实测支持状态)
- [物理网口与系统接口映射](#物理网口与系统接口映射)
- [最新最终版核心优化与修复（V5R13 / Kernel #2258）](#最新最终版核心优化与修复v5r13--kernel-2258)
- [刷机到路由器的快速步骤](#刷机到路由器的快速步骤)
- [增强版原厂 U-Boot（新增 DHCP / ARP / TFTP RAM 救援功能）](#增强版原厂-u-boot新增-dhcp--arp--tftp-ram-救援功能)
- [自行编译与打包说明](#自行编译与打包说明)
- [仓库目录结构](#仓库目录结构)
- [校验清单与版本历史](#校验清单与版本历史)
- [致谢与声明](#致谢与声明)

---

## 免拆机 SSH 一键刷机与固件下载（推荐 · V5R15 / Kernel #2258）

> 🚀 **不想拆机、不想焊 TTL？** 只要先开启原厂系统 SSH（开启方法请参考 **[OwnDing/zte-sr7410](https://github.com/OwnDing/zte-sr7410)** 或其他开源教程），即可直接使用本仓库配套的 Windows 图形工具 **`SR7410-SSH-Flasher.exe`**，免拆机、自动备份关键分区、6 重硬件门禁保护、`Header-Last` 原子刷入 B 槽（原厂 A 槽永久只读不破坏）。

- **📦 一站式下载（推荐）**：前往 **[GitHub Releases · v5r15-2258](https://github.com/OYang66/zte-sr7410-openwrt/releases/tag/v5r15-2258)** 下载整合包 **[`SR7410-ImmortalWrt-25.12.1-Kernel2258-V5R15-Public.zip`](https://github.com/OYang66/zte-sr7410-openwrt/releases/download/v5r15-2258/SR7410-ImmortalWrt-25.12.1-Kernel2258-V5R15-Public.zip)**（内含 `SR7410-SSH-Flasher.exe` + `V5R15` 公开脱敏固件三件套 + 校验清单 + 刷机说明），解压双击即可自动识别并完成校验。
- **📖 图文并茂免拆刷机教程**：**[docs/SSH-FLASHER-GUIDE.md](docs/SSH-FLASHER-GUIDE.md)**
- **🔧 刷机工具开源源码**：[`tools/sr7410-ssh-flasher/`](tools/sr7410-ssh-flasher/)（含静态 ARM64 MTD 刷写器 C 源码、Python/CustomTkinter 桌面客户端与一键打包脚本）
- **🔌 传统拆机 TTL 串口 / U-Boot 救砖教程**：[docs/FLASHING-GUIDE.md](docs/FLASHING-GUIDE.md)

![SR7410 免拆机 SSH 刷机全流程](docs/images/13-ssh-flasher-flow.png)

![SR7410 SSH 图形刷机工具主界面](docs/images/10-ssh-flasher-main.png)

---

## 实机运行截图

以下为中兴 SR7410 实机刷入 **ImmortalWrt 25.12.1 + Kernel `#2258` / RootFS `V5R13`** 后的运行实拍：

### 1. 系统概览与硬件芯片 / NPU 流表加速监控
实时展示 ZX279133 双核主频（`1.40 GHz`）与温度（`41.5 °C`）、双 `QCN6224` Wi-Fi 7 无线与 512M 低内存档位、双 2.5G + 千兆网口、以及 **ZX279133 原生 NPU 硬件流表卸载实时命中状态**。

![系统概览与硬件芯片及NPU加速状态](docs/images/01-overview-hw-npu.png)

### 2. 内存占用、持久化存储、五口物理丝印状态与 IPv4/IPv6 双栈
启用 `ath12k` 512M 内存档位后系统可用内存充裕（`550+ MiB / 947 MiB` 可用）；五口状态与机身物理丝印（`WAN 2.5G` / `LAN1 2.5G` / `LAN2~LAN4`）完全一致，IPv4 与 IPv6 双栈正常工作。

![内存存储五口状态与双栈网络](docs/images/02-memory-ports-network.png)

### 3. 双频 Wi-Fi 7（5GHz EHT160 + 2.4GHz EHT20）多终端稳定并发
双频 Wi-Fi 7 稳定运行，5GHz 无线高速连接且 2.4GHz 多台 IoT/智能家居终端同时稳定在线。

![双频Wi-Fi7无线状态与已连接终端](docs/images/03-wifi7-dualband-stations.png)

### 4. Turbo ACC 网络加速（ZTE NPU 硬加速开关）与特色功能菜单
支持在 LuCI 中一键配置软件 Flow Offload、**ZTE NPU 硬件加速** 与 BBR，并内置中兴组网（ZTE EasyMesh）、多线多拨（SyncDial）、MultiWAN 管理器、SQM/QoS 等完整功能。

![TurboACC网络加速与特色功能菜单](docs/images/04-turboacc-npu-menu.png)

### 5. 双系统切换 — LuCI 网页一键切回原厂 A 系统
新增 **系统 → 切回原厂系统** 页面，实时检测 `b_header`（128 KiB）分区可写就绪状态；免拆机免串口，二次确认后自动擦除 B 槽校验头并安全重启回原厂 A 槽系统。

![LuCI网页一键切回原厂A系统](docs/images/06-switch-stock-luci.png)

---

## 无线测速对比（ImmortalWrt vs 原厂系统）

### 最新实测：主路由千兆宽带直连（5GHz EHT160 + Wi-Fi 6 终端）

经完成 **5GHz PCIe Gen3 满速链路 + 信道 36 `EHT160`（160MHz 频宽）+ 全接口双核 RPS/RFS + 低延迟 TCP/BBR 调优 + ZX279133 NPU 硬件流表卸载** 后，使用 **Wi-Fi 6** 终端直连 SR7410（作为主路由 2.5G WAN 口 PPPoE 拨号接入 1000M 宽带）实测无线速率直接突破千兆：

| 测速项目 | 实测结果 | 测试条件说明 |
| --- | --- | --- |
| **下行速率** | **`1128.11 Mbps`** | 1000M 宽带无线跑满并突破千兆，全程速率曲线平稳 |
| **上行速率** | **`68.66 Mbps`** | 跑满宽带签约上行带宽 |
| **Ping 时延** | **`8 ms`** | 成都联通测速节点，低抖动低延迟 |
| **无线配置** | `5GHz 信道 36 / EHT160 (160MHz)` | 国家码 `CN`，底噪 `-98 dBm`，PCIe Gen3 x1 (`8.0 GT/s`)，Wi-Fi 6 终端测速 |

<p align="center">
  <img src="docs/images/09-speedtest-wifi6-160mhz.jpg" alt="Wi-Fi 6 终端 5GHz EHT160 实测 1128.11 Mbps" width="380" />
</p>

### 早期对比：二级路由环境（ImmortalWrt vs 原厂系统）

**实测结论**：经实机对比测试，**ImmortalWrt 与原厂系统无线网速无区别**（本次测试中 ImmortalWrt 的平均速率与最低速率波动更小、表现平稳）。

**测试环境说明**：
- **测试终端**：`iPhone 14 Pro Max`（由于目前家中只有两台 iPhone 14 系列设备、暂无 Wi-Fi 7 终端，本次仅实测 **Wi-Fi 6** 速率）；
- **组网条件**：在上级路由（**京东云雅典娜**）负责宽带拨号的二级路由环境下完成对比测试（调试期间仅有一条宽带，无法两台路由器同时拨号）；
- **测速工具**：宽带测速宝。

| 对比系统 | 最高速率 | 平均速率 | 最低速率 |
| --- | --- | --- | --- |
| **ImmortalWrt 系统（B 槽）** | `700.92 Mb/s` | `694.65 Mb/s` | `686.48 Mb/s` |
| **原厂系统（A 槽）** | `724.34 Mb/s` | `651.69 Mb/s` | `622.10 Mb/s` |

| ImmortalWrt 系统测速 | 原厂系统测速 |
| :---: | :---: |
| ![ImmortalWrt系统测速](docs/images/07-speedtest-immortalwrt.png) | ![原厂系统测速](docs/images/08-speedtest-stock.png) |

---

## 默认访问地址与密码（刷机后必看）

使用本仓库 `files/etc/config/` 公共默认配置构建并刷入后，首次开机的默认登录与无线连接信息如下：

| 项目 | 默认值 | 说明 |
| --- | --- | --- |
| **后台管理地址** | `http://192.168.5.1` | 同时支持本地域名 `http://sr7410.lan` |
| **LAN 子网 / DHCP** | `192.168.5.0/24` | DHCP 分配范围 `192.168.5.100 ~ 192.168.5.199` |
| **管理用户名** | `root` | Web (LuCI) 与 SSH 通用 |
| **默认登录密码** | `Sr7410#Owrt2026` | 首次登录后请立即在 **系统 → 管理权** 或 `passwd` 修改 |
| **SSH 登录** | `ssh root@192.168.5.1` | 端口 `22`，登录后可在 `/etc/dropbear/authorized_keys` 添加公钥 |
| **默认 5GHz Wi-Fi 名称** | `SR7410-5G` | 信道 `149`，频宽 `EHT80`（支持 `EHT160`），国家码 `CN` |
| **默认 2.4GHz Wi-Fi 名称** | `SR7410-2.4G` | 信道 `6`，频宽 `EHT20`，RX 天线链 `0x6`（开机自动校准） |
| **默认无线密码** | `Sr7410#2026` | WPA2/WPA3 混合加密（`sae-mixed`），双频一致，建议首次登录后修改 |
| **默认 WAN 口模式** | `DHCP`（位于 `eth0` / 丝印 2.5G WAN） | 拨号上网请在 **网络 → 接口 → WAN** 切换为 PPPoE |
| **Web 界面与主题** | 简体中文 / `Argon` 主题 | 内置 `apk` 包管理器（ImmortalWrt 25.12 新一代包管理） |

> 🔒 **安全提醒**：
> - 请在首次进入后台后第一时间修改 `root` 登录密码与双频 Wi-Fi 名称/密码。
> - 默认无线配置模板（`files/etc/config/wireless`）未硬编码任何 MAC 地址，系统将自动读取本机 `tags` 分区/射频校准信息。

---

## 硬件规格与实测支持状态

| 硬件模块 | 规格参数 | 本版支持与实测状态 |
| --- | --- | --- |
| **处理器 (SoC)** | ZTE ZX279133，双核 ARM Cortex-A53 | ✅ 已解锁 `1.0 ~ 1.4 GHz`（`performance` 调度），内置 PVT 温度传感器 |
| **运行内存 (RAM)** | 1024 MiB DDR4 (2133 Mbps) | ✅ 启用 `ath12k` 512M 内存档位，节省 ~80–110 MiB 无线内存 |
| **闪存 (Flash)** | 256 MiB SPI-NAND（擦除块 128 KiB） | ✅ **双系统 A 槽只读保护 + B 槽 ImmortalWrt 持久化**（20 MiB `rootfs_data` + 128 KiB `b_header` 一键切回原厂） |
| **2.5G 网口 ×2** | 双 `RTL8221B-VB-CG` 2.5G PHY（XMAC0 / XMAC1） | ✅ 2.5Gbps 满速协商 + 原生动态 PPU5/PPU6 NPU 硬件卸载 |
| **千兆网口 ×3** | 三口原生集成 GEPHY（SMAC0 / SMAC1 / SMAC2） | ✅ 全部正常桥接至 `br-lan`，支持 NPU 硬件流表转发 |
| **双频 Wi-Fi 7** | 双 PCIe Gen3 x1 `QCN9274 / QCN6224` (`pci17cb,1109`) | ✅ `ath12k` 双频 2.4G + 5G EHT80/160 实机冷启动与收发载荷通过 |
| **硬件加速 (NPU)** | ZX279133 NPPT / PPU（微码 `0x10001.0x1`） | ✅ 支持单/双 WAN、IPoE 与 PPPoE（含 Session ID 硬件改写）硬件流表卸载 |
| **USB 3.0** | `zx279133-xhci` (`15010000`) | ✅ DTS 已启用 |
| **状态指示灯** | 原厂双色 LED（红 `GPIO27` / 白 `GPIO17`，低电平有效） | ✅ GPIO-v2 单主控守护（开机闪烁 / 联网常白 / 断网红灯） |

---

## 物理网口与系统接口映射

Kernel `#2258` 已将内核网络设备命名与路由器背面物理丝印 **100% 严格对齐**：

| 机身丝印 | 物理规格 | 内核接口名 | 硬件 MAC / NPU 引擎 | 默认角色 |
| --- | --- | --- | --- | --- |
| **WAN** | 2.5G | `eth0` | XMAC0 / PPU 5 (`14f01000.mdio:01`) | WAN（支持 DHCP / PPPoE / NPU 硬件卸载） |
| **LAN1** | 2.5G | `lan1` | XMAC1 / PPU 6 (`14f02000.mdio:01`) | LAN (`br-lan`)，支持动态切为第二 WAN |
| **LAN2** | 1G | `lan-cpu0` | SMAC2 / PPU 3 (`14f01000.mdio:0c`) | LAN (`br-lan`) |
| **LAN3** | 1G | `lan-cpu2` | SMAC1 / PPU 2 (`14f01000.mdio:0b`) | LAN (`br-lan`) |
| **LAN4** | 1G | `lan-cpu1` | SMAC0 / PPU 1 (`14f01000.mdio:0a`) | LAN (`br-lan`) |

---

## 最新最终版核心优化与修复（V5R13 / Kernel #2258）

### 1. 原生 ZX279133 NPU 硬件流表卸载（支持单/双 WAN 与 PPPoE）
- 深度改造 `zx279133-np.c`、`zx279133-idm.c`、`zx279133-offload.c`、`zx279133-main.c`：
  - 实现 **动态 PPU5/PPU6 WAN/LAN 角色切换**，通过 `/usr/libexec/zx279133-wan-ports` 自动扫描防火墙 `wan`/伪装区域并写入 `wan_ports` sysfs，无缝支持单 WAN、双 WAN 或自定义 WAN 口切换；
  - 完整实现 **PPPoE 硬件 Push/Pop 与 Session ID 改写**，打通有线宽带 PPPoE 场景下的 NPU 硬件加速；
  - `sr7410-feature-guard` 自动检测 SQM / QoS / EQoS / `mwan3` 及 OpenClash TUN 模式，冲突时自动退避避免绕过限速或分流规则；OpenClash Redirect/TProxy 模式与流量卸载可安全共存。

### 2. PCIe 与 Wi-Fi 7 (`ath12k`) 冷启动稳定性与内存深度优化
- **PCIe 冷启动修复**（`zx279133-pcie-shared.c`、`pcie-zx279133.c`）：规范 `PERST#` 20ms 复位保持与释放后 `>=100ms` `T_PVPERL` 延时，Gen3 链路建立后增加 `>=100ms` 稳定等待 + 最多 2 次有界冷启重扫，彻底解决断电重启偶发 5GHz PCIe0 掉卡；同时调优 `MPS=256 / MRRS=512`。
- **内存占用锐减 ~80–110 MiB**（`ath12k/core.c` + `50-sr7410-radio`）：新增 `sr7410_mem_mode=1` 启用 OEM 512M 内存档位，避免桌面级默认缓冲吃空路由器内存。
- **2.4GHz 吞吐与校准修复**（`ath12k/mac.c` + `/etc/init.d/done`）：修复稀疏 RX 掩码（`rxantenna=6`，物理链 1+2）在 HT/VHT/HE 协商中的上游 Bug；开机通过 RAM 临时 UCI delta 执行一次性 `0x2 → 0x6` 冷启校准（零闪存写入），确保 2.4GHz 断电重启后持续满血。
- **消除卡顿与刷屏日志**（`ath12k/mac.c`、`wmi.c`、`pci.c`、`hal.h`）：修复 DFS 上下文误报 `WARN_ON`；为 `bss_survey` 超时加入熔断锁存（消除 3 秒 wiphy 锁死与周期性刷屏）；双频 IRQ 默认拆绑至不同 CPU 核心（5GHz → CPU1，2.4GHz → CPU0）并调优 DP 中断聚合定时器。

### 3. 系统调度、网络栈与双核负载均衡
- **1.4 GHz 满血频率**：`sr7410-cpufreq` 解锁 `1.0 ~ 1.4 GHz` `performance` 策略。
- **双核中断与软中断分流**：`sr7410-irq-balance` 将 5G/IDM 绑 CPU1、2.4G/ETH 绑 CPU0；`95-sr7410-pppoe-rps` 在接口 UP 时自动对 `pppoe-wan`、`lan1`、`eth0`、`phy0-ap0`、`phy1-ap0` 启用双核 RPS/RFS；`99-sr7410-opt.conf` 优化 4MB socket 缓冲、`nf_conntrack_max=32768`、TCP FastOpen 及 MTU 探测。

### 4. 多线多拨（SyncDial + MWAN3）无损修复
- 重构 `/bin/genwancfg` 与 SyncDial LuCI/Init/Hotplug：仅接管 `vwan*` 虚拟接口，**不再破坏物理主 WAN 连接或全局强杀 `pppd`**；规范 `mwan3` 策略名 `sd_balanced` 与规则 `sd_default_v4`，支持 DHCP 与 PPPoE 上联多拨。
- 补齐 `/usr/share/ucitrack/luci-app-syncdial.json` 并将 `/etc/init.d/syncdial` 切换为标准 `rc.common`（`START=99`，含 `boot/start/reload/restart`），修复 LuCI「保存并应用」与开机自启无法可靠触发 `/bin/genwancfg` 的问题。

### 5. LuCI 专属硬件监控、状态灯与 ZTE EasyMesh
- **LuCI 概览实时监控卡片**（`15_sr7410_hw.js` + `sr7410_hw`）：一目了然查看 SoC 温度、CPU 频率、双频 Wi-Fi（V5R10 按实际 `freq_mhz >= 5000` 精准判定频段）、五口速率、NPU 硬件卸载与软件流表状态。
- **原厂双色 LED 守护**（`src/ledgpio/ledgpio.c` + `sr7410-status-led`）：按联网健康状态自动切换白灯/红灯/闪烁。
- **ZTE EasyMesh 集成**（`zte-mesh` LuCI 界面与服务）、LuCI `uci.uc` `apply_unchecked` HTTP `204` 状态码修复及 `rpcd` 零全局可写文件安全门禁。

### 6. 双系统防变砖设计与一键切回原厂 A 系统（A 槽永久只读保护）
- **精确分区只读隔离（V5R12+ / V5R13 DTB）**：设备树 `dts/sr7410-persistent-bdata.dts` 将原厂 A 槽 `mtd4` (`kernel1`, `[0x800000, 0x5800000)`)、B 槽镜像区 `mtd5` (`kernel2`, `[0x5800000, 0x93e0000)`) 以及 `bootloader`/`tags`/`wifi`/`oem_cfg`（合并原 `usercfg` + `defcfg`）全部声明为 `read-only`；仅暴露 B 槽末尾 128 KiB 校验头 `mtd6` (`b_header`, `[0x93e0000, 0x9400000)`) 与 20 MiB `mtd7` (`rootfs_data`) 为可写，同时保持 `mtd7`/`mtd8` (`root=/dev/mtdblock8`) 编号完全兼容；
- **启动早期 MTD 准入护栏**：`files/lib/preinit/80_mount_root` 在 preinit 阶段强制核验全部 9 个 MTD 分区名称、几何大小与可写位，仅放行 `mtd6`（`b_header`, 128 KiB）与 `mtd7`（`rootfs_data`, 20 MiB）可写，其余分区必须只读；
- **Web / SSH 一键切回原厂 A 系统**：
  - **LuCI 网页**：进入 **系统 → 切回原厂系统**（`switch-stock.js` + `luci.sr7410-system` ucode RPC + 菜单/ACL），实时校验 `b_header` 128 KiB 可写状态与原厂 `kernel1` 存在性，二次确认后仅擦除 128 KiB `b_header` 并自动重启引导至原厂 A 系统；
  - **SSH 命令行**：运行 `/usr/sbin/sr7410-switch-stock --check` 可只读体检；运行 `sr7410-switch-stock`（交互输入 `STOCK` 确认）或 `sr7410-switch-stock --confirm` 即可安全切回原厂系统；
  - **切回后如何再次回到 ImmortalWrt**：原厂 A 槽与 B 槽内核/RootFS 均完整保留，只需串口进入 U-Boot 写回对应的 128 KiB `B-header-LAST-*.bin` 到 `0x93e0000` 即可恢复 B 槽启动；
- **驱动一致性门禁**：`files/lib/preinit/90-sr7410-qualified-wifi` 强校验 `#2258` 内核与 `/rom` 中 `ath12k.ko` 的 SHA256 一致性，防止旧 overlay 文件污染驱动。

---

## 刷机到路由器的快速步骤

> 📖 **完整图文级命令、分区表、坏块检查、升级与救砖指南请参阅：[docs/FLASHING-GUIDE.md](docs/FLASHING-GUIDE.md)**

### 核心原则（安全红线）
- **只刷 B 槽**（`0x5980000` 内核、`0x5ea0000` RootFS、`0x93e0000` 校验头），**绝对不要动原厂 A 槽 `[0x800000, 0x5800000)` 及 B 槽前置 U-Boot `[0x5800000, 0x5980000)`**！
- **先擦校验头 → 写内核并回读校验 → 写 RootFS 并回读校验 → 最后写校验头**（Header-Last 原子提交，中途断电自动回退原厂 A 系统）。

### 简明操作流程

1. **串口接线（不接 VCC！）**：路由器断电，按主板 TTL 针脚顺序连接 USB-TTL（波特率 `115200 8N1` 无流控）：
   - **TTL 接线顺序（`pin1` 是 `VCC`）**：**黄：`VCC`（实际使用切勿连接，悬空）** / **橙：`TXD`（接模块 `RXD`）** / **绿：`RXD`（接模块 `TXD`）** / **蓝：`GND`（接模块 `GND`）**。
   - 电脑网线连路由器 LAN2，电脑静态 IP 设为 `192.168.5.126/24` 并启动 TFTP 服务（如 Tftpd64），放入 `B-kernel-2258-V5R13.bin`、`B-root-2258-V5R13.bin`、`B-header-LAST-2258-V5R13.bin`。

   ![SR7410 主板 TTL 接线顺序（黄:VCC / 橙:TXD / 绿:RXD / 蓝:GND，pin1 是 VCC）](docs/images/05-ttl-pinout.jpg)
2. **进入 U-Boot**：路由器上电，看到 `*** Press 1 means entering boot mode***` 时立刻按 `1`；若提示 `Please:`，输入控制台口令 **`5cE080@fyBD`** 回车，进入 `=> ` 提示符。
3. **TFTP 下载到 RAM 并核对 CRC32**：
   ```text
   setenv ipaddr 192.168.5.1
   setenv serverip 192.168.5.126
   setenv tftpblocksize 1024
   tftpboot 0x87000000 B-header-LAST-2258-V5R13.bin
   crc32 0x87000000 0x20000
   tftpboot 0x87100000 B-kernel-2258-V5R13.bin
   crc32 0x87100000 0x520000
   tftpboot 0x89000000 B-root-2258-V5R13.bin
   crc32 0x89000000 0x2920000
   ```
   *(若自行编译，请将 `0x2920000` 替换为自己 `B-root` 文件按 `0x20000` 对齐的实际十六进制长度。)*
4. **原子化写入并回读核验**（所有 CRC32 均需与本地文件完全一致）：
   ```text
   nand erase 0x93e0000 0x20000

   nand erase 0x5980000 0x520000
   nand write 0x87100000 0x5980000 0x520000
   nand read 0x80000000 0x5980000 0x520000
   crc32 0x80000000 0x520000

   nand erase 0x5ea0000 0x3540000
   nand write 0x89000000 0x5ea0000 0x2920000
   nand read 0x80000000 0x5ea0000 0x2920000
   crc32 0x80000000 0x2920000

   # 首次全新安装可取消下一行注释以清空旧 B 槽用户区；后续升级请勿执行！
   # nand erase 0x9400000 0x1400000

   nand write 0x87000000 0x93e0000 0x20000
   nand read 0x80000000 0x93e0000 0x20000
   crc32 0x80000000 0x20000
   ```
5. **断电冷启动**：拔掉串口 TX/RX，断开电源线等待 **8~10 秒** 后重新通电。等待约 1 分钟，访问 `http://192.168.5.1`（账号 `root`，密码 `Sr7410#Owrt2026`）。
6. **随时切回原厂 A 系统**：
   - **免串口一键切回（推荐）**：进入 LuCI **系统 → 切回原厂系统** 点击切回并确认，或在 SSH 执行 `sr7410-switch-stock`（输入 `STOCK` 确认）；
   - **串口 U-Boot 切回**：串口进入 U-Boot 执行 `nand erase 0x93e0000 0x20000 && reset` 即可秒回原厂系统。

---

## 增强版原厂 U-Boot（新增 DHCP / ARP / TFTP RAM 救援功能）

本仓库同时提供经实机冷启动验收通过的 **原厂 U-Boot B 槽增强前缀** [`uboot/UBOOT-B-PREFIX-QUALIFIED.bin`](uboot/UBOOT-B-PREFIX-QUALIFIED.bin)（1.5 MiB，SHA256 `103359735caa8fb63e5c3bf74d6de402116c9baf70685fdb836a7467d47d6e69`，CRC32 `c605f32e`），并附完整 C 源码（[`uboot/src/`](uboot/src/)）与差异清单（[`uboot/DIFF.json`](uboot/DIFF.json)）。

> 📖 **完整刷写步骤、3 块 CRC32 校验值、`netdebug ramrescue` 使用教程与排错指南见：[docs/UBOOT-TFTP-GUIDE.md](docs/UBOOT-TFTP-GUIDE.md)**

### 核心亮点
- **原厂底座 + 零侵入**：仅修改原厂 `V1.0.0.6B3.8000`（`U-Boot 2021.01 (May 27 2025 - 22:22:05 +0800)`）B 槽前缀中的 **3 个 128 KiB 块**（`0x5800000` / `0x58e0000` / `0x5960000`），整块 CRC32 仍为 `c605f32e`（原厂 B 槽校验头无需重算）；正常开机不启动网络、不写 NAND、不改 `bootcmd`。
- **一键拉起 DHCP + ARP + TFTP RAM 救援**：在 U-Boot 控制台设置安全参数并运行 `netdebug ramrescue`，即可自动给直连 LAN2 的电脑分配 `192.168.77.2/24`（服务端 `192.168.77.1`），直接接收 TFTP PUT 上传至 RAM `0x90000000`（最大 `64 MiB`，实测 7.85 MiB 约 7.16 秒），自动完成 SHA256 与 FIT 格式核验。
- **简明用法**：
  ```text
  # 1) U-Boot 控制台（仅当前会话生效，切勿 saveenv）
  setenv rampeer <直连电脑网卡MAC>
  setenv ramsha <待传FIT文件的64位小写SHA256>
  setenv ramguard 15
  netdebug ramrescue

  # 2) 电脑（直连 LAN2、DHCP 自动获取到 192.168.77.2）通过 TFTP PUT 上传（文件名固定 kernel.itb）
  tftp -i 192.168.77.1 PUT your-ram-image.fit kernel.itb

  # 3) U-Boot 输出 RAM SHA256/FORMAT OK 后，先校验子镜像哈希再手动启动
  bootm start 0x90000000
  bootm 0x90000000
  ```
- **安全红线**：**严禁刷入 A 槽 `[0x800000, 0x5800000)` 或一级引导 `mtd0` (`0x0`)**；刷前务必确认当前 B 前缀 CRC32 为 `c605f32e`（原厂 `V1.0.0.6B3.8000`，其他版本严禁刷写），并严格遵循先擦 `0x93e0000` 校验头 → 写 3 个块并逐块回读校验 → 恢复校验头的原子顺序。

---

## 自行编译与打包说明

1. **基础源码基底**：
   - OpenWrt / ImmortalWrt：`ImmortalWrt 25.12.1`（基线提交 `1b50aaf`）
   - Linux 内核基底：`6.18.38+` + 上游 `cnjn/linux-mainline-zte-zxslc-sr1010`（ZX279133 主线移植）
2. **叠加本仓库内核驱动与设备树**：
   - 将 `kernel-sources/drivers/` 与 `kernel-sources/firmware/` 覆盖至内核源码树对应目录；
   - 使用 `dts/sr7410-persistent-bdata.dts` 编译板级 DTB（如需 RAM 临时只读测试使用 `dts/sr7410-qualified-ram.dts`）；
   - 编译 `Image` 与全部内核模块（保持 `Module.symvers` ABI 一致，ZTE 驱动 0 warnings）。
3. **编译 LED 守护程序**：
   ```bash
   aarch64-openwrt-linux-musl-gcc -O2 -Wall -Wextra -s src/ledgpio/ledgpio.c -o sr7410-ledgpio
   ```
   将产物放入 RootFS 的 `/usr/sbin/sr7410-ledgpio`。
4. **叠加本仓库用户态优化文件并校验权限**：
   ```bash
   sh scripts/apply_overlay.sh /path/to/your/rootfs
   ```
   *(如需使用 ZTE EasyMesh 运行时，可配合上游 [cnjn/zte-mesh](https://github.com/cnjn/zte-mesh) 构建运行时组件放入 `/usr/libexec/zte-mesh/`。)*
5. **打包 FIT 与验证**：
   - 使用 `scripts/mkfit_lzma.py` 构建 LZMA 压缩的 FIT 镜像；
   - 使用 `scripts/validate_fit.py` 执行严格 FDT/FIT 结构校验；
   - 使用 `mksquashfs`（`-comp xz -b 131072 -all-time 0 -mkfs-time 0 -no-xattrs -nopad`）打包 RootFS，再按原厂 B 槽格式计算内核/RootFS CRC32 生成 B 槽校验头即可。

---

## 仓库目录结构

```text
.
├── README.md                          # 项目总览、默认地址密码、优化亮点与快速刷机指南
├── LICENSE                            # GPL-2.0-only 开源协议
├── MANIFEST-V5R13-2258.json           # 最新最终版 #2258 V5R13 构建摘要与分区校验清单
├── MANIFEST-V5R10-2258.json           # V5R10 历史基线构建摘要与分区校验清单
├── configs/
│   └── sr7410-packages.config         # 中文语言包与推荐功能包配置
├── dts/
│   ├── sr7410-persistent-bdata.dts    # 正式 B 槽持久化设备树（A 槽只读锁死 + 128KiB 可写 b_header）
│   ├── sr7410-qualified-ram.dts       # RAM 测试专用设备树（全闪存只读）
│   └── sr7410.dts                     # 基础板级设备树
├── kernel-sources/
│   ├── drivers/
│   │   ├── net/ethernet/zte/          # #2258 ZX279133 驱动（动态 PPU5/PPU6 + PPPoE NPU 硬卸载）
│   │   ├── net/wireless/ath/ath12k/   # #2258 ath12k Wi-Fi 7 驱动（512M 内存优化 + 2.4G 稀疏链修复）
│   │   ├── pci/controller/dwc/        # #2258 PCIe 冷启动时序 + 重扫 + MPS=256 修复
│   │   └── phy/zte/                   # PON/UNI SerDes PHY 驱动
│   └── firmware/zte/zx279133/
│       └── mcode_intel.bin            # ZX279133 PPU 微码
├── files/                             # V5R13 完整用户态优化叠加层（已脱敏，含公共默认配置）
│   ├── bin/genwancfg                  # 修复版 SyncDial 多线多拨配置生成器
│   ├── etc/                           # board.json、公共默认 UCI、init.d、sysctl、hotplug、uci-defaults
│   ├── lib/preinit/                   # MTD 分区严格准入（放行 mtd6 b_header + mtd7 rootfs_data）+ ath12k 绑定护栏
│   ├── sbin/tempinfo                  # SoC 温度采集
│   ├── usr/                           # sr7410-switch-stock、wan_ports、LuCI 硬件/双系统切换 RPC、uci.uc 修复、SyncDial/TurboACC/Mesh
│   └── www/                           # LuCI 首页硬件监控卡片、网口状态视图与切回原厂系统页面
├── uboot/
│   ├── UBOOT-B-PREFIX-QUALIFIED.bin   # 增强版原厂 U-Boot B 槽前缀 (1.5 MiB，含 DHCP/ARP/TFTP 救援)
│   ├── DIFF.json                      # 原厂 U-Boot B 前缀到增强版的逐字节差异清单
│   └── src/                           # DHCP/ARP/TFTP 救援模块与冷启加载器 C 源码
├── src/
│   └── ledgpio/ledgpio.c              # SR7410 双色 LED GPIO-v2 守护源码
├── scripts/
│   ├── apply_overlay.sh               # RootFS 叠加与权限/语法自动门禁脚本
│   ├── flash_b_slot_reference.sh      # U-Boot 刷写 B 槽参考命令清单
│   ├── mkfit_lzma.py                  # 纯 Python FIT 镜像构建器
│   └── validate_fit.py                # 严格只读 FIT/FDT 校验门禁
└── docs/
    ├── FLASHING-GUIDE.md              # 详细刷机、首次配置、升级与救砖回滚手册
    ├── UBOOT-TFTP-GUIDE.md            # 增强版原厂 U-Boot (DHCP/ARP/TFTP) 刷写与救援使用教程
    ├── CHANGELOG.md                   # V5 → V5R13 (#2256 → #2258) 完整变更记录
    └── images/                        # 实机 LuCI 运行截图、无线测速对比图与 TTL 接线图
```

---

## 校验清单与版本历史

- 当前最新公开最终版构建清单见 [`MANIFEST-V5R15-2258.json`](MANIFEST-V5R15-2258.json)（Kernel `#2258` / RootFS `V5R15`，公开脱敏版，已在 [Releases · v5r15-2258](https://github.com/OYang66/zte-sr7410-openwrt/releases/tag/v5r15-2258) 提供下载）；历史构建清单保留于 [`MANIFEST-V5R13-2258.json`](MANIFEST-V5R13-2258.json)（Kernel `#2258` / RootFS `V5R13`，`Module_symvers_unchanged: true`，`zte_warnings: 0`，`A_readonly_in_B_FDT: true`）；历史基线清单保留于 [`MANIFEST-V5R10-2258.json`](MANIFEST-V5R10-2258.json)。
- 详细演进与修复说明见 [`docs/CHANGELOG.md`](docs/CHANGELOG.md)。

---

## 致谢与声明

- 感谢 [ImmortalWrt](https://github.com/immortalwrt/immortalwrt) 与 [OpenWrt](https://github.com/openwrt/openwrt) 社区提供基础框架；
- 感谢 [cnjn/linux-mainline-zte-zxslc-sr1010](https://github.com/cnjn/linux-mainline-zte-zxslc-sr1010) 提供的 ZX279133 主线内核移植基础；
- 感谢 [OwnDing/zte-sr7410](https://github.com/OwnDing/zte-sr7410) 等开源社区项目提供的原厂 SSH 开启参考方案；
- 感谢 [cnjn/zte-mesh](https://github.com/cnjn/zte-mesh) 提供的 ZTE EasyMesh 开源参考；
- 参考了 [woodnaonly/zx279133-ponwrt-build](https://github.com/woodnaonly/zx279133-ponwrt-build) 与 [GaoYuCan/sr7100-openwrt](https://github.com/GaoYuCan/sr7100-openwrt) 的 ZX279133 平台适配经验。

**免责声明**：刷机操作涉及底层 SPI-NAND 读写，存在硬件与数据风险。请务必严格遵守“严禁写入 A 槽、先备份校准数据、严禁串口接 VCC、严格核对 CRC32”的原则；自行操作造成的任何设备损坏或数据丢失需由操作者自行承担。
