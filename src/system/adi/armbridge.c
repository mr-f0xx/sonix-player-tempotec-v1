/* The bridge for the obfuscated ADI core. All exports run Apple's own
 * ARM bytes through the minimal interpreter: the cores' address spaces
 * (globals, tables, and the pointer values loaded from them) are
 * coherent only inside the mapped ARM images, so the native-side
 * globals from a lift cannot be mixed in. The RetDec lift remains in
 * the tree as the semantic reference for the reviewed paths.
 *
 * One interpreter instance carries both images: libCoreADI at bias 0
 * (its entry offsets are the ones the reference analysis pinned) and
 * libstoreservicescore at AI_SSC_BASE. The SSC image's imports
 * (dlopen/dlsym/libc) bridge to the host through reserved stations; its
 * dlopen("libCoreADI.so") resolves inside the mapped core image, so
 * Apple's code calls Apple's code entirely inside the interpreter. */
#include "arminterp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

extern const unsigned char adi_arm_elf_data[];
extern const unsigned char adi_arm_elf_end[];
extern const unsigned char adi_ssc_elf_data[];
extern const unsigned char adi_ssc_elf_end[];
/* the C++ runtime closure (the DT_NEEDED set the obfuscated frames
 * carry pointers into) */
extern const unsigned char adi_libcxx_data[];
extern const unsigned char adi_libcxx_end[];
extern const unsigned char adi_mp_data[];
extern const unsigned char adi_mp_end[];
extern const unsigned char adi_cf_data[];
extern const unsigned char adi_cf_end[];
extern const unsigned char adi_log_data[];
extern const unsigned char adi_log_end[];
extern const unsigned char adi_z_data[];
extern const unsigned char adi_z_end[];

static arm_interp_t *g_ai;
static int g_inited;
static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;

/* The FairPlay core and the KD layer are not linked into
 * libstoreservicescore: the real app dlopens them by name and resolves
 * their obfuscated exports with dlsym, and the SSC image's own FairPlay
 * entry does the same. They are mapped here as extra images, in the same
 * directory as the tree the bridge was pointed at. The dlopen below then
 * answers with a per-image handle instead of the generic one, and dlsym
 * resolves inside that image.
 *
 * Mapping happens once, before the first interpreted call, because
 * activation runs constructors (which would otherwise clobber the
 * interrupted register file). */
#define AI_EXTRA_MAX 6
struct ai_extra {
	char name[64];
	int img;
};
static struct ai_extra g_extra[AI_EXTRA_MAX];
static int g_nextra;
static char g_extra_dir[256];
static uint32_t g_ssc_base = AI_SSC_BASE;

static uint32_t env_u32(const char *name, uint32_t def) {
	const char *v = getenv(name);
	if (!v || !v[0]) return def;
	return (uint32_t)strtoul(v, NULL, 0);
}

static const struct {
	const char *name;
	uint32_t bias;
} g_extra_bias[] = {
	{"libCoreFP.so", 0x30000000u},
	{"libCoreLSKD.so", 0x40000000u},
	{"libFPDIFor3P.so", 0x50000000u},
};

static int extra_lookup(const char *name) {
	for (int i = 0; i < g_nextra; i++)
		if (strcmp(g_extra[i].name, name) == 0)
			return i;
	return -1;
}

/* The daemon calls the ADI surface from its IPC worker and its account
 * worker. The interpreter keeps one register file and one heap, so every
 * guest entry is serialized. A recursive mutex lets an external handler
 * re-enter the interpreter (pthread_once initializers) on the same thread. */
static pthread_mutex_t g_call_lock;

static void ai_lock(void) {
	pthread_mutex_lock(&g_call_lock);
}

static void ai_unlock(void) {
	pthread_mutex_unlock(&g_call_lock);
}

#define AI_ALLOC_TRACK_MAX 1024
static struct { uint32_t ptr, size; } g_alloc_track[AI_ALLOC_TRACK_MAX];
static int g_alloc_track_used;

/* Guest malloc/free churn should not grow the bump arena forever: freed
 * blocks go back to a small first-fit list that malloc prefers. */
#define AI_FREE_BLOCK_MAX 1024
static struct { uint32_t ptr, size; } g_free_block[AI_FREE_BLOCK_MAX];
static int g_free_used;

static void track_alloc(uint32_t ptr, uint32_t size) {
	if (!ptr)
		return;
	for (int i = 0; i < g_alloc_track_used; i++) {
		if (g_alloc_track[i].ptr == ptr) {
			g_alloc_track[i].size = size;
			return;
		}
	}
	if (g_alloc_track_used < AI_ALLOC_TRACK_MAX) {
		g_alloc_track[g_alloc_track_used].ptr = ptr;
		g_alloc_track[g_alloc_track_used].size = size;
		g_alloc_track_used++;
	}
}

static uint32_t track_size(uint32_t ptr) {
	for (int i = 0; i < g_alloc_track_used; i++)
		if (g_alloc_track[i].ptr == ptr)
			return g_alloc_track[i].size;
	return 0;
}

static void track_clear(uint32_t ptr) {
	for (int i = 0; i < g_alloc_track_used; i++)
		if (g_alloc_track[i].ptr == ptr) {
			g_alloc_track[i].size = 0;
			return;
		}
}

static uint32_t free_take(uint32_t size, uint32_t *usable) {
	for (int i = 0; i < g_free_used; i++) {
		if (g_free_block[i].size < size)
			continue;
		uint32_t p = g_free_block[i].ptr, n = g_free_block[i].size;
		g_free_block[i] = g_free_block[--g_free_used];
		*usable = n;
		return p;
	}
	return 0;
}

static void free_give(uint32_t ptr, uint32_t size) {
	if (!ptr || !size)
		return;
	for (int i = 0; i < g_free_used; i++)
		if (g_free_block[i].ptr == ptr)
			return; /* a double free must not hand the same block out twice */
	if (g_free_used < AI_FREE_BLOCK_MAX) {
		g_free_block[g_free_used].ptr = ptr;
		g_free_block[g_free_used].size = size;
		g_free_used++;
	}
}

/* The dlopen cookies the fake dl layer hands out. */
#define CORE_HANDLE 0xc0de0001u
#define GEN_HANDLE  0xc0de0010u
#define EXTRA_HANDLE 0xc0de1000u

/* ---- the small libc the interpreted images may reach ------------------ */

static uint32_t h_dlopen(arm_interp_t *ai, void *ud) {
	(void)ud;
	char name[128] = {0};
	arm_interp_read_str(ai, arm_interp_arg(ai, 0), name, sizeof(name));
	unsigned flags = arm_interp_arg(ai, 1);
	const char *base = strrchr(name, '/');
	base = base ? base + 1 : name;
	if (strcmp(base, "libCoreADI.so") == 0)
		return CORE_HANDLE;
	int ei = extra_lookup(base);
	if (ei >= 0)
		return EXTRA_HANDLE | (uint32_t)g_extra[ei].img;
	fprintf(stderr, "armbridge: dlopen(\"%s\", %#x) -> generic handle\n",
		name, flags);
	return GEN_HANDLE;
}

/* --- the dlsym call tracer (AI_DLSYM_TRACE) ---------------------------
 * The SSC's FairPlay entry resolves five CoreFP functions with dlsym and
 * calls them through the dispatcher, so their arguments and results are
 * otherwise invisible. The tracer hands back a station that logs the call
 * and re-enters the real address; named after the symbol so the log reads
 * like the reference's. */
struct trace_sym {
	uint32_t addr;
	char name[128];
};

static uint32_t h_trace_call(arm_interp_t *ai, void *ud) {
	struct trace_sym *t = ud;
	uint32_t args[4];
	for (int i = 0; i < 4; i++)
		args[i] = arm_interp_arg(ai, i);
	uint32_t rc = arm_interp_call_nested(ai, t->addr, args, 4);
	fprintf(stderr, "trace %s(%08x, %08x, %08x, %08x) = %08x\n", t->name,
		args[0], args[1], args[2], args[3], rc);
	if (getenv("AI_DUMP_WIN9") && strcmp(t->name, "WIn9UJ86JKdV4dM") == 0) {
		uint8_t buf[64];
		for (int k = 0; k < 3; k++) {
			uint32_t a = args[k == 0 ? 2 : (k == 1 ? 1 : 3)];
			if (!arm_interp_read(ai, a, buf, sizeof(buf))) {
				fprintf(stderr, "  WIn9 arg%d=%08x:", k == 0 ? 2 : (k == 1 ? 1 : 3), a);
				for (int i = 0; i < 64; i++) fprintf(stderr, "%s%02x", (i % 4) ? "" : " ", buf[i]);
				fprintf(stderr, "\n");
			}
		}
		uint32_t w3 = 0;
		if (!arm_interp_read(ai, args[2] + 12, &w3, 4) && w3) {
			if (!arm_interp_read(ai, w3, buf, sizeof(buf))) {
				fprintf(stderr, "  WIn9 w3=%08x:", w3);
				for (int i = 0; i < 64; i++) fprintf(stderr, "%s%02x", (i % 4) ? "" : " ", buf[i]);
				fprintf(stderr, "\n");
			}
		}
		const char *dump = getenv("AI_DUMP_COREFP");
		if (dump && dump[0]) {
			uint32_t base = env_u32("AMP_ARM_BASE_COREFP", 0x30000000u);
			uint8_t *d = malloc(0x11000);
			if (d && !arm_interp_read(ai, base + 0x7de000u, d, 0x11000)) {
				FILE *f = fopen(dump, "wb");
				if (f) { fwrite(d, 1, 0x11000, f); fclose(f); }
			}
			free(d);
		}
	}
	return rc;
}

static uint32_t trace_station(arm_interp_t *ai, const char *name,
			      uint32_t addr) {
	struct trace_sym *t = calloc(1, sizeof(*t));
	if (!t)
		return addr;
	t->addr = addr;
	snprintf(t->name, sizeof(t->name), "%s", name);
	arm_interp_set_ext(ai, t->name, h_trace_call, t);
	return arm_interp_ext_station(ai, t->name);
}

static uint32_t h_dlsym(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t handle = arm_interp_arg(ai, 0);
	char name[128] = {0};
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), name, sizeof(name));
	uint32_t addr = 0;
	if (handle == CORE_HANDLE) {
		/* resolve inside the mapped core image (bias 0) */
		extern int armbridge_core_lookup(const char *name,
						 uint32_t *out);
		armbridge_core_lookup(name, &addr);
	} else if ((handle & 0xfffff000u) == EXTRA_HANDLE) {
		addr = arm_interp_img_lookup(ai, (int)(handle & 0xfffu), name);
	} else {
		/* RTLD_DEFAULT and the generic handle: any mapped image */
		addr = arm_interp_lookup(ai, name);
	}
	if (!addr) {
		fprintf(stderr, "armbridge: dlsym(%#x, \"%s\") unresolved\n",
			handle, name);
		return 0;
	}
	if (getenv("AI_DL_LOG"))
		fprintf(stderr, "armbridge: dlsym(%#x, \"%s\") -> %#x\n", handle,
			name, addr);
	if (getenv("AI_DLSYM_TRACE") && (handle & 0xfffff000u) == EXTRA_HANDLE)
		return trace_station(ai, name, addr);
	return addr;
}

static uint32_t h_dlclose(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_dlerror(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_malloc(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t size = arm_interp_arg(ai, 0);
	uint32_t usable = 0;
	uint32_t p = free_take(size, &usable);
	if (!p) {
		p = arm_interp_alloc(ai, size);
		usable = size;
	}
	track_alloc(p, usable);
	return p;
}

static uint32_t h_memalign(arm_interp_t *ai, void *ud) {
	(void)ud;
	/* The arena and every recycled block start at 16-byte alignment. */
	uint32_t size = arm_interp_arg(ai, 1);
	uint32_t usable = 0;
	uint32_t p = free_take(size, &usable);
	if (!p) {
		p = arm_interp_alloc(ai, size);
		usable = size;
	}
	track_alloc(p, usable);
	return p;
}

static uint32_t h_realloc(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t old = arm_interp_arg(ai, 0);
	uint32_t size = arm_interp_arg(ai, 1);
	if (!old)
		return h_memalign(ai, NULL);
	if (!size) {
		uint32_t old_size = track_size(old);
		free_give(old, old_size);
		track_clear(old);
		return 0;
	}
	uint32_t old_size = track_size(old);
	if (old_size >= size) {
		track_alloc(old, old_size);
		return old;
	}
	uint32_t usable = 0;
	uint32_t p = free_take(size, &usable);
	if (!p) {
		p = arm_interp_alloc(ai, size);
		usable = size;
	}
	if (!p)
		return 0;
	uint32_t copy = old_size < size ? old_size : size;
	if (copy) {
		uint8_t buf[1024];
		for (uint32_t off = 0; off < copy; off += sizeof(buf)) {
			uint32_t n = copy - off > sizeof(buf) ? sizeof(buf) : copy - off;
			if (arm_interp_read(ai, old + off, buf, n) ||
			    arm_interp_write(ai, p + off, buf, n))
				break;
		}
	}
	track_alloc(p, usable);
	free_give(old, old_size);
	track_clear(old);
	return p;
}

static uint32_t h_malloc_usable_size(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return track_size(arm_interp_arg(ai, 0));
}

static uint32_t h_calloc(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t n = arm_interp_arg(ai, 0), sz = arm_interp_arg(ai, 1);
	uint64_t total = (uint64_t)n * sz;
	if (total > AI_HEAP_SIZE) return 0;
	uint32_t usable = 0;
	uint32_t p = free_take((uint32_t)total, &usable);
	if (!p) {
		p = arm_interp_alloc(ai, (size_t)total);
		usable = (uint32_t)total;
	}
	if (!p) return 0;
	static const uint8_t zero[256];
	for (uint64_t o = 0; o < total; o += sizeof(zero)) {
		uint32_t chunk = total - o > sizeof(zero) ? sizeof(zero)
							  : (uint32_t)(total - o);
		arm_interp_write(ai, p + (uint32_t)o, zero, chunk);
	}
	track_alloc(p, usable);
	return p;
}

static uint32_t h_free(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	uint32_t p = arm_interp_arg(ai, 0);
	uint32_t size = track_size(p);
	free_give(p, size);
	track_clear(p);
	return 0;
}

/* the memory ops: chunked through the interpreter's address space */
static uint32_t h_memcpy(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0), src = arm_interp_arg(ai, 1);
	uint32_t ret = dst;
	uint32_t n = arm_interp_arg(ai, 2);
	uint8_t buf[1024];
	while (n) {
		uint32_t c = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_read(ai, src, buf, c) ||
		    arm_interp_write(ai, dst, buf, c))
			return ret;
		src += c;
		dst += c;
		n -= c;
	}
	return ret;
}

static uint32_t h_memmove(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0), src = arm_interp_arg(ai, 1);
	uint32_t ret = dst;
	uint32_t n = arm_interp_arg(ai, 2);
	uint8_t buf[1024];
	if (arm_interp_read(ai, src, buf, n > sizeof(buf) ? sizeof(buf) : n) == 0) {
		/* small enough to stage in one pass */
		if (n <= sizeof(buf)) {
			arm_interp_write(ai, dst, buf, n);
			return ret;
		}
	}
	while (n) {
		uint32_t c = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_read(ai, src, buf, c) ||
		    arm_interp_write(ai, dst, buf, c))
			return ret;
		src += c;
		dst += c;
		n -= c;
	}
	return ret;
}

static uint32_t h_memset(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0);
	uint32_t ret = dst;
	uint8_t c = (uint8_t)arm_interp_arg(ai, 1);
	uint32_t n = arm_interp_arg(ai, 2);
	uint8_t buf[256];
	memset(buf, c, sizeof(buf));
	while (n) {
		uint32_t k = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_write(ai, dst, buf, k))
			return ret;
		dst += k;
		n -= k;
	}
	return ret;
}

static uint32_t h_memcmp(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t a = arm_interp_arg(ai, 0), b = arm_interp_arg(ai, 1);
	uint32_t n = arm_interp_arg(ai, 2);
	for (uint32_t i = 0; i < n; i++) {
		uint8_t x, y;
		if (arm_interp_read(ai, a + i, &x, 1) ||
		    arm_interp_read(ai, b + i, &y, 1))
			return 1;
		if (x != y)
			return x < y ? (uint32_t)-1 : 1;
	}
	return 0;
}

static uint32_t h_strlen(arm_interp_t *ai, void *ud) {
	(void)ud;
	char buf[256];
	int n = arm_interp_read_str(ai, arm_interp_arg(ai, 0), buf,
				    sizeof(buf));
	if (n < 0)
		return 0;
	return (uint32_t)n;
}

