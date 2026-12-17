# Single-instruction differential test (interpreter vs qemu-arm)

The CoreFP/ADI code is obfuscated, so a wrong instruction is invisible in the
logs. This harness executes every distinct instruction word the reference run
touches, one at a time, in a controlled register/flag/memory state:

- `gen_instrtest.py WORDS OUT.S [SELECTED]` builds a freestanding ARM shared
  object whose entries are `<setup>; <instruction>; b tramp`. Conditions are
  forced to AL; PC-writing, coprocessor and fault-prone forms are skipped.
  Register-offset loads/stores get a dedicated setup (safe base + small
  index). The trampoline saves r0-r12, lr, sp and a hash of the data scratch
  area for each entry.
- `instr_arm.c` runs it under qemu-arm+bionic (the reference) and
  `instr_interp.c` runs the same image through `src/system/adi/arminterp.c`.
- `compare.py ARM.bin INT.bin` normalises the image-base difference and prints
  the first mismatches.

Result on the FairPlay words (2026-12-14): 19,212 entries, 0 mismatches over
registers, flags, sp and the recorded instruction results. It found two real
interpreter bugs on the way: MRS was missing and the first MSR decoder also
matched BX.

Build (host):

    gcc -O2 -I src/system/adi instr_interp.c src/system/adi/arminterp.c -o instr_interp
    NDK=.../android-ndk-r27c/toolchains/llvm/prebuilt/linux-x86_64
    $NDK/bin/clang --target=armv7a-linux-androideabi24 --sysroot=$NDK/sysroot \
        -resource-dir=$NDK/lib/clang/18 --rtlib=compiler-rt -fuse-ld=lld \
        -O1 instr_arm.c -o instr_arm -ldl
