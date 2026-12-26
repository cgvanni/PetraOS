; vcruntime_asm.asm -- MASM64 assembly helpers for clean-room vcruntime140.dll:
;   __chkstk, __intrinsic_setjmp, __intrinsic_setjmpex, vcr_longjmp_direct,
;   and C++ EH funclet/destructor/copy-ctor call thunks.

OPTION CASEMAP:NONE

PUBLIC __chkstk
PUBLIC __intrinsic_setjmp
PUBLIC __intrinsic_setjmpex
PUBLIC vcr_longjmp_direct
PUBLIC vcr_call_funclet
PUBLIC vcr_call_dtor
PUBLIC vcr_call_copy_ctor
PUBLIC vcr_call_copy_ctor_vb

.code

; void __chkstk(void)
; MSVC x64 stack probe: RAX = allocation size in bytes.
; Probes every 4096-byte page from RSP down to (RSP - RAX).
; Preserves RAX, RSP, flags, and all registers except R10 and R11.
__chkstk PROC
        sub     rsp, 16
        mov     [rsp], r10
        mov     [rsp+8], r11
        xor     r11, r11
        lea     r10, [rsp+24]                   ; caller's RSP before call __chkstk
        sub     r10, rax                        ; target low RSP
        cmovb   r10, r11                        ; clamp on underflow
        mov     r11, gs:[10h]                   ; TEB.StackLimit
        and     r11, -4096
        cmp     r10, r11
        jae     chkstk_done
        and     r10, -4096
chkstk_loop:
        lea     r11, [r11-4096]
        test    byte ptr [r11], 0               ; probe guard page non-destructively
        cmp     r10, r11
        jb      chkstk_loop
chkstk_done:
        mov     r10, [rsp]
        mov     r11, [rsp+8]
        add     rsp, 16
        ret
__chkstk ENDP

; int __intrinsic_setjmp(VCR_JUMP_BUFFER *jb [rcx], void *frame [rdx])
; int __intrinsic_setjmpex(VCR_JUMP_BUFFER *jb [rcx], void *frame [rdx])
; Saves callee-saved GPRs, caller RSP/RIP, MXCSR, x87 FpCsr, XMM6..XMM15.
; Stores RDX verbatim as jb->Frame. Returns 0.
__intrinsic_setjmp PROC
__intrinsic_setjmpex::
        mov     [rcx+00h], rdx                  ; Frame
        mov     [rcx+08h], rbx                  ; Rbx
        lea     rax, [rsp+8]
        mov     [rcx+10h], rax                  ; caller Rsp
        mov     [rcx+18h], rbp                  ; Rbp
        mov     [rcx+20h], rsi                  ; Rsi
        mov     [rcx+28h], rdi                  ; Rdi
        mov     [rcx+30h], r12                  ; R12
        mov     [rcx+38h], r13                  ; R13
        mov     [rcx+40h], r14                  ; R14
        mov     [rcx+48h], r15                  ; R15
        mov     rax, [rsp]
        mov     [rcx+50h], rax                  ; caller Rip
        stmxcsr dword ptr [rcx+58h]             ; MxCsr
        fnstcw  word ptr  [rcx+5Ch]             ; FpCsr
        mov     word ptr  [rcx+5Eh], 0          ; Spare
        movups  [rcx+60h],  xmm6
        movups  [rcx+70h],  xmm7
        movups  [rcx+80h],  xmm8
        movups  [rcx+90h],  xmm9
        movups  [rcx+0A0h], xmm10
        movups  [rcx+0B0h], xmm11
        movups  [rcx+0C0h], xmm12
        movups  [rcx+0D0h], xmm13
        movups  [rcx+0E0h], xmm14
        movups  [rcx+0F0h], xmm15
        xor     eax, eax
        ret
__intrinsic_setjmp ENDP

; void vcr_longjmp_direct(const VCR_JUMP_BUFFER *jb [rcx], int val [edx])
; Direct register restore when jb->Frame == 0 (no unwind).
vcr_longjmp_direct PROC
        ldmxcsr dword ptr [rcx+58h]
        movzx   eax, word ptr [rcx+5Ch]
        test    eax, eax
        jz      skip_fcw
        fldcw   word ptr [rcx+5Ch]
skip_fcw:
        movups  xmm6,  [rcx+60h]
        movups  xmm7,  [rcx+70h]
        movups  xmm8,  [rcx+80h]
        movups  xmm9,  [rcx+90h]
        movups  xmm10, [rcx+0A0h]
        movups  xmm11, [rcx+0B0h]
        movups  xmm12, [rcx+0C0h]
        movups  xmm13, [rcx+0D0h]
        movups  xmm14, [rcx+0E0h]
        movups  xmm15, [rcx+0F0h]
        mov     rbx, [rcx+08h]
        mov     rbp, [rcx+18h]
        mov     rsi, [rcx+20h]
        mov     rdi, [rcx+28h]
        mov     r12, [rcx+30h]
        mov     r13, [rcx+38h]
        mov     r14, [rcx+40h]
        mov     r15, [rcx+48h]
        mov     eax, edx                        ; return value
        mov     r8,  [rcx+50h]                  ; target Rip
        mov     rsp, [rcx+10h]                  ; target Rsp
        jmp     r8
vcr_longjmp_direct ENDP

; void *vcr_call_funclet(void *funclet [rcx], void *establisher_frame [rdx])
; Calls an MSVC x64 FH3/FH4 unwind or catch funclet.
; Passes establisher_frame in BOTH RCX and RDX (funclets expect it in RDX).
vcr_call_funclet PROC FRAME
        sub     rsp, 40
        .ALLOCSTACK 40
        .ENDPROLOG
        mov     rax, rcx
        mov     rcx, rdx
        call    rax
        add     rsp, 40
        ret
vcr_call_funclet ENDP

; void vcr_call_dtor(void *dtor [rcx], void *obj [rdx])
vcr_call_dtor PROC FRAME
        sub     rsp, 40
        .ALLOCSTACK 40
        .ENDPROLOG
        mov     rax, rcx
        mov     rcx, rdx
        call    rax
        add     rsp, 40
        ret
vcr_call_dtor ENDP

; void vcr_call_copy_ctor(void *ctor [rcx], void *dst [rdx], void *src [r8])
vcr_call_copy_ctor PROC FRAME
        sub     rsp, 40
        .ALLOCSTACK 40
        .ENDPROLOG
        mov     rax, rcx
        mov     rcx, rdx
        mov     rdx, r8
        call    rax
        add     rsp, 40
        ret
vcr_call_copy_ctor ENDP

; void vcr_call_copy_ctor_vb(void *ctor [rcx], void *dst [rdx], void *src [r8], int most_derived [r9d])
vcr_call_copy_ctor_vb PROC FRAME
        sub     rsp, 40
        .ALLOCSTACK 40
        .ENDPROLOG
        mov     rax, rcx
        mov     rcx, rdx
        mov     rdx, r8
        mov     r8d, r9d
        call    rax
        add     rsp, 40
        ret
vcr_call_copy_ctor_vb ENDP

END
