#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mtd/mtd-user.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
    static uint32_t tbl[256];
    static int init = 0;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int j = 0; j < 8; j++)
                c = (c & 1) ? ((c >> 1) ^ 0xEDB88320U) : (c >> 1);
            tbl[i] = c;
        }
        init = 1;
    }
    for (size_t i = 0; i < len; i++)
        crc = tbl[(crc ^ buf[i]) & 0xFFU] ^ (crc >> 8);
    return crc;
}

static uint32_t crc32_calc(const uint8_t *buf, size_t len) {
    return crc32_update(0xFFFFFFFFU, buf, len) ^ 0xFFFFFFFFU;
}

static int is_bad(int fd, uint64_t off) {
    loff_t o = (loff_t)off;
    int r = ioctl(fd, MEMGETBADBLOCK, &o);
    if (r < 0) return -1;
    return r > 0 ? 1 : 0;
}

static int cmd_write_mtd(const char *mtd_path, const char *file_path) {
    int ffd = open(file_path, O_RDONLY);
    if (ffd < 0) { perror("open file"); return 1; }
    off_t fsz = lseek(ffd, 0, SEEK_END);
    if (fsz <= 0) { fprintf(stderr, "empty file\n"); close(ffd); return 1; }
    lseek(ffd, 0, SEEK_SET);

    int mfd = open(mtd_path, O_RDWR | O_SYNC);
    if (mfd < 0) { perror("open mtd"); close(ffd); return 1; }

    struct mtd_info_user mi;
    if (ioctl(mfd, MEMGETINFO, &mi) < 0) { perror("MEMGETINFO"); close(mfd); close(ffd); return 1; }

    size_t psz = mi.writesize ? mi.writesize : 2048;
    size_t esz = mi.erasesize ? mi.erasesize : 131072;
    size_t padded = ((size_t)fsz + psz - 1) & ~(psz - 1);

    uint8_t *buf = malloc(padded);
    if (!buf) { fprintf(stderr, "oom\n"); close(mfd); close(ffd); return 1; }
    memset(buf, 0xFF, padded);
    size_t got = 0;
    while (got < (size_t)fsz) {
        ssize_t n = read(ffd, buf + got, (size_t)fsz - got);
        if (n <= 0) { perror("read file"); free(buf); close(mfd); close(ffd); return 1; }
        got += (size_t)n;
    }
    close(ffd);

    size_t verify_len = padded > 0x580000 ? 0x580000 : padded;
    uint32_t expected_crc = crc32_calc(buf, verify_len);

    /* Count good blocks needed */
    size_t blocks_needed = (padded + esz - 1) / esz;
    size_t good = 0;
    for (uint64_t off = 0; off < mi.size && good < blocks_needed; off += esz) {
        if (is_bad(mfd, off) == 0) good++;
    }
    if (good < blocks_needed) {
        fprintf(stderr, "not enough good blocks (%zu < %zu)\n", good, blocks_needed);
        free(buf); close(mfd); return 1;
    }

    /* Erase and write */
    size_t written = 0;
    for (uint64_t off = 0; off < mi.size && written < padded; off += esz) {
        int b = is_bad(mfd, off);
        if (b != 0) { printf("Skip bad block 0x%llx\n", (unsigned long long)off); continue; }
        struct erase_info_user ei = { .start = (uint32_t)off, .length = (uint32_t)esz };
        if (ioctl(mfd, MEMERASE, &ei) < 0) { perror("MEMERASE"); free(buf); close(mfd); return 1; }
        size_t blk_take = padded - written;
        if (blk_take > esz) blk_take = esz;
        if (lseek(mfd, (off_t)off, SEEK_SET) < 0) { perror("lseek"); free(buf); close(mfd); return 1; }
        size_t done = 0;
        while (done < blk_take) {
            ssize_t w = write(mfd, buf + written + done, blk_take - done);
            if (w <= 0) { perror("write mtd"); free(buf); close(mfd); return 1; }
            done += (size_t)w;
        }
        written += blk_take;
    }
    close(mfd);

    /* Reopen read-only and verify CRC32 using a single block buffer */
    mfd = open(mtd_path, O_RDONLY | O_SYNC);
    if (mfd < 0) { perror("reopen mtd"); free(buf); return 1; }
    uint8_t *rbuf = malloc(esz);
    if (!rbuf) { free(buf); close(mfd); return 1; }
    uint32_t crc_acc = 0xFFFFFFFFU;
    size_t rd = 0;
    size_t first_bad_off = (size_t)-1;
    uint8_t exp_b = 0, got_b = 0;
    for (uint64_t off = 0; off < mi.size && rd < verify_len; off += esz) {
        if (is_bad(mfd, off) != 0) continue;
        size_t blk_take = verify_len - rd;
        if (blk_take > esz) blk_take = esz;
        if (lseek(mfd, (off_t)off, SEEK_SET) < 0) { perror("lseek rb"); free(rbuf); free(buf); close(mfd); return 1; }
        size_t done = 0;
        while (done < blk_take) {
            ssize_t r = read(mfd, rbuf + done, blk_take - done);
            if (r <= 0) { perror("readback"); free(rbuf); free(buf); close(mfd); return 1; }
            done += (size_t)r;
        }
        crc_acc = crc32_update(crc_acc, rbuf, blk_take);
        if (first_bad_off == (size_t)-1) {
            for (size_t i = 0; i < blk_take; i++) {
                if (buf[rd + i] != rbuf[i]) {
                    first_bad_off = rd + i;
                    exp_b = buf[rd + i];
                    got_b = rbuf[i];
                    break;
                }
            }
        }
        rd += blk_take;
    }
    uint32_t actual_crc = crc_acc ^ 0xFFFFFFFFU;
    if (actual_crc != expected_crc && first_bad_off != (size_t)-1) {
        fprintf(stderr, "First mismatch at offset 0x%zx: expected %02x, got %02x\n", first_bad_off, exp_b, got_b);
    }
    free(rbuf);
    free(buf);
    close(mfd);

    if (actual_crc != expected_crc) {
        fprintf(stderr, "CRC mismatch: expected %08x, got %08x\n", expected_crc, actual_crc);
        return 1;
    }
    printf("[OK] Wrote %zu bytes to %s (CRC32=%08x verified)\n", padded, mtd_path, actual_crc);
    return 0;
}

static int cmd_set_bootcmd(const char *mtd_path, uint64_t env_off, const char *bootcmd) {
    const size_t env_sz = 0x20000; /* 128 KiB */
    int mfd = open(mtd_path, O_RDONLY);
    if (mfd < 0) { perror("open mtd ro"); return 1; }

    struct mtd_info_user mi;
    if (ioctl(mfd, MEMGETINFO, &mi) < 0) { perror("MEMGETINFO"); close(mfd); return 1; }
    if (env_off + env_sz > mi.size) { fprintf(stderr, "env_off out of range\n"); close(mfd); return 1; }

    /* Find first good block starting at env_off */
    uint64_t target_off = env_off;
    while (target_off + env_sz <= mi.size && is_bad(mfd, target_off) != 0)
        target_off += mi.erasesize;
    if (target_off + env_sz > mi.size) { fprintf(stderr, "no good env block\n"); close(mfd); return 1; }

    uint8_t *env = malloc(env_sz);
    if (!env) { close(mfd); return 1; }
    lseek(mfd, (off_t)target_off, SEEK_SET);
    size_t rd = 0;
    while (rd < env_sz) {
        ssize_t r = read(mfd, env + rd, env_sz - rd);
        if (r <= 0) { perror("read env"); free(env); close(mfd); return 1; }
        rd += (size_t)r;
    }

    uint32_t stored_crc = (uint32_t)env[0] | ((uint32_t)env[1] << 8) |
                          ((uint32_t)env[2] << 16) | ((uint32_t)env[3] << 24);
    uint32_t calc_crc = crc32_calc(env + 4, env_sz - 4);
    if (stored_crc != calc_crc) {
        fprintf(stderr, "existing env CRC mismatch (%08x != %08x), aborting\n", stored_crc, calc_crc);
        free(env); close(mfd); return 1;
    }

    uint8_t *new_env = malloc(env_sz);
    if (!new_env) { free(env); close(mfd); return 1; }
    memset(new_env, 0, env_sz);

    size_t pos = 4;
    const char *p = (const char *)(env + 4);
    const char *end = (const char *)(env + env_sz);
    while (p < end && *p != '\0') {
        size_t len = strnlen(p, (size_t)(end - p));
        if (strncmp(p, "bootcmd=", 8) != 0 &&
            strncmp(p, "initrd_high=", 12) != 0 &&
            strncmp(p, ".flags=", 7) != 0) {
            if (pos + len + 1 >= env_sz - 256) { fprintf(stderr, "env full\n"); free(new_env); free(env); close(mfd); return 1; }
            memcpy(new_env + pos, p, len + 1);
            pos += len + 1;
        }
        p += len + 1;
    }
    int n1 = snprintf((char *)(new_env + pos), env_sz - pos, "initrd_high=0x8f800000");
    pos += (size_t)n1 + 1;
    int n2 = snprintf((char *)(new_env + pos), env_sz - pos, "bootcmd=%s", bootcmd);
    pos += (size_t)n2 + 1;
    new_env[pos] = '\0';

    uint32_t ncrc = crc32_calc(new_env + 4, env_sz - 4);
    new_env[0] = (uint8_t)(ncrc & 0xFF);
    new_env[1] = (uint8_t)((ncrc >> 8) & 0xFF);
    new_env[2] = (uint8_t)((ncrc >> 16) & 0xFF);
    new_env[3] = (uint8_t)((ncrc >> 24) & 0xFF);

    close(mfd);

    mfd = open(mtd_path, O_WRONLY);
    if (mfd < 0) { perror("open mtd wo"); free(new_env); free(env); return 1; }
    struct erase_info_user ei = { .start = (uint32_t)target_off, .length = (uint32_t)env_sz };
    if (ioctl(mfd, MEMERASE, &ei) < 0) { perror("MEMERASE env"); free(new_env); free(env); close(mfd); return 1; }
    lseek(mfd, (off_t)target_off, SEEK_SET);
    size_t wr = 0;
    while (wr < env_sz) {
        ssize_t w = write(mfd, new_env + wr, env_sz - wr);
        if (w <= 0) { perror("write env"); free(new_env); free(env); close(mfd); return 1; }
        wr += (size_t)w;
    }
    close(mfd);

    /* Verify readback */
    mfd = open(mtd_path, O_RDONLY);
    if (mfd < 0) { perror("open mtd rb"); free(new_env); free(env); return 1; }
    lseek(mfd, (off_t)target_off, SEEK_SET);
    rd = 0;
    while (rd < env_sz) {
        ssize_t r = read(mfd, env + rd, env_sz - rd);
        if (r <= 0) break;
        rd += (size_t)r;
    }
    uint32_t vcrc = crc32_calc(env + 4, env_sz - 4);
    free(new_env);
    free(env);
    close(mfd);
    if (vcrc != ncrc) { fprintf(stderr, "env verify failed\n"); return 1; }
    printf("[OK] Updated bootcmd at %s+0x%llx (CRC32=%08x)\n", mtd_path, (unsigned long long)target_off, vcrc);
    return 0;
}

static int cmd_erase_first(const char *mtd_path, uint64_t start_off) {
    int mfd = open(mtd_path, O_RDONLY);
    if (mfd < 0) { perror("open mtd ro"); return 1; }
    struct mtd_info_user mi;
    if (ioctl(mfd, MEMGETINFO, &mi) < 0) { perror("MEMGETINFO"); close(mfd); return 1; }
    uint64_t off = start_off;
    while (off < mi.size && is_bad(mfd, off) != 0)
        off += mi.erasesize;
    close(mfd);
    if (off >= mi.size) { fprintf(stderr, "no good block\n"); return 1; }
    mfd = open(mtd_path, O_WRONLY);
    if (mfd < 0) { perror("open mtd wo"); return 1; }
    struct erase_info_user ei = { .start = (uint32_t)off, .length = mi.erasesize };
    if (ioctl(mfd, MEMERASE, &ei) < 0) { perror("MEMERASE first"); close(mfd); return 1; }
    close(mfd);
    printf("[OK] Erased first block at %s+0x%llx\n", mtd_path, (unsigned long long)off);
    return 0;
}

static int cmd_dump_tcp(const char *mtd_path, const char *ip, int port) {
    int mfd = open(mtd_path, O_RDONLY);
    if (mfd < 0) { perror("open mtd ro"); return 1; }
    struct mtd_info_user mi;
    if (ioctl(mfd, MEMGETINFO, &mi) < 0) { perror("MEMGETINFO"); close(mfd); return 1; }

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); close(mfd); return 1; }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) { perror("inet_pton"); close(s); close(mfd); return 1; }
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) < 0) { perror("connect"); close(s); close(mfd); return 1; }

    size_t bsz = mi.erasesize ? mi.erasesize : 131072;
    uint8_t *buf = malloc(bsz);
    if (!buf) { close(s); close(mfd); return 1; }

    uint64_t total = 0;
    while (total < mi.size) {
        size_t want = (mi.size - total) < bsz ? (size_t)(mi.size - total) : bsz;
        ssize_t r = read(mfd, buf, want);
        if (r <= 0) {
            /* Fill unreadable/EIO block with 0xFF and advance */
            memset(buf, 0xFF, want);
            r = (ssize_t)want;
            lseek(mfd, (off_t)(total + want), SEEK_SET);
        }
        size_t sent = 0;
        while (sent < (size_t)r) {
            ssize_t w = send(s, buf + sent, (size_t)r - sent, 0);
            if (w <= 0) { perror("send"); free(buf); close(s); close(mfd); return 1; }
            sent += (size_t)w;
        }
        total += (uint64_t)r;
    }
    free(buf);
    close(s);
    close(mfd);
    printf("[OK] Dumped %llu bytes from %s\n", (unsigned long long)total, mtd_path);
    return 0;
}

struct zxbw_state {
    uint32_t magic;
    uint32_t version;
    uint32_t mode;
    uint8_t  mac[6];
    uint8_t  mac_valid;
    uint8_t  reserved0;
    char     sn[32];
    uint32_t crc32;
};

static int cmd_set_bootweb(const char *mtd_path) {
    int mfd = open(mtd_path, O_RDONLY);
    if (mfd < 0) { perror("open mtd ro"); return 1; }
    struct mtd_info_user mi;
    if (ioctl(mfd, MEMGETINFO, &mi) < 0) { perror("MEMGETINFO"); close(mfd); return 1; }
    size_t psz = mi.writesize ? mi.writesize : 2048;
    size_t esz = mi.erasesize ? mi.erasesize : 131072;
    uint64_t half = mi.size / 2;
    uint64_t off = mi.size - esz;
    int found = 0;
    while (off >= half) {
        if (is_bad(mfd, off) == 0) { found = 1; break; }
        if (off < esz) break;
        off -= esz;
    }
    close(mfd);
    if (!found) { fprintf(stderr, "no good state block\n"); return 1; }

    uint8_t *pg = malloc(psz);
    if (!pg) return 1;
    memset(pg, 0xFF, psz);
    struct zxbw_state st;
    memset(&st, 0, sizeof(st));
    st.magic = 0x5742585AU;
    st.version = 1U;
    st.mode = 2U; /* ZXBW_MODE_BOOTWEB */
    st.reserved0 = 0x80U; /* ZXBW_BOARD_G7715V5 */
    st.crc32 = crc32_calc((const uint8_t *)&st, sizeof(st) - 4);
    memcpy(pg, &st, sizeof(st));

    mfd = open(mtd_path, O_WRONLY);
    if (mfd < 0) { perror("open mtd wo"); free(pg); return 1; }
    struct erase_info_user ei = { .start = (uint32_t)off, .length = (uint32_t)esz };
    if (ioctl(mfd, MEMERASE, &ei) < 0) { perror("MEMERASE state"); free(pg); close(mfd); return 1; }
    if (lseek(mfd, (off_t)off, SEEK_SET) < 0 || write(mfd, pg, psz) != (ssize_t)psz) {
        perror("write state"); free(pg); close(mfd); return 1;
    }
    free(pg);
    close(mfd);
    printf("[OK] Set one-shot BootWeb flag at %s+0x%llx (CRC32=%08x)\n", mtd_path, (unsigned long long)off, st.crc32);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "write-mtd") == 0)
        return cmd_write_mtd(argv[2], argv[3]);
    if ((argc == 3 || argc == 4) && strcmp(argv[1], "erase-first") == 0)
        return cmd_erase_first(argv[2], argc == 4 ? strtoull(argv[3], NULL, 0) : 0);
    if (argc == 5 && strcmp(argv[1], "set-bootcmd") == 0)
        return cmd_set_bootcmd(argv[2], strtoull(argv[3], NULL, 0), argv[4]);
    if (argc == 5 && strcmp(argv[1], "dump-tcp") == 0)
        return cmd_dump_tcp(argv[2], argv[3], atoi(argv[4]));
    if (argc == 3 && strcmp(argv[1], "set-bootweb") == 0)
        return cmd_set_bootweb(argv[2]);
    fprintf(stderr, "Usage:\n  %s write-mtd <mtd_dev> <file>\n  %s erase-first <mtd_dev> [offset]\n  %s set-bootcmd <mtd_dev> <env_offset> <bootcmd>\n  %s dump-tcp <mtd_dev> <ip> <port>\n  %s set-bootweb <mtd_dev>\n", argv[0], argv[0], argv[0], argv[0], argv[0]);
    return 2;
}
