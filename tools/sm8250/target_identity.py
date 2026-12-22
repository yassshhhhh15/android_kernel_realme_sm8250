#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""SM8250 Linux 6.18 target registry and board.mk identity inspector."""

import argparse, json, re, sys
from pathlib import Path

PROFILE_PATH = Path(__file__).with_name("target_profiles.json")
REPO_ROOT = Path(__file__).resolve().parents[2]


def load_data():
    data = json.loads(PROFILE_PATH.read_text(encoding="utf-8"))
    if data.get("schema_version") != 1 or not isinstance(data.get("targets"), dict):
        raise ValueError("malformed target_profiles.json")
    return data


def parse_board_mk(target):
    mk_path = REPO_ROOT / "boards" / target / "board.mk"
    if not mk_path.is_file():
        raise ValueError(f"missing board.mk for target '{target}'")
    vals = {}
    for line in mk_path.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^\s*([A-Z0-9_]+)\s*\?=\s*(.+?)\s*$", line)
        if m:
            vals[m.group(1)] = m.group(2)
    return vals


def cmd_list(data):
    print("Registered SM8250 6.18 OPLUS_TARGET boards:")
    for name, info in data["targets"].items():
        status = "ready" if info.get("dts_ready") else "planned"
        slots = "A/B" if info["ab_slots"] else "A-only"
        print(f"  {name:<8} {info['device_name']:<16} project={info['project_id']} "
              f"slots={slots:<6} part={info['partition']:<14} dtb={info['dtb_name']} [{status}]")
    print(f"\nSM8250 family project registry ({len(data['family_projects'])} projects):")
    for pid, meta in data["family_projects"].items():
        print(f"  {pid}: {meta['device']} ({meta['codename']})")


def cmd_info(data, target):
    if target not in data["targets"]:
        raise ValueError(f"unsupported target '{target}'")
    info = data["targets"][target]
    mk = parse_board_mk(target)
    if str(info["project_id"]) != mk.get("OPLUS_PROJECT_ID"):
        raise ValueError(f"project_id mismatch for {target}")
    print(f"OPLUS_TARGET={target}")
    for k, v in mk.items():
        print(f"{k}={v}")
    print(f"DTS_READY={'yes' if info.get('dts_ready') else 'no'}")


def cmd_handoff_dtbs(data, target=None):
    targets = [target] if target else list(data["targets"].keys())
    out = []
    for t in targets:
        if t not in data["targets"]:
            raise ValueError(f"unsupported target '{t}'")
        info = data["targets"][t]
        if target and not info.get("dts_ready"):
            raise ValueError(f"target '{t}' does not have an active 6.18 DTS yet")
        if info.get("dts_ready"):
            out.append(info["dtb_name"])
            out.extend(info.get("extra_dtbs", []))
    if not out:
        raise ValueError("no ready 6.18 DTBs configured")
    for d in out:
        print(d)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--list", action="store_true")
    p.add_argument("--target")
    p.add_argument("--info", action="store_true")
    p.add_argument("--handoff-dtbs", action="store_true")
    args = p.parse_args()
    data = load_data()
    if args.list:
        cmd_list(data)
    elif args.handoff_dtbs:
        cmd_handoff_dtbs(data, args.target)
    elif args.info and args.target:
        cmd_info(data, args.target)
    else:
        p.error("specify --list, --handoff-dtbs, or --target <t> --info")


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        sys.exit(2)
