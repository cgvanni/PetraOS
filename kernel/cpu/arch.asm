; arch.asm -- PetraOS low-level x86-64 entry points (ml64, Microsoft x64 ABI).
;
; Exported (kernel.h): stack_call, ctx_switch, user_enter, user_callback, cb_resume,
;                      user_stub_start, user_stub_end, thread_stub_start, thread_stub_end
; Private to cpu.c:    gdt_load, cpu_halt, syscall_entry, trap_stubs (IDT handler table)
; Private to smp.c:    ap_entry64, g_ap_rsp (set by smp.c)
; Imported:            trap_dispatch, bkl_lock, bkl_unlock (cpu.c), ap_main (smp.c),
;                      syscall_dispatch (win32_table.c), sched_set_ktop (sched.c)
;
; GS: in the kernel the GS base is this CPU's Cpu (kernel.h), in ring 3 the
; thread's TEB; SWAPGS exchanges them with MSR KERNEL_GS_BASE. It is executed
; exactly once on every entry from ring 3 (trap stubs: saved CS has RPL 3;
; syscall_entry) and once on every exit to ring 3 (trap_common when returning
; to RPL 3, the SYSRET path, user_enter, user_callback). A trap from ring 0
; (the idle halt, or a fault in kernel code) never swaps. Nothing that can
; fault runs between the swap and the IRETQ/SYSRETQ on the exit paths: their
; frames come from the hardware, from a SYSCALL (canonical RIP) or from
; user_enter/user_callback with a RIP checked by the caller.

OPTION CASEMAP:NONE

SEL_KCODE   EQU 08h
SEL_KDATA   EQU 10h
SEL_UCODE32 EQU 1Bh
SEL_UDATA   EQU 23h
SEL_UCODE   EQU 2Bh
SEL_TSS     EQU 30h
SEL_UFS32   EQU 43h
USER_MAX    EQU 00007FFFFFFF0000h
WOW64_MAX   EQU 7FFF0000h
DMAP_BASE   EQU 0FFFF800000000000h
DLL_PROCESS_ATTACH EQU 1

CPU_KSTACK    EQU 08h          ; Cpu.kstack_top (kernel.h)
CPU_URSP      EQU 10h          ; Cpu.user_rsp
CPU_WOW64_CR3 EQU 0C0h         ; Cpu.wow64_cr3
CPU_KCR3      EQU 0C8h         ; Cpu.kcr3
CPU_DMAP_BASE EQU 0D0h         ; Cpu.dmap_base
CPU_SCRATCH   EQU 0D8h         ; Cpu.scratch

EXTERN trap_dispatch:PROC
EXTERN syscall_dispatch:PROC
EXTERN bkl_lock:PROC
EXTERN bkl_unlock:PROC
EXTERN sched_set_ktop:PROC
EXTERN proc_exit:PROC
EXTERN ap_main:PROC
EXTERN g_kpml4_cr3:QWORD

PUBLIC stack_call, cpu_halt, cpu_mwait, gdt_load, cpu_load_fs, ctx_switch
PUBLIC user_enter, user_enter32, user_callback, user_callback32, cb_resume, save_nv_xmm
PUBLIC syscall_entry, trap_stubs, user_stub_start, user_stub_end, thread_stub_start, thread_stub_end
PUBLIC ap_entry64, g_ap_rsp

.data
g_ap_rsp        dq 0            ; initial stack of the AP being started (smp.c)

.const
zero_args       dq 8 dup (0)    ; stack args 5..12 when the user RSP is not user memory
mxcsr_init      dd 1F80h        ; power-on MXCSR: all SIMD exceptions masked

.code

; void stack_call(void *stack_top /*rcx*/, void (*fn)(void) /*rdx*/)
stack_call PROC
        and     rcx, -16
        mov     rsp, rcx
        sub     rsp, 32                 ; shadow space; RSP%16 == 0 at the call
        call    rdx
@@:     cli
        hlt
        jmp     @B
stack_call ENDP

; void cpu_halt(void) -- sti only takes effect after hlt has started, so no
; interrupt can slip in between and leave us halted with nothing pending.
cpu_halt PROC
        sti
        hlt
        cli
        ret
cpu_halt ENDP

; void cpu_mwait(volatile int *addr /*rcx*/, u32 hint /*edx*/)
; IF=0 on entry. Arms the address monitor on [rcx], re-checks *addr == 0 so
; a store before MONITOR is not missed, then executes MWAIT with ECX=1
; (interrupts break MWAIT even with IF=0) and EAX=hint. Briefly enables IF
; afterwards so any pending interrupt is serviced.
cpu_mwait PROC
        mov     rax, rcx
        mov     r8d, edx
        xor     ecx, ecx
        xor     edx, edx
        db      0Fh, 01h, 0C8h          ; monitor (RAX=addr, ECX=0, EDX=0)
        cmp     dword ptr [rax], 0
        jne     mwait_done
        mov     eax, r8d
        mov     ecx, 1
        db      0Fh, 01h, 0C9h          ; mwait (EAX=hint, ECX=1 IRQ break)
mwait_done:
        sti
        nop
        cli
        ret
cpu_mwait ENDP

; AP startup, 64-bit part: the real-mode trampoline (smp.c) far-jumps here
; with paging on (CR3 = kernel PML4) and its temporary GDT loaded.
ap_entry64 PROC
        mov     rax, cr0                ; after INIT: CD and NW set (caches off)
        and     eax, 9FFFFFFBh          ; CD, NW, EM off
        or      eax, 22h                ; MP, NE
        mov     cr0, rax
        mov     rax, cr4
        or      eax, 600h               ; OSFXSR | OSXMMEXCPT: the C code uses SSE
        mov     cr4, rax
        mov     rsp, g_ap_rsp           ; top of this CPU's idle thread stack, 16-aligned
        xor     ebp, ebp
        sub     rsp, 32                 ; shadow space; RSP%16 == 0 at the call
        call    ap_main                 ; never returns
@@:     cli
        hlt
        jmp     @B
ap_entry64 ENDP

; void gdt_load(const DescPtr *gdtr /*rcx*/) -- IF must be 0.
gdt_load PROC
        lgdt    fword ptr [rcx]
        mov     ax, SEL_KDATA
        mov     ss, ax
        mov     ax, SEL_UDATA           ; DPL3 data in ring 0 is legal (max(CPL,RPL) <= DPL)
        mov     ds, ax                  ; and IRETQ to ring 3 then keeps them
        mov     es, ax
        mov     fs, ax
        mov     gs, ax
        lea     rax, reload_cs
        push    SEL_KCODE               ; 8-byte push
        push    rax
        retfq                           ; pops RIP, then CS (8 bytes each)
reload_cs:
        mov     ax, SEL_TSS
        ltr     ax
        ret
gdt_load ENDP

; void cpu_load_fs(u16 sel /*cx*/)
cpu_load_fs PROC
        mov     fs, cx
        ret
cpu_load_fs ENDP

; ---------------------------------------------------------------- traps
; The CPU (64-bit mode) aligns RSP to 16, then pushes SS, RSP, RFLAGS, CS,
; RIP and, for some vectors, an error code. Each stub makes the frame uniform
; (dummy error code), pushes the vector and jumps to trap_common.

TRAP_STUB MACRO vec
trap_stub_&vec&:
    IFE (vec EQ 8) OR (vec EQ 10) OR (vec EQ 11) OR (vec EQ 12) OR (vec EQ 13) OR (vec EQ 14) OR (vec EQ 17) OR (vec EQ 21) OR (vec EQ 29) OR (vec EQ 30)
        push    0                       ; no CPU error code for this vector
    ENDIF
        push    vec
        jmp     trap_common
ENDM

vec = 0
REPT 256                                ; 0..31 exceptions, 32..47 IRQ 0..15, 48..79 devices, F0..F2 IPIs/timer
        TRAP_STUB %vec
        vec = vec + 1
ENDM

