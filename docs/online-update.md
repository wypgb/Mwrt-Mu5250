# Mwrt 在线更新（u60-update）

Mwrt 在系统内提供「系统 → 在线更新」页面：从更新源拉取 `manifest.json`，比对版本，
下载安装包并校验 SHA-256 后，交给 `u60-install.sh` 执行**保配置升级**。

本页不触碰 A 槽原厂系统、基带分区与签名引导分区；Web 端通用 `sysupgrade` 刷机仍然禁用。

## 1. 更新链路

```
LuCI (system/u60update)
   │  fs.exec
   ▼
/usr/sbin/u60-update
   ├─ check   取 manifest.json → 写 /data/openwrt-custom/state/update_status
   ├─ start   后台任务: 下载安装包 → 校验 → 下载安装脚本 → 校验 → 执行安装
   └─ status  输出 key=value 状态，供页面轮询
   │
   ▼
u60-install.sh --file <pkg> --yes --no-reboot
   ├─ 解压到 /data/openwrt-custom/.stage-*
   ├─ 刷写 B 槽签名内核并回读校验
   ├─ 原子切换 current 符号链接，旧版本保留为 previous_rootfs
   └─ 写 rollback_on_fail，首次启动失败自动回退
```

升级过程分段（页面进度条对应）：

| 阶段 | 含义 | 进度 |
| --- | --- | --- |
| `download` | 下载安装包 | 1–40 |
| `verify` | 校验安装包 SHA-256 | 45 |
| `installer` | 下载并校验安装脚本 | 55–65 |
| `install` | 执行保配置升级（按 `[n/6]` 推进） | 70–94 |
| `reboot` | 等待重启 | 100 |

## 2. 更新清单格式

`manifest.json` 为扁平单行字段的 JSON，示例：

```json
{
  "product": "mwrt-u60pro",
  "version": "7.4.0-25.12.6",
  "released": "2026-12-22",
  "notes": "修复 Wi-Fi 7 MLO 重连\n新增 5G-A 三载波聚合",
  "size": 268435456,
  "url": "https://mwrt.me/update/u60pro/mwrt-u60pro-7.3.9-installer.tar.gz",
  "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
  "installer_url": "https://mwrt.me/update/u60pro/u60-install.sh",
  "installer_sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
  "min_version": ""
}
```

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| `product` | 否 | 必须等于 `mwrt-u60pro`，不匹配直接判定清单无效 |
| `version` | 是 | 新版本号，与本机版本按点分段做数值比较 |
| `released` | 否 | 发布日期，仅用于展示 |
| `notes` | 否 | 更新说明，`\n` 表示换行（渲染为多行） |
| `size` | 否 | 安装包字节数，用于下载进度与空间预检 |
| `url` | 是 | 安装包直链，必须 `http://` 或 `https://` |
| `sha256` | 是 | 安装包 SHA-256（64 位十六进制） |
| `installer_url` | 是 | `u60-install.sh` 直链 |
| `installer_sha256` | 是 | 安装脚本 SHA-256 |
| `min_version` | 否 | 低于该版本的设备需先升级，否则提示但不允许直接跳版 |

设备端不做签名校验，只做哈希比对；因此**更新源必须使用 HTTPS**，或由你在可信局域网内自建 HTTP 源。

## 3. 发布更新源

打包脚本已直接产出清单，无需手写：

```bash
# 编译产物默认在 release/ 下
python3 scripts/package-mwrt-installer.py \
  --base-url "" \
  --update-url "https://mwrt.me/update/u60pro" \
  --version "7.4.0-25.12.6" \
  --released "2026-12-22" \
  --notes-file docs/release-notes-7.4.0.md \
  --min-version "7.3.9-25.12.6"
```

产出：

```
release/mwrt-u60pro-7.3.9-installer.tar.gz
release/mwrt-u60pro-7.3.9-installer.tar.gz.sha256
release/u60-install.sh
release/manifest.json
```

把 `manifest.json`、安装包与 `u60-install.sh` 一起放到 `--update-url` 指向的目录即可。
`build-from-source.sh` 同样支持 `--update-url` / `--notes-file` 透传。

## 4. 设备端配置

```bash
uci show u60_update
# u60_update.global.enabled='1'
# u60_update.global.manifest_url='https://mwrt.me/update/u60pro/manifest.json'
# u60_update.global.timeout='90'
# u60_update.global.keep_package='0'

uci set u60_update.global.manifest_url='https://你的源/manifest.json'
uci commit u60_update
```

- `enabled=0`：检查直接返回「已禁用」，页面不会下载任何东西。
- `timeout`：单次下载超时秒数。
- `keep_package=1`：升级后保留下载的安装包（默认删除，仅留安装脚本）。

也可以直接用命令行：

```bash
u60-update check                    # 检查并输出 key=value 结果
u60-update check --file /tmp/m.json # 用本地清单检查（离线/自测）
u60-update start                    # 下载、校验并开始升级
u60-update status                   # 查看任务状态
u60-update notes                    # 查看更新说明
u60-update log 200                  # 查看升级日志尾部
u60-update cancel                   # 取消进行中的任务
u60-update version-cmp 7.4.0 7.3.9  # 版本比较，输出 -1/0/1
```

升级完成后需手动重启（`--no-reboot`），重启进入新版本；首次启动失败由
`rollback_on_fail` 与 90 秒启动看门狗回退到旧版本。

## 5. 安全边界

- 只写 `/data/openwrt-custom`（根文件系统版本目录、状态文件）与 B 槽 `boot_b` 分区。
- 不触碰 A 槽原厂系统、`system_a`、基带分区、`abctl` 槽位标记。
- 安装包与安装脚本任一哈希不符立即中止，不落盘任何分区。
- 空间预检：需要约「安装包大小 × 3」的 `/data` 余量，不足时拒绝开始。
- 失败回滚由 `previous_rootfs` + `rollback_on_fail` 完成，A 槽原厂系统始终可切换。

## 6. 排错

| 现象 | 排查 |
| --- | --- |
| 页面提示「无法获取更新清单」 | `curl -fSL <manifest_url>` 验证源可达、证书有效、路径正确 |
| 「清单格式无效」 | 用 `u60-update check --file` 本地复现；确认 `sha256` 为 64 位十六进制 |
| 「安装包 SHA-256 校验失败」 | 清单与实际文件不同步，重新上传后刷新清单 |
| 任务停在 `install` 不动 | `u60-update log 200` 查看安装脚本输出；常见为 `/data` 空间不足 |
| 重启后仍显示旧版本 | 确认已重启；`cat /etc/mwrt-version` 与 `u60-bootctl status` 交叉核对 |

回归测试（不联网、不写真实 `/data`）：

```bash
sh tests/test-u60-update.sh
```
