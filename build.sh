#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Unified build & packaging entry point for SM8250 (Kona) Linux 6.18.
set -euo pipefail

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
REQUESTED_OPLUS_TARGET="${OPLUS_TARGET:-}"
OPLUS_TARGET="${OPLUS_TARGET:-kebab}"
BUILD_MODE="${BUILD_MODE:-fast}"
JOBS="${JOBS:-$(nproc --all)}"
KERNEL_OUT="${KERNEL_OUT:-$ROOT_DIR/out/core}"
KDIR="${KDIR:-$KERNEL_OUT}"
MODULES_OUT="${MODULES_OUT:-$ROOT_DIR/out/modules}"

usage() {
  cat <<USAGE
Usage: [OPLUS_TARGET=<board>] $0 <command> [args]

Commands:
  info          List registered SM8250 targets, or inspect one OPLUS_TARGET
  dtb           Compile 6.18 SM8250 DTB(s) (--all or selected OPLUS_TARGET)
  core          Configure, embed multi-DTB handoff table, and build arm64 Image
                Options: --single-dtb (embed only OPLUS_TARGET DTB)
  modules       Build out-of-tree modules under modules/ against KDIR
  pack-boot     Pack Boot v2 image from stock boot.img + built Image
  package-dlkm  Build 6.18.*-gated DLKM auto-loader zip bundle
  help          Show this message

Environment overrides:
  OPLUS_TARGET, BUILD_MODE (fast|release), KERNEL_OUT, KDIR, MODULES_OUT,
  JOBS, CLANG_PATH, RUST_BIN_DIR, BINDGEN, LIBCLANG_PATH
USAGE
}

setup_toolchain() {
  if [[ -n "${CLANG_PATH:-}" ]]; then
    export PATH="$CLANG_PATH:$PATH"
    # bindgen/clang-sys expects CLANG_PATH to point to a binary, not a PATH dir list.
    if [[ ! -x "$CLANG_PATH" || -d "$CLANG_PATH" ]]; then
      unset CLANG_PATH
    fi
  fi
  if [[ -n "${RUST_BIN_DIR:-}" ]]; then
    export PATH="$RUST_BIN_DIR:$PATH"
  fi
  for tool in clang ld.lld llvm-ar llvm-nm llvm-objcopy llvm-objdump llvm-readelf llvm-strip; do
    command -v "$tool" >/dev/null 2>&1 || {
      echo "error: missing LLVM tool '$tool' (set CLANG_PATH)" >&2
      exit 2
    }
  done
  MAKE_ARGS=(
    -C "$ROOT_DIR"
    O="$KERNEL_OUT"
    ARCH=arm64
    LLVM=1
    LLVM_IAS=1
    CC=clang
    LD=ld.lld
    AR=llvm-ar
    NM=llvm-nm
    OBJCOPY=llvm-objcopy
    OBJDUMP=llvm-objdump
    READELF=llvm-readelf
    STRIP=llvm-strip
    HOSTCC=clang
    HOSTCXX=clang++
    HOSTLD=ld.lld
    -j"$JOBS"
  )
  if command -v rustc >/dev/null 2>&1; then
    MAKE_ARGS+=(RUSTC="$(command -v rustc)")
  fi
  if [[ -n "${BINDGEN:-}" ]]; then
    MAKE_ARGS+=(BINDGEN="$BINDGEN")
  elif command -v bindgen >/dev/null 2>&1; then
    MAKE_ARGS+=(BINDGEN="$(command -v bindgen)")
  fi
}

REQUIRED_CONFIGS=(
  CONFIG_RUST
  CONFIG_ASHMEM
)

verify_rust_toolchain() {
  mkdir -p "$KERNEL_OUT"
  if ! make "${MAKE_ARGS[@]}" rustavailable >/dev/null 2>&1; then
    echo "error: Rust toolchain check failed ('make rustavailable'); CONFIG_RUST and CONFIG_ASHMEM would be silently dropped." >&2
    echo "hint: set CLANG_PATH, LIBCLANG_PATH, RUST_BIN_DIR, and BINDGEN before running '$0 core'." >&2
    make "${MAKE_ARGS[@]}" rustavailable >&2 || true
    exit 2
  fi
}

