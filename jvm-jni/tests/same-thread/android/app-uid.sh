#!/system/bin/sh
set -eu

stage=$1
native=$2
layout=$3
fixture=$4
benchmark=$5
threads=$6
cd "$stage"

home="$stage/jre"
boot="$native"
jvm="$native/libjvm.so"
if [ "$layout" = private-readonly ]; then
  boot="$home/lib"
  jvm="$boot/server/libjvm.so"
fi

mkdir -p "$home/lib/server" "$stage/guest-runtime"
for name in java verify net nio zip jimage jvm; do
  file="lib$name.so"
  dest="$home/lib/$file"
  if [ "$name" = jvm ]; then
    dest="$home/lib/server/$file"
  fi

  if [ "$layout" = private-readonly ]; then
    cp "$native/$file" "$dest"
    chmod 0444 "$dest"
  else
    ln -s "$native/$file" "$dest"
  fi
done

guest="$stage/guest-runtime"
ln -s "$native/libdomain_libc.so" "$guest/libc.so.6"
ln -s "$native/libdomain_libm.so" "$guest/libm.so.6"
ln -s "$native/libdomain_gcc.so" "$guest/libgcc_s.so.1"

export GW_JAVA_HOME="$home"
export GW_JAVA_BOOT_LIB="$boot"
export GW_JVM_LIB="$jvm"
export GW_DOMAIN_JAR="$stage/domain-probe.jar"
export GW_CONFORMANCE="$native/libdomain_conformance.so"
export GW_THREADS="$threads" GW_BENCH=0
export LD_LIBRARY_PATH="$native"
if [ "$layout" = private-readonly ]; then
  export LD_LIBRARY_PATH="$boot/server:$boot:$native"
fi

if [ "$fixture" = smoke ]; then
  if [ -n "$benchmark" ]; then
    export GW_BENCH=1 GW_BENCH_DIRECT=0
    if [ "$benchmark" = direct ]; then
      export GW_BENCH_DIRECT=1
    fi
  else
    export GW_BOOTSTRAP_SIGNAL_PRESSURE=1
    if [ -f "$native/libdomain_soname_guest.so" ]; then
      ln -s "$native/libguest_dl.so" "$guest/libdl.so.2"
      export GW_SYSTEM_SONAME_DIR="$native"
    fi
  fi
  export GW_SYSTEM_JAR="$stage/system-fixture.jar"
  export GW_SYSTEM_IMAGE="$native/libdomain_system_load.so"
  export GW_SYSTEM_REJECT="$native/libdomain_system_reject.so"
  export GW_SYSTEM_ORDINARY="$native/libdomain_system_ordinary.so"
fi

exec /system/bin/linker64 "$native/libdomain_host.so" \
  "$native/libdomain_loader.so" "$guest" "$native/libdomain_guest.so" \
  "$native/libdomain_probe.so"
