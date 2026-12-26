.text
.globl hold_registers
.type hold_registers, @function
hold_registers:
    push %r12
    mov %edi, %ecx
    mov $-1, %rax
    mov $-2, %rdx
    mov $-3, %rdi
    mov $-4, %rsi
    mov $-5, %r8
    mov $-6, %r10
    mov $-7, %r12
    mov $-8, %r11
    pushq $0x883
    popfq
1:
    pause
    loop 1b
    pushfq
    pop %rcx
    mov $1, %r9d
    cmp $-1, %rax
    jne 2f
    mov $2, %r9d
    cmp $-2, %rdx
    jne 2f
    mov $3, %r9d
    cmp $-3, %rdi
    jne 2f
    mov $4, %r9d
    cmp $-4, %rsi
    jne 2f
    mov $5, %r9d
    cmp $-5, %r8
    jne 2f
    mov $6, %r9d
    cmp $-6, %r10
    jne 2f
    mov $7, %r9d
    cmp $-7, %r12
    jne 2f
    mov $8, %r9d
    cmp $-8, %r11
    jne 2f
    mov $9, %r9d
    and $0x8c5, %ecx
    cmp $0x881, %ecx
    jne 2f
    xor %r9d, %r9d
2:
    mov %r9d, %eax
    pop %r12
    ret
.size hold_registers, .-hold_registers
.section .note.GNU-stack,"",@progbits
