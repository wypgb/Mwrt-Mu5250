# Mwrt · U60 Pro (MU5250) 主线 Linux 7.3.9 纯源码固件工程

<p>
  <a href="./README.md"><img src="https://img.shields.io/badge/Language-English-2563eb?style=for-the-badge" alt="English" /></a>
  <a href="https://mwrt.me"><img src="https://img.shields.io/badge/%E5%AE%98%E6%96%B9%E7%BD%91%E7%AB%99-mwrt.me-fa6232?style=for-the-badge" alt="官方网站" /></a>
  <a href="https://mwrt.me/demo.php"><img src="https://img.shields.io/badge/%E5%9C%A8%E7%BA%BF%E6%BC%94%E7%A4%BA-%E4%BD%93%E9%AA%8C%E5%90%8E%E5%8F%B0-16a34a?style=for-the-badge" alt="在线体验后台" /></a>
  <a href="./LICENSE"><img src="https://img.shields.io/badge/%E5%BC%80%E6%BA%90%E5%8D%8F%E8%AE%AE-GPL--3.0--or--later-64748b?style=for-the-badge" alt="License" /></a>
</p>

**Mwrt** 是面向 **U60 Pro (`MU5250` · 高通骁龙 X75 `SDX75` + FastConnect 7800 `WCN7850`)** 的独立主线 **Linux `7.3.9`** 与 **OpenWrt `25.12.7`** 双槽位定制固件源码工程。

- **项目官网**：https://mwrt.me
- **在线交互体验后台**：https://mwrt.me/demo.php

> [!IMPORTANT]
> **纯源码分发说明**：本仓库**仅提供纯源码工程，不包含任何预编译二进制程序、固件镜像或在线一键直刷链接**。使用前必须先在 Linux 编译环境中提取您本人设备的原厂无线校准文件并**自行完成全量编译**，生成本地刷机包后再在原厂系统中刷入。

