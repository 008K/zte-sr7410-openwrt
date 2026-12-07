"""
SR7410 SSH Flasher - Modern CustomTkinter Desktop GUI.
"""

from __future__ import annotations

import os
import subprocess
import sys
import queue
import threading
from datetime import datetime
from pathlib import Path
from tkinter import filedialog, messagebox
from typing import Optional

import customtkinter as ctk

from firmware_engine import (
    EXPECTED_PREFIX_CRC32,
    KNOWN_PREFIX_SHA256,
    FirmwareBundle,
    ValidationReport,
    discover_firmware_bundles,
    find_default_release_dir,
    validate_bundle,
)
from ssh_flasher import (
    DeviceProbeResult,
    FlashOptions,
    FlashResult,
    SR7410SSHClient,
)

FONT_FAMILY = "Microsoft YaHei UI"
FONT_MONO = "Consolas"

COLOR_PRIMARY = "#2563EB"
COLOR_PRIMARY_HOVER = "#1D4ED8"
COLOR_SUCCESS = "#10B981"
COLOR_SUCCESS_HOVER = "#059669"
COLOR_WARN = "#F59E0B"
COLOR_WARN_HOVER = "#D97706"
COLOR_DANGER = "#EF4444"
COLOR_DANGER_HOVER = "#DC2626"
COLOR_MUTED = "#94A3B8"


def get_app_base_dir() -> Path:
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent
    return Path(__file__).resolve().parent


def get_asset_path(rel: str) -> Optional[Path]:
    cands = []
    if getattr(sys, "frozen", False) and hasattr(sys, "_MEIPASS"):
        cands.append(Path(sys._MEIPASS) / "assets" / rel)
    cands.append(Path(__file__).resolve().parent / "assets" / rel)
    for p in cands:
        if p.is_file():
            return p
    return None


def find_default_ssh_key() -> str:
    cands = [
        Path.home() / ".ssh" / "sr7410_ed25519_np",
        Path(r"C:\db\zhongxingluyou\tools\sr7410_key"),
        get_app_base_dir() / "tools" / "sr7410_key",
    ]
    for p in cands:
        if p.is_file():
            return str(p)
    return ""


class ConfirmFlashDialog(ctk.CTkToplevel):
    """Explicit two-step safety confirmation dialog before writing any NAND block."""

    def __init__(self, parent: ctk.CTk, summary_lines: list[tuple[str, str]], dry_run: bool):
        super().__init__(parent)
        self.confirmed = False
        self.title("安全刷写二次确认" if not dry_run else "干跑预演确认")
        self.geometry("600x470")
        self.resizable(False, False)
        self.transient(parent)
        self.grab_set()

        header_bg = COLOR_WARN if dry_run else COLOR_PRIMARY
        banner = ctk.CTkFrame(self, fg_color=header_bg, corner_radius=0, height=58)
        banner.pack(fill="x")
        banner.pack_propagate(False)
        ctk.CTkLabel(
            banner,
            text="🧪 干跑预演模式（仅上传与门禁检测，不修改闪存）" if dry_run else "⚡ 即将执行 B 槽 Header-Last 原子刷写",
            font=(FONT_FAMILY, 15, "bold"),
            text_color="white",
        ).pack(side="left", padx=18)

        body = ctk.CTkFrame(self, fg_color="transparent")
        body.pack(fill="both", expand=True, padx=20, pady=14)

        info_box = ctk.CTkFrame(body, corner_radius=10)
        info_box.pack(fill="x", pady=(0, 12))
        for k, v in summary_lines:
            row = ctk.CTkFrame(info_box, fg_color="transparent")
            row.pack(fill="x", padx=12, pady=3)
            ctk.CTkLabel(row, text=k, font=(FONT_FAMILY, 12, "bold"), width=120, anchor="w").pack(side="left")
            ctk.CTkLabel(row, text=v, font=(FONT_MONO, 11), anchor="w", wraplength=410, justify="left").pack(
                side="left", fill="x", expand=True
            )

        guard = ctk.CTkFrame(body, corner_radius=10, border_width=1, border_color=COLOR_SUCCESS)
        guard.pack(fill="x", pady=(0, 14))
        ctk.CTkLabel(
            guard,
            text=(
                "安全护栏声明：\n"
                "• 原厂 A 槽 [0x800000, 0x5800000) 及 bootloader/tags/wifi 全程只读，绝不写入；\n"
                "• 刷写全程严格执行「先擦旧 B 头 → 写内核/RootFS → 全段回读校验 → 最后写新 B 头」；\n"
                "• 中途即使意外断电，Bootloader 也会自动安全回退启动原厂 A 系统；\n"
                "• 刷写期间请保持网线连接与路由器供电稳定，完成后需手动断电 8~10 秒冷启动。"
            ),
            font=(FONT_FAMILY, 11),
            justify="left",
            anchor="w",
        ).pack(fill="x", padx=12, pady=10)

        btn_row = ctk.CTkFrame(body, fg_color="transparent")
        btn_row.pack(fill="x", side="bottom")
        ctk.CTkButton(
            btn_row,
            text="取消",
            width=120,
            height=38,
            fg_color="gray40",
            hover_color="gray30",
            font=(FONT_FAMILY, 13),
            command=self._cancel,
        ).pack(side="left")

        ctk.CTkButton(
            btn_row,
            text="确认开始预演" if dry_run else "我已核对，开始安全刷写",
            height=38,
            fg_color=COLOR_WARN if dry_run else COLOR_SUCCESS,
            hover_color=COLOR_WARN_HOVER if dry_run else COLOR_SUCCESS_HOVER,
            font=(FONT_FAMILY, 13, "bold"),
            command=self._ok,
        ).pack(side="right", fill="x", expand=True, padx=(12, 0))

        self.update_idletasks()
        px = parent.winfo_rootx() + (parent.winfo_width() - self.winfo_width()) // 2
        py = parent.winfo_rooty() + (parent.winfo_height() - self.winfo_height()) // 2
        self.geometry(f"+{max(0, px)}+{max(0, py)}")

    def _ok(self) -> None:
        self.confirmed = True
        self.destroy()

    def _cancel(self) -> None:
        self.confirmed = False
        self.destroy()


class ColdBootDialog(ctk.CTkToplevel):
    """Post-flash cold-boot reminder & next steps."""

    def __init__(self, parent: ctk.CTk, result: FlashResult):
        super().__init__(parent)
        self.title("刷写完成 — 请执行断电冷启动" if not result.dry_run else "干跑预演通过")
        self.geometry("560x380")
        self.resizable(False, False)
        self.transient(parent)
        self.grab_set()

        banner = ctk.CTkFrame(self, fg_color=COLOR_SUCCESS, corner_radius=0, height=58)
        banner.pack(fill="x")
        banner.pack_propagate(False)
        ctk.CTkLabel(
            banner,
            text="✅ B 槽原子刷写与全段回读校验全部 PASS！" if not result.dry_run else "✅ 干跑预演全部门禁通过（未写入闪存）",
            font=(FONT_FAMILY, 15, "bold"),
            text_color="white",
        ).pack(side="left", padx=18)

        body = ctk.CTkFrame(self, fg_color="transparent")
        body.pack(fill="both", expand=True, padx=20, pady=16)

        if result.dry_run:
            guide = (
                f"预演耗时: {result.elapsed_sec:.1f} 秒\n\n"
                "所有安全门禁（Active=A 槽、mtd7 80MiB 几何、U-Boot 前缀 CRC32=c605f32e、\n"
                "零坏块扫描、固件文件上传及 CRC32/SHA256 交叉校验）均已全部通过。\n\n"
                "如需正式刷入，请取消勾选「干跑预演模式」后再次点击开始刷写。"
            )
        else:
            guide = (
                f"刷写总耗时: {result.elapsed_sec:.1f} 秒（原厂 A 槽完好保留）\n\n"
                "接下来的冷启动验收步骤：\n"
                "1. 请直接【拔掉路由器电源线】，静置等待 8 ~ 10 秒后再重新插电\n"
                "   （必须彻底断电冷启动，确保双 PCIe Wi-Fi 7 芯片完全复位，勿仅用软重启）；\n"
                "2. 等待约 45 ~ 60 秒进入 ImmortalWrt 系统，网线接入任意 LAN 口自动获取 IP；\n"
                "3. 浏览器打开 http://192.168.5.1 （或 http://sr7410.lan）即可进入管理后台；\n"
                "4. 如需随时回退原厂系统，在 LuCI「系统 → 切回原厂系统」一键切回即可。"
            )
        if result.backup_dir:
            guide += f"\n\n本地分区备份目录:\n{result.backup_dir}"

        ctk.CTkLabel(body, text=guide, font=(FONT_FAMILY, 12), justify="left", anchor="nw", wraplength=510).pack(
            fill="both", expand=True
        )

        ctk.CTkButton(
            body, text="我知道了", width=160, height=38, fg_color=COLOR_PRIMARY, hover_color=COLOR_PRIMARY_HOVER,
            font=(FONT_FAMILY, 13, "bold"), command=self.destroy
        ).pack(side="bottom", anchor="e", pady=(10, 0))

        self.update_idletasks()
        px = parent.winfo_rootx() + (parent.winfo_width() - self.winfo_width()) // 2
        py = parent.winfo_rooty() + (parent.winfo_height() - self.winfo_height()) // 2
        self.geometry(f"+{max(0, px)}+{max(0, py)}")


class SR7410FlasherApp(ctk.CTk):
    def __init__(self):
        super().__init__()
        ctk.set_appearance_mode("dark")
        ctk.set_default_color_theme("blue")

        self.title("中兴 SR7410 (BE7200 Pro+) 免拆机 SSH 刷机工具 v1.0")
        self.geometry("1280x840")
        self.minsize(1140, 760)

        ico = get_asset_path("app.ico")
        if ico:
            try:
                self.iconbitmap(str(ico))
            except Exception:
                pass

        self.ssh = SR7410SSHClient(log_cb=self._threadsafe_log)
        self.probe_res: Optional[DeviceProbeResult] = None
        self.discovered_bundles: list[FirmwareBundle] = []
        self.current_bundle: Optional[FirmwareBundle] = None
        self.current_validation: Optional[ValidationReport] = None
        self.busy: bool = False
        self.backup_root: Path = get_app_base_dir() / "backups"
        self._last_backup_dir: Optional[Path] = None
        self._ui_queue: "queue.Queue" = queue.Queue()
        self._closing: bool = False

        # UI state variables
        self.var_host = ctk.StringVar(value="192.168.5.1")
        self.var_port = ctk.StringVar(value="22")
        self.var_user = ctk.StringVar(value="root")
        self.var_pass = ctk.StringVar(value="")
        self.var_auth_mode = ctk.StringVar(value="密码")
        self.var_key_path = ctk.StringVar(value=find_default_ssh_key())
        self.var_show_pass = ctk.BooleanVar(value=False)

        self.var_fw_source = ctk.StringVar(value="自动识别目录")
        self.var_release_dir = ctk.StringVar(value="")
        self.var_selected_bundle = ctk.StringVar(value="")
        self.var_raw_file = ctk.StringVar(value="")
        self.var_manual_k = ctk.StringVar(value="")
        self.var_manual_r = ctk.StringVar(value="")
        self.var_manual_h = ctk.StringVar(value="")

        self.var_flash_mode = ctk.StringVar(value="full")
        self.var_backup = ctk.BooleanVar(value=True)
        self.var_erase_overlay = ctk.BooleanVar(value=True)
        self.var_dry_run = ctk.BooleanVar(value=False)

        self._build_ui()
        self._init_default_firmware_dir()
        self.protocol("WM_DELETE_WINDOW", self._on_close)
        self.after(30, self._drain_ui_queue)

    # ------------------------------------------------------------------
    # UI Construction
    # ------------------------------------------------------------------
    def _build_ui(self) -> None:
        self.grid_columnconfigure(1, weight=1)
        self.grid_rowconfigure(1, weight=1)

        # Top header bar
        top = ctk.CTkFrame(self, height=62, corner_radius=0)
        top.grid(row=0, column=0, columnspan=2, sticky="ew")
        top.grid_propagate(False)
        top.grid_columnconfigure(1, weight=1)

        title_wrap = ctk.CTkFrame(top, fg_color="transparent")
        title_wrap.grid(row=0, column=0, padx=18, pady=8, sticky="w")
        ctk.CTkLabel(
            title_wrap,
            text="ZTE SR7410 免拆机 SSH 刷机工具",
            font=(FONT_FAMILY, 17, "bold"),
        ).pack(anchor="w")
        ctk.CTkLabel(
            title_wrap,
            text="BE7200 Pro+ · A 槽原厂只读保护 · B 槽 Header-Last 原子刷写 · 零 TTL / 零 SFTP 依赖",
            font=(FONT_FAMILY, 11),
            text_color=COLOR_MUTED,
        ).pack(anchor="w")

        right_hdr = ctk.CTkFrame(top, fg_color="transparent")
        right_hdr.grid(row=0, column=2, padx=18, pady=10, sticky="e")

        self.lbl_conn_pill = ctk.CTkLabel(
            right_hdr,
            text="● 未连接",
            font=(FONT_FAMILY, 12, "bold"),
            fg_color="#334155",
            text_color="#E2E8F0",
            corner_radius=14,
            padx=12,
            pady=4,
        )
        self.lbl_conn_pill.pack(side="left", padx=(0, 10))

        ctk.CTkButton(
            right_hdr,
            text="安全红线",
            width=82,
            height=30,
            fg_color="transparent",
            border_width=1,
            border_color="#64748B",
            font=(FONT_FAMILY, 12),
            command=self._show_safety_guide,
        ).pack(side="left", padx=(0, 8))

        self.btn_theme = ctk.CTkButton(
            right_hdr,
            text="浅色模式",
            width=82,
            height=30,
            fg_color="transparent",
            border_width=1,
            border_color="#64748B",
            font=(FONT_FAMILY, 12),
            command=self._toggle_theme,
        )
        self.btn_theme.pack(side="left")

        # Left sidebar
        left = ctk.CTkFrame(self, width=356, fg_color="transparent")
        left.grid(row=1, column=0, sticky="nsew", padx=(10, 6), pady=10)
        left.grid_propagate(False)
        left.pack_propagate(False)
        self._build_sidebar(left)

        # Right main workspace (Tabs)
        self.tabs = ctk.CTkTabview(self, corner_radius=12)
        self.tabs.grid(row=1, column=1, sticky="nsew", padx=(6, 10), pady=10)
        tab_flash = self.tabs.add("固件选择与刷写")
        tab_nand = self.tabs.add("SPI-NAND 分区图与安全护栏")
        tab_log = self.tabs.add("实时终端与详细日志")

        self._build_tab_flash(tab_flash)
        self._build_tab_nand(tab_nand)
        self._build_tab_log(tab_log)

    def _build_sidebar(self, parent: ctk.CTkFrame) -> None:
        # Card 1: SSH Connection
        c1 = ctk.CTkFrame(parent, corner_radius=12)
        c1.pack(fill="x", pady=(0, 8))
        ctk.CTkLabel(c1, text="① SSH 路由器连接", font=(FONT_FAMILY, 14, "bold")).pack(
            anchor="w", padx=14, pady=(9, 6)
        )

        r_ip = ctk.CTkFrame(c1, fg_color="transparent")
        r_ip.pack(fill="x", padx=14, pady=3)
        ctk.CTkLabel(r_ip, text="IP 地址", width=58, anchor="w", font=(FONT_FAMILY, 12)).pack(side="left")
        ctk.CTkEntry(r_ip, textvariable=self.var_host, font=(FONT_MONO, 12), height=29).pack(
            side="left", fill="x", expand=True
        )

        r_quick = ctk.CTkFrame(c1, fg_color="transparent")
        r_quick.pack(fill="x", padx=14, pady=(0, 4))
        ctk.CTkLabel(r_quick, text="快捷:", width=58, anchor="w", font=(FONT_FAMILY, 11), text_color=COLOR_MUTED).pack(
            side="left"
        )
        for ip_txt in ("192.168.5.1", "192.168.1.1"):
            ctk.CTkButton(
                r_quick, text=ip_txt, width=90, height=22, font=(FONT_MONO, 10),
                fg_color="#334155", hover_color="#475569",
                command=lambda v=ip_txt: self.var_host.set(v)
            ).pack(side="left", padx=(0, 6))

        r_pu = ctk.CTkFrame(c1, fg_color="transparent")
        r_pu.pack(fill="x", padx=14, pady=3)
        ctk.CTkLabel(r_pu, text="端口", width=58, anchor="w", font=(FONT_FAMILY, 12)).pack(side="left")
        ctk.CTkEntry(r_pu, textvariable=self.var_port, width=64, font=(FONT_MONO, 12), height=32).pack(side="left")
        ctk.CTkLabel(r_pu, text="用户", width=44, anchor="e", font=(FONT_FAMILY, 12)).pack(side="left", padx=(8, 6))
        ctk.CTkEntry(r_pu, textvariable=self.var_user, font=(FONT_MONO, 12), height=32).pack(
            side="left", fill="x", expand=True
        )

        self.seg_auth = ctk.CTkSegmentedButton(
            c1, values=["密码", "私钥"], variable=self.var_auth_mode,
            font=(FONT_FAMILY, 12), command=self._on_auth_mode_change
        )
        self.seg_auth.pack(fill="x", padx=14, pady=(8, 6))

        self.frm_pass = ctk.CTkFrame(c1, fg_color="transparent")
        self.frm_pass.pack(fill="x", padx=14, pady=2)
        ctk.CTkLabel(self.frm_pass, text="密码", width=58, anchor="w", font=(FONT_FAMILY, 12)).pack(side="left")
        self.ent_pass = ctk.CTkEntry(self.frm_pass, textvariable=self.var_pass, show="*", font=(FONT_MONO, 12), height=32)
        self.ent_pass.pack(side="left", fill="x", expand=True)
        ctk.CTkCheckBox(
            self.frm_pass, text="显示", variable=self.var_show_pass, width=48, font=(FONT_FAMILY, 11),
            command=lambda: self.ent_pass.configure(show="" if self.var_show_pass.get() else "*")
        ).pack(side="left", padx=(6, 0))

        self.frm_key = ctk.CTkFrame(c1, fg_color="transparent")
        ctk.CTkLabel(self.frm_key, text="私钥", width=58, anchor="w", font=(FONT_FAMILY, 12)).pack(side="left")
        ctk.CTkEntry(self.frm_key, textvariable=self.var_key_path, font=(FONT_MONO, 11), height=32).pack(
            side="left", fill="x", expand=True
        )
        ctk.CTkButton(
            self.frm_key, text="浏览", width=48, height=32, font=(FONT_FAMILY, 11), command=self._browse_key
        ).pack(side="left", padx=(6, 0))

        r_cbtn = ctk.CTkFrame(c1, fg_color="transparent")
        r_cbtn.pack(fill="x", padx=14, pady=(8, 9))
        self.btn_connect = ctk.CTkButton(
            r_cbtn, text="连接并安全体检", height=33, fg_color=COLOR_PRIMARY, hover_color=COLOR_PRIMARY_HOVER,
            font=(FONT_FAMILY, 13, "bold"), command=self._on_connect_click
        )
        self.btn_connect.pack(side="left", fill="x", expand=True)
        self.btn_reprobe = ctk.CTkButton(
            r_cbtn, text="重检", width=56, height=36, fg_color="#334155", hover_color="#475569",
            font=(FONT_FAMILY, 12), state="disabled", command=self._on_reprobe_click
        )
        self.btn_reprobe.pack(side="left", padx=(8, 0))

        # Card 2: Live Device Health & Safety Gates
        c2 = ctk.CTkFrame(parent, corner_radius=12)
        c2.pack(fill="x", pady=(0, 8))
        ctk.CTkLabel(c2, text="② 设备安全体检状态", font=(FONT_FAMILY, 14, "bold")).pack(
            anchor="w", padx=14, pady=(12, 8)
        )

        self.probe_labels: dict[str, ctk.CTkLabel] = {}
        fields = [
            ("os", "识别系统"),
            ("slot", "当前运行槽"),
            ("mtd7", "MTD7 布局"),
            ("prefix", "B 槽前缀"),
            ("bad", "坏块扫描"),
            ("serial", "A / B 序号"),
            ("tmp", "/tmp 空间"),
        ]
        for key, label_txt in fields:
            row = ctk.CTkFrame(c2, fg_color="transparent")
            row.pack(fill="x", padx=14, pady=0)
            ctk.CTkLabel(row, text=label_txt, width=80, anchor="w", font=(FONT_FAMILY, 11), text_color=COLOR_MUTED).pack(
                side="left"
            )
            val_lbl = ctk.CTkLabel(row, text="—", anchor="w", font=(FONT_MONO, 11), wraplength=235, justify="left")
            val_lbl.pack(side="left", fill="x", expand=True)
            self.probe_labels[key] = val_lbl

        self.lbl_gate_banner = ctk.CTkLabel(
            c2,
            text="请先通过 SSH 连接路由器以执行硬件门禁检测。",
            font=(FONT_FAMILY, 11),
            fg_color="#1E293B",
            text_color="#CBD5E1",
            corner_radius=8,
            wraplength=296,
            justify="left",
            padx=10,
            pady=8,
        )
        self.lbl_gate_banner.pack(fill="x", padx=14, pady=(6, 8))

        # Card 3: Quick Safety Utilities
        c3 = ctk.CTkFrame(parent, corner_radius=12)
        c3.pack(fill="x", pady=(0, 4))
        ctk.CTkLabel(c3, text="③ 安全工具箱", font=(FONT_FAMILY, 14, "bold")).pack(
            anchor="w", padx=14, pady=(8, 5)
        )

        self.btn_backup_now = ctk.CTkButton(
            c3, text="备份关键分区到本地 (tags/wifi/B头)", height=29,
            fg_color="#334155", hover_color="#475569", font=(FONT_FAMILY, 12),
            state="disabled", command=self._on_backup_now
        )
        self.btn_backup_now.pack(fill="x", padx=14, pady=(0, 6))

        self.btn_switch_slot = ctk.CTkButton(
            c3, text="切回原厂 A 槽 (仅 B 槽可用)", height=34,
            fg_color=COLOR_WARN, hover_color=COLOR_WARN_HOVER, text_color="#0F172A",
            font=(FONT_FAMILY, 12, "bold"), state="disabled", command=self._on_switch_slot_click
        )
        self.btn_switch_slot.pack(fill="x", padx=14, pady=(0, 6))

        ctk.CTkButton(
            c3, text="打开本地备份目录", height=28,
            fg_color="transparent", border_width=1, border_color="#475569",
            font=(FONT_FAMILY, 12), command=self._open_backup_dir
        ).pack(fill="x", padx=14, pady=(0, 8))

    def _build_tab_flash(self, parent: ctk.CTkFrame) -> None:
        scroll = ctk.CTkFrame(parent, fg_color="transparent")
        scroll.pack(fill="both", expand=True, padx=4, pady=2)

        # Firmware Source Card
        f_card = ctk.CTkFrame(scroll, corner_radius=12)
        f_card.pack(fill="x", pady=(0, 7))

        hdr_row = ctk.CTkFrame(f_card, fg_color="transparent")
        hdr_row.pack(fill="x", padx=14, pady=(9, 6))
        ctk.CTkLabel(hdr_row, text="1. 选择本项目编译的固件", font=(FONT_FAMILY, 14, "bold")).pack(side="left")
        self.seg_fw_source = ctk.CTkSegmentedButton(
            hdr_row,
            values=["自动识别目录", "80MiB 整槽 (.raw)", "手动选三件套"],
            variable=self.var_fw_source,
            font=(FONT_FAMILY, 12),
            command=self._on_fw_source_change,
        )
        self.seg_fw_source.pack(side="right")

        # Mode A: Directory Auto-discovery
        self.frm_fw_dir = ctk.CTkFrame(f_card, fg_color="transparent")
        self.frm_fw_dir.pack(fill="x", padx=16, pady=(0, 10))

        r_dir = ctk.CTkFrame(self.frm_fw_dir, fg_color="transparent")
        r_dir.pack(fill="x", pady=3)
        ctk.CTkLabel(r_dir, text="固件目录", width=78, anchor="w", font=(FONT_FAMILY, 12)).pack(side="left")
        ctk.CTkEntry(r_dir, textvariable=self.var_release_dir, font=(FONT_MONO, 11), height=32).pack(
            side="left", fill="x", expand=True
        )
        ctk.CTkButton(r_dir, text="浏览", width=62, height=32, font=(FONT_FAMILY, 12), command=self._browse_release_dir).pack(
            side="left", padx=(6, 0)
        )
        ctk.CTkButton(
            r_dir, text="扫描", width=62, height=32, fg_color="#334155", hover_color="#475569",
            font=(FONT_FAMILY, 12), command=self._scan_release_dir
        ).pack(side="left", padx=(6, 0))

        r_ver = ctk.CTkFrame(self.frm_fw_dir, fg_color="transparent")
        r_ver.pack(fill="x", pady=(6, 2))
        ctk.CTkLabel(r_ver, text="选择版本", width=78, anchor="w", font=(FONT_FAMILY, 12)).pack(side="left")
        self.opt_bundle = ctk.CTkOptionMenu(
            r_ver, values=["(请先选择包含固件的目录)"], variable=self.var_selected_bundle,
            font=(FONT_FAMILY, 12), height=34, command=self._on_bundle_selected
        )
        self.opt_bundle.pack(side="left", fill="x", expand=True)

        # Mode B: Single 80MiB .raw
        self.frm_fw_raw = ctk.CTkFrame(f_card, fg_color="transparent")
        r_raw = ctk.CTkFrame(self.frm_fw_raw, fg_color="transparent")
        r_raw.pack(fill="x", pady=4)
        ctk.CTkLabel(r_raw, text="整槽镜像", width=78, anchor="w", font=(FONT_FAMILY, 12)).pack(side="left")
        ctk.CTkEntry(r_raw, textvariable=self.var_raw_file, font=(FONT_MONO, 11), height=32).pack(
            side="left", fill="x", expand=True
        )
        ctk.CTkButton(r_raw, text="选择 .raw", width=90, height=32, font=(FONT_FAMILY, 12), command=self._browse_raw).pack(
            side="left", padx=(6, 0)
        )
        ctk.CTkLabel(
            self.frm_fw_raw,
            text="提示：支持直接选择 B-FINAL-*.raw (80MiB)，刷写时自动安全切片为 Kernel/RootFS/Header，绝不覆盖 B 槽 U-Boot 前缀。",
            font=(FONT_FAMILY, 11), text_color=COLOR_MUTED
        ).pack(anchor="w", pady=(2, 6))

        # Mode C: Manual 3 files
        self.frm_fw_manual = ctk.CTkFrame(f_card, fg_color="transparent")
        for lbl, var, kind in [
            ("Kernel", self.var_manual_k, "kernel"),
            ("RootFS", self.var_manual_r, "root"),
            ("Header", self.var_manual_h, "header"),
        ]:
            rm = ctk.CTkFrame(self.frm_fw_manual, fg_color="transparent")
            rm.pack(fill="x", pady=3)
            ctk.CTkLabel(rm, text=lbl, width=78, anchor="w", font=(FONT_FAMILY, 12)).pack(side="left")
            ctk.CTkEntry(rm, textvariable=var, font=(FONT_MONO, 11), height=30).pack(side="left", fill="x", expand=True)
            ctk.CTkButton(
                rm, text="浏览", width=62, height=30, font=(FONT_FAMILY, 11),
                command=lambda k=kind: self._browse_manual_part(k)
            ).pack(side="left", padx=(6, 0))

        # Verification Summary Card
        v_card = ctk.CTkFrame(scroll, corner_radius=12)
        v_card.pack(fill="x", pady=(0, 7))
        v_hdr = ctk.CTkFrame(v_card, fg_color="transparent")
        v_hdr.pack(fill="x", padx=14, pady=(9, 4))
        ctk.CTkLabel(v_hdr, text="2. 本地固件完整性交叉校验", font=(FONT_FAMILY, 14, "bold")).pack(side="left")
        self.lbl_val_badge = ctk.CTkLabel(
            v_hdr, text="等待选择固件", font=(FONT_FAMILY, 12, "bold"),
            fg_color="#334155", corner_radius=10, padx=10, pady=3
        )
        self.lbl_val_badge.pack(side="right")

        self.val_rows: dict[str, ctk.CTkLabel] = {}
        for k, title in [
            ("header", "校验头 Header"),
            ("kernel", "内核 Kernel"),
            ("rootfs", "根系统 RootFS"),
            ("detail", "匹配详情"),
        ]:
            row = ctk.CTkFrame(v_card, fg_color="transparent")
            row.pack(fill="x", padx=16, pady=2)
            ctk.CTkLabel(row, text=title, width=106, anchor="w", font=(FONT_FAMILY, 11, "bold"), text_color=COLOR_MUTED).pack(
                side="left"
            )
            lbl = ctk.CTkLabel(row, text="—", anchor="w", font=(FONT_MONO, 11), wraplength=660, justify="left")
            lbl.pack(side="left", fill="x", expand=True)
            self.val_rows[k] = lbl
        ctk.CTkFrame(v_card, height=8, fg_color="transparent").pack()

        # Options Card
        o_card = ctk.CTkFrame(scroll, corner_radius=12)
        o_card.pack(fill="x", pady=(0, 7))
        ctk.CTkLabel(o_card, text="3. 刷写模式与安全策略", font=(FONT_FAMILY, 14, "bold")).pack(
            anchor="w", padx=14, pady=(9, 5)
        )

        modes_row = ctk.CTkFrame(o_card, fg_color="transparent")
        modes_row.pack(fill="x", padx=14, pady=(0, 4))
        for val, txt in [
            ("full", "完整刷入 B 槽（Kernel + RootFS + Header · 推荐）"),
            ("rootfs_only", "仅更新 RootFS + Header（保留现存同版本内核）"),
            ("header_only", "仅写回 B 槽校验头（快速重新激活已有 B 槽 ImmortalWrt）"),
        ]:
            ctk.CTkRadioButton(
                modes_row, text=txt, variable=self.var_flash_mode, value=val,
                font=(FONT_FAMILY, 12), command=self._on_flash_mode_change
            ).pack(anchor="w", pady=3)

        chk_row = ctk.CTkFrame(o_card, fg_color="transparent")
        chk_row.pack(fill="x", padx=14, pady=(2, 8))
        ctk.CTkCheckBox(
            chk_row, text="刷前自动备份 tags / wifi 校准与原 B 槽头到本地 (强烈推荐)",
            variable=self.var_backup, font=(FONT_FAMILY, 12)
        ).pack(anchor="w", pady=3)
        self.chk_overlay = ctk.CTkCheckBox(
            chk_row, text="清空 B 槽持久化 Overlay (20MiB，首次全新刷机建议勾选；同系升级保留配置可取消)",
            variable=self.var_erase_overlay, font=(FONT_FAMILY, 12)
        )
        self.chk_overlay.pack(anchor="w", pady=3)
        ctk.CTkCheckBox(
            chk_row, text="干跑预演模式 (Dry-Run：仅上传与全门禁检测，绝不擦写任何闪存块)",
            variable=self.var_dry_run, font=(FONT_FAMILY, 12), text_color=COLOR_WARN,
            command=self._refresh_action_button
        ).pack(anchor="w", pady=3)

        # Progress & Action Card
        p_card = ctk.CTkFrame(scroll, corner_radius=12)
        p_card.pack(fill="x", pady=(0, 2))

        steps_row = ctk.CTkFrame(p_card, fg_color="transparent")
        steps_row.pack(fill="x", padx=14, pady=(10, 8))
        self.step_pills: dict[str, ctk.CTkLabel] = {}
        for skey, sname in [
            ("verify_local", "① 本地校验"),
            ("backup", "② 分区备份"),
            ("upload", "③ 上传核验"),
            ("flash", "④ 擦写闪存"),
            ("commit", "⑤ 提交校验头"),
            ("done", "⑥ 冷启动"),
        ]:
            pill = ctk.CTkLabel(
                steps_row, text=sname, font=(FONT_FAMILY, 11, "bold"),
                fg_color="#1E293B", text_color="#94A3B8", corner_radius=8, padx=10, pady=5
            )
            pill.pack(side="left", expand=True, fill="x", padx=3)
            self.step_pills[skey] = pill

        self.progress_bar = ctk.CTkProgressBar(p_card, height=14, corner_radius=7)
        self.progress_bar.set(0)
        self.progress_bar.pack(fill="x", padx=16, pady=(0, 6))

        self.lbl_progress_text = ctk.CTkLabel(
            p_card, text="就绪：请连接原厂 A 槽 SSH 并选择已通过校验的固件。",
            font=(FONT_FAMILY, 12), text_color=COLOR_MUTED, anchor="w"
        )
        self.lbl_progress_text.pack(fill="x", padx=14, pady=(0, 8))

        self.btn_start_flash = ctk.CTkButton(
            p_card,
            text="开始安全刷入 B 槽",
            height=40,
            fg_color=COLOR_SUCCESS,
            hover_color=COLOR_SUCCESS_HOVER,
            font=(FONT_FAMILY, 15, "bold"),
            state="disabled",
            command=self._on_start_flash_click,
        )
        self.btn_start_flash.pack(fill="x", padx=14, pady=(0, 10))

    def _build_tab_nand(self, parent: ctk.CTkFrame) -> None:
        scroll = ctk.CTkFrame(parent, fg_color="transparent")
        scroll.pack(fill="both", expand=True, padx=4, pady=2)

        ctk.CTkLabel(
            scroll,
            text="ZTE SR7410 256MiB SPI-NAND 双槽物理布局（原厂 V1.0.0.6B3.8000）",
            font=(FONT_FAMILY, 14, "bold"),
        ).pack(anchor="w", padx=6, pady=(4, 8))

        partitions = [
            ("mtd0~mtd5", "0x0000000 - 0x0800000", "8 MiB", "bootloader / tags / wifi / usercfg / defcfg", "🔒 严禁写入 (只读)", "#334155"),
            ("mtd6 (A 槽)", "0x0800000 - 0x5800000", "80 MiB", "原厂 A 槽系统 (kernel1) — 防变砖底牌", "🔒 永久只读保护", "#065F46"),
            ("mtd7 前缀", "0x5800000 - 0x5980000", "1.5 MiB", "B 槽 U-Boot 引导前缀 (CRC32=c605f32e)", "🔒 保留原样不修改", "#334155"),
            ("mtd7 内核", "0x5980000 - 0x5EA0000", "5.125 MiB", "ImmortalWrt #2258 FIT 内核 + DTB (41 块)", "✏ 原子擦写 + 回读校验", "#1E40AF"),
            ("mtd7 根系统", "0x5EA0000 - 0x93E0000", "53.25 MiB", "SquashFS 只读根文件系统 (全擦 426 块)", "✏ 原子擦写 + 回读校验", "#1D4ED8"),
            ("mtd7 校验头", "0x93E0000 - 0x9400000", "128 KiB", "B 槽启动校验头 (Header-Last 原子提交点)", "⚡ 先擦后写 + 自动递增序号", "#B45309"),
            ("mtd7 Overlay", "0x9400000 - 0xA800000", "20 MiB", "OpenWrt JFFS2 持久化用户配置区", "♻ 首次擦空 / 升级可选保留", "#4338CA"),
        ]

        for name, addr, size, desc, policy, color in partitions:
            row = ctk.CTkFrame(scroll, corner_radius=8, fg_color=color)
            row.pack(fill="x", padx=6, pady=3)
            ctk.CTkLabel(row, text=name, width=105, anchor="w", font=(FONT_FAMILY, 12, "bold"), text_color="white").pack(
                side="left", padx=(12, 6), pady=8
            )
            ctk.CTkLabel(row, text=addr, width=165, anchor="w", font=(FONT_MONO, 11), text_color="#E2E8F0").pack(
                side="left", padx=4
            )
            ctk.CTkLabel(row, text=size, width=78, anchor="w", font=(FONT_MONO, 11, "bold"), text_color="#F8FAFC").pack(
                side="left", padx=4
            )
            ctk.CTkLabel(row, text=desc, anchor="w", font=(FONT_FAMILY, 11), text_color="#F1F5F9").pack(
                side="left", fill="x", expand=True, padx=4
            )
            ctk.CTkLabel(row, text=policy, width=175, anchor="e", font=(FONT_FAMILY, 11, "bold"), text_color="#FEF08A").pack(
                side="right", padx=12
            )

        ctk.CTkLabel(
            scroll, text="实时设备 /proc/mtd 与 /proc/zte/verinfo/versionstates 输出", font=(FONT_FAMILY, 13, "bold")
        ).pack(anchor="w", padx=6, pady=(14, 6))
        self.txt_live_mtd = ctk.CTkTextbox(scroll, height=220, font=(FONT_MONO, 11))
        self.txt_live_mtd.pack(fill="both", expand=True, padx=6, pady=(0, 6))
        self.txt_live_mtd.insert("1.0", "（连接路由器后自动显示实时分区与版本状态信息）")
        self.txt_live_mtd.configure(state="disabled")

    def _build_tab_log(self, parent: ctk.CTkFrame) -> None:
        bar = ctk.CTkFrame(parent, fg_color="transparent")
        bar.pack(fill="x", pady=(0, 8))

        for txt, cmd_str in [
            ("查看 /proc/mtd", "cat /proc/mtd"),
            ("查看 versionstates", "cat /proc/zte/verinfo/versionstates 2>/dev/null || echo '非原厂系统无此节点'"),
            ("查看内存/空间", "free -m 2>/dev/null; df -h /tmp"),
            ("ImmortalWrt 体检", "uname -a; /usr/sbin/sr7410-switch-stock --check 2>&1; iwinfo 2>/dev/null | head -n 12"),
        ]:
            ctk.CTkButton(
                bar, text=txt, height=30, fg_color="#334155", hover_color="#475569",
                font=(FONT_FAMILY, 11), command=lambda c=cmd_str: self._run_quick_diag(c)
            ).pack(side="left", padx=(0, 6))

        ctk.CTkButton(
            bar, text="导出日志", width=80, height=30, fg_color=COLOR_PRIMARY, hover_color=COLOR_PRIMARY_HOVER,
            font=(FONT_FAMILY, 11), command=self._export_log
        ).pack(side="right")
        ctk.CTkButton(
            bar, text="清空", width=60, height=30, fg_color="gray35", hover_color="gray25",
            font=(FONT_FAMILY, 11), command=self._clear_log
        ).pack(side="right", padx=(0, 6))

        self.txt_log = ctk.CTkTextbox(parent, font=(FONT_MONO, 11), wrap="word")
        self.txt_log.pack(fill="both", expand=True)
        self.txt_log.tag_config("INFO", foreground="#CBD5E1")
        self.txt_log.tag_config("PASS", foreground="#34D399")
        self.txt_log.tag_config("WARN", foreground="#FBBF24")
        self.txt_log.tag_config("ERROR", foreground="#F87171")
        self.txt_log.tag_config("CMD", foreground="#60A5FA")
        self.txt_log.configure(state="disabled")

    # ------------------------------------------------------------------
    # Logging & Helpers
    # ------------------------------------------------------------------
    def _ui_call(self, fn) -> None:
        if not self._closing:
            self._ui_queue.put(fn)

    def _drain_ui_queue(self) -> None:
        if self._closing:
            return
        try:
            while True:
                fn = self._ui_queue.get_nowait()
                try:
                    fn()
                except Exception:
                    pass
        except queue.Empty:
            pass
        if not self._closing:
            self.after(30, self._drain_ui_queue)

    def _threadsafe_log(self, level: str, msg: str) -> None:
        self._ui_call(lambda: self._append_log(level, msg))

    def _append_log(self, level: str, msg: str) -> None:
        ts = datetime.now().strftime("%H:%M:%S")
        tag = level if level in ("INFO", "PASS", "WARN", "ERROR", "CMD") else "INFO"
        self.txt_log.configure(state="normal")
        self.txt_log.insert("end", f"[{ts}] [{tag:<5}] {msg}\n", tag)
        self.txt_log.see("end")
        self.txt_log.configure(state="disabled")

    def _clear_log(self) -> None:
        self.txt_log.configure(state="normal")
        self.txt_log.delete("1.0", "end")
        self.txt_log.configure(state="disabled")

    def _export_log(self) -> None:
        p = filedialog.asksaveasfilename(
            title="导出日志",
            defaultextension=".log",
            initialfile=f"sr7410_flash_{datetime.now().strftime('%Y%m%d_%H%M%S')}.log",
            filetypes=[("Log files", "*.log"), ("Text files", "*.txt")],
        )
        if p:
            Path(p).write_text(self.txt_log.get("1.0", "end"), encoding="utf-8")
            self._append_log("PASS", f"日志已导出到: {p}")

    def _toggle_theme(self) -> None:
        cur = ctk.get_appearance_mode().lower()
        if cur == "dark":
            ctk.set_appearance_mode("light")
            self.btn_theme.configure(text="深色模式")
        else:
            ctk.set_appearance_mode("dark")
            self.btn_theme.configure(text="浅色模式")

    def _show_safety_guide(self) -> None:
        messagebox.showinfo(
            "SR7410 免拆机刷机安全红线",
            "1. 本工具仅针对中兴 SR7410 (BE7200 Pro+) 原厂版本 V1.0.0.6B3.8000 双槽布局设计；\n"
            "2. 原厂 A 槽 [0x800000, 0x5800000) 及 bootloader/tags/wifi 全程只读保护，绝不修改；\n"
            "3. 刷写全程内置 ARM64 静态 MTD 写入器执行 Header-Last 原子事务：\n"
            "   先擦 B 校验头 → 写内核/RootFS → 全段回读校验 → 自动适配版本号 → 提交 B 校验头；\n"
            "4. 若当前处于 ImmortalWrt B 槽，请先点击左侧「切回原厂 A 槽」，进入原厂后再刷写；\n"
            "5. 刷入成功后务必拔掉电源线等待 8~10 秒冷启动，确保双 PCIe Wi-Fi 7 射频彻底复位。",
        )

    def _on_auth_mode_change(self, val: str) -> None:
        if val == "密码":
            self.frm_key.pack_forget()
            self.frm_pass.pack(fill="x", padx=14, pady=2, after=self.seg_auth)
        else:
            self.frm_pass.pack_forget()
            self.frm_key.pack(fill="x", padx=14, pady=2, after=self.seg_auth)

    def _browse_key(self) -> None:
        p = filedialog.askopenfilename(title="选择 SSH 私钥文件")
        if p:
            self.var_key_path.set(p)

    def _open_backup_dir(self) -> None:
        target = self._last_backup_dir or self.backup_root
        target.mkdir(parents=True, exist_ok=True)
        os.startfile(str(target))

    # ------------------------------------------------------------------
    # Firmware Discovery & Validation
    # ------------------------------------------------------------------
    def _init_default_firmware_dir(self) -> None:
        d = find_default_release_dir(get_app_base_dir())
        if d:
            self.var_release_dir.set(str(d))
            self._scan_release_dir()
            self._append_log("INFO", f"已自动定位本项目固件输出目录: {d}")
        else:
            self._append_log("INFO", "未自动检测到 final-release 目录，请手动浏览选择固件目录或 .raw 镜像。")

    def _on_fw_source_change(self, val: str) -> None:
        self.frm_fw_dir.pack_forget()
        self.frm_fw_raw.pack_forget()
        self.frm_fw_manual.pack_forget()
        if val == "自动识别目录":
            self.frm_fw_dir.pack(fill="x", padx=16, pady=(0, 10))
            self._on_bundle_selected(self.var_selected_bundle.get())
        elif val == "80MiB 整槽 (.raw)":
            self.frm_fw_raw.pack(fill="x", padx=16, pady=(0, 10))
            self._build_raw_bundle_and_validate()
        else:
            self.frm_fw_manual.pack(fill="x", padx=16, pady=(0, 10))
            self._build_manual_bundle_and_validate()

    def _browse_release_dir(self) -> None:
        d = filedialog.askdirectory(title="选择本项目固件目录 (如 final-release)")
        if d:
            self.var_release_dir.set(d)
            self._scan_release_dir()

    def _scan_release_dir(self) -> None:
        d = Path(self.var_release_dir.get().strip())
        bundles = discover_firmware_bundles(d)
        self.discovered_bundles = bundles
        if not bundles:
            self.opt_bundle.configure(values=["(该目录未找到 SR7410 B 槽固件)"])
            self.var_selected_bundle.set("(该目录未找到 SR7410 B 槽固件)")
            self.current_bundle = None
            self.current_validation = None
            self._render_validation(None)
            self._refresh_action_button()
            return

        labels = [b.display_label() for b in bundles]
        self.opt_bundle.configure(values=labels)
        self.var_selected_bundle.set(labels[0])
        self._on_bundle_selected(labels[0])

    def _on_bundle_selected(self, label: str) -> None:
        match = next((b for b in self.discovered_bundles if b.display_label() == label), None)
        self.current_bundle = match
        self._trigger_validation_async()

    def _browse_raw(self) -> None:
        p = filedialog.askopenfilename(
            title="选择 80MiB 整槽镜像 (.raw)",
            filetypes=[("SR7410 Raw Slot Image", "*.raw"), ("All files", "*.*")],
        )
        if p:
            self.var_raw_file.set(p)
            self._build_raw_bundle_and_validate()

    def _build_raw_bundle_and_validate(self) -> None:
        p_str = self.var_raw_file.get().strip()
        if not p_str or not Path(p_str).is_file():
            self.current_bundle = None
            self._render_validation(None)
            self._refresh_action_button()
            return
        rp = Path(p_str)
        self.current_bundle = FirmwareBundle(
            name=rp.name, source_kind="raw80", version_tag=rp.stem, raw_path=rp
        )
        self._trigger_validation_async()

    def _browse_manual_part(self, kind: str) -> None:
        titles = {
            "kernel": "选择 Kernel 镜像 (B-kernel-*.bin)",
            "root": "选择 RootFS 镜像 (B-root-*.bin)",
            "header": "选择 Header 镜像 (B-header-LAST-*.bin)",
        }
        p = filedialog.askopenfilename(title=titles[kind], filetypes=[("Binary files", "*.bin"), ("All files", "*.*")])
        if p:
            if kind == "kernel":
                self.var_manual_k.set(p)
            elif kind == "root":
                self.var_manual_r.set(p)
            else:
                self.var_manual_h.set(p)
            self._build_manual_bundle_and_validate()

    def _build_manual_bundle_and_validate(self) -> None:
        kp = Path(self.var_manual_k.get().strip()) if self.var_manual_k.get().strip() else None
        rp = Path(self.var_manual_r.get().strip()) if self.var_manual_r.get().strip() else None
        hp = Path(self.var_manual_h.get().strip()) if self.var_manual_h.get().strip() else None
        if not hp or not hp.is_file():
            self.current_bundle = None
            self._render_validation(None)
            self._refresh_action_button()
            return
        self.current_bundle = FirmwareBundle(
            name="手动三件套",
            source_kind="manual",
            version_tag=hp.stem.replace("B-header-LAST-", ""),
            kernel_path=kp if (kp and kp.is_file()) else None,
            root_path=rp if (rp and rp.is_file()) else None,
            header_path=hp,
        )
        self._trigger_validation_async()

    def _on_flash_mode_change(self) -> None:
        mode = self.var_flash_mode.get()
        if mode == "header_only":
            self.var_erase_overlay.set(False)
            self.chk_overlay.configure(state="disabled")
        else:
            self.chk_overlay.configure(state="normal")
        self._trigger_validation_async()

    def _trigger_validation_async(self) -> None:
        bundle = self.current_bundle
        if not bundle:
            self.current_validation = None
            self._render_validation(None)
            self._refresh_action_button()
            return
        mode = self.var_flash_mode.get()
        req_k = mode == "full"
        req_r = mode in ("full", "rootfs_only")
        self.lbl_val_badge.configure(text="正在计算 CRC32/SHA256...", fg_color="#334155")

        def _worker() -> None:
            rep = validate_bundle(bundle, require_kernel=req_k, require_rootfs=req_r)
            self._ui_call(lambda: self._on_validation_done(bundle, rep))

        threading.Thread(target=_worker, daemon=True).start()

    def _on_validation_done(self, bundle: FirmwareBundle, rep: ValidationReport) -> None:
        if bundle is not self.current_bundle:
            return
        self.current_validation = rep
        self._render_validation(rep)
        self._refresh_action_button()

    def _render_validation(self, rep: Optional[ValidationReport]) -> None:
        if rep is None:
            self.lbl_val_badge.configure(text="等待选择固件", fg_color="#334155", text_color="white")
            for lbl in self.val_rows.values():
                lbl.configure(text="—", text_color="#CBD5E1")
            return

        if rep.ok:
            self.lbl_val_badge.configure(text="✓ 数学交叉校验 PASS", fg_color=COLOR_SUCCESS, text_color="white")
        else:
            self.lbl_val_badge.configure(text="✗ 校验失败", fg_color=COLOR_DANGER, text_color="white")

        if rep.header_info:
            hi = rep.header_info
            self.val_rows["header"].configure(
                text=f"{hi.board_magic} | {hi.soft_version} | Serial={hi.version_serial} | PrefixCRC={hi.uboot_prefix_crc32:08x} | SHA256={hi.file_sha256[:16]}...",
                text_color="#34D399" if hi.is_valid else "#F87171",
            )
        else:
            self.val_rows["header"].configure(text="未解析", text_color="#F87171")

        if rep.kernel_size > 0:
            k_name = self.current_bundle.kernel_path.name if (self.current_bundle and self.current_bundle.kernel_path) else "整槽切片"
            self.val_rows["kernel"].configure(
                text=f"{k_name} | {rep.kernel_size / (1024*1024):.2f} MiB | PayloadCRC={rep.kernel_payload_crc32:08x} | {'MATCH' if rep.kernel_match else 'MISMATCH'}",
                text_color="#34D399" if rep.kernel_match else "#F87171",
            )
        else:
            self.val_rows["kernel"].configure(text="（当前模式不写入内核）", text_color=COLOR_MUTED)

        if rep.rootfs_size > 0:
            r_name = self.current_bundle.root_path.name if (self.current_bundle and self.current_bundle.root_path) else "整槽切片(已去尾FF)"
            self.val_rows["rootfs"].configure(
                text=f"{r_name} | {rep.rootfs_size / (1024*1024):.2f} MiB | PaddedCRC={rep.rootfs_padded_crc32:08x} | {'MATCH' if rep.rootfs_match else 'MISMATCH'}",
                text_color="#34D399" if rep.rootfs_match else "#F87171",
            )
        else:
            self.val_rows["rootfs"].configure(text="（当前模式不写入 RootFS）", text_color=COLOR_MUTED)

        if rep.errors:
            self.val_rows["detail"].configure(text="错误: " + " ; ".join(rep.errors), text_color="#F87171")
        elif rep.warnings:
            self.val_rows["detail"].configure(text="提示: " + " ; ".join(rep.warnings), text_color="#FBBF24")
        else:
            self.val_rows["detail"].configure(
                text="Header、Kernel、RootFS 三者 CRC32 数学交叉比对完全一致，可安全刷入 B 槽。",
                text_color="#34D399",
            )

    # ------------------------------------------------------------------
    # SSH Connection & Probing
    # ------------------------------------------------------------------
    def _on_connect_click(self) -> None:
        if self.busy:
            return
        if self.ssh.is_connected:
            self.ssh.disconnect()
            self.probe_res = None
            self._render_probe(None)
            self._refresh_action_button()
            return

        host = self.var_host.get().strip()
        if not host:
            messagebox.showwarning("参数缺失", "请输入路由器 IP 地址")
            return
        try:
            port = int(self.var_port.get().strip())
        except ValueError:
            messagebox.showwarning("参数错误", "SSH 端口必须是数字")
            return
        user = self.var_user.get().strip() or "root"
        use_key = self.var_auth_mode.get() == "私钥"
        key_path = self.var_key_path.get().strip() if use_key else None
        pwd = self.var_pass.get() if not use_key else None
        if use_key and (not key_path or not Path(key_path).is_file()):
            messagebox.showwarning("私钥缺失", "请选择有效的 SSH 私钥文件")
            return

        self._set_busy(True, "正在连接 SSH 并执行硬件安全体检...")

        def _worker() -> None:
            try:
                self.ssh.connect(host=host, port=port, username=user, password=pwd, key_filename=key_path)
                probe = self.ssh.probe_device()
                self._ui_call(lambda: self._on_connect_done(probe, None))
            except Exception as e:
                self.ssh.disconnect()
                self._ui_call(lambda err=e: self._on_connect_done(None, str(err)))

        threading.Thread(target=_worker, daemon=True).start()

    def _on_reprobe_click(self) -> None:
        if self.busy or not self.ssh.is_connected:
            return
        self._set_busy(True, "正在重新执行设备体检...")

        def _worker() -> None:
            try:
                probe = self.ssh.probe_device()
                self._ui_call(lambda: self._on_connect_done(probe, None))
            except Exception as e:
                self._ui_call(lambda err=e: self._on_connect_done(None, str(err)))

        threading.Thread(target=_worker, daemon=True).start()

    def _on_connect_done(self, probe: Optional[DeviceProbeResult], err: Optional[str]) -> None:
        self._set_busy(False)
        if err:
            self._append_log("ERROR", f"连接/体检失败: {err}")
            messagebox.showerror("SSH 连接失败", err)
            self.probe_res = None
            self._render_probe(None)
            self._refresh_action_button()
            return
        self.probe_res = probe
        self._render_probe(probe)
        self._refresh_action_button()

    def _render_probe(self, p: Optional[DeviceProbeResult]) -> None:
        if p is None or not p.connected:
            self.btn_connect.configure(text="连接并安全体检", fg_color=COLOR_PRIMARY, hover_color=COLOR_PRIMARY_HOVER)
            self.btn_reprobe.configure(state="disabled")
            self.btn_backup_now.configure(state="disabled")
            self.btn_switch_slot.configure(state="disabled", text="切回原厂 A 槽 (仅 B 槽可用)")
            self.lbl_conn_pill.configure(text="● 未连接", fg_color="#334155", text_color="#E2E8F0")
            for lbl in self.probe_labels.values():
                lbl.configure(text="—", text_color="#CBD5E1")
            self.lbl_gate_banner.configure(
                text="请先通过 SSH 连接路由器以执行硬件门禁检测。", fg_color="#1E293B", text_color="#CBD5E1"
            )
            return

        self.btn_connect.configure(text="断开 SSH 连接", fg_color="#475569", hover_color="#334155")
        self.btn_reprobe.configure(state="normal")
        self.btn_backup_now.configure(state="normal" if p.os_mode in ("stock_a", "stock_b", "immortalwrt_b") else "disabled")

        self.probe_labels["os"].configure(text=p.os_summary or p.os_mode)
        slot_col = "#34D399" if p.active_slot == "A" else "#FBBF24"
        self.probe_labels["slot"].configure(text=f"{p.active_slot} 槽 ({p.cur_phy or 'live'})", text_color=slot_col)

        if p.os_mode == "immortalwrt_b":
            self.lbl_conn_pill.configure(text="● ImmortalWrt B 槽", fg_color="#0284C7", text_color="white")
            self.probe_labels["mtd7"].configure(text="mtd5 只读 / mtd6 b_header 可写", text_color="#60A5FA")
            self.probe_labels["prefix"].configure(text="ImmortalWrt 保护中", text_color="#60A5FA")
            self.probe_labels["bad"].configure(text="—", text_color=COLOR_MUTED)
            self.probe_labels["serial"].configure(text="b_header 就绪" if p.immortal_switch_ready else "未就绪")
            self.probe_labels["tmp"].configure(text=f"{p.tmp_free_mib} MiB")
            self.lbl_gate_banner.configure(text=p.block_reason, fg_color="#1E3A5F", text_color="#BAE6FD")
            if p.immortal_switch_ready:
                self.btn_switch_slot.configure(state="normal", text="一键切回原厂 A 槽 (sr7410-switch-stock)", fg_color=COLOR_WARN, hover_color=COLOR_WARN_HOVER, text_color="#0F172A")
            else:
                self.btn_switch_slot.configure(state="disabled", text="b_header 不可写")
        elif p.os_mode == "stock_b":
            self.lbl_conn_pill.configure(text="● 原厂 B 槽 (禁止原地刷)", fg_color=COLOR_WARN, text_color="#0F172A")
            self.probe_labels["mtd7"].configure(text="80 MiB / 128 KiB" if p.mtd7_geometry_ok else "异常")
            self.probe_labels["prefix"].configure(text=p.b_prefix_crc32 or "—")
            self.probe_labels["bad"].configure(text=f"{p.mtd7_bad_blocks} 块")
            self.probe_labels["serial"].configure(text=f"A={p.a_serial} | B={p.b_serial}")
            self.probe_labels["tmp"].configure(text=f"{p.tmp_free_mib} MiB")
            self.lbl_gate_banner.configure(text=p.block_reason, fg_color="#78350F", text_color="#FDE68A")
            self.btn_switch_slot.configure(state="normal", text="原厂切回 A 槽 (fw_flashing switch)", fg_color=COLOR_WARN, hover_color=COLOR_WARN_HOVER, text_color="#0F172A")
        elif p.os_mode == "stock_a" and p.can_flash_b:
            self.lbl_conn_pill.configure(text="● 原厂 A 槽 · 可安全刷 B 槽", fg_color=COLOR_SUCCESS, text_color="white")
            self.probe_labels["mtd7"].configure(text="PASS (80MiB / 128KiB)", text_color="#34D399")
            p_desc = "增强版" if p.b_prefix_sha256.startswith("10335973") else ("原厂版" if p.b_prefix_sha256.startswith("a6292edd") else "匹配")
            self.probe_labels["prefix"].configure(text=f"PASS ({p.b_prefix_crc32} · {p_desc})", text_color="#34D399")
            self.probe_labels["bad"].configure(text="PASS (0 坏块)", text_color="#34D399")
            self.probe_labels["serial"].configure(text=f"A={p.a_serial} | B={p.b_serial} (自动递增)", text_color="#34D399")
            self.probe_labels["tmp"].configure(text=f"{p.tmp_free_mib} MiB 可用", text_color="#34D399")
            self.lbl_gate_banner.configure(
                text="✓ 全部 6 项硬件门禁通过！原厂 A 槽全程只读，可以安全刷入 B 槽固件。",
                fg_color="#064E3B", text_color="#A7F3D0"
            )
            self.btn_switch_slot.configure(state="disabled", text="当前已在原厂 A 槽")
        else:
            self.lbl_conn_pill.configure(text="● 门禁拦截", fg_color=COLOR_DANGER, text_color="white")
            self.probe_labels["mtd7"].configure(text="PASS" if p.mtd7_geometry_ok else "FAIL", text_color="#34D399" if p.mtd7_geometry_ok else "#F87171")
            self.probe_labels["prefix"].configure(text=f"{p.b_prefix_crc32 or '—'}", text_color="#34D399" if p.b_prefix_ok else "#F87171")
            self.probe_labels["bad"].configure(text=f"{p.mtd7_bad_blocks}" if p.mtd7_bad_blocks >= 0 else "—")
            self.probe_labels["serial"].configure(text=f"A={p.a_serial} | B={p.b_serial}")
            self.probe_labels["tmp"].configure(text=f"{p.tmp_free_mib} MiB")
            self.lbl_gate_banner.configure(text=f"✗ {p.block_reason}", fg_color="#7F1D1D", text_color="#FECACA")
            self.btn_switch_slot.configure(state="disabled", text="切回原厂 A 槽 (不可用)")

        # Update live MTD viewer in Tab 2
        self.txt_live_mtd.configure(state="normal")
        self.txt_live_mtd.delete("1.0", "end")
        self.txt_live_mtd.insert(
            "1.0",
            f"=== uname ===\n{p.uname}\n\n=== /proc/mtd ===\n{p.proc_mtd}\n\n"
            f"=== /proc/zte/verinfo/versionstates ===\n{p.raw_versionstates or '(无)'}\n",
        )
        self.txt_live_mtd.configure(state="disabled")

    # ------------------------------------------------------------------
    # Actions: Backup, Switch Slot, Quick Diag, Flash
    # ------------------------------------------------------------------
    def _on_backup_now(self) -> None:
        if self.busy or not self.ssh.is_connected or not self.probe_res:
            return
        self._set_busy(True, "正在流式备份只读关键分区到本地...")

        def _worker() -> None:
            try:
                out_dir = self.ssh.backup_critical_partitions(
                    self.probe_res, self.backup_root, progress_cb=self._threadsafe_progress
                )
                self._last_backup_dir = out_dir
                self._ui_call(lambda: self._on_backup_done(out_dir, None))
            except Exception as e:
                self._ui_call(lambda err=e: self._on_backup_done(None, str(err)))

        threading.Thread(target=_worker, daemon=True).start()

    def _on_backup_done(self, out_dir: Optional[Path], err: Optional[str]) -> None:
        self._set_busy(False)
        if err:
            self._append_log("ERROR", f"备份失败: {err}")
            messagebox.showerror("分区备份失败", err)
        else:
            messagebox.showinfo("备份成功", f"关键只读分区（含 SHA256 清单）已完整备份到:\n{out_dir}")

    def _on_switch_slot_click(self) -> None:
        if self.busy or not self.ssh.is_connected or not self.probe_res:
            return
        if self.probe_res.os_mode == "immortalwrt_b":
            ok = messagebox.askyesno(
                "确认切回原厂 A 槽",
                "即将执行 /usr/sbin/sr7410-switch-stock --confirm：\n"
                "• 仅擦除 128 KiB b_header（B 槽内核与 RootFS 仍保留）；\n"
                "• 路由器将立即重启并在约 60 秒后进入原厂 A 槽系统；\n"
                "• 进入原厂系统后即可使用本软件重新 SSH 刷写新版 B 槽固件。\n\n确定继续吗？",
            )
            if not ok:
                return
            self._set_busy(True, "正在切回原厂 A 槽...")

            def _worker() -> None:
                succ, msg = self.ssh.switch_immortalwrt_to_stock()
                self.ssh.disconnect()
                self._ui_call(lambda: self._on_switch_done(succ, msg))

            threading.Thread(target=_worker, daemon=True).start()
        elif self.probe_res.os_mode == "stock_b":
            ok = messagebox.askyesno(
                "确认原厂切槽",
                "即将执行原厂命令 fw_flashing switch 将下次启动槽位切换为 A 槽。\n"
                "执行成功后请手动重启路由器，再通过 SSH 重新连接体检。",
            )
            if not ok:
                return
            self._set_busy(True, "正在执行 fw_flashing switch...")

            def _worker2() -> None:
                succ, msg = self.ssh.switch_stock_b_to_a()
                self._ui_call(lambda: self._on_switch_done(succ, msg))

            threading.Thread(target=_worker2, daemon=True).start()

    def _on_switch_done(self, succ: bool, msg: str) -> None:
        self._set_busy(False)
        if not self.ssh.is_connected:
            self.probe_res = None
            self._render_probe(None)
        self._refresh_action_button()
        if succ:
            messagebox.showinfo("切槽操作已执行", msg)
        else:
            messagebox.showerror("切槽失败", msg)

    def _run_quick_diag(self, cmd: str) -> None:
        if not self.ssh.is_connected:
            messagebox.showwarning("未连接", "请先通过 SSH 连接路由器")
            return
        self._append_log("CMD", cmd)

        def _worker() -> None:
            try:
                rc, out, err = self.ssh.exec_cmd(cmd, timeout=15)
                txt = (out + err).strip()
                self._threadsafe_log("INFO" if rc == 0 else "WARN", f"(rc={rc})\n{txt}")
            except Exception as e:
                self._threadsafe_log("ERROR", f"诊断命令失败: {e}")

        threading.Thread(target=_worker, daemon=True).start()

    def _on_start_flash_click(self) -> None:
        if self.busy or not self.ssh.is_connected or not self.probe_res or not self.current_bundle or not self.current_validation:
            return
        if not self.probe_res.can_flash_b or not self.current_validation.ok:
            return

        mode = self.var_flash_mode.get()
        mode_map = {
            "full": "完整刷入 B 槽 (Kernel + RootFS + Header)",
            "rootfs_only": "仅更新 RootFS + Header (保留现存匹配内核)",
            "header_only": "仅写回 B 槽校验头 (快速恢复 B 槽启动)",
        }
        dry = self.var_dry_run.get()
        hi = self.current_validation.header_info
        next_serial = max(self.probe_res.a_serial + 1, hi.version_serial if hi else 4)

        summary = [
            ("目标路由器", f"{self.ssh.username}@{self.ssh.host}:{self.ssh.port} ({self.probe_res.os_summary})"),
            ("目标固件版本", f"{self.current_bundle.version_tag} ({self.current_bundle.name})"),
            ("刷写模式", mode_map[mode]),
            ("Header SHA256", f"{self.current_validation.header_sha256[:32]}..."),
            ("RootFS CRC32", f"{self.current_validation.rootfs_padded_crc32:08x} ({self.current_validation.rootfs_size/(1024*1024):.2f} MiB)" if mode != "header_only" else "校验现有闪存"),
            ("序号自动适配", f"A={self.probe_res.a_serial} -> B 将提交为 {next_serial} (启动优先 B 槽)"),
            ("安全选项", f"刷前备份={'开启' if self.var_backup.get() else '关闭'} | 清空 Overlay={'开启' if (self.var_erase_overlay.get() and mode != 'header_only') else '保留'}"),
        ]
        dlg = ConfirmFlashDialog(self, summary, dry_run=dry)
        self.wait_window(dlg)
        if not dlg.confirmed:
            return

        opts = FlashOptions(
            mode=mode,
            backup_before_flash=self.var_backup.get(),
            erase_overlay=self.var_erase_overlay.get(),
            dry_run=dry,
            backup_root_dir=self.backup_root,
        )
        self._reset_stepper()
        self._set_busy(True, "正在启动原子刷写事务...")

        def _worker() -> None:
            res = self.ssh.execute_flash(
                self.current_bundle, self.probe_res, opts, progress_cb=self._threadsafe_progress
            )
            if res.backup_dir:
                self._last_backup_dir = res.backup_dir
            self._ui_call(lambda: self._on_flash_finished(res))

        threading.Thread(target=_worker, daemon=True).start()

    def _on_flash_finished(self, res: FlashResult) -> None:
        self._set_busy(False)
        if res.success:
            self._mark_step("done", "done")
            self.progress_bar.set(1.0)
            self.lbl_progress_text.configure(text=res.message, text_color="#34D399")
            ColdBootDialog(self, res)
        else:
            self.lbl_progress_text.configure(text=f"失败: {res.message}", text_color="#F87171")
            messagebox.showerror("刷写未完成", f"{res.message}\n\n请切换到「实时终端与详细日志」标签查看完整原因。")
        self._refresh_action_button()

    # ------------------------------------------------------------------
    # Progress & State Management
    # ------------------------------------------------------------------
    def _reset_stepper(self) -> None:
        for pill in self.step_pills.values():
            pill.configure(fg_color="#1E293B", text_color="#94A3B8")
        self.progress_bar.set(0)

    def _mark_step(self, active_key: str, status: str = "active") -> None:
        order = ["verify_local", "backup", "upload", "flash", "commit", "done"]
        idx = order.index(active_key) if active_key in order else -1
        for i, k in enumerate(order):
            pill = self.step_pills[k]
            if i < idx or (i == idx and status == "done"):
                pill.configure(fg_color=COLOR_SUCCESS, text_color="white")
            elif i == idx:
                pill.configure(fg_color=COLOR_PRIMARY, text_color="white")
            else:
                pill.configure(fg_color="#1E293B", text_color="#94A3B8")

    def _threadsafe_progress(self, stage_key: str, frac: float, detail: str) -> None:
        self._ui_call(lambda: self._update_progress_ui(stage_key, frac, detail))

    def _update_progress_ui(self, stage_key: str, frac: float, detail: str) -> None:
        self._mark_step(stage_key, "done" if stage_key == "done" else "active")
        weights = {
            "verify_local": (0.00, 0.05),
            "backup": (0.05, 0.18),
            "upload": (0.18, 0.45),
            "flash": (0.45, 0.92),
            "commit": (0.92, 0.99),
            "done": (1.00, 1.00),
        }
        lo, hi = weights.get(stage_key, (0.0, 1.0))
        overall = lo + (hi - lo) * max(0.0, min(1.0, frac))
        self.progress_bar.set(overall)
        self.lbl_progress_text.configure(text=f"[{int(overall * 100)}%] {detail}", text_color="#E2E8F0")

    def _set_busy(self, busy: bool, status_msg: Optional[str] = None) -> None:
        self.busy = busy
        state = "disabled" if busy else "normal"
        self.btn_connect.configure(state=state)
        if not busy and self.ssh.is_connected:
            self.btn_reprobe.configure(state="normal")
        else:
            self.btn_reprobe.configure(state="disabled")
        if status_msg:
            self.lbl_progress_text.configure(text=status_msg, text_color="#60A5FA")
        self._refresh_action_button()

    def _refresh_action_button(self) -> None:
        dry = self.var_dry_run.get()
        ready = (
            not self.busy
            and self.ssh.is_connected
            and self.probe_res is not None
            and self.probe_res.can_flash_b
            and self.current_bundle is not None
            and self.current_validation is not None
            and self.current_validation.ok
        )
        if dry:
            txt = "执行干跑预演（仅上传与全门禁检测，不写闪存）"
            fg = COLOR_WARN if ready else "#475569"
            hv = COLOR_WARN_HOVER if ready else "#475569"
            tc = "#0F172A" if ready else "#94A3B8"
        else:
            txt = "开始安全刷入 B 槽（Header-Last 原子事务）"
            fg = COLOR_SUCCESS if ready else "#334155"
            hv = COLOR_SUCCESS_HOVER if ready else "#334155"
            tc = "white" if ready else "#94A3B8"
        self.btn_start_flash.configure(
            text=txt, fg_color=fg, hover_color=hv, text_color=tc,
            state="normal" if ready else "disabled"
        )

    def _on_close(self) -> None:
        if self.busy:
            if not messagebox.askyesno("任务进行中", "当前有刷写或传输任务正在进行，强制退出可能导致操作中断，确认退出吗？"):
                return
        self._closing = True
        self.ssh.disconnect()
        self.destroy()
