/* the native (host x86) run of the whole bridge pipeline */
#include <stdio.h>
extern int JNI_OnLoad(void *vm, void *reserved);
int main(void) {
	static void *table[8];
	table[6] = (void *)main; /* the fake vm shape */
	static struct { void *functions; } vm = {table};
	int rc = JNI_OnLoad(&vm, 0);
	printf("JNI_OnLoad -> %d\n", rc);
	return 0;
}
