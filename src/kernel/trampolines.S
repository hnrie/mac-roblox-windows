# Assembly glue between macOS (System V) code and the loader.
    .intel_syntax noprefix
    .text

# Reached from an unresolved-import thunk with r11 = import index.
    .globl missing_common
missing_common:
    push rdi
    push rsi
    push rdx
    push rcx
    push r8
    push r9
    sub rsp, 8
    mov rdi, r11
    lea rsi, [rsp + 8]
    call report_missing_import
    add rsp, 8
    pop r9
    pop r8
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    ret

    .globl syscallentry
syscallentry:
    mov rcx, rsp
    lea rsp, [rsp - 128]
    pushfq
    and rsp, -16
    sub rsp, 0x500
    mov [rsp + 0x20 + 0x78], rax
    mov [rsp + 0x20 + 0x88], rdx
    mov [rsp + 0x20 + 0x90], rbx
    mov [rsp + 0x20 + 0x98], rcx
    mov [rsp + 0x20 + 0xA0], rbp
    mov [rsp + 0x20 + 0xA8], rsi
    mov [rsp + 0x20 + 0xB0], rdi
    mov [rsp + 0x20 + 0xB8], r8
    mov [rsp + 0x20 + 0xC0], r9
    mov [rsp + 0x20 + 0xC8], r10
    mov [rsp + 0x20 + 0xD8], r12
    mov [rsp + 0x20 + 0xE0], r13
    mov [rsp + 0x20 + 0xE8], r14
    mov [rsp + 0x20 + 0xF0], r15
    mov [rsp + 0x20 + 0x80], r11
    lea rax, [r11 - 2]
    mov [rsp + 0x20 + 0xF8], rax
    mov rax, [rcx - 136]
    mov [rsp + 0x20 + 0x44], eax
    mov [rsp + 0x20 + 0xD0], rax
    movaps [rsp + 0x20 + 0x1A0], xmm0
    movaps [rsp + 0x20 + 0x1B0], xmm1
    movaps [rsp + 0x20 + 0x1C0], xmm2
    movaps [rsp + 0x20 + 0x1D0], xmm3
    movaps [rsp + 0x20 + 0x1E0], xmm4
    movaps [rsp + 0x20 + 0x1F0], xmm5
    lea rcx, [rsp + 0x20]
    cld
    call directsyscall
    movaps xmm0, [rsp + 0x20 + 0x1A0]
    movaps xmm1, [rsp + 0x20 + 0x1B0]
    movaps xmm2, [rsp + 0x20 + 0x1C0]
    movaps xmm3, [rsp + 0x20 + 0x1D0]
    movaps xmm4, [rsp + 0x20 + 0x1E0]
    movaps xmm5, [rsp + 0x20 + 0x1F0]
    test eax, eax
    jnz 1f
    mov eax, [rsp + 0x20 + 0x44]
    push rax
    popfq
    mov rax, [rsp + 0x20 + 0x78]
    mov rdx, [rsp + 0x20 + 0x88]
    mov rbx, [rsp + 0x20 + 0x90]
    mov rbp, [rsp + 0x20 + 0xA0]
    mov rsi, [rsp + 0x20 + 0xA8]
    mov rdi, [rsp + 0x20 + 0xB0]
    mov r8,  [rsp + 0x20 + 0xB8]
    mov r9,  [rsp + 0x20 + 0xC0]
    mov r10, [rsp + 0x20 + 0xC8]
    mov r11, [rsp + 0x20 + 0xD0]
    mov r12, [rsp + 0x20 + 0xD8]
    mov r13, [rsp + 0x20 + 0xE0]
    mov r14, [rsp + 0x20 + 0xE8]
    mov r15, [rsp + 0x20 + 0xF0]
    mov rcx, [rsp + 0x20 + 0xF8]
    mov rsp, [rsp + 0x20 + 0x98]
    jmp rcx
1:
    mov rax, [rsp + 0x20 + 0x98]
    sub rax, 8
    mov rcx, [rsp + 0x20 + 0xF8]
    mov [rax], rcx
    mov [rsp + 0x20 + 0x98], rax
    mov eax, [rsp + 0x20 + 0x44]
    push rax
    popfq
    mov rax, [rsp + 0x20 + 0x78]
    mov rcx, [rsp + 0x20 + 0x80]
    mov rdx, [rsp + 0x20 + 0x88]
    mov rbx, [rsp + 0x20 + 0x90]
    mov rbp, [rsp + 0x20 + 0xA0]
    mov rsi, [rsp + 0x20 + 0xA8]
    mov rdi, [rsp + 0x20 + 0xB0]
    mov r8,  [rsp + 0x20 + 0xB8]
    mov r9,  [rsp + 0x20 + 0xC0]
    mov r10, [rsp + 0x20 + 0xC8]
    mov r11, [rsp + 0x20 + 0xD0]
    mov r12, [rsp + 0x20 + 0xD8]
    mov r13, [rsp + 0x20 + 0xE0]
    mov r14, [rsp + 0x20 + 0xE8]
    mov r15, [rsp + 0x20 + 0xF0]
    mov rsp, [rsp + 0x20 + 0x98]
    ret

# void enter_mac(uint64_t regs[8], uint64_t *host_rsp)   (Windows ABI)
# regs: rip rsp rdi rsi rdx rcx r8 r9. Saves the Windows stack pointer for thread exit.
    .globl enter_mac
enter_mac:
    mov [rdx], rsp
    fninit
    mov rax, rcx
    mov r11, [rax]
    mov rdi, [rax + 16]
    mov rsi, [rax + 24]
    mov rdx, [rax + 32]
    mov rcx, [rax + 40]
    mov r8,  [rax + 48]
    mov r9,  [rax + 56]
    mov rsp, [rax + 8]
    xor ebp, ebp
    xor ebx, ebx
    jmp r11
