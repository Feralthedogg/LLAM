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
typedef unsigned long long u64;
typedef unsigned u32;
typedef unsigned char u8;
typedef unsigned short u16;

void llam_managed_native_enter(void) {}
void llam_managed_native_leave(void) {}
int check_overflow(long long a, long long b) {
    long long sum, difference, product;
    return __builtin_saddll_overflow(a, b, &sum) +
           2 * __builtin_ssubll_overflow(a, b, &difference) +
           4 * __builtin_smulll_overflow(a, b, &product);
}
u64 rotate(u64 word, u64 shift) {
    return __builtin_rotateleft64(word, (u32)shift) + __builtin_rotateright64(word, (u32)shift);
}
double absolute(double value) { return __builtin_fabs(value); }
double zero(void) { return 0.0; }
long pair(const int *data) { return (long)data[0] + data[1]; }
int population(u64 word) { return __builtin_popcountll(word); }
__attribute__((noinline)) u16 swap16(u16 word) { return __builtin_bswap16(word); }
__attribute__((noinline)) u32 swap32(u32 word) { return __builtin_bswap32(word); }
__attribute__((noinline)) u64 swap64(u64 word) { return __builtin_bswap64(word); }

#if defined(__SIZEOF_INT128__) && !defined(_WIN32)
extern unsigned __int128 reverse_wide(unsigned __int128) __asm__("llvm.bswap.i128");

__attribute__((noinline)) void swap128(u64 *out, u64 high, u64 low) {
    unsigned __int128 wide = ((unsigned __int128)high << 64) | low;
    wide = reverse_wide(wide);
    out[0] = (u64)(wide >> 64);
    out[1] = (u64)wide;
}
#endif

extern void pattern_fill(void *, u32, u64, _Bool)
    __asm__("llvm.experimental.memset.pattern.p0.i32.i64");

__attribute__((noinline)) void fill_volatile(u32 *out, u32 value, u64 count) {
    pattern_fill(out, value, count, 1);
}

static int check_pattern_and_swaps(void) {
    u32 pattern[] = {1, 0, 0, 0, 2};
    fill_volatile((u32 *)0, 3, 0);
    fill_volatile(&pattern[1], 0x12345678U, 3);
    if (pattern[0] != 1U || pattern[4] != 2U) return 1;
    for (unsigned i = 1; i != 4; ++i)
        if (pattern[i] != 0x12345678U) return 1;
#if defined(__SIZEOF_INT128__) && !defined(_WIN32)
    u64 wide[2];
    swap128(wide, 0x0123456789abcdefULL, 0x102f304050768090ULL);
    if (wide[0] != 0x9080765040302f10ULL || wide[1] != 0xefcdab8967452301ULL) return 1;
#endif
    return swap16(0x1234U) != 0x3412U || swap32(0x12345678U) != 0x78563412U ||
           swap64(0x0123456789abcdefULL) != 0xefcdab8967452301ULL;
}

void fill(u64 *out, u64 v, int n) {
    for (int i = 0; i < n; ++i) out[i] = v;
}
#if defined(__aarch64__)
typedef u32 v4u32 __attribute__((vector_size(16)));
typedef u8 v4u8 __attribute__((vector_size(4)));
typedef u8 v16u8 __attribute__((vector_size(16)));
typedef signed char v8s8 __attribute__((vector_size(8)));
typedef u8 v8u8 __attribute__((vector_size(8)));
typedef unsigned short v8u16 __attribute__((vector_size(16)));
typedef float v4f32 __attribute__((vector_size(16)));
void narrow(v4u8 *out, const v4u32 *in) { *out = __builtin_convertvector(*in, v4u8); }
void invert(v16u8 *out, const v16u8 *in) { *out = ~*in; }
void shift_left(v16u8 *out, const v16u8 *in) { *out = *in << 3U; }
void shift_by_lane(v4u32 *out, const v4u32 *in, v4u32 shifts) { *out = *in << (shifts & 31U); }
void wide_shift(v8u16 *out, const v8u8 *in) { *out = __builtin_convertvector(*in, v8u16) << 3U; }
v4u32 insert_lane(v4u32 a, v4u32 b) { a[1] = b[1]; return a; }
void negative_mask(v8s8 *out, const v8s8 *in) { *out = *in < (v8s8){0}; }
void bit_test(v8u8 *out, const v8u8 *left, const v8u8 *right) {
    *out = (v8u8)((*left & *right) != (v8u8){0});
}
void reverse(v16u8 *out, const v16u8 *in) {
    *out = __builtin_shufflevector(*in, *in, 15, 14, 13, 12, 11, 10, 9, 8,
                                          7, 6, 5, 4, 3, 2, 1, 0);
}
__attribute__((noinline)) v16u8 shift_right(v16u8 in) { return in >> 3U; }
__attribute__((noinline)) v8u8 halving_add(v8u8 a, v8u8 b) {
    v8u16 wide = __builtin_convertvector(a, v8u16) + __builtin_convertvector(b, v8u16);
    return __builtin_convertvector(wide >> 1U, v8u8);
}
__attribute__((noinline)) v4f32 multiply_lane(v4f32 a, v4f32 b) {
    return a * __builtin_shufflevector(b, b, 2, 2, 2, 2);
}
__attribute__((noinline)) v4f32 float_splat(void) { return (v4f32){1.5f, 1.5f, 1.5f, 1.5f}; }

