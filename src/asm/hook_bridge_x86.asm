; x86 hook entry and return-address shadow-stack leave bridges.
; Matches CpuContext and LeaveContext layouts in src/expr.h.
.686p
.xmm
.model flat, c

EXTERN DispatchHookEnter:PROC
EXTERN DispatchHookLeave:PROC

.code

PUBLIC TML_HookEnterThunk
TML_HookEnterThunk PROC
    ; Entry from cave stub:
    ;   EAX = HookThunkAbi* ([EAX+0] = HookRuntime*, [EAX+4] = int32_t* inFlight)
    ;   [ESP] = original EAX
    ;   ESP + 4 = original ESP at hook site
    pushfd
    sub esp, 0C0h
    ; Layout:
    ;   [esp + 00h..BFh] = CpuContext (192 bytes)
    ;   [esp + C0h]      = orig EFLAGS
    ;   [esp + C4h]      = orig EAX
    ;   [esp + C8h]      = orig ESP

    mov [esp + 04h], ebx
    mov [esp + 08h], ecx
    mov [esp + 0Ch], edx
    mov [esp + 10h], esi
    mov [esp + 14h], edi
    mov [esp + 18h], ebp
    lea ebx, [esp + 0C8h]
    mov [esp + 1Ch], ebx
    mov ecx, [esp + 0C0h]
    mov [esp + 20h], ecx
    mov ecx, [esp + 0C4h]
    mov [esp + 00h], ecx
    mov dword ptr [esp + 24h], 0
    mov dword ptr [esp + 28h], 0
    mov dword ptr [esp + 2Ch], 0
    mov dword ptr [esp + 30h], 0
    mov dword ptr [esp + 34h], 0

    movups xmmword ptr [esp + 40h], xmm0
    movups xmmword ptr [esp + 50h], xmm1
    movups xmmword ptr [esp + 60h], xmm2
    movups xmmword ptr [esp + 70h], xmm3
    movups xmmword ptr [esp + 80h], xmm4
    movups xmmword ptr [esp + 90h], xmm5
    movups xmmword ptr [esp + 0A0h], xmm6
    movups xmmword ptr [esp + 0B0h], xmm7

    mov esi, [eax + 04h]
    lock inc dword ptr [esi]
    mov ecx, [eax + 00h]
    mov ebx, esp
    push ebx
    push ecx
    call DispatchHookEnter
    add esp, 8
    mov esp, ebx
    lock dec dword ptr [esi]

    mov eax, [esp + 24h]
    mov ebx, [esp + 1Ch]
    mov [ebx - 4], eax

    cmp dword ptr [esp + 28h], 0
    je @F
    fld qword ptr [esp + 30h]
@@:

    movups xmm0, xmmword ptr [esp + 40h]
    movups xmm1, xmmword ptr [esp + 50h]
    movups xmm2, xmmword ptr [esp + 60h]
    movups xmm3, xmmword ptr [esp + 70h]
    movups xmm4, xmmword ptr [esp + 80h]
    movups xmm5, xmmword ptr [esp + 90h]
    movups xmm6, xmmword ptr [esp + 0A0h]
    movups xmm7, xmmword ptr [esp + 0B0h]

    mov eax, [esp + 20h]
    push eax
    popfd

    mov eax, [esp + 00h]
    mov ebx, [esp + 04h]
    mov ecx, [esp + 08h]
    mov edx, [esp + 0Ch]
    mov esi, [esp + 10h]
    mov edi, [esp + 14h]
    mov ebp, [esp + 18h]
    mov esp, [esp + 1Ch]
    jmp dword ptr [esp - 4]
TML_HookEnterThunk ENDP

PUBLIC TML_HookEnterThunkEnd
TML_HookEnterThunkEnd PROC
    ret
TML_HookEnterThunkEnd ENDP

PUBLIC TML_HookLeaveThunk
TML_HookLeaveThunk PROC
    push eax
    sub esp, 68h
    ; [esp + 00h..3Fh] = LeaveContext (64 bytes)
    ; [esp + 40h..5Bh] = fnstenv FPU state (28 bytes)
    ; [esp + 5Ch]      = saved ebx
    ; [esp + 60h]      = fpuWasValid (0/1)
    ; [esp + 68h]      = return jump slot (realRet)
    mov [esp + 00h], eax
    mov [esp + 04h], edx
    mov [esp + 5Ch], ebx
    pushfd
    pop eax
    mov [esp + 08h], eax
    mov dword ptr [esp + 0Ch], 0
    mov dword ptr [esp + 10h], 0
    mov dword ptr [esp + 14h], 0
    mov dword ptr [esp + 18h], 0
    mov dword ptr [esp + 1Ch], 0
    mov dword ptr [esp + 60h], 0
    movups xmmword ptr [esp + 20h], xmm0
    movups xmmword ptr [esp + 30h], xmm1

    ; Safely capture st(0) only if non-empty
    fnstenv [esp + 40h]
    movzx eax, word ptr [esp + 44h] ; FPSW
    shr eax, 11
    and eax, 7
    mov ecx, eax
    add ecx, ecx                    ; bit shift in FPTAG
    movzx edx, word ptr [esp + 48h] ; FPTAG
    shr edx, cl
    and edx, 3
    cmp edx, 3
    je @F
    fst dword ptr [esp + 14h]
    fst qword ptr [esp + 18h]
    mov dword ptr [esp + 60h], 1
@@:
    fldenv [esp + 40h]

    mov ebx, esp
    push ebx
    call DispatchHookLeave
    add esp, 4
    mov esp, ebx

    mov eax, [esp + 0Ch]
    mov [esp + 68h], eax

    ; If on_leave wrote fpu_ret / dret (hasFpuRet != 0), replace st(0)
    cmp dword ptr [esp + 10h], 0
    je DoneFpuLeave
    cmp dword ptr [esp + 60h], 0
    je LoadNewFpu
    fstp st(0)
LoadNewFpu:
    cmp dword ptr [esp + 10h], 2
    je LoadNewFpuD
    fld dword ptr [esp + 14h]
    jmp DoneFpuLeave
LoadNewFpuD:
    fld qword ptr [esp + 18h]
DoneFpuLeave:

    mov eax, [esp + 08h]
    push eax
    popfd

    movups xmm0, xmmword ptr [esp + 20h]
    movups xmm1, xmmword ptr [esp + 30h]
    mov ebx, [esp + 5Ch]
    mov edx, [esp + 04h]
    mov eax, [esp + 00h]
    add esp, 68h
    ret
TML_HookLeaveThunk ENDP

END
