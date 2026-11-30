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
void llam_managed_native_enter(void) {}
void llam_managed_native_leave(void) {}
int check_overflow(long a, long b) {
    long sum, difference, product;
    return __builtin_saddl_overflow(a, b, &sum) +
           2 * __builtin_ssubl_overflow(a, b, &difference) +
           4 * __builtin_smull_overflow(a, b, &product);
}
u64 rotate(u64 word, u64 shift) {
    return __builtin_rotateleft64(word, (u32)shift) + __builtin_rotateright64(word, (u32)shift);
}
double absolute(double value) { return __builtin_fabs(value); }
double zero(void) { return 0.0; }
long pair(const int *data) { return (long)data[0] + data[1]; }
int population(u64 word) { return __builtin_popcountll(word); }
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
#endif
int main(void) {
    u64 values[3];
    int data[2] = {-2, -3};
    fill(values, 60, 3);
    return check_overflow(9223372036854775807L, 2) != 5 || rotate(7, 0) != 14 ||
        absolute(-1.0) != 1.0 || zero() != 0.0 || values[2] != 60 ||
        pair(data) != -5 || population(15) != 4;
}
