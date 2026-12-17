	.section .rodata.adi_closure,"a",@progbits
	.globl adi_libcxx_data
	.globl adi_libcxx_end
	.hidden adi_libcxx_data
	.hidden adi_libcxx_end
adi_libcxx_data:
	.incbin "/home/ubuntu/aot/ssc/libc++_shared.so"
adi_libcxx_end:
	.globl adi_mp_data
	.globl adi_mp_end
	.hidden adi_mp_data
	.hidden adi_mp_end
adi_mp_data:
	.incbin "/home/ubuntu/aot/ssc/libmediaplatform.so"
adi_mp_end:
	.globl adi_cf_data
	.globl adi_cf_end
	.hidden adi_cf_data
	.hidden adi_cf_end
adi_cf_data:
	.incbin "/home/ubuntu/aot/ssc/libCoreFoundation.so"
adi_cf_end:
	.globl adi_log_data
	.globl adi_log_end
	.hidden adi_log_data
	.hidden adi_log_end
adi_log_data:
	.incbin "/home/ubuntu/aot/ssc/liblog.so"
adi_log_end:
	.globl adi_z_data
	.globl adi_z_end
	.hidden adi_z_data
	.hidden adi_z_end
adi_z_data:
	.incbin "/home/ubuntu/aot/ssc/libz.so"
adi_z_end:
