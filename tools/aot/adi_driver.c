// The ADI verification driver, for both sides of the AOT loop: the original
// ARM libstoreservicescore.so under qemu-arm (with the guest tree) and the
// lifted mipsel rebuild under qemu-mipsel take the same calls in the same
// order, and the outputs must agree.
//
//   adi_driver <lib.so> <libs-dir> <android-id> <data-dir>
//
// Mirrors wrapper-arm/src/apple/provision.cpp's adi_ensure_provisioned():
// the fake JVM, libCoreADI's JNI_OnLoad, then the obfuscated entry points.
#include <dlfcn.h>
#include <link.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

/* ---- the bkpt probe: log the flattened dispatcher's state ---- */
static unsigned g_ssc_base;
static volatile int g_bkpt_hits;

/* the guest sigcontext layout (asm/sigcontext.h) inside ucontext_t:
 * uc_flags, uc_link, uc_stack(3) then the sigcontext; arm_r0 at +12
 * of the sigcontext, arm_pc at +72. */
#define UC_R0(uc) (*((unsigned *)((char *)(uc) + 20 + 12)))
#define UC_R4(uc) (*((unsigned *)((char *)(uc) + 20 + 28)))
#define UC_R5(uc) (*((unsigned *)((char *)(uc) + 20 + 32)))
#define UC_SP(uc) (*((unsigned *)((char *)(uc) + 20 + 64)))
#define UC_LR(uc) (*((unsigned *)((char *)(uc) + 20 + 68)))
#define UC_PC(uc) (*((unsigned *)((char *)(uc) + 20 + 72)))

/* the probe sites: kind 0 = log (skip), 1 = emulate bx <reg> */
static const struct { unsigned off; int kind; int reg; } g_probes[] = {
	{0x13965c, 1, 0}, {0x1396fc, 1, 5}, {0x139098, 1, 7},
};

static void bkpt_handler(int sig, siginfo_t *si, void *uc) {
	(void)sig;
	(void)si;
	unsigned pc = UC_PC(uc);
	unsigned w = *(unsigned *)pc;
	int kind = -1;
	const struct { unsigned off; int kind; int reg; } *g_probes_pi = 0;
	for (unsigned i = 0; i < sizeof(g_probes) / sizeof(g_probes[0]);
	     i++)
		if (pc == g_ssc_base + g_probes[i].off) {
			kind = g_probes[i].kind;
			g_probes_pi = &g_probes[i];
		}
	g_bkpt_hits++;
	fprintf(stderr,
		"BKPT%d: pc=%08x w=%08x r0=%08x r1=%08x r2=%08x "
		"r4=%08x r5=%08x r9=%08x sp=%08x state=%08x\n",
		g_bkpt_hits, pc, w, UC_R0(uc),
		*((unsigned *)((char *)uc + 20 + 16)),
		*((unsigned *)((char *)uc + 20 + 20)),
		UC_R4(uc), UC_R5(uc),
		*((unsigned *)((char *)uc + 20 + 48)),
		UC_SP(uc),
		g_ssc_base ? *(unsigned *)(UC_R4(uc) + 8) : 0);
	{
		unsigned r4 = UC_R4(uc);
		if (r4 > 0x1000 && r4 < 0xfffff000) {
			for (unsigned k = 0; k < 16; k++)
				fprintf(stderr, "  [r4+%02x] = %08x\n",
					k * 4, *(unsigned *)(r4 + k * 4));
		}
	}
	if (kind == 1)
		UC_PC(uc) = *((unsigned *)((char *)uc + 20 + 12 +
					   4 * g_probes_pi->reg)) & ~1u;
	else
		UC_PC(uc) = pc + 4;
}

/* dump the real relocated .data words for the interpreter comparison */
static int phdr_cb(struct dl_phdr_info *info, size_t sz, void *data) {
	(void)sz;
	(void)data;
	fprintf(stderr, "phdr: %s base=%p\n", info->dlpi_name,
		(void *)info->dlpi_addr);
	if (strstr(info->dlpi_name, "libstoreservicescore")) {
		unsigned v = *(unsigned *)(info->dlpi_addr + 0x1bd120);
		unsigned v2 = *(unsigned *)(info->dlpi_addr + 0x1bd094);
		unsigned ia = *(unsigned *)(info->dlpi_addr + 0x1c4d98);
		fprintf(stderr,
			"real: base=%p data[0x1bd120]=%08x "
			"data[0x1bd094]=%08x init[0]=%08x\n",
			(void *)info->dlpi_addr, v, v2, ia);
	}
	return 0;
}

