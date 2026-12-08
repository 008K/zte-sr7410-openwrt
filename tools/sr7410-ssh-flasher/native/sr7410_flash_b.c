/*
 * sr7410_flash_b.c - Atomic Header-Last SPI-NAND B-Slot Flasher for ZTE SR7410
 *
 * SAFETY INVARIANTS:
 *   - NEVER opens /dev/mtd0../dev/mtd6 for writing. Stock A-slot (mtd6) is READ-ONLY.
 *   - NEVER touches B-slot U-Boot prefix [0x0000000, 0x0180000) of /dev/mtd7.
 *   - Hard gates: mtd7 geometry (80MiB / 128KiB), active slot != B (0x05800000),
 *     B-prefix CRC32 == 0xc605f32e, zero bad blocks in target extents.
 *   - Strict Header-Last transaction:
 *       1) Erase old B header (+0x3be0000) -> power loss safely falls back to Stock A.
 *       2) Erase + Write + Read-back CRC32 verify Kernel (+0x180000, 0x520000).
 *       3) Erase (0x3540000) + Write + Read-back CRC32 verify RootFS (+0x6a0000).
 *       4) Optional Overlay erase (+0x3c00000, 0x1400000).
 *       5) Re-verify B U-Boot prefix CRC32 == 0xc605f32e (zero drift).
 *       6) Adapt dwVersionSerialNumber (> A-slot serial), update CRC32 @0x1fc,
 *          write B header (+0x3be0000) & read-back verify (erase header on failure!).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* Linux MTD UAPI definitions (identical across aarch64 kernels) */
struct erase_info_user {
    uint32_t start;
    uint32_t length;
};

struct mtd_info_user {
    uint8_t  type;
    uint32_t flags;
    uint32_t size;
    uint32_t erasesize;
    uint32_t writesize;
    uint32_t oobsize;
    uint64_t padding;
};

#define MEMGETINFO      _IOR('M', 1, struct mtd_info_user)
#define MEMERASE        _IOW('M', 2, struct erase_info_user)
#define MEMGETBADBLOCK  _IOW('M', 11, int64_t)

/* ZTE SR7410 V1.0.0.6B3.8000 B-slot geometry inside /dev/mtd7 ("kernel2") */
#define MTD_SLOT_SIZE           0x05000000u  /* 80 MiB */
#define EB_SIZE                 0x00020000u  /* 128 KiB */
#define OFF_PREFIX              0x00000000u
#define LEN_PREFIX              0x00180000u  /* 1.5 MiB */
#define OFF_KERNEL              0x00180000u
#define LEN_KERNEL              0x00520000u  /* 5.125 MiB (41 blocks) */
#define OFF_ROOTFS              0x006a0000u
#define LEN_ROOTFS_MAX          0x03540000u  /* 53.25 MiB (426 blocks) */
#define OFF_HEADER              0x03be0000u
#define LEN_HEADER              0x00020000u  /* 128 KiB (1 block) */
#define OFF_OVERLAY             0x03c00000u
#define LEN_OVERLAY             0x01400000u  /* 20 MiB (160 blocks) */

#define EXPECTED_PREFIX_CRC32   0xc605f32eu

static uint32_t crc_table[256];
static int crc_ready = 0;

static void crc32_init(void) {
    if (crc_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        }
        crc_table[i] = c;
    }
    crc_ready = 1;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
    crc32_init();
    uint32_t c = crc ^ 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        c = crc_table[(c ^ buf[i]) & 0xffu] ^ (c >> 8);
    }
    return c ^ 0xffffffffu;
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void emit_progress(const char *stage, uint32_t done, uint32_t total, const char *detail) {
    printf("PROGRESS|%s|%u|%u|%s\n", stage, done, total, detail ? detail : "");
    fflush(stdout);
}