; Stack after the pushes below (TrapFrame, 176 bytes, 16-aligned because the
; CPU aligned before its 5/6 pushes and 22 qwords = 176 = 11*16):
;   +0 r15 +8 r14 +16 r13 +24 r12 +32 r11 +40 r10 +48 r9 +56 r8
;   +64 rbp +72 rdi +80 rsi +88 rdx +96 rcx +104 rbx +112 rax
;   +120 vector +128 error +136 rip +144 cs +152 rflags +160 rsp +168 ss
; Below it: [rsp+0..31] shadow space, [rsp+32..127] xmm0..xmm5.
; On entry [rsp+24] is the saved CS: from ring 3, switch to the kernel GS.
; Note: after mm_init(), IDT entries point to DMAP_BASE + trap_stub_v so traps
; from WoW64 ring 3 (CR3 = wow64_as) execute safely in upper-half memory before
; switching CR3 back to Process.as and jumping to identity trap_common_body.
trap_common:
        cmp     qword ptr [rsp], 2      ; NMI: may arrive during CR3/GS transition
        je      trap_nmi_entry
        test    byte ptr [rsp+24], 3
        jz      tc_from_r0
        swapgs
        push    rax
        mov     rax, gs:[CPU_KCR3]
        test    rax, rax
        jz      tc_r3_norm
        mov     cr3, rax                ; WoW64 ring 3 -> kernel Process.as
tc_r3_norm:
        bt      rsp, 63
        jnc     tc_go_body
        sub     rsp, qword ptr gs:[CPU_DMAP_BASE]
        jmp     tc_go_body
tc_from_r0:
        push    rax
        bt      rsp, 63
        jnc     tc_go_body
        sub     rsp, qword ptr gs:[CPU_DMAP_BASE]
tc_go_body:
        mov     rax, OFFSET trap_common_body
        jmp     rax

; NMI handler: runs on IST1 (DMAP_BASE + nmi_top) without trusting GS or CR3.
trap_nmi_entry:
        push    rax
        push    rbx
        push    rcx
        push    rdx
        push    rsi
        push    rdi
        push    rbp
        push    r8
        push    r9
        push    r10
        push    r11
        push    r12
        push    r13
        push    r14
        push    r15
        mov     r12, cr3                ; callee-saved: original CR3
        mov     rax, [g_kpml4_cr3]      ; RIP-relative (valid at DMAP_BASE)
        test    rax, rax
        jz      @F
        mov     cr3, rax                ; ensure 0..4 GB identity map is present
@@:     mov     rbx, rsp                ; rbx = TrapFrame* (maybe DMAP_BASE + phys)
        mov     r13, 0                  ; r13 = DMAP delta subtracted from rsp
        bt      rbx, 63
        jnc     @F
        mov     r13, DMAP_BASE
        sub     rbx, r13
        mov     rsp, rbx
@@:     mov     rax, OFFSET trap_nmi_body
        jmp     rax
trap_nmi_body:
        cld
        and     rsp, -16
        sub     rsp, 128
        movdqa  [rsp+32], xmm0
        movdqa  [rsp+48], xmm1
        movdqa  [rsp+64], xmm2
        movdqa  [rsp+80], xmm3
        movdqa  [rsp+96], xmm4
        movdqa  [rsp+112], xmm5
        mov     rcx, rbx
        call    trap_dispatch
        movdqa  xmm0, [rsp+32]
        movdqa  xmm1, [rsp+48]
        movdqa  xmm2, [rsp+64]
        movdqa  xmm3, [rsp+80]
        movdqa  xmm4, [rsp+96]
        movdqa  xmm5, [rsp+112]
        mov     rsp, rbx
        mov     rax, OFFSET trap_nmi_exit
        add     rax, r13
        jmp     rax
trap_nmi_exit:
        add     rsp, r13                ; back to DMAP_BASE + IST1 before restoring CR3
        mov     cr3, r12
        pop     r15
        pop     r14
        pop     r13
        pop     r12
        pop     r11
        pop     r10
        pop     r9
        pop     r8
        pop     rbp
        pop     rdi
        pop     rsi
        pop     rdx
        pop     rcx
        pop     rbx
        pop     rax
        add     rsp, 16
        iretq

