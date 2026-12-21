# FIXES — 审查驱动的缺陷修复（fork 本地工作副本）

基线：上游 Jack-bin183/Mwrt-Mu5250 main @ 70ef3144b1af（2026-12-20），codeload 快照。
本副本在其上按下述审查编号提交修复；未在任何真机上刷写或运行，语法级校验全部通过
（sh -n / bash -n / python -m py_compile）。编号对应《Mwrt-Mu5250-审查报告.md》。

## 已修复

| 编号 | 文件 | 修复内容 |
|------|------|----------|
| H1 | boot-dual-slot/decide-boot.sh | Reset 键正则改 gpio-?93 并去掉 musl 不支持的 GNU 词边界转义，恢复硬件复位兜底 |
| H2 | kernel-7.3.9/mk_openwrt_initramfs.py | 90s 健康门仅在首次启动要求 SSH/HTTP 在听（ml-first-boot-done 标记）；稳态续租去掉 :0016 条件，用户关闭 dropbear/uhttpd 不再触发重启循环 |
| H3 | kernel-7.3.9/mk_openwrt_initramfs.py | 关机充电循环每秒续租 240s，充电期间不再被硬件看门狗重启 |
| H4 | boot-dual-slot/u60-install.sh.in | 安装时区分 skipped 与 write/verify 失败：写失败立即用原厂备份还原并回读校验，还原失败禁止切槽/重启；备份保存失败中止。卸载时 boot_a 还原失败即中止（不切槽不重启），boot_b 还原失败明确告警 |
| M1 | kernel-7.3.9/qcom_gunyah_failsafe.c | 防御性：f000000.pinctrl 找不到时回退尝试 f100000.pinctrl（真实 label 待真机确认） |
| M2 | boot-dual-slot/u60-install.sh.in | boot_b 原厂备份改为首次写入前强制：全镜像扫描识别是否已是 Mwrt（避免污染备份），blockdev 取真实尺寸，dd 失败/空文件/gzip 校验失败即中止，记录 sha256 |
| M3 | u60-install.sh.in + mk_openwrt_initramfs.py | 切换 current 前把旧 rootfs 保留为 .prev 并写 previous_rootfs + rollback_on_fail，自动回滚不再是死代码；首次健康启动后解除 rollback_on_fail（.prev 保留供手动 rollback） |
| M4 | u60-install.sh.in + rc.common.wrapper | rc.common 备份失败即中止；wrapper 两处 source 加存在性守卫，.stock 缺失时写 kmsg 并退出而非静默瘫痪 |
| M6 | boot-dual-slot/u60-install.sh.in | awk 改用 -v q 传引号 + index() 匹配，去掉 BusyBox 兼容性存疑的 \x27 转义 |
| M7 | boot-dual-slot/u60-install.sh.in | 切槽结果显式校验，失败即中止不重启；在 Mwrt 内卸载时明确列出未完成项（boot_b 未还原、数据未清），不再谎报"纯净原厂" |
| L1 | kernel-7.3.9/build_kernel_7_3_9.sh | 内核源码包支持 sha256 sidecar 校验（无 sidecar 时显式告警）；核心补丁改 dry-run 预检 + 成功标记文件，杜绝半补丁树被跳过 |
| L2 | kernel-7.3.9/mk_bootimg.py | AVB 公钥回验改用 tempfile 随机路径并清理，消除固定 /tmp 路径抢占风险 |
| L3 | scripts/package-mwrt-installer.py | 跳过硬链接/设备节点等特殊 tar 条目、剥除 setuid/setgid/sticky 位时输出告警，不再静默 |
| L4 | scripts/build-from-source.sh | lpac 缓存 hash 不符自动删除重下，重下后仍不符才报错退出 |
| L5 | rootfs-overlay/usr/libexec/u60-ram-keepalive.sh | 健康源与 H2 新策略对齐（LAN 在即可续租），去掉对无人创建的 SSH/HTTP 条件的依赖 |
| L6 | boot-dual-slot/decide-boot.sh | grep -c 无匹配时不再产生 "0\n0" 双行（|| true 替代 || echo 0） |
| L7 | boot-dual-slot/u60-install.sh.in | 写分区前按 by-name 符号链接核对 boot_a/boot_b/system_a 与硬编码分区号一致，不符即中止 |
| L8 | boot-dual-slot/u60-install.sh.in | dropbearkey 失败不再在 set -e 下中途流产，密钥存在才 chmod/备份 |

## 未改动 / 待真机验证

- M5（A 槽防砖 stub 注入阈值 vs 5.15 head.S 布局）：需要真机 test-patch 数据才能判断是否恒跳过，未盲改 C 代码。H4 修复后 skipped 的 rc 码会如实 surfaced，可据此诊断。
- M1 的真实 TLMM label：已做双 label 防御，最终应以真机 /sys/kernel/u60_failsafe 日志确认。
- M6 的 awk 行为与 read -r -t 12：需在原厂 BusyBox 上回归。
- H2/H3 看门狗行为：需真机验证首次启动门、关 SSH 后稳态、关机充电续租。
- 本副本所有修改仅通过语法级校验，未编译固件、未刷机。

## 提交划分

1. fix(boot): H1 + L6（decide-boot.sh）
2. fix(initramfs): H2 + H3 + M3 解除（mk_openwrt_initramfs.py）
3. fix(installer): H4 + M2 + M3 武装 + M4 + M6 + M7 + L7 + L8（u60-install.sh.in, rc.common.wrapper）
4. fix(failsafe): M1 防御（qcom_gunyah_failsafe.c）
5. fix(build): L1 + L2 + L3 + L4（build_kernel, mk_bootimg, package, build-from-source）
6. fix(overlay): L5（u60-ram-keepalive.sh）
7. docs: FIXES.md


