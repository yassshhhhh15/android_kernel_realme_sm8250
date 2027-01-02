# SM8250 (Kona) Linux 6.18 Unified Kernel

Unified Android Common Kernel (`6.18.68`, `android17-6.18-lts`) tree for
Qualcomm SM8250 (Kona) OPLUS / OnePlus / Realme devices with mainline-first
SoC drivers, native ACK `CONFIG_RUST` + `CONFIG_ASHMEM`, and SELinux
`Enforcing` support.

## Architecture

All supported SM8250 devices share **one core `Image`** built directly on top
of Linux 6.18 mainline drivers while preserving stock OPLUS ABL and Android /
ColorOS vendor compatibility:

1. **Board-Agnostic Core (`arch/`, `drivers/`, `fs/`, `net/`, `security/`, `sound/`)**:
   Mainline SM8250 SoC, DRM/DPU1/DSI (per-panel bit clock & 7nm PHY timings),
   QDSP6/SoundWire/`q6voice` MHI, `ath11k` Wi-Fi 6 + `p2p0`, FastRPC, TZ ICE,
   external SDX55M ESOC/MHI/QMAP, 2S charging (`BQ28Z610`/`MP2650`/`DA9313`/`RK826`),
   `PM8008`/QPNP Flash LED v2, `AW8697` haptics, and `msm/synx` + `msm/cvp`
   with `arm-smmu` secure pagetable sharing and camera CB IOVA reservations.
   Enhanced with generic SM8250/ColorOS ABI bridges (ION, legacy QSEECom, F2FS
   48B inode compat, RPMB UFS ioctl, API 30 `netlink_xperm` fallback, shared
   OPLUS OFP display bridge). Zero per-device `#ifdef` forks.
2. **Multi-DTB Embedded FDT Handoff (`arch/arm64/kernel/sm8250-fdt-handoff.h`)**:
   Stock ABL merges the stock DTBO onto the stock 4.19 DTB and populates
   `/memory` (incl. `ddr_device_type`), `/chosen`, and `/firmware/android/vbmeta`.
   During early boot, `setup_machine_fdt()` reads `oplus,dtsi_no` from the
   stock FDT, matches the corresponding Linux 6.18 mainline DTB from the
   kernel's `__initconst` multi-DTB table, copies runtime bootloader
   properties, and normalizes `/soc@0 -> /soc` and `usb@a600000 -> dwc3@a600000`.
3. **Layered Device Trees (`arch/arm64/boot/dts/qcom/`)**:
   - `sm8250-oplus-common.dtsi`: Shared SM8250 OPLUS SoC baseline (audio,
     `q6voice`/DMIC, NFC, Type-C/USB 3.0 DRD, 2S charging, SDX55M PCIe2/PMX55/ESOC,
     CAMCC, and CVP).
   - `sm8250-oneplus-common.dtsi`: Shared OnePlus 8/8T/9R peripherals
     (dual-Hall alert slider).
   - `sm8250-camera.dtsi`: Shared SM8250 Spectra SoC camera graph (CPAS, SMMU
     CBs, CSIPHY, IFE/CSID, ICP, JPEG, FD, CCI0/1).
   - `sm8250-oplus-<project_id>.dts` & `sm8250-oplus-<project_id>-camera.dtsi`:
     Per-project board and camera DTS matching stock `oplus,dtsi_no` (e.g.
     `19805`, `20061`).
4. **Minimal Out-of-Tree Modules (`modules/`)**:
   Houses legacy-ABI modules (`modules/msm_vidc/` for `msm-vidc.ko` and
   `modules/camera/` for `camera.ko` with DT-driven UAPI profile selection),
   built via `./build.sh modules` and packaged with a `6.18.*`-gated DLKM
   loader.
5. **Unified Multi-Device Build Framework**:
   `OplusKernelEnvConfig.mk`, `boards/`, `tools/sm8250/`, and `./build.sh`
   align with the `android_kernel_oneplus_sm8250_5.15` workflow.

## Supported SM8250 Targets

| `OPLUS_TARGET` | Device | Project ID | Slots | Crash Partition | 6.18 DTS | Status |
|---|---|---|---|---|---|---|
| `kebab` | OnePlus 8T (`KB2000`) | `19805` | A/B | `kernel_log` | `sm8250-oplus-19805.dts` | Primary bring-up verified (`Enforcing`: 5G SDX55M/Voice, Spectra Camera + CVP/SYNX, Display/FP, Audio/Haptics, Wi-Fi 6/P2P, Charging) |
| `findx3` | OPPO Find X3 (`PEDM00`) | `20061` | A-only | `oplusreserve5` | `sm8250-oplus-20061.dts` | Multi-DTB + S6E3HC3 + SSC + AW8697 + SDX55M + CVP + Camera DTSI wired (awaiting live test) |
| `spartan` | realme GT NEO 3T (`RMX3371`) / realme Q5 Pro (`RMX3372`) | `21623` / `21733` | Virtual A/B | none | `sm8250-oplus-21623.dts` | Live verified on `RMX3371` (5G SDX55M, Display/FP, FT3658U touch, all 5 cameras probe, all sensors, Charging) |

Additional SM8250 family projects registered in `tools/sm8250/target_profiles.json`:
`19811` (OnePlus 8 Pro), `19821` (OnePlus 8), `19855` (OnePlus 8 TMO),
`20809` (OnePlus 8T TMO), `20828` (OnePlus 9R), `21615` (Realme GT Master
Explorer), and `21619` (Realme GT Neo 2).

## Subsystem Status

Status below reflects live SELinux `Enforcing` verification on the reference
bring-up device (`kebab` / `19805`) and multi-device wiring across `19805` &
`20061`:

| Subsystem | Status | Highlights |
|---|---|---|
| Core Boot & Storage | `VERIFIED` | Multi-DTB FDT handoff, UFS + TZ wrapped-key ICE, ColorOS 48B F2FS inode compat, `/dev/sg*` RPMB, synchronous `sd` probe, `CONFIG_RUST` + `CONFIG_ASHMEM` |
| Display & Backlight | `VERIFIED` | MDSS/DPU1 + DSI0 7nm PHY (per-panel bit clock & timings), AMB655X `1080x2400 @ 120 Hz` (verified) & S6E3HC3 `1440x3216 @ 120 Hz` 10-bit DSC (wired), shared OPLUS OFP `/dev/oplus_display` + FOD `dim_alpha` LUT + DPU1 `PLANE_CUST` & dual-LM HW dim layer |
| GPU & Security | `VERIFIED` | Adreno 650 (`qcom-kgsl` + GMU), `/dev/qseecom`, `/dev/ion`, `/dev/dma_heap/*`, API 30 SELinux `netlink_xperm` fallback |
| Touchscreen, Keys & Haptics | `VERIFIED` | Synaptics S3908 TCM on-cell (DT-driven FOD bounds), `pm8941_pwrkey`, `gpio-keys` Vol+/Vol-, `AW8697` linear haptics (RichTap `/dev/awinic_haptic` + `oneshot`) |
| Optical Fingerprint | `VERIFIED` | `oplus_fp_common` + `goodix_optical_fp` + OFP HBM/`UI_READY` + S3908 FOD enrollment & unlock |
| Audio & Cellular Voice | `VERIFIED` | Dual `TFA98xx-v6` SmartPA + `FSA4480` Type-C mux + `WCD938x` + Q6ASM `S24_3LE`/LL + native `MSM_DMIC` (`lpass-{va,tx}-macro`) + `q6voice` APR/MHI (`VoiceMMode1/2`) |
| Wi-Fi 6, BT, NFC & Slider | `VERIFIED` | QCA6390 Wi-Fi 6 (`ath11k_pci` + `p2p0` Wi-Fi Direct / TapShare), Bluetooth (`sm8250_btpower` + `uart6`), SN100T NFC (`nq-nci`), dual-Hall alert slider (`tri_state_key`, `BOOT-PASSED`) |
| DSP, FastRPC & Sensors | `VERIFIED` | ADSP/CDSP/SLPI remoteprocs, legacy FastRPC compat ABI + `s2idle` freezer context restore, project-driven `sm8250_ssc` (`19805` & `20061` `SMEM_SENSOR` tables) |
| Charging, Type-C/PD & USB 3.0 | `VERIFIED` | Mainline `pm8150b_typec` (PD 3.0 DRD) + `usb_1_qmpphy` SuperSpeed + 2S stack (`BQ28Z610`, `MP2650` + OTG VBUS, `DA9313`, APSD settle bridge); `RK826` 65W SuperVOOC (`BOOT-PASSED`, `19805` & `20061` DT wired) |
| 5G External Modem (`SDX55M`) | `VERIFIED` | `pcie2` + GIC 64-vector MBI MSI pool + `PMX55` PON warm reset + `qcom_esoc` (`subsys_esoc0`) + `sm8250_mhi_{pci,uci,satellite,net}` + `qrtr/mhi` + software QMAP `rmnet`/`sm8250_rmnet_ctl` + `genl` group 31 (5G NR SA data + VoLTE/VoNR voice) |
| Spectra Camera, CVP & SYNX | `VERIFIED` | `CAMCC` `pm_runtime`/GDSC parents, `PM8008` camera PMIC, `leds-qpnp-flash-v2` (incl. `20061` 23 mA microscope ring LED), `VIDEO_CC_MVS1_CLK`, built-in `msm/synx` & `msm/cvp` (SSR reset/power-off + IRQ balance), `arm-smmu` CVP secure pagetables & camera CB IOVA reservations, out-of-tree `camera.ko` + per-board camera DTSIs (`19805` all 5 sensors + CVP SSR verified; `20061` wired) |
| Video Codec (`msm-vidc`) | `VERIFIED` | Out-of-tree `modules/msm_vidc/` (`msm-vidc.ko`), `/dev/video32,33` HW decode & encode |

## Quick Start

