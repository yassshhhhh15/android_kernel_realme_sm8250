#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Export and self-check an SM8250 Linux 6.18 kernel-bundle (Schema v1).

Produces a versioned directory (and optional .tar.zst + .sha256 archive)
compatible with ~/coloros_port/portkit/lib/vendor_kernel_gate.py:

  <bundle_id>/
  ├── manifest.json
  ├── boot_noksu.img      (optional; at least one boot variant required)
  ├── boot_ksu.img        (optional)
  ├── dtbo.img            (only when --dtbo is supplied; default dtbo.mode=stock)
  ├── vmlinux.symvers     (optional; recommended for full symbol check)
  └── vendor/
      ├── bin/vendor_modprobe_618.sh
      ├── etc/init/init.sm8250-6.18.rc
      └── lib/modules/6.18/
          ├── msm-vidc.ko
          ├── camera.ko
          ├── oplus_bsp_task_cpustats.ko
          └── modules.{alias,dep,load,options,softdep}

Standalone (Python 3 standard library only). Uses abi.mode="vermagic"
because kebab_618.fragment builds with CONFIG_MODVERSIONS disabled.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path, PurePosixPath
from typing import Any

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[1]
DEFAULT_KSRC = REPO_ROOT
DEFAULT_KDIR = REPO_ROOT / "out"
DEFAULT_MODULES_DIR = REPO_ROOT / "out/vendor-modules-618"
DEFAULT_VENDOR_RC = REPO_ROOT / "boards/common/vendor_618/etc/init/init.sm8250-6.18.rc"
DEFAULT_VENDOR_MODPROBE = REPO_ROOT / "boards/common/vendor_618/bin/vendor_modprobe_618.sh"

SCHEMA_VERSION = 1
SERIES = "6.18"
MODULE_SUBDIR = f"lib/modules/{SERIES}"
BOOT_MAGIC = b"ANDROID!"
BOOT_V2_HEADER_BYTES = 1660
BOOT_CAP_BYTES = 100_663_296  # 96 MiB
CPIO_TRAILER = b"TRAILER!!!"

SHT_SYMTAB = 2
SHN_UNDEF = 0
SHN_ABS = 0xFFF1
STB_GLOBAL = 1

BOARD_TO_DEVICE = {
    "kebab": {"device": "OnePlus8T", "project_id": 19805, "soc": "SM8250"},
    "findx3": {"device": "OP4E5D", "project_id": 20061, "soc": "SM8250"},
}

# Explicit default list prevents sweeping in stale Wi-Fi/cfg80211 .ko files
# left over from pre-builtin builds in out/vendor-modules-618/.
DEFAULT_618_MODULES = ("msm-vidc.ko", "camera.ko", "oplus_bsp_task_cpustats.ko")

_ID_RE = re.compile(r"^[a-z0-9][a-z0-9._-]*$")
_SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
_COMMIT_RE = re.compile(r"^[0-9a-f]{40}$")
_MODE_RE = re.compile(r"^0[0-7]{3}$")
_SELINUX_RE = re.compile(r"^u:object_r:[a-zA-Z0-9_-]+:s0(?::[a-zA-Z0-9.,]+)?$")
_FORBIDDEN_KEY_SUBSTR = ("serial", "imei", "keybox", "token", "cookie", "fingerprint")


class BundleError(RuntimeError):
    pass


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _align(val: int, bound: int) -> int:
    return (val + bound - 1) & ~(bound - 1)


def _safe_rel(raw: str, label: str) -> str:
    if not isinstance(raw, str) or not raw or raw.startswith("/") or "\\" in raw:
        raise BundleError(f"{label}: invalid POSIX relative path {raw!r}")
    parts = PurePosixPath(raw).parts
    if not parts or any(p in (".", "..") for p in parts):
        raise BundleError(f"{label}: unsafe traversal in path {raw!r}")
    return "/".join(parts)


def _check_no_forbidden_keys(obj: Any, prefix: str = "") -> None:
    if isinstance(obj, dict):
        for k, v in obj.items():
            low = str(k).lower()
            if any(bad in low for bad in _FORBIDDEN_KEY_SUBSTR):
                raise BundleError(f"manifest contains forbidden key {prefix}{k!r}")
            _check_no_forbidden_keys(v, f"{prefix}{k}.")
    elif isinstance(obj, list):
        for item in obj:
            _check_no_forbidden_keys(item, prefix)


def _git_info(repo: Path) -> tuple[str, bool]:
    commit = subprocess.check_output(
        ["git", "-C", str(repo), "rev-parse", "HEAD"], text=True
    ).strip()
    status = subprocess.check_output(
        ["git", "-C", str(repo), "status", "--porcelain"], text=True
    ).strip()
    return commit, bool(status)


def _compute_boot_id(
    *, kernel: bytes, ramdisk: bytes, second: bytes, recovery_dtbo: bytes, dtb: bytes
) -> bytes:
    digest = hashlib.sha1(usedforsecurity=False)
    for sec in (kernel, ramdisk, second, recovery_dtbo, dtb):
        digest.update(sec)
        digest.update(struct.pack("<I", len(sec)))
    return digest.digest() + b"\x00" * 12


def _inspect_boot_image(path: Path, expected_variant: str) -> tuple[dict[str, Any], list[str]]:
    if path.is_symlink() or not path.is_file():
        raise BundleError(f"boot_{expected_variant} missing or symlink: {path}")
    blob = path.read_bytes()
    if len(blob) < BOOT_V2_HEADER_BYTES or len(blob) > BOOT_CAP_BYTES:
        raise BundleError(f"boot_{expected_variant} invalid size: {len(blob)}")

    fields = struct.unpack_from("<8s10I", blob, 0)
    magic, ksz, _, rdsz, _, ssz, _, _, pgsz, ver, _ = fields
    if magic != BOOT_MAGIC or ver != 2:
        raise BundleError(f"boot_{expected_variant} is not Boot v2 (magic={magic!r}, ver={ver})")
    if pgsz < BOOT_V2_HEADER_BYTES or (pgsz & (pgsz - 1)):
        raise BundleError(f"boot_{expected_variant} invalid page_size={pgsz}")

    rdtbo_sz = struct.unpack_from("<I", blob, 1632)[0]
    hdr_sz = struct.unpack_from("<I", blob, 1644)[0]
    dtb_sz = struct.unpack_from("<I", blob, 1648)[0]
    if hdr_sz != BOOT_V2_HEADER_BYTES:
        raise BundleError(f"boot_{expected_variant} unexpected header_size={hdr_sz}")

    off = pgsz
    secs: dict[str, bytes] = {}
    for name, sz in (("kernel", ksz), ("ramdisk", rdsz), ("second", ssz), ("recovery_dtbo", rdtbo_sz), ("dtb", dtb_sz)):
        end = off + sz
        if end > len(blob):
            raise BundleError(f"boot_{expected_variant} truncated {name} section")
        secs[name] = blob[off:end]
        off = end if name == "dtb" else off + _align(sz, pgsz)

    if blob[576:608] != _compute_boot_id(**secs):
        raise BundleError(f"boot_{expected_variant} Boot v2 header id mismatch")

    cmdline = (
        blob[64:576].split(b"\x00", 1)[0] + blob[608:1632].split(b"\x00", 1)[0]
    ).decode("ascii", errors="replace").strip()
    if "bootconfig" not in cmdline.split():
        raise BundleError(f"boot_{expected_variant} cmdline missing 'bootconfig' token")

    ramdisk = secs["ramdisk"]
    if ramdisk[:2] != b"\x1f\x8b":
        raise BundleError(f"boot_{expected_variant} expected gzip-compressed ramdisk")
    dec = zlib.decompressobj(16 + zlib.MAX_WBITS)
    cpio_blob = dec.decompress(ramdisk)
    footer = dec.unused_data
    if not footer.endswith(b"#BOOTCONFIG\n") or len(footer) < 20:
        raise BundleError(f"boot_{expected_variant} missing #BOOTCONFIG trailer")
    idx = len(footer) - 12
    bc_sz, bc_csum = struct.unpack_from("<II", footer, idx - 8)
    start = idx - 8 - bc_sz
    if start < 0 or start > 3 or footer[:start] != (b"\x00" * start):
        raise BundleError(
            f"boot_{expected_variant} malformed #BOOTCONFIG trailer layout "
            f"(len={len(footer)}, bc_size={bc_sz}, start={start})"
        )
    if (sum(footer[start : idx - 8]) & 0xFFFFFFFF) != bc_csum:
        raise BundleError(f"boot_{expected_variant} #BOOTCONFIG trailer checksum mismatch")

    names: set[str] = set()
    pos, total = 0, len(cpio_blob)
    while pos + 110 <= total:
        cmagic = cpio_blob[pos : pos + 6]
        if cmagic not in (b"070701", b"070702"):
            raise BundleError(f"boot_{expected_variant} bad CPIO magic {cmagic!r} at {pos}")
        hdr = [int(cpio_blob[pos + 6 + i * 8 : pos + 14 + i * 8], 16) for i in range(13)]
        fsize, nsize = hdr[6], hdr[11]
        nstart = pos + 110
        nm = cpio_blob[nstart : nstart + nsize - 1]
        dstart = _align(nstart + nsize, 4)
        pos = _align(dstart + fsize, 4)
        if nm == CPIO_TRAILER:
            break
        names.add(nm.decode("utf-8", errors="replace"))

    stale_kos = sorted(n for n in names if n.startswith("lib/modules/") and n.endswith(".ko"))
    if stale_kos:
        raise BundleError(f"boot_{expected_variant} 6.18 ramdisk must stay clean; found {stale_kos[:5]}")

    has_ksu = "kernelsu.ko" in names
    has_init_real = "init.real" in names
    if expected_variant == "noksu":
        if has_ksu or has_init_real:
            raise BundleError(f"boot_noksu must not contain kernelsu.ko/init.real")
        ksu_mode = "none"
    elif expected_variant == "ksu":
        if not (has_ksu and has_init_real):
            raise BundleError(f"boot_ksu must contain both kernelsu.ko and init.real")
        ksu_mode = "lkm"
    else:
        ksu_mode = "lkm" if (has_ksu and has_init_real) else "none"

    warnings: list[str] = []
    if "androidboot.vbmeta.device_state=unlocked" not in cmdline.split():
        warnings.append(
            f"boot_{expected_variant} cmdline lacks androidboot.vbmeta.device_state=unlocked "
            "(without KSU resetprop, Goodix calibration on unlocked devices requires it in cmdline)"
        )
    if "androidboot.sm8250_kernel=6.18" not in cmdline.split():
        warnings.append(
            f"boot_{expected_variant} cmdline lacks androidboot.sm8250_kernel=6.18 "
            "(init.sm8250-6.18.rc property triggers for stopping vendor.qrtr-ns and sensor discovery require it)"
        )
    if "clk_ignore_unused" in cmdline or "pd_ignore_unused" in cmdline:
        warnings.append(
            f"boot_{expected_variant} cmdline still carries clk_ignore_unused/pd_ignore_unused (bring-up flag)"
        )

    info = {
        "path": f"boot_{expected_variant}.img",
        "sha256": sha256_file(path),
        "size": len(blob),
        "header_version": 2,
        "bootconfig_required": True,
        "ramdisk_modules_dir": "",
        "ksu_mode": ksu_mode,
    }
    return info, warnings


def _parse_elf64_ko(blob: bytes) -> dict[str, Any]:
    if len(blob) < 64 or blob[:4] != b"\x7fELF" or blob[4] != 2 or blob[5] != 1:
        raise BundleError("invalid ELF64 little-endian .ko module")
    e_shoff = struct.unpack_from("<Q", blob, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", blob, 58)
    if e_shoff == 0 or e_shnum == 0 or e_shentsize < 64 or e_shstrndx >= e_shnum:
        raise BundleError("malformed ELF64 section header table")
    shdrs = [
        struct.unpack_from("<IIQQQQIIQQ", blob, e_shoff + i * e_shentsize)
        for i in range(e_shnum)
    ]
    shstr = blob[shdrs[e_shstrndx][4] : shdrs[e_shstrndx][4] + shdrs[e_shstrndx][5]]

    def sname(off: int) -> str:
        end = shstr.find(b"\x00", off)
        return shstr[off : (len(shstr) if end < 0 else end)].decode("ascii", errors="replace")

    sections: dict[str, tuple[int, ...]] = {}
    debug_sections: list[str] = []
    for sh in shdrs:
        nm = sname(sh[0])
        sections[nm] = sh
        if nm.startswith(".debug") or nm.startswith(".rela.debug"):
            debug_sections.append(nm)

    modinfo: dict[str, list[str]] = {}
    if ".modinfo" in sections:
        sh = sections[".modinfo"]
        for item in blob[sh[4] : sh[4] + sh[5]].split(b"\x00"):
            if b"=" in item:
                k, v = item.split(b"=", 1)
                modinfo.setdefault(k.decode("ascii", errors="replace"), []).append(
                    v.decode("ascii", errors="replace")
                )

    exported_names: set[str] = set()
    undef_globals: set[str] = set()
    symsh = next((s for s in shdrs if s[1] == SHT_SYMTAB), None)
    if symsh is not None:
        strsh = shdrs[symsh[6]]
        strtab = blob[strsh[4] : strsh[4] + strsh[5]]
        entsz = symsh[9] or 24
        for idx in range(1, symsh[5] // entsz):
            st_name, st_info, _other, st_shndx, _st_val, _sz = struct.unpack_from(
                "<IBBHQQ", blob, symsh[4] + idx * entsz
            )
            if st_name == 0:
                continue
            end = strtab.find(b"\x00", st_name)
            nm = strtab[st_name : (len(strtab) if end < 0 else end)].decode("ascii", errors="replace")
            if nm.startswith("__ksymtab_"):
                exported_names.add(nm[10:])
            elif nm.startswith("__crc_") and st_shndx == SHN_ABS:
                exported_names.add(nm[6:])
            elif st_shndx == SHN_UNDEF and (st_info >> 4) == STB_GLOBAL:
                undef_globals.add(nm)

    return {
        "debug_sections": sorted(debug_sections),
        "has_symtab": symsh is not None,
        "vermagic": (modinfo.get("vermagic") or [""])[0],
        "depends": (modinfo.get("depends") or [""])[0],
        "exported_names": exported_names,
        "undef_globals": undef_globals,
    }


def _load_symvers(path: Path) -> set[str]:
    names: set[str] = set()
    for line in path.read_text(encoding="utf-8").splitlines():
        parts = line.split("\t")
        if len(parts) >= 2 and parts[1]:
            names.add(parts[1])
    if not names:
        raise BundleError(f"vmlinux.symvers is empty: {path}")
    return names


def _find_llvm_strip(explicit: str | None) -> str | None:
    if explicit:
        p = Path(explicit).resolve()
        if not p.is_file() or not os.access(p, os.X_OK):
            raise BundleError(f"llvm-strip is not executable: {p}")
        return str(p)
    env_strip = os.environ.get("LLVM_STRIP", "").strip()
    if env_strip:
        p = Path(env_strip).resolve()
        if not p.is_file() or not os.access(p, os.X_OK):
            raise BundleError(f"LLVM_STRIP is not executable: {p}")
        return str(p)
    which_strip = shutil.which("llvm-strip")
    if which_strip:
        return which_strip
    llvm_bin = os.environ.get("LLVM_BIN", "").strip()
    if llvm_bin:
        p = Path(llvm_bin) / "llvm-strip"
        if p.is_file() and os.access(p, os.X_OK):
            return str(p)
    return None


def _strip_debug_bytes(llvm_strip: str, blob: bytes, name: str) -> bytes:
    env = dict(os.environ)
    with tempfile.TemporaryDirectory(prefix="sm8250-618-strip-") as td:
        tmp = Path(td) / name
        tmp.write_bytes(blob)
        subprocess.run([llvm_strip, "--strip-debug", str(tmp)], env=env, check=True)
        return tmp.read_bytes()


def _generate_modprobe_script() -> bytes:
    return (
        "#!/vendor/bin/sh\n"
        "# Strictly gate Linux 6.18 module loading; safe no-op on 5.15 / 4.19.\n"
        "read -r linux label release rest < /proc/version || exit 1\n"
        'case "$linux $label $release" in\n'
        "    'Linux version 6.18.'*)\n"
        '        exec /vendor/bin/modprobe "$@"\n'
        "        ;;\n"
        "esac\n"
        "exit 0\n"
    ).encode("utf-8")


def _generate_init_rc(mod_names: list[str]) -> bytes:
    # mod_names are module stems without .ko (e.g. msm-vidc camera)
    if "oplus_bsp_midas" in mod_names:
        # ODM assigns device ownership on post-fs-data. Publish both nodes
        # during post-fs without moving the camera or video drivers earlier.
        early = (
            "service sm8250_618_midas /vendor/bin/vendor_modprobe_618.sh "
            f"-a -d /vendor/{MODULE_SUBDIR} oplus_bsp_midas\n"
            "    disabled\n"
            "    oneshot\n"
            "    seclabel u:r:vendor_modprobe:s0\n\n"
            "on post-fs\n"
            "    exec_start sm8250_618_midas\n\n"
        ).encode("utf-8")
        late = [name for name in mod_names if name != "oplus_bsp_midas"]
        return early + (_generate_init_rc(late) if late else b"")
    mod_args = " ".join(mod_names)
    return (
        "# Native SM8250 Linux 6.18 vendor orchestration (zero KSU dependency).\n"
        "# Installed at /vendor/etc/init/init.sm8250-6.18.rc (auto-loaded by init;\n"
        "# no init.qcom.rc import required).\n"
        "#\n"
        "# Strict 6.18-only gating (100% no-op on 5.15 / 4.19):\n"
        "#   1. /vendor/bin/vendor_modprobe_618.sh checks /proc/version for 'Linux version 6.18.*'.\n"
        "#   2. Property triggers check ro.boot.sm8250_kernel=6.18 (bootloader_prop, readable\n"
        "#      by vendor_init per plat_property_contexts:1087 & plat_sepolicy.cil:25141),\n"
        "#      provided by 6.18 boot cmdline 'androidboot.sm8250_kernel=6.18'.\n"
        "#   3. Goodix unlocked calibration is handled natively via kernel CONFIG_CMDLINE\n"
        "#      / boot cmdline 'androidboot.vbmeta.device_state=unlocked' (any optional\n"
        "#      userspace BL-state spoofing should run after boot_completed=1).\n"
        "\n"
        f"service sm8250_618_modules /vendor/bin/vendor_modprobe_618.sh -a -d /vendor/{MODULE_SUBDIR} {mod_args}\n"
        "    disabled\n"
        "    oneshot\n"
        "    seclabel u:r:vendor_modprobe:s0\n"
        "\n"
        "on post-fs-data\n"
        "    # Load 6.18 DLKMs before 'on boot' / class_start hal so camera & video HALs\n"
        "    # see /dev/video*, /dev/media*, /dev/v4l-subdev* (labeled by ueventd) on first launch.\n"
        "    exec_start sm8250_618_modules\n"
        "\n"
        "on post-fs-data && property:ro.boot.sm8250_kernel=6.18\n"
        "    # Allowed directly in vendor_init via vendor_sensors_prop (no shell / AVC).\n"
        "    setprop persist.vendor.sensors.allow_non_default_discovery true\n"
        "\n"
        "on boot && property:ro.boot.sm8250_kernel=6.18\n"
        "    # Linux 6.18 built-in qrtr_ns owns QRTR control port; stop redundant userspace daemon.\n"
        "    stop vendor.qrtr-ns\n"
        "    # Idempotent safeguards (no-op if already started by early_hal / hal).\n"
        "    start vendor.sensors\n"
        "    start vendor.sensors-hal-2-0-multihal\n"
        "\n"
        "# Catch any race where class_start core launches vendor.qrtr-ns after the 'on boot' action above.\n"
        "# init.svc.* is init_service_status_prop (readable by domain per plat_sepolicy.cil:25216).\n"
        "on property:init.svc.vendor.qrtr-ns=running && property:ro.boot.sm8250_kernel=6.18\n"
        "    stop vendor.qrtr-ns\n"
    ).encode("utf-8")


def _compute_modules_metadata(ko_elfs: dict[str, dict[str, Any]], ordered_kos: list[str]) -> dict[str, bytes]:
    sym_owner: dict[str, str] = {}
    for kname, info in sorted(ko_elfs.items()):
        for sym in info["exported_names"]:
            sym_owner[sym] = kname

    direct: dict[str, list[str]] = {}
    for kname, info in sorted(ko_elfs.items()):
        deps: set[str] = set()
        for raw in (info.get("depends") or "").split(","):
            raw = raw.strip()
            if raw:
                cand = raw if raw.endswith(".ko") else f"{raw}.ko"
                if cand in ko_elfs and cand != kname:
                    deps.add(cand)
        for sym in info["undef_globals"]:
            owner = sym_owner.get(sym)
            if owner and owner != kname:
                deps.add(owner)
        direct[kname] = sorted(deps)

    dep_lines: list[str] = []
    for kname in sorted(ko_elfs):
        ordered_deps: list[str] = []
        seen: set[str] = set()
        q = list(direct[kname])
        while q:
            cur = q.pop(0)
            if cur in seen:
                continue
            seen.add(cur)
            ordered_deps.append(cur)
            q.extend(d for d in direct[cur] if d not in seen)
        dep_lines.append(f"{kname}: {' '.join(ordered_deps)}" if ordered_deps else f"{kname}:")

    return {
        "modules.dep": ("\n".join(dep_lines) + "\n").encode("utf-8"),
        "modules.load": ("\n".join(ordered_kos) + "\n").encode("utf-8"),
        "modules.alias": b"",
        "modules.options": b"",
        "modules.softdep": b"",
    }


def verify_bundle(bundle_dir: Path, *, expected_device: str = "") -> dict[str, Any]:
    """Read-back self-check matching portkit/lib/vendor_kernel_gate.py."""
    mpath = bundle_dir / "manifest.json"
    if mpath.is_symlink() or not mpath.is_file():
        raise BundleError(f"missing manifest.json in {bundle_dir}")
    doc = json.loads(mpath.read_text(encoding="utf-8"))
    if not isinstance(doc, dict):
        raise BundleError("manifest.json root must be a JSON object")
    _check_no_forbidden_keys(doc)

    if doc.get("schema") != SCHEMA_VERSION:
        raise BundleError(f"unsupported schema: {doc.get('schema')!r}")
    bid = str(doc.get("bundle_id", ""))
    if not _ID_RE.match(bid):
        raise BundleError(f"invalid bundle_id: {bid!r}")
    device = str(doc.get("device", ""))
    if expected_device and device != expected_device:
        raise BundleError(f"device mismatch: manifest={device!r}, expected={expected_device!r}")
    if doc.get("series") != SERIES:
        raise BundleError(f"expected series {SERIES!r}, got {doc.get('series')!r}")
    krel = str(doc.get("kernel_release", ""))
    if not krel.startswith(f"{SERIES}."):
        raise BundleError(f"kernel_release {krel!r} must start with '{SERIES}.'")
    src = doc.get("source") or {}
    if not _COMMIT_RE.match(str(src.get("commit", ""))):
        raise BundleError(f"invalid source.commit: {src.get('commit')!r}")

    dtbo = doc.get("dtbo") or {}
    if dtbo.get("mode") == "custom":
        drel = _safe_rel(dtbo.get("path", ""), "dtbo.path")
        dpath = bundle_dir / drel
        if not dpath.is_file() or dpath.is_symlink() or sha256_file(dpath) != dtbo.get("sha256"):
            raise BundleError("custom dtbo missing or SHA-256 mismatch")
    elif dtbo.get("mode") != "stock":
        raise BundleError(f"invalid dtbo.mode: {dtbo.get('mode')!r}")

    abi = doc.get("abi") or {}
    if abi.get("mode") != "vermagic":
        raise BundleError(f"expected abi.mode='vermagic', got {abi.get('mode')!r}")
    sym_providers: set[str] = set()
    if abi.get("symvers_path"):
        srel = _safe_rel(abi["symvers_path"], "abi.symvers_path")
        spath = bundle_dir / srel
        if not spath.is_file() or spath.is_symlink() or sha256_file(spath) != abi.get("symvers_sha256"):
            raise BundleError("vmlinux.symvers missing or SHA-256 mismatch")
        sym_providers.update(_load_symvers(spath))
    require_stripped = bool(abi.get("require_stripped_debug", True))

    vinj = doc.get("vendor_inject") or {}
    files = vinj.get("files")
    if not isinstance(files, list) or not files:
        raise BundleError("vendor_inject.files must be a non-empty list")

    vendor_root = bundle_dir / "vendor"
    if not vendor_root.is_dir() or vendor_root.is_symlink():
        raise BundleError("vendor/ directory missing or symlink")

    declared_rels: set[str] = set()
    ko_elfs: dict[str, dict[str, Any]] = {}
    want_prefix = f"{krel} "
    for idx, entry in enumerate(files):
        rel = _safe_rel(entry.get("path", ""), f"vendor_inject.files[{idx}].path")
        if rel in declared_rels:
            raise BundleError(f"duplicate vendor_inject path: {rel}")
        declared_rels.add(rel)
        if rel.startswith("lib/modules/") and not rel.startswith(f"{MODULE_SUBDIR}/"):
            raise BundleError(f"module path escapes {MODULE_SUBDIR}/: {rel}")
        if not _SHA256_RE.match(str(entry.get("sha256", ""))):
            raise BundleError(f"invalid sha256 for vendor/{rel}")
        if not isinstance(entry.get("uid"), int) or not isinstance(entry.get("gid"), int):
            raise BundleError(f"invalid uid/gid for vendor/{rel}")
        if not _MODE_RE.match(str(entry.get("mode", ""))):
            raise BundleError(f"invalid mode for vendor/{rel}")
        if not _SELINUX_RE.match(str(entry.get("selinux_context", ""))):
            raise BundleError(f"invalid selinux_context for vendor/{rel}")

        fpath = vendor_root / rel
        if fpath.is_symlink() or not fpath.is_file():
            raise BundleError(f"missing or symlink vendor file: {fpath}")
        if sha256_file(fpath) != entry["sha256"]:
            raise BundleError(f"SHA-256 mismatch for vendor/{rel}")

        if rel.startswith(f"{MODULE_SUBDIR}/") and rel.endswith(".ko"):
            info = _parse_elf64_ko(fpath.read_bytes())
            if not info["has_symtab"]:
                raise BundleError(f"module missing symtab: {rel}")
            if require_stripped and info["debug_sections"]:
                raise BundleError(f"module has unstripped debug sections: {rel}")
            if not info["vermagic"].startswith(want_prefix):
                raise BundleError(
                    f"vermagic mismatch for {rel}: got {info['vermagic']!r}, expected prefix {want_prefix!r}"
                )
            kname = PurePosixPath(rel).name
            ko_elfs[kname] = info
            sym_providers.update(info["exported_names"])

    on_disk: set[str] = set()
    for p in vendor_root.rglob("*"):
        if p.is_symlink():
            raise BundleError(f"symlink not allowed in vendor/: {p}")
        if p.is_file():
            on_disk.add(p.relative_to(vendor_root).as_posix())
    if on_disk != declared_rels:
        raise BundleError(
            f"vendor/ tree mismatch vs manifest: extra={sorted(on_disk - declared_rels)[:5]}, "
            f"missing={sorted(declared_rels - on_disk)[:5]}"
        )

    if abi.get("symvers_path"):
        missing_syms: list[str] = []
        for kname, info in sorted(ko_elfs.items()):
            for sym in sorted(info["undef_globals"]):
                if sym not in sym_providers:
                    missing_syms.append(f"{kname}:{sym}")
        if missing_syms:
            raise BundleError(f"unresolved kernel symbols in 6.18 modules: {missing_syms[:8]}")

    # Verify modules.dep and modules.load internal consistency
    mod_dir = vendor_root / MODULE_SUBDIR
    dep_path = mod_dir / "modules.dep"
    load_path = mod_dir / "modules.load"
    if dep_path.is_file():
        for ln in dep_path.read_text(encoding="utf-8").splitlines():
            if not ln.strip():
                continue
            mod, _, deps = ln.partition(":")
            if mod.strip() not in ko_elfs:
                raise BundleError(f"modules.dep references unknown module: {mod.strip()}")
            for d in deps.split():
                if d not in ko_elfs:
                    raise BundleError(f"modules.dep entry {mod.strip()} references missing dep: {d}")
    if load_path.is_file():
        for ln in load_path.read_text(encoding="utf-8").splitlines():
            nm = ln.strip()
            if nm and nm not in ko_elfs:
                raise BundleError(f"modules.load references missing module: {nm}")

    boots = doc.get("boots") or {}
    if not boots:
        raise BundleError("boots must define at least one variant")
    warnings: list[str] = []
    for variant, binfo in sorted(boots.items()):
        if variant not in ("noksu", "ksu", "custom"):
            raise BundleError(f"invalid boot variant: {variant!r}")
        brel = _safe_rel(binfo.get("path", ""), f"boots.{variant}.path")
        checked, bwarns = _inspect_boot_image(bundle_dir / brel, variant)
        warnings.extend(bwarns)
        if checked["sha256"] != binfo.get("sha256") or checked["size"] != binfo.get("size"):
            raise BundleError(f"boot_{variant} size or SHA-256 mismatch vs manifest")

    return {
        "ok": True,
        "bundle_id": bid,
        "device": device,
        "kernel_release": krel,
        "vendor_files": len(declared_rels),
        "vendor_ko_count": len(ko_elfs),
        "symvers_checked": bool(abi.get("symvers_path")),
        "warnings": warnings,
    }


def _create_archive(bundle_dir: Path, out_dir: Path, bundle_id: str) -> tuple[Path, Path]:
    zstd_bin = shutil.which("zstd")
    if not zstd_bin:
        raise BundleError("zstd not found in PATH; cannot create .tar.zst archive")
    archive = out_dir / f"{bundle_id}.tar.zst"
    sha_file = out_dir / f"{bundle_id}.tar.zst.sha256"
    tmp_archive = out_dir / f".{bundle_id}.tar.zst.tmp"
    tmp_archive.unlink(missing_ok=True)
    tar_cmd = [
        "tar", "--sort=name", "--owner=0", "--group=0", "--numeric-owner",
        "-C", str(out_dir), "-cf", "-", bundle_id,
    ]
    zstd_cmd = [zstd_bin, "-T0", "-19", "-q", "-o", str(tmp_archive)]
    p_tar = subprocess.Popen(tar_cmd, stdout=subprocess.PIPE)
    assert p_tar.stdout is not None
    p_zstd = subprocess.Popen(zstd_cmd, stdin=p_tar.stdout)
    p_tar.stdout.close()
    rc_zstd = p_zstd.wait()
    rc_tar = p_tar.wait()
    if rc_tar != 0 or rc_zstd != 0:
        tmp_archive.unlink(missing_ok=True)
        raise BundleError(f"archive creation failed (tar={rc_tar}, zstd={rc_zstd})")
    os.replace(tmp_archive, archive)
    sha_file.write_text(f"{sha256_file(archive)}  {archive.name}\n", encoding="utf-8")
    return archive, sha_file


def build_bundle(args: argparse.Namespace) -> int:
    board_info = BOARD_TO_DEVICE[args.board]
    device = board_info["device"]
    soc = board_info["soc"]

    boot_inputs: list[tuple[str, Path]] = []
    for variant, val in (("noksu", args.boot_noksu), ("ksu", args.boot_ksu), ("custom", args.boot_custom)):
        if val:
            boot_inputs.append((variant, Path(val).resolve()))
    if not boot_inputs:
        raise BundleError("at least one of --boot-noksu, --boot-ksu, or --boot-custom is required")

    ksrc = Path(args.ksrc).resolve()
    kdir = Path(args.kdir).resolve()
    kernel_release = args.kernel_release or ""
    if not kernel_release and (kdir / "include/config/kernel.release").is_file():
        kernel_release = (kdir / "include/config/kernel.release").read_text(encoding="utf-8").strip()
    if not kernel_release or not kernel_release.startswith(f"{SERIES}."):
        raise BundleError(f"cannot determine valid 6.18 kernel_release (got {kernel_release!r})")

    head_commit, is_dirty = _git_info(ksrc)
    commit = args.commit or head_commit
    if not _COMMIT_RE.match(commit):
        raise BundleError(f"invalid commit hash: {commit!r}")
    if args.require_clean and is_dirty:
        raise BundleError(f"{ksrc.name} worktree is dirty (--require-clean)")

    bundle_id = args.bundle_id or f"sm8250-{args.board}-{SERIES}-{commit[:9]}"
    if not _ID_RE.match(bundle_id):
        raise BundleError(f"invalid bundle_id: {bundle_id!r}")

    modules_dir = Path(args.modules_dir).resolve()
    mod_names = list(args.module) if args.module else list(DEFAULT_618_MODULES)
    symvers_path: Path | None = None
    if not args.no_symvers:
        cand = Path(args.symvers).resolve() if args.symvers else (kdir / "vmlinux.symvers")
        if not cand.is_file():
            raise BundleError(f"vmlinux.symvers not found: {cand} (pass --symvers or --no-symvers)")
        symvers_path = cand

    llvm_strip = _find_llvm_strip(args.llvm_strip) if args.strip_debug else None

    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    final_dir = out_dir / bundle_id
    if final_dir.exists() and not args.force:
        raise BundleError(f"destination already exists: {final_dir} (pass --force to replace)")

    warnings: list[str] = []
    if is_dirty:
        warnings.append(f"{ksrc.name} worktree has uncommitted changes (source.dirty=true)")
    if "noksu" not in {v for v, _ in boot_inputs}:
        warnings.append("no --boot-noksu provided; bundle only includes KSU/custom boot variant(s)")

    with tempfile.TemporaryDirectory(prefix=f".bundle-{bundle_id}-", dir=out_dir) as td:
        stage_dir = Path(td) / bundle_id
        stage_vendor = stage_dir / "vendor"
        stage_mod_dir = stage_vendor / MODULE_SUBDIR
        stage_mod_dir.mkdir(parents=True)

        vendor_entries: list[dict[str, Any]] = []

        def emit_vendor_file(rel: str, data: bytes, uid: int, gid: int, mode: str, selinux_ctx: str, rt_fc: bool) -> None:
            dst = stage_vendor / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(data)
            os.chmod(dst, int(mode, 8))
            vendor_entries.append({
                "path": rel,
                "sha256": hashlib.sha256(data).hexdigest(),
                "uid": uid,
                "gid": gid,
                "mode": mode,
                "selinux_context": selinux_ctx,
                "runtime_file_context": rt_fc,
            })

        ko_elfs: dict[str, dict[str, Any]] = {}
        ordered_kos: list[str] = []
        for raw_mod in mod_names:
            kfile = raw_mod if raw_mod.endswith(".ko") else f"{raw_mod}.ko"
            src_ko = Path(kfile) if Path(kfile).is_absolute() else (modules_dir / kfile)
            if not src_ko.is_file() or src_ko.is_symlink():
                raise BundleError(f"6.18 module missing or symlink: {src_ko}")
            data = src_ko.read_bytes()
            info = _parse_elf64_ko(data)
            if info["debug_sections"] and args.strip_debug:
                if not llvm_strip:
                    raise BundleError(f"llvm-strip required to strip {src_ko.name}")
                data = _strip_debug_bytes(llvm_strip, data, src_ko.name)
                info = _parse_elf64_ko(data)
            kname = src_ko.name
            ko_elfs[kname] = info
            ordered_kos.append(kname)
            emit_vendor_file(
                f"{MODULE_SUBDIR}/{kname}",
                data,
                uid=0,
                gid=0,
                mode="0644",
                selinux_ctx="u:object_r:vendor_file:s0",
                rt_fc=False,
            )

        meta_files = _compute_modules_metadata(ko_elfs, ordered_kos)
        for mname, mdata in sorted(meta_files.items()):
            emit_vendor_file(
                f"{MODULE_SUBDIR}/{mname}",
                mdata,
                uid=0,
                gid=0,
                mode="0644",
                selinux_ctx="u:object_r:vendor_file:s0",
                rt_fc=False,
            )

        if args.vendor_modprobe:
            modprobe_bytes = Path(args.vendor_modprobe).read_bytes()
        elif DEFAULT_VENDOR_MODPROBE.is_file():
            modprobe_bytes = DEFAULT_VENDOR_MODPROBE.read_bytes()
        else:
            modprobe_bytes = _generate_modprobe_script()
        emit_vendor_file(
            "bin/vendor_modprobe_618.sh",
            modprobe_bytes,
            uid=0,
            gid=2000,
            mode="0750",
            selinux_ctx="u:object_r:vendor_modinstall-sh_exec:s0",
            rt_fc=True,
        )

        stems = [k[:-3] for k in ordered_kos]
        if args.vendor_rc:
            rc_bytes = Path(args.vendor_rc).read_bytes()
        elif ordered_kos == list(DEFAULT_618_MODULES) and DEFAULT_VENDOR_RC.is_file():
            rc_bytes = DEFAULT_VENDOR_RC.read_bytes()
        else:
            rc_bytes = _generate_init_rc(stems)
        emit_vendor_file(
            "etc/init/init.sm8250-6.18.rc",
            rc_bytes,
            uid=0,
            gid=0,
            mode="0644",
            selinux_ctx="u:object_r:vendor_configs_file:s0",
            rt_fc=False,
        )

        vendor_entries.sort(key=lambda e: e["path"])

        boots_doc: dict[str, dict[str, Any]] = {}
        for variant, bsrc in boot_inputs:
            binfo, bwarns = _inspect_boot_image(bsrc, variant)
            warnings.extend(bwarns)
            shutil.copy2(bsrc, stage_dir / binfo["path"])
            boots_doc[variant] = binfo

        dtbo_doc: dict[str, Any] = {"mode": "stock", "path": None, "sha256": None}
        if args.dtbo:
            dsrc = Path(args.dtbo).resolve()
            if not dsrc.is_file() or dsrc.is_symlink():
                raise BundleError(f"custom dtbo missing or symlink: {dsrc}")
            shutil.copy2(dsrc, stage_dir / "dtbo.img")
            dtbo_doc = {"mode": "custom", "path": "dtbo.img", "sha256": sha256_file(dsrc)}

        abi_doc: dict[str, Any] = {
            "mode": "vermagic",
            "symvers_path": None,
            "symvers_sha256": None,
            "require_stripped_debug": True,
            "allowed_crc_mismatches": [],
        }
        if symvers_path is not None:
            shutil.copy2(symvers_path, stage_dir / "vmlinux.symvers")
            abi_doc["symvers_path"] = "vmlinux.symvers"
            abi_doc["symvers_sha256"] = sha256_file(stage_dir / "vmlinux.symvers")

        manifest = {
            "schema": SCHEMA_VERSION,
            "bundle_id": bundle_id,
            "device": device,
            "board": args.board,
            "soc": soc,
            "series": SERIES,
            "kernel_release": kernel_release,
            "source": {
                "repo": ksrc.name,
                "commit": commit,
                "dirty": is_dirty,
            },
            "dtbo": dtbo_doc,
            "boots": boots_doc,
            "abi": abi_doc,
            "vendor_inject": {
                "init_rc_imports": [],
                "files": vendor_entries,
                "forbidden_sha256": {},
            },
            "kernel_compat": {
                "keep_uclamp": True,
                "allow_mglru": True,
            },
        }
        (stage_dir / "manifest.json").write_text(
            json.dumps(manifest, indent=2, sort_keys=False) + "\n", encoding="utf-8"
        )

        report = verify_bundle(stage_dir, expected_device=device)
        report["warnings"] = list(dict.fromkeys(warnings + report["warnings"]))

        if final_dir.exists():
            shutil.rmtree(final_dir)
        os.rename(stage_dir, final_dir)

    report["bundle_dir"] = str(final_dir)
    if args.archive:
        archive_path, sha_path = _create_archive(final_dir, out_dir, bundle_id)
        report["archive"] = str(archive_path)
        report["archive_sha256_file"] = str(sha_path)

    for w in report["warnings"]:
        print(f"WARN: {w}", file=sys.stderr)
    print(json.dumps(report, indent=2, sort_keys=True))
    return 0


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--verify-only", type=Path, help="Only self-check an existing bundle directory")
    p.add_argument("--board", choices=sorted(BOARD_TO_DEVICE), default="kebab", help="Target SM8250 board")
    p.add_argument("--bundle-id", help="Bundle ID (default: sm8250-<board>-6.18-<commit9>)")
    p.add_argument("--ksrc", default=str(DEFAULT_KSRC), help="Path to 6.18 kernel repo")
    p.add_argument("--kdir", default=str(DEFAULT_KDIR), help="Path to kernel O= build output")
    p.add_argument("--kernel-release", help="Explicit kernel.release override")
    p.add_argument("--commit", help="Explicit 40-char git commit hash override")
    p.add_argument("--modules-dir", default=str(DEFAULT_MODULES_DIR), help="Directory with external 6.18 .ko files")
    p.add_argument("--module", action="append", default=[], help="Explicit .ko filename or absolute path (repeatable)")
    p.add_argument("--boot-noksu", help="Prebuilt non-KSU Boot v2 image")
    p.add_argument("--boot-ksu", help="Prebuilt KSU LKM Boot v2 image")
    p.add_argument("--boot-custom", help="Prebuilt custom Boot v2 image")
    p.add_argument("--dtbo", help="Optional custom dtbo.img (default: dtbo.mode=stock)")
    p.add_argument("--symvers", help="Path to vmlinux.symvers (default: <kdir>/vmlinux.symvers)")
    p.add_argument("--no-symvers", action="store_true", help="Skip bundling/checking vmlinux.symvers")
    p.add_argument("--vendor-rc", help="Override generated etc/init/init.sm8250-6.18.rc")
    p.add_argument("--vendor-modprobe", help="Override generated bin/vendor_modprobe_618.sh")
    p.add_argument("--llvm-strip", help="Path to llvm-strip binary")
    p.add_argument("--strip-debug", dest="strip_debug", action="store_true", default=True,
                   help="Strip .debug* sections on staged .ko files (default: enabled)")
    p.add_argument("--no-strip-debug", dest="strip_debug", action="store_false",
                   help="Do not auto-strip .debug* sections on staged .ko files")
    p.add_argument("--require-clean", action="store_true", help="Fail if kernel worktree is dirty")
    p.add_argument("--out-dir", help="Parent output directory for <bundle_id>/")
    p.add_argument("--archive", action="store_true", help="Also write <bundle_id>.tar.zst and .sha256")
    p.add_argument("--force", action="store_true", help="Replace existing output <bundle_id>/")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        if args.verify_only:
            expected_dev = BOARD_TO_DEVICE[args.board]["device"] if args.board else ""
            report = verify_bundle(args.verify_only.resolve(), expected_device=expected_dev)
            for w in report["warnings"]:
                print(f"WARN: {w}", file=sys.stderr)
            print(json.dumps(report, indent=2, sort_keys=True))
            return 0
        if not args.out_dir:
            raise BundleError("--out-dir is required")
        return build_bundle(args)
    except BundleError as exc:
        print(f"FAIL: export_kernel_bundle(6.18): {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
