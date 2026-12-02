#!/usr/bin/env bash
# VMLITE/min-qemu Android 版 —— 一键出 APK
# 从任意目录执行都行，所有路径从本脚本自身位置算出，不用先 cd。
#
# 特点：不碰 Gradle / Maven / plugins.gradle.org，不会撞 429。
# 只用 NDK clang + aapt2 + javac + d8 + zipalign + apksigner。
#
# 用法：
#   ANDROID_HOME=/path/to/sdk NDK=/path/to/ndk bash <绝对路径>/build-apk.sh
#
# 运行时（装到手机后）零联网、零 socket、零 18080、不要 root/ADB。

set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="$DIR/app"
CPP="$APP/src/main/cpp"
JAVA="$APP/src/main/java/com/we610/minqemu/TermActivity.java"
MANIFEST="$APP/src/main/AndroidManifest.xml"
OUT="$DIR/build-out"

echo "===== 本包全部路径（不用去找） ====="
echo "  一键脚本     : $DIR/build-apk.sh"
echo "  README       : $DIR/README.md"
echo "  AndroidManifest: $MANIFEST"
echo "  Java 终端    : $JAVA"
echo "  guest 源码   : $CPP/guest.S"
echo "  JNI 播放器   : $CPP/mini_qemu_jni.c"
echo "  CMakeLists   : $CPP/CMakeLists.txt"
echo "  Gradle 备选  : $DIR/settings.gradle / $DIR/build.gradle / $APP/build.gradle"
echo "  构建产物目录 : $OUT"
echo "  最终 APK     : $DIR/min-qemu.apk"
echo "===================================="

: "${ANDROID_HOME:?请给 ANDROID_HOME=/path/to/android-sdk}"
: "${NDK:?请给 NDK=/path/to/android-ndk-r26d}"

ANDROID_JAR="$ANDROID_HOME/platforms/android-34/android.jar"
BT="${BUILD_TOOLS:-$ANDROID_HOME/build-tools/34.0.0}"
AAPT2="$BT/aapt2"
D8="$BT/d8"
ZIPALIGN="$BT/zipalign"
APKSIGNER="$BT/apksigner"
NDK_CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang"

for f in "$ANDROID_JAR" "$AAPT2" "$D8" "$ZIPALIGN" "$APKSIGNER"; do
    [ -f "$f" ] || { echo "!! 缺 $f"; echo "   BUILD_TOOLS 可用环境变量覆盖，例如 BUILD_TOOLS=\$ANDROID_HOME/build-tools/34.0.0"; exit 1; }
done

HOST="$(uname -m)"
if [ -x "$NDK_CC" ]; then
    CC="$NDK_CC"
    TARGET="--target=aarch64-linux-android21"
    echo "[cc] NDK clang (linux-x86_64 宿主)"
elif [ "$HOST" = "aarch64" ]; then
    CC="${TERMUX_CC:-clang}"
    TARGET="--target=aarch64-linux-android21"
    echo "[cc] 这台是 aarch64：官方 NDK 只有 x86_64 宿主包，改用 Termux 原生 clang"
    echo "     若它不认该 target，就在 x86_64 机器上跑本脚本，或 TERMUX_CC=... 指定"
else
    echo "!! 找不到可用的 aarch64 clang：$NDK_CC"; exit 1
fi

rm -rf "$OUT"
mkdir -p "$OUT/lib/arm64-v8a" "$OUT/classes" "$OUT/dex"

# 1. 源码 -> 二进制（clang 集成汇编器汇编 guest.S，链成 bionic .so）
echo "[1/6] 编译 libminqemu.so"
$CC $TARGET -shared -fPIC -O2 -Wall -Wextra \
    "$CPP/guest.S" "$CPP/mini_qemu_jni.c" \
    -llog -o "$OUT/lib/arm64-v8a/libminqemu.so"

# 2. aapt2 生成含 binary AndroidManifest 的 APK 骨架（无 res 资源）
echo "[2/6] aapt2 link"
$AAPT2 link -o "$OUT/base.apk" \
    -I "$ANDROID_JAR" \
    --manifest "$MANIFEST" \
    --min-sdk-version 21 --target-sdk-version 34 \
    --auto-add-overlay

# 3. javac
echo "[3/6] javac"
javac -source 8 -target 8 -Xlint:-options \
    -bootclasspath "$ANDROID_JAR" -cp "$ANDROID_JAR" \
    -d "$OUT/classes" "$JAVA"

# 4. d8 -> classes.dex（--min-api 让 d8 正确脱糖 lambda）
echo "[4/6] d8"
$D8 --lib "$ANDROID_JAR" --min-api 21 --output "$OUT/dex" \
    "$OUT/classes/com/we610/minqemu/TermActivity.class"

# 5. 把 dex 和 so 塞进骨架
echo "[5/6] 打包"
cp "$OUT/dex/classes.dex" "$OUT/classes.dex"
( cd "$OUT" && zip -q base.apk classes.dex )
( cd "$OUT" && zip -q -r base.apk lib/ )

# 6. 对齐 + 签名
echo "[6/6] 对齐 + 签名"
if [ ! -f "$DIR/debug.keystore" ]; then
    keytool -genkeypair -keystore "$DIR/debug.keystore" \
        -storepass android -keypass android -alias androiddebugkey \
        -keyalg RSA -keysize 2048 -validity 10000 \
        -dname "CN=min-qemu,O=local,C=CN" >/dev/null 2>&1
fi
$ZIPALIGN -f 4 "$OUT/base.apk" "$OUT/aligned.apk"
$APKSIGNER sign --ks "$DIR/debug.keystore" \
    --ks-pass pass:android --key-pass pass:android \
    --out "$DIR/min-qemu.apk" "$OUT/aligned.apk"
$APKSIGNER verify "$DIR/min-qemu.apk"

echo
echo "[done] APK: $DIR/min-qemu.apk"
echo "       lib: $OUT/lib/arm64-v8a/libminqemu.so"
echo "       dex: $OUT/dex/classes.dex"