```bash
# List registered targets or inspect resolved feature matrix
./build.sh info
OPLUS_TARGET=kebab ./build.sh info
OPLUS_TARGET=findx3 ./build.sh info

# Build shared 6.18 arm64 Image + embedded multi-DTB handoff table
# BUILD_MODE=fast (default, LTO_NONE) or BUILD_MODE=release (ThinLTO)
# Pass --single-dtb to embed only the selected OPLUS_TARGET DTB
CLANG_PATH=/path/to/llvm-19/bin \
LIBCLANG_PATH=/path/to/llvm-19/lib \
RUST_BIN_DIR=/path/to/rustc-1.85.1/bin \
BINDGEN=/path/to/bindgen \
  OPLUS_TARGET=kebab ./build.sh core

# Build out-of-tree modules (msm-vidc.ko + camera.ko) against the core build
# Toggle individual modules via OPLUS_FEATURE_MSM_VIDC / OPLUS_FEATURE_CAMERA
CLANG_PATH=/path/to/llvm-19/bin \
  OPLUS_TARGET=kebab KDIR=out/core ./build.sh modules

# Pack Boot v2 image from a stock boot.img (preserves stock ABL DTB)
OPLUS_TARGET=kebab ./build.sh pack-boot \
  --stock-boot /path/to/stock-boot.img \
  --kernel-image out/core/arch/arm64/boot/Image \
  --out out/images/boot-kebab-6.18.img

# Package 6.18.*-gated DLKM auto-loader zip (msm-vidc.ko + camera.ko)
OPLUS_TARGET=kebab ./build.sh package-dlkm \
  --module-dir out/modules/kebab \
  --out out/dlkm/sm8250_618_dlkm.zip
```

## Documentation

- [CONTRIBUTING.md](CONTRIBUTING.md) — Commit message format and repository rules

## Credits & Acknowledgements

This bring-up builds on upstream Linux / AOSP and several open-source
Qualcomm / OnePlus / OPLUS kernel projects:

| Project / Reference | Repository / Source | Contributions & Reference Scope |
|---|---|---|
| **Android Common Kernel (`android17-6.18-lts`)** | [android.googlesource.com/kernel/common](https://android.googlesource.com/kernel/common) | Upstream Linux `6.18.68` ACK baseline (`32ad3c73f`) |
| **OnePlus 9RT (`martini`) 6.18 Kernel & Modules** | [github.com/one899/android_kernel_oneplus_martini](https://github.com/one899/android_kernel_oneplus_martini)<br>[github.com/one899/android_kernel_modules_and_devicetree_oneplus_martini](https://github.com/one899/android_kernel_modules_and_devicetree_oneplus_martini) | Linux 6.18 embedded FDT handoff design, legacy QSEECom & QTEE SHM bridge, FastRPC legacy compat ABI, Goodix optical fingerprint & OFP notifier bridge, SN100T NFC (`nq-nci`), dual-Hall `tri_state_key`, Synaptics S3908 TCM on-cell touch, ASoC/Camera/CVP 6.18 adaptations, and DLKM layout references |
| **Qualcomm Linux KGSL (`gfx-kernel.le.0.0`)** | [github.com/qualcomm-linux/kgsl](https://github.com/qualcomm-linux/kgsl)<br>[github.com/qualcomm-linux/meta-qcom](https://github.com/qualcomm-linux/meta-qcom) | Upstream-compatible Adreno KGSL GPU driver (`drivers/gpu/qcom-kgsl/`) |
| **OnePlus 8 / 8T Mainline Community** | [github.com/Xo666/mainline-instantnoodle](https://github.com/Xo666/mainline-instantnoodle)<br>[github.com/SQL0106/oneplus-8-mainline](https://github.com/SQL0106/oneplus-8-mainline)<br>Caleb Connolly / postmarketOS (`linux-mdss-dsi-panel-driver-generator`) | Samsung AMB655X DSC panel driver, SM8250 mainline DTS, and 7nm DSI PHY / CMD mode references |
| **SM8250 OPLUS / OnePlus Kernel Lineage** | [github.com/toraidl/android_kernel_oneplus_sm8250_5.15](https://github.com/toraidl/android_kernel_oneplus_sm8250_5.15)<br>[github.com/toraidl/android_kernel_oneplus_sm8250](https://github.com/toraidl/android_kernel_oneplus_sm8250) | Unified multi-device build framework (`OplusKernelEnvConfig.mk`, `boards/`, `tools/sm8250/`), `msm-vidc`, `camera.ko`, `msm/cvp` & `msm/synx`, SDX55M ESOC/MHI/QMAP & `q6voice`, 2S `oplus_charging`, `aw8697`, `oplus_kmsg_wb`, and SM8250 hardware BOM / fixes |
| **OPLUS / OnePlus, Qualcomm CAF & KernelSU** | [github.com/tiann/KernelSU](https://github.com/tiann/KernelSU) & vendor GPL releases | Original vendor GPL drivers (`msm-vidc`, Spectra `camera`, `msm/cvp`, `msm/synx`, `qcom_esoc`, `nq-nci`, `tri_state_key`, `goodix_optical_fp`, `qseecom`, `synaptics_tcm_oncell`, `aw8697`, `leds-qpnp-flash-v2`) and optional `kernelsu.ko` LKM boot packaging |
