# Mwrt · Mainline Linux 7.3.9 Pure-Source Firmware for ZTE U60 Pro (MU5250)

<p>
  <a href="./README.zh-CN.md"><img src="https://img.shields.io/badge/%E8%AF%AD%E8%A8%80-%E7%AE%80%E4%BD%93%E4%B8%AD%E6%96%87-2563eb?style=for-the-badge" alt="简体中文" /></a>
  <a href="https://mwrt.me"><img src="https://img.shields.io/badge/Official_Site-mwrt.me-fa6232?style=for-the-badge" alt="Official Website" /></a>
  <a href="https://mwrt.me/demo.php"><img src="https://img.shields.io/badge/Live_Demo-WebUI_Preview-16a34a?style=for-the-badge" alt="Live Demo" /></a>
  <a href="./LICENSE"><img src="https://img.shields.io/badge/License-GPL--3.0--or--later-64748b?style=for-the-badge" alt="License" /></a>
</p>

**Mwrt** is an independent **Mainline Linux `7.3.9`** + **OpenWrt `25.12.6`** dual-slot firmware source project for the **ZTE U60 Pro (`MU5250` · Qualcomm Snapdragon X75 `SDX75` + FastConnect 7800 `WCN7850`)**.

- **Official Website**: https://mwrt.me
- **Interactive Live WebUI Demo**: https://mwrt.me/demo.php

> [!IMPORTANT]
> **Source-Only Distribution**: This repository distributes **pure source code only** — it does **not** include prebuilt binaries, firmware images, or online one-click flash links. You must extract the factory wireless calibration files from your own device, compile the firmware and dual-slot installer locally from source, and then flash your self-compiled bundle from **Stock ZTE OS**.

---

## WebUI Preview

### Desktop Management Console (`http://mwrt.me`)

<p align="center">
  <img src="./docs/images/pc-overview.png" width="100%" alt="Mwrt Desktop WebUI — Dawn Frosted-Glass Overview" />
</p>
<p align="center">
  <img src="./docs/images/pc-modem-night.png" width="100%" alt="Mwrt Desktop WebUI — Night Dark-Glass 5G Baseband Overview" />
</p>

### Mobile Touch Console (`http://mwrt.me/u60/`)

<table>
  <tr>
    <td width="33.3%" align="center">
      <img src="./docs/images/mobile-home.png" width="100%" alt="Mobile Overview — 5G-A 3CC & IPA Offload" /><br />
      <sub><b>Overview · 5G-A 3CC & IPA Offload</b></sub>
    </td>
    <td width="33.3%" align="center">
      <img src="./docs/images/mobile-signaling.png" width="100%" alt="Mobile 3GPP RRC/NAS Live Signaling" /><br />
      <sub><b>3GPP RRC / NAS Live Signaling</b></sub>
    </td>
    <td width="33.3%" align="center">
      <img src="./docs/images/mobile-wifi7-night.png" width="100%" alt="Mobile Wi-Fi 7 320 MHz & MLO Night Theme" /><br />
      <sub><b>Wi-Fi 7 · 6 GHz 320 MHz & MLO</b></sub>
    </td>
  </tr>
</table>

---

## Key Highlights

- **Mainline Linux `7.3.9` + OpenWrt `25.12.6`**: Custom `SDX75` device tree (`sdx75-zte-mu5250.dts`), PCIe Gen3, MPSS remoteproc, Type-C USB 3.1 dual-role (`CDC-NCM` LAN / USB host tethering / **18W OTG reverse fast charging**), unplugged `s2idle` deep sleep, and QMI baseband thermal throttling.
- **IPAv6.0 + Wi-Fi 7 WDI3 Hardware Offload**: Native mainline `ipa` DDR hardware NAT, 802.3 header insertion, and `ath12k` WDI3 hardware rings with dual-stack IPv4 NAT + IPv6 `nf_flowtable` offload, plus concurrent 2.4G / 5G / **6 GHz `320 MHz` (`EHT320`)** AP support.
- **Deep 5G Baseband Integration & Full-Stack Voice**: Native `AF_QIPCRTR` dual-stack data session management, real-time NR/LTE carrier aggregation & 3GPP RRC/NAS signaling decoder, band/PCI cell locking, dual-SIM IMEI readout, **16 kHz EVS-WB 5G VoNR / VoLTE** calls (browser WebAudio dialer + standard SIP extension), and built-in `lpac` eUICC profile management.
- **`mwrt.me` Default Local Gateway Domain & Dual WebUI**: Built-in LAN DNS resolves **`mwrt.me`** directly to the router's own LAN IP (`192.168.0.1` by default, automatically tracking LAN subnet changes), paired with a frosted-glass desktop LuCI theme and `/u60/` touch-first mobile console.
- **Non-Destructive A/B Dual-Slot Coexistence & Power-Button OS Switching**:
  - **Slot A (`_a`)**: Preserves 100% of **Stock ZTE OS**. Long-pressing the physical Power button inside Stock OS pops up a native **"切换至 Mwrt 系统" (Switch to Mwrt)** button on the touchscreen.
  - **Slot B (`_b`)**: Runs **Mwrt `7.3.9`**. Long-pressing the physical Power button on the Mwrt touchscreen lets you tap **"原厂系统" (Stock OS)** to reboot cleanly back into Slot A, with real coulomb-counter battery percentage synchronized across both OSes (`/cache/battery_percent`).
