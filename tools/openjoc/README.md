# OpenJOC (E-AC-3 JOC / Dolby Atmos)

The player clears the JOC object layer with OpenJOC, an independent
clean-room E-AC-3 JOC decoder and renderer (Apache-2.0):

- upstream: https://github.com/chyinan/OpenJOC
- pinned release: v0.22.1, commit 366fc10a744cb4244b66611d295758832ec3fa19
- local build: `tools/openjoc/build.sh` creates
  `sonix-player/openjoc/libopenjoc_capi.a` (ignored by git) and refreshes
  `sonix-player/src/system/decode/openjoc.h`

`sonix-player/Makefile` links the archive into the target build when it is
present (`-DSONIX_HAVE_OPENJOC=1`, `-Wl,--gc-sections`). Without the archive
the same sources build with the stub in `jocdec.c` and ordinary E-AC-3/AC-3
keeps the FFmpeg front end.

## How the player uses it

- `joc_probe_au()` runs OpenJOC's decode-free classifier on the first access
  unit of an EC-3 stream. Only a positively classified JOC carrier switches
  away from the ordinary E-AC-3 path.
- `jocdec_open()` uses `OPENJOC_RENDER_SPEAKER` with a virtual `5.1.4` field
  and `OPENJOC_VALIDATION_AUTO` (ETSI Strict, then observed-vendor compat).
  The ten-channel output is folded to the device's stereo pair in `jocdec.c`:
  bed L/R unity, centre and surrounds at -3 dB, front/rear top channels at
  -6 dB, LFE left out, 0.5 headroom.
- No HRTF assets are built in (`--no-default-features`): the 2 x 18 MB
  SADIE II data is not needed for speaker rendering, and the device has only
  two speakers. `sofa`/HDF5 parsing is stubbed out because `hdf5-pure` needs
  64-bit atomics the MIPS32r2 toolchain does not provide.
- `patches/openjoc-fast-dsp.patch` adds an `OPENJOC_FAST_DSP` path (enabled by
  `jocdec.c`) that uses OpenJOC's existing single-precision E-AC-3 TDAC and
  radix-4 QMF for ordinary JOC streams, and single-precision matrix
  interpolation. The f64 reference paths are ~4x slower on the X1600.

## Device notes

- OpenJOC's stream decoder allocates a few MB; the code checks the first AU
  only, so ordinary AC-3/E-AC-3 never builds the session. It is a 5.1.4
  speaker render (height and object positions) then a stereo fold; it is not
  a JOC-forge encoder/ADM exporter.
- The glibc 2.22 device lacks `getrandom@GLIBC_2.25`, which Rust's std asks
  for. `jocdec.c` provides a `getrandom` wrapper over the MIPS o32 syscall
  (4353), keeping `check-abi` green.
