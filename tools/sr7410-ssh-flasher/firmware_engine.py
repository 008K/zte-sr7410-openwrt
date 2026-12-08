"""
SR7410 Firmware Discovery, Slicing & Mathematical Integrity Engine.

Supports:
  1. Auto-discovering compiled B-slot bundles in a project folder (e.g. final-release/)
  2. Loading a single 80 MiB full-slot raw image (B-FINAL-*.raw) and slicing into 3 parts
  3. Loading a manual triplet (B-kernel-*.bin, B-root-*.bin, B-header-LAST-*.bin)

Performs full cryptographic & CRC32 cross-verification against the ZTE SR7410
V1.0.0.6B3.8000 B-slot header before a single byte is uploaded to the router.
"""

from __future__ import annotations

import dataclasses
import hashlib
import json
import os
import re
import struct
import tempfile
import zlib
from pathlib import Path
from typing import Callable, Optional

EB_SIZE = 0x20000               # 128 KiB SPI-NAND erase block
MTD_SLOT_SIZE = 0x05000000      # 80 MiB (mtd7 kernel2)
OFF_PREFIX = 0x00000000
LEN_PREFIX = 0x00180000         # 1.5 MiB U-Boot B prefix
OFF_KERNEL = 0x00180000
LEN_KERNEL = 0x00520000         # 5.125 MiB (41 blocks)
OFF_ROOTFS = 0x006A0000
LEN_ROOTFS_MAX = 0x03540000     # 53.25 MiB (426 blocks)
OFF_HEADER = 0x03BE0000
LEN_HEADER = 0x00020000         # 128 KiB (1 block)
OFF_OVERLAY = 0x03C00000
LEN_OVERLAY = 0x01400000        # 20 MiB (160 blocks)

EXPECTED_PREFIX_CRC32 = 0xC605F32E
KNOWN_PREFIX_SHA256 = {
    "a6292edd018c8fb21cd70b13c6376caa2870ccb82257ce9e1e7e42c847c5c133": "原厂 V1.0.0.6B3.8000 U-Boot 前缀",
    "103359735caa8fb63e5c3bf74d6de402116c9baf70685fdb836a7467d47d6e69": "增强版 U-Boot 前缀 (支持 DHCP/TFTP RAM 救援)",
}
KERNEL_MAGIC = bytes.fromhex("33333333cccccccc88888888dddddddd")
SQUASHFS_MAGIC = b"hsqs"
BOARD_MAGIC = b"ZXSLC SR7410"


@dataclasses.dataclass
class HeaderInfo:
    soft_version: str
    board_magic: str
    build_date: str
    uboot_prefix_crc32: int
    kernel_len: int
    kernel_offset: int
    kernel_crc32: int
    rootfs_len: int
    rootfs_offset: int
    rootfs_crc32: int
    inner_crc32_stored: int
    inner_crc32_calc: int
    outer_crc32_stored: int
    outer_crc32_calc: int
    version_serial: int
    file_crc32: int
    file_sha256: str

    @property
    def is_valid(self) -> bool:
        return (
            self.board_magic == "ZXSLC SR7410"
            and self.inner_crc32_stored == self.inner_crc32_calc
            and self.outer_crc32_stored == self.outer_crc32_calc
            and self.uboot_prefix_crc32 == EXPECTED_PREFIX_CRC32
            and self.rootfs_len == LEN_ROOTFS_MAX
        )


@dataclasses.dataclass
class ValidationReport:
    ok: bool
    errors: list[str]
    warnings: list[str]
    header_info: Optional[HeaderInfo] = None
    kernel_size: int = 0
    kernel_crc32: int = 0
    kernel_payload_crc32: int = 0
    kernel_sha256: str = ""
    kernel_match: bool = False
    rootfs_size: int = 0
    rootfs_crc32: int = 0
    rootfs_padded_crc32: int = 0
    rootfs_sha256: str = ""
    rootfs_match: bool = False
    header_sha256: str = ""
    header_crc32: int = 0
    raw_prefix_crc32: Optional[int] = None
    raw_prefix_sha256: Optional[str] = None


