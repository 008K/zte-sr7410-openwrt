# 中兴 SR7410（BE7200 Pro+）刷机、初始配置与救砖完整教程

> 💡 **免拆机推荐**：如果你的原厂系统已开启 SSH（开启方式可参考 [OwnDing/zte-sr7410](https://github.com/OwnDing/zte-sr7410) 或其他开源教程），**无需拆机、无需 TTL 串口**，直接使用本仓库图形化工具 `SR7410-SSH-Flasher.exe` 刷入即可！详见图文教程：**[docs/SSH-FLASHER-GUIDE.md](SSH-FLASHER-GUIDE.md)**。

> ⚠️ **刷机前必读安全红线**
> 0. **原厂版本适用范围**：本教程及分区地址、U-Boot 控制台口令**仅基于中兴 SR7410 原厂系统版本 `V1.0.0.6B3.8000`**（`hardVersion/bootVersion: V1.0.0`，`U-Boot 2021.01 (May 27 2025 - 22:22:05 +0800)`）实机验证；**其他原厂系统版本均未测试**，切勿在未核对分区布局与 U-Boot 行为的情况下直接照搬刷写！
> 1. **绝对禁止擦写原厂 A 槽** `[0x800000, 0x5800000)` 以及引导/校准区 `[0x0, 0x800000)`（`bootloader`、`tags`、`wifi`、`usercfg`、`defcfg`）！本方案采用 **A 槽保留原厂系统 + B 槽运行 ImmortalWrt** 的双系统架构，保留 A 槽即保留天然防变砖底牌。
> 2. **绝对禁止把 80MiB 整槽镜像或分区镜像当作普通 OpenWrt `sysupgrade.bin` 在网页里直接刷入**！
> 3. **串口接线严禁连接 VCC 电源脚**！只需接 `GND`、`TX`、`RX` 三根线，避免反灌烧毁主控或影响冷启动复位。
> 4. 刷写前请先备份设备原厂分区（尤其是 `tags`、`wifi` 校准数据和原厂 A 槽），**本仓库不含个人校准数据与私有密钥，不同机器的 MAC/无线校准请务必使用本机数据**。

---

## 一、刷机前准备

### 1.1 硬件准备
- **路由器**：中兴问天 BE7200 Pro+（型号标识 `ZTE SR7410`，SoC `ZX279133`，`vid=6-SR7410`，1GB DDR4，256MB SPI-NAND；已测原厂系统版本 **`V1.0.0.6B3.8000`**，其他原厂版本未测试）。
- **USB 转 TTL 串口模块**（推荐支持 1.8V / 3.3V 电平的 CP2102 / FT232RL / CH343 模块，**切勿接 VCC**）。
- **网线 1 根**：连接电脑有线网卡与路由器的 **LAN2 口**（机身丝印 1G LAN 口，U-Boot 下网络稳定；也可按实际 TFTP 联通口调整）。

### 1.2 软件准备
- **串口终端**：MobaXterm / PuTTY / Tera Term / `minicom`（波特率 `115200`，数据位 `8`，无校验 `N`，停止位 `1`，**关闭硬件/软件流控**）。
- **TFTP 服务器**：Windows 推荐 **Tftpd64**，Linux 可使用 `tftpd-hpa` / `dnsmasq --enable-tftp`。
  - 电脑有线网卡手动配置静态 IP：
    - IP 地址：`192.168.5.126`
    - 子网掩码：`255.255.255.0`
    - 网关：留空
  - 关闭 Windows 防火墙或放行 UDP `69` 端口与 Tftpd64 进程。

### 1.3 准备待刷写的 B 槽固件文件
将编译/打包得到的 B 槽三个分区文件放入 TFTP 根目录（并提前计算好各自的 CRC32 值用于 U-Boot 核验）：
1. `B-kernel-2258-V5R13.bin`（最大 `0x520000` = 5,373,952 字节，内含加密 FIT 内核 + V5R13 DTB）
2. `B-root-2258-V5R13.bin`（`0x20000` 对齐的 SquashFS 只读根文件系统，≤ `0x3540000`）
3. `B-header-LAST-2258-V5R13.bin`（固定 `0x20000` = 131,072 字节，含内核与 RootFS CRC32 校验头）

> 提示：可用 Python 快速计算本地文件 CRC32 与对齐长度：
> ```bash
> python3 -c "import zlib,pathlib,sys; b=pathlib.Path(sys.argv[1]).read_bytes(); print(f'len=0x{len(b):x} ({len(b)}) crc32={zlib.crc32(b)&0xffffffff:08x}')" B-root-2258-V5R13.bin
> ```

---

## 二、SPI-NAND 分区布局总览（256 MiB，擦除块 128 KiB = `0x20000`）

| 分区 | 物理起始地址 | 大小 | 说明 | 刷机策略 |
| --- | --- | --- | --- | --- |
| `mtd0` bootloader | `0x0000000` | `0x100000` (1 MiB) | 一级引导 | **只读，严禁修改** |
| `mtd1` tags | `0x0100000` | `0x100000` (1 MiB) | MAC/SN/环境标签 | **只读，严禁修改** |
| `mtd2` wifi | `0x0200000` | `0x200000` (2 MiB) | 射频校准数据 | **只读，严禁修改** |
| `mtd3` oem_cfg | `0x0400000` | `0x400000` (4 MiB) | 原厂配置区（合并原 `usercfg` + `defcfg`） | **只读，严禁修改** |
| `mtd4` kernel1 (A 槽) | `0x0800000` | `0x5000000` (80 MiB) | **原厂 A 系统** | **只读锁死，救砖底牌，严禁修改** |
| `mtd5` kernel2 (B 槽镜像区) | `0x5800000` | `0x3be0000` (59.875 MiB) | B 槽只读容器（含以下 3 段，动态解析 `mtd8` rootfs） | 内核级只读，仅在 U-Boot 下按子偏移刷写 |
| └─ B 槽引导前缀 | `0x5800000` | `0x0180000` (1.5 MiB) | 原厂 B 槽 U-Boot 前缀 | **保留原样，严禁修改** |
| └─ **B 槽内核 (FIT)** | `0x5980000` | `0x0520000` (5.125 MiB) | ImmortalWrt `#2258` 内核 + DTB | **U-Boot 写入此区** |
| └─ **B 槽 RootFS** | `0x5ea0000` | `0x3540000` (53.25 MiB) | SquashFS 只读根文件系统 | **U-Boot 写入此区** |
| `mtd6` **b_header** | `0x93e0000` | `0x0020000` (128 KiB) | B 槽启动校验头 | **U-Boot 先擦后写；系统内可写以支持一键切回原厂** |
| `mtd7` rootfs_data | `0x9400000` | `0x1400000` (20 MiB) | OpenWrt 持久化 Overlay | 首次全新刷机可清空，后续升级保留 |

---

## 三、详细刷机步骤（U-Boot 原子化 Header-Last 流程）

### 步骤 1：连接串口并进入 U-Boot 命令行

1. 断开路由器电源，按下图主板 TTL 针脚顺序连接串口线（**Pin 1 为 VCC，实际连接 USB-TTL 时切勿接 VCC，保持悬空！**）：

   | 针脚 | 实拍线色 | 主板信号 | 接 USB-TTL 模块 |
   | --- | --- | --- | --- |
   | **Pin 1** | 黄色 | `VCC` | **不接（悬空！）** |
   | **Pin 2** | 橙色 | `TXD` | 接模块 `RXD` |
   | **Pin 3** | 绿色 | `RXD` | 接模块 `TXD` |
   | **Pin 4** | 蓝色 | `GND` | 接模块 `GND` |

   ![SR7410 主板 TTL 接线顺序（黄:VCC / 橙:TXD / 绿:RXD / 蓝:GND，pin1 是 VCC）](images/05-ttl-pinout.jpg)
2. 打开串口终端（`115200 8N1`，无流控）。
3. 路由器上电，观察串口输出：当屏幕出现以下提示时，**立刻按下键盘数字键 `1`**：
   ```text
   *** Press 1 means entering boot mode***
   ```
4. 若 U-Boot 提示 `Please:`，请输入控制台口令 **`5cE080@fyBD`** 并回车；校验通过后即可进入 U-Boot 提示符 `=> `。

### 步骤 2：检查坏块并记录原厂保护区 CRC32

在 `=> ` 提示符下执行，记录输出结果（用于提交前核对确保未误触任何受保护区域）：

```text
nand bad
nand read 0x80000000 0x5800000 0x180000
crc32 0x80000000 0x180000
nand read 0x80000000 0x800000 0x2800000
crc32 0x80000000 0x2800000
nand read 0x80000000 0x3000000 0x2800000
crc32 0x80000000 0x2800000
```

> ⚠️ 如果 `nand bad` 显示 B 槽写入范围内存在坏块，请先评估跳过策略，切勿盲目继续。

### 步骤 3：配置 TFTP 并将镜像下载至 RAM 校验

确保电脑 TFTP 服务器已启动且网线已连接路由器与电脑：

```text
setenv ipaddr 192.168.5.1
setenv serverip 192.168.5.126
setenv tftpblocksize 1024

# 下载 B 槽校验头到 RAM 0x87000000 并校验 CRC32
tftpboot 0x87000000 B-header-LAST-2258-V5R13.bin
crc32 0x87000000 0x20000

# 下载 B 槽内核到 RAM 0x87100000 并校验 CRC32
tftpboot 0x87100000 B-kernel-2258-V5R13.bin
crc32 0x87100000 0x520000

# 下载 B 槽 RootFS 到 RAM 0x89000000 并校验 CRC32（将 0x2920000 替换为你的实际对齐长度）
tftpboot 0x89000000 B-root-2258-V5R13.bin
crc32 0x89000000 0x2920000
```

**核验要求**：三条 `tftpboot` 的 `Bytes transferred` 与 `crc32` 必须与电脑本地文件 **100% 一致**；如有任何不一致，重新 `tftpboot`，严禁继续写入 NAND！

### 步骤 4：按 Header-Last 顺序原子刷写 NAND

```text
# 1) 先擦除旧校验头（原子保护：此时中途断电会自动回退原厂 A 槽）
nand erase 0x93e0000 0x20000

# 2) 擦除并写入内核，随后回读校验 CRC32
nand erase 0x5980000 0x520000
nand write 0x87100000 0x5980000 0x520000
nand read 0x80000000 0x5980000 0x520000
crc32 0x80000000 0x520000

# 3) 擦除并写入 RootFS，随后回读校验 CRC32（长度与本地对齐长度一致）
nand erase 0x5ea0000 0x3540000
nand write 0x89000000 0x5ea0000 0x2920000
nand read 0x80000000 0x5ea0000 0x2920000
crc32 0x80000000 0x2920000

# 4) 仅首次全新刷入且需要清空旧配置时执行（升级请跳过此句以保留配置！）：
# nand erase 0x9400000 0x1400000

# 5) 提交前再次抽检 B 槽 U-Boot 前缀与 A 槽 CRC32（应与步骤 2 完全一致）
nand read 0x80000000 0x5800000 0x180000
crc32 0x80000000 0x180000

# 6) 确认以上全部 CRC32 匹配后，最后写入校验头并回读核验（原子提交！）
nand write 0x87000000 0x93e0000 0x20000
nand read 0x80000000 0x93e0000 0x20000
crc32 0x80000000 0x20000
```

### 步骤 5：断电冷启动与验收

1. **务必先拔掉串口线（TX/RX）**，然后拔掉路由器电源线等待 **8~10 秒**，再重新插电完成完整冷启动（确保双 PCIe Wi-Fi 7 芯片彻底掉电复位）。
2. 等待约 45~60 秒，前面板指示灯由开机闪烁转为常亮白灯（WAN 联网正常）或进入系统。
3. 将电脑网线插到路由器任意 **LAN 口（LAN1 2.5G / LAN2~LAN4 1G）**，电脑改为自动获取 IP（DHCP），应分配到 `192.168.5.100 ~ 192.168.5.199` 网段。
4. 浏览器打开 `http://192.168.5.1`（或 `http://sr7410.lan`），输入默认账号密码登录。

---

## 四、首次登录后的验收命令（SSH）

登录 SSH（`ssh root@192.168.5.1`）后可执行以下命令快速确认系统状态：

```bash
# 1. 检查内核版本、A 槽只读保护与一键切回原厂就绪状态
uname -a
for d in /sys/class/mtd/mtd[0-8]; do echo "$(basename $d) $(cat $d/name) $(cat $d/flags)"; done
# V5R12+/V5R13 中仅 mtd6 (b_header) 与 mtd7 (rootfs_data) 含可写位 0x400，原厂 A 槽 mtd4 (kernel1) 必须只读
/usr/sbin/sr7410-switch-stock --check
ubus call luci.sr7410-system status

# 2. 检查物理网口与 NPU 动态 WAN 口状态
cat /sys/devices/platform/soc/19000000.ethernet/wan_ports
cat /sys/kernel/debug/zx279133-flow-ports

# 3. 检查双频 Wi-Fi 7 是否双卡在线
iwinfo

# 4. 检查 LuCI 硬件概览接口（含温度、双频、NPU 卸载状态）
ubus call luci.sr7410-hw status

# 5. 检查网络流表卸载状态
nft list flowtables
```

---

## 五、仅升级 RootFS（已刷入 Kernel `#2258` 时）

若路由器已在 B 槽运行 `#2258` 内核：
- **从 V5R10 / V5R11 升级到 V5R12+ / V5R13**：因新增了 `b_header` 分区，**必须同时更新内核 FIT（步骤 4.2，内含新版 DTB）与 RootFS（步骤 4.3）**，但**无需擦除 `mtd7` (`0x9400000`)**，用户配置可完整保留；
- **同 DTB 版本的仅 RootFS 升级**（如 V5R8→V5R10 或 V5R12→V5R13 仅用户态更新）：**无需重新擦写内核**（跳过步骤 4.2），也**无需擦除 `mtd7` (`0x9400000`)**；
- 只需在 U-Boot 中执行：`擦校验头 → 擦写新 RootFS 并回读校验 → 写新校验头并回读校验`；
- 升级重启后若旧 overlay 存在被新 `/rom` 修复覆盖的文件（如 `/bin/genwancfg`、`/usr/share/rpcd/ucode/sr7410_hw`），删除 `/overlay/.owrt/upper` 中对应旧文件并重启服务即可生效：
  ```bash
  rm -f /overlay/.owrt/upper/bin/genwancfg /overlay/.owrt/upper/usr/share/rpcd/ucode/sr7410_hw
  /etc/init.d/rpcd restart
  ```

---

> 💡 **进阶工具**：如需为原厂 U-Boot 增加 **DHCP / ARP / TFTP RAM 救援启动** 功能（支持通过 `netdebug ramrescue` 高速上传并检验 RAM FIT 镜像），请参阅专门手册：[docs/UBOOT-TFTP-GUIDE.md](UBOOT-TFTP-GUIDE.md)。

## 六、回滚与救砖（一键回到原厂 A 系统）

因为原厂 A 槽 `[0x800000, 0x5800000)` 全程只读保护未被改动，切回原厂系统仅需擦除 B 槽末尾 128 KiB 校验头（`b_header`, `0x93e0000`），重启后 Bootloader 将**自动引导原厂 A 系统**：

- **方法 A（推荐，V5R12+/V5R13 免拆机/免串口一键切回）**：
  1. **LuCI 网页操作**：登录 ImmortalWrt 后台，进入 **系统 → 切回原厂系统**，确认状态显示 `就绪（b_header 128 KiB 可写）`，点击 **切回原厂 A 系统** 并二次确认，等待约 60 秒即可自动重启回原厂系统。

     ![LuCI 切回原厂 A 系统页面](images/06-switch-stock-luci.png)
  2. **SSH 命令行操作**：
     ```bash
     # 只读状态体检（不写入闪存）
     sr7410-switch-stock --check

     # 交互式切回（需手动输入 STOCK 确认）
     sr7410-switch-stock
     # 或非交互直接执行：
     # sr7410-switch-stock --confirm
     ```
  > 💡 **切回原厂后如何再次切回 ImmortalWrt？** B 槽内核与 RootFS 依然完整保留在闪存中，只需通过串口进入 U-Boot 将对应的 128 KiB `B-header-LAST-*.bin` 写回 `0x93e0000`（`tftpboot` + `nand write 0x87000000 0x93e0000 0x20000` + `crc32` 核验后重启）即可恢复 B 槽启动。

- **方法 B（串口 U-Boot 强制切回原厂系统）**：当无法进入系统时，串口进入 U-Boot `=> ` 后，仅擦除 B 槽校验头即可：
  ```text
  nand erase 0x93e0000 0x20000
  reset
  ```
  重启后 Bootloader 检测到 B 槽校验头无效，将**自动引导原厂 A 系统**，路由器恢复原厂固件！

- **方法 C（清空 OpenWrt 用户配置恢复出厂）**：进入 U-Boot 擦除 `mtd7`：
  ```text
  nand erase 0x9400000 0x1400000
  reset
  ```
  或在 SSH 中执行 `firstboot -y && reboot`。
