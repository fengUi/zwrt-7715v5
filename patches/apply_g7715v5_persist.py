#!/usr/bin/env python3
"""Apply G7715V5 NAND persistence layout (16M kernel + 32M ubi inside kernel2) to ZWRT."""
import os
import sys

ROOT = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
DRY_RUN = "--dry-run" in sys.argv


def patch_file(rel_path, old, new):
    path = os.path.join(ROOT, rel_path)
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if new in text:
        print(f"[SKIP] {rel_path}: already patched")
        return
    if old not in text:
        raise RuntimeError(f"[FAIL] {rel_path}: target snippet not found")
    if not DRY_RUN:
        with open(path, "w", encoding="utf-8") as f:
            f.write(text.replace(old, new, 1))
    print(f"[OK]   {rel_path}")


# 1. DTS: split kernel2 (48M @ 0x4700000) into writable kernel (16M) + ubi (32M)
patch_file(
    "target/linux/zte/files/arch/arm64/boot/dts/zte/zx279133-zte-g7715v5.dts",
    """\t\t\tpartition@4700000 {
\t\t\t\tlabel = "kernel2";
\t\t\t\treg = <0x04700000 0x03000000>;
\t\t\t\tread-only;
\t\t\t};""",
    """\t\t\tpartition@4700000 {
\t\t\t\tlabel = "kernel";
\t\t\t\treg = <0x04700000 0x01000000>;
\t\t\t};

\t\t\tpartition@5700000 {
\t\t\t\tlabel = "ubi";
\t\t\t\treg = <0x05700000 0x02000000>;
\t\t\t};""",
)

# 2. Board profile: switch from RAM-only to nand-ubi (16M kernel + sysupgrade.bin + initramfs.itb)
patch_file(
    "target/linux/zte/image/boards/community/zte_g7715v5.mk",
    """define Device/zte_g7715v5
  $(Device/zte-xgpon-onu)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7715V5
  DEVICE_DTS := zx279133-zte-g7715v5
  DEVICE_DTS_CONFIG := config-1
  DEVICE_PACKAGES += kmod-zte-zx279201 kmod-ath12k ath12k-firmware-qcn9274 wpad-openssl
  SUPPORTED_DEVICES := zte,g7715v5 zte,zxhn-g7715v5 zte,zx279133-g7715v5
  IMAGES :=
  ARTIFACTS :=
endef""",
    """define Device/zte_g7715v5
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7715V5
  DEVICE_DTS := zx279133-zte-g7715v5
  DEVICE_DTS_CONFIG := config-1
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += kmod-zte-zx279201 kmod-ath12k ath12k-firmware-qcn9274 wpad-openssl
  SUPPORTED_DEVICES := zte,g7715v5 zte,zxhn-g7715v5 zte,zx279133-g7715v5
endef""",
)

# 3. Kernel cmdline: point rootfs to ubiblock0_0 on ubi partition while keeping CMDLINE_FORCE=y
patch_file(
    "target/linux/zte/zx279133/config-7.3",
    'CONFIG_CMDLINE="earlycon console=ttyAMA0,115200n8 rootfstype=squashfs ro rootwait"',
    'CONFIG_CMDLINE="earlycon console=ttyAMA0,115200n8 ubi.mtd=ubi ubi.block=0,rootfs root=/dev/ubiblock0_0 rootfstype=squashfs ro rootwait"',
)

# 4. sysupgrade platform.sh: route G7715V5 to kernel+ubi even though read-only kernel1 exists
patch_file(
    "target/linux/zte/base-files/lib/upgrade/platform.sh",
    """\t\tzte,zx279133-sr1010-max)
\t\t\tzte_sr1010_max_check_image "$1"
\t\t\t;;
\t\t*)""",
    """\t\tzte,zx279133-sr1010-max)
\t\t\tzte_sr1010_max_check_image "$1"
\t\t\t;;
\t\tzte,g7715v5|zte,zxhn-g7715v5|zte,zx279133-g7715v5)
\t\t\tk="$(find_mtd_index kernel)"
\t\t\tubi="$(find_mtd_index ubi)"
\t\t\tif [ -z "$k" ] || [ -z "$ubi" ] || ! zte_mtd_is_writeable "$k" || ! zte_mtd_is_writeable "$ubi"; then
\t\t\t\tv "flash upgrade disabled: kernel/ubi MTD partition missing or read-only"
\t\t\t\treturn 1
\t\t\tfi
\t\t\tCI_KERNPART="kernel"
\t\t\tCI_UBIPART="ubi"
\t\t\tnand_do_platform_check "$(zte_board_name)" "$1"
\t\t\t;;
\t\t*)""",
)

patch_file(
    "target/linux/zte/base-files/lib/upgrade/platform.sh",
    """\t\tzte,zx279133-sr1010-max)
\t\t\tzte_sr1010_max_do_upgrade "$1"
\t\t\t;;
\t\t*)""",
    """\t\tzte,zx279133-sr1010-max)
\t\t\tzte_sr1010_max_do_upgrade "$1"
\t\t\t;;
\t\tzte,g7715v5|zte,zxhn-g7715v5|zte,zx279133-g7715v5)
\t\t\tk="$(find_mtd_index kernel)"
\t\t\tubi="$(find_mtd_index ubi)"
\t\t\tif [ -z "$k" ] || [ -z "$ubi" ] || ! zte_mtd_is_writeable "$k" || ! zte_mtd_is_writeable "$ubi"; then
\t\t\t\tv "flash upgrade disabled: kernel/ubi MTD partition missing or read-only"
\t\t\t\treturn 1
\t\t\tfi
\t\t\tCI_KERNPART="kernel"
\t\t\tCI_UBIPART="ubi"
\t\t\tnand_do_upgrade "$1"
\t\t\t;;
\t\t*)""",
)