## 第二轮修复（2026-12-21，commit 4a2835e）

自查首轮 7 个 commit：无回归（H1-H4 / M1-M4 / M6 / M7 / L1-L8 逻辑复核通过；续行符与 printf 转义已在首轮自查中修正并复验）。审查首轮未覆盖文件后新增修复：

| 编号 | 文件 | 问题 | 修复 |
|------|------|------|------|
| N1 | scripts/extract-stock-firmware.sh | `set -euo pipefail` 下 `find … \| head -n 1`：head 提前退出使 find 收 SIGPIPE（退出 141），pipefail 传播致脚本偶发中止 | 改 `find … -print -quit`（编译机 GNU find），无管道无 SIGPIPE |
| N2 | native-screen/build.sh | 同型隐患：`ls -d … \| head -n 1` 取工具链/目标目录 | 改 glob 数组 `_tc=(…)` / `_tgt=(…)` 取首元素，去掉管道 |

mk_ath12k_board2.py 全文复核：ELF/regdb magic 断言 + 内核精确 API-2 解析器往返校验（BDF 与 REGDB 双名匹配）齐全，未见缺陷。tests/ 为测试代码，不影响固件产物，未改。kernel core patch（5457 行）体量大，本轮未逐行审。

## 修复日志（按轮次）

- **第一轮** 2026-12-21 09:55（本地提交）/ 10:31（推送 fork）：7 commit
  - c3c852c fix(boot) — H1 + L6
  - 115a4ed fix(initramfs) — H2 + H3 + M3 解除
  - e9e35a2 fix(installer) — H4 + M2 + M3 武装 + M4 + M6 + M7 + L7 + L8
  - 0a8cfae fix(failsafe) — M1 防御
  - e47fa5a fix(build) — L1 + L2 + L3 + L4
  - 1b8cffb fix(overlay) — L5
  - 030ae51 docs — FIXES.md
  - 验证：sh -n / bash -n / py_compile 全过；cherry-pick 无冲突；push 70ef314..030ae51；远端核验 commits 列表 / decide-boot.sh:229 gpio-?93 / FIXES.md 通过。
- **第二轮** 2026-12-21 10:4x：1 commit
  - 4a2835e fix(scripts) — N1 + N2
  - 验证：bash -n 两脚本通过；push 030ae51..4a2835e；远端核验 extract 脚本 print -quit / build.sh _tc=( 落位。
- **授权**：GitHub 设备码（账号 wypgb），token 已存入 gh keyring（gh auth status ✓ Logged in），后续 gh / git 可直接使用。
- **边界**：未编译固件、未刷机、未动设备与上游。M5（A 槽防砖阈值）、M1 真实 TLMM label、M6 在原厂 BusyBox 的 awk/read -t 行为、H2/H3 看门狗实际表现仍需真机回归。


## 第三轮：待核项实证定性（2026-12-21，commit 92e9753 + 日志）

用本机 stock boot_a 备份（D:/mu5250/backup-original/boot_a.img.gz，sha256 2cc76da7…）与上游 DTS 对剩余"待核"项逐一定性：

| 编号 | 结论 | 实证 |
|------|------|------|
| M5 | **非缺陷**（本机 stock boot_a 上注入正常进行） | 解析 Android boot img（header v2，kernel_size 51,917,312，page 4096）→ arm64 Image：code0=0xfa405a4d（EFI "MZ" 魔数，不可动），code1=0x147fffff 为 B 指令 → target_off=0x2000000 ≫ 阈值 0x11000；stub_off=0x1fff000 处 4KB cave 全零；按 C 逻辑扫描 R_AARCH64_RELATIVE(0x403) 重定位图案 0 命中 ⇒ patch_slot_a_buffer 返回 0（注入进行），不会恒跳过。审查时担心的"vanilla 5.15 primary_entry 紧贴头部"不适用于本 ZTE 内核布局（primary_entry 在 0x2000000）。 |
| M1 | **原代码正确**，撤销首轮投机性回退 | 上游 sdx75.dtsi：`tlmm: pinctrl@f000000 { reg = <0x0 0x0f000000 0x0 0x400000>; }` ⇒ gpiochip label `f000000.pinctrl` 正确。首轮加的 `f100000.pinctrl` 回退基于对 qpic 显示注释的误读，是死代码，已删除并加注释标明上游依据（commit 92e9753）。 |
| M6 read -t | **安全，无需改** | 安装器密码提示 `read -r -t 12 _in_pw < /dev/tty 2>/dev/null`：若 BusyBox 未编译 read 超时支持，read 立即报错（非法选项）→ _in_pw 空 → `ADMIN_PASS="${_in_pw:-admin}"` 落回文档默认 admin；不会挂起、不会失败。awk \x27 部分已在首轮 M6 修复。 |

**保留待核（不盲改）**：qcom_qpic_display.c:62 注释把 TLMM 基址写成 0x0f100000（与上游 dtsi 0x0f000000 不一致），其 EBI2_BOOT_SELECT 绝对地址 0x0f198028 落在 TLMM reg 范围内，但正确偏移需 qcom pinctrl 驱动/TRM 佐证，无权威依据前保留原值、仅标注释疑点。H2/H3 看门狗代码已修，实际运行时回归需刷入主线固件才能验证（未经确认不刷机）。

## 修复日志（第三轮）

- 92e9753 fix(failsafe) — M1 撤销投机回退、恢复并注释确认正确的 f000000.pinctrl
- 日志 commit — 本节
- 验证：boot_a 实证解析（M5 注入进行）、上游 dtsi 核对（M1）、安装器代码分析（M6）；failsafe.c 改回单 label 后结构复核通过。
- 边界：未编译、未刷机、未动设备与上游。
