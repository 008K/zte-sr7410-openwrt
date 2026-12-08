"""
Automated verification tests for SR7410 SSH Flasher engine & native ARM64 binary.
"""

import hashlib
import struct
import tempfile
import zlib
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from firmware_engine import (
    EXPECTED_PREFIX_CRC32,
    LEN_HEADER,
    LEN_KERNEL,
    adapt_header_serial,
    discover_firmware_bundles,
    materialize_bundle_parts,
    parse_header_bytes,
    validate_bundle,
)
from ssh_flasher import get_embedded_flasher_path


def main() -> None:
    rel = Path(r"C:\db\zhongxingluyou\final-release")
    bundles = discover_firmware_bundles(rel)
    print(f"[TEST] Discovered {len(bundles)} bundles in {rel}:")
    for b in bundles:
        print(f"  - {b.display_label()} | k={b.kernel_path} | r={b.root_path} | h={b.header_path}")

    assert len(bundles) >= 4, f"Expected >=4 bundles (V5R14/V5R13 triplets + raw80s), got {len(bundles)}"

    # Validate every discovered bundle mathematically!
    for b in bundles:
        rep = validate_bundle(b, require_kernel=True, require_rootfs=True)
        print(
            f"[TEST] Validate {b.display_label()}: ok={rep.ok} k_match={rep.kernel_match} "
            f"r_match={rep.rootfs_match} errs={rep.errors}"
        )
        assert rep.ok, f"Validation failed for {b.display_label()}: {rep.errors}"
        assert rep.kernel_match and rep.rootfs_match

    # Test 80MiB raw slicing produces exact byte-for-byte match with V5R14 triplet!
    raw14 = next(b for b in bundles if b.source_kind == "raw80" and "V5R14" in b.version_tag)
    with tempfile.TemporaryDirectory() as td:
        k_p, r_p, h_p = materialize_bundle_parts(raw14, Path(td))
        assert k_p and r_p and h_p
        assert k_p.read_bytes() == (rel / "B-kernel-2258-V5R13.bin").read_bytes()
        assert r_p.read_bytes() == (rel / "B-root-2258-V5R14.bin").read_bytes()
        assert h_p.read_bytes() == (rel / "B-header-LAST-2258-V5R14.bin").read_bytes()
        print("[TEST] 80MiB raw slicing matches V5R14 Kernel + RootFS + Header byte-for-byte: PASS")

    # Test header dwVersionSerialNumber adaptation & CRC32 recalculation
    orig_hdr = (rel / "B-header-LAST-2258-V5R14.bin").read_bytes()
    h0 = parse_header_bytes(orig_hdr)
    assert h0.is_valid and h0.version_serial == 4

    # Case 1: A=3 < B=4 -> unchanged
    h_same, ser1, bumped1 = adapt_header_serial(orig_hdr, a_serial=3)
    assert not bumped1 and ser1 == 4 and h_same == orig_hdr

    # Case 2: A=7 >= B=4 -> bumped to 8, outer CRC32 valid, inner CRC32 untouched
    h_bump, ser2, bumped2 = adapt_header_serial(orig_hdr, a_serial=7)
    assert bumped2 and ser2 == 8
    hb = parse_header_bytes(h_bump)
    assert hb.is_valid and hb.version_serial == 8
    assert hb.inner_crc32_stored == h0.inner_crc32_stored
    assert hb.outer_crc32_stored == hb.outer_crc32_calc
    print(f"[TEST] Serial adaptation A=7 -> B={hb.version_serial}, new outer CRC32={hb.outer_crc32_stored:08x}: PASS")

    # Test embedded ARM64 flasher exists and is valid ELF64 AArch64
    bin_path = get_embedded_flasher_path()
    elf = bin_path.read_bytes()
    assert elf[:4] == b"\x7fELF" and elf[4] == 2 and struct.unpack_from("<H", elf, 18)[0] == 183
    print(f"[TEST] Embedded static ARM64 flasher verified: {bin_path} ({len(elf):,} bytes)")

    print("ALL ENGINE TESTS PASSED!")


if __name__ == "__main__":
    main()
