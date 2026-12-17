	.section .rodata.adi_ssc,"a",@progbits
	.globl adi_ssc_elf_data
	.globl adi_ssc_elf_end
	.hidden adi_ssc_elf_data
	.hidden adi_ssc_elf_end
adi_ssc_elf_data:
	.incbin "/home/ubuntu/aot/ssc/libstoreservicescore.so"
adi_ssc_elf_end:
