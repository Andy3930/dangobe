#!/usr/bin/env bash
# 构建 Dango Music 原生模组
# 用法: bash build.sh /path/to/android-ndk
set -euo pipefail

NDK="${1:?用法: bash build.sh /path/to/android-ndk}"
SYS="$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot"
RES="$NDK/toolchains/llvm/prebuilt/linux-x86_64/lib/clang/17"
HOST="$NDK/toolchains/llvm/prebuilt/linux-x86_64"

# libpreloader.so 需从 LeviLauncher 安装包中取得（不随本仓库分发）
if [ ! -f libpreloader.so ]; then
  echo "缺少 libpreloader.so：请从 LeviLauncher 的模组包里取出放到当前目录" >&2
  exit 1
fi

clang++ --target=aarch64-linux-android29 --sysroot="$SYS" -resource-dir="$RES" \
  --rtlib=compiler-rt -shared -fPIC -std=c++20 -O2 -fuse-ld=lld -fvisibility=hidden \
  -static-libstdc++ -Wno-unused-parameter \
  -o libdangoprobe.so src/dango_probe.cpp src/qrcodegen.c \
  -L. -l:libpreloader.so -lz \
  -L"$SYS/usr/lib/aarch64-linux-android/29" -L"$SYS/usr/lib/aarch64-linux-android" \
  -llog

echo "构建完成: libdangoprobe.so"
