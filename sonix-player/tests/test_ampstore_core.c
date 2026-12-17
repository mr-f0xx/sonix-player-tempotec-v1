#define AMPSTORE_UNIT_TEST 1
#include "../src/system/streaming/ampstore.c"

#include <assert.h>

static void from_hex(const char *h, uint8_t *out, size_t *out_len) {
	size_t n = strlen(h);
	assert(hex_decode(h, n, out, 1024, out_len));
}
static void to_hex(const uint8_t *in, size_t n, char *out) {
	hex_encode(in, n, out, n * 2 + 1);
}

int main(void) {
	sap_ensure_tables();
	adi_params_init();

	// SAP sign parity vector
	{
		sap_session_t s;
		memset(&s, 0, sizeof(s));
		for (int i = 0; i < 16; i++) {
			s.mac_key[i] = (uint8_t)(i + 1);
		}
		for (int i = 0; i < 448; i++) {
			s.blob[i] = (uint8_t)(i * 7);
		}
		s.blob_len = 448;
		// sign uses random nonce, so only test deterministic SignWithNonce equivalent not exposed;
		// test OAEP vector instead below.
		(void)s;
	}
	{
		uint8_t msg[36], seed[20], oaep[256], dig[32];
		for (int i = 0; i < 36; i++) msg[i] = (uint8_t)i;
		for (int i = 0; i < 20; i++) seed[i] = (uint8_t)i;
		assert(sap_encode_initial_oaep(msg, seed, oaep));
		sha256_ctx sc;
		sha256_init(&sc);
		sha256_update(&sc, oaep, 256);
		sha256_final(&sc, dig);
		char hex[65];
		to_hex(dig, 32, hex);
		assert(strcmp(hex, "4400cab9404347548e920cf6ecaf094e525f4fc9e0be8ff60d4d73e9dcbf1f45") == 0);
	}

	// arithmeticHash vectors
	{
		uint8_t out[32];
		char hex[65];
		arithmetic_hash(NULL, 0, out);
		to_hex(out, 32, hex);
		assert(strcmp(hex, "39c6d81acbf53b6ff64dc92d84ba3a89b7f1f3964ac65dda8d41998e71c05b1c") == 0);
		uint8_t seed[32];
		size_t seed_n;
		from_hex("101316191c1f2225282b2e3134373a3d404346494c4f5255585b5e6164676a6d", seed, &seed_n);
		arithmetic_hash(seed, seed_n, out);
		to_hex(out, 32, hex);
		assert(strcmp(hex, "2aa746edbee390a8543afe5a49f8e6919373c19abecaab83150c1e3ec5398fc6") == 0);
		uint8_t msg56[56];
		for (int i = 0; i < 56; i++) msg56[i] = (uint8_t)(1 + i * 7);
		arithmetic_hash(msg56, 56, out);
		to_hex(out, 32, hex);
		assert(strcmp(hex, "b8f8e82aef4973994274e0db580c3e9a645d27b76a807e84982a50f65a00cce3") == 0);
		uint8_t msg64[64];
		for (int i = 0; i < 64; i++) msg64[i] = (uint8_t)(2 + i * 0x0b);
		arithmetic_hash(msg64, 64, out);
		to_hex(out, 32, hex);
		assert(strcmp(hex, "0195e5ed57a6acece41b6d241547d93453715237d3b373bdaecd67b6e6a20568") == 0);

		uint8_t seed2[32], dk[16], otp[16];
		for (int i = 0; i < 32; i++) seed2[i] = (uint8_t)i;
		for (int i = 0; i < 16; i++) dk[i] = (uint8_t)(16 + i);
		assert(generate_store_otp(seed2, 56666666u, dk, otp));
		to_hex(otp, 16, hex);
		assert(strcmp(hex, "a5c371a19e8bacbf69fe0b7699fa8b41") == 0);
	}

	// Store device key vector
	{
		uint8_t sec[272], dec[272], key[16];
		for (int i = 0; i < 272; i++) sec[i] = (uint8_t)(i * 17 + 5);
		decode_store_secondary(sec, dec);
		decode_store_device_key(dec, key);
		char hex[33];
		to_hex(key, 16, hex);
		assert(strcmp(hex, "3cdab46dab6a5f837f851ea5ea2ef4c3") == 0);
	}

	// Hardware digest vector
	{
		uint8_t hw[20], dig[20];
		for (int i = 0; i < 20; i++) hw[i] = (uint8_t)i;
		prov_start_params_t sp;
		parse_prov_start(&sp);
		make_hw_digest(hw, sp.hardware, dig);
		char hex[41];
		to_hex(dig, 20, hex);
		assert(strcmp(hex, "449ecba50794c26b710a5a59f30e417159a2349e") == 0);
	}

	// Store provisioning reference vector
	{
		const char *spim_hex = "00000004000000f03ea2f4301b83567fe95f547db9efbfbe3469df821bcb33a10f792796f813c50e3ad0da465d682a191f8d81ad5a3ee4fdbcf97073bcf887e9bec4bfd976fa01d015b02b4e41be97b059acfbf69e1bf6146215c7259170758868c3178777d0053fbcec8cbbe9ffef573c1d7254126ba4a5eace963902fe1e314ce8c160c0a89aa3ed88603bc04ee00758bff7795d878fb2df56203bf0c9f8fa852a473726695953c4abc7f4b22062087823c5cc3c4cb360032ae54125b6330a2c932da1118a5ce8e2eddb51e60e0ab1851bbfda47c6d035a9597de9cf18e8534fa41e574037ba32af251e870365ca54f7b26af45bb0415c44494e53585d62676c71767b80858a8f00000034000000048f9295989b9ea1a4a7aaadb0b3b6b9bcbfc2c5c8cbced1d4d7dadde0e3e6e9eceff2f5f8fbfe0104070a0d101316191ced9281d8896f603cf15dcb7461b423f2c6070ac5a9838a16aabbcc";
		const char *cpim_hex = "00000004c0c3c6c9cccfd2d5d8dbdee1e4e7eaed00000090162556ff5d7674d8e1d9af045b4f86d7e39b37a9649bbd8508916f4f302781ce1de1c7fa08a3fbb74865dc8d2d7d564f2df374268f7e0c7d194d187d48028814c8d251b6cd677b1aa343e98a90ceff3f0bd689b4e0aa765006560bf33800ccc4c0dc2385007cd99652b43ecb751f561974a9212979e73bc7cdff9cbe7fd227d88f71c92d096c2aca191254e55c631f0d5a9a1d5fd14daed212464968a243857d24f2dc3cb4e493d194bf1d78f81c207600000034000000048f9295989b9ea1a4a7aaadb0b3b6b9bcbfc2c5c8cbced1d4d7dadde0e3e6e9eceff2f5f8fbfe0104070a0d101316191ced9281d8";
		const char *ptm_hex = "00000004b1b6bbc0c5cacfd4d9dee3e8edf2f7fc000001400e447b6ed068030790ee636c7ce50a6784011c52726a6de417e022c4641259fb6fb844fd741c64e37817e5d259589e88ac7b0dd606da826f957e3d3a69329a639f1c7143504ed026d79525b30315498a893e228fb0ace2cba69f531ea2462f46b14d6a5b13e97aea77fe099ac2b51e160b51e62eb5ebcfb17f114589aa6df535f45e4a6fba1eaa580d4d530f08aa6a6ce2e1c110bdb6bed63ed24801b19090a7b576b91e1494459d781138ce233c50bf3d390bd8ff863995b715b1bd1ee4c8dfa89cfed6c4edbb093e36a316e250f00982f90eeff1e04f114a883c87c296d022521ac5deb7c8c318b97819b409a58c56fe95cd100cc5201ed622f13762405cfe4258a4dd3e3a88ebe9235379d37aae68c7b8a3673cccb73fa5a316ce38114a0da49864a2f37a282654229ce2682c845f3ae7e311976d792afda1263f291287afed9281d83ae7b4e259ef8b06e0265b542a2f7d2890a5743e50515253545556";
		const char *selector_hex = "050c001a21282f363d4400525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7be";
		const char *hw_hex = "61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6";
		const char *nonce_hex = "c0c3c6c9cccfd2d5d8dbdee1e4e7eaed";
		const char *trust_hex = "e1e4e7eaedf0f3f6f9fcff0205080b0e";
		const char *body_hex = "30353a3f44494e53585d62676c71767b80858a8f94999ea3a8adb2b7bcc1c6cbd0d5dadfe4e9eef3f8fd02070c11161b20252a2f34393e43484d52575c61666b70757a7f84898e93989da2a7acb1b6bbc0c5cacf";
		uint8_t spim[384], cpim[260], ptm[512], selector[64], hw[20], nonce[16], trust[16], body[84];
		size_t spim_n, cpim_n, ptm_n, sel_n, hw_n, nonce_n, trust_n, body_n;
		from_hex(spim_hex, spim, &spim_n);
		from_hex(cpim_hex, cpim, &cpim_n);
		from_hex(ptm_hex, ptm, &ptm_n);
		from_hex(selector_hex, selector, &sel_n);
		from_hex(hw_hex, hw, &hw_n);
		from_hex(nonce_hex, nonce, &nonce_n);
		from_hex(trust_hex, trust, &trust_n);
		from_hex(body_hex, body, &body_n);
		store_prov_session_t sess;
		assert(new_store_prov_session(spim, spim_n, selector, hw, body + 0, body + 32,
									  body + 52, body + 72, nonce, 1743703500u, &sess));
		char hex[1024];
		to_hex(sess.packet, 260, hex);
		assert(strcmp(hex, cpim_hex) == 0);
		adi_state_t state;
		assert(finish_store_prov_session(&sess, ptm, ptm_n, trust, &state));
		to_hex(state.encrypted_seed, 32, hex);
		assert(strcmp(hex, "f58bdb1dab9aecd327e9ada54111ca77323a3d8a2ce0254e891cf5e0c1a215d7") == 0);
		adi_device_t dev;
		memset(&dev, 0, sizeof(dev));
		snprintf(dev.guid, sizeof(dev.guid), "AABBCCDDEEFF");
		dev.state = state;
		dev.has_state = true;
		uint8_t encoded[60];
		memcpy(encoded, state.profile_data, 60);
		char *mid = b64_encode_alloc(encoded, 60);
		assert(mid && strcmp(mid, "xSAJJadUzk9+/S7R0g0a8KAg2djQ1drf5Onu8/j9AgcMERYbICUqLzQ5PkNITVJXXGFma3B1en+EiY6T") == 0);
		free(mid);
		uint8_t dk[16];
		assert(device_device_key(&dev, dk));
		to_hex(dk, 16, hex);
		assert(strcmp(hex, "a1d9fe8fa1e80a73cc8a4069f30d0d15") == 0);
		uint8_t seed[32];
		assert(device_seed(&dev, seed));
		uint8_t otp[16];
		assert(generate_store_otp(seed, 58123456u, dk, otp));
		to_hex(otp, 16, hex);
		assert(strcmp(hex, "e6b7c8e949a6c07a7c311b21bfad32c4") == 0);
		char amd[128], amdm[256], err[64];
		assert(device_headers(&dev, (int64_t)58123456 * 30, amd, sizeof(amd), amdm, sizeof(amdm), err, sizeof(err)));
		assert(strcmp(amd, "AAAABAAAABDmt8jpSabAenwxGyG/rTLE") == 0);
	}
	puts("ampstore core tests passed");
	return 0;
}
