#!/bin/sh
# Build the in-process replacement for the guest tree's ADI pair:
#   libCoreADI.so           the ARM interpreter + bridges (Apple's bytes embedded)
#   libstoreservicescore.so the eight public ADI entries, forwarded to it
#
# The .S files embed the images from /home/ubuntu/aot/ssc with .incbin, so that
# tree must exist. The output directory is the one to drop into the guest tree's
# system/lib36 (or pass to a daemon).
#
#   ./tools/aot/build-fake-libs.sh [out-dir]
#
# MIPS_CC may point at another mipsel compiler; the default is the player's.
set -eu

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-"$ROOT/build/adi-libs"}
CC=${MIPS_CC:-"$ROOT/sonix-player/rockbox-toolchain/bin/mipsel-rockbox-linux-gnu-gcc"}
SRC="$ROOT/src/system/adi"
AOT="$ROOT/tools/aot"

test -x "$CC" || { echo "compiler not found: $CC" >&2; exit 1; }
for f in libCoreADI.so libc++_shared.so libmediaplatform.so libCoreFoundation.so; do
	test -f "/home/ubuntu/aot/ssc/$f" || {
		echo "missing /home/ubuntu/aot/ssc/$f (the .S files embed this tree)" >&2
		exit 1
	}
done

mkdir -p "$OUT"

COMMON="-O2 -march=mips32r2 -fPIC -shared -Wl,-Bsymbolic -Wl,--hash-style=sysv"

# shellcheck disable=SC2086
"$CC" $COMMON -I"$SRC" \
	"$SRC/arminterp.c" "$SRC/armbridge.c" \
	"$AOT/adi_arm_elf.S" "$AOT/adi_ssc_elf.S" "$AOT/adi_closure.S" \
	-lpthread -o "$OUT/libCoreADI.so"

# shellcheck disable=SC2086
"$CC" $COMMON -I"$SRC" "$SRC/ssc_fwd.c" \
	-L"$OUT" -lCoreADI -Wl,-rpath,'$ORIGIN' \
	-o "$OUT/libstoreservicescore.so"

# The toolchain emits EI_ABIVERSION 5 (the Android ABI stamp); the device's
# glibc 2.22 loader rejects anything but 0.
python3 - "$OUT/libCoreADI.so" "$OUT/libstoreservicescore.so" <<'PY'
import sys
for path in sys.argv[1:]:
    with open(path, 'r+b') as f:
        f.seek(8)
        f.write(b'\0')
PY

echo "built $OUT/libCoreADI.so and $OUT/libstoreservicescore.so"
