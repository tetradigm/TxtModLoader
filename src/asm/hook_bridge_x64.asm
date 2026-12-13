; x64 hook entry and return-address shadow-stack leave bridges.
; Matches CpuContext and LeaveContext layouts in src/expr.h.

EXTERN DispatchHookEnter:PROC
EXTERN DispatchHookLeave:PROC

.code

PUBLIC TML_HookEnterThunk
TML_HookEnterThunk PROC
    ; Entry from cave stub:
    ;   RAX = HookThunkAbi* ([RAX+0] = HookRuntime*, [RAX+8] = int32_t* inFlight)
    ;   [RSP] = original RAX
    ;   RSP + 8 = original RSP at hook site
    pushfq
    sub rsp, 190h
    ; Layout:
    ;   [rsp + 00h..18Fh] = CpuContext (400 bytes)
    ;   [rsp + 190h]      = orig RFLAGS
    ;   [rsp + 198h]      = orig RAX
    ;   [rsp + 1A0h]      = orig RSP

    mov [rsp + 08h], rbx
    mov [rsp + 10h], rcx
    mov [rsp + 18h], rdx
    mov [rsp + 20h], rsi
    mov [rsp + 28h], rdi
    mov [rsp + 30h], rbp
    lea rbx, [rsp + 1A0h]
    mov [rsp + 38h], rbx
    mov [rsp + 40h], r8
    mov [rsp + 48h], r9
    mov [rsp + 50h], r10
    mov [rsp + 58h], r11
    mov [rsp + 60h], r12
    mov [rsp + 68h], r13
    mov [rsp + 70h], r14
    mov [rsp + 78h], r15

    mov rcx, [rsp + 190h]
    mov [rsp + 80h], rcx
    mov rcx, [rsp + 198h]
    mov [rsp + 00h], rcx
    mov qword ptr [rsp + 88h], 0

    movups xmmword ptr [rsp + 090h], xmm0
    movups xmmword ptr [rsp + 0A0h], xmm1
    movups xmmword ptr [rsp + 0B0h], xmm2
    movups xmmword ptr [rsp + 0C0h], xmm3
    movups xmmword ptr [rsp + 0D0h], xmm4
    movups xmmword ptr [rsp + 0E0h], xmm5
    movups xmmword ptr [rsp + 0F0h], xmm6
    movups xmmword ptr [rsp + 100h], xmm7
    movups xmmword ptr [rsp + 110h], xmm8
    movups xmmword ptr [rsp + 120h], xmm9
    movups xmmword ptr [rsp + 130h], xmm10
    movups xmmword ptr [rsp + 140h], xmm11
    movups xmmword ptr [rsp + 150h], xmm12
    movups xmmword ptr [rsp + 160h], xmm13
    movups xmmword ptr [rsp + 170h], xmm14
    movups xmmword ptr [rsp + 180h], xmm15

    mov r12, [rax + 08h]
    lock inc dword ptr [r12]
    mov rcx, [rax + 00h]
    mov rdx, rsp
    mov rbx, rsp
    and rsp, -16
    sub rsp, 20h
    call DispatchHookEnter
    mov rsp, rbx
    lock dec dword ptr [r12]

    ; Store jump target at [new_rsp - 8] so all registers can be restored before jumping.
    mov rax, [rsp + 88h]
    mov rbx, [rsp + 38h]
    mov [rbx - 8], rax

    movups xmm0, xmmword ptr [rsp + 090h]
    movups xmm1, xmmword ptr [rsp + 0A0h]
    movups xmm2, xmmword ptr [rsp + 0B0h]
    movups xmm3, xmmword ptr [rsp + 0C0h]
    movups xmm4, xmmword ptr [rsp + 0D0h]
    movups xmm5, xmmword ptr [rsp + 0E0h]
    movups xmm6, xmmword ptr [rsp + 0F0h]
    movups xmm7, xmmword ptr [rsp + 100h]
    movups xmm8, xmmword ptr [rsp + 110h]
    movups xmm9, xmmword ptr [rsp + 120h]
    movups xmm10, xmmword ptr [rsp + 130h]
    movups xmm11, xmmword ptr [rsp + 140h]
    movups xmm12, xmmword ptr [rsp + 150h]
    movups xmm13, xmmword ptr [rsp + 160h]
    movups xmm14, xmmword ptr [rsp + 170h]
    movups xmm15, xmmword ptr [rsp + 180h]

    mov rax, [rsp + 80h]
    push rax
    popfq

    mov rax, [rsp + 00h]
    mov rbx, [rsp + 08h]
    mov rcx, [rsp + 10h]
    mov rdx, [rsp + 18h]
    mov rsi, [rsp + 20h]
    mov rdi, [rsp + 28h]
    mov rbp, [rsp + 30h]
    mov r8,  [rsp + 40h]
    mov r9,  [rsp + 48h]
    mov r10, [rsp + 50h]
    mov r11, [rsp + 58h]
    mov r12, [rsp + 60h]
    mov r13, [rsp + 68h]
    mov r14, [rsp + 70h]
    mov r15, [rsp + 78h]
    mov rsp, [rsp + 38h]
    jmp qword ptr [rsp - 8]
