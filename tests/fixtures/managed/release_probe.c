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

#if defined(LLAM_TEST_NATIVE_HOST)
#include "llam/managed.h"
#include <stdio.h>
#include <string.h>

void release_probe_task(void *argument);

int main(int argc, char **argv) {
    llam_runtime_opts_t options;
    llam_runtime_t *runtime = NULL;
    llam_spawn_opts_t spawn = {0};
    unsigned value = 7U;
    int failed;

    if (argc != 2 || strcmp(llam_version_string(), argv[1]) != 0 ||
        llam_abi_version() != LLAM_ABI_VERSION) {
        fputs("installed LLAM version or ABI does not match the SDK\n", stderr);
        return 3;
    }

    if (llam_runtime_opts_init(&options, sizeof(options)) != 0) return 1;
    options.deterministic = 1U;
    if (llam_runtime_create(&options, sizeof(options), &runtime) != 0) {
        perror("llam_runtime_create");
        return 2;
    }
    spawn.stack_class = LLAM_STACK_CLASS_LARGE;
    llam_task_t *task = llam_runtime_spawn_ex(runtime, release_probe_task, &value,
                                             &spawn, sizeof(spawn));
    failed = task == NULL || llam_runtime_run_handle(runtime) != 0 || llam_join(task) != 0;
    if (failed) perror("run packaged managed task");
    llam_runtime_destroy(runtime);
    return failed || value != 232U;
}
#else
enum { PROBE_PAGE = 4096U, PROBE_PAGES = 16U };

void release_probe_task(void *argument) {
    unsigned *value = argument;
    const unsigned seed = *value;
    const unsigned offset = seed & (PROBE_PAGE - 1U);
    volatile unsigned char frame[PROBE_PAGE * PROBE_PAGES];
    unsigned sum = 0U;

    for (unsigned page = 0U; page < PROBE_PAGES; ++page) {
        frame[page * PROBE_PAGE + offset] = (unsigned char)(seed + page);
    }
    for (unsigned page = 0U; page < PROBE_PAGES; ++page) {
        sum += frame[page * PROBE_PAGE + offset];
    }
    *value = sum;
}
#endif