static uint32_t h_strcmp(arm_interp_t *ai, void *ud) {
	(void)ud;
	char a[192], b[192];
	arm_interp_read_str(ai, arm_interp_arg(ai, 0), a, sizeof(a));
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), b, sizeof(b));
	return (uint32_t)(int32_t)strcmp(a, b);
}

static uint32_t h_strncmp(arm_interp_t *ai, void *ud) {
	(void)ud;
	char a[192], b[192];
	uint32_t n = arm_interp_arg(ai, 2);
	arm_interp_read_str(ai, arm_interp_arg(ai, 0), a,
			    n < sizeof(a) ? (int)n + 1 : (int)sizeof(a));
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), b,
			    n < sizeof(b) ? (int)n + 1 : (int)sizeof(b));
	return (uint32_t)(int32_t)strncmp(a, b, n);
}

static uint32_t h_strchr(arm_interp_t *ai, void *ud) {
	char buf[1024];
	uint32_t base = arm_interp_arg(ai, 0);
	int ch = (int)(arm_interp_arg(ai, 1) & 0xff);
	if (arm_interp_read_str(ai, base, buf, sizeof(buf)) < 0)
		return 0;
	char *hit = strchr(buf, ch);
	return hit ? base + (uint32_t)(hit - buf) : 0;
}

static uint32_t h_strrchr(arm_interp_t *ai, void *ud) {
	char buf[1024];
	uint32_t base = arm_interp_arg(ai, 0);
	int ch = (int)(arm_interp_arg(ai, 1) & 0xff);
	if (arm_interp_read_str(ai, base, buf, sizeof(buf)) < 0)
		return 0;
	char *hit = strrchr(buf, ch);
	return hit ? base + (uint32_t)(hit - buf) : 0;
}

static uint32_t h_strstr(arm_interp_t *ai, void *ud) {
	(void)ud;
	char a[256], b[256];
	uint32_t base = arm_interp_arg(ai, 0);
	arm_interp_read_str(ai, base, a, sizeof(a));
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), b, sizeof(b));
	char *hit = strstr(a, b);
	return hit ? base + (uint32_t)(hit - a) : 0;
}

/* getenv: the interpreted libc asks for the guest process's own variables.
 * The values are copied into the interpreter heap once per name; the
 * returned pointer is not something the caller frees. */
#define AI_ENV_CACHE 32
static struct { char name[48]; uint32_t value; } g_env_cache[AI_ENV_CACHE];
static int g_env_used;

static uint32_t h_getenv(arm_interp_t *ai, void *ud) {
	(void)ud;
	char name[64];
	if (arm_interp_read_str(ai, arm_interp_arg(ai, 0), name, sizeof(name)) < 0)
		return 0;
	for (int i = 0; i < g_env_used; i++)
		if (strcmp(g_env_cache[i].name, name) == 0)
			return g_env_cache[i].value;
	const char *v = getenv(name);
	if (!v)
		return 0;
	size_t n = strlen(v) + 1;
	uint32_t p = arm_interp_alloc(ai, n);
	if (!p)
		return 0;
	arm_interp_write(ai, p, v, n);
	if (g_env_used < AI_ENV_CACHE) {
		snprintf(g_env_cache[g_env_used].name,
			 sizeof(g_env_cache[g_env_used].name), "%s", name);
		g_env_cache[g_env_used].value = p;
		g_env_used++;
	}
	return p;
}

static uint32_t h_strdup(arm_interp_t *ai, void *ud) {
	(void)ud;
	char buf[1024];
	int n = arm_interp_read_str(ai, arm_interp_arg(ai, 0), buf, sizeof(buf));
	if (n < 0)
		return 0;
	uint32_t p = arm_interp_alloc(ai, (uint32_t)n + 1);
	if (!p)
		return 0;
	arm_interp_write(ai, p, buf, (uint32_t)n + 1);
	track_alloc(p, (uint32_t)n + 1);
	return p;
}

static uint32_t h_strcpy(arm_interp_t *ai, void *ud) {
	(void)ud;
	char buf[256];
	uint32_t dst = arm_interp_arg(ai, 0);
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), buf, sizeof(buf));
	arm_interp_write(ai, dst, buf, (uint32_t)strlen(buf) + 1);
	return dst;
}

/* The ARM EABI memory builtins the lifted style calls by name. */
static uint32_t h_aeabi_memcpy(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0), src = arm_interp_arg(ai, 1);
	uint32_t n = arm_interp_arg(ai, 2);
	uint8_t buf[1024];
	while (n) {
		uint32_t c = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_read(ai, src, buf, c) ||
		    arm_interp_write(ai, dst, buf, c))
			return 0;
		src += c;
		dst += c;
		n -= c;
	}
	return 0;
}

static uint32_t h_aeabi_memset(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0);
	uint8_t buf[256];
	memset(buf, (uint8_t)arm_interp_arg(ai, 1), sizeof(buf));
	uint32_t n = arm_interp_arg(ai, 2);
	while (n) {
		uint32_t k = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_write(ai, dst, buf, k))
			return 0;
		dst += k;
		n -= k;
	}
	return 0;
}

static uint32_t h_aeabi_memclr(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t dst = arm_interp_arg(ai, 0);
	uint8_t buf[256];
	memset(buf, 0, sizeof(buf));
	uint32_t n = arm_interp_arg(ai, 1);
	while (n) {
		uint32_t k = n > sizeof(buf) ? sizeof(buf) : n;
		if (arm_interp_write(ai, dst, buf, k))
			return 0;
		dst += k;
		n -= k;
	}
	return 0;
}

/* the C++ runtime hooks the interpreted libs import */
static uint32_t h_op_new(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t size = arm_interp_arg(ai, 0);
	uint32_t p = arm_interp_alloc(ai, size);
	track_alloc(p, size);
	return p;
}

static uint32_t h_op_delete(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_cxa_atexit(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_abort(arm_interp_t *ai, void *ud) {
	(void)ud;
	fprintf(stderr, "armbridge: abort() from the interpreted image "
			"(pc=%#x lr=%#x)\n", arm_interp_reg(ai, 15),
		arm_interp_reg(ai, 14));
	arm_interp_stop(ai);
	return 0;
}

/* the log/no-op stations */
static uint32_t h_log(arm_interp_t *ai, void *ud) {
	(void)ud;
	char tag[64] = {0}, msg[192] = {0};
	arm_interp_read_str(ai, arm_interp_arg(ai, 1), tag, sizeof(tag));
	arm_interp_read_str(ai, arm_interp_arg(ai, 2), msg, sizeof(msg));
	fprintf(stderr, "armbridge: log %s: %s\n", tag, msg);
	return 0;
}

/* Only files immediately inside the configured provisioning directory are
 * visible to guest code. Guest descriptors never alias process descriptors. */
static char store_path[512];
static int store_dir = -1, store_fd[16]; /* host fd + 1; zero means unused */
static uint32_t guest_errno;

static uint32_t h_errno(arm_interp_t *ai, void *ud) {
	(void)ud;
	if (!guest_errno) guest_errno = arm_interp_alloc(ai, 4);
	return guest_errno;
}

static uint32_t io_error(arm_interp_t *ai, int err) {
	uint32_t p = h_errno(ai, NULL);
	if (p) arm_interp_write(ai, p, &err, 4);
	return UINT32_MAX;
}

static uint32_t guest_stat(arm_interp_t *ai, uint32_t dst, struct stat *st) {
	/* Android ARM32 uses the 104-byte stat64 layout, not host struct stat. */
	uint32_t v[26] = {0};
	v[0] = st->st_dev;
	v[3] = v[24] = st->st_ino;
	v[4] = st->st_mode;
	v[5] = st->st_nlink;
	v[6] = st->st_uid;
	v[7] = st->st_gid;
	v[12] = st->st_size;
	v[13] = (uint64_t)st->st_size >> 32;
	v[14] = st->st_blksize;
	v[16] = st->st_blocks;
	v[18] = st->st_atime;
	v[20] = st->st_mtime;
	v[22] = st->st_ctime;
	return !dst || arm_interp_write(ai, dst, v, sizeof(v)) ? io_error(ai, EFAULT) : 0;
}

static uint32_t h_store_path(arm_interp_t *ai, void *ud) {
	const char *op = ud;
	char path[768];
	int size = arm_interp_read_str(ai, arm_interp_arg(ai, 0), path, sizeof(path));
	/* The FairPlay cores read /dev/urandom directly (and ask the entropy
	 * ioctl); everything else goes through the provisioning directory. */
	if (!strcmp(op, "open") &&
	    (!strcmp(path, "/dev/urandom") || !strcmp(path, "/dev/random"))) {
		unsigned i = 0;
		while (i < 16 && store_fd[i]) ++i;
		if (i == 16) return io_error(ai, EMFILE);
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0) return io_error(ai, errno);
		store_fd[i] = fd + 1;
		return 3 + i;
	}
	size_t n = strlen(store_path);
	if (size < 1 || size >= (int)sizeof(path)-1 || !n || strncmp(path, store_path, n) ||
	    (path[n] && path[n] != '/')) return io_error(ai, EACCES);
	const char *name = path + n;
	while (*name == '/') ++name;
	if (strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, ".."))
		return io_error(ai, EACCES);
	if (!strcmp(op, "mkdir") && !*name)
		return mkdir(store_path, 0700) ? io_error(ai, errno) : 0;
	if (store_dir < 0)
		store_dir = open(store_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (store_dir < 0) return io_error(ai, errno);
	uint32_t arg = arm_interp_arg(ai, 1);
	if (!strcmp(op, "lstat") || !strcmp(op, "stat")) {
		struct stat st;
		int fl = op[0] == 'l' ? AT_SYMLINK_NOFOLLOW : 0;
		if (fstatat(store_dir, *name ? name : ".", &st, fl))
			return io_error(ai, errno);
		return guest_stat(ai, arg, &st);
	}
	if (!strcmp(op, "mkdir"))
		return mkdirat(store_dir, name, 0700) ? io_error(ai, errno) : 0;
	if (!strcmp(op, "chmod")) {
		if (!*name) return fchmod(store_dir, 0700) ? io_error(ai, errno) : 0;
		int fd = openat(store_dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
		if (fd < 0) return io_error(ai, errno);
		int err = fchmod(fd, 0600) ? errno : 0;
		close(fd);
		return err ? io_error(ai, err) : 0;
	}
	if (!*name) return io_error(ai, EISDIR);
	unsigned i = 0;
	while (i < 16 && store_fd[i]) ++i;
	if (i == 16) return io_error(ai, EMFILE);
	/* ARM and MIPS Linux use different values for O_CREAT etc. */
	int flags = (arg & 3) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
	if (arg & 0100) flags |= O_CREAT;
	if (arg & 0200) flags |= O_EXCL;
	if (arg & 01000) flags |= O_TRUNC;
	if (arg & 02000) flags |= O_APPEND;
	int fd = openat(store_dir, name, flags, 0600);
	if (fd < 0) return io_error(ai, errno);
	store_fd[i] = fd + 1;
	return 3 + i;
}

static uint32_t h_store_fd(arm_interp_t *ai, void *ud) {
	const char *op = ud;
	unsigned i = arm_interp_arg(ai, 0) - 3;
	if (i >= 16 || !store_fd[i]) return io_error(ai, EBADF);
	int fd = store_fd[i] - 1;
	uint32_t p = arm_interp_arg(ai, 1), len = arm_interp_arg(ai, 2);
	if (!strcmp(op, "close")) {
		store_fd[i] = 0;
		return close(fd) ? io_error(ai, errno) : 0;
	}
	if (!strcmp(op, "fstat")) {
		struct stat st;
		if (fstat(fd, &st)) return io_error(ai, errno);
		return guest_stat(ai, p, &st);
	}
	if (!strcmp(op, "ftruncate"))
		return ftruncate(fd, (int32_t)p) ? io_error(ai, errno) : 0;
	if (!len) return 0;
	if (!p || len > AI_HEAP_SIZE || p > UINT32_MAX - len) return io_error(ai, EFAULT);
	uint8_t buf[1024];
	uint32_t done = 0;
	while (done < len) {
		unsigned chunk = len - done < sizeof(buf) ? len - done : sizeof(buf);
		ssize_t rc;
		if (!strcmp(op, "read")) {
			rc = read(fd, buf, chunk);
			if (rc > 0 && arm_interp_write(ai, p + done, buf, rc)) return io_error(ai, EFAULT);
		} else {
			if (arm_interp_read(ai, p + done, buf, chunk)) return io_error(ai, EFAULT);
			rc = write(fd, buf, chunk);
		}
		if (rc < 0) return done ? done : io_error(ai, errno);
		done += rc;
		if ((unsigned)rc < chunk) break;
	}
	return done;
}


static uint32_t h_ioctl(arm_interp_t *ai, void *ud) {
	(void)ud;
	unsigned i = arm_interp_arg(ai, 0) - 3;
	if (i >= 16 || !store_fd[i]) return io_error(ai, EBADF);
	uint32_t req = arm_interp_arg(ai, 1);
	uint32_t arg = arm_interp_arg(ai, 2);
	if (req == 0x80045200u) { /* RNDGETENTCNT */
		int avail = 256;
		if (!arg || arm_interp_write(ai, arg, &avail, sizeof(avail)))
			return io_error(ai, EFAULT);
		return 0;
	}
	return io_error(ai, ENOTTY);
}

static uint32_t h_readlink(arm_interp_t *ai, void *ud) {
	(void)ud;
	char path[512], buf[1024];
	if (arm_interp_read_str(ai, arm_interp_arg(ai, 0), path, sizeof(path)) < 0)
		return UINT32_MAX;
	ssize_t n = readlink(path, buf, sizeof(buf));
	if (n < 0)
		return io_error(ai, errno);
	uint32_t len = arm_interp_arg(ai, 2);
	if ((uint32_t)n > len)
		n = len;
	if (arm_interp_write(ai, arm_interp_arg(ai, 1), buf, (size_t)n))
		return io_error(ai, EFAULT);
	return (uint32_t)n;
}

static uint32_t h_access(arm_interp_t *ai, void *ud) {
	(void)ud;
	char path[768];
	if (arm_interp_read_str(ai, arm_interp_arg(ai, 0), path, sizeof(path)) < 0)
		return UINT32_MAX;
	int mode = (int)arm_interp_arg(ai, 1);
	int host_mode = 0;
	if (mode & 4) host_mode |= R_OK;
	if (mode & 2) host_mode |= W_OK;
	if (mode & 1) host_mode |= X_OK;
	if (!mode) host_mode = F_OK;
	if (access(path, host_mode) != 0)
		return io_error(ai, errno);
	return 0;
}

static uint32_t h_clock_gettime(arm_interp_t *ai, void *ud) {
	(void)ud;
	int arg = (int)arm_interp_arg(ai, 0);
	clockid_t id = arg == 1 ? CLOCK_MONOTONIC : CLOCK_REALTIME;
	struct timespec ts;
	if (clock_gettime(id, &ts) != 0)
		return io_error(ai, errno);
	uint32_t dest = arm_interp_arg(ai, 1);
	uint32_t values[2] = {(uint32_t)ts.tv_sec, (uint32_t)ts.tv_nsec};
	return !dest || arm_interp_write(ai, dest, values, sizeof(values))
		       ? io_error(ai, EFAULT)
		       : 0;
}

static uint32_t h_timeofday(arm_interp_t *ai, void *ud) {
	(void)ud;
	struct timeval tv;
	if (gettimeofday(&tv, NULL))
		return io_error(ai, errno);
	uint32_t values[2] = {tv.tv_sec, tv.tv_usec};
	uint32_t p = arm_interp_arg(ai, 0);
	return !p || arm_interp_write(ai, p, values, sizeof(values)) ? io_error(ai, EFAULT) : 0;
}

static uint32_t h_arc4random(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	uint32_t value;
	FILE *f = fopen("/dev/urandom", "rb");
	if (!f || fread(&value, sizeof(value), 1, f) != 1) {
		if (f) fclose(f);
		fprintf(stderr, "armbridge: system randomness unavailable\n");
		abort();
	}
	fclose(f);
	return value;
}

static uint32_t h_noop(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 0;
}

static uint32_t h_noop1(arm_interp_t *ai, void *ud) {
	(void)ud;
	return arm_interp_arg(ai, 0);
}

static uint32_t h_one(arm_interp_t *ai, void *ud) {
	(void)ai;
	(void)ud;
	return 1;
}

static uint32_t h_clock_getres(arm_interp_t *ai, void *ud) {
	(void)ud;
	clockid_t id = arm_interp_arg(ai, 0) == 1 ? CLOCK_MONOTONIC :
						      CLOCK_REALTIME;
	struct timespec ts;
	if (clock_getres(id, &ts) != 0)
		return (uint32_t)-1;
	uint32_t dest = arm_interp_arg(ai, 1);
	uint32_t sec = (uint32_t)ts.tv_sec, nsec = (uint32_t)ts.tv_nsec;
	arm_interp_write(ai, dest, &sec, 4);
	arm_interp_write(ai, dest + 4, &nsec, 4);
	return 0;
}

static uint32_t h_round_float(arm_interp_t *ai, int upward) {
	uint32_t bits = arm_interp_arg(ai, 0);
	float x;
	memcpy(&x, &bits, sizeof(x));
	if (x != x || x >= 8388608.0f || x <= -8388608.0f)
		return bits;
	int32_t i = (int32_t)x;
	float r = (float)i;
	if (upward ? r < x : r > x)
		r += upward ? 1.0f : -1.0f;
	memcpy(&bits, &r, sizeof(bits));
	return bits;
}

static uint32_t h_ceilf(arm_interp_t *ai, void *ud) {
	(void)ud;
	return h_round_float(ai, 1);
}

static uint32_t h_floor(arm_interp_t *ai, void *ud) {
	(void)ud;
	return h_round_float(ai, 0);
}

/* pthread_once and TLS are synchronous here: interpreted code runs on one
 * host thread, so there is no waiter state or destructor scheduling. The
 * initializer nevertheless has to execute in the same address space. */
static uint32_t h_pthread_once(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t control = arm_interp_arg(ai, 0);
	uint32_t state = 0;
	arm_interp_read(ai, control, &state, 4);
	if (state == 2)
		return 0;
	uint32_t init = arm_interp_arg(ai, 1);
	if (init)
		arm_interp_call_nested(ai, init, NULL, 0);
	state = 2;
	arm_interp_write(ai, control, &state, 4);
	return 0;
}

static uint32_t h_dispatch_once(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t control = arm_interp_arg(ai, 0);
	uint32_t state = 0;
	arm_interp_read(ai, control, &state, 4);
	if (state == 2)
		return 0;
	uint32_t block = arm_interp_arg(ai, 1);
	uint32_t invoke = 0;
	/* 32-bit Block_layout: isa, flags, reserved, invoke. */
	arm_interp_read(ai, block + 12, &invoke, 4);
	if (invoke) {
		uint32_t arg = block;
		arm_interp_call_nested(ai, invoke, &arg, 1);
	}
	state = 2;
	arm_interp_write(ai, control, &state, 4);
	return 0;
}

#define AI_TLS_MAX 64
static uint8_t g_tls_used[AI_TLS_MAX];
static uint32_t g_tls_values[AI_TLS_MAX];
static uint32_t g_tls_next = 1;

static uint32_t h_pthread_key_create(arm_interp_t *ai, void *ud) {
	(void)ud;
	if (g_tls_next >= AI_TLS_MAX)
		return 11; /* EAGAIN */
	uint32_t key = g_tls_next++;
	g_tls_used[key] = 1;
	g_tls_values[key] = 0;
	uint32_t out = arm_interp_arg(ai, 0);
	arm_interp_write(ai, out, &key, 4);
	return 0;
}

static uint32_t h_pthread_getspecific(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t key = arm_interp_arg(ai, 0);
	return key < AI_TLS_MAX && g_tls_used[key] ? g_tls_values[key] : 0;
}

static uint32_t h_pthread_setspecific(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t key = arm_interp_arg(ai, 0);
	if (key < AI_TLS_MAX && g_tls_used[key])
		g_tls_values[key] = arm_interp_arg(ai, 1);
	return 0;
}

/* ---- the fake JVM (the interpreted code sees interpreter-space
 * objects; the driver's host vm never crosses the boundary) ------------ */

#define MAGIC_JNI_GETENV     0
#define MAGIC_JNI_ATTACH     1

static uint32_t h_jni_getenv(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t envpp = arm_interp_arg(ai, 1);
	/* an env table whose slots all point at the generic station */
	uint32_t envtbl = arm_interp_alloc(ai, 232 * 4);
	uint32_t miss = arm_interp_ext_station(ai, "jni_env_generic");
	if (!envtbl || !miss)
		return 0xffffffffu; /* JNI_ERR */
	for (int i = 0; i < 232; i++)
		arm_interp_write(ai, envtbl + (uint32_t)i * 4, &miss, 4);
	arm_interp_write(ai, envpp, &envtbl, 4);
	return 0; /* JNI_OK */
}

static uint32_t h_jni_attach(arm_interp_t *ai, void *ud) {
	(void)ud;
	uint32_t envpp = arm_interp_arg(ai, 1);
	uint32_t envtbl = arm_interp_alloc(ai, 232 * 4);
	uint32_t miss = arm_interp_ext_station(ai, "jni_env_generic");
	if (!envtbl || !miss)
		return 0xffffffffu;
	for (int i = 0; i < 232; i++)
		arm_interp_write(ai, envtbl + (uint32_t)i * 4, &miss, 4);
	arm_interp_write(ai, envpp, &envtbl, 4);
	return 0;
}

static uint32_t h_jni_env_generic(arm_interp_t *ai, void *ud) {
	(void)ud;
	fprintf(stderr, "armbridge: jni env call from pc=%#x lr=%#x\n",
		arm_interp_reg(ai, 15), arm_interp_reg(ai, 14));
	return 0;
}

/* ---- registration ----------------------------------------------------- */

static void register_exts(arm_interp_t *ai) {
	arm_interp_set_ext(ai, "dlopen", h_dlopen, 0);
	arm_interp_set_ext(ai, "dlsym", h_dlsym, 0);
	arm_interp_set_ext(ai, "dlclose", h_dlclose, 0);
	arm_interp_set_ext(ai, "dlerror", h_dlerror, 0);
	arm_interp_set_ext(ai, "malloc", h_malloc, 0);
	arm_interp_set_ext(ai, "getenv", h_getenv, 0);
	arm_interp_set_ext(ai, "readlink", h_readlink, 0);
	arm_interp_set_ext(ai, "access", h_access, 0);
	arm_interp_set_ext(ai, "memalign", h_memalign, 0);
	arm_interp_set_ext(ai, "ceilf", h_ceilf, 0);
	arm_interp_set_ext(ai, "floor", h_floor, 0);
	arm_interp_set_ext(ai, "clock_getres", h_clock_getres, 0);
	arm_interp_set_ext(ai, "clock_gettime", h_clock_gettime, 0);
	arm_interp_set_ext(ai, "calloc", h_calloc, 0);
	arm_interp_set_ext(ai, "free", h_free, 0);
	arm_interp_set_ext(ai, "realloc", h_realloc, 0);
	arm_interp_set_ext(ai, "malloc_usable_size", h_malloc_usable_size, 0);
	arm_interp_set_ext(ai, "memcpy", h_memcpy, 0);
	arm_interp_set_ext(ai, "memmove", h_memmove, 0);
	arm_interp_set_ext(ai, "memset", h_memset, 0);
	arm_interp_set_ext(ai, "memcmp", h_memcmp, 0);
	arm_interp_set_ext(ai, "strlen", h_strlen, 0);
	arm_interp_set_ext(ai, "strcmp", h_strcmp, 0);
	arm_interp_set_ext(ai, "strncmp", h_strncmp, 0);
	arm_interp_set_ext(ai, "strstr", h_strstr, 0);
	arm_interp_set_ext(ai, "strchr", h_strchr, 0);
	arm_interp_set_ext(ai, "strrchr", h_strrchr, 0);
	arm_interp_set_ext(ai, "strcpy", h_strcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memcpy", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memcpy4", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memcpy8", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memmove", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memmove4", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memmove8", h_aeabi_memcpy, 0);
	arm_interp_set_ext(ai, "__aeabi_memset", h_aeabi_memset, 0);
	arm_interp_set_ext(ai, "__aeabi_memset4", h_aeabi_memset, 0);
	arm_interp_set_ext(ai, "__aeabi_memset8", h_aeabi_memset, 0);
	arm_interp_set_ext(ai, "__aeabi_memclr", h_aeabi_memclr, 0);
	arm_interp_set_ext(ai, "__aeabi_memclr4", h_aeabi_memclr, 0);
	arm_interp_set_ext(ai, "__aeabi_memclr8", h_aeabi_memclr, 0);
	arm_interp_set_ext(ai, "abort", h_abort, 0);
	arm_interp_set_ext(ai, "__assert2", h_abort, 0);
	arm_interp_set_ext(ai, "__stack_chk_fail", h_abort, 0);
	arm_interp_set_ext(ai, "__android_log_print", h_log, 0);
	arm_interp_set_ext(ai, "__android_log_write", h_log, 0);
	arm_interp_set_ext(ai, "pthread_mutex_lock", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_mutex_unlock", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_cond_signal", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_cond_broadcast", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_cond_wait", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_cond_destroy", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_self", h_one, 0);
	arm_interp_set_ext(ai, "pthread_once", h_pthread_once, 0);
	arm_interp_set_ext(ai, "dispatch_once", h_dispatch_once, 0);
	arm_interp_set_ext(ai, "pthread_getspecific", h_pthread_getspecific, 0);
	arm_interp_set_ext(ai, "pthread_setspecific", h_pthread_setspecific, 0);
	arm_interp_set_ext(ai, "pthread_key_create", h_pthread_key_create, 0);
	arm_interp_set_ext(ai, "getpid", h_noop, 0);
	arm_interp_set_ext(ai, "gettid", h_noop, 0);
	arm_interp_set_ext(ai, "syscall", h_noop, 0);
	arm_interp_set_ext(ai, "close", h_store_fd, "close");
	arm_interp_set_ext(ai, "read", h_store_fd, "read");
	arm_interp_set_ext(ai, "write", h_store_fd, "write");
	arm_interp_set_ext(ai, "open", h_store_path, "open");
	arm_interp_set_ext(ai, "strlen", h_strlen, 0);
	arm_interp_set_ext(ai, "strdup", h_strdup, 0);
	arm_interp_set_ext(ai, "puts", h_noop1, 0);
	arm_interp_set_ext(ai, "jni_GetEnv", h_jni_getenv, 0);
	arm_interp_set_ext(ai, "jni_AttachCurrentThread", h_jni_attach, 0);
	arm_interp_set_ext(ai, "jni_env_generic", h_jni_env_generic, 0);
	/* the C++ runtime */
	arm_interp_set_ext(ai, "_Znwj", h_op_new, 0);
	arm_interp_set_ext(ai, "_ZnwjSt11align_val_t", h_op_new, 0);
	arm_interp_set_ext(ai, "_Znwm", h_op_new, 0);
	arm_interp_set_ext(ai, "_ZdlPv", h_op_delete, 0);
	arm_interp_set_ext(ai, "_ZdlPvm", h_op_delete, 0);
	arm_interp_set_ext(ai, "_ZdaPv", h_op_delete, 0);
	arm_interp_set_ext(ai, "__cxa_atexit", h_cxa_atexit, 0);
	arm_interp_set_ext(ai, "__cxa_finalize", h_noop, 0);
	arm_interp_set_ext(ai, "__cxa_begin_catch", h_noop, 0);
	arm_interp_set_ext(ai, "__cxa_end_catch", h_noop, 0);
	arm_interp_set_ext(ai, "__cxa_allocate_exception", h_malloc, 0);
	arm_interp_set_ext(ai, "__cxa_throw", h_noop, 0);
	arm_interp_set_ext(ai, "__gxx_personality_v0", h_noop, 0);
	arm_interp_set_ext(ai, "_ZSt9terminatev", h_abort, 0);
	/* the bionic strays the core's PLT reaches */
	arm_interp_set_ext(ai, "__errno", h_errno, 0);
	arm_interp_set_ext(ai, "arc4random", h_arc4random, 0);
	arm_interp_set_ext(ai, "gettimeofday", h_timeofday, 0);
	arm_interp_set_ext(ai, "__system_property_get", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_destroy", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_init", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_rdlock", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_unlock", h_noop, 0);
	arm_interp_set_ext(ai, "pthread_rwlock_wrlock", h_noop, 0);
	arm_interp_set_ext(ai, "chmod", h_store_path, "chmod");
	arm_interp_set_ext(ai, "mkdir", h_store_path, "mkdir");
	arm_interp_set_ext(ai, "fstat", h_store_fd, "fstat");
	arm_interp_set_ext(ai, "ioctl", h_ioctl, 0);
	arm_interp_set_ext(ai, "ftruncate", h_store_fd, "ftruncate");
	arm_interp_set_ext(ai, "lstat", h_store_path, "lstat");
	arm_interp_set_ext(ai, "stat", h_store_path, "stat");
	arm_interp_set_ext(ai, "umask", h_noop, 0);
	arm_interp_set_ext(ai, "strncpy", h_strcpy, 0);
	arm_interp_set_ext(ai, "__gnu_Unwind_Find_exidx", h_noop, 0);
	arm_interp_set_ext(ai, "__cxa_call_unexpected", h_noop, 0);
}

static void adi_ensure(void);

/* the native host driver's .data probe: read a word from the interpreter. */
int armbridge_read_mem(unsigned addr, void *out, size_t len) {
	adi_ensure();
	return arm_interp_read(g_ai, addr, out, len);
}

unsigned armbridge_read32(unsigned addr) {
	adi_ensure();
	uint32_t v = 0;
	arm_interp_read(g_ai, addr, &v, 4);
	return v;
}

int armbridge_core_lookup(const char *name, uint32_t *out) {
	/* the core image is the bias-0 image; its .dynsym is in the
	 * original ELF bytes */
	*out = 0;
	if (!g_ai)
		return -1;
	uint32_t v = arm_interp_img_lookup(g_ai, 0, name);
	if (!v)
		return -1;
	*out = v;
	return 0;
}

/* The fake JavaVM the device-binding libraries' JNI_OnLoad receives. It
 * lives in interpreter space: {functions}, with AttachCurrentThread (slot
 * 4) and GetEnv (slot 6) filled. */
static uint32_t fake_vm_obj(void) {
	uint32_t funcs = arm_interp_alloc(g_ai, 8 * 4);
	uint32_t vmobj = arm_interp_alloc(g_ai, 4);
	uint32_t getenv_addr =
		arm_interp_ext_station(g_ai, "jni_GetEnv");
	uint32_t attach_addr =
		arm_interp_ext_station(g_ai, "jni_AttachCurrentThread");
	arm_interp_write(g_ai, funcs + 4 * 4, &attach_addr, 4);
	arm_interp_write(g_ai, funcs + 6 * 4, &getenv_addr, 4);
	arm_interp_write(g_ai, vmobj, &funcs, 4);
	return vmobj;
}

/* Map one runtime-loaded Apple image from g_extra_dir. Called before the
 * activation pass so that no constructor interrupts a guest call. */
static int extra_map(const char *name) {
	if (extra_lookup(name) >= 0)
		return 0;
	if (!g_extra_dir[0])
		return -1;
	uint32_t bias = 0;
	for (unsigned i = 0; i < sizeof(g_extra_bias) / sizeof(g_extra_bias[0]);
	     i++)
		if (strcmp(g_extra_bias[i].name, name) == 0)
			bias = g_extra_bias[i].bias;
	if (!bias)
		return -1;
	if (strcmp(name, "libCoreFP.so") == 0)
		bias = env_u32("AMP_ARM_BASE_COREFP", bias);
	else if (strcmp(name, "libCoreLSKD.so") == 0)
		bias = env_u32("AMP_ARM_BASE_CORELSKD", bias);
	else if (strcmp(name, "libFPDIFor3P.so") == 0)
		bias = env_u32("AMP_ARM_BASE_FPDI", bias);
	char path[320];
	snprintf(path, sizeof(path), "%s/%s", g_extra_dir, name);
	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "armbridge: %s not found (%s)\n", name, path);
		return -1;
	}
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return -1;
	}
	long n = ftell(f);
	if (n <= 0 || fseek(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return -1;
	}
	unsigned char *buf = malloc((size_t)n);
	if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
		free(buf);
		fclose(f);
		return -1;
	}
	fclose(f);
	if (arm_interp_map_image(g_ai, buf, (size_t)n, bias)) {
		free(buf);
		fprintf(stderr, "armbridge: %s map failed\n", name);
		return -1;
	}
	int img = arm_interp_last_image(g_ai);
	snprintf(g_extra[g_nextra].name, sizeof(g_extra[g_nextra].name), "%s",
		 name);
	g_extra[g_nextra].img = img;
	g_nextra++;
	fprintf(stderr, "armbridge: mapped %s (%ld bytes) at %#x\n", name, n,
		bias);
	return 0;
}

