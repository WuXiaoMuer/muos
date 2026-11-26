; ap_boot.s - real-mode startup trampoline for application processors.
;
; The BSP copies this blob to physical 0x8000 and passes a parameter block at
; physical 0x7F00:
;   0x00..0x17  GDT (null, flat code 0x08, flat data 0x10)
;   0x30        GDTR limit (u16)
;   0x32        GDTR base  (u32)
;   0x38        CR3 of the kernel page directory
;   0x3C        stack top (identity-mapped, per-AP)
;   0x40        CPU index (u32)
;   0x44        ap_entry address (higher-half C function)
;
; The CPU enters here in 16-bit real mode because the SIPI vector is 8.
; All absolute addresses go through registers so the object has no 16-bit
; relocations against the kernel image.
BITS 16
section .text
global ap_trampoline_start
global ap_trampoline_end

AP_PARAM equ 0x7F00

ap_trampoline_start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov bx, AP_PARAM
    lgdt [bx + 0x30]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    ; Manual far jump: 66 EA + offset32 + selector. The runtime base is the
    ; copy address (0x8000), not the link address of this section.
    db 0x66, 0xEA
    dd (ap_pm - ap_trampoline_start) + 0x8000
    dw 0x08

BITS 32
ap_pm:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov ebx, AP_PARAM
    mov eax, [ebx + 0x38]
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax
    ; SSE state must mirror the BSP: clear EM/TS, set MP, enable OSFXSR.
    mov eax, cr0
    and eax, 0xFFFFFFF3
    or eax, 0x2
    mov cr0, eax
    mov eax, cr4
    or eax, 0x600
    mov cr4, eax
    mov esp, [ebx + 0x3C]
    push dword [ebx + 0x40]
    mov eax, [ebx + 0x44]
    call eax
    add esp, 4
    cli
ap_hang:
    hlt
    jmp ap_hang
ap_trampoline_end:
