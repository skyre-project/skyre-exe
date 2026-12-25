; chkstk_sub_1415a7f70.asm -- the x64 stack probe (_alloca_probe / __chkstk) at retail 0x1415a7f70, written out in
; assembler (SkyRE builder glue, GPL-3.0-or-later).
; Input in RAX = bytes about to be allocated below RSP; preserves every register but flags (non-standard convention,
; so it cannot be written in C++, and MSVC x64 has no inline assembler). Touches each 4 KiB page between the current
; stack limit and the new stack pointer, top down, so the guard page is committed in order.
OPTION CASEMAP:NONE
_TEXT SEGMENT
PUBLIC sub_1415a7f70
sub_1415a7f70 PROC
    sub     rsp, 10h
    mov     qword ptr [rsp], r10
    mov     qword ptr [rsp+8], r11
    xor     r11, r11
    lea     r10, [rsp+18h]          ; caller's RSP (above our 10h and the return address)
    sub     r10, rax                ; new stack pointer
    cmovb   r10, r11                ; clamp to 0 on underflow
    mov     r11, qword ptr gs:[10h] ; TEB.StackLimit
    cmp     r10, r11
    jae     done
    and     r10w, 0F000h            ; page-align the target
probe:
    lea     r11, [r11-1000h]
    mov     byte ptr [r11], 0
    cmp     r10, r11
    jne     probe
done:
    mov     r10, qword ptr [rsp]
    mov     r11, qword ptr [rsp+8]
    add     rsp, 10h
    ret
sub_1415a7f70 ENDP
_TEXT ENDS
END
