; petra_crt0_asm.asm -- Clean-room stack probe (__chkstk) for PetraOS user programs.

OPTION CASEMAP:NONE

PUBLIC __chkstk

.code

; void __chkstk(void)
; MSVC x64 stack probe: RAX = allocation size in bytes.
; Probes every 4096-byte page from TEB.StackLimit down to (caller RSP - RAX).
; Non-destructive read probe; clobbers only R10/R11.
__chkstk PROC
        sub     rsp, 16
        mov     [rsp], r10
        mov     [rsp+8], r11
        xor     r11, r11
        lea     r10, [rsp+24]                   ; caller's RSP before call __chkstk
        sub     r10, rax                        ; target low RSP
        cmovb   r10, r11                        ; clamp on underflow
        mov     r11, gs:[10h]                   ; TEB.StackLimit
        cmp     r10, r11
        jae     chkstk_done
        and     r10, -4096
        and     r11, -4096
chkstk_loop:
        lea     r11, [r11-4096]
        test    byte ptr [r11], 0               ; non-destructive guard page probe
        cmp     r10, r11
        jb      chkstk_loop
chkstk_done:
        mov     r10, [rsp]
        mov     r11, [rsp+8]
        add     rsp, 16
        ret
__chkstk ENDP

END
