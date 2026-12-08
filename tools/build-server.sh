#!/usr/bin/env bash
# androdesk-server 构建：javac → d8 → adb push → 以 shell 身份 app_process 拉起
# 用法：
#   ./tools/build-server.sh                 # 只编译，产出 build/server/androdesk.dex
#   ./tools/build-server.sh run [serial]    # 编译 + 推送 + 在设备上拉起（默认第一台设备）
#   ./tools/build-server.sh kill [serial]   # 停掉设备上的 server
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK="${ANDROID_SDK_ROOT:-$HOME/android-sdk}"
BT="$SDK/build-tools/37.0.0"
PLATFORM_JAR="$SDK/platforms/android-37/android.jar"
MIN_SDK=26
PORT=27100
TOKEN_FILE="$ROOT/build/token.txt"
PKG=com.androdesk.server
SRC_DIR="$ROOT/server"
OUT="$ROOT/build/server"

die() { echo "错误: $*" >&2; exit 1; }
[ -x "$BT/d8" ] || die "找不到 $BT/d8（ANDROID_SDK_ROOT=$SDK）"
[ -f "$PLATFORM_JAR" ] || die "找不到 $PLATFORM_JAR"

SERIAL="${2:-}"
if [ -z "$SERIAL" ]; then
    SERIAL=$(adb devices | awk 'NR>1 && $2=="device"{print $1; exit}')
fi
[ -n "$SERIAL" ] || die "没有可用设备（adb devices 为空）"

# token：本地生成一份并复用（PC 与设备必须一致；用随机值防止同机其它进程连进来）
mkdir -p "$OUT" "$ROOT/build"
if [ ! -s "$TOKEN_FILE" ]; then
    head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$TOKEN_FILE"
fi
TOKEN=$(cat "$TOKEN_FILE")

if [ "${1:-build}" = "kill" ]; then
    echo "==> kill server on $SERIAL"
    adb -s "$SERIAL" shell 'kill -9 $(pidof androdesk-server) 2>/dev/null; true'
    exit 0
fi

echo "==> [1/3] javac"
rm -rf "$OUT/classes"
mkdir -p "$OUT/classes"
find "$SRC_DIR" -name '*.java' > "$OUT/sources.txt"
# 与 MacDesk 一致：android.jar 走 -classpath（不是 -bootclasspath，后者与 --target 17 冲突）
javac -nowarn -encoding UTF-8 -source 17 -target 17 \
    -classpath "$PLATFORM_JAR" \
    -d "$OUT/classes" @"$OUT/sources.txt" 2> >(grep -v "bootstrap class path" >&2 || true)

echo "==> [2/3] d8"
rm -f "$OUT/androdesk.dex"
find "$OUT/classes" -name '*.class' > "$OUT/classes.txt"
"$BT/d8" --lib "$PLATFORM_JAR" --min-api "$MIN_SDK" --release \
    --output "$OUT" @"$OUT/classes.txt"
mv -f "$OUT/classes.dex" "$OUT/androdesk.dex"
ls -la "$OUT/androdesk.dex"

if [ "${1:-build}" != "run" ]; then
    echo "==> 只编译（run 参数可推送并拉起）"
    exit 0
fi

echo "==> [3/3] push + start on $SERIAL"
adb -s "$SERIAL" push "$OUT/androdesk.dex" /data/local/tmp/androdesk.dex >/dev/null
adb -s "$SERIAL" shell 'kill -9 $(pidof androdesk-server) 2>/dev/null; true'
sleep 0.4
# 必须先清掉僵死实例：端口被占但不再 accept 的话，PC 端探测会一直失败
# 用 setsid 而不是 nohup：nohup 仍持有 adb 的连接，adb shell 会一直不返回（实测卡住脚本）
adb -s "$SERIAL" shell "setsid sh -c 'CLASSPATH=/data/local/tmp/androdesk.dex app_process /system/bin --nice-name=androdesk-server $PKG.Main --port $PORT --token $TOKEN' </dev/null >/data/local/tmp/androdesk.log 2>&1 &"
sleep 1.2
echo "==> 进程状态："
adb -s "$SERIAL" shell "ps -A | grep androdesk-server || echo 未运行"
echo "==> 日志："
adb -s "$SERIAL" shell "logcat -d -s AdbServer:* | tail -20"