static void extra_jni_onload(int img) {
	uint32_t fn = arm_interp_img_lookup(g_ai, img, "JNI_OnLoad");
	if (!fn)
		return;
	uint32_t vm = fake_vm_obj();
	uint32_t args[2] = {vm, 0};
	int rc = (int)arm_interp_call(g_ai, fn, args, 2, NULL, 0);
	fprintf(stderr, "armbridge: extra image JNI_OnLoad -> %d\n", rc);
}

static void adi_init_once(void) {
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&g_call_lock, &attr);
	pthread_mutexattr_destroy(&attr);
	size_t len = (size_t)(adi_arm_elf_end - adi_arm_elf_data);
	g_ai = arm_interp_create(adi_arm_elf_data, len);
	if (g_ai == NULL) {
		fprintf(stderr, "arminterp: core image parse failed\n");
		abort();
	}
	register_exts(g_ai);
	if (!store_path[0]) {
		const char *base = getenv("AMP_BASE_DIR");
		if (!base || !base[0])
			base = getenv("ANDROID_DATA");
		if (base && base[0] && strlen(base) < sizeof(store_path))
			snprintf(store_path, sizeof(store_path), "%s", base);
	}
	/* map EVERYTHING first (no relocations), then activate in the
	 * dependency order -- the cross-image symbol resolution only
	 * sees the images mapped before the relocation pass, and the
	 * stations freeze there */
	g_ssc_base = env_u32("AMP_ARM_BASE_SSC", AI_SSC_BASE);
	size_t slen = (size_t)(adi_ssc_elf_end - adi_ssc_elf_data);
	if (slen) {
		if (arm_interp_map_image(g_ai, adi_ssc_elf_data, slen,
					 g_ssc_base))
			fprintf(stderr,
				"arminterp: ssc image map failed\n");
	}
	static const struct {
		const unsigned char *data, *end;
		uint32_t bias;
		const char *name;
	} closure[] = {
		{adi_libcxx_data, adi_libcxx_end, 0x20000000, "libc++_shared"},
		{adi_mp_data, adi_mp_end, 0x21000000, "mediaplatform"},
		{adi_cf_data, adi_cf_end, 0x22000000, "CoreFoundation"},
		{adi_log_data, adi_log_end, 0x23000000, "log"},
		{adi_z_data, adi_z_end, 0x24000000, "z"},
	};
	static const char *const closure_env[] = {
		"AMP_ARM_BASE_CXX", "AMP_ARM_BASE_MP", "AMP_ARM_BASE_CF",
		"AMP_ARM_BASE_LOG", "AMP_ARM_BASE_Z",
	};
	for (unsigned ci = 0; ci < sizeof(closure) / sizeof(closure[0]);
	     ci++) {
		size_t clen = (size_t)(closure[ci].end - closure[ci].data);
		if (!clen)
			continue;
		uint32_t cbias = env_u32(closure_env[ci], closure[ci].bias);
		if (arm_interp_map_image(g_ai, closure[ci].data, clen,
					 cbias))
			fprintf(stderr, "arminterp: %s map failed\n",
				closure[ci].name);
	}
	/* the runtime-loaded FairPlay images, when a directory carries them */
	const char *libdir = getenv("AMP_ARM_LIB_DIR");
	if (libdir && libdir[0] && strlen(libdir) < sizeof(g_extra_dir)) {
		snprintf(g_extra_dir, sizeof(g_extra_dir), "%s", libdir);
		for (unsigned ei = 0;
		     ei < sizeof(g_extra_bias) / sizeof(g_extra_bias[0]); ei++)
			extra_map(g_extra_bias[ei].name);
	}
	/* the activation order: the core, the runtime closure, the extra
	 * images, the SSC last (its imports resolve against everything) */
	arm_interp_activate(g_ai, 0);
	for (unsigned ci = 0; ci < sizeof(closure) / sizeof(closure[0]);
	     ci++)
		arm_interp_activate(g_ai, 2 + ci);
	for (int ei = 0; ei < g_nextra; ei++) {
		arm_interp_activate(g_ai, g_extra[ei].img);
		extra_jni_onload(g_extra[ei].img);
	}
	arm_interp_activate(g_ai, 1);
	g_inited = 1;
}

static void adi_ensure(void) {
	pthread_once(&g_init_once, adi_init_once);
}

/* ---- the core's entries (bias 0) --------------------------------------- */

/* The core's entry: 19 words, r0..r3 plus the stack. */
unsigned vdfut768ig(unsigned a1, unsigned a2, unsigned a3, unsigned a4,
		    unsigned a5, unsigned a6, unsigned a7, unsigned a8,
		    unsigned a9, unsigned a10, unsigned a11, unsigned a12,
		    unsigned a13, unsigned a14, unsigned a15, unsigned a16,
		    unsigned a17, unsigned a18, unsigned a19) {
	adi_ensure();
	uint32_t args[4] = {a1, a2, a3, a4};
	uint32_t stk[15] = {a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15,
			    a16, a17, a18, a19};
	ai_lock();
	uint32_t rc = arm_interp_call(g_ai, 0x8a9b0u, args, 4, stk, 15);
	ai_unlock();
	if (getenv("AI_CORE_LOG"))
		fprintf(stderr, "core vdfut(%08x,%08x,%08x,%08x)=%08x\n",
			a1, a2, a3, a4, rc);
	return rc;
}

unsigned cvu8io98wun(unsigned a1) {
	adi_ensure();
	uint32_t args[4] = {a1, 0, 0, 0};
	ai_lock();
	uint32_t rc = arm_interp_call(g_ai, 0x1a20u, args, 1, NULL, 0);
	ai_unlock();
	if (getenv("AI_CORE_LOG"))
		fprintf(stderr, "core cvu8(%08x)=%08x\n", a1, rc);
	return rc;
}

