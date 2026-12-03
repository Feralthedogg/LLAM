/**
 * @file src/internal/runtime_platform.h
 * @brief Internal platform abstraction for threads, atomics-adjacent helpers, timing, and OS integration.
 *
 * @details
 * Public platform detection lives in @c include/llam/platform.h. This private
 * header converts those public platform macros into backend-selection flags used
 * by runtime implementation files.
 *
 * @copyright Copyright 2026 Feralthedogg
 *
 * @par License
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

#ifndef LLAM_RUNTIME_PLATFORM_H
#define LLAM_RUNTIME_PLATFORM_H

#include "llam/platform.h"

// Backend flags are intentionally numeric macros so they work in #if expressions.
#if LLAM_PLATFORM_WINDOWS
#define LLAM_RUNTIME_BACKEND_WINDOWS 1
#define LLAM_RUNTIME_BACKEND_POSIX 0
#define LLAM_RUNTIME_BACKEND_LINUX 0
#define LLAM_RUNTIME_BACKEND_DARWIN 0
#define LLAM_RUNTIME_BACKEND_KQUEUE 0
#elif LLAM_PLATFORM_LINUX
#define LLAM_RUNTIME_BACKEND_WINDOWS 0
#define LLAM_RUNTIME_BACKEND_POSIX 1
#define LLAM_RUNTIME_BACKEND_LINUX 1
#define LLAM_RUNTIME_BACKEND_DARWIN 0
#define LLAM_RUNTIME_BACKEND_KQUEUE 0
#elif LLAM_PLATFORM_DARWIN
#define LLAM_RUNTIME_BACKEND_WINDOWS 0
#define LLAM_RUNTIME_BACKEND_POSIX 1
#define LLAM_RUNTIME_BACKEND_LINUX 0
#define LLAM_RUNTIME_BACKEND_DARWIN 1
#define LLAM_RUNTIME_BACKEND_KQUEUE 1
#else
#define LLAM_RUNTIME_BACKEND_WINDOWS 0
#define LLAM_RUNTIME_BACKEND_POSIX 1
#define LLAM_RUNTIME_BACKEND_LINUX 0
#define LLAM_RUNTIME_BACKEND_DARWIN 0
#define LLAM_RUNTIME_BACKEND_KQUEUE 0
#endif

#if defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT) && LLAM_PLATFORM_LINUX && LLAM_ARCH_AARCH64
#define LLAM_ASYNC_CONTEXT_SIGNAL 1
#else
#define LLAM_ASYNC_CONTEXT_SIGNAL 0
#endif

/* Compilation alone does not qualify a runtime. Each selected native M must
 * pass the startup probe before the managed catalog commits async execution. */
#if defined(LLAM_EXPERIMENTAL_ASYNC_PREEMPT) && \
    ((LLAM_PLATFORM_DARWIN && (LLAM_ARCH_AARCH64 || LLAM_ARCH_X86_64)) || LLAM_ASYNC_CONTEXT_SIGNAL)
#define LLAM_ASYNC_CONTEXT_SHARED 1
#else
#define LLAM_ASYNC_CONTEXT_SHARED 0
#endif

#define LLAM_ASYNC_CONTEXT_MIGRATION \
    (LLAM_ASYNC_CONTEXT_SIGNAL || (LLAM_ASYNC_CONTEXT_SHARED && LLAM_PLATFORM_DARWIN))

#ifndef __has_feature
#define __has_feature(x) 0
#define LLAM_REMOVE_HAS_FEATURE 1
#endif
#if (LLAM_PLATFORM_LINUX || LLAM_PLATFORM_DARWIN) && \
    (defined(__SANITIZE_ADDRESS__) || __has_feature(address_sanitizer))
#define LLAM_ASAN_FIBERS 1
#else
#define LLAM_ASAN_FIBERS 0
#endif
#if (LLAM_PLATFORM_LINUX || LLAM_PLATFORM_DARWIN) && __has_feature(thread_sanitizer)
#define LLAM_TSAN_FIBERS 1
#else
#define LLAM_TSAN_FIBERS 0
#endif
#define LLAM_SANITIZER_FIBERS (LLAM_ASAN_FIBERS || LLAM_TSAN_FIBERS)
#if LLAM_SANITIZER_FIBERS
#if defined(__clang__)
#define LLAM_NO_FIBER_SANITIZER __attribute__((disable_sanitizer_instrumentation))
#else
#define LLAM_NO_FIBER_SANITIZER __attribute__((no_sanitize_address))
#endif
#else
#define LLAM_NO_FIBER_SANITIZER
#endif
#if defined(LLAM_REMOVE_HAS_FEATURE)
#undef __has_feature
#undef LLAM_REMOVE_HAS_FEATURE
#endif

// Native Windows builds must opt into the staged backend explicitly so accidental
// partial toolchain builds fail with a clear diagnostic.
#if LLAM_RUNTIME_BACKEND_WINDOWS && !defined(LLAM_ENABLE_WINDOWS_BACKEND)
#error "Native Windows 10/11 backend requires LLAM_ENABLE_WINDOWS_BACKEND; use the CMake Windows configuration."
#endif

#endif
