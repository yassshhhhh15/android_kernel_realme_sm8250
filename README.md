# SM8250 (Kona) Linux 6.18 Unified Kernel

Unified Android Common Kernel (`6.18.68`, `android17-6.18-lts`) tree for
Qualcomm SM8250 (Kona) OPLUS / OnePlus / Realme devices with mainline-first
SoC drivers, native ACK `CONFIG_RUST` + `CONFIG_ASHMEM`, and SELinux
`Enforcing` support.

## Architecture

All supported SM8250 devices share **one core `Image`** built directly on top
of Linux 6.18 mainline drivers while preserving stock OPLUS ABL and Android /
ColorOS vendor compatibility:

1. **Board-Agnostic Core (`arch/`, `drivers/`, `fs/`, `net/`, `sound/`)**:
   Mainline SM8250 SoC, DRM/DPU1/DSI, QDSP6/SoundWire, `ath11k` Wi-Fi 6,
   FastRPC, and TZ ICE drivers enhanced with generic SM8250/ColorOS ABI
   bridges (ION, legacy QSEECom, F2FS 48B inode compat, RPMB UFS ioctl,
   shared OPLUS OFP display bridge). Zero per-device `#ifdef` forks.
2. **Multi-DTB Embedded FDT Handoff (`arch/arm64/kernel/sm8250-fdt-handoff.h`)**:
   Stock ABL merges the stock DTBO onto the stock 4.19 DTB and populates
   `/memory` (incl. `ddr_device_type`), `/chosen`, and `/firmware/android/vbmeta`.
   During early boot, `setup_machine_fdt()` reads `oplus,dtsi_no` from the
   stock FDT, matches the corresponding Linux 6.18 mainline DTB from the
   kernel's `__initconst` multi-DTB table, copies runtime bootloader
   properties, and normalizes `/soc@0 -> /soc` and `usb@a600000 -> dwc3@a600000`.
3. **Layered Device Trees (`arch/arm64/boot/dts/qcom/`)**:
   - `sm8250-oplus-common.dtsi`: Shared SM8250 OPLUS SoC baseline.
   - `sm8250-oneplus-common.dtsi`: Shared OnePlus 8/8T/9R peripherals.
   - `sm8250-oplus-<project_id>.dts`: Per-project board DTS matching stock `oplus,dtsi_no` (e.g. `sm8250-oplus-19805.dts`, `sm8250-oplus-20061.dts`).
4. **Minimal Out-of-Tree Modules (`modules/`)**:
   Houses legacy-ABI modules (currently `modules/msm_vidc/` for `msm-vidc.ko`),
   built via `./build.sh modules` and packaged with a `6.18.*`-gated loader.
5. **Unified Multi-Device Build Framework**:
   `OplusKernelEnvConfig.mk`, `boards/`, `tools/sm8250/`, and `./build.sh`
   align with the `android_kernel_oneplus_sm8250_5.15` workflow.

## Supported SM8250 Targets

| `OPLUS_TARGET` | Device | Project ID | Slots | Crash Partition | 6.18 DTS | Status |
|---|---|---|---|---|---|---|
| `kebab` | OnePlus 8T (`KB2000`) | `19805` | A/B | `kernel_log` | `sm8250-oplus-19805.dts` | Active bring-up (`Enforcing` desktop) |
| `findx3` | OPPO Find X3 (`PEDM00`) | `20061` | A-only | `oplusreserve5` | `sm8250-oplus-20061.dts` | Multi-DTB + S6E3HC3 + SSC + AW8697 wired (awaiting live test) |

Additional SM8250 family projects registered in `tools/sm8250/target_profiles.json`:
`19811` (OnePlus 8 Pro), `19821` (OnePlus 8), `19855` (OnePlus 8 TMO),
`20809` (OnePlus 8T TMO), `20828` (OnePlus 9R), `21615` (Realme GT Master
Explorer), and `21619` (Realme GT Neo 2).

## Quick Start

```bash
# List registered targets or inspect resolved feature matrix
./build.sh info
OPLUS_TARGET=kebab ./build.sh info

# Build shared 6.18 arm64 Image + embedded multi-DTB handoff table
# BUILD_MODE=fast (default, LTO_NONE) or BUILD_MODE=release (ThinLTO)
CLANG_PATH=/path/to/llvm-19/bin \
RUST_BIN_DIR=/path/to/rustc-1.85.1/bin \
BINDGEN=/path/to/bindgen \
  OPLUS_TARGET=kebab ./build.sh core

# Build out-of-tree modules (msm-vidc.ko) against the core build
CLANG_PATH=/path/to/llvm-19/bin \
  OPLUS_TARGET=kebab KDIR=out/core ./build.sh modules

# Pack Boot v2 image from a stock boot.img (preserves stock ABL DTB)
OPLUS_TARGET=kebab ./build.sh pack-boot \
  --stock-boot /path/to/stock-boot.img \
  --kernel-image out/core/arch/arm64/boot/Image \
  --out out/images/boot-kebab-6.18.img

# Package 6.18.*-gated DLKM auto-loader zip
OPLUS_TARGET=kebab ./build.sh package-dlkm \
  --module-dir out/modules/kebab \
  --out out/dlkm/sm8250_618_dlkm.zip
```

## Documentation

- [PORTING_PLAN.md](PORTING_PLAN.md) — Current bring-up status matrix and roadmap
- [CONTRIBUTING.md](CONTRIBUTING.md) — Commit message format and repository rules

## Credits & Acknowledgements

This bring-up builds on upstream Linux / AOSP and several open-source
Qualcomm / OnePlus / OPLUS kernel projects:

| Project / Reference | Repository / Source | Contributions & Reference Scope |
|---|---|---|
| **Android Common Kernel (`android17-6.18-lts`)** | [android.googlesource.com/kernel/common](https://android.googlesource.com/kernel/common) | Upstream Linux `6.18.68` ACK baseline (`32ad3c73f`) |
| **OnePlus 9RT (`martini`) 6.18 Kernel & Modules** | [github.com/one899/android_kernel_oneplus_martini](https://github.com/one899/android_kernel_oneplus_martini)<br>[github.com/one899/android_kernel_modules_and_devicetree_oneplus_martini](https://github.com/one899/android_kernel_modules_and_devicetree_oneplus_martini) | Linux 6.18 embedded FDT handoff design, legacy QSEECom & QTEE SHM bridge, FastRPC legacy compat ABI, Goodix optical fingerprint & OFP notifier bridge, SN100T NFC (`nq-nci`), dual-Hall `tri_state_key`, Synaptics S3908 TCM on-cell touch, ASoC 6.18 adaptations, and DLKM layout references |
| **Qualcomm Linux KGSL (`gfx-kernel.le.0.0`)** | [github.com/qualcomm-linux/kgsl](https://github.com/qualcomm-linux/kgsl)<br>[github.com/qualcomm-linux/meta-qcom](https://github.com/qualcomm-linux/meta-qcom) | Upstream-compatible Adreno KGSL GPU driver (`drivers/gpu/qcom-kgsl/`) |
| **OnePlus 8 / 8T Mainline Community** | [github.com/Xo666/mainline-instantnoodle](https://github.com/Xo666/mainline-instantnoodle)<br>[github.com/SQL0106/oneplus-8-mainline](https://github.com/SQL0106/oneplus-8-mainline)<br>Caleb Connolly / postmarketOS (`linux-mdss-dsi-panel-driver-generator`) | Samsung AMB655X DSC panel driver, SM8250 mainline DTS, and 7nm DSI PHY / CMD mode references |
| **SM8250 OPLUS / OnePlus Kernel Lineage** | [github.com/toraidl/android_kernel_oneplus_sm8250_5.15](https://github.com/toraidl/android_kernel_oneplus_sm8250_5.15)<br>[github.com/toraidl/android_kernel_oneplus_sm8250](https://github.com/toraidl/android_kernel_oneplus_sm8250) | Unified multi-device build framework (`OplusKernelEnvConfig.mk`, `boards/`, `tools/sm8250/`), `msm-vidc` Venus/Iris2 source, `oplus_kmsg_wb`, and SM8250 hardware BOM / fixes |
| **OPLUS / OnePlus, Qualcomm CAF & KernelSU** | [github.com/tiann/KernelSU](https://github.com/tiann/KernelSU) & vendor GPL releases | Original vendor GPL drivers (`msm-vidc`, `nq-nci`, `tri_state_key`, `goodix_optical_fp`, `qseecom`, `synaptics_tcm_oncell`) and optional `kernelsu.ko` LKM boot packaging |
