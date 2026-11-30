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

#include "llam/managed.h"
#include "cpu_workload.h"

#if defined(LLAM_TEST_PE_PROVIDER)
LLAM_MANAGED_EXPORT void llam_test_pe_apply(void *argument) {
    llam_managed_cpu_workload_t *work = argument;
    __atomic_store_n(&work->started, 1U, __ATOMIC_RELEASE);
    while (__atomic_load_n(&work->capture_release, __ATOMIC_ACQUIRE) == 0U) {}
    work->result = 42U;
}
#else
#if defined(LLAM_TEST_PE_WRONG_TYPE)
unsigned llam_test_pe_apply(void *argument);
#else
void llam_test_pe_apply(void *argument);
#endif

__declspec(dllexport) void llam_test_pe_task(void *argument) {
    LLAM_MANAGED_IMPORT(llam_test_pe_apply)(argument);
}

__declspec(dllexport) void llam_test_pe_release(void *argument) {
    llam_managed_cpu_workload_t *work = argument;
    while (__atomic_load_n(&work->started, __ATOMIC_ACQUIRE) == 0U) {}
    __atomic_store_n(&work->capture_release, 1U, __ATOMIC_RELEASE);
}
#endif
