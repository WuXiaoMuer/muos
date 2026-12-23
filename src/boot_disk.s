; MuOS virtual IDE disk, BIOS boot sector. Relocate to 0600 before
; reading the shared ISO loader and kernel to 7c00. No partition entries.
bits 16
org 0x600
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7c00
    mov si, 0x7c00
    mov di, 0x600
    mov cx, 256
    rep movsw
    jmp 0:relocated

relocated:
    sti
    mov [drive], dl
    mov ah, 0x41
    mov bx, 0x55aa
    int 0x13
    jc failed
    cmp bx, 0xaa55
    jne failed
    test cx, 1
    jz failed

    ; Two initial sectors reach 8000. The remaining 16 KiB transfers
    ; start on aligned boundaries, never crossing a 64 KiB window.
    mov cx, 2
.read:
    cmp cx, [remaining]
    jbe .count
    mov cx, [remaining]
.count:
    mov [packet+2], cx
    mov si, packet
    mov dl, [drive]
    mov ah, 0x42
    push cx
    int 0x13
    pop cx
    jc failed
    cmp cx, [packet+2]
    jne failed
    sub [remaining], cx
    jz .start
    add [packet+8], cx
    shl cx, 5
    add [packet+6], cx
    mov cx, 32
    jmp .read
.start:
    mov dl, [drive]
    jmp 0:0x7c00

failed:
    mov si, message
.loop:
    lodsb
    test al, al
    jz .halt
    mov ah, 0x0e
    mov bx, 7
    int 0x10
    jmp .loop
.halt:
    cli
    hlt
    jmp .halt

align 4
packet:
    db 16, 0
    dw 0
    dw 0, 0x07c0
    dq 8192
drive: db 0
message: db 'MuOS disk read failed. BIOS LBA support required.', 0

times 416-($-$$) db 0
    db 'MuOS-IDE-v1', 0
remaining: dw 0                 ; patched at byte 428 by tools/make_iso.py
times 510-($-$$) db 0
    dw 0xaa55
