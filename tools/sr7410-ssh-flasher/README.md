# 中兴 SR7410 (BE7200 Pro+) 免拆机 SSH 刷机工具

面向 **中兴问天 BE7200 Pro+（`ZTE SR7410`，原厂版本 `V1.0.0.6B3.8000`）** 的 Windows 独立免拆机 SSH 刷机软件（`dist\SR7410-SSH-Flasher.exe`）。

## 核心特性

1. **内置静态 ARM64 MTD 刷写器（49 KiB，零路由器依赖）**：
   - 使用 `zig cc -target aarch64-linux-musl -static` 编译，打包在 EXE 内，连接后自动下发至 `/tmp/sr7410_flash/sr7410_flash_b`；
   - 不依赖路由器上是否存在 `sftp-server`、`flash_erase`、`nandwrite` 或任何动态库；
   - 文件上传与分区备份均采用纯 SSH 通道流式传输 + SHA256/MD5 校验。
2. **A 槽原厂只读保护 + B 槽 Header-Last 原子事务**：
   - 代码级严禁打开 `/dev/mtd0..` `/dev/mtd6` 写权限；
   - 6 重刷前硬门禁：确认 `uid=0` & `aarch64`、`/proc/mtd` 为原厂 `mtd6=kernel1 / mtd7=kernel2` 80MiB 布局、当前运行在 **A 槽**（`0x00800000`）、B 槽 U-Boot 前缀 CRC32 = `c605f32e`、`mtd7` 零坏块、`/tmp` 剩余内存充裕；
   - 严格顺序：**先擦旧 B 头** → 擦写并回读校验内核 → 擦写并回读校验 RootFS → 可选擦空 Overlay → 复检 B 前缀零漂移 → 自动递增 `dwVersionSerialNumber`（确保 `B > A`）并重算校验头 CRC32 → 原子提交新 B 头并回读校验（失败立即擦除 B 头确保安全回退原厂 A 槽）。
3. **自动识别本项目固件 + 数学级交叉校验**：
   - 启动自动扫描 `final-release/` 目录，智能匹配 `V5R14` / `V5R13` 三件套（包括跨版本复用同一 `#2258` 内核）及 `80MiB` 整槽 `.raw` 镜像；
   - 刷前自动校验 Header 魔数（`ZXSLC SR7410`）、内外层 CRC32（`@0xa4` / `@0x1fc`）、Kernel 载荷 CRC32（`@0x3c`）以及 RootFS 全区补 `0xFF` CRC32（`@0x48`）。
4. **双系统闭环支持**：
   - 连接 **原厂 A 槽** SSH：支持完整刷入 B 槽、仅更新 RootFS、仅写回 B 槽校验头（秒回已有 B 槽 ImmortalWrt）、干跑预演（Dry-Run）与只读关键分区流式备份；
   - 连接 **ImmortalWrt B 槽** SSH：自动识别并禁用原地覆盖 B 槽，提供一键 `sr7410-switch-stock --confirm` 安全切回原厂 A 槽及只读分区备份。

## 目录结构

- `dist/SR7410-SSH-Flasher.exe` — 独立 Windows 可执行文件（双击即用）
- `native/sr7410_flash_b.c` — 原生 ARM64 SPI-NAND 原子刷写器源码
- `assets/sr7410_flash_b` — 编译好的静态 ARM64 ELF 二进制
- `firmware_engine.py` — 固件自动扫描、80MiB 切片与 CRC32/SHA256 交叉校验引擎
- `ssh_flasher.py` — Paramiko SSH 管理器、无 SFTP 流式传输与刷写编排器
- `app_gui.py` / `main.py` — CustomTkinter 桌面图形界面与入口
- `tests/test_engine.py` — 自动化固件解析、切片与序号重算验证脚本
- `build.ps1` — 一键重新编译与打包脚本