/* JNI_OnLoad(vm, reserved): the ARM original registers the JavaVM
 * pointer into its global registry and returns JNI_VERSION_1_6. The
 * host vm pointer cannot cross: build the interpreter-space twin and
 * pass that. */
int JNI_OnLoad(void *vm, void *reserved) {
	(void)vm;
	adi_ensure();
	/* the fake vm: {functions}; the table slots are 4 bytes on ARM32 */
	uint32_t vmobj = fake_vm_obj();
	uint32_t args[4] = {vmobj, (uint32_t)(uintptr_t)reserved, 0, 0};
	ai_lock();
	uint32_t fn = arm_interp_img_lookup(g_ai, 0, "JNI_OnLoad");
	if (!fn) {
		const char *b = getenv("AMP_ARM_BASE_COREADI");
		uint32_t bias = (b && b[0]) ? (uint32_t)strtoul(b, NULL, 0) : 0;
		fn = bias + 0x63ab0u;
	}
	int rc = (int)arm_interp_call(g_ai, fn, args, 2, NULL, 0);
	ai_unlock();
	return rc;
}

/* ---- the SSC entries (AI_SSC_BASE) -------------------------------------
 * Offsets from the ARM libstoreservicescore.so's dynsym. Each takes the
 * documented shapes from provision.cpp's Adi struct; the string
 * arguments are copied into the interpreter space first. */

#define SSC_LOAD_LIBRARY     0x1399e8u
#define SSC_SET_ANDROID_ID   0x139a44u
#define SSC_SET_PATH         0x138390u
#define SSC_GET_LOGIN_CODE   0x139570u
#define SSC_PROV_START       0x139afcu
#define SSC_PROV_END         0x149d48u
#define SSC_PROV_DESTROY     0x139510u
#define SSC_DISPOSE          0x138fbcu
#define SSC_OTP_REQUEST      0x1383f0u
/* the FairPlay layer's device binding, from the same dynsym: the Android
 * ID setter and the library loader the app calls before any FairPlay
 * request (runtime.cpp's FairPlaySetAndroidID / FairPlayLoadLibraryWithPath) */
#define SSC_FP_SET_ANDROID_ID 0x1712ccu
#define SSC_FP_LOAD_LIBRARY  0x17a7a8u

/* The string arguments ride in the interpreter's stack window (below
 * the call frames, above the guard): the obfuscated dispatch mixes the
 * pointer VALUES into its frame math, and the real process hands stack
 * pointers — a heap pointer shifts the mixed values into a different
 * class. A static bump in [0x0fff0000, 0x0fff0000 + 0xe000) keeps them
 * clear of the call frames that grow down from 0x0ffff000. */
#define SSC_STR_BASE 0x0fff0000u
#define SSC_STR_SIZE 0x0000e000u

static uint32_t g_str_top = SSC_STR_BASE;