verify_required_configs() {
  local cfg="${1:-$KERNEL_OUT/.config}"
  if [[ ! -f "$cfg" ]]; then
    echo "error: kernel config not found: $cfg" >&2
    exit 2
  fi
  local missing=()
  local sym
  for sym in "${REQUIRED_CONFIGS[@]}"; do
    if ! grep -qx "${sym}=y" "$cfg"; then
      missing+=("$sym")
    fi
  done
  if (( ${#missing[@]} > 0 )); then
    echo "error: required kernel config(s) missing or disabled in $cfg: ${missing[*]}" >&2
    echo "error: SM8250 6.18 requires CONFIG_RUST=y and CONFIG_ASHMEM=y (without /dev/ashmem Android userspace fails to boot)." >&2
    echo "hint: verify CLANG_PATH, LIBCLANG_PATH, RUST_BIN_DIR, and BINDGEN, then re-run '$0 core'." >&2
    exit 2
  fi
}

configure_kernel() {
  local skip_config_gate=0
  if [[ "${1:-}" == "--skip-config-gate" ]]; then
    skip_config_gate=1
  fi
  mkdir -p "$KERNEL_OUT"
  make "${MAKE_ARGS[@]}" gki_defconfig
  local frags=("$ROOT_DIR/arch/arm64/configs/sm8250_618.fragment")
  if [[ "$BUILD_MODE" == "fast" ]]; then
    frags+=("$ROOT_DIR/arch/arm64/configs/sm8250_debug.fragment")
  elif [[ "$BUILD_MODE" != "release" ]]; then
    echo "error: unsupported BUILD_MODE='$BUILD_MODE' (use fast or release)" >&2
    exit 2
  fi
  # Board options win over the shared ones, EXTRA_FRAGMENT wins over both.
  if [[ -f "$ROOT_DIR/boards/$OPLUS_TARGET/kernel.fragment" ]]; then
    frags+=("$ROOT_DIR/boards/$OPLUS_TARGET/kernel.fragment")
  fi
  if [[ -n "${EXTRA_FRAGMENT:-}" ]]; then
    frags+=("$EXTRA_FRAGMENT")
  fi
  KCONFIG_CONFIG="$KERNEL_OUT/.config" \
    "$ROOT_DIR/scripts/kconfig/merge_config.sh" -m -O "$KERNEL_OUT" \
    "$KERNEL_OUT/.config" "${frags[@]}"
  make "${MAKE_ARGS[@]}" olddefconfig
  if [[ "$skip_config_gate" -eq 0 ]]; then
    verify_required_configs "$KERNEL_OUT/.config"
  fi
}

cmd_info() {
  if [[ -z "$REQUESTED_OPLUS_TARGET" ]]; then
    python3 -B "$ROOT_DIR/tools/sm8250/target_identity.py" --list
  else
    python3 -B "$ROOT_DIR/tools/sm8250/target_identity.py" \
      --target "$REQUESTED_OPLUS_TARGET" --info
  fi
}

cmd_dtb() {
  setup_toolchain
  local single=0
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --single) single=1; shift ;;
      --all) single=0; shift ;;
      *) echo "error: unknown dtb option: $1" >&2; exit 2 ;;
    esac
  done
  [[ -f "$KERNEL_OUT/.config" ]] || configure_kernel --skip-config-gate
  local dtbs=()
  if [[ "$single" -eq 1 && -n "$REQUESTED_OPLUS_TARGET" ]]; then
    mapfile -t dtbs < <(python3 -B "$ROOT_DIR/tools/sm8250/target_identity.py" \
      --target "$REQUESTED_OPLUS_TARGET" --handoff-dtbs)
  else
    mapfile -t dtbs < <(python3 -B "$ROOT_DIR/tools/sm8250/target_identity.py" --handoff-dtbs)
  fi
  make "${MAKE_ARGS[@]}" "${dtbs[@]}"
}

