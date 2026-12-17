#!/bin/sh
# Builds OpenJOC's C ABI as a static library for the TempoTec V1's MIPS32r2
# o32 target and installs it where the player Makefile looks for it:
#
#   sonix-player/openjoc/libopenjoc_capi.a
#
# The crate is built from the pinned upstream tag below, with three changes:
#   1. openjoc-sofa's unconditional hdf5-pure dependency uses AtomicU64, which
#      32-bit MIPS does not have. The stub crate here replaces it; the player
#      never passes SOFA data (speaker 5.1.4 rendering only).
#   2. The embedded SADIE II HRTF assets (2 x 18 MB) are omitted with
#      --no-default-features. The speaker renderer needs no HRTF; jocdec.c
#      folds the 5.1.4 field to the device's stereo pair.
#   3. patches/openjoc-fast-dsp.patch adds an OPENJOC_FAST_DSP path that uses
#      the existing single-precision E-AC-3 TDAC and radix-4 QMF for ordinary
#      JOC streams (not just the legacy Flat7 carrier), plus single-precision
#      matrix interpolation, a QMF-domain stereo fold, and sparse matrix
#      interpolation. jocdec.c enables it. The target spec also passes
#      +nomadd4 so LLVM never emits the XBurst FPU's buggy fused madd forms.
#
# Requirements (already present in the local release workspace): nightly Rust
# with the rust-src component, and the rockbox mipsel toolchain under
# sonix-player/rockbox-toolchain.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
SRC="$ROOT/.openjoc-src"
OUT="$ROOT/sonix-player/openjoc"
VERSION="${OPENJOC_VERSION:-v0.22.1}"
COMMIT="${OPENJOC_COMMIT:-366fc10a744cb4244b66611d295758832ec3fa19}"
CC="$ROOT/sonix-player/rockbox-toolchain/bin/mipsel-rockbox-linux-gnu-gcc"

if [ ! -d "$SRC/.git" ]; then
	git clone https://github.com/chyinan/OpenJOC.git "$SRC"
fi
git -C "$SRC" fetch --tags --depth 1 origin "$VERSION" 2>/dev/null || true
git -C "$SRC" checkout -q "$COMMIT"

# Reset the files touched by the fast-DSP patch so re-running this script is
# idempotent, then apply it.
git -C "$SRC" checkout -q -- \
	crates/openjoc-api/src/binaural.rs \
	crates/openjoc-api/src/flat7_speaker.rs \
	crates/openjoc-api/src/lib.rs \
	crates/openjoc-api/src/session.rs \
	crates/openjoc-api/src/speaker.rs \
	crates/openjoc-api/src/tests.rs \
	crates/openjoc-cli/src/joc_render.rs \
	crates/openjoc-eac3/src/access_unit.rs \
	crates/openjoc-eac3/src/audio_block.rs \
	crates/openjoc-eac3/src/lib.rs \
	crates/openjoc-eac3/src/single_precision_transform.rs \
	crates/openjoc-ffmpeg/src/lib.rs \
	crates/openjoc-joc/src/decoder.rs \
	crates/openjoc-joc/src/lib.rs \
	crates/openjoc-qmf/src/radix_four.rs \
	crates/openjoc-render/src/final_linked_gain.rs \
	crates/openjoc-render/src/flat7_point_renderer.rs \
	crates/openjoc-render/src/lib.rs \
	crates/openjoc-scene/src/assembly.rs \
	crates/openjoc-scene/src/bridge_control.rs \
	crates/openjoc-scene/src/payload_decoder.rs
rm -f "$SRC/crates/openjoc-joc/src/stereo_qmf.rs"
git -C "$SRC" apply "$HERE/patches/openjoc-fast-dsp.patch"

# The HDF5 stub crate replaces hdf5-pure through Cargo's [patch.crates-io].
cp -R "$HERE/hdf5-pure-stub" "$SRC/hdf5-pure-stub"
if ! grep -q '^\[patch.crates-io\]' "$SRC/Cargo.toml"; then
	{
		echo
		echo '[patch.crates-io]'
		echo 'hdf5-pure = { path = "hdf5-pure-stub" }'
	} >> "$SRC/Cargo.toml"
fi
if ! grep -q '^\[profile.release\]' "$SRC/Cargo.toml"; then
	{
		echo
		echo '[profile.release]'
		echo 'opt-level = 3'
		echo 'lto = "fat"'
		echo 'codegen-units = 1'
		echo 'panic = "abort"'
	} >> "$SRC/Cargo.toml"
fi

# Only the static library is linked into the player; the cdylib would reject
# the non-PIC static relocation model used to keep MIPS code compact.
sed -i 's/^crate-type = .*/crate-type = ["staticlib"]/' \
	"$SRC/crates/openjoc-capi/Cargo.toml"

# OpenJOC's source copy is also the record of the Apache-2.0 provenance.
mkdir -p "$OUT"
cp "$SRC/crates/openjoc-capi/include/openjoc.h" "$ROOT/sonix-player/src/system/decode/openjoc.h"

TARGET_SPEC="$HERE/mipsel-sonix.json"
(
	cd "$SRC"
	CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$ROOT/.openjoc-build}" \
	CARGO_TARGET_MIPSEL_SONIX_LINKER="$CC" \
	RUSTFLAGS="${RUSTFLAGS:+$RUSTFLAGS }-C relocation-model=static" \
		cargo +nightly build -p openjoc-capi --release --no-default-features \
		-Z build-std=std,panic_abort -Zjson-target-spec --target "$TARGET_SPEC"
)

cp "${CARGO_TARGET_DIR:-$ROOT/.openjoc-build}/mipsel-sonix/release/libopenjoc_capi.a" \
	"$OUT/libopenjoc_capi.a"
ls -l "$OUT/libopenjoc_capi.a"
