# SM8250 Linux 6.18 Unified Kernel — Agent Guidelines

## 1. Canonical Repository & Scope
- **Authoritative repo**: `android_kernel_oneplus_sm8250_6.18` (branch `main`).
- All SM8250 Linux 6.18 work — core kernel, Device Trees, defconfig fragments, out-of-tree modules (`modules/camera/`, `modules/msm_vidc/`), board descriptors (`boards/`), and build/pack tooling (`tools/sm8250/`, `build.sh`) — **must be edited directly in this repository**.
- Do not write new 6.18 patches into retired legacy staging trees.

## 2. Mandatory Multi-Device Architecture Rules
All supported SM8250 (Kona) targets (`kebab` / `19805`, `findx3` / `20061`, and family projects in `tools/sm8250/target_profiles.json`) share **one core `Image`** and **one multi-DTB embedded FDT handoff table**:

1. **Zero per-device `#ifdef` in C code**:
   - Never add device-specific `#ifdef` guards or single-board `of_machine_is_compatible()` checks to `arch/`, `drivers/`, `net/`, `sound/`, or `modules/`.
   - Differentiate hardware via SoC compatibility (`of_machine_is_compatible("qcom,sm8250")`), Device Tree properties, `oplus,dtsi_no` / `oplus,project-id` lookup tables, or runtime probing.
2. **Layered Device Tree structure (`arch/arm64/boot/dts/qcom/`)**:
   - `sm8250-oplus-common.dtsi` (+ shared subsystem `.dtsi`, e.g., `sm8250-camera.dtsi`, `sm8250-oplus-thermal.dtsi`): SoC, PMIC (`pm8150`/`pm8150b`/`pm8150l`), thermal, CVP, SDX55M, audio, USB/Type-C, and 2S charging shared across OPLUS/OnePlus/Realme SM8250 devices.
   - `sm8250-oneplus-common.dtsi`: peripherals shared by OnePlus 8/8T/9R series (e.g., dual-Hall alert slider).
   - `sm8250-oplus-<project_id>.dts` & `sm8250-oplus-<project_id>-camera.dtsi`: strictly per-project differences (reserved-memory, panel, touch FOD bounds, flash/sensor BOM, wireless charging, kmsg_wb partition).
3. **Unified Kconfig & Board Feature Flags**:
   - Shared kernel options go in `arch/arm64/configs/sm8250_618.fragment` (+ `sm8250_debug.fragment` for `BUILD_MODE=fast`).
   - Board metadata and out-of-tree feature toggles live in `boards/<target>/board.mk`, `OplusKernelEnvConfig.mk`, and `tools/sm8250/target_profiles.json`.
4. **Multi-DTB Build Gate (Required Before Any Commit)**:
   - Always build via `./build.sh core` (without `--single-dtb`) so **every** registered board DTB (`sm8250-oplus-19805.dtb`, `sm8250-oplus-20061.dtb`, etc.) compiles cleanly into `sm8250-dtb-table.inc`.

## 3. Standard Build & Packaging Commands
```bash
export CLANG_PATH="/path/to/llvm-19/bin"
export LIBCLANG_PATH="/path/to/llvm-19/lib"
export RUST_BIN_DIR="/path/to/rustc-1.85.1/bin"
export BINDGEN="/path/to/bindgen"

# 1. Core Image + multi-DTB handoff table (all registered targets)
OPLUS_TARGET=kebab ./build.sh core

# 2. Out-of-tree modules (msm-vidc.ko + camera.ko)
OPLUS_TARGET=kebab KDIR="$PWD/out/core" ./build.sh modules

# 3. Pack Boot v2 image (optional KSU LKM)
OPLUS_TARGET=kebab ./build.sh pack-boot \
  --stock-boot /path/to/stock-boot.img \
  --kernel-image out/core/arch/arm64/boot/Image \
  --ksu-init /path/to/ksuinit \
  --ksu-ko out/ksu-lkm/kernelsu.ko \
  --out out/images/boot-kebab-6.18-ksulkm.img
```

## 4. Device Safety, Testing & Git Discipline
- **Never** run live `rmmod` on running devices or `ioremap`/read unverified MMIO physical addresses.
- **Never** `git push`, merge PRs, or permanently flash `boot`/`vendor` without explicit user approval (`fastboot boot` RAM test for iteration).
- **No porting plans or working notes in the code tree**: Never place or commit porting plans, audit reports, implementation proposals, agent handoff docs, or temporary investigation notes into the tracked kernel tree (including `Documentation/`, `Documentation/sm8250/`, or repo root). Keep all planning, audit, and handoff documents under gitignored `out/` (e.g., `out/plans/`, `out/docs/`) or outside the kernel repository.
- Follow `CONTRIBUTING.md`: atomic subsystem-prefixed commits, no binaries/secrets/host paths, no ephemeral phase/stage labels in commit subjects or code, preserve unrelated uncommitted work, and verify live under SELinux `Enforcing` before marking a subsystem `VERIFIED`.
