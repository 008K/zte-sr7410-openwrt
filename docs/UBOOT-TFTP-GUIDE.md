# SR7410 原厂增强版 U-Boot（新增 DHCP / ARP / TFTP RAM 救援功能）说明与刷机指南

> ⚠️ **刷写前必读红线（务必逐条核对）**
> 1. **仅限原厂系统版本 `V1.0.0.6B3.8000` 使用**：本增强 U-Boot 前缀基于 `U-Boot 2021.01 (May 27 2025 - 22:22:05 +0800)`（原厂 B 槽前置 1.5 MiB，SHA256 `a6292edd018c8fb21cd70b13c6376caa2870ccb82257ce9e1e7e42c847c5c133`，CRC32 `c605f32e`）制作并实机验收。**其他原厂版本或其他型号严禁刷入！** 刷写前必须先读取当前 B 槽前缀确认其 CRC32 为 `c605f32e`（或在系统中校验 SHA256 与原厂一致）。
> 2. **只刷 B 槽前缀 `[0x5800000, 0x5980000)`，严禁写入 A 槽 `[0x800000, 0x5800000)` 或一级引导 `mtd0` (`[0x0, 0x100000)`)**！原厂 A 槽始终保持完好，作为防变砖兜底。
> 3. **串口严禁接 VCC**（Pin 1 黄线悬空，仅接橙 TXD / 绿 RXD / 蓝 GND）。
> 4. 本增强模块**不写 NAND、不执行 `saveenv`、不修改正常 `bootcmd`、不开机自启网络服务、不自动启动上传文件**，全部为手动可控的 RAM 救援机制。

---

## 一、增强版 U-Boot 简介与特性

本仓库 [`uboot/UBOOT-B-PREFIX-QUALIFIED.bin`](../uboot/UBOOT-B-PREFIX-QUALIFIED.bin) 是在中兴 SR7410 原厂 U-Boot（B 槽 1.5 MiB 前缀）基础上增加的轻量级、冷启动持久化扩展（完整 C 源码见 [`uboot/src/`](../uboot/src/)，逐字节差异见 [`uboot/DIFF.json`](../uboot/DIFF.json)）：

| 特性 | 说明 |
| --- | --- |
| **冷启动持久化** | 扩展模块固化在 B 槽 U-Boot 前缀空闲块中，每次断电重启由原厂 U-Boot 自动校验 SHA256 后加载至堆内存，无需每次串口注入 |
| **内建 DHCP + ARP + TFTP 服务端** | 在 U-Boot 控制台手动执行 `netdebug ramrescue` 即可拉起救援服务：路由器侧固定 IP `192.168.77.1/24`，通过 DHCP 自动给直连电脑分配 `192.168.77.2/24`，直接接收客户端 TFTP PUT 上传的 FIT 镜像（实测上传 7.85 MiB 约 7.16 秒） |
| **零侵入与故障自愈** | 正常开机流程不触碰网卡、不启动救援服务；若扩展自身哈希校验失败，无感回退原厂默认启动循环 |
| **多重安全门禁** | 强制要求：① `rampeer` 客户端 MAC 白名单匹配；② 客户端必须经本服务 DHCP 完成 DORA 获取租约；③ `ramsha` 64 位 SHA256 强校验；④ `ramguard=15` 操作者确认；⑤ 传输完成后校验 FIT 格式并要求手动执行原厂 `bootm start 0x90000000` 核验后再显式启动 |
| **CRC32 兼容原厂校验头** | 整块 1.5 MiB 修改前后 CRC32 **同为 `c605f32e`**，刷入后原厂 B 槽校验头无需重算即可原样恢复提交 |
| **随时卸载** | 在 U-Boot 会话中执行 `netdebug uninstall` 即可当次卸载扩展、恢复原厂 `netdebug` 命令 |

---

## 二、文件校验信息