> [!WARNING]
> **底包版本适配说明与刷机风险提示**：
> - 本项目主力开发与完整实测基于 **`V1.0.0B31`** 原厂固件底包，并已针对 **`B27` / `B28` 等同代 `V1.0.0` 底包**的无线 `regdb.bin` 格式与 A 槽 `boot_a` 引导桩重定位做了兼容适配；但不同版本或定制批次底包仍可能存在分区、基带或内核差异，**不保证在所有固件版本上 100% 正常工作**（建议优先升级至 `B31` 底包后再刷入）。
> - 刷写底层 `boot` 引导分区客观存在**无法开机的变砖风险**，请务必确认具备 Fastboot / 9008 救砖能力后自行斟酌承担风险。
> - **若您只是想尝鲜体验的普通用户**，强烈建议使用无需改写引导分区的用户态接管版本：**[https://github.com/Jack-bin183/openwrt-Mu5250](https://github.com/Jack-bin183/openwrt-Mu5250)**。

---

## 管理后台预览

### 桌面端管理后台 (`http://mwrt.me`)

<p align="center">
  <img src="./docs/images/pc-overview.png" width="100%" alt="Mwrt 桌面端管理后台 — 晨曦轻拟物玻璃概览" />
</p>
<p align="center">
  <img src="./docs/images/pc-modem-night.png" width="100%" alt="Mwrt 桌面端管理后台 — 夜幕暗色 5G 基带状态总览" />
</p>

### 手机端触屏控制台 (`http://mwrt.me/u60/`)

<table>
  <tr>
    <td width="33.3%" align="center">
      <img src="./docs/images/mobile-home.png" width="100%" alt="手机端概览 — 5G-A 三载波与 IPA 硬件卸载" /><br />
      <sub><b>概览 · 5G-A 三载波与 IPA 硬件直通</b></sub>
    </td>
    <td width="33.3%" align="center">
      <img src="./docs/images/mobile-signaling.png" width="100%" alt="手机端 3GPP RRC/NAS 实时信令解码" /><br />
      <sub><b>3GPP 空口 RRC / NAS 实时信令</b></sub>
    </td>
    <td width="33.3%" align="center">
      <img src="./docs/images/mobile-wifi7-night.png" width="100%" alt="手机端 Wi-Fi 7 320 MHz 与夜幕暗色主题" /><br />
      <sub><b>Wi-Fi 7 · 6 GHz 320 MHz 与 MLO</b></sub>
    </td>
  </tr>
</table>

---

## 核心特性

- **主线 Linux `7.3.9` + OpenWrt `25.12.7`**：完整适配 `SDX75` 设备树、PCIe Gen3、MPSS 远端处理器、Type-C USB 3.1 双角色（`CDC-NCM` 网卡 / 外接网卡 / 18W 反向快充）、`s2idle` 离电深度睡眠与基带温控策略。
- **IPAv6.0 + Wi-Fi 7 WDI3 硬件零拷贝加速**：打通主线 `ipa` DDR 硬件 NAT、802.3 头插入与 `ath12k` WDI3 独立硬件环形队列，支持 IPv4 NAT 与 IPv6 路由双栈硬件流表卸载，以及 2.4G / 5G / **6 GHz `320 MHz` (`EHT320`)** 热点并发。
- **5G 基带深度协同与全栈语音**：原生 `AF_QIPCRTR` 双栈驻网、载波聚合与邻区实时信令解码、锁频/锁小区、双卡槽 IMEI 读取、5G VoNR / VoLTE 高清通话（网页直拨与标准 SIP 分机）及内置 `lpac` eSIM 写卡管理。
- **`mwrt.me` 默认本机域名与双端自适应控制台**：局域网 DNS 默认将 **`mwrt.me`** 解析至路由器本机 LAN IP（默认 `192.168.0.1`，修改网段后自动同步）；访问根路径自动识别桌面浏览器与手机浏览器，分别进入桌面端轻拟物玻璃后台或 `/u60/` 移动端触屏控制台，并记忆手动切换偏好。
- **A/B 双槽位共存与原厂长按电源键切换**：
  - **A 槽 (`_a`)**：100% 保留原厂系统，在原厂系统**长按机身电源键**即可在弹出菜单中点击 **「切换至 Mwrt 系统」** 重启进入 B 槽。
  - **B 槽 (`_b`)**：运行 **Mwrt `7.3.9`**，在 Mwrt 小屏**长按机身电源键**点击 **「原厂系统」** 即可一键切回 A 槽原厂系统，双系统自动同步真实库仑计电量（`/cache/battery_percent`）。
- **内核引导前物理 Reset (`GPIO 93`) 直入 Fastboot 防砖**：
  - A 槽与 B 槽引导镜像均内置**裸机级内核入口前 `TLMM GPIO 93` 复位键监听**。无论系统配置如何，只要在开机或重启瞬间用取卡针按住机身 **Reset 复位孔** 约 0.5–1 秒，即可在 Linux 内核初始化之前直接写入 PMK8550 SDAM 引导标志并进入 **Fastboot 模式**。
  - B 槽同时配备 **EL2 Gunyah 60 秒硬件看门狗**、**90 秒用户态自检守护**与 `ramoops` 黑匣子日志。

---

## 第一步：从源码自行编译固件与安装器

### 1. 准备编译环境（推荐 Ubuntu 22.04 / 24.04 `x86_64` 或 `aarch64`，预留 ≥ 60 GB 磁盘空间）

```bash
sudo apt update
sudo apt install -y build-essential clang lld llvm flex bison gawk gettext \
  git curl wget rsync unzip xz-utils file python3 python3-distutils-extra \
  python3-setuptools libncurses-dev libssl-dev zlib1g-dev swig golang-go
```

NAS crypto bridge 需要 Rust `1.88+` 和 `rustup`；构建脚本会在缺少时自动安装
`aarch64-unknown-linux-musl` target。

克隆本源码仓库：

```bash
git clone https://github.com/Jack-bin183/Mwrt-Mu5250.git
cd Mwrt-Mu5250
```

### 2. 从您自己的 U60 Pro 原厂系统提取无线校准与固件

本仓库不包含专有无线固件二进制。连接运行原厂系统（推荐 **`V1.0.0B31`**，兼容 `B27` / `B28` 等同代底包，自动校验 `regdb.bin` 16-bit XOR 校验和）且已开启 root SSH 的 U60 Pro（默认 `192.168.0.1`），执行提取脚本自动导出 `WCN7850` 固件并生成 `board-2.bin`：

```bash
./scripts/extract-stock-firmware.sh root@192.168.0.1
```

> 若原厂系统仅开启了网页端 WebSSH，可先在 WebSSH 终端打包：
> ```sh
> tar -czf /tmp/u60-fw.tar.gz -C / \
>   firmware/image/kiwi/amss20.bin \
>   firmware/image/kiwi/phy_ucode20.elf \
>   firmware/image/kiwi/bdwlan.elf \
>   firmware/image/kiwi/regdb.bin \
>   lib/firmware/regulatory.db
> ```
> 将 `/tmp/u60-fw.tar.gz` 拷贝至编译机后执行 `./scripts/extract-stock-firmware.sh --from-archive /path/to/u60-fw.tar.gz`。

### 3. 执行全自动纯源码构建

```bash
./scripts/build-from-source.sh
```

脚本将依次从源码自动完成：
1. 拉取并编译 **OpenWrt `v25.12.7`** 基础根文件系统、交叉编译工具链与 `procd` 补丁；
2. 交叉编译静态 `FreeType 2.13.3`、全部 U60 Pro C 守护进程、Slot A Fastboot 防砖补丁工具以及 60 FPS 原生小屏程序；
3. 交叉编译静态 `qrtr` / `rmtfs` 守护进程并打包 `pycrate` 信令解码运行时；
4. 下载主线 **Linux `7.3.9`** 源码，打入 `kernel-7.3.9/patches/linux-7.3.9-u60pro-core.patch` 及全部板级驱动/设备树，编译并完成 `AVB_LE` 签名生成 `kernel-7.3.9/mwrt-7.3.9-boot.img`；
5. 在本地生成面向原厂系统的双槽刷机产物：
   - `release/u60-install.sh`
   - `release/mwrt-u60pro-7.3.9-installer.tar.gz`
   - `release/mwrt-u60pro-7.3.9-installer.tar.gz.sha256`

---

## 第二步：在原厂系统中刷入自编译固件

> **刷机前提**：设备处于 U60 Pro (`MU5250`) 原厂系统（推荐 **`V1.0.0B31`**；在非 `B31` 底包上刷入时脚本将弹出风险二次确认），已获取原厂 root SSH / WebSSH 终端权限，建议电量保持在 30% 以上。

### 方式 A：上传自编译安装包离线刷入（推荐）

1. 在编译机将刚编译生成的两个文件传入原厂系统的 `/tmp/` 目录：
   ```bash
   scp release/u60-install.sh release/mwrt-u60pro-7.3.9-installer.tar.gz root@192.168.0.1:/tmp/
   ```
2. 进入原厂系统 **SSH / WebSSH (`root`)** 终端执行刷机：
   ```sh
   sh /tmp/u60-install.sh --file /tmp/mwrt-u60pro-7.3.9-installer.tar.gz
   ```

### 方式 B：局域网编译机 HTTP 直传刷入

1. 在编译机的 `release/` 目录启动临时局域网 HTTP 服务（假设编译机局域网 IP 为 `192.168.0.2`）：
   ```bash
   python3 -m http.server 8000 --directory release
   ```
2. 在原厂系统 **SSH / WebSSH (`root`)** 终端执行：
   ```sh
   wget -qO- http://192.168.0.2:8000/u60-install.sh | sh -s -- --base-url http://192.168.0.2:8000
   ```

刷机脚本会自动完成以下全部工作：
- 备份原始 `boot_a` / `boot_b` 镜像至 `/data/openwrt-custom/state/`；
- 为 **A 槽原厂 `boot_a`** 无损注入内核引导前 `GPIO 93` Fastboot 防砖头并完成重签名与物理回读校验；
- 将自编译签名的 **`mwrt-7.3.9-boot.img`** 写入 **B 槽 `boot_b`** 并完成全字节 SHA-256 物理回读校验；
- 自动继承原厂系统的 Wi-Fi 名称、密码与网段配置，并为原厂系统安装**长按电源键切换菜单**；
- 将活动槽位切换至 B 槽并自动重启进入 **Mwrt `7.3.9`**。

---

## 第三步：系统内在线更新

刷入 Mwrt 之后，版本升级可在 **「系统 → 在线更新」** 完成，不必重走原厂刷机流程：

- 从更新源拉取 `manifest.json`，与本机 `/etc/mwrt-version` 比对版本；
- 下载安装包与 `u60-install.sh`，**逐个校验 SHA-256**，任一不符立即中止且不写任何分区；
- 校验通过后交给 `u60-install.sh` 执行**保配置升级**：写入独立版本目录 → 刷写 B 槽签名内核并回读校验 → 原子切换 `current` 链接；
- 只改动 `/data/openwrt-custom` 与 B 槽 `boot_b`；A 槽原厂系统、基带与签名引导分区不受影响，升级后首次启动失败由 `rollback_on_fail` 自动回退；
- 升级完成后手动重启即生效。

终端等价操作：

```sh
u60-update check     # 检查更新（输出 key=value 结果）
u60-update start     # 下载、校验并开始保配置升级
u60-update status    # 查看进度与结果
```

默认更新源指向 `https://mwrt.me/update/u60pro/manifest.json`；该路径未发布清单时页面会提示「无法获取更新清单」，可改为自建源：

```sh
uci set u60_update.global.manifest_url='https://你的源/manifest.json'
uci commit u60_update
```

清单格式、发布流程（`package-mwrt-installer.py` 直接产出 `release/manifest.json`）与排错见 **[docs/online-update.md](./docs/online-update.md)**。

---

## 登录、双系统互切与防砖说明

| 入口 | 默认地址 | 说明 |
| :--- | :--- | :--- |
| **桌面管理后台** | `http://mwrt.me` 或 `http://192.168.0.1` | 账号 `root`，密码为刷机时设置的密码（默认 `admin`） |
| **移动触屏后台** | `http://mwrt.me/u60/` | 针对手机浏览器与全屏操作优化 |
| **网页高清电话** | `https://mwrt.me/cgi-bin/luci/admin/modem/voice` | WebAudio / VoNR 浏览器语音通话（需 HTTPS 授权麦克风） |
| **SSH 终端** | `ssh root@mwrt.me` | 端口 `22`，与网页后台共用密码 |

### 双系统切换、备份位置与 Fastboot 救砖指南

#### 1. 分区对应关系与机内自动备份位置

Mwrt 从不改动原厂的 `system_a`（`/dev/mmcblk0p59`）、`system_b`（`/dev/mmcblk0p60`）、`modem_a`/`modem_b` 及射频校准分区。操作引导分区时请特别留意U60 Pro (`MU5250`) 的 GPT / Fastboot 分区命名：

| 槽位角色 | 块设备（原厂 / 宿主） | 块设备（Mwrt 容器内） | Fastboot 分区名 | 说明 |
| :--- | :--- | :--- | :--- | :--- |
| **A 槽引导（原厂）** | `/dev/mmcblk0p42` | `/proc/1/root/dev/mmcblk0p42` | **`boot`** *(注意无 `_a` 后缀！)* | 70 MiB (`73,400,320` 字节)，原厂 `5.15` 内核 |
| **B 槽引导（Mwrt）** | `/dev/mmcblk0p43` | `/proc/1/root/dev/mmcblk0p43` | **`boot_b`** | 70 MiB (`73,400,320` 字节)，主线 `7.3.9` 内核 |
| **A/B 槽位控制块** | `/dev/mmcblk0p46` | `/proc/1/root/dev/mmcblk0p46` | `recoveryinfo` | 由 `u60-bootctl` / `/sbin/abctl` 读写 |

首次通过 `u60-install.sh` 刷机时，脚本会自动在持久化的 `/data` 分区（`/dev/mmcblk0p68`，重刷内核不丢）生成带校验的原厂引导备份：
- **A 槽原始出厂引导备份**：`/data/openwrt-custom/state/stock-boot-a-orig.img.gz` *(若此前使用过 5.15 外部 `.ko` 解锁工具，同目录还会有 `stock-boot-a.img.gz`)*
- **B 槽原始出厂引导备份**：`/data/openwrt-custom/state/stock-boot-b-orig.img.gz`

> **电脑离线备份建议**：由于官方不公开 U60 Pro 完整线刷底包，建议将机内的 `stock-boot-a-orig.img.gz`（或直接导出 `dd if=/dev/mmcblk0p42 bs=1048576 count=70 > stock_boot_a.img`）拷到电脑保存；有条件可一并备份 `recoveryinfo`（`mmcblk0p46`）、`system_a`（`mmcblk0p59`）、`zteoverlay`（`mmcblk0p64`）以及本机独有的射频校准分区（`fsg`、`modemst1`、`modemst2`、`persist` —— **仅限本机恢复，严禁跨机互刷**）。

#### 2. Mwrt (B 槽) 与原厂系统 (A 槽) 互切方法

- **机身电源键菜单切换**：
  - 在 **Mwrt (B 槽)** 下：长按机身电源键 1.5 秒 → 点击屏幕上的 **「原厂系统」** → 自动重启回到 A 槽原厂系统。
  - 在 **原厂系统 (A 槽)** 下：长按机身电源键 1.5 秒 → 点击关机菜单下方的 **「切换至 Mwrt 系统」** → 重启进入 B 槽 Mwrt。
- **SSH / 终端命令行切换**：
  ```sh
  # 查看当前及下次启动槽位状态
  /data/openwrt-custom/bin/u60-bootctl status

  # 切回 A 槽（纯净原厂系统）
  /data/openwrt-custom/bin/u60-bootctl stock && reboot

  # 切到 B 槽（Mwrt 7.3.9 系统）
  /data/openwrt-custom/bin/u60-bootctl mwrt && reboot
  ```
  *(若在没有 `/data/openwrt-custom` 的纯原厂终端手动切槽，底层原生命令为 `/sbin/abctl --set_active 0 && reboot` 回 A 槽、`/sbin/abctl --set_active 1 && reboot` 去 B 槽。)*

#### 3. 将备份刷回 A 槽 / 无损卸载还原纯出厂状态

- **一键无损卸载并彻底还原原厂单系统（推荐）**：
  ```sh
  sh /tmp/u60-install.sh --uninstall --purge
  ```
  自动用机内备份恢复出厂 `boot_a` / `boot_b`（含物理回读 SHA-256 校验）、还原基带默认语音/锁频 NV、恢复原厂 `/etc/rc.common`、切回 A 槽并在原厂环境下清理 `/data/openwrt-custom`。
- **在 Mwrt 的 SSH 中手动将机内备份刷回 A 槽 (`mmcblk0p42`)**：
  ```sh
  # 方式一：使用内置校验与自动补零刷写工具
  /data/openwrt-custom/bin/u60-slot-a-fastboot-patch restore-slot-a \
    /data/openwrt-custom/state/stock-boot-a-orig.img.gz /proc/1/root/dev/mmcblk0p42

  # 方式二：使用 dd 手动刷回（先清零整块 70 MiB 分区，防止签名页后残留非零脏数据）
  dd if=/dev/zero of=/proc/1/root/dev/mmcblk0p42 bs=1048576 count=70 conv=fsync
  gzip -dc /data/openwrt-custom/state/stock-boot-a-orig.img.gz | \
    dd of=/proc/1/root/dev/mmcblk0p42 bs=1048576 conv=notrunc,fsync
  sync
  ```
  *(注：刷回纯出厂未修改的 `boot_a` 备份后，A 槽将恢复 100% 出厂字节，对应的“在 A 槽开机按 Reset 进 Fastboot”防砖桩也会被还原；B 槽的 Reset 进 Fastboot 不受影响。)*

#### 4. 系统无法启动时的 Fastboot 救砖与恢复

- **硬件看门狗自动回退**：B 槽内置 **EL2 60 秒硬件看门狗 + 90 秒启动健康自检**，若连续启动失败无需插电脑也会自动切回 A 槽原厂系统。
- **手动强制进入 Fastboot**：在关机插线开机或重启黑屏瞬间，用取卡针**按住机身物理 Reset 复位孔 (`GPIO 93`)** 约 1 秒，即可在内核引导前直入高通 `Fastboot` 模式（`fastboot devices` 可见）。
- **电脑端所需准备**：安装 Android `platform-tools`（`fastboot` 命令）、一根支持数据传输的 USB-C 线，以及一份带合法 `AVB_LE` 签名的原厂 `boot` 备份镜像（由 `stock-boot-a-orig.img.gz` 解压得到的 `stock_boot_a.img`）。
  1. **方法一（最通用，未解锁 `devinfo` 的零售机同样可用）—— 内存直启原厂内核**：
     由于 U60 Pro 除 GPT 标志外还通过私有 `recoveryinfo`（`mmcblk0p46`）管理启动槽位，直接不写盘从内存拉起原厂内核最稳妥：
     ```bash
     fastboot boot stock_boot_a.img
     ```
     待原厂 5.15 系统启动后，进终端执行 `/data/openwrt-custom/bin/u60-bootctl stock && reboot`（或 `sh u60-install.sh --uninstall`）即可永久固定回 A 槽原厂。
  2. **方法二（已解锁 `devinfo` 的设备）—— Fastboot 直接重刷引导分区**：
     注意 A 槽分区名为 **`boot`**（没有 `_a`）：
     ```bash
     fastboot flash boot stock_boot_a.img
     fastboot flash boot_b stock_boot_a.img
     fastboot --set-active=a
     fastboot reboot
     ```

---

## 工程目录结构

```text
├── kernel-7.3.9/          # 主线 Linux 7.3.9 核心补丁、DTS 设备树、IPA/WDI3/屏幕/电源/音频驱动与签名打包脚本
├── boot-dual-slot/        # A/B 双槽引导控制器 (u60-bootctl)、原厂系统钩子与原厂刷机脚本模板
├── rootfs-overlay/        # Mwrt 25.12.7 文件系统覆盖层、LuCI 玻璃主题、mwrt.me 本机解析与管理视图
├── native-screen/         # 320x480 60 FPS DRM/KMS 原生触控小屏 UI、开机动画与原厂长按电源菜单插件
├── src/                   # QMI 驻网、DIAG/QSH 信令、VoNR/SIP 语音、eSIM 及 Slot A 防砖注入 C 源码
├── configs/               # OpenWrt 25.12.7 编译配置
├── patches/               # OpenWrt procd 命名空间与 lpac eUICC 补丁
├── scripts/               # 原厂固件提取、全量纯源码交叉编译与原厂刷机包打包脚本
└── tests/                 # 自动化回归测试套件
```

---

## 开源许可

本工程遵循 **[GPL-3.0-or-later](./LICENSE)** 开源许可证发布。