static int pread_full(int fd, uint8_t *buf, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, buf + done, len - done, off + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int pwrite_full(int fd, const uint8_t *buf, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, buf + done, len - done, off + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int read_text_file(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    return (int)n;
}

static int parse_hex_field(const char *text, const char *key, uint32_t *out) {
    const char *p = strstr(text, key);
    if (!p) return -1;
    p += strlen(key);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '=') p++;
    char *endp = NULL;
    unsigned long val = strtoul(p, &endp, 0);
    if (endp == p) return -1;
    *out = (uint32_t)val;
    return 0;
}

static int verify_proc_mtd_stock(int *has_mtd6, int *has_mtd7) {
    char buf[4096];
    *has_mtd6 = 0;
    *has_mtd7 = 0;
    if (read_text_file("/proc/mtd", buf, sizeof(buf)) < 0) return -1;
    if (strstr(buf, "mtd6: 05000000 00020000 \"kernel1\"")) *has_mtd6 = 1;
    if (strstr(buf, "mtd7: 05000000 00020000 \"kernel2\"")) *has_mtd7 = 1;
    return 0;
}

static int scan_bad_blocks(int fd, uint32_t start, uint32_t len, uint32_t *first_bad) {
    int bad_cnt = 0;
    for (uint32_t off = start; off < start + len; off += EB_SIZE) {
        int64_t pos = (int64_t)off;
        int rc = ioctl(fd, MEMGETBADBLOCK, &pos);
        if (rc < 0) return -1;
        if (rc > 0) {
            if (bad_cnt == 0 && first_bad) *first_bad = off;
            bad_cnt++;
        }
    }
    return bad_cnt;
}

static int read_mtd_crc(int fd, uint32_t off, uint32_t len, uint32_t *crc_out, const char *stage) {
    uint8_t *buf = (uint8_t *)malloc(EB_SIZE);
    if (!buf) return -1;
    uint32_t crc = 0;
    uint32_t blocks = len / EB_SIZE;
    for (uint32_t i = 0; i < blocks; i++) {
        if (pread_full(fd, buf, EB_SIZE, (off_t)(off + i * EB_SIZE)) < 0) {
            free(buf);
            return -1;
        }
        crc = crc32_update(crc, buf, EB_SIZE);
        if (stage && (i == blocks - 1 || (i % 16) == 0)) {
            emit_progress(stage, i + 1, blocks, "verifying");
        }
    }
    free(buf);
    *crc_out = crc;
    return 0;
}

static int read_mtd_rootfs_full_crc(int fd, uint32_t *crc_out) {
    return read_mtd_crc(fd, OFF_ROOTFS, LEN_ROOTFS_MAX, crc_out, NULL);
}

static int read_mtd_kernel_payload_crc(int fd, uint32_t klen, uint32_t *crc_out) {
    if (klen == 0 || klen + 0x20u > LEN_KERNEL) return -1;
    uint8_t *buf = (uint8_t *)malloc(EB_SIZE);
    if (!buf) return -1;
    uint32_t crc = 0;
    uint32_t rem = klen;
    uint32_t cur = OFF_KERNEL + 0x20u;
    while (rem > 0) {
        size_t chunk = rem > EB_SIZE ? EB_SIZE : rem;
        if (pread_full(fd, buf, chunk, (off_t)cur) < 0) {
            free(buf);
            return -1;
        }
        crc = crc32_update(crc, buf, chunk);
        cur += (uint32_t)chunk;
        rem -= (uint32_t)chunk;
    }
    free(buf);
    *crc_out = crc;
    return 0;
}

static int erase_region(int fd, uint32_t start, uint32_t len, const char *stage) {
    if ((start % EB_SIZE) != 0 || (len % EB_SIZE) != 0) return -1;
    uint32_t blocks = len / EB_SIZE;
    for (uint32_t i = 0; i < blocks; i++) {
        uint32_t off = start + i * EB_SIZE;
        struct erase_info_user ei;
        ei.start = off;
        ei.length = EB_SIZE;
        if (ioctl(fd, MEMERASE, &ei) < 0) {
            fprintf(stderr, "ERROR: MEMERASE failed at 0x%07x: %s\n", off, strerror(errno));
            return -1;
        }
        if (stage && (i == blocks - 1 || (i % 16) == 0)) {
            emit_progress(stage, i + 1, blocks, "erasing");
        }
    }
    return 0;
}

static int validate_header_buf(const uint8_t *h, uint32_t *out_serial,
                               uint32_t *out_klen, uint32_t *out_kcrc,
                               uint32_t *out_rlen, uint32_t *out_rcrc) {
    if (memcmp(h + 0x6c, "ZXSLC SR7410", 12) != 0) {
        fprintf(stderr, "ERROR: Header board magic mismatch (expected ZXSLC SR7410)\n");
        return -1;
    }
    uint32_t c_a4 = rd_le32(h + 0xa4);
    uint32_t calc_a4 = crc32_update(0, h, 0xa4);
    if (c_a4 != calc_a4) {
        fprintf(stderr, "ERROR: Header inner CRC32 @0xa4 mismatch (stored=%08x calc=%08x)\n", c_a4, calc_a4);
        return -1;
    }
    uint32_t c_1fc = rd_le32(h + 0x1fc);
    uint32_t calc_1fc = crc32_update(0, h, 0x1fc);
    if (c_1fc != calc_1fc) {
        fprintf(stderr, "ERROR: Header outer CRC32 @0x1fc mismatch (stored=%08x calc=%08x)\n", c_1fc, calc_1fc);
        return -1;
    }
    uint32_t uboot_crc = rd_le32(h + 0x98);
    if (uboot_crc != EXPECTED_PREFIX_CRC32) {
        fprintf(stderr, "ERROR: Header prefix CRC32 @0x98=%08x != %08x\n", uboot_crc, EXPECTED_PREFIX_CRC32);
        return -1;
    }
    if (out_serial) *out_serial = rd_le32(h + 0x1f4);
    if (out_klen) *out_klen = rd_le32(h + 0x34);
    if (out_kcrc) *out_kcrc = rd_le32(h + 0x3c);
    if (out_rlen) *out_rlen = rd_le32(h + 0x40);
    if (out_rcrc) *out_rcrc = rd_le32(h + 0x48);
    return 0;
}

static int verify_local_kernel_file(const char *path, uint32_t expect_klen, uint32_t expect_kcrc, uint32_t *full_crc_out) {
    struct stat st;
    if (stat(path, &st) < 0 || (uint64_t)st.st_size != LEN_KERNEL) {
        fprintf(stderr, "ERROR: Kernel file size must be 0x%x (5373952) bytes\n", LEN_KERNEL);
        return -1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open kernel"); return -1; }
    uint8_t *buf = (uint8_t *)malloc(EB_SIZE);
    if (!buf) { close(fd); return -1; }

    uint32_t full_crc = 0;
    uint32_t payload_crc = 0;
    uint32_t offset = 0;
    while (offset < LEN_KERNEL) {
        if (pread_full(fd, buf, EB_SIZE, (off_t)offset) < 0) {
            free(buf); close(fd); return -1;
        }
        full_crc = crc32_update(full_crc, buf, EB_SIZE);
        uint32_t p_start = 0x20u;
        uint32_t p_end = 0x20u + expect_klen;
        uint32_t blk_start = offset;
        uint32_t blk_end = offset + EB_SIZE;
        uint32_t ov_start = blk_start > p_start ? blk_start : p_start;
        uint32_t ov_end = blk_end < p_end ? blk_end : p_end;
        if (ov_end > ov_start) {
            payload_crc = crc32_update(payload_crc, buf + (ov_start - blk_start), ov_end - ov_start);
        }
        offset += EB_SIZE;
    }
    free(buf);
    close(fd);
    if (payload_crc != expect_kcrc) {
        fprintf(stderr, "ERROR: Kernel payload CRC32 mismatch (file=%08x header=%08x)\n", payload_crc, expect_kcrc);
        return -1;
    }
    if (full_crc_out) *full_crc_out = full_crc;
    return 0;
}

static int verify_local_rootfs_file(const char *path, uint32_t expect_rlen, uint32_t expect_rcrc,
                                    uint32_t *file_len_out, uint32_t *file_crc_out) {
    struct stat st;
    if (stat(path, &st) < 0) { perror("stat rootfs"); return -1; }
    uint64_t sz = (uint64_t)st.st_size;
    if (sz == 0 || sz > LEN_ROOTFS_MAX || (sz % EB_SIZE) != 0) {
        fprintf(stderr, "ERROR: RootFS size 0x%llx invalid (must be 128KiB aligned and <= 0x%x)\n",
                (unsigned long long)sz, LEN_ROOTFS_MAX);
        return -1;
    }
    if (expect_rlen != LEN_ROOTFS_MAX) {
        fprintf(stderr, "ERROR: Header rootfs len 0x%x != 0x%x\n", expect_rlen, LEN_ROOTFS_MAX);
        return -1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open rootfs"); return -1; }
    uint8_t *buf = (uint8_t *)malloc(EB_SIZE);
    if (!buf) { close(fd); return -1; }

    uint32_t file_crc = 0;
    for (uint32_t off = 0; off < (uint32_t)sz; off += EB_SIZE) {
        if (pread_full(fd, buf, EB_SIZE, (off_t)off) < 0) {
            free(buf); close(fd); return -1;
        }
        if (off == 0 && memcmp(buf, "hsqs", 4) != 0) {
            fprintf(stderr, "ERROR: RootFS does not start with SquashFS magic 'hsqs'\n");
            free(buf); close(fd); return -1;
        }
        file_crc = crc32_update(file_crc, buf, EB_SIZE);
    }
    close(fd);

    uint32_t padded_crc = file_crc;
    memset(buf, 0xff, EB_SIZE);
    for (uint32_t off = (uint32_t)sz; off < LEN_ROOTFS_MAX; off += EB_SIZE) {
        padded_crc = crc32_update(padded_crc, buf, EB_SIZE);
    }
    free(buf);

    if (padded_crc != expect_rcrc) {
        fprintf(stderr, "ERROR: RootFS padded CRC32 mismatch (file_padded=%08x header=%08x)\n",
                padded_crc, expect_rcrc);
        return -1;
    }
    if (file_len_out) *file_len_out = (uint32_t)sz;
    if (file_crc_out) *file_crc_out = file_crc;
    return 0;
}

static int write_file_to_mtd(int fd_mtd, const char *path, uint32_t mtd_off,
                             uint32_t erase_len, uint32_t expect_file_crc,
                             const char *stage_erase, const char *stage_write, const char *stage_verify) {
    struct stat st;
    if (stat(path, &st) < 0) { perror("stat"); return -1; }
    uint32_t write_len = (uint32_t)st.st_size;
    if ((write_len % EB_SIZE) != 0 || write_len > erase_len) return -1;

    if (erase_region(fd_mtd, mtd_off, erase_len, stage_erase) < 0) return -1;

    int in = open(path, O_RDONLY);
    if (in < 0) { perror("open input"); return -1; }
    uint8_t *buf = (uint8_t *)malloc(EB_SIZE);
    if (!buf) { close(in); return -1; }

    uint32_t blocks = write_len / EB_SIZE;
    for (uint32_t i = 0; i < blocks; i++) {
        if (pread_full(in, buf, EB_SIZE, (off_t)(i * EB_SIZE)) < 0) {
            fprintf(stderr, "ERROR: read input failed at block %u\n", i);
            free(buf); close(in); return -1;
        }
        if (pwrite_full(fd_mtd, buf, EB_SIZE, (off_t)(mtd_off + i * EB_SIZE)) < 0) {
            fprintf(stderr, "ERROR: pwrite MTD failed at 0x%07x: %s\n", mtd_off + i * EB_SIZE, strerror(errno));
            free(buf); close(in); return -1;
        }
        if (i == blocks - 1 || (i % 8) == 0) {
            emit_progress(stage_write, i + 1, blocks, "writing");
        }
    }
    free(buf);
    close(in);

    uint32_t rd_crc = 0;
    if (read_mtd_crc(fd_mtd, mtd_off, write_len, &rd_crc, stage_verify) < 0) {
        fprintf(stderr, "ERROR: read-back verify failed at 0x%07x\n", mtd_off);
        return -1;
    }
    if (rd_crc != expect_file_crc) {
        fprintf(stderr, "ERROR: CRC32 verify mismatch at 0x%07x (want=%08x read=%08x)\n",
                mtd_off, expect_file_crc, rd_crc);
        return -1;
    }
    printf("PASS: 0x%07x len=0x%07x crc32=%08x\n", mtd_off, write_len, rd_crc);
    fflush(stdout);
    return 0;
}

static int commit_adapted_header(int fd_mtd7, int fd_mtd6, const uint8_t *orig_hdr) {
    uint8_t a_hdr[0x200];
    if (pread_full(fd_mtd6, a_hdr, sizeof(a_hdr), (off_t)OFF_HEADER) < 0) {
        fprintf(stderr, "ERROR: failed to read Stock A-slot header from /dev/mtd6\n");
        return -1;
    }
    uint32_t a_serial = rd_le32(a_hdr + 0x1f4);

    uint8_t *b_hdr = (uint8_t *)malloc(LEN_HEADER);
    if (!b_hdr) return -1;
    memcpy(b_hdr, orig_hdr, LEN_HEADER);

    uint32_t b_serial = rd_le32(b_hdr + 0x1f4);
    if (a_serial >= b_serial) {
        uint32_t old_s = b_serial;
        b_serial = a_serial + 1;
        wr_le32(b_hdr + 0x1f4, b_serial);
        uint32_t new_crc = crc32_update(0, b_hdr, 0x1fc);
        wr_le32(b_hdr + 0x1fc, new_crc);
        printf("INFO: bumped B dwVersionSerialNumber %u -> %u (A=%u), new hdr_crc=%08x\n",
               old_s, b_serial, a_serial, new_crc);
    } else {
        printf("INFO: keeping B dwVersionSerialNumber=%u (A=%u)\n", b_serial, a_serial);
    }

    uint32_t want_crc = crc32_update(0, b_hdr, LEN_HEADER);
    emit_progress("commit_header", 0, 1, "writing");
    if (pwrite_full(fd_mtd7, b_hdr, LEN_HEADER, (off_t)OFF_HEADER) < 0) {
        fprintf(stderr, "ERROR: header write failed, rolling back header erase!\n");
        erase_region(fd_mtd7, OFF_HEADER, LEN_HEADER, NULL);
        free(b_hdr);
        return -1;
    }
    free(b_hdr);

    uint32_t rd_crc = 0;
    if (read_mtd_crc(fd_mtd7, OFF_HEADER, LEN_HEADER, &rd_crc, NULL) < 0 || rd_crc != want_crc) {
        fprintf(stderr, "ERROR: header read-back mismatch (want=%08x got=%08x), rolling back header erase!\n",
                want_crc, rd_crc);
        erase_region(fd_mtd7, OFF_HEADER, LEN_HEADER, NULL);
        return -1;
    }
    emit_progress("commit_header", 1, 1, "verified");
    printf("PASS: header committed at 0x%07x crc32=%08x serial=%u\n", OFF_HEADER, rd_crc, b_serial);
    fflush(stdout);
    return 0;
}

static int cmd_probe(void) {
    int has_mtd6 = 0, has_mtd7 = 0;
    verify_proc_mtd_stock(&has_mtd6, &has_mtd7);

    char vs[2048] = {0};
    int has_vs = (read_text_file("/proc/zte/verinfo/versionstates", vs, sizeof(vs)) > 0);
    uint32_t cur_phy = 0, cur_hdr = 0, back_phy = 0;
    int got_cur_phy = has_vs && (parse_hex_field(vs, "currentverphyaddr", &cur_phy) == 0);
    int got_cur_hdr = has_vs && (parse_hex_field(vs, "curverheaderaddr", &cur_hdr) == 0);
    if (has_vs) parse_hex_field(vs, "backverphyaddr", &back_phy);

    char softver[128] = {0}, hardver[128] = {0};
    if (read_text_file("/proc/zte/verinfo/softVersion", softver, sizeof(softver)) > 0) {
        softver[strcspn(softver, "\r\n")] = '\0';
    }
    if (read_text_file("/proc/zte/verinfo/hardVersion", hardver, sizeof(hardver)) > 0) {
        hardver[strcspn(hardver, "\r\n")] = '\0';
    }

    int active_slot_b = 0;
    const char *active_slot = "unknown";
    if (got_cur_phy) {
        if (cur_phy == 0x00800000u) active_slot = "A";
        else if (cur_phy == 0x05800000u) { active_slot = "B"; active_slot_b = 1; }
    } else if (got_cur_hdr) {
        if (cur_hdr == 0x043e0000u) active_slot = "A";
        else if (cur_hdr == 0x093e0000u) { active_slot = "B"; active_slot_b = 1; }
    }

    struct mtd_info_user mi;
    memset(&mi, 0, sizeof(mi));
    int fd6 = open("/dev/mtd6", O_RDONLY);
    int fd7 = open("/dev/mtd7", O_RDONLY);
    int mtd7_ok = 0;
    uint32_t prefix_crc = 0;
    int prefix_ok = 0;
    int bad_blocks = -1;
    uint32_t first_bad = 0;
    uint32_t a_serial = 0, b_serial = 0;
    int a_hdr_valid = 0, b_hdr_valid = 0;

    if (fd7 >= 0 && ioctl(fd7, MEMGETINFO, &mi) == 0) {
        if (mi.size == MTD_SLOT_SIZE && mi.erasesize == EB_SIZE) {
            mtd7_ok = 1;
            if (read_mtd_crc(fd7, OFF_PREFIX, LEN_PREFIX, &prefix_crc, NULL) == 0) {
                prefix_ok = (prefix_crc == EXPECTED_PREFIX_CRC32);
            }
            bad_blocks = scan_bad_blocks(fd7, 0, MTD_SLOT_SIZE, &first_bad);
            uint8_t bh[0x200];
            if (pread_full(fd7, bh, sizeof(bh), (off_t)OFF_HEADER) == 0) {
                if (crc32_update(0, bh, 0x1fc) == rd_le32(bh + 0x1fc)) {
                    b_hdr_valid = 1;
                    b_serial = rd_le32(bh + 0x1f4);
                }
            }
        }
    }
    if (fd6 >= 0) {
        uint8_t ah[0x200];
        if (pread_full(fd6, ah, sizeof(ah), (off_t)OFF_HEADER) == 0) {
            if (crc32_update(0, ah, 0x1fc) == rd_le32(ah + 0x1fc)) {
                a_hdr_valid = 1;
                a_serial = rd_le32(ah + 0x1f4);
            }
        }
    }
    if (fd6 >= 0) close(fd6);
    if (fd7 >= 0) close(fd7);

    printf("{\"has_mtd6_kernel1\":%s,\"has_mtd7_kernel2\":%s,"
           "\"soft_version\":\"%s\",\"hard_version\":\"%s\","
           "\"active_slot\":\"%s\",\"active_slot_b\":%s,"
           "\"cur_phy\":\"0x%08x\",\"cur_hdr\":\"0x%08x\","
           "\"mtd7_size\":\"0x%08x\",\"mtd7_erasesize\":\"0x%08x\",\"mtd7_geometry_ok\":%s,"
           "\"b_prefix_crc32\":\"%08x\",\"b_prefix_ok\":%s,"
           "\"mtd7_bad_blocks\":%d,\"first_bad_off\":\"0x%08x\","
           "\"a_header_valid\":%s,\"a_serial\":%u,"
           "\"b_header_valid\":%s,\"b_serial\":%u}\n",
           has_mtd6 ? "true" : "false",
           has_mtd7 ? "true" : "false",
           softver, hardver,
           active_slot, active_slot_b ? "true" : "false",
           cur_phy, cur_hdr,
           mi.size, mi.erasesize, mtd7_ok ? "true" : "false",
           prefix_crc, prefix_ok ? "true" : "false",
           bad_blocks, first_bad,
           a_hdr_valid ? "true" : "false", a_serial,
           b_hdr_valid ? "true" : "false", b_serial);
    return 0;
}

static int open_and_gate_stock_b(int *fd6_out, int *fd7_out, int writable) {
    int has_mtd6 = 0, has_mtd7 = 0;
    if (verify_proc_mtd_stock(&has_mtd6, &has_mtd7) < 0 || !has_mtd6 || !has_mtd7) {
        fprintf(stderr, "ABORT: /proc/mtd does not match stock V1.0.0.6B3.8000 (mtd6=kernel1, mtd7=kernel2 80MiB)\n");
        return -1;
    }

    char vs[2048] = {0};
    if (read_text_file("/proc/zte/verinfo/versionstates", vs, sizeof(vs)) <= 0) {
        fprintf(stderr, "ABORT: cannot read /proc/zte/verinfo/versionstates\n");
        return -1;
    }
    uint32_t cur_phy = 0, cur_hdr = 0;
    int got_phy = (parse_hex_field(vs, "currentverphyaddr", &cur_phy) == 0);
    int got_hdr = (parse_hex_field(vs, "curverheaderaddr", &cur_hdr) == 0);
    if (!got_phy && !got_hdr) {
        fprintf(stderr, "ABORT: cannot parse currentverphyaddr/curverheaderaddr from versionstates\n");
        return -1;
    }
    if ((got_phy && cur_phy != 0x00800000u) || (got_hdr && cur_hdr != 0x043e0000u)) {
        fprintf(stderr, "ABORT: Router is NOT running on Stock A-slot (cur_phy=0x%08x cur_hdr=0x%08x)! Refusing to write B-slot in-place.\n",
                cur_phy, cur_hdr);
        return -1;
    }

    int fd6 = open("/dev/mtd6", O_RDONLY);
    int fd7 = open("/dev/mtd7", writable ? (O_RDWR | O_SYNC) : O_RDONLY);
    if (fd6 < 0 || fd7 < 0) {
        fprintf(stderr, "ABORT: failed to open /dev/mtd6 (RO) or /dev/mtd7: %s\n", strerror(errno));
        if (fd6 >= 0) close(fd6);
        if (fd7 >= 0) close(fd7);
        return -1;
    }

    struct mtd_info_user mi;
    if (ioctl(fd7, MEMGETINFO, &mi) < 0 || mi.size != MTD_SLOT_SIZE || mi.erasesize != EB_SIZE) {
        fprintf(stderr, "ABORT: /dev/mtd7 geometry mismatch (size=0x%x eb=0x%x)\n", mi.size, mi.erasesize);
        close(fd6); close(fd7);
        return -1;
    }

    uint32_t prefix_crc = 0;
    if (read_mtd_crc(fd7, OFF_PREFIX, LEN_PREFIX, &prefix_crc, NULL) < 0 || prefix_crc != EXPECTED_PREFIX_CRC32) {
        fprintf(stderr, "ABORT: B-slot U-Boot prefix CRC32=%08x != expected %08x\n",
                prefix_crc, EXPECTED_PREFIX_CRC32);
        close(fd6); close(fd7);
        return -1;
    }

    uint32_t first_bad = 0;
    int bad = scan_bad_blocks(fd7, OFF_PREFIX, MTD_SLOT_SIZE, &first_bad);
    if (bad != 0) {
        fprintf(stderr, "ABORT: found %d bad block(s) in /dev/mtd7 (first at 0x%07x). Conservative safety stop!\n",
                bad, first_bad);
        close(fd6); close(fd7);
        return -1;
    }

    *fd6_out = fd6;
    *fd7_out = fd7;
    return 0;
}

static int cmd_flash(const char *kpath, const char *rpath, const char *hpath,
                     int skip_kernel, int keep_overlay, int dry_run) {
    if (!hpath || !rpath || (!skip_kernel && !kpath)) {
        fprintf(stderr, "Usage: sr7410_flash_b flash --header <h> --root <r> [--kernel <k>] [--skip-kernel] [--keep-overlay] [--dry-run]\n");
        return 1;
    }

    emit_progress("gate", 0, 1, "validating local firmware files");
    uint8_t *hdr_buf = (uint8_t *)malloc(LEN_HEADER);
    if (!hdr_buf) return 1;
    int hfd = open(hpath, O_RDONLY);
    if (hfd < 0 || pread_full(hfd, hdr_buf, LEN_HEADER, 0) < 0) {
        fprintf(stderr, "ERROR: cannot read 128KiB header file %s\n", hpath);
        if (hfd >= 0) close(hfd);
        free(hdr_buf);
        return 1;
    }
    close(hfd);

    uint32_t h_serial = 0, klen = 0, kcrc = 0, rlen = 0, rcrc = 0;
    if (validate_header_buf(hdr_buf, &h_serial, &klen, &kcrc, &rlen, &rcrc) < 0) {
        free(hdr_buf);
        return 1;
    }

    uint32_t k_full_crc = 0;
    if (!skip_kernel) {
        if (verify_local_kernel_file(kpath, klen, kcrc, &k_full_crc) < 0) {
            free(hdr_buf);
            return 1;
        }
    }
    uint32_t r_file_len = 0, r_file_crc = 0;
    if (verify_local_rootfs_file(rpath, rlen, rcrc, &r_file_len, &r_file_crc) < 0) {
        free(hdr_buf);
        return 1;
    }

    int fd6 = -1, fd7 = -1;
    if (open_and_gate_stock_b(&fd6, &fd7, !dry_run) < 0) {
        free(hdr_buf);
        return 1;
    }

    if (skip_kernel) {
        uint32_t flash_kcrc = 0;
        if (read_mtd_kernel_payload_crc(fd7, klen, &flash_kcrc) < 0 || flash_kcrc != kcrc) {
            fprintf(stderr, "ABORT: --skip-kernel requested, but on-flash kernel CRC32=%08x != header %08x! Use full flash.\n",
                    flash_kcrc, kcrc);
            close(fd6); close(fd7); free(hdr_buf);
            return 1;
        }
        printf("PASS: on-flash kernel matches header (crc32=%08x), safe to skip kernel write\n", flash_kcrc);
    }

    emit_progress("gate", 1, 1, "all safety gates passed");
    printf("GATE_PASS: active=A mtd7=80MiB prefix=%08x bad_blocks=0\n", EXPECTED_PREFIX_CRC32);
    fflush(stdout);

    if (dry_run) {
        printf("DRYRUN_OK: all files and NAND safety gates verified; zero flash bytes modified.\n");
        close(fd6); close(fd7); free(hdr_buf);
        return 0;
    }

    emit_progress("invalidate_header", 0, 1, "erasing old B header");
    if (erase_region(fd7, OFF_HEADER, LEN_HEADER, NULL) < 0) goto fail;
    emit_progress("invalidate_header", 1, 1, "old B header invalidated");
    printf("PASS: old B header invalidated at 0x%07x\n", OFF_HEADER);

    if (!skip_kernel) {
        if (write_file_to_mtd(fd7, kpath, OFF_KERNEL, LEN_KERNEL, k_full_crc,
                              "kernel_erase", "kernel_write", "kernel_verify") < 0) goto fail;
    }

    if (write_file_to_mtd(fd7, rpath, OFF_ROOTFS, LEN_ROOTFS_MAX, r_file_crc,
                          "rootfs_erase", "rootfs_write", "rootfs_verify") < 0) goto fail;

    if (!keep_overlay) {
        if (erase_region(fd7, OFF_OVERLAY, LEN_OVERLAY, "overlay_erase") < 0) goto fail;
        printf("PASS: overlay erased at 0x%07x len=0x%07x\n", OFF_OVERLAY, LEN_OVERLAY);
    } else {
        printf("INFO: keeping existing B-slot overlay at 0x%07x\n", OFF_OVERLAY);
    }

    uint32_t prefix_chk = 0;
    if (read_mtd_crc(fd7, OFF_PREFIX, LEN_PREFIX, &prefix_chk, NULL) < 0 || prefix_chk != EXPECTED_PREFIX_CRC32) {
        fprintf(stderr, "ABORT: B-slot U-Boot prefix drifted (%08x != %08x)! Header NOT committed.\n",
                prefix_chk, EXPECTED_PREFIX_CRC32);
        goto fail;
    }
    printf("PASS: B U-Boot prefix integrity re-verified (%08x)\n", prefix_chk);

    if (commit_adapted_header(fd7, fd6, hdr_buf) < 0) goto fail;

    sync();
    printf("FLASH_COMPLETE: All steps verified! Unplug power for 8-10s for cold boot.\n");
    fflush(stdout);
    close(fd6); close(fd7); free(hdr_buf);
    return 0;

fail:
    close(fd6); close(fd7); free(hdr_buf);
    return 1;
}

static int cmd_activate_header(const char *hpath, int dry_run) {
    if (!hpath) {
        fprintf(stderr, "Usage: sr7410_flash_b activate-header --header <h> [--dry-run]\n");
        return 1;
    }
    uint8_t *hdr_buf = (uint8_t *)malloc(LEN_HEADER);
    if (!hdr_buf) return 1;
    int hfd = open(hpath, O_RDONLY);
    if (hfd < 0 || pread_full(hfd, hdr_buf, LEN_HEADER, 0) < 0) {
        fprintf(stderr, "ERROR: cannot read 128KiB header file %s\n", hpath);
        if (hfd >= 0) close(hfd);
        free(hdr_buf);
        return 1;
    }
    close(hfd);

    uint32_t h_serial = 0, klen = 0, kcrc = 0, rlen = 0, rcrc = 0;
    if (validate_header_buf(hdr_buf, &h_serial, &klen, &kcrc, &rlen, &rcrc) < 0) {
        free(hdr_buf);
        return 1;
    }

    int fd6 = -1, fd7 = -1;
    if (open_and_gate_stock_b(&fd6, &fd7, !dry_run) < 0) {
        free(hdr_buf);
        return 1;
    }

    emit_progress("verify_existing", 0, 2, "checking on-flash kernel");
    uint32_t flash_kcrc = 0, flash_rcrc = 0;
    if (read_mtd_kernel_payload_crc(fd7, klen, &flash_kcrc) < 0 || flash_kcrc != kcrc) {
        fprintf(stderr, "ABORT: on-flash B kernel CRC32=%08x != header %08x. Cannot quick-activate; run full flash.\n",
                flash_kcrc, kcrc);
        close(fd6); close(fd7); free(hdr_buf);
        return 1;
    }
    emit_progress("verify_existing", 1, 2, "checking on-flash rootfs");
    if (read_mtd_rootfs_full_crc(fd7, &flash_rcrc) < 0 || flash_rcrc != rcrc) {
        fprintf(stderr, "ABORT: on-flash B rootfs CRC32=%08x != header %08x. Cannot quick-activate; run full flash.\n",
                flash_rcrc, rcrc);
        close(fd6); close(fd7); free(hdr_buf);
        return 1;
    }
    emit_progress("verify_existing", 2, 2, "existing B-slot intact");
    printf("PASS: existing B-slot kernel (%08x) and rootfs (%08x) intact on flash!\n", flash_kcrc, flash_rcrc);

    if (dry_run) {
        printf("DRYRUN_OK: header matches existing B-slot flash.\n");
        close(fd6); close(fd7); free(hdr_buf);
        return 0;
    }

    if (erase_region(fd7, OFF_HEADER, LEN_HEADER, NULL) < 0 ||
        commit_adapted_header(fd7, fd6, hdr_buf) < 0) {
        close(fd6); close(fd7); free(hdr_buf);
        return 1;
    }
    sync();
    printf("FLASH_COMPLETE: B-slot header restored! Unplug power for 8-10s for cold boot.\n");
    fflush(stdout);
    close(fd6); close(fd7); free(hdr_buf);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <probe|flash|activate-header> [options]\n", argv[0]);
        return 1;
    }
    if (strcmp(argv[1], "probe") == 0) {
        return cmd_probe();
    }
    if (strcmp(argv[1], "flash") == 0) {
        const char *kpath = NULL, *rpath = NULL, *hpath = NULL;
        int skip_kernel = 0, keep_overlay = 0, dry_run = 0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--kernel") == 0 && i + 1 < argc) kpath = argv[++i];
            else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) rpath = argv[++i];
            else if (strcmp(argv[i], "--header") == 0 && i + 1 < argc) hpath = argv[++i];
            else if (strcmp(argv[i], "--skip-kernel") == 0) skip_kernel = 1;
            else if (strcmp(argv[i], "--keep-overlay") == 0) keep_overlay = 1;
            else if (strcmp(argv[i], "--dry-run") == 0) dry_run = 1;
        }
        return cmd_flash(kpath, rpath, hpath, skip_kernel, keep_overlay, dry_run);
    }
    if (strcmp(argv[1], "activate-header") == 0) {
        const char *hpath = NULL;
        int dry_run = 0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--header") == 0 && i + 1 < argc) hpath = argv[++i];
            else if (strcmp(argv[i], "--dry-run") == 0) dry_run = 1;
        }
        return cmd_activate_header(hpath, dry_run);
    }
    fprintf(stderr, "Unknown command: %s\n", argv[1]);
    return 1;
}
