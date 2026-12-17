/* Windows compatibility layer for the Spartan: Total Warrior native runtime:
 *   - Lightweight pthreads shim over native Win32 SRWLOCK, CONDITION_VARIABLE and _beginthreadex
 *     (zero external pthread DLL required at runtime).
 *   - High-resolution clock_gettime (CLOCK_MONOTONIC / CLOCK_REALTIME), nanosleep, usleep, sleep.
 *   - Self-contained SHA-1, HMAC-SHA1 (fits inside the 116-byte guest XcSHA context) and SHA-256
 *     replacing Apple's CommonCrypto.
 */
#ifndef STW_WIN_COMPAT_H
#define STW_WIN_COMPAT_H

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#include <direct.h>
#include <io.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

/* ---- directory & env helpers ---- */
#define stw_mkdir(p) _mkdir(p)
static inline int stw_setenv(const char *k, const char *v, int overwrite) {
    if (!overwrite && getenv(k)) return 0;
    return _putenv_s(k, v ? v : "");
}
static inline int stw_unsetenv(const char *k) { return _putenv_s(k, ""); }

/* ---- clocks & sleep ---- */
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME  0
#endif
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif

static inline int stw_clock_gettime(int clk, struct timespec *ts) {
    if (clk == CLOCK_REALTIME) {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        t -= 116444736000000000ULL; /* 1601 -> 1970 in 100-ns ticks */
        ts->tv_sec  = (time_t)(t / 10000000ULL);
        ts->tv_nsec = (long)((t % 10000000ULL) * 100ULL);
        return 0;
    } else {
        static LARGE_INTEGER freq;
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        uint64_t q = (uint64_t)now.QuadPart, f = (uint64_t)freq.QuadPart;
        ts->tv_sec  = (time_t)(q / f);
        ts->tv_nsec = (long)(((q % f) * 1000000000ULL) / f);
        return 0;
    }
}
#define clock_gettime stw_clock_gettime

static inline int stw_nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)rem;
    if (!req) return 0;
    int64_t ns = (int64_t)req->tv_sec * 1000000000LL + req->tv_nsec;
    if (ns <= 0) { SwitchToThread(); return 0; }
    if (ns >= 1500000LL) {
        Sleep((DWORD)(ns / 1000000LL));
        return 0;
    }
    /* Sub-1.5ms wait: yield once; spin briefly for microsecond sleeps like usleep(20) */
    if (ns >= 500000LL) {
        Sleep(1);
        return 0;
    }
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    int64_t ticks = (ns * freq.QuadPart) / 1000000000LL;
    SwitchToThread();
    do {
        YieldProcessor();
        QueryPerformanceCounter(&t1);
    } while (t1.QuadPart - t0.QuadPart < ticks);
    return 0;
}
#define nanosleep stw_nanosleep

static inline int stw_usleep(unsigned usec) {
    struct timespec ts = { (time_t)(usec / 1000000u), (long)((usec % 1000000u) * 1000u) };
    return stw_nanosleep(&ts, NULL);
}
#define usleep stw_usleep

static inline unsigned stw_sleep(unsigned sec) { Sleep((DWORD)sec * 1000u); return 0; }
#define sleep stw_sleep

/* ---- lightweight pthreads over Win32 SRWLOCK & CONDITION_VARIABLE ---- */
typedef SRWLOCK pthread_mutex_t;
typedef CONDITION_VARIABLE pthread_cond_t;
typedef HANDLE pthread_t;

#undef PTHREAD_MUTEX_INITIALIZER
#undef PTHREAD_COND_INITIALIZER
#define PTHREAD_MUTEX_INITIALIZER SRWLOCK_INIT
#define PTHREAD_COND_INITIALIZER  CONDITION_VARIABLE_INIT

static inline int stw_mutex_lock(pthread_mutex_t *m)    { AcquireSRWLockExclusive(m); return 0; }
static inline int stw_mutex_trylock(pthread_mutex_t *m) { return TryAcquireSRWLockExclusive(m) ? 0 : EBUSY; }
static inline int stw_mutex_unlock(pthread_mutex_t *m)  { ReleaseSRWLockExclusive(m); return 0; }
static inline int stw_cond_signal(pthread_cond_t *c)    { WakeConditionVariable(c); return 0; }
static inline int stw_cond_broadcast(pthread_cond_t *c) { WakeAllConditionVariable(c); return 0; }
static inline int stw_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    return SleepConditionVariableSRW(c, m, INFINITE, 0) ? 0 : EINVAL;
}
static inline int stw_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abstime) {
    struct timespec now;
    stw_clock_gettime(CLOCK_REALTIME, &now);
    int64_t diff_ns = ((int64_t)abstime->tv_sec - (int64_t)now.tv_sec) * 1000000000LL +
                      ((int64_t)abstime->tv_nsec - (int64_t)now.tv_nsec);
    if (diff_ns <= 0) return ETIMEDOUT;
    DWORD ms = (DWORD)((diff_ns + 999999LL) / 1000000LL);
    if (!SleepConditionVariableSRW(c, m, ms, 0)) {
        if (GetLastError() == ERROR_TIMEOUT) return ETIMEDOUT;
    }
    return 0;
}

typedef struct { void *(*fn)(void *); void *arg; } StwThreadTramp;
static inline unsigned __stdcall stw_thread_entry(void *p) {
    StwThreadTramp t = *(StwThreadTramp *)p;
    free(p);
    t.fn(t.arg);
    return 0;
}
static inline int stw_thread_create(pthread_t *th, const void *attr, void *(*fn)(void *), void *arg) {
    (void)attr;
    StwThreadTramp *t = (StwThreadTramp *)malloc(sizeof *t);
    if (!t) return ENOMEM;
    t->fn = fn; t->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 8 * 1024 * 1024, stw_thread_entry, t, 0, NULL);
    if (!h) { free(t); return EAGAIN; }
    if (th) *th = (HANDLE)h; else CloseHandle((HANDLE)h);
    return 0;
}
static inline int stw_thread_detach(pthread_t th) { if (th) CloseHandle(th); return 0; }
static inline void stw_thread_exit(void *ret)     { (void)ret; _endthreadex(0); }

#define pthread_mutex_lock      stw_mutex_lock
#define pthread_mutex_trylock   stw_mutex_trylock
#define pthread_mutex_unlock    stw_mutex_unlock
#define pthread_cond_signal     stw_cond_signal
#define pthread_cond_broadcast  stw_cond_broadcast
#define pthread_cond_wait       stw_cond_wait
#define pthread_cond_timedwait  stw_cond_timedwait
#define pthread_create          stw_thread_create
#define pthread_detach          stw_thread_detach
#define pthread_exit            stw_thread_exit

/* ---- SHA-1 & HMAC-SHA1 (92-byte context; fits in 116-byte Xbox XcSHA guest buffer, 4-byte aligned) ---- */
typedef struct {
    uint32_t state[5];
    uint32_t count_lo, count_hi;
    uint8_t  buf[64];
} StwSha1Ctx;

static inline uint32_t stw_rol32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static inline void stw_sha1_block(uint32_t st[5], const uint8_t blk[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    for (int i = 16; i < 80; i++)
        w[i] = stw_rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d);         k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;                    k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);  k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;                    k = 0xCA62C1D6u; }
        uint32_t tmp = stw_rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = stw_rol32(b, 30); b = a; a = tmp;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d; st[4] += e;
}

static inline void stw_sha1_init(StwSha1Ctx *c) {
    c->state[0] = 0x67452301u; c->state[1] = 0xEFCDAB89u; c->state[2] = 0x98BADCFEu;
    c->state[3] = 0x10325476u; c->state[4] = 0xC3D2E1F0u;
    c->count_lo = c->count_hi = 0;
}

static inline void stw_sha1_update(StwSha1Ctx *c, const void *data, uint32_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t idx = (c->count_lo >> 3) & 63u;
    uint32_t add_lo = len << 3;
    if ((c->count_lo += add_lo) < add_lo) c->count_hi++;
    c->count_hi += len >> 29;
    while (len > 0) {
        uint32_t take = 64u - idx;
        if (take > len) take = len;
        memcpy(c->buf + idx, p, take);
        idx += take; p += take; len -= take;
        if (idx == 64u) { stw_sha1_block(c->state, c->buf); idx = 0; }
    }
}

static inline void stw_sha1_final(uint8_t out[20], StwSha1Ctx *c) {
    uint8_t bits[8];
    for (int i = 0; i < 4; i++) {
        bits[i]     = (uint8_t)(c->count_hi >> (24 - i * 8));
        bits[4 + i] = (uint8_t)(c->count_lo >> (24 - i * 8));
    }
    uint8_t pad = 0x80u, zero = 0;
    stw_sha1_update(c, &pad, 1);
    while (((c->count_lo >> 3) & 63u) != 56u) stw_sha1_update(c, &zero, 1);
    stw_sha1_update(c, bits, 8);
    for (int i = 0; i < 5; i++) {
        out[i * 4]     = (uint8_t)(c->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(c->state[i]);
    }
}

static inline void stw_hmac_sha1(const uint8_t *key, uint32_t keylen,
                                 const uint8_t *in1, uint32_t len1,
                                 const uint8_t *in2, uint32_t len2,
                                 uint8_t out[20]) {
    uint8_t kblock[64], ipad[64], opad[64], inner[20];
    memset(kblock, 0, 64);
    if (keylen > 64) {
        StwSha1Ctx kc; stw_sha1_init(&kc); stw_sha1_update(&kc, key, keylen); stw_sha1_final(kblock, &kc);
    } else if (keylen) {
        memcpy(kblock, key, keylen);
    }
    for (int i = 0; i < 64; i++) { ipad[i] = kblock[i] ^ 0x36u; opad[i] = kblock[i] ^ 0x5Cu; }
    StwSha1Ctx c;
    stw_sha1_init(&c);
    stw_sha1_update(&c, ipad, 64);
    if (in1 && len1) stw_sha1_update(&c, in1, len1);
    if (in2 && len2) stw_sha1_update(&c, in2, len2);
    stw_sha1_final(inner, &c);
    stw_sha1_init(&c);
    stw_sha1_update(&c, opad, 64);
    stw_sha1_update(&c, inner, 20);
    stw_sha1_final(out, &c);
}

/* ---- SHA-256 (for XBE verification in paths.c) ---- */
static inline uint32_t stw_ror32(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }

static inline void stw_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    static const uint32_t K[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t h[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    uint64_t bitlen = (uint64_t)len * 8ULL;
    size_t full = len & ~(size_t)63;
    for (size_t off = 0; off <= full; off += 64) {
        uint8_t blk[128];
        int nblk = 1;
        if (off < full) {
            memcpy(blk, data + off, 64);
        } else {
            size_t rem = len - full;
            memset(blk, 0, sizeof blk);
            if (rem) memcpy(blk, data + full, rem);
            blk[rem] = 0x80u;
            nblk = (rem >= 56) ? 2 : 1;
            size_t lend = (size_t)nblk * 64 - 8;
            for (int i = 0; i < 8; i++) blk[lend + i] = (uint8_t)(bitlen >> (56 - i * 8));
        }
        for (int b = 0; b < nblk; b++) {
            const uint8_t *p = blk + b * 64;
            uint32_t w[64];
            for (int i = 0; i < 16; i++)
                w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
                       ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
            for (int i = 16; i < 64; i++) {
                uint32_t s0 = stw_ror32(w[i - 15], 7) ^ stw_ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
                uint32_t s1 = stw_ror32(w[i - 2], 17) ^ stw_ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
                w[i] = w[i - 16] + s0 + w[i - 7] + s1;
            }
            uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
            for (int i = 0; i < 64; i++) {
                uint32_t S1 = stw_ror32(e, 6) ^ stw_ror32(e, 11) ^ stw_ror32(e, 25);
                uint32_t ch = (e & f) ^ ((~e) & g);
                uint32_t t1 = hh + S1 + ch + K[i] + w[i];
                uint32_t S0 = stw_ror32(a, 2) ^ stw_ror32(a, 13) ^ stw_ror32(a, 22);
                uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
                uint32_t t2 = S0 + maj;
                hh = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
            }
            h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
        }
    }
    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(h[i]);
    }
}

#endif /* _WIN32 */
#endif /* STW_WIN_COMPAT_H */
