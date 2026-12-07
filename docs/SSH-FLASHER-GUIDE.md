# 中兴 SR7410（BE7200 Pro+）免拆机 SSH 图文刷机教程（V5R15 / Kernel #2258）

> 本教程面向 **已开启原厂系统 SSH** 的用户，使用本仓库提供的 Windows 图形化工具 **`SR7410-SSH-Flasher.exe`**，**无需拆机、无需焊 TTL 串口、无需路由器安装 SFTP/nandwrite**，即可安全将最新最终优化版 **ImmortalWrt 25.12.1（Kernel `#2258` / RootFS `V5R15`）** 原子化刷入路由器 B 槽，并永久保留原厂 A 槽作为防变砖底牌。

![SR7410 免拆机 SSH 原子刷机全流程](images/13-ssh-flasher-flow.png)

---

## ⚠️ 刷机前必读安全红线

1. **原厂版本适用范围**：本工具及分区偏移**仅基于原厂系统版本 `V1.0.0.6B3.8000`**（`hardVersion/bootVersion: V1.0.0`，原厂 U-Boot `2021.01`）实机验证通过。**其他原厂版本未测试**，软件会在连接时自动核对分区表与 B 槽前缀 CRC32（`c605f32e`），若不匹配将**强制锁定并中止写入**，防止误刷变砖。
2. **A 槽永久只读保护**：内置静态 ARM64 刷写器代码级**严禁写入 `/dev/mtd0` ~ `/dev/mtd6`**（包含 `bootloader`、`tags`、`wifi` 射频校准与原厂 A 槽 `[0x800000, 0x5800000)`），全程只操作 B 槽 `/dev/mtd7`（`kernel2`）。
3. **绝对禁止在原厂网页后台或普通 OpenWrt `sysupgrade` 中直接上传本固件！**
4. **刷写完成后必须拔电源冷启动 8~10 秒**，确保双 PCIe Wi-Fi 7 芯片彻底掉电复位。

---

## 第一步：在原厂系统开启 SSH（免拆机前置条件）

本仓库不提供原厂提权/开 SSH 脚本。**如何免拆机在原厂系统开启 Root SSH，请参考以下开源项目与社区教程：**

- 推荐参考开源项目：**[OwnDing/zte-sr7410](https://github.com/OwnDing/zte-sr7410)**
- 或参考其他中兴 SR7410 / BE7200 Pro+ 开源开启原厂 SSH 教程。

完成开启后，请确认满足以下条件：
1. 电脑网线连接到路由器任意 **LAN 口**；
2. 可以通过 `root` 账号 SSH 登录到原厂路由器（原厂默认管理 IP 通常为 `192.168.5.1` 或 `192.168.1.1`，以本机实际网关为准）；
3. 建议在原厂后台确认系统版本为 **`V1.0.0.6B3.8000`**。

---

## 第二步：下载最新固件与免拆机刷机工具（GitHub Releases）

前往本仓库 **[Releases · v5r15-2258](https://github.com/OYang66/zte-sr7410-openwrt/releases/tag/v5r15-2258)** 下载：

| 推荐度 | 文件名 | 大小 | 说明 |
| :---: | --- | ---: | --- |
| ⭐⭐⭐ **强烈推荐** | [`SR7410-ImmortalWrt-25.12.1-Kernel2258-V5R15-Public.zip`](https://github.com/OYang66/zte-sr7410-openwrt/releases/download/v5r15-2258/SR7410-ImmortalWrt-25.12.1-Kernel2258-V5R15-Public.zip) | 69.6 MiB | **一站式懒人整合包**：含 `SR7410-SSH-Flasher.exe` + `V5R15` 固件三件套 + 校验清单 + 文本说明，解压即用 |
| 按需单下 | [`SR7410-SSH-Flasher.exe`](https://github.com/OYang66/zte-sr7410-openwrt/releases/download/v5r15-2258/SR7410-SSH-Flasher.exe) | 23.7 MiB | 独立 Windows 图形化 SSH 刷机软件（无需安装 Python，内置 49 KiB 静态 ARM64 MTD 刷写器） |
| 按需单下 | [`B-kernel-2258-V5R15.bin`](https://github.com/OYang66/zte-sr7410-openwrt/releases/download/v5r15-2258/B-kernel-2258-V5R15.bin) | 5.12 MiB | Kernel `#2258` + V5R13/V5R15 DTB（A 槽只读 + `b_header` 可写） |
| 按需单下 | [`B-root-2258-V5R15.bin`](https://github.com/OYang66/zte-sr7410-openwrt/releases/download/v5r15-2258/B-root-2258-V5R15.bin) | 41.12 MiB | V5R15 公开脱敏版 SquashFS 只读根文件系统（128 KiB 对齐） |
| 按需单下 | [`B-header-LAST-2258-V5R15.bin`](https://github.com/OYang66/zte-sr7410-openwrt/releases/download/v5r15-2258/B-header-LAST-2258-V5R15.bin) | 128 KiB | B 槽原子提交校验头（`Serial=4`，`PrefixCRC=c605f32e`） |
| 进阶/TTL | [`B-FINAL-2258-V5R15.raw`](https://github.com/OYang66/zte-sr7410-openwrt/releases/download/v5r15-2258/B-FINAL-2258-V5R15.raw) | 80.0 MiB | 完整 80 MiB 公开 B 槽镜像（含增强 U-Boot 前缀 + 全空 `0xFF` 20 MiB Overlay） |

> 💡 **解压提示**：下载整合包 `SR7410-ImmortalWrt-25.12.1-Kernel2258-V5R15-Public.zip` 后，请**完整解压到纯英文/无特殊符号目录**（例如 `D:\SR7410-V5R15\`），保持 `SR7410-SSH-Flasher.exe` 与 `final-release\` 文件夹在同一级目录。

---

## 第三步：启动刷机工具并连接路由器（自动 6 重安全体检）

双击运行 **`SR7410-SSH-Flasher.exe`**（首次运行 Windows Defender 扫描可能需要等待几秒）：

![SR7410 SSH Flasher 主界面](images/10-ssh-flasher-main.png)

1. **右侧固件区已自动就绪**：软件启动后会自动扫描同级 `final-release\` 目录，选中 **`2258-V5R15`**，并自动完成本地数学交叉校验（右上角显示绿色 **`✓ 数学交叉校验 PASS`**）。
2. **左侧 ① SSH 路由器连接**：
   - 填写路由器 **IP 地址**（点击快捷按钮 `192.168.5.1` 或 `192.168.1.1`，也可手动输入实际 IP）；
   - 端口默认 `22`，用户默认 `root`；
   - 选择 **密码**（输入你的原厂 SSH 密码）或 **私钥**（浏览选择私钥文件）；
   - 点击蓝色按钮 **「连接并安全体检」**。
3. **观察左侧 ② 设备安全体检状态**：软件会自动向路由器 `/tmp` 下发内置静态 ARM64 探针（不写闪存）并完成 **6 项硬门禁检测**：
   - ✅ **识别系统**：确认 `uid=0`、`aarch64` 及原厂版本 `V1.0.0.6B3.8000`
   - ✅ **当前运行槽**：解析 `/proc/zte/verinfo/versionstates` 确认当前处于 **原厂 A 槽**（`0x00800000`）
   - ✅ **MTD7 布局**：确认 `mtd6=kernel1 (80MiB)` 且 `mtd7=kernel2 (80MiB / 128KiB 擦除块)`
   - ✅ **B 槽前缀**：确认 B 槽前 1.5 MiB U-Boot 前缀 CRC32 为 **`c605f32e`**（同时兼容原厂前缀与本仓库增强 U-Boot 前缀）
   - ✅ **坏块扫描**：`MEMGETBADBLOCK` 扫描确认 `mtd7` **`0 坏块`**
   - ✅ **`/tmp` 空间**：确认可用内存空间 `>= 80 MiB`

> 🔎 **如果你的路由器当前处于以下两种特殊状态，软件会自动保护拦截并给出引导：**
> - **当前运行在 ImmortalWrt B 槽**：因内核将 `mtd5 (kernel2)` 锁为只读，严禁原地覆盖。此时请直接点击左侧 **③ 安全工具箱 → 「一键切回原厂 A 槽」**，等待约 60 秒重启进入原厂 A 系统后，再重新 SSH 连接即可无损升级到 `V5R15`！
> - **当前运行在原厂 B 槽**：禁止原地擦写 `/dev/mtd7`，请点击左侧 **「原厂切回 A 槽 (fw_flashing switch)」** 并重启进入 A 槽后再刷写。

你也可以随时切换到 **「SPI-NAND 分区图与安全护栏」** 标签页，直观核对 256 MiB 物理分区保护策略与路由器实时 `/proc/mtd` 输出：

![SPI-NAND 256MiB 分区映射与安全护栏](images/11-ssh-flasher-nand-map.png)

---

## 第四步：确认刷写模式与安全选项

回到 **「固件选择与刷写」** 主标签页，在 **「3. 刷写模式与安全策略」** 中按需勾选：

1. **刷写模式**：
   - 🔘 **完整刷入 B 槽（Kernel + RootFS + Header · 推荐）**：首次从原厂安装，或跨内核版本升级时必选。
   - 🔘 **仅更新 RootFS + Header**：仅当你之前已经刷过 Kernel `#2258`，且想加快升级速度时可选（软件会自动校验闪存里现存内核 CRC32 是否匹配）。
   - 🔘 **仅写回 B 槽校验头**：如果你之前刷好过 ImmortalWrt，临时切回原厂 A 槽后想**秒回 ImmortalWrt**（不重刷 48 MiB 且保留全部配置），选此模式只需 2 秒写回 128 KiB 校验头！
2. **安全选项**：
   - ☑ **刷前自动备份 `tags / wifi` 校准与原 B 槽头到本地**（强烈保持勾选！软件会自动流式备份到软件同级 `backups\` 目录并生成 `BACKUP-MANIFEST.json`，每台机器的 MAC 与射频校准数据独一无二，请妥善保存）。
   - ☑ **清空 B 槽持久化 Overlay (20MiB)**：**首次全新刷机务必勾选**；若是已安装过本仓库 V5R12/V5R13/V5R14 升级到 V5R15 且希望保留配置，可取消勾选。
   - ☐ **干跑预演模式 (Dry-Run)**：**首次使用强烈建议先勾选跑一遍！** 它会完整执行本地校验、分区备份、固件上传校验及 6 重硬件门禁检查，但**绝不擦写任何闪存块**。看到 `干跑预演全部通过` 后，再取消勾选执行正式刷写。

---

## 第五步：二次确认并执行 Header-Last 原子刷写

全部体检通过后，底部绿色大按钮 **「开始安全刷入 B 槽（Header-Last 原子事务）」** 自动亮起。点击后会弹出二次安全确认框：

![刷写前二次安全确认弹窗](images/12-ssh-flasher-confirm.png)

核对弹窗中的目标 IP、固件版本（`2258-V5R15`）、校验和及版本号自动递增信息（软件自动读取 A 槽序号并确保新 B 槽 `dwVersionSerialNumber > A`，保证重启后 U-Boot 优先引导 B 槽），点击 **「我已核对，开始安全刷写」**。

软件内置的静态 ARM64 刷写器将严格按以下 **防变砖原子顺序** 执行，并通过 6 阶段进度条实时反馈：

1. **擦除旧 B 槽校验头**（`+0x3be0000`, 128 KiB）—— 从此刻起若中途意外断电，Bootloader 会自动安全回退原厂 A 槽；
2. **擦写并回读校验内核**（`+0x180000`, 5.125 MiB）—— 逐块写完立即回读计算 CRC32；
3. **擦写并回读校验 RootFS**（`+0x6a0000`, 全区擦除 53.25 MiB，写入 41.12 MiB）—— 写完立即回读校验；
4. **擦空 Overlay**（`+0x3c00000`, 20 MiB，若勾选）；
5. **复检 B 槽 U-Boot 前缀零漂移**（`+0x0`, 1.5 MiB CRC32 仍为 `c605f32e`）；
6. **原子提交适配后的新 B 槽校验头**（`+0x3be0000`, 128 KiB）并回读核验——若提交校验失败将自动擦除校验头确保回退原厂 A 槽。

整个过程通常耗时 **约 40 ~ 90 秒**，请保持路由器通电与网线连接稳定。

---

## 第六步：断电冷启动与首次登录验收

看到弹窗提示 **「✅ B 槽原子刷写与全段回读校验全部 PASS！」** 后：

1. **必须执行断电冷启动**：直接**拔掉路由器电源线，静置等待 8 ~ 10 秒后再重新插电**！（不要只用软 `reboot`，彻底掉电才能保证双 PCIe Wi-Fi 7 芯片完全复位）。
2. 等待约 **45 ~ 60 秒**，前面板指示灯由开机闪烁转为常亮白灯（或联网后常亮白灯）。
3. 将电脑网线接路由器任意 **LAN 口（LAN1 2.5G / LAN2~LAN4 1G）** 并设为自动获取 IP（DHCP），电脑将分配到 `192.168.5.100 ~ 192.168.5.199`。
4. 浏览器打开 **`http://192.168.5.1`**（或 `http://sr7410.lan`），使用默认凭据登录：

| 项目 | 默认值 | 安全建议 |
| --- | --- | --- |
| **管理地址** | `http://192.168.5.1` / `http://sr7410.lan` | LAN 网段 `192.168.5.0/24` |
| **用户名** | `root` | Web (LuCI) 与 SSH 通用 |
| **默认密码** | `Sr7410#Owrt2026` | **首次登录后请立即在「系统 → 管理权」修改！** |
| **默认 5G Wi-Fi** | `SR7410-5G`（密码 `Sr7410#2026`） | 建议首次登录后修改名称与密码 |
| **默认 2.4G Wi-Fi** | `SR7410-2.4G`（密码 `Sr7410#2026`） | 建议首次登录后修改名称与密码 |
| **默认 WAN 口** | 丝印 **2.5G WAN**（`eth0`），默认 DHCP | 宽带拨号请在「网络 → 接口 → WAN」改为 PPPoE |

进入后台后，可在「状态 → 概览」直观查看 ZX279133 芯片温度、双频 Wi-Fi 7 及 **NPU 硬件流表卸载** 状态：

![系统概览与硬件芯片及NPU加速状态](images/01-overview-hw-npu.png)

---

## 第七步：免拆机双系统双向切换（随时回原厂）

由于原厂 A 槽全程只读未被修改，你可以随时在 **ImmortalWrt ↔ 原厂系统** 之间无损来回切换：

- **ImmortalWrt → 切回原厂 A 系统**：
  - **方法 1（网页一键）**：进入 LuCI **系统 → 切回原厂系统**，点击切回并二次确认，约 60 秒后自动回到原厂系统；
  - **方法 2（本工具一键）**：用 `SR7410-SSH-Flasher.exe` 连接 ImmortalWrt，点击左侧 **「一键切回原厂 A 槽」**；
  - **方法 3（SSH 命令）**：执行 `sr7410-switch-stock --confirm`。

![LuCI 网页一键切回原厂 A 系统](images/06-switch-stock-luci.png)

- **原厂 A 系统 → 再次秒回 ImmortalWrt**：
  - B 槽内核、RootFS 与你的 Overlay 配置均完整保留在闪存中！只要原厂系统有 SSH，打开 `SR7410-SSH-Flasher.exe` 选择 **「仅写回 B 槽校验头」**，2 秒即可恢复 B 槽启动，断电冷启即回到原样 ImmortalWrt！

---

## 常见问题排查（FAQ）

1. **提示「设备 `/proc/mtd` 不符合原厂 `V1.0.0.6B3.8000` 布局」或「B 槽前缀 CRC32 不匹配」？**
   - 说明你的原厂固件版本不是已验证的 `V1.0.0.6B3.8000`，工具已主动触发保护拦截。请先核对原厂版本，切勿强刷。
2. **提示「当前运行在 ImmortalWrt B 槽，不可原地覆盖」？**
   - 这是正常的防变砖保护。请点击左侧「一键切回原厂 A 槽」，进入原厂后再重新 SSH 连接刷写新版。
3. **刷完忘记拔电源、只执行了 `reboot` 导致某频段 Wi-Fi 没起来？**
   - 直接拔掉路由器电源线等待 **10 秒** 再通电完成冷启动即可恢复。
4. **需要通过 TTL 串口 + U-Boot TFTP 刷机或救砖？**
   - 请参阅传统串口手册：[docs/FLASHING-GUIDE.md](FLASHING-GUIDE.md)。

---

## V5R15 公开版校验清单（SHA256）

| 文件名 | 大小 | SHA256 |
| --- | ---: | --- |
| `SR7410-ImmortalWrt-25.12.1-Kernel2258-V5R15-Public.zip` | 73,010,103 B | `3bec2fb1d8fb9a62ca17c51435775779c53dc2a3c9e37684cace511fe9abc60d` |
| `SR7410-SSH-Flasher.exe` | 24,869,075 B | `88d6b67a32b10f177df7e86a7fef69f28f9c85ea14b7d3d6b2e45d19f68bd937` |
| `B-kernel-2258-V5R15.bin` | 5,373,952 B | `efec6d83c197eacb8d7e8c45de5ef76149c31a8d5187463368d3f588c29e07c2` |
| `B-root-2258-V5R15.bin` | 43,122,688 B | `b5c6fbce2dd14ed94a7a55151a9742c5d5af5ba18d72845c6d6486ddc1431e69` |
| `B-header-LAST-2258-V5R15.bin` | 131,072 B | `b92ae86f1ec2f67b753de56dfa911d76b705c8e14230192febfedb62f08ea333` |
| `B-FINAL-2258-V5R15.raw` | 83,886,080 B | `38fe10e60b5db387ce8e2ee69cb45d7a210d1205d2641e11274c57603e7f13ce` |
