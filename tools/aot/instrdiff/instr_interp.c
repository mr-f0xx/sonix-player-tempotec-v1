#include <stdio.h>
#include <stdlib.h>
#include "arminterp.h"

int main(int argc, char **argv) {
	if (argc < 4) return 2;
	unsigned count = (unsigned)strtoul(argv[2], 0, 0);
	FILE *f = fopen(argv[1], "rb");
	if (!f) return 1;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	unsigned char *elf = malloc((size_t)n);
	if (!elf || fread(elf, 1, (size_t)n, f) != (size_t)n) return 1;
	fclose(f);
	arm_interp_t *ai = arm_interp_create(elf, (size_t)n);
	if (!ai) { fprintf(stderr, "map failed\n"); return 1; }
	arm_interp_activate(ai, 0);
	uint32_t fn = arm_interp_img_lookup(ai, 0, "run_all");
	if (!fn) { fprintf(stderr, "run_all not found\n"); return 1; }
	uint32_t args[1] = {count};
	arm_interp_call(ai, fn, args, 1, NULL, 0);
	if (!arm_interp_read(ai, 0x08010000u, NULL, 0)) { /* no-op */ }
	unsigned char *out = malloc((size_t)count * 128);
	if (!out) return 1;
	if (arm_interp_read(ai, 0x08010000u, out, (size_t)count * 128)) {
		fprintf(stderr, "read out failed\n");
		return 1;
	}
	FILE *o = fopen(argv[3], "wb");
	if (!o) return 1;
	unsigned zero = 0;
	fwrite(&zero, 4, 1, o);
	fwrite(out, 1, (size_t)count * 128, o);
	fclose(o);
	printf("interp done %u\n", count);
	return 0;
}
