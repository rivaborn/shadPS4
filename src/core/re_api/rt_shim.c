// SPDX-FileCopyrightText: Copyright 2026 rivaborn (shadPS4 fork, branch re-api)
// SPDX-License-Identifier: GPL-2.0-or-later

// compiler-rt's __udivti3 for a clang-cl without its builtins library (MSYS2's clang-cl: re_api/build.ps1 sets
// RE_API_RT_SHIM). Unsigned 128-bit division, restoring shift-subtract in 64-bit halves (no 128-bit division here, or
// the compiler would call this function again). Used by Common::NativeClock.
typedef unsigned long long u64;
typedef unsigned __int128 u128;

u128 __udivti3(u128 n, u128 d) {
    if (d == 0) return 0;  // (as the hardware: undefined; never divides by zero in the callers)
    if ((d >> 64) == 0 && (n >> 64) == 0) return (u64)n / (u64)d;
    u128 q = 0, r = 0;
    for (int i = 127; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1);
        if (r >= d) {
            r -= d;
            q |= (u128)1 << i;
        }
    }
    return q;
}
