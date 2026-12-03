/*
 * Copyright 2026 Feralthedogg
 * SPDX-License-Identifier: Apache-2.0
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 * See LICENSE.
 */

#include "async_context_linux_arm64.h"

#if LLAM_PLATFORM_LINUX && LLAM_ARCH_AARCH64 && defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT)
#include "runtime_platform.h"

#include <asm/ptrace.h>
#include <asm/sigcontext.h>
#include <errno.h>
#include <string.h>

enum {
    LLAM_LINUX_ARM64_FPSIMD_MAGIC = 0x46508001U,
    LLAM_LINUX_ARM64_ESR_MAGIC = 0x45535201U,
    LLAM_LINUX_ARM64_SVE_MAGIC = 0x53564501U,
    LLAM_LINUX_ARM64_FPSIMD_BYTES = 528U,
    LLAM_LINUX_ARM64_ESR_BYTES = 16U,
    LLAM_LINUX_ARM64_RECORD_ALIGN = 16U
};

#define LLAM_LINUX_ARM64_NZCV_MASK UINT64_C(0xf0000000)
#define LLAM_LINUX_ARM64_PSTATE_ALLOWED (LLAM_LINUX_ARM64_NZCV_MASK | PSR_SSBS_BIT)

_Static_assert(PSR_SSBS_BIT == 0x1000U, "Linux AArch64 native SSBS bit");

_Static_assert(NSIG == 65, "Linux AArch64 kernel signal set has 64 bits");
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
               "initial Linux AArch64 signal transport requires little endian");
_Static_assert(sizeof(sigset_t) >= sizeof(uint64_t), "kernel mask fits userspace storage");
_Static_assert(offsetof(ucontext_t, uc_sigmask) == 40U &&
               offsetof(ucontext_t, uc_mcontext) == 176U,
               "Linux AArch64 mask reservation plus native alignment padding");
_Static_assert(sizeof(struct fpsimd_context) == 528U &&
               offsetof(struct fpsimd_context, fpsr) == 8U &&
               offsetof(struct fpsimd_context, fpcr) == 12U &&
               offsetof(struct fpsimd_context, vregs) == 16U, "Linux AArch64 FPSIMD ABI");
_Static_assert(sizeof(((ucontext_t *)0)->uc_mcontext.regs) == 31U * sizeof(uint64_t),
               "Linux AArch64 general-register payload");
_Static_assert(sizeof(((ucontext_t *)0)->uc_mcontext.__reserved) == 4096U,
               "Linux AArch64 inline signal records");
_Static_assert(sizeof(struct sve_context) == 16U && SVE_SIG_REGS_OFFSET == 16U &&
               offsetof(struct sve_context, vl) == 8U, "Linux AArch64 SVE ABI");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "assembly gate publication is lock-free");

typedef struct llam_linux_arm64_signal_layout {
    size_t fpsimd_offset;
    size_t sve_offset;
    size_t sve_record_size;
    size_t terminator;
    uint16_t sve_vl;
    uint16_t sve_payload_size;
} llam_linux_arm64_signal_layout_t;

/* The kernel may interrupt a compiler-rt interceptor. Bytewise access in
 * sanitizer builds keeps these frame operations out of libc interceptors. */
static LLAM_NO_FIBER_SANITIZER void llam_arm64_frame_copy(void *dest, const void *source, size_t size) {
#if LLAM_SANITIZER_FIBERS
    volatile unsigned char *out = dest;
    const volatile unsigned char *in = source;
    for (size_t i = 0; i < size; ++i) out[i] = in[i];
#else
    memcpy(dest, source, size);
#endif
}

static LLAM_NO_FIBER_SANITIZER void llam_arm64_frame_zero(void *dest, size_t size) {
#if LLAM_SANITIZER_FIBERS
    volatile unsigned char *out = dest;
    for (size_t i = 0; i < size; ++i) out[i] = 0;
#else
    memset(dest, 0, size);
#endif
}