@dataclasses.dataclass
class FirmwareBundle:
    name: str
    source_kind: str  # "directory" | "raw80" | "manual"
    version_tag: str
    kernel_path: Optional[Path] = None
    root_path: Optional[Path] = None
    header_path: Optional[Path] = None
    raw_path: Optional[Path] = None
    manifest_path: Optional[Path] = None
    manifest_data: Optional[dict] = None
    mtime_str: str = ""

    def display_label(self) -> str:
        if self.source_kind == "raw80" and self.raw_path:
            return f"{self.version_tag} [80MiB 整槽镜像 · {self.raw_path.name}]"
        return f"{self.version_tag} ({self.name})"


def _crc32_sha256_file(path: Path) -> tuple[int, str, int]:
    h = hashlib.sha256()
    crc = 0
    total = 0
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            crc = zlib.crc32(chunk, crc)
            h.update(chunk)
            total += len(chunk)
    return crc & 0xFFFFFFFF, h.hexdigest(), total


def parse_header_bytes(hdr: bytes) -> HeaderInfo:
    if len(hdr) != LEN_HEADER:
        raise ValueError(f"Header 大小必须为 {LEN_HEADER} 字节 (实际 {len(hdr)})")
    soft_ver = hdr[0x10:0x2C].split(b"\x00", 1)[0].decode("ascii", errors="replace").strip()
    board = hdr[0x6C:0x78].decode("ascii", errors="replace")
    bdate = hdr[0xA8:0xC0].split(b"\x00", 1)[0].decode("ascii", errors="replace").strip()
    klen = struct.unpack_from("<I", hdr, 0x34)[0]
    koff = struct.unpack_from("<I", hdr, 0x38)[0]
    kcrc = struct.unpack_from("<I", hdr, 0x3C)[0]
    rlen = struct.unpack_from("<I", hdr, 0x40)[0]
    roff = struct.unpack_from("<I", hdr, 0x44)[0]
    rcrc = struct.unpack_from("<I", hdr, 0x48)[0]
    ub_crc = struct.unpack_from("<I", hdr, 0x98)[0]
    c_a4 = struct.unpack_from("<I", hdr, 0xA4)[0]
    calc_a4 = zlib.crc32(hdr[:0xA4]) & 0xFFFFFFFF
    ver_ser = struct.unpack_from("<I", hdr, 0x1F4)[0]
    c_1fc = struct.unpack_from("<I", hdr, 0x1FC)[0]
    calc_1fc = zlib.crc32(hdr[:0x1FC]) & 0xFFFFFFFF
    return HeaderInfo(
        soft_version=soft_ver,
        board_magic=board,
        build_date=bdate,
        uboot_prefix_crc32=ub_crc,
        kernel_len=klen,
        kernel_offset=koff,
        kernel_crc32=kcrc,
        rootfs_len=rlen,
        rootfs_offset=roff,
        rootfs_crc32=rcrc,
        inner_crc32_stored=c_a4,
        inner_crc32_calc=calc_a4,
        outer_crc32_stored=c_1fc,
        outer_crc32_calc=calc_1fc,
        version_serial=ver_ser,
        file_crc32=zlib.crc32(hdr) & 0xFFFFFFFF,
        file_sha256=hashlib.sha256(hdr).hexdigest(),
    )


def adapt_header_serial(hdr: bytes, a_serial: int) -> tuple[bytes, int, bool]:
    """Ensure B-slot dwVersionSerialNumber > A-slot serial and recalculate CRC32 @0x1fc."""
    if len(hdr) != LEN_HEADER:
        raise ValueError("Invalid header length")
    buf = bytearray(hdr)
    b_serial = struct.unpack_from("<I", buf, 0x1F4)[0]
    if a_serial >= b_serial:
        new_serial = a_serial + 1
        struct.pack_into("<I", buf, 0x1F4, new_serial)
        new_crc = zlib.crc32(buf[:0x1FC]) & 0xFFFFFFFF
        struct.pack_into("<I", buf, 0x1FC, new_crc)
        return bytes(buf), new_serial, True
    return bytes(buf), b_serial, False