| 文件 / 区块 | 物理偏移 | 长度 | CRC32 | SHA256 |
| --- | --- | --- | --- | --- |
| 原厂 B 前缀（刷前基准） | `0x5800000` | `0x180000` (1.5 MiB) | `c605f32e` | `a6292edd018c8fb21cd70b13c6376caa2870ccb82257ce9e1e7e42c847c5c133` |
| **增强版 B 前缀（整文件）** | `0x5800000` | `0x180000` (1.5 MiB) | `c605f32e` | `103359735caa8fb63e5c3bf74d6de402116c9baf70685fdb836a7467d47d6e69` |
| 变更块 #1（入口跳板） | `0x5800000` | `0x20000` (128 KiB) | `3b4e1f53` | `dfd9062436708204498bb203d92e6ef0ffe956e22fe7147ee0d07e50b8d1f9c0` |
| 变更块 #2（引导加载器） | `0x58e0000` | `0x20000` (128 KiB) | `9704261e` | `152c0ed80ff142d87e023d6fd82cd4491d9b2793bc2412e54e542b1062574b67` |
| 变更块 #3（救援模块 + CRC 补偿） | `0x5960000` | `0x20000` (128 KiB) | `3ca1023a` | `baca0b3b9d4f9e320eac21bc5d9ea9a53064eb2a06150a04c233b74486815789` |

---

## 三、刷入增强版 U-Boot 的完整步骤（Header-Last 原子事务）

> 刷机前请先按 [`FLASHING-GUIDE.md`](FLASHING-GUIDE.md) 接好串口（**Pin1 黄 VCC 悬空不接**，橙 TXD / 绿 RXD / 蓝 GND，波特率 `115200 8N1`），网线连接电脑与路由器 **LAN2** 口，电脑静态 IP 设为 `192.168.5.126/24` 并启动 TFTP 服务，将 `UBOOT-B-PREFIX-QUALIFIED.bin` 放入 TFTP 根目录。

### 步骤 1：进入 U-Boot 并核对原厂版本与当前 B 前缀

1. 路由器上电，串口出现 `*** Press 1 means entering boot mode***` 时立刻按 `1`；
2. 出现 `Please:` 时输入控制台口令 **`5cE080@fyBD`** 并回车，进入 `=> `；
3. 检查坏块、核对当前 B 前缀 CRC32 并记录 A 槽保护区 CRC32：

```text
nand bad
nand read 0x80000000 0x5800000 0x180000
crc32 0x80000000 0x180000
# 必须看到 ==> c605f32e！若不是，立刻停止操作！

# 记录 A 槽保护区 CRC32（确保刷写全程绝对不碰 A 槽）
nand read 0x80000000 0x800000 0x2800000
crc32 0x80000000 0x2800000
nand read 0x80000000 0x3000000 0x2800000
crc32 0x80000000 0x2800000
```

> ⚠️ **强烈建议备份**：如尚未在 OpenWrt/原厂系统下备份过原厂 B 槽前 1.5 MiB（先通过 `grep '"kernel2"' /proc/mtd` 确认设备号：V5R12+ DTB 为 `mtd5ro`，V5R10/V5R11 为 `mtd6ro`，再执行 `dd if=/dev/mtd5ro of=/tmp/orig-b-prefix.bin bs=131072 count=12`）与原厂 A 槽，请先备份留档后再刷写！

### 步骤 2：将当前 B 校验头暂存到 RAM，并通过 TFTP 加载增强版 U-Boot 前缀

```text
# 1) 将当前正常的 B 槽校验头 (128 KiB) 读入 RAM 0x87000000 备份，并记录其 CRC32
nand read 0x87000000 0x93e0000 0x20000
crc32 0x87000000 0x20000

# 2) 配置 TFTP 并下载增强版 1.5 MiB U-Boot 前缀到 RAM 0x88000000
setenv ipaddr 192.168.5.1
setenv serverip 192.168.5.126
setenv tftpblocksize 1024
tftpboot 0x88000000 UBOOT-B-PREFIX-QUALIFIED.bin

# 3) 核对下载字节数必须为 1572864 (0x180000)，并核对整块与 3 个变更块的 CRC32
crc32 0x88000000 0x180000
# 期望: c605f32e
crc32 0x88000000 0x20000
# 期望: 3b4e1f53
crc32 0x880e0000 0x20000
# 期望: 9704261e
crc32 0x88160000 0x20000
# 期望: 3ca1023a
```

