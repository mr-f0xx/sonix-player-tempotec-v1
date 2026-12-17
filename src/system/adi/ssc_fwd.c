/* The forwarder layer: this .so carries libstoreservicescore.so's public
 * name (the obfuscated ADI entries the app resolves) and forwards every
 * call to the interpreter bridge inside libCoreADI.so, which runs
 * Apple's own ARM bytes for both images. Kept as a separate module so
 * the two library names keep their real identities for the dlopen
 * sequence the core expects. */
#include <stddef.h>

int ssc_load_library(const char *path);
int ssc_set_android_id(const char *id, unsigned len);
int ssc_set_provisioning_path(const char *path);
int ssc_get_login_code(unsigned long long ds_id);
int ssc_provisioning_start(unsigned long long ctx, unsigned char *in,
			   unsigned in_len, unsigned char **out,
			   unsigned *out_len, unsigned *type);
int ssc_provisioning_end(unsigned sess, unsigned char *in, unsigned in_len,
			 unsigned char *tk, unsigned tk_len);
int ssc_provisioning_destroy(unsigned long long session);
int ssc_dispose(void *p);
int ssc_otp_request(unsigned long long ctx, unsigned char **mid,
		    unsigned *mid_len, unsigned char **otp, unsigned *otp_len);

int kq56gsgHG6(const char *path) {
	return ssc_load_library(path);
}

int Sph98paBcz(const char *id, unsigned len) {
	return ssc_set_android_id(id, len);
}

int nf92ngaK92(const char *path) {
	return ssc_set_provisioning_path(path);
}

int aslgmuibau(unsigned long long ds_id) {
	return ssc_get_login_code(ds_id);
}

int rsegvyrt87(unsigned long long ctx, unsigned char *in, unsigned in_len,
	       unsigned char **out, unsigned *out_len, unsigned *type) {
	return ssc_provisioning_start(ctx, in, in_len, out, out_len, type);
}

int uv5t6nhkui(unsigned sess, unsigned char *in, unsigned in_len,
	       unsigned char *tk, unsigned tk_len) {
	return ssc_provisioning_end(sess, in, in_len, tk, tk_len);
}

int fy34trz2st(unsigned long long session) {
	return ssc_provisioning_destroy(session);
}

int jk24uiwqrg(void *p) {
	return ssc_dispose(p);
}

int qi864985u0(unsigned long long ctx, unsigned char **mid, unsigned *mid_len,
	       unsigned char **otp, unsigned *otp_len) {
	return ssc_otp_request(ctx, mid, mid_len, otp, otp_len);
}