cmd_core() {
  local single_dtb=0
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --single-dtb) single_dtb=1; shift ;;
      *) echo "error: unknown core option: $1" >&2; exit 2 ;;
    esac
  done
  setup_toolchain
  verify_rust_toolchain
  echo "=== [1/4] Configure SM8250 6.18 (BUILD_MODE=$BUILD_MODE) ==="
  configure_kernel

  local dtbs=()
  if [[ "$single_dtb" -eq 1 ]]; then
    mapfile -t dtbs < <(python3 -B "$ROOT_DIR/tools/sm8250/target_identity.py" \
      --target "$OPLUS_TARGET" --handoff-dtbs)
  else
    mapfile -t dtbs < <(python3 -B "$ROOT_DIR/tools/sm8250/target_identity.py" --handoff-dtbs)
  fi

  echo "=== [2/4] Build SM8250 6.18 DTB(s): ${dtbs[*]} ==="
  make "${MAKE_ARGS[@]}" "${dtbs[@]}"

  echo "=== [3/4] Generate embedded multi-DTB handoff table ==="
  local dtb_paths=()
  for d in "${dtbs[@]}"; do
    dtb_paths+=("$KERNEL_OUT/arch/arm64/boot/dts/$d")
  done
  mkdir -p "$KERNEL_OUT/arch/arm64/kernel"
  python3 -B "$ROOT_DIR/tools/sm8250/gen_fdt_table.py" \
    --out "$KERNEL_OUT/arch/arm64/kernel/sm8250-dtb-table.inc" \
    "${dtb_paths[@]}"

  echo "=== [4/4] Compile arm64 Image ==="
  make "${MAKE_ARGS[@]}" Image modules_prepare
  verify_required_configs "$KERNEL_OUT/.config"
  if [[ -f "$KERNEL_OUT/vmlinux.symvers" ]] && [[ ! -f "$KERNEL_OUT/Module.symvers" || "$KERNEL_OUT/vmlinux.symvers" -nt "$KERNEL_OUT/Module.symvers" ]]; then
    cp -f "$KERNEL_OUT/vmlinux.symvers" "$KERNEL_OUT/Module.symvers"
  fi
  ls -lh "$KERNEL_OUT/arch/arm64/boot/Image"
  printf "Kernel release: %s\n" "$(cat "$KERNEL_OUT/include/config/kernel.release")"
}

cmd_modules() {
  setup_toolchain
  [[ -f "$KDIR/.config" ]] || {
    echo "error: KDIR does not contain a built kernel (.config missing): $KDIR" >&2
    exit 2
  }
  verify_required_configs "$KDIR/.config"
  if [[ ! -f "$KDIR/scripts/module.lds" ]]; then
    make "${MAKE_ARGS[@]}" O="$KDIR" modules_prepare
  fi
  if [[ ! -f "$KDIR/Module.symvers" && -f "$KDIR/vmlinux.symvers" ]]; then
    cp -f "$KDIR/vmlinux.symvers" "$KDIR/Module.symvers"
  fi
  local out_target="$MODULES_OUT/$OPLUS_TARGET"
  mkdir -p "$out_target"
  make -C "$ROOT_DIR/modules" \
    KSRC="$ROOT_DIR" KDIR="$KDIR" OUT_MODS="$out_target" \
    OPLUS_TARGET="$OPLUS_TARGET" JOBS="$JOBS" all
}

cmd_pack_boot() {
  python3 -B "$ROOT_DIR/tools/sm8250/pack_boot.py" --target "$OPLUS_TARGET" "$@"
}

cmd_package_dlkm() {
  python3 -B "$ROOT_DIR/tools/sm8250/build_dlkm_pkg.py" --target "$OPLUS_TARGET" "$@"
}

case "${1:-help}" in
  info) shift; cmd_info "$@" ;;
  dtb) shift; cmd_dtb "$@" ;;
  core) shift; cmd_core "$@" ;;
  modules) shift; cmd_modules "$@" ;;
  pack-boot) shift; cmd_pack_boot "$@" ;;
  package-dlkm) shift; cmd_package_dlkm "$@" ;;
  help|-h|--help) usage ;;
  *) echo "error: unknown command: $1" >&2; usage >&2; exit 2 ;;
esac