static int check_vector_profile(void) {
    v16u8 shifted = shift_right((v16u8){17, 255});
    v8u8 half = halving_add((v8u8){255, 2}, (v8u8){201, 5});
    v4f32 times = multiply_lane(float_splat(), (v4f32){1, 2, 3, 4});
    return shifted[0] != 2U || shifted[1] != 31U || half[0] != 228U || half[1] != 3U ||
           times[0] != 4.5f || times[3] != 4.5f;
}
#elif defined(__x86_64__)
typedef int v2i32 __attribute__((vector_size(8)));
typedef short v8i16 __attribute__((vector_size(16)));
typedef float v2f32 __attribute__((vector_size(8)));
typedef float v4f32 __attribute__((vector_size(16)));
typedef _Bool b2 __attribute__((ext_vector_type(2)));

__attribute__((noinline)) int count_end_zeros(u64 word) {
    return word ? __builtin_clzll(word) + __builtin_ctzll(word) : 128;
}
__attribute__((noinline)) unsigned bit_at(u64 word, unsigned index) {
    return (unsigned)((word >> (index & 63U)) & 1U);
}
__attribute__((noinline)) int vector_count(v2i32 left, v2i32 right, unsigned index) {
    b2 greater = __builtin_convertvector(left > right, b2);
    return greater[index & 1] + __builtin_reduce_add(left);
}
__attribute__((noinline)) v8i16 shuffle_low(v8i16 input) {
    return __builtin_ia32_pshuflw(input, 0x1b);
}
__attribute__((noinline)) void combine_halves(v2f32 *low, v4f32 *joined, v4f32 a, v4f32 b) {
    *low = __builtin_shufflevector(a, a, 0, 1);
    *joined = __builtin_shufflevector(a, b, 0, 1, 4, 5);
}

static int check_vector_profile(void) {
    v2f32 low;
    v4f32 joined;
    v8i16 shuffled = shuffle_low((v8i16){1, 2, 3, 4, 5, 6, 7, 8});
    combine_halves(&low, &joined, (v4f32){1, 2, 3, 4}, (v4f32){5, 6, 7, 8});
    return low[1] != 2.0f || joined[2] != 5.0f || shuffled[0] != 4 || shuffled[4] != 5 ||
           count_end_zeros(0) != 128 || count_end_zeros(1ULL << 17) != 63 ||
           bit_at(0x40000000000ULL, 42) != 1U ||
           vector_count((v2i32){7, 9}, (v2i32){2, 10}, 0) != 17 ||
           vector_count((v2i32){7, 9}, (v2i32){2, 10}, 1) != 16;
}
#endif
int check_intrinsic_profile(void) {
    u64 values[3];
    int data[2] = {-2, -3};
    fill(values, 60, 3);
    return check_overflow(9223372036854775807LL, 2) != 5 || rotate(7, 0) != 14 ||
        absolute(-1.0) != 1.0 || zero() != 0.0 || values[2] != 60 ||
        pair(data) != -5 || population(15) != 4 || check_pattern_and_swaps() ||
        check_vector_profile();
}

#ifndef LLAM_FIXTURE_NO_MAIN
int main(void) { return check_intrinsic_profile(); }
#endif
