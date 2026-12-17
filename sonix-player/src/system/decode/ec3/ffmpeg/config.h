/* The configuration the vendored AC-3/E-AC-3 decoder expects, pinned to the
 * portable C paths: no inline asm, no per-arch SIMD, threads on. Generated
 * for the Sonix Player port; see ffmpeg/COPYING.LGPLv2.1 for the license. */
#ifndef EC3_FFMPEG_CONFIG_H
#define EC3_FFMPEG_CONFIG_H

#define ARCH_AARCH64 0
#define ARCH_ALPHA 0
#define ARCH_ARM 0
#define ARCH_AVR32 0
#define ARCH_AVR32_AP 0
#define ARCH_AVR32_UC 0
#define ARCH_BFIN 0
#define ARCH_IA64 0
#define ARCH_M68K 0
#define ARCH_MIPS 0
#define ARCH_MIPS64 0
#define ARCH_PARISC 0
#define ARCH_PPC 0
#define ARCH_PPC64 0
#define ARCH_S390 0
#define ARCH_SH4 0
#define ARCH_SPARC 0
#define ARCH_SPARC64 0
#define ARCH_TILED 0
#define ARCH_TILEGX 0
#define ARCH_TILEPRO 0
#define ARCH_X86 0
#define ARCH_X86_32 0
#define ARCH_X86_64 0

#define HAVE_INLINE_ASM 0
#define HAVE_FAST_CLZ 1
#define HAVE_EXTERNAL_LIBRARY 0
#define HAVE_SIMD_ALIGN_16 1
#define HAVE_SIMD_ALIGN_32 0
#define HAVE_SIMD_ALIGN_64 0
#define HAVE_SIMD_ALIGN_128 0
#define HAVE_SIMD_ALIGN_512 0
#define HAVE_FAST_UNALIGNED 1

/* the math funcs the host libc provides (the libm.h static wrappers off) */
#define HAVE_ATANF 1
#define HAVE_ATAN2F 1
#define HAVE_POWF 1
#define HAVE_CBRT 1
#define HAVE_CBRTF 1
#define HAVE_COPYSIGN 1
#define HAVE_EXPF 1
#define HAVE_FMAF 1
#define HAVE_FMA 1
#define HAVE_HYPOT 1
#define HAVE_ISFINITE 1
#define HAVE_ISINF 1
#define HAVE_ISNAN 1
#define HAVE_LDEXPF 1
#define HAVE_LOG2 1
#define HAVE_LOG2F 1
#define HAVE_LOG10F 1
#define HAVE_SINF 1
#define HAVE_RINT 1
#define HAVE_LRINT 1
#define HAVE_LRINTF 1
#define HAVE_ERF 1
#define HAVE_ERFF 1
#define HAVE_EXP2 1
#define HAVE_EXP2F 1
#define HAVE_LOG 1
#define HAVE_LOGF 1
#define HAVE_SQRTF 1
#define HAVE_TAN 1
#define HAVE_TANF 1

#define HAVE_ROUND 1
#define HAVE_ROUNDF 1
#define HAVE_TRUNCF 1
#define HAVE_TRUNC 1
#define HAVE_THREADS 1
#define HAVE_PTHREADS 1
#define HAVE_W32THREADS 0
#define HAVE_OS2THREADS 0

#define HAVE_FAST_64BIT 1
#define HAVE_MMX 0
#define HAVE_MMXEXT 0
#define HAVE_SSE 0
#define HAVE_SSE2 0
#define HAVE_SSE3 0
#define HAVE_SSSE3 0
#define HAVE_SSE4 0
#define HAVE_SSE42 0
#define HAVE_AVX 0
#define HAVE_AVX2 0
#define HAVE_NEON 0
#define HAVE_VFP 0
#define HAVE_ARMV5TE 0
#define HAVE_ARMV6 0
#define HAVE_ARMV8 0
#define HAVE_MIPSFPU 0
#define HAVE_MIPS32R2 0
#define HAVE_MIPS64R2 0
#define HAVE_MMI 0
#define HAVE_LSX 0
#define HAVE_LASX 0
#define HAVE_RV 0
#define HAVE_RVV 0
#define HAVE_ALTIVEC 0
#define HAVE_DCBZL 0
#define HAVE_PPC4XX 0
#define HAVE_VSX 0
#define HAVE_X86ASM 0
#define HAVE_I8MM 0

#define CONFIG_SMALL 0
#define CONFIG_FTRAPV 0
#define CONFIG_MEMORY_POISONING 0
#define CONFIG_VALGRIND_BACKTRACE 0
#define CONFIG_MDCT 1
#define CONFIG_FFT 1
#define CONFIG_AC3_DECODER 1
#define CONFIG_AC3_PARSER 1
#define CONFIG_EAC3_DECODER 1
#define CONFIG_AC3_FIXED_DECODER 1
#define CONFIG_ICONV 0

#define FF_API_AV_MALLOCZ_ARRAY 0
#define FF_API_BUFFERSRC_ALLOC 0
#define FF_API_OLD_CHANNEL_LAYOUT 0

#endif /* EC3_FFMPEG_CONFIG_H */