- **Pre-Kernel Physical Reset (`GPIO 93`) Fastboot Anti-Brick**:
  - Both Slot A and Slot B boot images embed a bare-metal pre-kernel `TLMM GPIO 93` check before Linux starts. Holding the physical **Reset pinhole (`GPIO 93`)** for ~0.5–1s during power-on or reboot writes the PMK8550 SDAM bootloader flag and jumps straight into **Fastboot mode**.
  - Slot B is additionally protected by an **EL2 Gunyah 60-second hardware watchdog**, a **90-second userspace health supervisor**, and `ramoops` crash logs.

---

## Step 1: Compile Firmware & Dual-Slot Installer from Source

### 1. Prepare Build Host (Ubuntu 22.04 / 24.04 `x86_64` or `aarch64`, ≥ 60 GB free disk space)

```bash
sudo apt update
sudo apt install -y build-essential clang lld llvm flex bison gawk gettext \
  git curl wget rsync unzip xz-utils file python3 python3-distutils-extra \
  python3-setuptools libncurses-dev libssl-dev zlib1g-dev swig golang-go
```

The NAS crypto bridge requires Rust `1.88+` and `rustup`; the build script installs
its `aarch64-unknown-linux-musl` target when it is missing.

Clone the repository:

```bash
git clone https://github.com/Jack-bin183/Mwrt-Mu5250.git
cd Mwrt-Mu5250
```

### 2. Extract Factory Wireless Calibration & Firmware from Your U60 Pro

Proprietary Qualcomm/ZTE wireless blobs are not distributed in this repository. Connect your U60 Pro running **Stock ZTE OS** with root SSH enabled (default `192.168.0.1`) and run:

```bash
./scripts/extract-stock-firmware.sh root@192.168.0.1
```

> If you only have browser **WebSSH** access on Stock ZTE OS, pack the files on the device first:
> ```sh
> tar -czf /tmp/u60-fw.tar.gz -C / \
>   firmware/image/kiwi/amss20.bin \
>   firmware/image/kiwi/phy_ucode20.elf \
>   firmware/image/kiwi/bdwlan.elf \
>   firmware/image/kiwi/regdb.bin \
>   lib/firmware/regulatory.db
> ```
> Copy `/tmp/u60-fw.tar.gz` to your build host and import it via:
> ```bash
> ./scripts/extract-stock-firmware.sh --from-archive /path/to/u60-fw.tar.gz
> ```

### 3. Run the End-to-End Pure-Source Build

```bash
./scripts/build-from-source.sh
```

This script automatically builds everything from source:
1. Clones and builds **OpenWrt `v25.12.6`** (`aarch64_generic` musl toolchain, base rootfs, and subreaper `procd`);
2. Cross-compiles static `FreeType 2.13.3`, all custom C daemons, the Slot A Fastboot anti-brick patcher, and the 60 FPS DRM/KMS touchscreen UI;
3. Cross-compiles static `qrtr` / `rmtfs` daemons and packages the `pycrate` 3GPP signaling runtime;
4. Downloads mainline **Linux `7.3.9`** from `kernel.org`, applies `kernel-7.3.9/patches/linux-7.3.9-u60pro-core.patch` plus all U60 Pro board drivers/DTS, compiles `Image` + `sdx75-zte-mu5250.dtb`, and signs `kernel-7.3.9/mwrt-7.3.9-boot.img` (`AVB_LE`);
5. Outputs your self-compiled Stock-OS dual-slot installer bundle into `release/`:
   - `release/u60-install.sh`
   - `release/mwrt-u60pro-7.3.9-installer.tar.gz`
   - `release/mwrt-u60pro-7.3.9-installer.tar.gz.sha256`

---

## Step 2: Flash Your Self-Compiled Bundle from Stock ZTE OS

> **Prerequisites**: Device booted into **Stock ZTE OS** on ZTE U60 Pro (`MU5250`), root SSH or WebSSH enabled, and battery ≥ 30%.

### Option A: Offline Local Package Flash (Recommended)

1. Upload your locally compiled installer script and archive to `/tmp/` on Stock ZTE OS:
   ```bash
   scp release/u60-install.sh release/mwrt-u60pro-7.3.9-installer.tar.gz root@192.168.0.1:/tmp/
   ```
2. Run the installer in the Stock ZTE OS **SSH / WebSSH (`root`)** shell:
   ```sh
   sh /tmp/u60-install.sh --file /tmp/mwrt-u60pro-7.3.9-installer.tar.gz
   ```

### Option B: Local LAN Build-Host HTTP Flash

1. Serve `release/` over HTTP on your build host (assuming build host LAN IP is `192.168.0.2`):
   ```bash
   python3 -m http.server 8000 --directory release
   ```
2. Run on Stock ZTE OS **SSH / WebSSH (`root`)**:
   ```sh
   wget -qO- http://192.168.0.2:8000/u60-install.sh | sh -s -- --base-url http://192.168.0.2:8000
   ```

The installer automatically:
- Backs up original `boot_a` and `boot_b` partitions into `/data/openwrt-custom/state/`;
- Injects and re-signs the pre-kernel `GPIO 93` Fastboot anti-brick header into **Slot A (`boot_a`)** with full SHA-256 readback verification;
- Flashes your signed **`mwrt-7.3.9-boot.img`** into **Slot B (`boot_b`)** with full SHA-256 readback verification;
- Migrates your Stock Wi-Fi SSID/password & LAN subnet settings, installs the Stock long-press Power menu switcher, sets Slot B active, and reboots into **Mwrt `7.3.9`**.

---

## Step 3: In-System Online Update

Once Mwrt is running, version upgrades are handled from **System → Online Update** — no Stock-OS reflash needed:

- Fetch `manifest.json` from the update source and compare it with `/etc/mwrt-version`;
- Download the installer package and `u60-install.sh`, verifying **both SHA-256 digests**; any mismatch aborts before a single partition is written;
- Hand the verified package to `u60-install.sh` for a **config-preserving upgrade**: stage into a new version directory → flash the signed Slot B kernel with readback verification → atomically switch the `current` symlink;
- Only `/data/openwrt-custom` and Slot B `boot_b` are touched; the Stock Slot A system, baseband and signed boot partitions stay untouched, and a failed first boot rolls back automatically via `rollback_on_fail`;
- Reboot manually to activate the new version.

CLI equivalents:

```sh
u60-update check     # check for updates (key=value output)
u60-update start     # download, verify and start the upgrade
u60-update status    # progress and result
```

The default source is `https://mwrt.me/update/u60pro/manifest.json`; when no manifest is published there the page reports "cannot fetch update manifest", and you can point it at your own source:

```sh
uci set u60_update.global.manifest_url='https://your-source/manifest.json'
uci commit u60_update
```

Manifest format, publishing (`package-mwrt-installer.py` emits `release/manifest.json`) and troubleshooting: **[docs/online-update.md](./docs/online-update.md)**.

---

## Access, Dual-OS Switching & Anti-Brick Recovery

| Entry | Default URL / Command | Notes |
| :--- | :--- | :--- |
| **Desktop WebUI** | `http://mwrt.me` or `http://192.168.0.1` | User `root`, password set during install (`admin` by default) |
| **Mobile Touch WebUI** | `http://mwrt.me/u60/` | Optimized for phone browsers & full-screen home-screen apps |
| **Web VoNR Phone** | `https://mwrt.me/cgi-bin/luci/admin/modem/voice` | Browser 5G VoNR / VoLTE calling (HTTPS required for mic access) |
| **SSH Terminal** | `ssh root@mwrt.me` | Port `22`, shares the same password as WebUI |

### Dual-Slot Switching & Recovery

1. **Long-Press Power Button to Switch OS**:
   - In **Mwrt (Slot B)**: Hold the Power button for 1.5s → tap **"原厂系统" (Stock OS)** on the LCD to reboot into Slot A Stock ZTE OS.
   - In **Stock ZTE OS (Slot A)**: Hold the Power button for 1.5s → tap **"切换至 Mwrt 系统" (Switch to Mwrt)** below the power menu to reboot into Slot B Mwrt.
   - CLI equivalent: `u60-bootctl stock && reboot` (to Slot A) or `u60-bootctl mwrt && reboot` (to Slot B).
2. **Physical Reset Pinhole -> Fastboot (Hardware Anti-Brick)**:
   - Hold the physical **Reset pinhole (`GPIO 93`)** with a SIM ejector pin for ~1s while powering on or rebooting to enter Qualcomm `Fastboot` mode before kernel boot.
   - Run `fastboot set_active a && fastboot reboot` to return immediately to Slot A Stock ZTE OS, or `fastboot boot` to test custom kernels in RAM.
3. **Lossless Uninstall Back to Pure Single-Slot Stock OS**:
   ```sh
   sh /tmp/u60-install.sh --uninstall
   ```

---

## Repository Structure

```text
├── kernel-7.3.9/          # Mainline Linux 7.3.9 core patch, DTS, IPA/WDI3/display/power/audio drivers & AVB_LE signer
├── boot-dual-slot/        # A/B slot controller (u60-bootctl), Stock OS hooks & dual-slot installer template
├── rootfs-overlay/        # Mwrt 25.12.6 rootfs overlay, frosted-glass LuCI theme, mwrt.me DNS & management views
├── native-screen/         # 320x480 60 FPS DRM/KMS touchscreen UI, bootsplash & Stock OS power-menu hook
├── src/                   # QMI WWAN, DIAG/QSH signaling, VoNR/SIP voice, eUICC LPA & Slot A Fastboot patcher in C
├── configs/               # OpenWrt 25.12.6 build configurations
├── patches/               # OpenWrt procd subreaper & lpac eUICC patches
├── scripts/               # Factory firmware extractor, full source build script & installer packager
└── tests/                 # Automated regression test suite
```

---

## License

Released under the **[GPL-3.0-or-later](./LICENSE)** license.
