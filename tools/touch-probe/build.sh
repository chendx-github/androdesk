#!/usr/bin/env bash
# androdesk 自己的触摸探针 APK（tools/touch-probe）构建/安装脚本。
#
# 为什么不复用别的 App：探针必须是**我们自己的、可随时改的**最小程序，
# 否则验证结论会被第三方 App 的行为干扰（而且不该往用户设备上装东西）。
#
# 用法：
#   ./tools/touch-probe/build.sh                 # 只编译 → build/probe/touch-probe.apk
#   ./tools/touch-probe/build.sh install [serial]# 编译 + 安装到指定设备（默认 emulator-5554）
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HERE="$ROOT/tools/touch-probe"
SDK="${ANDROID_SDK_ROOT:-$HOME/android-sdk}"
BT="$SDK/build-tools/37.0.0"
PLATFORM_JAR="$SDK/platforms/android-37/android.jar"
OUT="$ROOT/build/probe"
KEYS="$OUT/debug.keystore"
PKG=com.androdesk.probe

die() { echo "错误: $*" >&2; exit 1; }
[ -x "$BT/aapt2" ] || die "找不到 $BT/aapt2（ANDROID_SDK_ROOT=$SDK）"
[ -f "$PLATFORM_JAR" ] || die "找不到 $PLATFORM_JAR"

rm -rf "$OUT/classes" "$OUT/dex" "$OUT/base.apk" "$OUT/unsigned.apk" "$OUT/aligned.apk"
mkdir -p "$OUT/classes" "$OUT/dex"

echo "==> [1/5] aapt2 link（manifest → 资源壳）"
"$BT/aapt2" link -o "$OUT/base.apk" -I "$PLATFORM_JAR" \
    --manifest "$HERE/AndroidManifest.xml" --min-sdk-version 26 --target-sdk-version 36

echo "==> [2/5] javac"
# 与 build-server.sh 一致：android.jar 走 -classpath（-bootclasspath 与 --target 17 冲突）
javac -nowarn -encoding UTF-8 -source 17 -target 17 \
    -classpath "$PLATFORM_JAR" \
    -d "$OUT/classes" $(find "$HERE/java" -name '*.java') 2> >(grep -v "bootstrap class path" >&2 || true)

echo "==> [3/5] d8 → classes.dex"
"$BT/d8" --lib "$PLATFORM_JAR" --min-api 26 --output "$OUT/dex" \
    $(find "$OUT/classes" -name '*.class')

echo "==> [4/5] 打包 classes.dex 进 APK"
cp "$OUT/base.apk" "$OUT/unsigned.apk"
(cd "$OUT/dex" && zip -q "$OUT/unsigned.apk" classes.dex)
"$BT/zipalign" -f 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"

echo "==> [5/5] 签名（没有 debug.keystore 就现生成一个）"
if [ ! -f "$KEYS" ]; then
    keytool -genkeypair -keystore "$KEYS" -alias androiddebugkey \
        -storepass android -keypass android -dname "CN=Android Debug,O=Android,C=US" \
        -keyalg RSA -keysize 2048 -validity 10000 >/dev/null 2>&1 \
        || die "生成 debug.keystore 失败"
fi
"$BT/apksigner" sign --ks "$KEYS" --ks-pass pass:android --key-pass pass:android \
    --out "$OUT/touch-probe.apk" "$OUT/aligned.apk"
echo "    产出: $OUT/touch-probe.apk"

if [ "${1:-build}" = "install" ]; then
    SERIAL="${2:-emulator-5554}"
    echo "==> install → $SERIAL"
    adb -s "$SERIAL" install -r "$OUT/touch-probe.apk"
    echo "    可用: adb -s $SERIAL shell am start -n $PKG/.ProbeActivity"
fi