def _validate_kernel_bytes(kdata: bytes, hinfo: HeaderInfo) -> tuple[bool, int, int, str, list[str]]:
    errs: list[str] = []
    if len(kdata) != LEN_KERNEL:
        errs.append(f"Kernel 长度错误: {len(kdata)} (期望 {LEN_KERNEL} / 0x520000)")
        return False, 0, 0, "", errs
    if kdata[:16] != KERNEL_MAGIC:
        errs.append("Kernel 头部魔数不匹配 (非 ZTE SR7410 加密内核格式)")
    full_crc = zlib.crc32(kdata) & 0xFFFFFFFF
    full_sha = hashlib.sha256(kdata).hexdigest()
    if 0x20 + hinfo.kernel_len > LEN_KERNEL:
        errs.append(f"Header 记录的 Kernel 载荷长度越界: 0x{hinfo.kernel_len:x}")
        return False, full_crc, 0, full_sha, errs
    payload_crc = zlib.crc32(kdata[0x20 : 0x20 + hinfo.kernel_len]) & 0xFFFFFFFF
    if payload_crc != hinfo.kernel_crc32:
        errs.append(
            f"Kernel 载荷 CRC32 与校验头不匹配: 文件={payload_crc:08x}, 校验头={hinfo.kernel_crc32:08x}"
        )
    return len(errs) == 0, full_crc, payload_crc, full_sha, errs


def _validate_rootfs_file(rpath: Path, hinfo: HeaderInfo) -> tuple[bool, int, int, int, str, list[str]]:
    errs: list[str] = []
    sz = rpath.stat().st_size
    if sz == 0 or sz > LEN_ROOTFS_MAX or (sz % EB_SIZE) != 0:
        errs.append(f"RootFS 大小非法: {sz} 字节 (需 128KiB 对齐且 <= 0x{LEN_ROOTFS_MAX:x})")
        return False, sz, 0, 0, "", errs
    h = hashlib.sha256()
    file_crc = 0
    with rpath.open("rb") as f:
        first = f.read(EB_SIZE)
        if first[:4] != SQUASHFS_MAGIC:
            errs.append("RootFS 起始魔数不是 SquashFS ('hsqs')")
        file_crc = zlib.crc32(first, file_crc)
        h.update(first)
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            file_crc = zlib.crc32(chunk, file_crc)
            h.update(chunk)
    padded_crc = file_crc
    rem = LEN_ROOTFS_MAX - sz
    ff_block = b"\xff" * EB_SIZE
    while rem > 0:
        step = min(rem, EB_SIZE)
        padded_crc = zlib.crc32(ff_block[:step], padded_crc)
        rem -= step
    file_crc &= 0xFFFFFFFF
    padded_crc &= 0xFFFFFFFF
    if padded_crc != hinfo.rootfs_crc32:
        errs.append(
            f"RootFS 全区补 0xFF 后 CRC32 与校验头不匹配: 计算={padded_crc:08x}, 校验头={hinfo.rootfs_crc32:08x}"
        )
    return len(errs) == 0, sz, file_crc, padded_crc, h.hexdigest(), errs


def validate_bundle(
    bundle: FirmwareBundle,
    require_kernel: bool = True,
    require_rootfs: bool = True,
) -> ValidationReport:
    """Validate a firmware bundle (either 80MiB raw or 3-piece triplet)."""
    errors: list[str] = []
    warnings: list[str] = []

    if bundle.source_kind == "raw80":
        if not bundle.raw_path or not bundle.raw_path.is_file():
            return ValidationReport(False, ["未找到 80MiB 整槽镜像文件"], [])
        sz = bundle.raw_path.stat().st_size
        if sz != MTD_SLOT_SIZE:
            return ValidationReport(False, [f"整槽镜像大小错误: {sz} 字节 (应为 83,886,080 字节 / 80MiB)"], [])
        with bundle.raw_path.open("rb") as f:
            prefix = f.read(LEN_PREFIX)
            kdata = f.read(LEN_KERNEL)
            # Stream RootFS region (0x3540000) to locate last non-0xFF erase block and compute padded CRC32
            ff_eb = b"\xff" * EB_SIZE
            last_non_ff = -1
            padded_crc = 0
            root_blocks = LEN_ROOTFS_MAX // EB_SIZE
            first_magic_ok = True
            for i in range(root_blocks):
                blk = f.read(EB_SIZE)
                if i == 0 and blk[:4] != SQUASHFS_MAGIC:
                    first_magic_ok = False
                padded_crc = zlib.crc32(blk, padded_crc)
                if blk != ff_eb:
                    last_non_ff = i
            hdr = f.read(LEN_HEADER)
        prefix_crc = zlib.crc32(prefix) & 0xFFFFFFFF
        prefix_sha = hashlib.sha256(prefix).hexdigest()
        if prefix_crc != EXPECTED_PREFIX_CRC32:
            errors.append(f"整槽镜像 U-Boot 前缀 CRC32={prefix_crc:08x} != {EXPECTED_PREFIX_CRC32:08x}")
        try:
            hinfo = parse_header_bytes(hdr)
        except Exception as e:
            return ValidationReport(False, [str(e)], [])
        if not hinfo.is_valid:
            errors.append("B 槽校验头结构或 CRC32 校验失败")
        k_ok, k_crc, k_pcrc, k_sha, k_errs = _validate_kernel_bytes(kdata, hinfo)
        errors.extend(k_errs)
        if not first_magic_ok:
            errors.append("整槽镜像 RootFS 区起始魔数不是 SquashFS ('hsqs')")
        padded_crc &= 0xFFFFFFFF
        r_trim_len = (last_non_ff + 1) * EB_SIZE if last_non_ff >= 0 else 0
        # Compute trimmed file CRC & SHA256
        r_file_crc = 0
        r_sha = hashlib.sha256()
        with bundle.raw_path.open("rb") as f:
            f.seek(OFF_ROOTFS)
            rem = r_trim_len
            while rem > 0:
                chunk = f.read(min(rem, 1024 * 1024))
                r_file_crc = zlib.crc32(chunk, r_file_crc)
                r_sha.update(chunk)
                rem -= len(chunk)
        r_file_crc &= 0xFFFFFFFF
        r_ok = first_magic_ok and r_trim_len > 0 and (padded_crc == hinfo.rootfs_crc32)
        if padded_crc != hinfo.rootfs_crc32:
            errors.append(f"整槽镜像 RootFS CRC32 不匹配: {padded_crc:08x} != {hinfo.rootfs_crc32:08x}")
        return ValidationReport(
            ok=len(errors) == 0,
            errors=errors,
            warnings=warnings,
            header_info=hinfo,
            kernel_size=LEN_KERNEL,
            kernel_crc32=k_crc,
            kernel_payload_crc32=k_pcrc,
            kernel_sha256=k_sha,
            kernel_match=k_ok,
            rootfs_size=r_trim_len,
            rootfs_crc32=r_file_crc,
            rootfs_padded_crc32=padded_crc,
            rootfs_sha256=r_sha.hexdigest(),
            rootfs_match=r_ok,
            header_sha256=hinfo.file_sha256,
            header_crc32=hinfo.file_crc32,
            raw_prefix_crc32=prefix_crc,
            raw_prefix_sha256=prefix_sha,
        )

    # 3-piece / directory / manual mode
    if not bundle.header_path or not bundle.header_path.is_file():
        return ValidationReport(False, ["缺少 B 槽校验头文件 (B-header-LAST-*.bin)"], [])
    try:
        hdr = bundle.header_path.read_bytes()
        hinfo = parse_header_bytes(hdr)
    except Exception as e:
        return ValidationReport(False, [f"解析校验头失败: {e}"], [])

    if not hinfo.is_valid:
        errors.append(
            f"校验头异常: board={hinfo.board_magic!r}, inner_crc={hinfo.inner_crc32_stored:08x}/{hinfo.inner_crc32_calc:08x}, "
            f"outer_crc={hinfo.outer_crc32_stored:08x}/{hinfo.outer_crc32_calc:08x}"
        )

    k_ok = False
    k_crc = k_pcrc = 0
    k_sha = ""
    k_sz = 0
    if bundle.kernel_path and bundle.kernel_path.is_file():
        kdata = bundle.kernel_path.read_bytes()
        k_sz = len(kdata)
        k_ok, k_crc, k_pcrc, k_sha, k_errs = _validate_kernel_bytes(kdata, hinfo)
        if require_kernel:
            errors.extend(k_errs)
        elif k_errs:
            warnings.extend(k_errs)
    elif require_kernel:
        errors.append("缺少 Kernel 镜像文件 (B-kernel-*.bin)")

    r_ok = False
    r_sz = r_crc = r_pcrc = 0
    r_sha = ""
    if bundle.root_path and bundle.root_path.is_file():
        r_ok, r_sz, r_crc, r_pcrc, r_sha, r_errs = _validate_rootfs_file(bundle.root_path, hinfo)
        if require_rootfs:
            errors.extend(r_errs)
        elif r_errs:
            warnings.extend(r_errs)
    elif require_rootfs:
        errors.append("缺少 RootFS 镜像文件 (B-root-*.bin)")

    # Cross-check against manifest if attached
    if bundle.manifest_data:
        ext = bundle.manifest_data.get("flash_extents", {})
        if require_rootfs and "root" in ext and ext["root"].get("sha256"):
            if r_sha and r_sha != ext["root"]["sha256"]:
                warnings.append("RootFS SHA256 与同目录 Manifest 记录不一致，请确认文件是否匹配")
        if "header_commit" in ext and ext["header_commit"].get("sha256"):
            if hinfo.file_sha256 != ext["header_commit"]["sha256"]:
                warnings.append("Header SHA256 与同目录 Manifest 记录不一致")

    return ValidationReport(
        ok=len(errors) == 0,
        errors=errors,
        warnings=warnings,
        header_info=hinfo,
        kernel_size=k_sz,
        kernel_crc32=k_crc,
        kernel_payload_crc32=k_pcrc,
        kernel_sha256=k_sha,
        kernel_match=k_ok,
        rootfs_size=r_sz,
        rootfs_crc32=r_crc,
        rootfs_padded_crc32=r_pcrc,
        rootfs_sha256=r_sha,
        rootfs_match=r_ok,
        header_sha256=hinfo.file_sha256,
        header_crc32=hinfo.file_crc32,
    )


def materialize_bundle_parts(
    bundle: FirmwareBundle,
    work_dir: Path,
    need_kernel: bool = True,
    need_rootfs: bool = True,
    progress_cb: Optional[Callable[[str], None]] = None,
) -> tuple[Optional[Path], Optional[Path], Path]:
    """
    Return (kernel_path, root_path, header_path) ready for SSH upload.
    If bundle is an 80MiB .raw image, slices clean parts into work_dir.
    """
    if bundle.source_kind != "raw80":
        assert bundle.header_path is not None
        return bundle.kernel_path if need_kernel else None, bundle.root_path if need_rootfs else None, bundle.header_path

    assert bundle.raw_path is not None
    work_dir.mkdir(parents=True, exist_ok=True)
    k_out = work_dir / "B-kernel.bin"
    r_out = work_dir / "B-root.bin"
    h_out = work_dir / "B-header-LAST.bin"

    if progress_cb:
        progress_cb("正在从 80MiB 整槽镜像切片提取 Kernel / RootFS / Header...")
    with bundle.raw_path.open("rb") as f:
        if need_kernel:
            f.seek(OFF_KERNEL)
            k_out.write_bytes(f.read(LEN_KERNEL))
        if need_rootfs:
            f.seek(OFF_ROOTFS)
            ff_eb = b"\xff" * EB_SIZE
            blocks = LEN_ROOTFS_MAX // EB_SIZE
            raw_root = bytearray()
            last_non_ff = -1
            for i in range(blocks):
                blk = f.read(EB_SIZE)
                raw_root.extend(blk)
                if blk != ff_eb:
                    last_non_ff = i
            trim_len = (last_non_ff + 1) * EB_SIZE
            r_out.write_bytes(memoryview(raw_root)[:trim_len])
        f.seek(OFF_HEADER)
        h_out.write_bytes(f.read(LEN_HEADER))

    return (k_out if need_kernel else None), (r_out if need_rootfs else None), h_out


