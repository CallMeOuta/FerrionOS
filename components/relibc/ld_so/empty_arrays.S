.section .rodata.relibc_empty_arrays,"a",%progbits
.balign 8
.globl __relibc_empty_array_anchor
.hidden __relibc_empty_array_anchor
.globl __preinit_array_start
.hidden __preinit_array_start
.globl __preinit_array_end
.hidden __preinit_array_end
.globl __init_array_start
.hidden __init_array_start
.globl __init_array_end
.hidden __init_array_end
.globl __fini_array_start
.hidden __fini_array_start
.globl __fini_array_end
.hidden __fini_array_end
__relibc_empty_array_anchor:
__preinit_array_start:
__preinit_array_end:
__init_array_start:
__init_array_end:
__fini_array_start:
__fini_array_end:
.zero 8
