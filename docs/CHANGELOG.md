# SR7410 ImmortalWrt 25.12.1 优化修复演进记录（V5 → V5R13 / Kernel #2258）

本文档记录中兴 SR7410（BE7200 Pro+ / ZX279133）在 ImmortalWrt 25.12.1 / Linux 6.18.38+ 上的最终优化与修复脉络，当前最新公开最终版为 **Kernel `#2258` + RootFS `V5R15`**（2026-12-07 集成全部最新优化并完成公开脱敏打包，配套免拆机 Windows SSH 图形刷机工具）。

---

## V5R15 公开最终优化版 + 免拆机 SSH 刷机工具（2026-12-07）

- **打包面向社区的公开脱敏最终版固件（`Kernel #2258 / V5R15`）**：
  - 完整固化 2026-12-05 ~ 12-07 全部实机优化（`kernel.printk=3 4 1 3` 消除串口软中断阻塞、`dnsmasq rebind_protection=0`、`nlbwmon` 2 MiB 缓冲、`sr7410-wifi-watchdog` 射频自愈守护与 DFS CAC 保护、全接口双核 RPS/RFS、双频 `disassoc_low_ack=0`、OpenClash 非 TUN 模式 NPU 兼容与 WAN 启动联动、SyncDial 多拨修复、LuCI/CLI 一键切回原厂 A 槽）。
  - 执行彻底的公开脱敏与零全局可写文件门禁：清除 `/etc/dropbear/authorized_keys` 及预生成主机密钥、清除个人 OpenClash 订阅与个人 Wi-Fi/宽带/MAC 信息、`80MiB` 整槽镜像 Overlay 全区填充纯 `0xFF`、核验默认后台密码为公开文档密码 `Sr7410#Owrt2026`。
  - 同步归档 `MANIFEST-V5R15-2258.json` 并在 GitHub Release `v5r15-2258` 发布一站式整合包与独立分区镜像。
- **新增免拆机 Windows SSH 图形刷机工具（`tools/sr7410-ssh-flasher/`）**：
  - 内置 49 KiB 全静态 ARM64 Linux MTD 刷写器（`sr7410_flash_b`），纯 SSH 通道流式传输与校验，零 SFTP / 零 `nandwrite` 依赖；
  - 完整实现 6 重硬件安全门禁、刷前只读关键分区流式备份、本地 Header/Kernel/RootFS 数学级 CRC32 交叉校验、`Header-Last` 原子刷写、`dwVersionSerialNumber` 自动递增、Dry-Run 干跑预演与双系统一键切换；
  - 新增图文刷机教程 [`docs/SSH-FLASHER-GUIDE.md`](SSH-FLASHER-GUIDE.md) 及实机界面截图 `docs/images/10~13-*.png`。

---

## V5R13 增量优化（2026-12-05 ~ 12-07 · 防断流修复、无线自愈守护与低延迟调优）

- **修复多终端高并发视频与测速时偶发卡顿/闪断**（`files/etc/sysctl.d/99-sr7410-opt.conf`、`files/etc/config/dhcp`、`files/etc/config/nlbwmon`、`files/etc/config/wireless`）：
  - **消除串口 `printk` 同步阻塞软中断**：将 `kernel.printk` 设为 `3 4 1 3`（仅 `KERN_ERR` 及以上严重错误同步输出至 115200 串口），避免 5G 多用户 MU-MIMO/OFDMA 触发 `ath12k` `HTT PPDU STATS`（`KERN_WARNING`）高频刷串口、每条硬阻塞内核 ~8.8 ms 导致的周期性软中断卡顿与视频断流。
  - **关闭 `dnsmasq` DNS 重绑定误拦截**：在 `config dnsmasq` 中设置 `option rebind_protection '0'`，解决在 OpenClash `fake-ip` 及国内视频/CDN 调度场景下 `dnsmasq` 误判 `possible DNS-rebind attack detected` 并丢弃 `info6.video.qq.com` 等域名解析导致的电视/手机断流问题。
  - **持久化扩容 `nlbwmon` Netlink 缓冲**：新增默认配置 `files/etc/config/nlbwmon`，将 `netlink_buffer_size` 由 `512 KiB` 提升至 `2 MiB`（`2097152`），彻底消除高并发下 `Netlink receive failure: Out of memory / No buffer space available` 告警。
  - **5G 高并发防误踢**：确保 5G 接口 `default_radio0` 与仓库模板一致启用 `disassoc_low_ack='0'`，防止多终端同时满速测速时因瞬时 ACK 丢包触发误踢闪断。

- **新增 Wi-Fi 射频假死自愈守护 `sr7410-wifi-watchdog`**（`files/usr/sbin/sr7410-wifi-watchdog`、`files/etc/init.d/sr7410-wifi-watchdog`、`scripts/apply_overlay.sh`）：
  - 针对跨 PHY 国家码更新或配置重载后偶发 `phy0-ap0` 内核态 `link down` / 丢失信道、而 `netifd`/`hostapd` 仍报 `ENABLED` 并持续输出 `Failed to set beacon parameters` 的状态脱节问题，新增 `procd` 托管的 30 秒周期巡检守护进程。
  - 精确区分 **丢失信道**（连续 2 周期 / 60 秒自动 `wifi down/up` 自愈）与 **60 秒 DFS CAC 静默检测**（已分配信道但 `operstate` 暂为 `down` 时等待 4 周期 / 120 秒，避免打断正常 CAC）。
  - 在无线接口重建或晚于 `packet_steering` 启动后，自动维持 `phy0-ap0` / `phy1-ap0` 的 `rps_cpus=3` 与 `rps_flow_cnt=2048`。
  - 已纳入 `scripts/apply_overlay.sh` 的 `0755` 权限、`S99sr7410-wifi-watchdog` 开机自启软链与 `sh -n` 语法门禁。
- **修复 `sysctl` 优化中断与低延迟 TCP 参数增强**（`files/etc/sysctl.d/99-sr7410-opt.conf`）：
  - 移除在 Linux `6.18.38+` 内核触发 `Invalid argument` 并导致后续所有参数加载中断的 `net.core.netdev_budget_usecs=4000`，同时移除将 `nf_conntrack_max` 从 `65536` 改小的 `32768` 覆盖项，确保 `net.core.rps_sock_flow_entries=32768`、`tcp_fastopen=3`、`tcp_mtu_probing=1` 及连接跟踪超时优化开机零报错生效。
  - 新增 `net.ipv4.tcp_slow_start_after_idle=0`（消除长连接空闲后的慢启动延迟）与 `net.ipv4.tcp_notsent_lowat=131072`（配合 BBR 抑制发送端 Bufferbloat 排队延迟）。
- **开启全接口双核 RPS + RFS 流亲和调度**（`files/etc/config/network`、`files/etc/hotplug.d/iface/95-sr7410-pppoe-rps`）：
  - 将 `network.globals.steering_flows` 与 `95-sr7410-pppoe-rps` 中的 `rps_flow_cnt` 由 `128` 提升至 `2048`，并覆盖 `eth0`、`lan1`、`lan-cpu0~2`、`phy0-ap0`、`phy1-ap0`、`pppoe-wan` 全量接口，消除 `eth0` 软硬中断同核拥堵与 RX 丢包。
- **更新主路由千兆直连无线测速实拍**（`README.md`、`docs/images/09-speedtest-wifi6-160mhz.jpg`）：
  - 实测 5GHz 信道 36 `EHT160`（PCIe Gen3 `8.0 GT/s`，底噪 `-98 dBm`）+ NPU 硬件流表卸载下，Wi-Fi 6 终端直连 1000M 宽带跑出 **下行 `1128.11 Mbps` / 上行 `68.66 Mbps` / Ping `8 ms`**。

## V5R12 ~ V5R13（2026-12-04 · 新增一键切回原厂系统 & LuCI 修复）

- **新增「切回原厂 A 系统」双系统切换功能（DTS + Preinit + CLI + LuCI 全链路）**：
  - **设备树精确分区切分**（`dts/sr7410-persistent-bdata.dts`）：将原厂只读配置区 `usercfg` + `defcfg` 合并为 `oem_cfg`（`mtd3`, `0x400000`, `4 MiB`, `read-only`）；原厂 A 槽 `kernel1`（`mtd4`, `[0x800000, 0x5800000)`）与 B 槽镜像区 `kernel2`（`mtd5`, `[0x5800000, 0x93e0000)`）全程只读保护；单独划出 B 槽尾部 128 KiB 启动校验头为可写分区 `b_header`（`mtd6`, `[0x93e0000, 0x9400000)`），同时保持 `mtd7` (`rootfs_data`, 20 MiB) 与 `mtd8` (`rootfs`, `root=/dev/mtdblock8`) 分区编号不变。
  - **Preinit 分区准入护栏更新**（`files/lib/preinit/80_mount_root`）：`sr7410_bdata_admit()` 保持全部 9 个 MTD 分区严格检验，仅放行 `mtd6`（`b_header`, 128 KiB, 可写）与 `mtd7`（`rootfs_data`, 20 MiB, 可写），其余 7 个分区（含原厂 A 槽 `mtd4`）强制验证只读。
  - **CLI 切换工具**（`files/usr/sbin/sr7410-switch-stock`）：支持 `--check`（核验 `b_header` 128 KiB 几何大小/可写位与原厂 `kernel1` 存在性，只读不写入）、无参交互模式（要求输入 `STOCK` 二次确认）与 `--confirm`（仅擦除 `b_header`、`sync` 后重启自动引导至原厂 A 系统）。
  - **LuCI 网页界面与 RPC**（`files/usr/share/rpcd/ucode/sr7410_system`、`files/usr/share/rpcd/acl.d/luci-app-sr7410-system.json`、`files/usr/share/luci/menu.d/luci-app-sr7410-system.json`、`files/www/luci-static/resources/view/system/switch-stock.js`）：新增 **系统 → 切回原厂系统** 页面，展示实时就绪状态与二次确认弹窗，免拆机免串口一键切回原厂 A 系统。
- **修复 LuCI「不检查直接应用（apply_unchecked）」响应状态码**（`files/usr/share/ucode/luci/controller/admin/uci.uc`）：
  - 在 `action_apply_unchecked()` 成功且无 ubus 错误时返回 `STATUS_NO_DATA`（HTTP `204`），修复前端在无异常返回 HTTP `200` 时的错误处理问题。
- **叠加门禁与构建清单更新**：
  - 同步更新 `scripts/apply_overlay.sh`（为 `sr7410-switch-stock`、`80_mount_root`、`sr7410_system`、`uci.uc`、`switch-stock.js` 及菜单/ACL 配置施加权限与语法门禁，并预置 `etc/rc.d/S99syncdial -> ../init.d/syncdial` 以确保 `ucitrack` 开机自动注册多拨重载触发器），并归档 `MANIFEST-V5R13-2258.json` 与实机 LuCI 截图 `docs/images/06-switch-stock-luci.png`。
- **默认 DHCP 抗干扰修复**（`files/etc/config/dhcp`）：
  - 在 `config dhcp 'lan'` 中启用 `option force '1'`，避免 `br-lan` 存在 `zmesh0` 或上游同网段广播时 `dnsmasq` 拒绝提供 DHCPv4 地址。
- **PPPoE `wan_6` 死循环占满 CPU 修复**（`files/lib/netifd/proto/ppp.sh`）：
  - 移除 `ipv6=auto` 时自动设置 `autoipv6=1`（防止 `ppp6-up` 动态新建 `wan_6` 并在 `dhcpv6.sh` 中陷入 `ubus error: Invalid argument` 死循环），统一复用静态 `wan6` 接口。
- **OpenClash 代理设置优化与流表兼容**（`files/etc/init.d/sr7410-feature-guard`）：
  - 在 OpenClash 启用时自动关闭 `flow_offloading_hw`（保留软件流表卸载，TUN 模式全关）防止 NPU 硬件流表绕过 OpenClash 规则；并在 `ipv6_enable != 1` 时自动启用 `filter_aaaa_dns='1'`、`china_ip_route='1'`、`enable_meta_sniffer='1'`、`router_self_proxy='1'` 防止 IPv6 绕过代理。
  - 新增 `files/etc/hotplug.d/iface/99-sr7410-openclash-wan`，在开机 WAN（PPPoE/DHCP）首次 `ifup` 后自动等待 `fw4` 重载完毕并同步重载/拉起 OpenClash，解决重启后 OpenClash 早于 WAN 启动导致需手动重启才通网的时序竞争。

## V5R11 / V5R10 增量修复（2026-12-03 ~ 12-04 · SyncDial 服务触发修复）