def discover_firmware_bundles(folder: Path) -> list[FirmwareBundle]:
    """
    Auto-discover compiled SR7410 firmware releases inside a directory (e.g. final-release/).
    Smartly pairs shared Kernel builds (e.g., B-kernel-2258-V5R13.bin shared by V5R14)
    using exact Header CRC32 matching!
    """
    if not folder.is_dir():
        return []

    headers = sorted(folder.glob("B-header-LAST-*.bin"), key=lambda p: p.stat().st_mtime, reverse=True)
    kernels = sorted(folder.glob("B-kernel-*.bin"), key=lambda p: p.stat().st_mtime, reverse=True)
    roots = sorted(folder.glob("B-root-*.bin"), key=lambda p: p.stat().st_mtime, reverse=True)
    raws = sorted(folder.glob("B-FINAL-*.raw"), key=lambda p: p.stat().st_mtime, reverse=True)
    manifests = list(folder.glob("*MANIFEST*.json"))

    # Pre-index kernels by their payload CRC for automatic cross-version pairing (e.g. V5R14 uses V5R13 kernel #2258)
    kernel_cache: list[tuple[Path, bytes]] = []
    for kp in kernels:
        try:
            if kp.stat().st_size == LEN_KERNEL:
                kernel_cache.append((kp, kp.read_bytes()))
        except OSError:
            pass

    bundles: list[FirmwareBundle] = []

    for hp in headers:
        m = re.match(r"B-header-LAST-(.+).bin$", hp.name, re.I)
        tag = m.group(1) if m else hp.stem
        try:
            hinfo = parse_header_bytes(hp.read_bytes())
        except Exception:
            continue

        # Match rootfs by exact tag first
        rp_match = folder / f"B-root-{tag}.bin"
        rp = rp_match if rp_match.is_file() else None
        if rp is None:
            for cand in roots:
                if tag.lower() in cand.name.lower():
                    rp = cand
                    break

        # Match kernel by tag first, else by exact payload CRC32 match against header!
        kp: Optional[Path] = None
        kp_exact = folder / f"B-kernel-{tag}.bin"
        if kp_exact.is_file():
            kp = kp_exact
        else:
            for cand_path, kdata in kernel_cache:
                if 0x20 + hinfo.kernel_len <= len(kdata):
                    pcrc = zlib.crc32(kdata[0x20 : 0x20 + hinfo.kernel_len]) & 0xFFFFFFFF
                    if pcrc == hinfo.kernel_crc32:
                        kp = cand_path
                        break

        # Find matching manifest
        mp: Optional[Path] = None
        mdata: Optional[dict] = None
        # e.g. tag = "2258-V5R14" -> match "V5R14"
        parts = tag.split("-")
        ver_part = next((p for p in parts if p.upper().startswith("V")), tag)
        for cand_m in manifests:
            if ver_part.lower() in cand_m.name.lower():
                mp = cand_m
                try:
                    mdata = json.loads(cand_m.read_text(encoding="utf-8"))
                except Exception:
                    mdata = None
                break

        from datetime import datetime
        mtime_str = datetime.fromtimestamp(hp.stat().st_mtime).strftime("%Y-%m-%d %H:%M")
        bundles.append(
            FirmwareBundle(
                name=f"三件套 · {mtime_str}",
                source_kind="directory",
                version_tag=tag,
                kernel_path=kp,
                root_path=rp,
                header_path=hp,
                manifest_path=mp,
                manifest_data=mdata,
                mtime_str=mtime_str,
            )
        )

    # Also list 80MiB .raw images
    for rawp in raws:
        if rawp.stat().st_size == MTD_SLOT_SIZE:
            m = re.match(r"B-FINAL-(.+).raw$", rawp.name, re.I)
            tag = m.group(1) if m else rawp.stem
            from datetime import datetime
            mtime_str = datetime.fromtimestamp(rawp.stat().st_mtime).strftime("%Y-%m-%d %H:%M")
            bundles.append(
                FirmwareBundle(
                    name=f"80MiB 整槽镜像 · {mtime_str}",
                    source_kind="raw80",
                    version_tag=tag,
                    raw_path=rawp,
                    mtime_str=mtime_str,
                )
            )

    return bundles


def find_default_release_dir(app_dir: Path) -> Optional[Path]:
    """Locate project's final-release directory relative to exe/script or cwd."""
    candidates = [
        app_dir / "final-release",
        app_dir.parent / "final-release",
        app_dir.parent.parent / "final-release",
        Path.cwd() / "final-release",
        Path(r"C:\db\zhongxingluyou\final-release"),
    ]
    for c in candidates:
        if c.is_dir() and (any(c.glob("B-header-LAST-*.bin")) or any(c.glob("B-FINAL-*.raw"))):
            return c
    return None
