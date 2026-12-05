#!/usr/bin/env bash
# Build the ARM64 GNU compiler runtimes without allocating Android's x18.
set -euo pipefail

root=$(realpath -m "${1:?Set the compiler-runtime build directory}")
version=14.3.0
archive="gcc-$version.tar.xz"
sha=cb4e3259640721bbd275c723fe4df53d12f9b1673afb3db274c22c6aa457865dccf2d6ea20b4fd4c591f6152e6d4b87516c402015900f06ce9d43af66d3b7a93
triplet=aarch64-linux-gnu
jobs=${GW_BUILD_JOBS:-4}
mkdir -p "$root/download" "$root/build"

if [[ ! -f $root/download/$archive ]]; then
  partial=$(mktemp "$root/download/.gcc.XXXXXX")
  trap 'rm -f -- "$partial"' EXIT
  curl --fail --silent --show-error --location --retry 3 \
    --connect-timeout 15 --max-time 300 --proto '=https' \
    "https://gcc.gnu.org/pub/gcc/releases/gcc-$version/$archive" -o "$partial"
  printf '%s  %s\n' "$sha" "$partial" | sha512sum --check
  mv "$partial" "$root/download/$archive"
  trap - EXIT
fi
printf '%s  %s\n' "$sha" "$root/download/$archive" | sha512sum --check

src="$root/gcc-$version"
if [[ ! -f $src/configure ]]; then
  tar -xf "$root/download/$archive" -C "$root"
fi

cd "$root/build"
if [[ ! -f Makefile ]]; then
  sysroot=$("$triplet-gcc" -print-sysroot)
  sysroot=${sysroot:-/}
  layout=()
  if [[ $sysroot == / ]]; then
    # Ubuntu keeps target headers and startup objects under /usr/<triplet>.
    # GCC otherwise searches the Host headers and /usr/local/<triplet>/lib.
    target_headers="/usr/$triplet/include"
    if [[ ! -f $target_headers/bits/libc-header-start.h ]]; then
      printf 'Missing GNU target headers in %s\n' "$target_headers" >&2
      exit 2
    fi
    layout=(--prefix=/usr --with-native-system-header-dir="$target_headers")
  fi

  "$src/configure" --target="$triplet" --with-sysroot="$sysroot" "${layout[@]}" \
    --disable-bootstrap --enable-languages=c,c++ --disable-multilib \
    --disable-nls --disable-libsanitizer --disable-libgomp --disable-libssp \
    --disable-libquadmath --disable-libatomic --disable-libvtv --disable-libstdcxx-pch \
    CFLAGS="-O0 -g0" CXXFLAGS="-O0 -g0"
fi

target_flags="-O2 -g0 -ffixed-x18 -mtls-dialect=desc"
make -j"$jobs" all-target-libgcc all-target-libstdc++-v3 \
  CFLAGS_FOR_TARGET="$target_flags" CXXFLAGS_FOR_TARGET="$target_flags"

mkdir -p "$root/runtime"
for name in libgcc.a libgcc_eh.a libgcc_s.so libgcc_s.so.1; do
  cp -L "$triplet/libgcc/$name" "$root/runtime/"
done
cp -L "$triplet/libstdc++-v3/src/.libs/libstdc++.so.6" "$root/runtime/"