- **修复 SyncDial LuCI 保存应用与开机自启触发失效**（`files/etc/init.d/syncdial`、`files/usr/share/ucitrack/luci-app-syncdial.json`）：
  - 将 `/etc/init.d/syncdial` 从无常驻进程的 `USE_PROCD=1` 写法改为标准 `rc.common`（`START=99`），显式实现 `boot()` / `start()` / `reload()` / `restart()` 调用 `/bin/genwancfg`，避免 `procd` 一次性脚本无实例导致 `reload` 触发失效。
  - 新增 `/usr/share/ucitrack/luci-app-syncdial.json`（绑定 `config: "syncdial"` → `init: "syncdial"`），确保在 LuCI「多线多拨」页面点击“保存并应用”时由 `ucitrack` 自动重载 `syncdial` 服务并生成 `vwan*` / `mwan3` 配置。
  - 同步更新 `scripts/apply_overlay.sh`，为 `luci-app-syncdial.json` 施加 `0644` 权限并对 `etc/init.d/syncdial` 执行 `sh -n` 语法校验。

## V5R10（2026-12-02）

- **LuCI 硬件概览无线频段识别修复**（`files/usr/share/rpcd/ucode/sr7410_hw`）：
  - 不再硬编码 `phy0` / `phy1` 与 5GHz/2.4GHz 的对应关系，改为按实际工作频率 `freq_mhz >= 5000` 动态判定频段，彻底避免 PCIe 枚举顺序变化导致概览页 2.4G/5G 标识错位。
- **清理冗余默认接口**（`/etc/config/network`、`/etc/config/firewall`）：
  - 移除 `/rom` 默认配置中遗留的无用 `wwan` 接口与防火墙区域引用，使初次启动及恢复出厂后的网络接口视图完全干净。
- **零编译警告 / 零全局可写文件门禁**：
  - 全 RootFS 校验 `0` 个 `o+w` 全局可写文件，确保 `rpcd` / `ucode.so` 稳定加载所有 LuCI 模块。

## V5R9（2026-12-02）

- **SyncDial 多线多拨与 MWAN3 负载均衡深度修复**（`files/bin/genwancfg`、SyncDial LuCI/Init/Hotplug）：
  - 将 `mwan3` 策略与默认规则命名规范化为 `sd_balanced` 与 `sd_default_v4`（避免与默认规则名冲突，关闭时同时清理新旧残留）。
  - 仅接管生成的 `vwan*` 虚拟接口，**完整保留物理主 WAN 租约与连接**；设置 `keepalive='0 0'` 避免误杀主 WAN `pppd`。
  - 重写 `01-dialcheck` / `01-mvifcreate`，将重连交由 `netifd` 管理，移除旧脚本中粗暴的全局 `killall pppd`。
  - 通过 `ubus call network reload` 热重载接口，实机通过多线多拨 + `mwan3` 在线验收。

## V5R8 / Kernel #2258（2026-12-01 · 重大内核架构升级）

- **原生双 2.5G 网口映射与机身丝印 100% 对齐**：
  - `eth0`（XMAC0 / PPU 5）= 机身丝印 **WAN (2.5G)**
  - `lan1`（XMAC1 / PPU 6）= 机身丝印 **LAN1 (2.5G)**
  - `lan-cpu0`（SMAC2 / PPU 3）= 机身丝印 **LAN2 (1G)**
  - `lan-cpu2`（SMAC1 / PPU 2）= 机身丝印 **LAN3 (1G)**
  - `lan-cpu1`（SMAC0 / PPU 1）= 机身丝印 **LAN4 (1G)**
  - 同步提供一次性迁移脚本 `98-sr7410-ppu5-eth0-migrate` 与 `99-z-sr7410-physical-ports`，自动升级旧版配置。
- **ZX279133 原生 NPU 硬件流表卸载全面突破**（`zx279133.h` / `zx279133-main.c` / `zx279133-lan-conduit.c` / `zx279133-np.c` / `zx279133-idm.c` / `zx279133-offload.c`）：
  - 实现 OEM 风格的 **动态 PPU5/PPU6 WAN/LAN 角色切换**，配合 `/usr/libexec/zx279133-wan-ports` 自动将防火墙 WAN 区域物理口同步至 `/sys/devices/platform/soc/19000000.ethernet/wan_ports`。
  - 支持 **单 WAN / 双 WAN、IPoE 与 PPPoE（PPPoE Push/Pop + Session ID 硬件改写）原生硬件卸载**，经实机双向数据完整性校验与 PPPoE 下载实测（硬件流表命中且 `zx279133-wanid` 硬件计数器递增）。
  - 保持 `Module.symvers` ABI 100% 不变，ZTE 驱动编译 `0` warnings。
- **智能加速冲突守护**（`sr7410-feature-guard`）：
  - 每次网络/防火墙/插件变更时自动刷新 `wan_ports`；检测到 SQM / QoS / EQoS / mwan3 或 OpenClash TUN 模式时自动关闭流表卸载防止绕过策略；OpenClash Redirect/TProxy 模式与软/硬卸载安全共存。

## V5R7（2026-12-01）

- **LuCI 首页硬件与卸载监控卡片**（`15_sr7410_hw.js` + `sr7410_hw` + `luci-mod-status-index-sr7410.json` + `/sbin/tempinfo`）：
  - 实时展示 ZX279133 SoC 温度、CPU 实时频率/调速器、双频 Wi-Fi 信道/频宽/功率/底噪/RX 链/在线终端数、五口网口速率、NPU 硬件卸载流数与流量、软件卸载流数与 BBR/RPS 状态。
- **CPU 1.4GHz 性能调优与网络栈参数优化**：
  - `sr7410-cpufreq` 解锁 `1.0–1.4 GHz` `performance` 调度；
  - `99-sr7410-opt.conf` 优化 `rmem_max/wmem_max=4MB`、`nf_conntrack_max=32768`、`tcp_fastopen=3`、`tcp_mtu_probing=1`、`rps_sock_flow_entries=32768`；
  - `95-sr7410-pppoe-rps` 在接口 UP 时自动为 `pppoe-wan`、`lan1`、`eth0`、`phy0-ap0`、`phy1-ap0` 开启双核 RPS (`0x3`) 与 RFS (`128`)。

## V5 ~ V5R6 / Kernel #2256（2026-11-30 ~ 2026-12-01）

- **PCIe 冷启动稳定性修复**（`zx279133-pcie-shared.c` / `pcie-zx279133.c`）：
  - 规范 PERST# 拉低保持 `20ms` 及释放后 `T_PVPERL >= 100ms`；
  - Gen3 链路建立后增加 `>=100ms` 稳定等待 + 最多 2 次有界冷启动端点重扫（`pci_rescan_bus`），解决冷启动偶发 5GHz PCIe0 枚举失败问题；
  - 调优 PCIe `MPS=256 / MRRS=512`。
- **Wi-Fi 7 `ath12k` 深度优化**（`core.c` / `core.h` / `mac.c` / `wmi.c` / `pci.c` / `hal.h`）：
  - 新增 `sr7410_mem_mode=1`（OEM 512M 内存档位），**节省约 80–110 MiB 无线内存开销**；
  - 修复 2.4GHz 稀疏 RX 天线掩码（`rxantenna=6`，即物理链 1+2）在 HT / VHT / HE MCS 协商中的上游缺陷与掩码移位笔误；
  - 在 `/etc/init.d/done` 中加入开机 2.4GHz QCN6224 冷启动 RX 校准脉冲（RAM 临时 `0x2 -> 0x6`，零闪存写入），彻底解决冷启后 2.4G 吞吐异常；
  - 修复待启动 AP 的 DFS 上下文误报 `WARN_ON`；增加 `bss_survey` 连续超时熔断锁存（消除 3 秒 wiphy 锁卡顿与刷屏日志）；
  - 按 PCI 域拆分双核初始 IRQ 亲和性（5GHz → CPU1，2.4GHz → CPU0），调优 DP 中断定时阈值降低空闲唤醒。
- **双系统安全与基础设施**：
  - `sr7410-persistent-bdata.dts` 锁定 A 槽 `mtd5` (`[0x800000, 0x5800000)`) 及基础引导/校准分区为 `read-only`，仅 B 尾 `mtd7`（20 MiB）作为 `rootfs_data` 可写；
  - `80_mount_root` 在 preinit 阶段强制检验 MTD 布局，不匹配则拒绝挂载；
  - `90-sr7410-qualified-wifi` 绑定校验 `/rom` 中的 `ath12k.ko`，防止旧 overlay 驱动覆盖新内核模块；
  - 集成原厂双色 LED GPIO-v2 守护（`ledgpio.c` / `sr7410-status-led`）、ZTE EasyMesh（`zte-mesh` LuCI 与服务）及 rpcd 权限清理。