trap_common_body:
        push    rbx
        push    rcx
        push    rdx
        push    rsi
        push    rdi
        push    rbp
        push    r8
        push    r9
        push    r10
        push    r11
        push    r12
        push    r13
        push    r14
        push    r15
        mov     rbx, rsp                ; rbx = TrapFrame* (callee-saved: survives the call)
        cld
        and     rsp, -16
        sub     rsp, 128                ; 32 shadow + 6*16 xmm; RSP%16 == 0 at the call
        movdqa  [rsp+32], xmm0
        movdqa  [rsp+48], xmm1
        movdqa  [rsp+64], xmm2
        movdqa  [rsp+80], xmm3
        movdqa  [rsp+96], xmm4
        movdqa  [rsp+112], xmm5
        mov     rcx, rbx
        call    trap_dispatch
        movdqa  xmm0, [rsp+32]
        movdqa  xmm1, [rsp+48]
        movdqa  xmm2, [rsp+64]
        movdqa  xmm3, [rsp+80]
        movdqa  xmm4, [rsp+96]
        movdqa  xmm5, [rsp+112]
        mov     rsp, rbx
        pop     r15
        pop     r14
        pop     r13
        pop     r12
        pop     r11
        pop     r10
        pop     r9
        pop     r8
        pop     rbp
        pop     rdi
        pop     rsi
        pop     rdx
        pop     rcx
        pop     rbx
        pop     rax
        add     rsp, 16                 ; drop vector + error code
        test    byte ptr [rsp+8], 3     ; back to ring 3: user GS again
        jz      @F
        cmp     qword ptr gs:[CPU_WOW64_CR3], 0
        jne     trap_exit_wow64
        swapgs
@@:     iretq

trap_exit_wow64:
        cli                             ; close IRQ window across CR3 switch + swapgs -> iretq
        mov     gs:[CPU_SCRATCH], rax
        mov     ax, SEL_UDATA
        mov     ds, ax
        mov     es, ax
        mov     ax, SEL_UFS32
        mov     fs, ax
        mov     rax, OFFSET trap_iret_wow64
        add     rax, qword ptr gs:[CPU_DMAP_BASE]
        jmp     rax
trap_iret_wow64:
        add     rsp, qword ptr gs:[CPU_DMAP_BASE]
        mov     rax, qword ptr gs:[CPU_WOW64_CR3]
        mov     cr3, rax
        mov     rax, gs:[CPU_SCRATCH]
        swapgs
        iretq

