#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Offline regression suite for the Mwrt online updater helper (rootfs-overlay/usr/sbin/u60-update).
# Exercises manifest parsing, version comparison and the refusal paths of "start"
# without touching the network or the real /data/openwrt-custom.
set -eu
cd "$(dirname "$0")/.."

UPD="rootfs-overlay/usr/sbin/u60-update"
[ -f "$UPD" ] || { echo "FAIL: $UPD missing"; exit 1; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

export U60_CUSTOM_BASE="$WORK/custom"
export U60_UPDATE_JOB_FILE="$WORK/tmp/u60-update-job"
export U60_UPDATE_LOG="$WORK/tmp/u60-update.log"
export U60_CURRENT_VERSION="7.3.9-25.12.6"
mkdir -p "$U60_CUSTOM_BASE/state" "$WORK/tmp"

FAILED=0
check_eq() {
	_desc="$1"
	_expect="$2"
	_actual="$3"
	if [ "$_expect" = "$_actual" ]; then
		printf 'ok   %s\n' "$_desc"
	else
		printf 'FAIL %s\n     期望: %s\n     实际: %s\n' "$_desc" "$_expect" "$_actual"
		FAILED=$((FAILED + 1))
	fi
}

field() {
	printf '%s\n' "$1" | sed -n "s/^$2=//p" | head -n 1
}

manifest() {
	# manifest <file> <version> <product> <sha256> <url>
	cat >"$1" <<EOF
{
  "product": "$3",
  "version": "$2",
  "released": "2026-12-20",
  "notes": "修复 Wi-Fi 7 MLO 重连\\n新增 5G-A 三载波聚合",
  "size": 268435456,
  "url": "$5",
  "sha256": "$4",
  "installer_url": "https://example.invalid/u60-install.sh",
  "installer_sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
  "min_version": ""
}
EOF
}

SHA="0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
URL="https://example.invalid/mwrt-u60pro-7.3.9-installer.tar.gz"

# --- 1. version-cmp --------------------------------------------------------
check_eq "版本相同" "0" "$(sh "$UPD" version-cmp 7.3.9-25.12.6 7.3.9-25.12.6)"
check_eq "主版本更高" "1" "$(sh "$UPD" version-cmp 7.4.0-25.12.6 7.3.9-25.12.6)"
check_eq "次版本更低" "-1" "$(sh "$UPD" version-cmp 7.2.9 7.3.9)"
check_eq "数字按数值比较" "1" "$(sh "$UPD" version-cmp 7.3.10 7.3.9)"
check_eq "构建号不同" "-1" "$(sh "$UPD" version-cmp 7.3.9-25.12.5 7.3.9-25.12.6)"
check_eq "缺段补零" "0" "$(sh "$UPD" version-cmp 7.3.9 7.3.9.0)"

# --- 2. check: 有新版本 ----------------------------------------------------
manifest "$WORK/new.json" "7.4.0-25.12.6" "mwrt-u60pro" "$SHA" "$URL"
OUT="$(sh "$UPD" check --file "$WORK/new.json")"
check_eq "新版本可更新" "1" "$(field "$OUT" update_available)"
check_eq "最新版本号" "7.4.0-25.12.6" "$(field "$OUT" latest_version)"
check_eq "当前版本号" "7.3.9-25.12.6" "$(field "$OUT" current_version)"
check_eq "校验值透传" "$SHA" "$(field "$OUT" pkg_sha256)"
check_eq "无错误" "" "$(field "$OUT" error)"
check_eq "更新说明换行已还原" "2" "$(sh "$UPD" notes | wc -l | tr -d ' ')"
check_eq "说明首行内容" "修复 Wi-Fi 7 MLO 重连" "$(sh "$UPD" notes | head -n 1)"

# --- 3. check: 已是最新 / 旧清单 -------------------------------------------
manifest "$WORK/same.json" "7.3.9-25.12.6" "mwrt-u60pro" "$SHA" "$URL"
OUT="$(sh "$UPD" check --file "$WORK/same.json")"
check_eq "同版本无需更新" "0" "$(field "$OUT" update_available)"

manifest "$WORK/old.json" "7.3.8-25.12.6" "mwrt-u60pro" "$SHA" "$URL"
OUT="$(sh "$UPD" check --file "$WORK/old.json")"
check_eq "旧版本不回退" "0" "$(field "$OUT" update_available)"

# --- 4. check: 非法清单 ----------------------------------------------------
manifest "$WORK/other.json" "7.4.0-25.12.6" "some-other-product" "$SHA" "$URL"
OUT="$(sh "$UPD" check --file "$WORK/other.json")"
check_eq "产品不匹配时不可更新" "0" "$(field "$OUT" update_available)"
case "$(field "$OUT" error)" in
	*产品标识不匹配*) echo "ok   产品不匹配错误提示" ;;
	*) echo "FAIL 产品不匹配错误提示: $(field "$OUT" error)"; FAILED=$((FAILED + 1)) ;;
