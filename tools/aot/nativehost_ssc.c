// The native (host x86) SSC verification driver: the same 4-value flow the
// ARM reference runs in adi_driver.c, against the interpreter bridge.
//
//   gcc -O1 -g -I src/system/adi tools/aot/nativehost_ssc.c \
//     src/system/adi/armbridge.c src/system/adi/arminterp.c \
//     tools/aot/adi_arm_elf.S tools/aot/adi_ssc_elf.S \
//     tools/aot/adi_closure.S -lpthread -o nativehost_ssc
//
// The reference answers (qemu-arm, real libstoreservicescore):
//   load_library=0 / set_provisioning_path=0 / set_android_id=-45001 /
//   get_login_code=-45061 (0 provisioned, -45061 not provisioned).
//
// On a provisioned tree pass the 16-char Android ID and set
// SSC_PROVISIONED=1 (login 0). SSC_OTP=1 also checks ADIOTPRequest
// against the same machine data: 60-byte mid, 28-byte OTP.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int JNI_OnLoad(void *vm, void *reserved);
extern int ssc_load_library(const char *path);
extern int ssc_set_android_id(const char *id, unsigned len);
extern int ssc_set_provisioning_path(const char *path);
extern int ssc_get_login_code(unsigned long long ds_id);
extern unsigned armbridge_read32(unsigned addr);
extern int ssc_dispose(void *p);
extern int ssc_provisioning_start(unsigned long long, unsigned char *, unsigned,
				  unsigned char **, unsigned *, unsigned *);
extern int ssc_provisioning_end(unsigned, unsigned char *, unsigned,
			       unsigned char *, unsigned);
extern int ssc_otp_request(unsigned long long, unsigned char **, unsigned *,
			   unsigned char **, unsigned *);

static void dump_data(void) {
	/* the reference (real libstoreservicescore under qemu-arm):
	 * data[0x1bd094] = the vtable pointer, data[0x1bd114] = a heap
	 * object pointer the Thumb ctor writes, data[0x1bd120] = 0x6ff. */
	unsigned v094 = armbridge_read32(0x10000000u + 0x1bd094);
	unsigned v114 = armbridge_read32(0x10000000u + 0x1bd114);
	unsigned v120 = armbridge_read32(0x10000000u + 0x1bd120);
	fprintf(stderr, "ours: data[0x1bd094]=%08x data[0x1bd114]=%08x "
			"data[0x1bd120]=%08x\n", v094, v114, v120);
}

int main(int argc, char **argv) {
	const char *libs_dir = argc > 1 ? argv[1] : "/system/lib36";
	const char *base_dir = argc > 2 ? argv[2] : "/tmp/adi-data";
	const char *android_id = argc > 3 ? argv[3] : "test-android-id";

	static void *table[8];
	table[6] = (void *)main;
	static struct { void *functions; } vm = {table};
	int provisioned = getenv("SSC_PROVISIONED") != NULL;
	int rc = JNI_OnLoad(&vm, 0);
	int mismatch = rc != 65542;
	printf("JNI_OnLoad -> %d\n", rc);
	dump_data();

	rc = ssc_load_library(libs_dir);
	mismatch |= rc != 0;
	printf("load_library(%s) = %d\n", libs_dir, rc);
	rc = ssc_set_provisioning_path(base_dir);
	mismatch |= rc != 0;
	printf("set_provisioning_path(%s) = %d\n", base_dir, rc);
	rc = ssc_set_android_id(android_id, (unsigned)strlen(android_id));
	mismatch |= rc != (provisioned ? 0 : -45001);
	printf("set_android_id(%s, %zu) = %d\n", android_id, strlen(android_id), rc);
	int login = ssc_get_login_code((unsigned long long)-2);
	printf("get_login_code(ds_id=-2) = %d (0 provisioned, -45061 not)\n", login);
	if (getenv("SSC_OTP")) {
		unsigned char *mid = NULL, *otp = NULL;
		unsigned mid_len = 0, otp_len = 0;
		int orc = ssc_otp_request((unsigned long long)-2, &mid, &mid_len,
					  &otp, &otp_len);
		printf("otp: rc=%d mid_len=%u otp_len=%u\n", orc, mid_len,
		       otp_len);
		mismatch |= orc != 0 || mid_len != 60 || otp_len != 28;
		if (mid && ssc_dispose(mid) != 0)
			mismatch |= 1;
		if (otp && ssc_dispose(otp) != 0)
			mismatch |= 1;
	}
	/* This harness checks the unprovisioned reference fixture. */
	if (!mismatch && login == -45061 && getenv("SSC_NEGATIVE")) {
		unsigned char invalid[4] = {0}, *out = NULL;
		unsigned len = 0, session = 0;
		int start = ssc_provisioning_start(-2ULL, invalid, sizeof(invalid),
						   &out, &len, &session);
		int end = ssc_provisioning_end(0, invalid, sizeof(invalid),
					       invalid, sizeof(invalid));
		printf("invalid provisioning: start=%d end=%d\n", start, end);
		mismatch |= start != -45032 || end != -45001 || out || len || session;
	}
	return mismatch || login != (provisioned ? 0 : -45061);
}
