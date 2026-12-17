#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

int main(int argc, char **argv) {
	if (argc < 4) return 2;
	unsigned count = (unsigned)strtoul(argv[2], 0, 0);
	void *p = mmap((void *)0x08000000u, 0x00400000u,
		       PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if (p != (void *)0x08000000u) { perror("mmap"); return 1; }
	void *h = dlopen(argv[1], RTLD_NOW);
	if (!h) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
	void (*run)(unsigned) = (void (*)(unsigned))dlsym(h, "run_all");
	if (!run) { fprintf(stderr, "dlsym failed\n"); return 1; }
	run(count);
	FILE *f = fopen(argv[3], "wb");
	if (!f) return 1;
	unsigned base = (unsigned)(unsigned long)run - 0x180u;
	fwrite(&base, 4, 1, f);
	fwrite((void *)0x08010000u, 4, count * 32, f);
	fclose(f);
	printf("arm done %u\n", count);
	return 0;
}