typedef int jint;

// ---- the fake JVM (runtime.cpp's shape, minimised) ------------------------

static jint fake_GetEnv(void *vm, void **env, unsigned version) {
	(void)vm; (void)version;
	static void *table[8];
	static int initialized = 0;
	if (!initialized) {
		initialized = 1;
	}
	// JNIEnv* points at the function table pointer, the JNI vtable shape.
	static void *env_object = table;
	*env = &env_object;
	return 0; // JNI_OK
}

static jint fake_AttachCurrentThread(void *vm, void **env, void *args) {
	(void)args;
	return fake_GetEnv(vm, env, 0);
}

static void *fake_vm(void) {
	static void *table[8];
	table[4] = (void *)fake_AttachCurrentThread; // AttachCurrentThread
	table[6] = (void *)fake_GetEnv;              // GetEnv
	static struct {
		void *functions;
	} vm_struct = {table};
	return &vm_struct;
}

// ---- the ADI entry shapes (provision.cpp's Adi struct) --------------------

typedef int (*fn_load_library)(const char *);
typedef int (*fn_set_id)(const char *, unsigned);
typedef int (*fn_set_path)(const char *);
typedef int (*fn_u64)(unsigned long long);
typedef int (*fn_dispose)(void *);
typedef int (*fn_provision_start)(unsigned long long, unsigned char *, unsigned,
								  unsigned char **, unsigned *, unsigned *);
typedef int (*fn_provision_end)(unsigned, unsigned char *, unsigned, unsigned char *, unsigned);

static const struct {
	const char *symbol;
	const char *role;
} kNames[] = {
	{"kq56gsgHG6", "load_library"},			{"Sph98paBcz", "set_android_id"},
	{"nf92ngaK92", "set_provisioning_path"}, {"aslgmuibau", "get_login_code"},
	{"rsegvyrt87", "provisioning_start"},	{"uv5t6nhkui", "provisioning_end"},
	{"fy34trz2st", "provisioning_destroy"},	{"jk24uiwqrg", "dispose"},
};

int main(int argc, char **argv) {
	if (argc < 5) {
		fprintf(stderr, "usage: %s <lib.so> <libs-dir> <android-id> <data-dir>\n", argv[0]);
		return 2;
	}
	const char *lib = argv[1], *libs_dir = argv[2], *android_id = argv[3], *base_dir = argv[4];

	// libCoreADI's JNI_OnLoad against the fake JVM: the obfuscated layers
	// refuse everything (-45075) until this ran.
	void *coreadi = dlopen("libCoreADI.so", RTLD_NOW | RTLD_GLOBAL);
	if (!coreadi) {
		fprintf(stderr, "libCoreADI: %s\n", dlerror());
		return 1;
	}
	void *onload = dlsym(coreadi, "JNI_OnLoad");
	if (onload) {
		typedef int (*jni_onload_t)(void *, void *);
		int rc = ((jni_onload_t)onload)(fake_vm(), 0);
		fprintf(stderr, "JNI_OnLoad(CoreADI) -> %d\n", rc);
	}

	void *handle = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
	if (!handle) {
		fprintf(stderr, "dlopen(%s): %s\n", lib, dlerror());
		return 1;
	}

	fn_load_library load_library = 0;
	fn_set_id set_android_id = 0;
	fn_set_path set_provisioning_path = 0;
	fn_u64 get_login_code = 0;
	size_t ni;
	for (ni = 0; ni < sizeof(kNames) / sizeof(kNames[0]); ni++) {
		const struct { const char *symbol; const char *role; } *name = &kNames[ni];
		void *sym = dlsym(handle, name->symbol);
		if (!sym) {
			fprintf(stderr, "%s (%s): missing\n", name->symbol, name->role);
			return 1;
		}
		if (strcmp(name->role, "load_library") == 0) {
			load_library = (fn_load_library)sym;
		} else if (strcmp(name->role, "set_android_id") == 0) {
			set_android_id = (fn_set_id)sym;
		} else if (strcmp(name->role, "set_provisioning_path") == 0) {
			set_provisioning_path = (fn_set_path)sym;
		} else if (strcmp(name->role, "get_login_code") == 0) {
			get_login_code = (fn_u64)sym;
		}
	}
	fprintf(stderr, "dlsym: load_library=%p set_path=%p set_id=%p "
			"get_login=%p\n", (void *)load_library,
		(void *)set_provisioning_path, (void *)set_android_id,
		(void *)get_login_code);
	if (getenv("ADI_GDB_WAIT"))
		raise(SIGSTOP); /* the gdb inspection point */
	if (getenv("ADI_BKPT")) {
		unsigned sbase =
			(unsigned)(uintptr_t)load_library - 0x1399e8;
		g_ssc_base = sbase;
		/* patch through /proc/self/mem: no mprotect needed, and
		 * the page is not translated yet so the next TB build
		 * picks the BKPT up */
		char ppath[64];
		snprintf(ppath, sizeof(ppath), "/proc/self/mem");
		int mfd = open(ppath, O_RDWR);
		if (mfd >= 0) {
			unsigned w = 0xe7f000f0;
			for (unsigned i = 0;
			     i < sizeof(g_probes) / sizeof(g_probes[0]);
			     i++) {
				ssize_t wr = pwrite(mfd, &w, 4,
						    (off_t)(sbase +
							    g_probes[i].off));
				if (wr != 4)
					fprintf(stderr,
						"patch %x failed (%zd)\n",
						g_probes[i].off, wr);
			}
			close(mfd);
		}
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = bkpt_handler;
		sa.sa_flags = SA_SIGINFO | SA_NODEFER;
		sigaction(SIGILL, &sa, NULL);
		fprintf(stderr, "bkpt armed at ssc+%x\n", 0x13965c);
	}

	unsigned spv;
	__asm__ volatile("mov %0, sp" : "=r"(spv));
	fprintf(stderr, "sp before load_library = %08x\n", spv);
	unsigned sbase = (unsigned)(uintptr_t)load_library - 0x1399e8;
	fprintf(stderr,
		"real: sscbase=%08x data[0x1bd120]=%08x data[0x1bd094]=%08x "
		"init[0]=%08x init[1]=%08x\n",
		sbase, *(unsigned *)(sbase + 0x1bd120),
		*(unsigned *)(sbase + 0x1bd094),
		*(unsigned *)(sbase + 0x1c4d98),
		*(unsigned *)(sbase + 0x1c4d9c));
	/* the ctor-diff dump: .data, .data.rel.ro, .bss as words */
	{
		static const struct { unsigned off, len; } rs[] = {
			{0x1bd000, 0x214}, {0x1bf010, 0x5d88}, {0x1c7000, 0x1671},
		};
		for (unsigned ri = 0; ri < 3; ri++) {
			fprintf(stderr, "RDUMP %u %u ", rs[ri].off,
				rs[ri].len);
			const unsigned char *p =
				(const unsigned char *)(sbase + rs[ri].off);
			for (unsigned k = 0; k < rs[ri].len; k++)
				fprintf(stderr, "%02x", p[k]);
			fprintf(stderr, "\n");
		}
	}
	int rc = load_library(libs_dir);
	printf("load_library(%s) = %d\n", libs_dir, rc);
	if (getenv("ADI_BKPT")) {
		unsigned sbase =
			(unsigned)(uintptr_t)load_library - 0x1399e8;
		fprintf(stderr, "patchcheck:");
		for (unsigned i = 0;
		     i < sizeof(g_probes) / sizeof(g_probes[0]); i++)
			fprintf(stderr, " %x=%08x", g_probes[i].off,
				*(unsigned *)(sbase + g_probes[i].off));
		fprintf(stderr, "\n");
	}
	rc = set_provisioning_path(base_dir);
	printf("set_provisioning_path(%s) = %d\n", base_dir, rc);
	rc = set_android_id(android_id, (unsigned)strlen(android_id));
	printf("set_android_id(%s, %zu) = %d\n", android_id, strlen(android_id), rc);
	int login_code = get_login_code((unsigned long long)-2);
	printf("get_login_code(ds_id=-2) = %d (0 provisioned, -45061 not)\n", login_code);
	return 0;
}
