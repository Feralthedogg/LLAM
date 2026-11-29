;
; Copyright 2026 Feralthedogg
; SPDX-License-Identifier: Apache-2.0
; Licensed under the Apache License, Version 2.0 (the "License");
; you may not use this file except in compliance with the License.
; You may obtain a copy of the License at
;
;     https://www.apache.org/licenses/LICENSE-2.0
;
; Unless required by applicable law or agreed to in writing, software
; distributed under the License is distributed on an "AS IS" BASIS,
; WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
; See the License for the specific language governing permissions and
; limitations under the License.
; See LICENSE.
;

OPTION CASEMAP:NONE

EXTERN g_llam_fp_control_context:DWORD
EXTERN g_llam_xsave_mask_lo:DWORD
EXTERN g_llam_xsave_mask_hi:DWORD

PUBLIC llam_windows_async_save_gate
PUBLIC llam_windows_async_gate_spin_begin
PUBLIC llam_windows_async_gate_spin_end
PUBLIC llam_windows_async_restore_scheduler
PUBLIC llam_windows_async_restore_scheduler_end

LLAM_WIN_CTX_SIMD_FLAGS_OFFSET EQU 260
LLAM_WIN_CTX_SIMD_F_SKIP_SAVE EQU 1
LLAM_WIN_CTX_SIMD_F_SKIP_RESTORE EQU 2

.code

; Keep this layout and the injected restore entry aligned with
; windows_async_transition.S and context_x86_64.asm.
llam_windows_async_save_gate:
    mov r8, rdx
    test DWORD PTR [rcx + LLAM_WIN_CTX_SIMD_FLAGS_OFFSET], LLAM_WIN_CTX_SIMD_F_SKIP_SAVE
    jnz gate_saved_simd
    mov r11, QWORD PTR [rcx + 248]
    test r11, r11
    jnz gate_save_xstate
    cmp DWORD PTR [g_llam_fp_control_context], 0
    je gate_saved_fp
    stmxcsr DWORD PTR [rcx + 240]
    fnstcw WORD PTR [rcx + 244]
    jmp gate_saved_fp
gate_save_xstate:
    mov eax, DWORD PTR [g_llam_xsave_mask_lo]
    mov edx, DWORD PTR [g_llam_xsave_mask_hi]
    xsave64 QWORD PTR [r11]
gate_saved_fp:
    movdqa XMMWORD PTR [rcx + 80], xmm6
    movdqa XMMWORD PTR [rcx + 96], xmm7
    movdqa XMMWORD PTR [rcx + 112], xmm8
    movdqa XMMWORD PTR [rcx + 128], xmm9
    movdqa XMMWORD PTR [rcx + 144], xmm10
    movdqa XMMWORD PTR [rcx + 160], xmm11
    movdqa XMMWORD PTR [rcx + 176], xmm12
    movdqa XMMWORD PTR [rcx + 192], xmm13
    movdqa XMMWORD PTR [rcx + 208], xmm14
    movdqa XMMWORD PTR [rcx + 224], xmm15
    mov DWORD PTR [rcx + 256], 1
gate_saved_simd:
    mov QWORD PTR [rcx + 0], rsp
    mov QWORD PTR [rcx + 8], rbx
    mov QWORD PTR [rcx + 16], rbp
    mov QWORD PTR [rcx + 24], rsi
    mov QWORD PTR [rcx + 32], rdi
    mov QWORD PTR [rcx + 40], r12
    mov QWORD PTR [rcx + 48], r13
    mov QWORD PTR [rcx + 56], r14
    mov QWORD PTR [rcx + 64], r15
    ; Aligned atomic phase store publishes the frame under x86 TSO.
    mov DWORD PTR [r8], 4
llam_windows_async_gate_spin_begin:
    pause
    jmp llam_windows_async_gate_spin_begin
llam_windows_async_gate_spin_end:
    ud2

llam_windows_async_restore_scheduler:
    ; Entered with injected RIP. The interrupted task's stack is untouched.
    cld
    mov r10, rcx
    test DWORD PTR [r10 + LLAM_WIN_CTX_SIMD_FLAGS_OFFSET], LLAM_WIN_CTX_SIMD_F_SKIP_RESTORE
    jnz gate_restored_simd
    cmp DWORD PTR [r10 + 256], 0
    jne gate_restore_valid_simd
    cmp DWORD PTR [g_llam_fp_control_context], 0
    je gate_restored_simd
    ldmxcsr DWORD PTR [r10 + 240]
    fldcw WORD PTR [r10 + 244]
    jmp gate_restored_simd
gate_restore_valid_simd:
    mov r11, QWORD PTR [r10 + 248]
    test r11, r11
    jnz gate_restore_xstate
    cmp DWORD PTR [g_llam_fp_control_context], 0
    je gate_restored_fp
    ldmxcsr DWORD PTR [r10 + 240]
    fldcw WORD PTR [r10 + 244]
    jmp gate_restored_fp
gate_restore_xstate:
    mov eax, DWORD PTR [g_llam_xsave_mask_lo]
    mov edx, DWORD PTR [g_llam_xsave_mask_hi]
    xrstor64 QWORD PTR [r11]
gate_restored_fp:
    movdqa xmm6, XMMWORD PTR [r10 + 80]
    movdqa xmm7, XMMWORD PTR [r10 + 96]
    movdqa xmm8, XMMWORD PTR [r10 + 112]
    movdqa xmm9, XMMWORD PTR [r10 + 128]
    movdqa xmm10, XMMWORD PTR [r10 + 144]
    movdqa xmm11, XMMWORD PTR [r10 + 160]
    movdqa xmm12, XMMWORD PTR [r10 + 176]
    movdqa xmm13, XMMWORD PTR [r10 + 192]
    movdqa xmm14, XMMWORD PTR [r10 + 208]
    movdqa xmm15, XMMWORD PTR [r10 + 224]
gate_restored_simd:
    mov rsp, QWORD PTR [r10 + 0]
    mov rbx, QWORD PTR [r10 + 8]
    mov rbp, QWORD PTR [r10 + 16]
    mov rsi, QWORD PTR [r10 + 24]
    mov rdi, QWORD PTR [r10 + 32]
    mov r12, QWORD PTR [r10 + 40]
    mov r13, QWORD PTR [r10 + 48]
    mov r14, QWORD PTR [r10 + 56]
    mov r15, QWORD PTR [r10 + 64]
    ret
llam_windows_async_restore_scheduler_end:

END
