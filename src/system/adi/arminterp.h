/* The minimal ARMv7 interpreter for the obfuscated ADI core.
 *
 * The FairPlay core (libCoreADI's vdfut768ig, 870KB) and libstoreservicescore's
 * obfuscated entries are control-flow flattened beyond what either raiser
 * reconstructs: mctoll loses the register dataflow on the opaque predicates,
 * and RetDec lifts the entry only. The faithful form is to execute Apple's
 * own bytes: the ARM images are mapped as data, a small interpreter walks the
 * executed subset (the reference run touches 441 blocks in the core; the
 * instruction classes number 131).
 *
 * The interpreter is self-contained: the executed core path makes no libc
 * calls (verified: the 4 out-of-blob branches land on libCoreADI's own leaf
 * helpers), so the state is the image, a stack, and the registers. The SSC
 * image does call out (dlopen/dlsym and libc), so images can also be mapped
 * at a nonzero bias and their imports are bridged to host handlers through
 * reserved magic addresses (see arm_interp_set_ext).
 */
#ifndef ARMINTERP_H
#define ARMINTERP_H

#include <stdint.h>
#include <stddef.h>

typedef struct arm_interp arm_interp_t;

/* Create an interpreter, loading the ARM ELF image (the bytes of the
 * .so) into its address space at bias 0. Returns NULL on parse failure. */
arm_interp_t *arm_interp_create(const void *elf, size_t len);

/* Map an additional ARM ELF image at `bias` (its link-time base is 0).
 * Returns 0 on success. Relocations and constructors are applied
 * separately by arm_interp_activate. */
int arm_interp_map_image(arm_interp_t *ai, const void *elf, size_t len,
                         uint32_t bias);

/* Apply an already-mapped image's relocations and run its
 * DT_INIT/DT_INIT_ARRAY constructors. Call after the external handlers
 * are registered (the import stations freeze at relocation time). */
int arm_interp_activate(arm_interp_t *ai, int img);

void arm_interp_destroy(arm_interp_t *);

/* Call the function at `func` with args[0..3] in r0..r3 and
 * stack_args[0..nstack-1] pushed on the ARM stack. Runs until the
 * function returns (pc == the sentinel), returns r0. */
uint32_t arm_interp_call(arm_interp_t *ai, uint32_t func,
                         const uint32_t *args, int nargs,
                         const uint32_t *stack_args, int nstack);

/* Re-enter interpreted code from a host external handler (for example a
 * pthread_once initializer). The outer register and stack state is
 * restored before this returns; the nested function's r0 is the result. */
uint32_t arm_interp_call_nested(arm_interp_t *ai, uint32_t func,
                                const uint32_t *args, int nargs);

/* Register a host handler for an external symbol. When mapped images
 * call the symbol (through their PLT/GOT), `fn` runs with the
 * interpreter state and its return value lands in r0. Must be called
 * before arm_interp_map_image of an image that imports the symbol. */
void arm_interp_set_ext(arm_interp_t *ai, const char *name,
                        uint32_t (*fn)(arm_interp_t *, void *ud), void *ud);

/* The magic call-station address for a symbol (registering a loud
 * missing station when the name is new). Host code writes these
 * addresses into interpreted-space function tables (the fake JVM). */
uint32_t arm_interp_ext_station(arm_interp_t *ai, const char *name);

/* Halt the current arm_interp_call (the abort() bridge). */
void arm_interp_stop(arm_interp_t *ai);

/* Look a symbol up in mapped image #img; returns the biased address or
 * 0 (the bridge's dlsym equivalent for interpreter-space callers). */
uint32_t arm_interp_img_lookup(arm_interp_t *ai, int img, const char *name);

/* The index of the most recently mapped image (-1 when none). */
int arm_interp_last_image(arm_interp_t *ai);

/* Look a symbol up across every mapped image (the dlsym(RTLD_DEFAULT)
 * equivalent); returns the biased address or 0. */
uint32_t arm_interp_lookup(arm_interp_t *ai, const char *name);

/* Argument access for handlers: n 0..3 -> r0..r3; n >= 4 -> the stack
 * word the caller pushed at sp + (n - 4) * 4. */
uint32_t arm_interp_arg(arm_interp_t *ai, int n);

/* Raw register access for diagnostics: 0..15 = r0..r12, sp, lr, pc. */
uint32_t arm_interp_reg(arm_interp_t *ai, int n);

/* Return-value write for handlers (lands in r0 when the call returns). */
void arm_interp_set_ret(arm_interp_t *ai, uint32_t v);

/* Read/write the interpreter's flat memory (image, heap, stack). */
int arm_interp_read(arm_interp_t *ai, uint32_t addr, void *out, size_t len);
int arm_interp_write(arm_interp_t *ai, uint32_t addr, const void *in,
                     size_t len);
/* Copy a NUL-terminated string out of the interpreter space; returns the
 * length copied, or -1 on a fault. */
int arm_interp_read_str(arm_interp_t *ai, uint32_t addr, char *out,
                        int outlen);

/* Bump-allocate from the interpreter's heap region (for handler-owned
 * objects that interpreted code holds pointers to, e.g. the fake JVM). */
uint32_t arm_interp_alloc(arm_interp_t *ai, size_t len);

/* The reserved address regions the interpreter manages. */
#define AI_EXT_BASE   0xf0000000u  /* external call stations */
#define AI_HEAP_BASE  0x08000000u  /* below the stack and SSC, as on ARM */
#define AI_HEAP_SIZE  0x00400000u  /* 4MB */
#define AI_SSC_BASE   0x10000000u  /* the mapped SSC image bias */

#endif
