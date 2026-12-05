#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
eval "$(python3 scripts/target.py --shell)"
mkdir -p vendor work build
ccndk="$1"
root="$PWD"
archive=vendor/libffi-3.4.6.tar.gz
sha=b0dea9df23c863a7a50e825440f3ebffabd65df1497108e5d437747843895a4e

if [[ ! -f $archive ]] \
  || ! printf '%s  %s\n' "$sha" "$archive" | sha256sum -c --status -; then
  (
    partial=$(mktemp "$archive.XXXXXX")
    trap 'rm -f -- "$partial"' EXIT

    for source in https://github.com/libffi/libffi/releases/download/v3.4.6 \
      https://distfiles.macports.org/libffi; do
      if curl -fLsS --connect-timeout 12 --max-time 120 --retry 1 \
        "$source/${archive##*/}" -o "$partial" \
        && printf '%s  %s\n' "$sha" "$partial" | sha256sum -c -; then
        mv -- "$partial" "$archive"
        exit 0
      fi
    done

    echo "Could not download a verified libffi 3.4.6 archive" >&2
    exit 1
  )
fi

if [[ ! -d work/libffi-3.4.6 ]]; then
  tar -xzf "$archive" -C work
fi

targets=(android linux)
if [[ -n ${GW_BORROWED_PROVIDER:-} && $GW_ABI == arm64-v8a ]]; then
  targets+=(linux-borrowed)
fi

for target in "${targets[@]}"; do
  prefix="$root/build/ffi-$target/$GW_ABI"
  mkdir -p "$prefix/share/licenses/libffi"
  cp "$root/work/libffi-3.4.6/LICENSE" "$prefix/share/licenses/libffi/"
  [[ -f $prefix/lib/libffi.a ]] && continue
  obj="$root/work/ffi-$target-$GW_ABI"
  mkdir -p "$obj"
  if [[ $target == android ]]; then
    (
      cd "$obj"
      CC="$ccndk" \
        AR="$(dirname "$ccndk")/llvm-ar" \
        RANLIB="$(dirname "$ccndk")/llvm-ranlib" \
        "$root/work/libffi-3.4.6/configure" \
        --host="$GW_NDK_TRIPLET" --prefix="$prefix" --libdir="$prefix/lib" \
        --disable-shared --enable-static --with-pic --disable-docs
    )
  else
    ffi_source="$root/work/libffi-3.4.6"
    ffi_cflags=()
    if [[ $target == linux-borrowed ]]; then
      ffi_source="$root/work/libffi-3.4.6-borrowed"
      if [[ ! -f $ffi_source/.carrier-patched ]]; then
        mkdir -p "$ffi_source"
        tar -xzf "$archive" --strip-components=1 -C "$ffi_source"
        # libffi 3.4.6 uses x18 even in ffi_call when Go closures are enabled.
        # https://github.com/libffi/libffi/blob/v3.4.6/src/aarch64/sysv.S#L119-L121
        sed -i '/^#define FFI_GO_CLOSURES 1$/d' "$ffi_source/src/aarch64/ffitarget.h"
        touch "$ffi_source/.carrier-patched"
      fi
      ffi_cflags=("CFLAGS=-O2 -g -ffixed-x18")
    fi
    (
      cd "$obj"
      env CC="$GW_GUEST_CC" "${ffi_cflags[@]}" "$ffi_source/configure" \
        --host="$GW_GNU_TRIPLET" --prefix="$prefix" --libdir="$prefix/lib" \
        --disable-shared --enable-static --with-pic --disable-docs
    )
  fi
  make -C "$obj" -j2
  make -C "$obj" install
  if [[ ! -f $prefix/lib/libffi.a && -f $prefix/lib64/libffi.a ]]; then
    mkdir -p "$prefix/lib"
    cp "$prefix/lib64/libffi.a" "$prefix/lib/libffi.a"
  fi
done
