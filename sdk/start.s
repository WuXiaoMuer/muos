; SDK entry: MuOS passes the Linux-style stack (argc, argv[], ...).
; main(argc, argv) runs in Ring3; its return value becomes exit code.
; NASM syntax (the kernel build uses the same assembler).

BITS 32
global _start
extern main

section .text
_start:
    mov eax, [esp]            ; argc
    lea ecx, [esp + 4]        ; argv
    push ecx
    push eax
    call main
    add esp, 8
    mov ebx, eax              ; exit code
    mov eax, 1                ; SYS_exit
    int 0x80
.hang:
    jmp .hang