TML_HookEnterThunk ENDP

PUBLIC TML_HookEnterThunkEnd
TML_HookEnterThunkEnd PROC
    ret
TML_HookEnterThunkEnd ENDP

PUBLIC TML_HookLeaveThunk
TML_HookLeaveThunk PROC
    push rax
    sub rsp, 50h
    ; [rsp + 00h..3Fh] = LeaveContext (64 bytes)
    ; [rsp + 40h]      = saved rbx
    ; [rsp + 50h]      = return jump slot (realRet)
    mov [rsp + 00h], rax
    mov [rsp + 08h], rdx
    mov [rsp + 40h], rbx
    pushfq
    pop rax
    mov [rsp + 10h], rax
    mov qword ptr [rsp + 18h], 0
    movups xmmword ptr [rsp + 20h], xmm0
    movups xmmword ptr [rsp + 30h], xmm1

    mov rbx, rsp
    mov rcx, rsp
    and rsp, -16
    sub rsp, 20h
    call DispatchHookLeave
    mov rsp, rbx

    mov rax, [rsp + 18h]
    mov [rsp + 50h], rax

    mov rax, [rsp + 10h]
    push rax
    popfq

    movups xmm0, xmmword ptr [rsp + 20h]
    movups xmm1, xmmword ptr [rsp + 30h]
    mov rbx, [rsp + 40h]
    mov rdx, [rsp + 08h]
    mov rax, [rsp + 00h]
    add rsp, 50h
    ret
TML_HookLeaveThunk ENDP

PUBLIC TML_InvokeX64
TML_InvokeX64 PROC
    ; RCX = fnAddr, RDX = gpArgs (8*u64), R8 = xmmArgs (4*u64), R9 = outRax, [RSP+28h] = outXmm0
    push rbx
    push r12
    push r13
    push r14
    ; Stack pushed 0x20 bytes; outXmm0 is now at [rsp + 48h], RSP is 8 mod 16
    mov r12, rcx
    mov rbx, rdx
    mov rax, r8
    mov r13, r9
    mov r14, [rsp + 48h]

    sub rsp, 48h ; 32B shadow + 32B stack args + 8B alignment

    mov r10, [rbx + 20h]
    mov [rsp + 20h], r10
    mov r10, [rbx + 28h]
    mov [rsp + 28h], r10
    mov r10, [rbx + 30h]
    mov [rsp + 30h], r10
    mov r10, [rbx + 38h]
    mov [rsp + 38h], r10

    movq xmm0, qword ptr [rax + 00h]
    movq xmm1, qword ptr [rax + 08h]
    movq xmm2, qword ptr [rax + 10h]
    movq xmm3, qword ptr [rax + 18h]

    mov rcx, [rbx + 00h]
    mov rdx, [rbx + 08h]
    mov r8,  [rbx + 10h]
    mov r9,  [rbx + 18h]

    call r12

    mov [r13], rax
    movq qword ptr [r14], xmm0

    add rsp, 48h
    pop r14
    pop r13
    pop r12
    pop rbx
    ret
TML_InvokeX64 ENDP

END