**核验要求**：上述 4 个 CRC32 必须 **100% 全部匹配**，否则严禁继续写入 NAND！

### 步骤 3：按 Header-Last 顺序原子写入 B 槽 U-Boot 前缀

推荐**仅擦写发生变化的 3 个 128 KiB 擦除块**（风险最小、速度最快，完全不动其余 9 个原厂块）：

```text
# 1) 先擦除 B 槽校验头（原子保护：中途若断电会自动回退原厂 A 槽）
nand erase 0x93e0000 0x20000

# 2) 擦写变更块 #1 (0x5800000, 128 KiB) 并回读校验
nand erase 0x5800000 0x20000
nand write 0x88000000 0x5800000 0x20000
nand read 0x80000000 0x5800000 0x20000
crc32 0x80000000 0x20000
# 必须输出: 3b4e1f53

# 3) 擦写变更块 #2 (0x58e0000, 128 KiB) 并回读校验
nand erase 0x58e0000 0x20000
nand write 0x880e0000 0x58e0000 0x20000
nand read 0x80000000 0x58e0000 0x20000
crc32 0x80000000 0x20000
# 必须输出: 9704261e

# 4) 擦写变更块 #3 (0x5960000, 128 KiB) 并回读校验
nand erase 0x5960000 0x20000
nand write 0x88160000 0x5960000 0x20000
nand read 0x80000000 0x5960000 0x20000
crc32 0x80000000 0x20000
# 必须输出: 3ca1023a

# 5) 整块回读 1.5 MiB 验证总 CRC32 仍为 c605f32e
nand read 0x80000000 0x5800000 0x180000
crc32 0x80000000 0x180000
# 必须输出: c605f32e

# 6) 再次核验 RAM 0x87000000 备份的 B 校验头 CRC32 与步骤 2 一致后，写回并回读核验（原子提交！）
crc32 0x87000000 0x20000
nand write 0x87000000 0x93e0000 0x20000
nand read 0x80000000 0x93e0000 0x20000
crc32 0x80000000 0x20000
```

### 步骤 4：断电冷启动验收

拔掉路由器电源线等待 8~10 秒后重新上电：
- 若不按任何键：路由器照常从 B 槽启动你的 ImmortalWrt 系统（**正常开机行为与原厂完全一致**）；
- 若在 `*** Press 1 means entering boot mode***` 按 `1` 并输入口令 `5cE080@fyBD` 进入 `=> `：增强版 DHCP/ARP/TFTP 模块已自动常驻就绪，可随时调用 `netdebug ramrescue`。

---

## 四、如何使用增强版 U-Boot 的 DHCP + TFTP RAM 救援功能

适用场景：需要将测试/救援用 FIT 镜像（如只读 RAM 启动内核，最大 `64 MiB`）快速通过网线上传到路由器内存 `0x90000000` 并校验启动，而无需写入闪存。

### 1. 准备直连网络环境（重要！）
- 拔除路由器 WAN 及其他无关网线，**仅用一根网线直连电脑有线网卡与路由器 LAN2 口**（避免局域网其他 DHCP 服务器干扰）；
- 将电脑该有线网卡设为 **自动获取 IP 地址（DHCP）**；
- 查出电脑该有线网卡的物理 MAC 地址（例如 `aa:bb:cc:dd:ee:ff`）；
- 在电脑上计算待上传 FIT 镜像的 64 位小写 SHA256（例如用 `certutil -hashfile your.fit SHA256` 或 `sha256sum your.fit`）。

### 2. 在 U-Boot 控制台配置安全参数并启动救援服务

在 `=> ` 提示符下依次执行（**不要执行 `saveenv`**，仅在当前会话生效）：

```text
setenv rampeer aa:bb:cc:dd:ee:ff
setenv ramsha <替换为待上传FIT文件的64位小写SHA256>
setenv ramguard 15
netdebug ramrescue
```

服务就绪后串口将打印：

```text
RAM DHCP/ARP/TFTP active; Ctrl-C exits.
```

> 服务默认等待 `600 秒`（10 分钟），随时可按 `Ctrl-C` 退出恢复控制台。

### 3. 电脑端获取 DHCP 地址并通过 TFTP PUT 上传

1. **触发电脑有线网卡 DHCP 获取地址**：
   - Windows：`ipconfig /renew "以太网"`（替换为你的有线网卡名），确认获取到 **`192.168.77.2/24`**（网关/服务端为 `192.168.77.1`）；
   - Linux：`sudo dhclient <eth_iface>`，确认获取到 `192.168.77.2/24`。
2. **使用 TFTP 客户端以二进制模式上传（远程文件名必须为 `kernel.itb`！）**：
   - **Windows 原生 TFTP 客户端**（需在“启用或关闭 Windows 功能”中勾选“TFTP 客户端”）：
     ```cmd
     tftp -i 192.168.77.1 PUT your-ram-image.fit kernel.itb
     ```
   - **Linux (`atftp` 或 `curl`)**：
     ```bash
     atftp --put -l your-ram-image.fit -r kernel.itb 192.168.77.1
     # 或：
     curl -T your-ram-image.fit tftp://192.168.77.1/kernel.itb
     ```

### 4. 在 U-Boot 串口核验并手动启动

上传结束后（7~8 MiB 约 7 秒），U-Boot 会自动关闭网卡、恢复原厂代码并计算 RAM SHA256 与 FIT 格式：

```text
RAM SHA256=<64位哈希>
RAM SHA256/FORMAT OK; native bootm start verification required before explicit boot.
=>
```

确认输出 `RAM SHA256/FORMAT OK` 后，先用原厂 `bootm start` 校验 FIT 内核/ramdisk/DTB 全部子镜像哈希，全部 `OK` 后再显式启动：

```text
bootm start 0x90000000
# 核对 kernel / ramdisk / fdt 三项 Hash 检查均显示 OK
bootm 0x90000000
```

> 若输出 `RAM IMAGE REJECTED; do not boot.` 或 `bootm start` 有任何哈希报错，**严禁执行 `bootm`**，请检查文件 SHA256 或重新上传！

---

## 五、常见错误码与注意事项

| 现象 / 返回码 | 原因与处理方式 |
| --- | --- |
| `netdebug ramrescue` 立刻返回 `-40` / `-41` / `-42` | 未正确设置 `ramguard=15`、64 位十六进制 `ramsha` 或 17 字符 MAC `rampeer` |
| 客户端 TFTP 报 `Access violation` / 超时 | ① 电脑未通过本服务 DHCP 获取 `192.168.77.2`（不可手动配静态 IP 跳过 DHCP）；② 客户端网卡 MAC 与 `rampeer` 不一致；③ 远程文件名未写 `kernel.itb` 或未加 `-i`（octet 二进制模式）；④ Windows 防火墙拦截了 UDP 69 或随机回包端口 |
| 返回 `-13` (`RAM IMAGE REJECTED`) | 上传到 RAM 的镜像 SHA256 与 `ramsha` 不符，或不是合法的 FIT (`0xD00DFEED`) 格式，请勿启动 |
| 返回 `-4` / `-110` | 操作者按下 `Ctrl-C` 主动中止，或超过 600 秒未完成传输 |
| 需要临时退出扩展 | 在 U-Boot 中运行 `netdebug uninstall` 即可恢复当前会话的原厂 `netdebug` |
| 需要永久回滚为原厂 U-Boot B 前缀 | 使用同一套 Header-Last 流程，将你刷前备份的 `orig-b-prefix.bin`（或通过 `DIFF.json` 反向还原的原厂 3 个块）写回 `0x5800000` / `0x58e0000` / `0x5960000` 并恢复校验头即可；或直接擦除 `0x93e0000` 回退原厂 A 系统 |