; -------------------------------------------------------------- syscall
; Entry: RCX = user RIP, R11 = user RFLAGS, RSP = user RSP, RAX = number,
; args 1..4 in R10, RDX, R8, R9, args 5..12 at [user RSP + 28h + 8*i].
; IF/DF/TF/AC/NT are already clear (SFMASK); GS is still the user's, so
; nothing touches memory before the SWAPGS. Kernel stack (top T, 16-aligned):
;   T-8 user RSP | T-16 user RIP | T-24 user RFLAGS | T-32 nr, then result
;   T-128 .. T-33 args[0..11]  | T-160 .. T-129 shadow space   (RSP = T-160)
; i.e. [rsp+152] RSP, [rsp+144] RIP, [rsp+136] RFLAGS, [rsp+128] nr, [rsp+32] args.
; The BKL is taken before the user stack is read (a fault there is the
; process's, handled under the lock) and dropped after syscall_dispatch.
syscall_entry PROC
        swapgs
        cmp     qword ptr gs:[CPU_KCR3], 0
        jne     syscall_wow64_reject    ; WoW64 process attempted 64-bit SYSCALL (Heaven's Gate)
        mov     gs:[CPU_URSP], rsp
        mov     rsp, OFFSET syscall_entry_body
        jmp     rsp
syscall_wow64_reject:
        mov     rax, gs:[CPU_KCR3]
        mov     cr3, rax
        mov     rsp, gs:[CPU_KSTACK]
        mov     rax, OFFSET syscall_wow64_kill
        jmp     rax
syscall_wow64_kill::
        sub     rsp, 40
        call    bkl_lock
        mov     ecx, 0C000001Ch         ; STATUS_INVALID_SYSTEM_SERVICE
        call    proc_exit
@@:     cli
        hlt
        jmp     @B
syscall_entry_body:
        mov     rsp, gs:[CPU_KSTACK]
        push    qword ptr gs:[CPU_URSP]
        push    rcx
        push    r11
        sub     rsp, 136
        mov     [rsp+32], r10
        mov     [rsp+40], rdx
        mov     [rsp+48], r8
        mov     [rsp+56], r9
        mov     [rsp+128], rax
        call    bkl_lock                ; RSP%16 == 0 here
        ; Copy args 5..12 from the user stack. If [RSP+28h, RSP+68h) is not
        ; inside [4 GB, USER_MAX) (kernel identity map, kernel half, top of user
        ; space), read zeros instead so ring 3 cannot make us read kernel memory.
        mov     r10, [rsp+152]
        lea     r11, zero_args - 28h
        mov     rcx, r10
        shr     rcx, 32
        cmovz   r10, r11                ; user RSP < 4 GB
        mov     rcx, USER_MAX - 68h
        cmp     r10, rcx
        cmova   r10, r11                ; user RSP + 68h > USER_MAX (incl. kernel half)
        xor     ecx, ecx
@@:     mov     r11, [r10+rcx*8+28h]
        mov     [rsp+rcx*8+64], r11
        inc     ecx
        cmp     ecx, 8
        jb      @B
        mov     rcx, [rsp+128]          ; nr
        lea     rdx, [rsp+32]           ; args
        call    syscall_dispatch        ; RSP%16 == 0 here
        mov     [rsp+128], rax
        call    bkl_unlock
        mov     rax, [rsp+128]
        mov     r11, [rsp+136]
        mov     rcx, [rsp+144]
        mov     rsp, [rsp+152]
        swapgs
        sysretq                         ; CS = STAR[63:48]+16 = 2Bh, SS = +8 = 23h
syscall_entry ENDP

; CSTAR target: on AMD CPUs, SYSCALL from 32-bit compatibility mode vectors here
; (with IF=0 via SFMASK, user RSP, user GS, and possibly CR3 = wow64_as).
; Always reject and terminate the offending user process cleanly.
syscall_compat_reject PROC
        cli
        swapgs
        mov     rax, gs:[CPU_KCR3]
        test    rax, rax
        jz      @F
        mov     cr3, rax
@@:     mov     rsp, gs:[CPU_KSTACK]
        mov     rax, OFFSET syscall_wow64_kill
        jmp     rax
syscall_compat_reject ENDP

; ------------------------------------------------------------ threads
; void ctx_switch(u64 *save_rsp /*rcx*/, u64 new_rsp /*rdx*/)
; The outgoing thread's context is the eight callee-saved registers on its
; own stack; a new thread's stack is built to match (sched.c). The FPU/SSE/AVX
; state is saved and restored by the caller (fpu_save/fpu_restore).
ctx_switch PROC
        push    rbx
        push    rbp
        push    rdi
        push    rsi
        push    r12
        push    r13
        push    r14
        push    r15
        mov     [rcx], rsp
        mov     rsp, rdx
        pop     r15
        pop     r14
        pop     r13
        pop     r12
        pop     rsi
        pop     rdi
        pop     rbp
        pop     rbx
        ret
ctx_switch ENDP

; Push an IRETQ frame for ring 3 (RIP in rcx, RSP in rdx) and clear every
; general register except rcx/rdx/r8/r9, which the caller loads afterwards.
TO_USER MACRO
        push    SEL_UDATA               ; SS
        push    rdx                     ; RSP
        push    202h                    ; RFLAGS: IF | reserved bit 1
        push    SEL_UCODE               ; CS
        push    rcx                     ; RIP
        xor     eax, eax
        xor     ebx, ebx
        xor     esi, esi
        xor     edi, edi
        xor     ebp, ebp
        xor     r10d, r10d
        xor     r11d, r11d
        xor     r12d, r12d
        xor     r13d, r13d
        xor     r14d, r14d
        xor     r15d, r15d
ENDM

; void user_enter(u64 rip /*rcx*/, u64 rsp /*rdx*/, u64 rcx_arg /*r8*/) -- no return.
; Drops the BKL (held by every thread in the kernel) on its way to ring 3.
user_enter PROC
        mov     rax, rcx                ; RIP and RSP must be canonical low-half user addresses
        shr     rax, 47
        jnz     ue_bad
        mov     rax, rdx
        shr     rax, 47
        jnz     ue_bad
        mov     rbx, rcx                ; the caller's context is abandoned:
        mov     rsi, rdx                ; callee-saved registers are free
        mov     rdi, r8
        sub     rsp, 40                 ; RSP%16 == 0 at the call
        call    bkl_unlock
        fninit                          ; x87 control word 37F, as in a new thread's save area
        ldmxcsr mxcsr_init              ; MXCSR 1F80, likewise
        mov     rcx, rbx
        mov     rdx, rsi
        mov     r8, rdi
        TO_USER
        mov     rcx, r8
        xor     edx, edx
        xor     r8d, r8d
        xor     r9d, r9d
        swapgs
        iretq
ue_bad:
        sub     rsp, 40                 ; RSP%16 == 0 at the call; BKL still held
        mov     ecx, 0C0000005h         ; STATUS_ACCESS_VIOLATION
        call    proc_exit               ; never returns
@@:     cli
        hlt
        jmp     @B
user_enter ENDP

; void user_enter32(u32 eip /*ecx*/, u32 esp /*edx*/, u32 ecx_arg /*r8d*/) -- no return.
; Enters 32-bit compatibility mode (CS = SEL_UCODE32, SS/DS/ES = SEL_UDATA, FS = SEL_UFS32)
; with CR3 = gs:[CPU_WOW64_CR3]. Drops BKL and resets FPU.
user_enter32 PROC
        mov     eax, ecx
        cmp     eax, WOW64_MAX
        jae     ue32_bad
        mov     eax, edx
        cmp     eax, WOW64_MAX
        jae     ue32_bad
        mov     ebx, ecx
        mov     esi, edx
        mov     edi, r8d
        sub     rsp, 40
        call    bkl_unlock
        fninit
        ldmxcsr mxcsr_init
        mov     ax, SEL_UDATA
        mov     ds, ax
        mov     es, ax
        mov     ax, SEL_UFS32
        mov     fs, ax
        push    SEL_UDATA               ; SS
        push    rsi                     ; ESP (zero-extended)
        push    202h                    ; RFLAGS: IF | bit 1
        push    SEL_UCODE32             ; CS (32-bit compat)
        push    rbx                     ; EIP (zero-extended)
        mov     ecx, edi                ; ECX = arg
        xor     eax, eax
        xor     ebx, ebx
        xor     edx, edx
        xor     esi, esi
        xor     edi, edi
        xor     ebp, ebp
        xor     r8d, r8d
        xor     r9d, r9d
        xor     r10d, r10d
        xor     r11d, r11d
        xor     r12d, r12d
        xor     r13d, r13d
        xor     r14d, r14d
        xor     r15d, r15d
        mov     rax, OFFSET enter32_iret
        add     rax, qword ptr gs:[CPU_DMAP_BASE]
        jmp     rax
enter32_iret::
        cli                             ; close IRQ window across CR3 switch + swapgs -> iretq
        add     rsp, qword ptr gs:[CPU_DMAP_BASE]
        mov     rax, qword ptr gs:[CPU_WOW64_CR3]
        mov     cr3, rax
        xor     eax, eax
        swapgs
        iretq
ue32_bad:
        sub     rsp, 40
        mov     ecx, 0C0000005h
        call    proc_exit
@@:     cli
        hlt
        jmp     @B
user_enter32 ENDP

; u64 user_callback(u64 fn /*rcx*/, u64 user_rsp /*rdx*/, const u64 *args /*r8*/,
;                   u64 *ctx_slot /*r9*/)
; Call ring-3 code from inside a system call: fn(args[0..3]) runs on the user
; stack (whose top holds the address of the "callback return" thunk) and its
; result comes back through cb_resume(). The kernel context saved here stays
; on the kernel stack meanwhile; sched_set_ktop() makes interrupts and nested
; system calls start below it. The BKL is dropped on the way out to ring 3;
; the system call that ends the callback (SYS_CBRET) takes it again, and
; cb_resume() returns here with it held.
;   [rsp+0 .. rsp+159] xmm6..xmm15, [rsp+160] padding,
;   [rsp+168] r15 r14 r13 r12 rsi rdi rbp rbx, [rsp+232] return address.
; Entry RSP%16 == 8; 8 pushes keep it 8; sub 168 (= 8 mod 16) makes it 0.
user_callback PROC
        mov     rax, rcx                ; RIP and RSP must be canonical low-half user addresses
        shr     rax, 47
        jnz     ucb_bad
        mov     rax, rdx
        shr     rax, 47
        jnz     ucb_bad
        push    rbx
        push    rbp
        push    rdi
        push    rsi
        push    r12
        push    r13
        push    r14
        push    r15
        sub     rsp, 168
        movdqa  [rsp], xmm6
        movdqa  [rsp+16], xmm7
        movdqa  [rsp+32], xmm8
        movdqa  [rsp+48], xmm9
        movdqa  [rsp+64], xmm10
        movdqa  [rsp+80], xmm11
        movdqa  [rsp+96], xmm12
        movdqa  [rsp+112], xmm13
        movdqa  [rsp+128], xmm14
        movdqa  [rsp+144], xmm15
        mov     [r9], rsp
        mov     r12, rcx
        mov     r13, rdx
        mov     r14, r8
        mov     rcx, rsp
        sub     rsp, 32
        call    sched_set_ktop
        call    bkl_unlock
        add     rsp, 32
        mov     rcx, r12
        mov     rdx, r13
        mov     r8, r14
        TO_USER
        mov     rcx, [r8]
        mov     rdx, [r8+8]
        mov     r9, [r8+24]
        mov     r8, [r8+16]
        swapgs
        iretq
ucb_bad:
        xor     eax, eax
        ret
user_callback ENDP

; u64 user_callback32(u32 fn /*ecx*/, u32 user_esp /*edx*/, u64 *ctx_slot /*r8*/)
; Like user_callback(), but enters 32-bit compatibility mode with args + CBRET_THUNK32
; already pushed on the 32-bit user stack at user_esp. Returns via cb_resume().
user_callback32 PROC
        mov     eax, ecx
        cmp     eax, WOW64_MAX
        jae     ucb32_bad
        mov     eax, edx
        cmp     eax, WOW64_MAX
        jae     ucb32_bad
        push    rbx
        push    rbp
        push    rdi
        push    rsi
        push    r12
        push    r13
        push    r14
        push    r15
        sub     rsp, 168
        movdqa  [rsp], xmm6
        movdqa  [rsp+16], xmm7
        movdqa  [rsp+32], xmm8
        movdqa  [rsp+48], xmm9
        movdqa  [rsp+64], xmm10
        movdqa  [rsp+80], xmm11
        movdqa  [rsp+96], xmm12
        movdqa  [rsp+112], xmm13
        movdqa  [rsp+128], xmm14
        movdqa  [rsp+144], xmm15
        mov     [r8], rsp
        mov     r12d, ecx               ; zero-extended 32-bit fn
        mov     r13d, edx               ; zero-extended 32-bit user_esp
        mov     rcx, rsp
        sub     rsp, 32
        call    sched_set_ktop
        call    bkl_unlock
        add     rsp, 32
        mov     ax, SEL_UDATA
        mov     ds, ax
        mov     es, ax
        mov     ax, SEL_UFS32
        mov     fs, ax
        push    SEL_UDATA               ; SS
        push    r13                     ; ESP
        push    202h                    ; RFLAGS
        push    SEL_UCODE32             ; CS
        push    r12                     ; EIP
        xor     eax, eax
        xor     ebx, ebx
        xor     ecx, ecx
        xor     edx, edx
        xor     esi, esi
        xor     edi, edi
        xor     ebp, ebp
        xor     r8d, r8d
        xor     r9d, r9d
        xor     r10d, r10d
        xor     r11d, r11d
        xor     r12d, r12d
        xor     r13d, r13d
        xor     r14d, r14d
        xor     r15d, r15d
        mov     rax, OFFSET enter32_iret
        add     rax, qword ptr gs:[CPU_DMAP_BASE]
        jmp     rax
ucb32_bad:
        xor     eax, eax
        ret
user_callback32 ENDP

; void cb_resume(u64 ctx /*rcx*/, u64 value /*rdx*/) -- makes the
; user_callback() that saved ctx return value. Does not return itself.
cb_resume PROC
        mov     rax, rdx
        mov     rsp, rcx
        movdqa  xmm6, [rsp]
        movdqa  xmm7, [rsp+16]
        movdqa  xmm8, [rsp+32]
        movdqa  xmm9, [rsp+48]
        movdqa  xmm10, [rsp+64]
        movdqa  xmm11, [rsp+80]
        movdqa  xmm12, [rsp+96]
        movdqa  xmm13, [rsp+112]
        movdqa  xmm14, [rsp+128]
        movdqa  xmm15, [rsp+144]
        add     rsp, 168
        pop     r15
        pop     r14
        pop     r13
        pop     r12
        pop     rsi
        pop     rdi
        pop     rbp
        pop     rbx
        ret
cb_resume ENDP

; void save_nv_xmm(void *xmm6_dst /*rcx*/, u32 *mxcsr_dst /*rdx*/)
save_nv_xmm PROC
        movdqu  [rcx+00h], xmm6
        movdqu  [rcx+10h], xmm7
        movdqu  [rcx+20h], xmm8
        movdqu  [rcx+30h], xmm9
        movdqu  [rcx+40h], xmm10
        movdqu  [rcx+50h], xmm11
        movdqu  [rcx+60h], xmm12
        movdqu  [rcx+70h], xmm13
        movdqu  [rcx+80h], xmm14
        movdqu  [rcx+90h], xmm15
        stmxcsr dword ptr [rdx]
        ret
save_nv_xmm ENDP

; ------------------------------------------------- ring-3 startup code
; Copied into user memory and run there: only relative branches and
; register-indirect calls, no absolute addresses. Entered with
; RCX = UserStartup* and RSP%16 == 8. sub 28h makes RSP%16 == 0 at each call,
; with [rsp..rsp+1Fh] as the callee's shadow space. rbx/rsi/rdi are
; callee-saved, so they survive the calls.
user_stub_start LABEL BYTE
        sub     rsp, 28h
        mov     rbx, rcx                ; UserStartup*
        lea     rsi, [rbx+20h]          ; &dll[0]
        mov     rdi, [rbx+18h]          ; ndlls
        jmp     us_test
us_next:
        mov     rax, [rsi]              ; dll[i].entry (0: DLL without entry point)
        test    rax, rax
        jz      us_skip
        mov     rcx, [rsi+8]            ; hinstDLL = dll[i].base
        mov     edx, DLL_PROCESS_ATTACH
        xor     r8d, r8d                ; lpReserved
        call    rax
us_skip:
        add     rsi, 16
        dec     rdi
us_test:
        test    rdi, rdi
        jnz     us_next
        xor     ecx, ecx
        call    qword ptr [rbx]         ; exe_entry()
        mov     ecx, eax
        call    qword ptr [rbx+8]       ; exit_thunk(exit code), never returns
        ud2
user_stub_end LABEL BYTE

; Start of every further thread of a process (copied like user_stub).
; Entered with RCX = the thread's argument and RSP%16 == 8; [rsp+8] holds
; the entry point, [rsp+10h] ExitThread thunk, [rsp+18h] optional TATT_THUNK.
thread_stub_start LABEL BYTE
        sub     rsp, 28h                ; shadow space, RSP%16 == 0 at the calls
        mov     rbx, rcx                ; callee-saved: preserve arg across TLS attach
        mov     rax, [rsp+40h]          ; TATT_THUNK (or 0)
        test    rax, rax
        jz      @F
        call    rax                     ; PE TLS DLL_THREAD_ATTACH callbacks
@@:     mov     rcx, rbx
        call    qword ptr [rsp+30h]     ; entry(arg): a Win32 thread start routine
        mov     ecx, eax
        call    qword ptr [rsp+38h]     ; ExitThread(its result), never returns
        ud2
thread_stub_end LABEL BYTE

; --------------------------------------------------- IDT handler table
STUB_ADDR MACRO vec
        dq      trap_stub_&vec
ENDM

.const
ALIGN 8
trap_stubs LABEL QWORD                 ; [v] = stub of vector v
vec = 0
REPT 256
        STUB_ADDR %vec
        vec = vec + 1
ENDM

END
