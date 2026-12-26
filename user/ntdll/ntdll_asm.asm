; ntdll_asm.asm -- x64 context capture, restore, and STATUS_UNWIND_CONSOLIDATE
; trampoline for PetraOS user-mode ntdll.dll (ml64, Microsoft x64 ABI).

OPTION CASEMAP:NONE

EXTERN ki_user_exception_dispatch_c:PROC
EXTERN ntdll_fiber_return:PROC
EXTERN ntdll_unwind_collided_handler:PROC

PUBLIC RtlCaptureContext
PUBLIC ntdll_restore_regs
PUBLIC ntdll_consolidate
PUBLIC ntdll_call_unwind_handler
PUBLIC KiUserExceptionDispatcher
PUBLIC ntdll_fiber_switch
PUBLIC ntdll_fiber_entry

.code

; void RtlCaptureContext(PCONTEXT ContextRecord /*rcx*/)
; Captures the caller's register state (RSP = rsp+8, RIP = [rsp]).
RtlCaptureContext PROC
        pushfq
        pop     rax
        mov     dword ptr [rcx+44h], eax        ; EFlags
        mov     word ptr  [rcx+38h], cs         ; SegCs
        mov     word ptr  [rcx+3Ah], ds         ; SegDs
        mov     word ptr  [rcx+3Ch], es         ; SegEs
        mov     word ptr  [rcx+3Eh], fs         ; SegFs
        mov     word ptr  [rcx+40h], gs         ; SegGs
        mov     word ptr  [rcx+42h], ss         ; SegSs
        mov     dword ptr [rcx+30h], 0010000Fh  ; CONTEXT_AMD64 | FULL | SEG
        stmxcsr dword ptr [rcx+34h]             ; MxCsr

        mov     [rcx+78h], rax                  ; Rax (best effort)
        mov     [rcx+80h], rcx                  ; Rcx
        mov     [rcx+88h], rdx                  ; Rdx
        mov     [rcx+90h], rbx                  ; Rbx
        lea     rax, [rsp+8]
        mov     [rcx+98h], rax                  ; caller Rsp
        mov     [rcx+0A0h], rbp                 ; Rbp
        mov     [rcx+0A8h], rsi                 ; Rsi
        mov     [rcx+0B0h], rdi                 ; Rdi
        mov     [rcx+0B8h], r8                  ; R8
        mov     [rcx+0C0h], r9                  ; R9
        mov     [rcx+0C8h], r10                 ; R10
        mov     [rcx+0D0h], r11                 ; R11
        mov     [rcx+0D8h], r12                 ; R12
        mov     [rcx+0E0h], r13                 ; R13
        mov     [rcx+0E8h], r14                 ; R14
        mov     [rcx+0F0h], r15                 ; R15
        mov     rax, [rsp]
        mov     [rcx+0F8h], rax                 ; caller Rip

        movdqu  [rcx+1A0h], xmm0
        movdqu  [rcx+1B0h], xmm1
        movdqu  [rcx+1C0h], xmm2
        movdqu  [rcx+1D0h], xmm3
        movdqu  [rcx+1E0h], xmm4
        movdqu  [rcx+1F0h], xmm5
        movdqu  [rcx+200h], xmm6
        movdqu  [rcx+210h], xmm7
        movdqu  [rcx+220h], xmm8
        movdqu  [rcx+230h], xmm9
        movdqu  [rcx+240h], xmm10
        movdqu  [rcx+250h], xmm11
        movdqu  [rcx+260h], xmm12
        movdqu  [rcx+270h], xmm13
        movdqu  [rcx+280h], xmm14
        movdqu  [rcx+290h], xmm15
        ret
RtlCaptureContext ENDP

; void ntdll_restore_regs(PCONTEXT ContextRecord /*rcx*/) -- does not return.
; Restores GPRs, EFlags, XMM0..15, MxCsr, RSP and jumps to RIP.
ntdll_restore_regs PROC
        ldmxcsr dword ptr [rcx+34h]
        movdqu  xmm0,  [rcx+1A0h]
        movdqu  xmm1,  [rcx+1B0h]
        movdqu  xmm2,  [rcx+1C0h]
        movdqu  xmm3,  [rcx+1D0h]
        movdqu  xmm4,  [rcx+1E0h]
        movdqu  xmm5,  [rcx+1F0h]
        movdqu  xmm6,  [rcx+200h]
        movdqu  xmm7,  [rcx+210h]
        movdqu  xmm8,  [rcx+220h]
        movdqu  xmm9,  [rcx+230h]
        movdqu  xmm10, [rcx+240h]
        movdqu  xmm11, [rcx+250h]
        movdqu  xmm12, [rcx+260h]
        movdqu  xmm13, [rcx+270h]
        movdqu  xmm14, [rcx+280h]
        movdqu  xmm15, [rcx+290h]

        ; Restore user arithmetic/control flags (CF|PF|AF|ZF|SF|TF|DF|OF = 0DD5h)
        ; while preserving IF and other current flags.
        pushfq
        pop     rax
        and     eax, 0FFFFF22Ah
        mov     edx, dword ptr [rcx+44h]        ; ContextRecord->EFlags
        and     edx, 0DD5h
        or      eax, edx

        ; Switch to target RSP, push target RIP then restored RFLAGS.
        ; Subsequent MOVs do not modify RFLAGS; POPFQ + RET finishes at target RSP.
        mov     rsp, [rcx+98h]
        push    qword ptr [rcx+0F8h]            ; [target_rsp - 8]  = target RIP
        push    rax                             ; [target_rsp - 16] = restored RFLAGS

        mov     rax, [rcx+78h]
        mov     rdx, [rcx+88h]
        mov     rbx, [rcx+90h]
        mov     rbp, [rcx+0A0h]
        mov     rsi, [rcx+0A8h]
        mov     rdi, [rcx+0B0h]
        mov     r8,  [rcx+0B8h]
        mov     r9,  [rcx+0C0h]
        mov     r10, [rcx+0C8h]
        mov     r11, [rcx+0D0h]
        mov     r12, [rcx+0D8h]
        mov     r13, [rcx+0E0h]
        mov     r14, [rcx+0E8h]
        mov     r15, [rcx+0F0h]
        mov     rcx, [rcx+80h]                  ; restore RCX last
        popfq                                   ; restores EFlags; RSP = target_rsp - 8
        ret                                     ; pops RIP; RSP == target_rsp!
ntdll_restore_regs ENDP

; Trampoline for STATUS_UNWIND_CONSOLIDATE (0x80000029):
; Runs on the CURRENT stack (below the throwing function's stack where the C++
; exception object still lives!) with a 5-qword MACHINE_FRAME on [rsp]:
;   [rsp+0]  TargetRip
;   [rsp+8]  CS (2Bh)
;   [rsp+16] EFlags (202h)
;   [rsp+24] TargetRsp
;   [rsp+32] SS (23h)
; Proper .pdata (.PUSHFRAME + .ALLOCSTACK 40) ensures a nested C++ throw inside
; the catch block unwinds cleanly through this frame to (TargetRip, TargetRsp).
ntdll_consolidate_tramp PROC FRAME
        .PUSHFRAME
        sub     rsp, 40                         ; 32 shadow + 8 align (RSP%16 == 0)
        .ALLOCSTACK 40
        .ENDPROLOG
        mov     rcx, rdx                        ; arg0 = ExceptionRecord*
        call    r8                              ; cb(ExceptionRecord) -> continuation RIP in RAX
        mov     rsp, [rsp+40+24]                ; consolidate stack up to TargetRsp
        jmp     rax                             ; continue after try/catch!
ntdll_consolidate_tramp ENDP

; void ntdll_consolidate(PCONTEXT ctx /*rcx*/, PEXCEPTION_RECORD rec /*rdx*/, PVOID cb /*r8*/)
ntdll_consolidate PROC
        ldmxcsr dword ptr [rcx+34h]
        movdqu  xmm6,  [rcx+200h]
        movdqu  xmm7,  [rcx+210h]
        movdqu  xmm8,  [rcx+220h]
        movdqu  xmm9,  [rcx+230h]
        movdqu  xmm10, [rcx+240h]
        movdqu  xmm11, [rcx+250h]
        movdqu  xmm12, [rcx+260h]
        movdqu  xmm13, [rcx+270h]
        movdqu  xmm14, [rcx+280h]
        movdqu  xmm15, [rcx+290h]

        mov     rbx, [rcx+90h]
        mov     rbp, [rcx+0A0h]
        mov     rsi, [rcx+0A8h]
        mov     rdi, [rcx+0B0h]
        mov     r12, [rcx+0D8h]
        mov     r13, [rcx+0E0h]
        mov     r14, [rcx+0E8h]
        mov     r15, [rcx+0F0h]

        mov     r10, [rcx+98h]                  ; TargetRsp
        mov     r11, [rcx+0F8h]                 ; TargetRip
        and     rsp, -16                        ; stay on current stack!
        push    23h                             ; SS
        push    r10                             ; TargetRsp
        push    202h                            ; EFlags
        push    2Bh                             ; CS
        push    r11                             ; TargetRip
        jmp     ntdll_consolidate_tramp
ntdll_consolidate ENDP

; Entered directly from the kernel (proc_try_deliver_fault) with:
;   RCX = EXCEPTION_RECORD*, RDX = CONTEXT*
;   [RSP + 0..39] = MACHINE_FRAME { FaultRip, CS, RFlags, FaultRsp, SS }
;   All faulting non-volatile registers intact.
; .PUSHFRAME lets RtlUnwindEx unwind seamlessly back to the faulting frame!
KiUserExceptionDispatcher PROC FRAME
        .PUSHFRAME
        sub     rsp, 40                         ; 32 shadow + 8 align (RSP%16 == 0)
        .ALLOCSTACK 40
        .ENDPROLOG
        call    ki_user_exception_dispatch_c    ; does not return
        ud2
KiUserExceptionDispatcher ENDP

; void ntdll_fiber_switch(PetraFiber *from /*rcx*/, PetraFiber *to /*rdx*/)
; Saves callee-saved GPRs, RSP, RIP, MXCSR, XMM6..15 in `from`, updates TEB
; StackBase/StackLimit/FiberData, restores `to` and resumes at `to->rip`.
ntdll_fiber_switch PROC
        mov     [rcx+20h], rbx
        mov     [rcx+28h], rbp
        mov     [rcx+30h], rdi
        mov     [rcx+38h], rsi
        mov     [rcx+40h], r12
        mov     [rcx+48h], r13
        mov     [rcx+50h], r14
        mov     [rcx+58h], r15
        lea     rax, [rsp+8]
        mov     [rcx+60h], rax
        mov     rax, [rsp]
        mov     [rcx+68h], rax
        stmxcsr dword ptr [rcx+70h]
        movdqu  [rcx+80h],  xmm6
        movdqu  [rcx+90h],  xmm7
        movdqu  [rcx+0A0h], xmm8
        movdqu  [rcx+0B0h], xmm9
        movdqu  [rcx+0C0h], xmm10
        movdqu  [rcx+0D0h], xmm11
        movdqu  [rcx+0E0h], xmm12
        movdqu  [rcx+0F0h], xmm13
        movdqu  [rcx+100h], xmm14
        movdqu  [rcx+110h], xmm15

        mov     rax, [rdx+10h]
        mov     gs:[08h], rax                   ; TEB.StackBase
        mov     rax, [rdx+18h]
        mov     gs:[10h], rax                   ; TEB.StackLimit
        mov     gs:[20h], rdx                   ; TEB.FiberData = to

        ldmxcsr dword ptr [rdx+70h]
        movdqu  xmm6,  [rdx+80h]
        movdqu  xmm7,  [rdx+90h]
        movdqu  xmm8,  [rdx+0A0h]
        movdqu  xmm9,  [rdx+0B0h]
        movdqu  xmm10, [rdx+0C0h]
        movdqu  xmm11, [rdx+0D0h]
        movdqu  xmm12, [rdx+0E0h]
        movdqu  xmm13, [rdx+0F0h]
        movdqu  xmm14, [rdx+100h]
        movdqu  xmm15, [rdx+110h]
        mov     rbx, [rdx+20h]
        mov     rbp, [rdx+28h]
        mov     rdi, [rdx+30h]
        mov     rsi, [rdx+38h]
        mov     r12, [rdx+40h]
        mov     r13, [rdx+48h]
        mov     r14, [rdx+50h]
        mov     r15, [rdx+58h]
        mov     rsp, [rdx+60h]
        jmp     qword ptr [rdx+68h]
ntdll_fiber_switch ENDP

; Entry trampoline for newly created fibers: calls start_fn(data), then ExitThread(0).
ntdll_fiber_entry PROC
        mov     rax, gs:[20h]                   ; current PetraFiber*
        mov     rcx, [rax+00h]                  ; lpParameter = data
        mov     rax, [rax+78h]                  ; lpStartAddress = start_fn
        call    rax
        call    ntdll_fiber_return
        ud2
ntdll_fiber_entry ENDP

; EXCEPTION_DISPOSITION ntdll_call_unwind_handler(
;     PEXCEPTION_RECORD ExceptionRecord [rcx],
;     PVOID EstablisherFrame [rdx],
;     PCONTEXT ContextRecord [r8],
;     PDISPATCHER_CONTEXT DispatcherContext [r9],
;     PEXCEPTION_ROUTINE Handler [rsp+40])
; Stashes DispatcherContext at [EstablisherFrame + 32] so that if a nested unwind
; collides with this active unwind, ntdll_unwind_collided_handler recovers it and
; returns ExceptionCollidedUnwind.
ntdll_call_unwind_handler PROC FRAME:ntdll_unwind_collided_handler
        sub     rsp, 40                         ; 32 shadow + 8 slot for saved DC
        .ALLOCSTACK 40
        .ENDPROLOG
        mov     [rsp+32], r9                    ; stash DispatcherContext* at frame+32
        mov     rax, [rsp+40+40]                ; 5th arg: Handler
        call    rax
        add     rsp, 40
        ret
ntdll_call_unwind_handler ENDP

END
