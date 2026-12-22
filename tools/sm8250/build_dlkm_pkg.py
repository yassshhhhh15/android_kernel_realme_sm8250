#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Package 6.18.*-gated DLKM auto-loader module zip."""

import argparse, hashlib, zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--target", required=True)
    p.add_argument("--module-dir", required=True, type=Path)
    p.add_argument("--out", required=True, type=Path)
    args = p.parse_args()

    loader_dir = REPO_ROOT / "boards" / "common" / "dlkm-loader"
    mod_list = (REPO_ROOT / "boards" / "common" / "modules.vendor.common").read_text(encoding="utf-8").splitlines()
    modules = [m.strip() for m in mod_list if m.strip() and not m.strip().startswith("#")]

    args.out.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(args.out, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for fname in ("module.prop", "post-fs-data.sh", "service.sh"):
            zf.write(loader_dir / fname, arcname=fname)
        for mod in modules:
            ko = args.module_dir / mod
            if not ko.is_file():
                raise FileNotFoundError(f"missing built module: {ko}")
            zf.write(ko, arcname=f"modules/{mod}")
    sha256 = hashlib.sha256(args.out.read_bytes()).hexdigest()
    print(f"Packaged DLKM bundle ({args.target}): {args.out} (sha256={sha256})")


if __name__ == "__main__":
    main()
