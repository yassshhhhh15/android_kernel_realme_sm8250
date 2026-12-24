#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Pure-Python Boot v2 packer for SM8250 Linux 6.18 (preserves stock ABL DTB)."""

import argparse, hashlib, shutil, struct, subprocess, tempfile
from pathlib import Path

BOOT_MAGIC = b"ANDROID!"
HEADER_V2_FMT = "<8s10I16s512s32s1024sIQIIQ"
HEADER_V2_SIZE = struct.calcsize(HEADER_V2_FMT)
DEFAULT_CMDLINE = (
    "androidboot.hardware=qcom androidboot.memcg=1 "
    "androidboot.usbcontroller=a600000.dwc3 "
    "androidboot.vbmeta.device_state=unlocked androidboot.sm8250_kernel=6.18 "
    "clk_ignore_unused pd_ignore_unused bootconfig"
)
DEFAULT_BOOTCONFIG = """\
kernel.firmware_class.path = "/vendor/firmware,/vendor/firmware_mnt/image,/odm/firmware"
kernel.log_buf_len = "4M"
kernel.audit = "0"
kernel.swiotlb = "2048"
kernel.loop.max_part = "7"
kernel.cgroup.memory = "nokmem,nosocket"
kernel.reboot = "panic_warm"
kernel.buildvariant = "user"
kernel.printk.devkmsg = "on"
kernel.panic = "5"
"""


def page_align(n, ps):
    return ((n + ps - 1) // ps) * ps


def pad_to(data, ps):
    rem = len(data) % ps
    return data + (bytes(ps - rem) if rem else b"")


def unpack_boot_v2(path: Path):
    raw = path.read_bytes()
    if len(raw) < HEADER_V2_SIZE or raw[:8] != BOOT_MAGIC:
        raise ValueError(f"not a valid Android boot image: {path}")
    f = struct.unpack(HEADER_V2_FMT, raw[:HEADER_V2_SIZE])
    _, ksize, kaddr, rsize, raddr, ssize, saddr, taddr, ps, h_ver, os_ver, name, _, _, _, rec_size, _, _, dtb_size, dtb_addr = f
    if h_ver != 2:
        raise ValueError(f"expected Boot header v2, got v{h_ver}")
    off = ps + page_align(ksize, ps)
    ramdisk = raw[off : off + rsize]
    off += page_align(rsize, ps) + page_align(ssize, ps) + page_align(rec_size, ps)
    dtb = raw[off : off + dtb_size]
    return {"kaddr": kaddr, "raddr": raddr, "saddr": saddr, "taddr": taddr,
            "ps": ps, "os_ver": os_ver, "name": name, "dtb_addr": dtb_addr,
            "ramdisk": ramdisk, "dtb": dtb}


def rebuild_ramdisk(stock_ramdisk: bytes, ksu_init=None, ksu_ko=None, bootconfig=DEFAULT_BOOTCONFIG) -> bytes:
    idx = stock_ramdisk.rfind(b"#BOOTCONFIG\n")
    raw_gz = stock_ramdisk
    if idx != -1 and idx >= 8:
        bc_size = struct.unpack("<I", stock_ramdisk[idx - 8 : idx - 4])[0]
        if idx - 8 - bc_size >= 0:
            raw_gz = stock_ramdisk[: idx - 8 - bc_size]
    with tempfile.TemporaryDirectory(prefix="sm8250_rd_") as tmp:
        tp = Path(tmp)
        gz_in = tp / "in.gz"
        gz_in.write_bytes(raw_gz)
        rd = tp / "rd"
        rd.mkdir()
        p1 = subprocess.Popen(["gzip", "-dc", str(gz_in)], stdout=subprocess.PIPE)
        p2 = subprocess.Popen(["cpio", "-idmu"], cwd=rd, stdin=p1.stdout, stderr=subprocess.DEVNULL)
        p1.stdout.close()
        p2.wait()
        p1.wait()
        if p2.returncode != 0:
            raise RuntimeError("failed to extract stock ramdisk cpio")
        mod_dir = rd / "lib" / "modules"
        if mod_dir.exists():
            shutil.rmtree(mod_dir)
        mod_dir.mkdir(parents=True, exist_ok=True)
        if ksu_init and ksu_ko:
            (rd / "init").rename(rd / "init.real")
            shutil.copy2(ksu_init, rd / "init")
            (rd / "init").chmod(0o755)
            shutil.copy2(ksu_ko, rd / "kernelsu.ko")
            (rd / "kernelsu.ko").chmod(0o755)
        gz_out = tp / "out.gz"
        cmd = "find . -print0 | LC_ALL=C sort -z | cpio -0 -o -H newc --owner=0:0 2>/dev/null | gzip -n -9"
        with gz_out.open("wb") as fout:
            subprocess.run(["bash", "-c", cmd], cwd=rd, stdout=fout, check=True)
        rd_gz = gz_out.read_bytes()
    bc = bootconfig.encode("utf-8")
    if not bc.endswith(b"\n"):
        bc += b"\n"
    bc += bytes(1)
    pad = (-len(bc)) % 4
    bc_padded = bc + bytes(pad)
    csum = sum(bc_padded) & 0xFFFFFFFF
    return rd_gz + bc_padded + struct.pack("<II", len(bc_padded), csum) + b"#BOOTCONFIG\n"


def pack_boot_v2(meta, kernel: bytes, ramdisk: bytes, cmdline: str) -> bytes:
    ps, dtb = meta["ps"], meta["dtb"]
    cmd_b = cmdline.encode("ascii")
    z = bytes(1)
    cmd_main = cmd_b[:511].ljust(512, z)
    cmd_extra = cmd_b[511:1534].ljust(1024, z)
    sha = hashlib.sha1()
    for blob in (kernel, ramdisk, b"", b"", dtb):
        sha.update(blob)
        sha.update(struct.pack("<I", len(blob)))
    digest = sha.digest().ljust(32, z)
    hdr = struct.pack(
        HEADER_V2_FMT, BOOT_MAGIC, len(kernel), meta["kaddr"], len(ramdisk),
        meta["raddr"], 0, meta["saddr"], meta["taddr"], ps, 2, meta["os_ver"],
        meta["name"], cmd_main, digest, cmd_extra, 0, 0, HEADER_V2_SIZE,
        len(dtb), meta["dtb_addr"],
    )
    return b"".join([pad_to(hdr, ps), pad_to(kernel, ps), pad_to(ramdisk, ps), pad_to(dtb, ps)])


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--target", required=True)
    p.add_argument("--stock-boot", required=True, type=Path)
    p.add_argument("--kernel-image", required=True, type=Path)
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--cmdline", default=DEFAULT_CMDLINE)
    p.add_argument("--ksu-init", type=Path)
    p.add_argument("--ksu-ko", type=Path)
    args = p.parse_args()
    if bool(args.ksu_init) != bool(args.ksu_ko):
        p.error("--ksu-init and --ksu-ko must be provided together")
    meta = unpack_boot_v2(args.stock_boot)
    out_img = pack_boot_v2(meta, args.kernel_image.read_bytes(),
                           rebuild_ramdisk(meta["ramdisk"], args.ksu_init, args.ksu_ko), args.cmdline)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(out_img)
    print(f"Packed Boot v2 ({args.target}): {args.out} ({len(out_img)} B, sha256={hashlib.sha256(out_img).hexdigest()})")


if __name__ == "__main__":
    main()