static LLAM_NO_FIBER_SANITIZER bool llam_linux_arm64_async_address(uint64_t address, uint64_t alignment) {
    /* Initial untagged address profile. No PAC/tagged PC or SP inference. */
    return address != 0U && (address >> 56U) == 0U && (address & (alignment - 1U)) == 0U;
}

static LLAM_NO_FIBER_SANITIZER bool llam_linux_arm64_async_general(uint64_t pc, uint64_t sp, uint64_t pstate) {
    return llam_linux_arm64_async_address(pc, 4U) &&
           llam_linux_arm64_async_address(sp, 16U) &&
           (pstate & ~LLAM_LINUX_ARM64_PSTATE_ALLOWED) == 0U;
}

static LLAM_NO_FIBER_SANITIZER size_t llam_linux_arm64_sve_record_size(size_t payload_size) {
    const size_t align_mask = LLAM_LINUX_ARM64_RECORD_ALIGN - 1U;
    return (SVE_SIG_REGS_OFFSET + payload_size + align_mask) & ~align_mask;
}

static LLAM_NO_FIBER_SANITIZER int llam_linux_arm64_signal_sve(const unsigned char *record, size_t offset,
                                       size_t size, llam_linux_arm64_signal_layout_t *layout) {
    struct sve_context sve;
    llam_arm64_frame_copy(&sve, record, sizeof(sve));
    if (layout->sve_record_size != 0U || !sve_vl_valid(sve.vl) || sve.flags != 0U ||
        sve.__reserved[0] != 0U || sve.__reserved[1] != 0U) return ENOTSUP;

    if (size != sizeof(sve)) {
        size_t payload = SVE_SIG_REGS_SIZE(sve_vq_from_vl(sve.vl));
        if (payload > LLAM_LINUX_ARM64_SVE_PAYLOAD_MAX ||
            size != llam_linux_arm64_sve_record_size(payload)) return ENOTSUP;
        layout->sve_payload_size = (uint16_t)payload;
    }
    layout->sve_record_size = size;
    layout->sve_offset = offset;
    layout->sve_vl = sve.vl;
    return 0;
}

static LLAM_NO_FIBER_SANITIZER int llam_linux_arm64_async_profile(const ucontext_t *frame, llam_linux_arm64_signal_layout_t *layout) {
    if (frame == NULL) return EINVAL;
    if (!llam_linux_arm64_async_general(frame->uc_mcontext.pc, frame->uc_mcontext.sp,
                                       frame->uc_mcontext.pstate)) return ENOTSUP;
    const unsigned char *records = frame->uc_mcontext.__reserved;
    size_t offset = 0U;
    bool esr_seen = false;
    *layout = (llam_linux_arm64_signal_layout_t){.fpsimd_offset = SIZE_MAX};
    while (offset <= sizeof(frame->uc_mcontext.__reserved) - LLAM_LINUX_ARM64_RECORD_ALIGN) {
        uint32_t header[2];
        llam_arm64_frame_copy(header, records + offset, sizeof(header));
        if (header[0] == 0U && header[1] == 0U) {
            layout->terminator = offset;
            return layout->fpsimd_offset == SIZE_MAX ? ENOTSUP : 0;
        }
        if (header[1] < LLAM_LINUX_ARM64_RECORD_ALIGN ||
            (header[1] & (LLAM_LINUX_ARM64_RECORD_ALIGN - 1U)) != 0U ||
            header[1] > sizeof(frame->uc_mcontext.__reserved) - offset) return ENOTSUP;
        if (header[0] == LLAM_LINUX_ARM64_FPSIMD_MAGIC) {
            if (layout->fpsimd_offset != SIZE_MAX || header[1] != LLAM_LINUX_ARM64_FPSIMD_BYTES) return ENOTSUP;
            layout->fpsimd_offset = offset;
        } else if (header[0] == LLAM_LINUX_ARM64_ESR_MAGIC) {
            if (esr_seen || header[1] != LLAM_LINUX_ARM64_ESR_BYTES) return ENOTSUP;
            esr_seen = true; /* Informational; never copied to the fresh frame. */
        } else if (header[0] == LLAM_LINUX_ARM64_SVE_MAGIC) {
            if (llam_linux_arm64_signal_sve(records + offset, offset, header[1], layout) != 0) return ENOTSUP;
        } else {
            /* Includes EXTRA pointers, SME, TPIDR2,
             * FPMR and access restrictions. Never follow extension pointers. */
            return ENOTSUP;
        }
        offset += header[1];
    }
    return ENOTSUP;
}

LLAM_NO_FIBER_SANITIZER int llam_linux_arm64_async_read(const ucontext_t *frame, int entry_errno,
                              llam_linux_arm64_async_machine_t *out) {
    llam_linux_arm64_signal_layout_t layout;
    if (out == NULL) return EINVAL;
    int error = llam_linux_arm64_async_profile(frame, &layout);
    if (error != 0) return error;

    llam_arm64_frame_copy(out->x, frame->uc_mcontext.regs, sizeof(out->x));
    out->sp = frame->uc_mcontext.sp;
    out->pc = frame->uc_mcontext.pc;
    out->pstate = frame->uc_mcontext.pstate;
    /* Only the kernel's 64 signal bits, not glibc's reserved sigset padding. */
    llam_arm64_frame_copy(&out->signal_mask, &frame->uc_sigmask, sizeof(out->signal_mask));
    const unsigned char *fpsimd = frame->uc_mcontext.__reserved + layout.fpsimd_offset;
    llam_arm64_frame_copy(&out->fpsr, fpsimd + 8U, sizeof(out->fpsr));
    llam_arm64_frame_copy(&out->fpcr, fpsimd + 12U, sizeof(out->fpcr));
    llam_arm64_frame_copy(out->q, fpsimd + 16U, sizeof(out->q));
    out->entry_errno = entry_errno;
    out->sve_vl = layout.sve_vl;
    out->sve_payload_size = layout.sve_payload_size;
    if (layout.sve_payload_size != 0U)
        llam_arm64_frame_copy(out->sve, frame->uc_mcontext.__reserved + layout.sve_offset + SVE_SIG_REGS_OFFSET,
               layout.sve_payload_size);
    out->valid = true; /* Caller release-publishes the containing bank afterwards. */
    return 0;
}

LLAM_NO_FIBER_SANITIZER int llam_linux_arm64_async_redirect(ucontext_t *frame, const llam_ctx_t *scheduler,
                                  const sigset_t *scheduler_mask) {
    llam_linux_arm64_signal_layout_t layout;
    if (scheduler == NULL || scheduler_mask == NULL) return EINVAL;
    int error = llam_linux_arm64_async_profile(frame, &layout);
    if (error != 0) return error;
    if (!llam_linux_arm64_async_address(scheduler->sp, 16U) ||
        !llam_linux_arm64_async_address(scheduler->lr, 4U) || scheduler->simd_flags != 0U) return ENOTSUP;
    /* Native OS return goes to this bridge on M's already-saved stack. The
     * bridge restores M's ABI state and returns to the actual switch caller.
     * G's interrupted stack is not written and G.ctx is not substituted. */
    frame->uc_mcontext.regs[0] = (uint64_t)(uintptr_t)scheduler;
    frame->uc_mcontext.sp = scheduler->sp;
    frame->uc_mcontext.pc = (uint64_t)(uintptr_t)llam_linux_arm64_async_restore_scheduler;
    /* M inherits the interrupted native thread's SSBS, not a cached policy.
     * Complete validation above still refuses every other non-NZCV bit. */
    frame->uc_mcontext.pstate &= ~LLAM_LINUX_ARM64_NZCV_MASK;
    llam_arm64_frame_copy(&frame->uc_sigmask, scheduler_mask, sizeof(uint64_t));
    return 0;
}

static LLAM_NO_FIBER_SANITIZER size_t llam_linux_arm64_sve_restore_size(const llam_linux_arm64_signal_layout_t *layout,
                                               const llam_linux_arm64_async_machine_t *machine) {
    if (layout->sve_vl != machine->sve_vl || machine->sve_payload_size > sizeof(machine->sve)) return 0U;
    if (machine->sve_payload_size != 0U &&
        (machine->sve_vl == 0U || machine->sve_payload_size != SVE_SIG_REGS_SIZE(sve_vq_from_vl(machine->sve_vl))))
        return 0U;
    return llam_linux_arm64_sve_record_size(machine->sve_payload_size);
}