esac

manifest "$WORK/badsha.json" "7.4.0-25.12.6" "mwrt-u60pro" "not-a-sha" "$URL"
OUT="$(sh "$UPD" check --file "$WORK/badsha.json")"
check_eq "坏校验值时不可更新" "0" "$(field "$OUT" update_available)"
case "$(field "$OUT" error)" in
	*sha256*) echo "ok   坏校验值错误提示" ;;
	*) echo "FAIL 坏校验值错误提示: $(field "$OUT" error)"; FAILED=$((FAILED + 1)) ;;
esac

OUT="$(sh "$UPD" check --file "$WORK/does-not-exist.json")"
check_eq "缺失清单不可更新" "0" "$(field "$OUT" update_available)"

# --- 5. start: 拒绝路径 ----------------------------------------------------
if sh "$UPD" start >"$WORK/start.out" 2>&1; then
	echo "FAIL start 应拒绝：当前已是最新"
	FAILED=$((FAILED + 1))
else
	case "$(cat "$WORK/start.out")" in
		*最新版本*) echo "ok   start 拒绝无更新场景" ;;
		*) echo "FAIL start 拒绝理由异常: $(cat "$WORK/start.out")"; FAILED=$((FAILED + 1)) ;;
	esac
fi

manifest "$WORK/new2.json" "7.4.0-25.12.6" "mwrt-u60pro" "$SHA" "file:///tmp/x.tar.gz"
sh "$UPD" check --file "$WORK/new2.json" >/dev/null
if sh "$UPD" start >"$WORK/start2.out" 2>&1; then
	echo "FAIL start 应拒绝非 http(s) 安装包地址"
	FAILED=$((FAILED + 1))
else
	case "$(cat "$WORK/start2.out")" in
		*http*) echo "ok   start 拒绝非 http(s) 安装包地址" ;;
		*) echo "FAIL start 拒绝理由异常: $(cat "$WORK/start2.out")"; FAILED=$((FAILED + 1)) ;;
	esac
fi

# --- 6. status / cancel ----------------------------------------------------
OUT="$(sh "$UPD" status)"
check_eq "status 带当前版本" "7.3.9-25.12.6" "$(field "$OUT" current_version)"
check_eq "status 任务空闲" "idle" "$(field "$OUT" job_state)"
check_eq "cancel 空闲时返回" "job=cancelled" "$(sh "$UPD" cancel)"
check_eq "cancel 后状态" "cancelled" "$(field "$(sh "$UPD" status)" job_state)"

# --- 7. cancel: 安装阶段必须拒绝（写盘中途 SIGTERM 会留下半写分区） ---------
cat >"$U60_UPDATE_JOB_FILE" <<EOF
state=running
stage=install
progress=78
pid=$$
started_at=2026-12-20T00:00:00Z
finished_at=
error=
package=mwrt-u60pro-7.3.9-installer.tar.gz
EOF
if sh "$UPD" cancel >"$WORK/cancel.out" 2>&1; then
	echo "FAIL cancel 应拒绝安装阶段中断"
	FAILED=$((FAILED + 1))
else
	case "$(cat "$WORK/cancel.out")" in
		*安装阶段不能取消*) echo "ok   cancel 拒绝安装阶段中断" ;;
		*) echo "FAIL cancel 安装阶段拒绝理由异常: $(cat "$WORK/cancel.out")"; FAILED=$((FAILED + 1)) ;;
	esac
fi
rm -f "$U60_UPDATE_JOB_FILE"

echo
if [ "$FAILED" -gt 0 ]; then
	echo "FAILED: $FAILED 项"
	exit 1
fi
echo "ALL PASS"