static uint32_t ssc_str_in(arm_interp_t *ai, const char *s) {
	uint32_t len = (uint32_t)strlen(s) + 1;
	if (getenv("AI_STR_HEAP")) {
		uint32_t p = arm_interp_alloc(ai, len);
		if (p) {
			arm_interp_write(ai, p, s, len);
			return p;
		}
	}
	if (g_str_top + len > SSC_STR_BASE + SSC_STR_SIZE)
		g_str_top = SSC_STR_BASE; /* wrap for the next run */
	uint32_t p = g_str_top;
	g_str_top = (p + len + 15u) & ~15u;
	arm_interp_write(ai, p, s, len);
	return p;
}

static int ssc_call(uint32_t entry, const uint32_t *args, int nargs,
		    const uint32_t *stk, int nstk) {
	adi_ensure();
	ai_lock();
	int rc = (int)arm_interp_call(g_ai, g_ssc_base + entry, args, nargs,
				      stk, nstk);
	ai_unlock();
	return rc;
}


int ssc_load_library(const char *path) {
	adi_ensure();
	uint32_t p = ssc_str_in(g_ai, path ? path : "");
	uint32_t args[4] = {p, 0, 0, 0};
	return ssc_call(SSC_LOAD_LIBRARY, args, 1, NULL, 0);
}

int ssc_set_android_id(const char *id, unsigned len) {
	adi_ensure();
	uint32_t p = ssc_str_in(g_ai, id ? id : "");
	uint32_t args[4] = {p, len, 0, 0};
	return ssc_call(SSC_SET_ANDROID_ID, args, 2, NULL, 0);
}

int ssc_set_provisioning_path(const char *path) {
	if (!path || !*path || strlen(path) >= sizeof(store_path)) return -1;
	size_t n = strlen(path);
	while (n && path[n - 1] == '/') --n;
	if (!n) return -1;
	for (unsigned i = 0; i < 16; ++i) {
		if (store_fd[i]) close(store_fd[i] - 1);
		store_fd[i] = 0;
	}
	if (store_dir >= 0) close(store_dir);
	store_dir = -1;
	memcpy(store_path, path, n);
	store_path[n] = 0;
	adi_ensure();
	uint32_t p = ssc_str_in(g_ai, path ? path : "");
	uint32_t args[4] = {p, 0, 0, 0};
	return ssc_call(SSC_SET_PATH, args, 1, NULL, 0);
}

int ssc_get_login_code(unsigned long long ds_id) {
	adi_ensure();
	uint32_t args[4] = {(uint32_t)ds_id, (uint32_t)(ds_id >> 32), 0, 0};
	return ssc_call(SSC_GET_LOGIN_CODE, args, 2, NULL, 0);
}

/* Keep guest ownership until the caller disposes the host copy. */
struct ssc_result {
	struct ssc_result *next;
	uint32_t guest;
	unsigned char data[];
};
static struct ssc_result *ssc_results;

static uint32_t ssc_input(const unsigned char *in, unsigned len) {
	if (!in || !len || len > AI_HEAP_SIZE)
		return 0;
	uint32_t p = arm_interp_alloc(g_ai, len);
	return p && !arm_interp_write(g_ai, p, in, len) ? p : 0;
}

int ssc_provisioning_start(unsigned long long ctx, unsigned char *in,
			   unsigned in_len, unsigned char **out,
			   unsigned *out_len, unsigned *type) {
	if (!out || !out_len || !type)
		return -1;
	*out = NULL;
	*out_len = *type = 0;
	adi_ensure();
	uint32_t inp = ssc_input(in, in_len);
	if (!inp) return -1;
	uint32_t values[3] = {0};
	uint32_t op = arm_interp_alloc(g_ai, sizeof(values));
	if (!op || arm_interp_write(g_ai, op, values, sizeof(values))) return -1;
	uint32_t args[4] = {(uint32_t)ctx, (uint32_t)(ctx >> 32), inp,
			    in_len};
	uint32_t stk[] = {op, op + 4, op + 8};
	int rc = ssc_call(SSC_PROV_START, args, 4, stk, 3);
	if (rc) return rc;
	if (arm_interp_read(g_ai, op, values, sizeof(values))) return -1;
	uint32_t p = values[0], len = values[1];
	struct ssc_result *result = NULL;
	if (p && len && len <= AI_HEAP_SIZE)
		result = malloc(sizeof(*result) + len);
	if (!result || arm_interp_read(g_ai, p, result->data, len)) {
		free(result);
		if (p) ssc_call(SSC_DISPOSE, &p, 1, NULL, 0);
		uint32_t destroy[] = {values[2], 0};
		ssc_call(SSC_PROV_DESTROY, destroy, 2, NULL, 0);
		return -1;
	}
	result->guest = p;
	result->next = ssc_results;
	ssc_results = result;
	*out = result->data;
	*out_len = len;
	*type = values[2];
	return 0;
}

/* Copies a guest-owned byte buffer into host memory and remembers the guest
 * pointer so the caller's dispose releases both. */
static int ssc_take_result(uint32_t guest, unsigned len, unsigned char **out) {
	*out = NULL;
	if (!guest || !len || len > AI_HEAP_SIZE)
		return -1;
	struct ssc_result *result = malloc(sizeof(*result) + len);
	if (!result || arm_interp_read(g_ai, guest, result->data, len)) {
		free(result);
		if (guest) ssc_call(SSC_DISPOSE, &guest, 1, NULL, 0);
		return -1;
	}
	result->guest = guest;
	result->next = ssc_results;
	ssc_results = result;
	*out = result->data;
	return 0;
}

/* ADIOTPRequest: (u64 context, mid**, mid_len*, otp**, otp_len*). */
int ssc_otp_request(unsigned long long ctx, unsigned char **mid,
		    unsigned *mid_len, unsigned char **otp, unsigned *otp_len) {
	if (!mid || !mid_len || !otp || !otp_len)
		return -1;
	*mid = NULL;
	*mid_len = 0;
	*otp = NULL;
	*otp_len = 0;
	adi_ensure();
	uint32_t values[4] = {0};
	uint32_t p = arm_interp_alloc(g_ai, sizeof(values));
	if (!p || arm_interp_write(g_ai, p, values, sizeof(values)))
		return -1;
	uint32_t args[4] = {(uint32_t)ctx, (uint32_t)(ctx >> 32), p, p + 4};
	uint32_t stk[2] = {p + 8, p + 12};
	int rc = ssc_call(SSC_OTP_REQUEST, args, 4, stk, 2);
	if (rc)
		return rc;
	if (arm_interp_read(g_ai, p, values, sizeof(values)))
		return -1;
	if (ssc_take_result(values[0], values[1], mid))
		return -1;
	*mid_len = values[1];
	if (ssc_take_result(values[2], values[3], otp))
		return -1;
	*otp_len = values[3];
	return 0;
}

int ssc_fairplay_set_android_id(const char *id, unsigned len) {
	adi_ensure();
	uint32_t p = ssc_str_in(g_ai, id ? id : "");
	uint32_t args[4] = {p, len, 0, 0};
	return ssc_call(SSC_FP_SET_ANDROID_ID, args, 2, NULL, 0);
}

int ssc_fairplay_load_library(const char *path) {
	adi_ensure();
	uint32_t p = ssc_str_in(g_ai, path ? path : "");
	uint32_t args[4] = {p, 0, 0, 0};
	return ssc_call(SSC_FP_LOAD_LIBRARY, args, 1, NULL, 0);
}

int ssc_provisioning_end(unsigned sess, unsigned char *in, unsigned in_len,
			 unsigned char *tk, unsigned tk_len) {
	adi_ensure();
	uint32_t inp = ssc_input(in, in_len), token = ssc_input(tk, tk_len);
	if (!inp || !token) return -1;
	uint32_t args[4] = {sess, inp, in_len, token};
	return ssc_call(SSC_PROV_END, args, 4, &tk_len, 1);
}

int ssc_provisioning_destroy(unsigned long long session) {
	adi_ensure();
	uint32_t args[] = {(uint32_t)session, (uint32_t)(session >> 32)};
	return ssc_call(SSC_PROV_DESTROY, args, 2, NULL, 0);
}

int ssc_dispose(void *p) {
	struct ssc_result **link = &ssc_results;
	while (*link && (*link)->data != p) link = &(*link)->next;
	if (!*link) return -1;
	struct ssc_result *result = *link;
	*link = result->next;
	int rc = ssc_call(SSC_DISPOSE, &result->guest, 1, NULL, 0);
	free(result);
	return rc;
}