static LLAM_NO_FIBER_SANITIZER void llam_linux_arm64_restore_sve(unsigned char *records, const llam_linux_arm64_signal_layout_t *layout,
                                         const llam_linux_arm64_async_machine_t *machine, uint32_t size) {
    unsigned char *record = records + layout->sve_offset;
    if (size != layout->sve_record_size) {
        const size_t suffix_offset = layout->sve_offset + layout->sve_record_size;
        memmove(record + size, records + suffix_offset,
                layout->terminator + LLAM_LINUX_ARM64_RECORD_ALIGN - suffix_offset);
        llam_arm64_frame_copy(record + offsetof(struct _aarch64_ctx, size), &size, sizeof(size));
    }
    if (machine->sve_payload_size == 0U) return;
    llam_arm64_frame_copy(record + SVE_SIG_REGS_OFFSET, machine->sve, machine->sve_payload_size);
    size_t end = SVE_SIG_REGS_OFFSET + machine->sve_payload_size;
    llam_arm64_frame_zero(record + end, size - end);
}

bool llam_linux_arm64_async_migration_compatible(
    const llam_linux_arm64_async_machine_t *machine,
    const llam_linux_arm64_async_machine_t *target_probe) {
    return machine->valid && target_probe->valid &&
        machine->sve_vl == target_probe->sve_vl &&
        machine->signal_mask == target_probe->signal_mask &&
        ((machine->pstate ^ target_probe->pstate) & PSR_SSBS_BIT) == 0U;
}

LLAM_NO_FIBER_SANITIZER int llam_linux_arm64_async_restore(ucontext_t *fresh_frame,
                                 const llam_linux_arm64_async_machine_t *machine) {
    llam_linux_arm64_signal_layout_t layout;
    if (machine == NULL || !machine->valid) return EINVAL;
    if (!llam_linux_arm64_async_general(machine->pc, machine->sp, machine->pstate)) return ENOTSUP;
    int error = llam_linux_arm64_async_profile(fresh_frame, &layout);
    if (error != 0) return error;
    size_t sve_size = llam_linux_arm64_sve_restore_size(&layout, machine);
    size_t available = sizeof(fresh_frame->uc_mcontext.__reserved) - layout.terminator - LLAM_LINUX_ARM64_RECORD_ALIGN;
    if (sve_size == 0U || (layout.sve_record_size != 0U && sve_size > layout.sve_record_size + available))
        return ENOTSUP;

    /* Complete validation precedes the first write. Keep every OS-owned field
     * and renew the native payload and kernel mask in the fresh frame. */
    llam_arm64_frame_copy(fresh_frame->uc_mcontext.regs, machine->x, sizeof(machine->x));
    fresh_frame->uc_mcontext.sp = machine->sp;
    fresh_frame->uc_mcontext.pc = machine->pc;
    /* Exact admitted G state, including SSBS; fresh gate state is not G state.
     * Native speculation policy must remain unchanged while Gs are saved. */
    fresh_frame->uc_mcontext.pstate = machine->pstate;
    llam_arm64_frame_copy(&fresh_frame->uc_sigmask, &machine->signal_mask, sizeof(machine->signal_mask));
    unsigned char *records = fresh_frame->uc_mcontext.__reserved;
    unsigned char *fpsimd = records + layout.fpsimd_offset;
    llam_arm64_frame_copy(fpsimd + 8U, &machine->fpsr, sizeof(machine->fpsr));
    llam_arm64_frame_copy(fpsimd + 12U, &machine->fpcr, sizeof(machine->fpcr));
    llam_arm64_frame_copy(fpsimd + 16U, machine->q, sizeof(machine->q));
    if (layout.sve_record_size != 0U) llam_linux_arm64_restore_sve(records, &layout, machine, (uint32_t)sve_size);
    return 0;
}
#endif
