#!/bin/bash
set -e
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
B=$ROOT/xnu-deps/build/ath12k
A11=$ROOT/xnu-deps/build/ath11k
W=$ROOT/wifi/lx
S=$A11/freebsd/sys
mkdir -p "$B/src" "$B/obj" "$B/out"

if [ ! -d "$B/src/ath12k" ]; then
    tar xJf "$A11/linux-7.0.14.tar.xz" -C "$B/src" --strip-components=5 \
        linux-7.0.14/drivers/net/wireless/ath/ath12k \
        linux-7.0.14/drivers/net/wireless/ath/spectral_common.h
fi

source "$ROOT/xnu-env.sh"
CC="clang -target arm64-apple-ios16.5"
LD=$ROOT/xnu-deps/host/bin/ld64
CFLAGS="-mkernel -mgeneral-regs-only -fno-builtin -fno-common -ffreestanding -fno-strict-aliasing
    -funsigned-char -nostdinc -std=gnu17 -O2 -g -w
    -D__FreeBSD__=15 -D_KERNEL -DKLD_MODULE -DHAVE_KERNEL_OPTION_HEADERS -include opt_global.h
    -I$W/include -I$A11/gen -I$S -I$S/contrib/ck/include
    -I$S/compat/linuxkpi/common/include -I$S/compat/linuxkpi/dummy/include
    -include $S/compat/linuxkpi/common/include/linux/kconfig.h -DLINUXKPI_VERSION=70000"
DFLAGS="-I$B/src/ath12k -I$B/src -include $W/include/lx_prelude.h -DLX_ATH12K
    -DCONFIG_ATH12K_AHB -DCONFIG_ATH12K_DEBUG -DKBUILD_MODNAME=\"ath12k\"
    -DLX_HAKIOS_LX_H=\"$XNU_SRC/bsd/sys/hakios.lx.h\" -DLX_HAKIOS_QMI_H=\"$XNU_SRC/bsd/sys/hakios.qmi.h\""

CORE="core hal wmi mac reg htc qmi dp dp_tx dp_rx dp_htt dp_peer ce peer dbring fw p2p"
WIFI7="hw ce wmi hal hal_tx hal_rx hal_wcn7850 hal_qcc2072 hal_qcn9274 dp dp_rx dp_tx"
LX="lx_base lx_80211 lx_wpa lx_bus_ath12k"

compile() {
    local src=$1 obj=$2; shift 2
    if [ -f "$obj" ] && [ -f "$obj.d" ] && [ -z "$(find $(sed -e 's/^[^:]*://' -e 's/\\$//' "$obj.d") "$0" -newer "$obj" 2>/dev/null | head -1)" ]; then
        return
    fi
    $CC $CFLAGS "$@" -MMD -MF "$obj.d" -c "$src" -o "$obj" 2>"$obj.err" || rm -f "$obj"
}

rm -f "$B/obj"/*.err
for f in $CORE; do compile "$B/src/ath12k/$f.c" "$B/obj/ath12k_$f.o" $DFLAGS & done
for f in $WIFI7; do compile "$B/src/ath12k/wifi7/$f.c" "$B/obj/wifi7_$f.o" $DFLAGS & done
for f in $LX; do compile "$W/src/$f.c" "$B/obj/lx_$f.o" $DFLAGS -I"$W/src" & done
wait

bad=
for f in "$B/obj"/*.err; do
    [ -s "$f" ] && [ ! -f "${f%.err}" ] && { echo "--- $(basename "$f" .o.err)"; grep -m6 -A2 "error:" "$f"; bad=1; }
done
[ -z "$bad" ] || exit 1

OBJECTS=$(for f in $CORE; do echo "$B/obj/ath12k_$f.o"; done; for f in $WIFI7; do echo "$B/obj/wifi7_$f.o"; done; for f in $LX; do echo "$B/obj/lx_$f.o"; done)
KERNEL="memcmp memcpy memmove memset strcmp strncmp strlen strchr strrchr strlcpy strlcat bzero
    snprintf vsnprintf __stack_chk_fail __stack_chk_guard"

$LD -r -arch arm64 $OBJECTS -o "$B/out/all.o" 2>"$B/out/ld.err" || { cat "$B/out/ld.err"; exit 1; }
llvm-nm -u --format=just-symbols "$B/out/all.o" | sed 's/^_//' | sort > "$B/out/undefined.txt"
: > "$B/out/stubs.txt"
: > "$B/out/stubs.s"
missing=
for s in $(cat "$B/out/undefined.txt"); do
    case " $(echo $KERNEL) " in *" $s "*) continue ;; esac
    case $s in
    lx_os_*|qmi_*|hakios_qmi_*|hakios_wifi_*|section\$*) continue ;;
    ath12k_*|__ath12k_*) ;;
    *) echo "mk-ath12k.sh: nothing defines $s" >&2; missing=1; continue ;;
    esac
    echo $s >> "$B/out/stubs.txt"
    printf '\t.globl _%s\n_%s:\n\tadrp x0, 1f@PAGE\n\tadd x0, x0, 1f@PAGEOFF\n\tb _lx_stub\n\t.cstring\n1:\t.asciz "%s"\n\t.text\n\t.p2align 2\n' \
        $s $s $s >> "$B/out/stubs.s"
done
[ -z "$missing" ] || exit 1
$CC -c "$B/out/stubs.s" -o "$B/out/stubs.o"
printf '_lx_prepare\n_lx_start\n_lx_stop\n_lx_transmit\n' > "$B/out/exported.txt"
$LD -r -arch arm64 -exported_symbols_list "$B/out/exported.txt" "$B/out/all.o" "$B/out/stubs.o" -o "$B/out/ath12k.o" 2>"$B/out/ld.err" ||
    { cat "$B/out/ld.err"; exit 1; }
rm -f "$B/out/all.o"
echo "mk-ath12k.sh: out/ath12k.o: $(llvm-size "$B/out/ath12k.o" | awk 'NR == 2 { print $1 + $2 }') bytes; $(wc -l < "$B/out/stubs.txt") stubs"
