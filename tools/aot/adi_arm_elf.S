	.section .rodata.adi_arm,"a",@progbits
	.globl adi_arm_elf_data
	.globl adi_arm_elf_end
	.hidden adi_arm_elf_data
	.hidden adi_arm_elf_end
adi_arm_elf_data:
	.incbin "/home/ubuntu/aot/ssc/libCoreADI.so"
adi_arm_elf_end:
