// Skinning jobs' vertices in fixed point (port patch 0394, RE4_SKIN_INT; game side: trans.cpp re4SkinRun).
//
// The C version of the game's paired-single loops (trans.cpp Sk1Pairs) costs ~55 VFP instructions a vertex on the
// 3DS's scalar VFPv2. Here a job's palette (ROMtx: 12 floats, rows k: m[k], m[3+k], m[6+k], translation m[9+k]) is
// converted once into 32-bit fixed point with GQR6's load and store scales in it (both powers of two):
//   out_k = trunc(st * (m[9+k] + m[k] x ld + m[3+k] y ld + m[6+k] z ld)), clamped to s16 / s8,
//   M_jk = round(m * ld * st * 2^(F+16)), T_k = round(m[9+k] * st * 2^F),
//   acc = T_k + SMLAW(M_0k, x) + SMLAW(M_1k, y) + SMLAW(M_2k, z)   ((32 x 16) >> 16 each),
//   out_k = SSAT(acc / 2^F truncated towards zero).
// F (6..20) a palette, from the largest |m| (rotation: three terms with a 2^15 input under 2^28, every |M| under
// 2^27); the translation x st under 2^28 or the float path for that kind. The error is under ~4.25 x 2^-F of a unit
// (three floored products and the rounded coefficients; Codex review 2026-12-04, 5), so a value differs from the float
// path's by 1 now and then
// (the float path rounds too; both truncate). The float path stays for a vertex whose matrix index is outside the
// palette (Sk1Pairs, n = 1: what it did), a GQR6 not of the kind, a palette with a NaN / infinity or out of range,
// and the direct CalcSk1_x / _x2 calls (not jobs).
// RE4_SKIN_INT: 0 off (the float path), 1 on (the default), 2 checked (the float path writes, the fixed one is compared
// and both timed; its counts are read by the frame hook while the jobs' threads still write them - rough, a
// diagnostic only). The frame does not gain by itself (record 16: 0 - the jobs' worker on core 3 had room); the
// kernels' time drops ~2 ms a frame summed over the three threads (the worker does about half the vertices).
// A palette whose tasks have fewer than 4 vertices a matrix stays on the float path (the conversion would cost more:
// ~0.1 us saved a vertex, 0.2-0.4 us a matrix converted; Codex review 2026-12-04, 2).
#include "re4_runtime.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
// (clang's own ARM builtins: devkitARM's arm_acle.h is gcc's)
#if defined(__clang__) && defined(__arm__) && defined(__ARM_FEATURE_DSP)
#define RE4_SKI_DSP 1
#endif

extern "C" void re4_add_frame_hook(void (*hook)(unsigned));  // runtime/pad.cpp

namespace {

typedef void (*Re4SkFloat)(void*, const void*, unsigned long, unsigned long, const unsigned char*);

const unsigned kMats = 0x4000 / 0x30;  // the palette's room (RE4_LOCKED_CACHE_SIZE / sizeof(ROMtx))
const unsigned kPiece = 512;           // trans.cpp kRe4SkinPiece

struct IntPal {
    unsigned n;    // the job's palette count (made)
    int ok;        // the rotation part: -1 not yet, 0 the float path, 1 converted
    int shift;     // F
    int tss, tok;  // the translation's store scale converted for, and whether it fits

    int32_t m[kMats * 12];  // a matrix: rows k = 0..2 of {M_0k, M_1k, M_2k, T_k}
};
IntPal gPal[3];                       // a skinning scratch each (trans.cpp re4SkinScratch: GX thread, game, worker)
alignas(8) int16_t gTmp[3][kPiece * 3];  // the check's results

int gMode = -1;
struct Stat {
    unsigned long long verts[2], fixedVerts, floatVerts, convs, badPals, same, one, more, worst;
    unsigned long long tFloat, tFixed, tConv, sameIdx, calls, pals, palMats, smallPals, typeFloat;  // (check) ticks; vertices with the previous one's index
};

inline unsigned long long ticks()  // (check) 3DS: the system tick (268 MHz); else ns
{
#if defined(__3DS__)
    register uint32_t lo asm("r0");
    register uint32_t hi asm("r1");
    asm volatile("svc 0x28" : "=r"(lo), "=r"(hi) : : "r2", "r3", "r12", "lr", "memory");  // (as a call: the kernel leaves r12 garbage)
    return (unsigned long long) hi << 32 | lo;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long) t.tv_sec * 1000000000ull + (unsigned long long) t.tv_nsec;
#endif
}
#if defined(__3DS__)
const double kTickMs = 1000.0 / 268111856.0;
#else
const double kTickMs = 1.0e-6;
#endif
Stat gStat[3];
volatile unsigned gFrame;

static void onFrame(unsigned f)
{
    gFrame = f;
    static unsigned frames;
    if (gMode <= 0 || ++frames < 300) {
        return;
    }
    frames = 0;
    Stat t = {};
    for (int s = 0; s < 3; s++) {  // (the other threads' counts, read as they are)
        const Stat& g = gStat[s];
        t.verts[0] += g.verts[0];
        t.verts[1] += g.verts[1];
        t.fixedVerts += g.fixedVerts;
        t.floatVerts += g.floatVerts;
        t.convs += g.convs;
        t.badPals += g.badPals;
        t.same += g.same;
        t.one += g.one;
        t.more += g.more;
        t.worst = g.worst > t.worst ? g.worst : t.worst;
        t.tFloat += g.tFloat;
        t.tFixed += g.tFixed;
        t.tConv += g.tConv;
        t.sameIdx += g.sameIdx;
        t.pals += g.pals;
        t.palMats += g.palMats;
        t.smallPals += g.smallPals;
        t.typeFloat += g.typeFloat;
    }
    memset(gStat, 0, sizeof gStat);
    const double n = 300.0;
    if (gMode == 2) {
        const double all = (double) (t.same + t.one + t.more);
        re4_log("skin int (frame %u, per frame): positions %.0f normals %.0f, fixed %.0f float %.0f; palettes "
                "converted %.1f, not %.2f; checked values: same %.4f %%, 1 off %.4f %%, more %.4f %% (worst %llu)",
                f, t.verts[0] / n, t.verts[1] / n, t.fixedVerts / n, t.floatVerts / n, t.convs / n, t.badPals / n,
                all ? 100.0 * t.same / all : 0.0, all ? 100.0 * t.one / all : 0.0, all ? 100.0 * t.more / all : 0.0,
                t.worst);
        re4_log("skin int times (per frame, all threads): float path %.3f ms, fixed %.3f ms + palettes %.3f ms; "
                "vertices with the previous one's matrix %.1f %%", t.tFloat * kTickMs / n, t.tFixed * kTickMs / n,
                t.tConv * kTickMs / n, (t.verts[0] + t.verts[1]) ? 100.0 * t.sameIdx / (t.verts[0] + t.verts[1]) : 0.0);
        re4_log("skin int palettes (per frame): %.1f, %.0f matrices; %.2f with < 4 vertices a matrix (float); vertices "
                "with a GQR6 not of the kind %.0f (float)", t.pals / n, t.palMats / n, t.smallPals / n, t.typeFloat / n);
    } else {
        re4_log("skin int (frame %u, per frame): positions %.0f normals %.0f, fixed %.0f float %.0f; palettes "
                "converted %.1f, not %.2f", f, t.verts[0] / n, t.verts[1] / n, t.fixedVerts / n, t.floatVerts / n,
                t.convs / n, t.badPals / n);
    }
}

inline int32_t smlawb(int32_t a, uint32_t b, int32_t acc)
{
#if defined(RE4_SKI_DSP)
    return __builtin_arm_smlawb(a, (int32_t) b, acc);
#else
    return acc + (int32_t) (((int64_t) a * (int16_t) (b & 0xFFFF)) >> 16);
#endif
}

inline int32_t smlawt(int32_t a, uint32_t b, int32_t acc)
{
#if defined(RE4_SKI_DSP)
    return __builtin_arm_smlawt(a, (int32_t) b, acc);
#else
    return acc + (int32_t) (((int64_t) a * (int16_t) (b >> 16)) >> 16);
#endif
}

inline uint32_t sxtb16(uint32_t w)  // bytes 0 and 2, sign-extended into the halves
{
#if defined(RE4_SKI_DSP) && defined(__ARM_FEATURE_SIMD32)
    return (uint32_t) __builtin_arm_sxtb16((int32_t) w);
#else
    return (uint32_t) (uint16_t) (int16_t) (int8_t) w | (uint32_t) (uint16_t) (int16_t) (int8_t) (w >> 16) << 16;
#endif
}

inline int32_t ssat16(int32_t v)
{
#if defined(RE4_SKI_DSP) && defined(__ARM_FEATURE_SAT)
    return __builtin_arm_ssat(v, 16);
#else
    return v < -32768 ? -32768 : v > 32767 ? 32767 : v;
#endif
}

inline int32_t ssat8(int32_t v)
{
#if defined(RE4_SKI_DSP) && defined(__ARM_FEATURE_SAT)
    return __builtin_arm_ssat(v, 8);
#else
    return v < -128 ? -128 : v > 127 ? 127 : v;
#endif
}

inline int gqrScale(unsigned f)  // re4_ppc.h re4_gqr_scale: 6 bits, signed
{
    f &= 0x3F;
    return f > 31 ? (int) f - 64 : (int) f;
}

inline float pow2(int e)
{
    uint32_t b = (uint32_t) (e + 127) << 23;
    float f;
    memcpy(&f, &b, 4);
    return f;
}

inline int32_t roundTo(float v)  // |v| < 2^31 (checked)
{
    return (int32_t) (v < 0.0f ? v - 0.5f : v + 0.5f);
}

inline int32_t cvtNear(float v)  // to the nearest (|v| < 2^31, checked)
{
#if defined(__3DS__)
    float t;
    int32_t i;
    __asm__("vcvtr.s32.f32 %0, %1" : "=t"(t) : "t"(v));
    memcpy(&i, &t, 4);
    return i;
#else
    return (int32_t) __builtin_lrintf(v);
#endif
}

// the palette in fixed point for the GQR6 / kind (0: the float path for this palette). The rotation's scale ld x st
// is 1 for every kind the game sets (setupGQR6: positions d->shift both ways, normals 0x20062006 / 0x32073207), so
// the rotation part is converted once a palette; the translation (x st) again when the kind's store scale changes.
int convert(IntPal& p, const float* lc, unsigned gqr, Stat& st)
{
    const int ss = gqrScale(gqr >> 8);
    if (gqrScale(gqr >> 8) != gqrScale(gqr >> 24)) {  // ld x st != 1: never set by the game
        return 0;
    }
    if (p.ok < 0) {  // the rotation part, once a palette: F by the largest |m| (its exponent, from the bits)
        p.ok = 0;
        p.tss = 1000;
        uint32_t big = 0;
        for (unsigned i = 0; i < p.n; i++) {
            for (int j = 0; j < 9; j++) {
                uint32_t a;
                memcpy(&a, lc + i * 12 + j, 4);  // (the float's bits; Codex review 2026-12-04, 4)
                a &= 0x7FFFFFFFu;
                big = a > big ? a : big;
            }
        }
        if (big >= 0x7F800000u) {  // NaN, infinity
            st.badPals++;
            return 0;
        }
        // |m| < 2^(E+1); a row's three terms with an input of 2^15 under 2^28 (F <= 10 - E), |M| under 2^30
        const int E = big ? (int) (big >> 23) - 127 : -126;
        int F = 10 - E;
        F = F > 20 ? 20 : F;
        if (F < 6) {
            st.badPals++;
            return 0;
        }
        const float cs = pow2(F + 16);
        for (unsigned i = 0; i < p.n; i++) {
            const float* m = lc + i * 12;
            int32_t* o = p.m + i * 12;
            for (int k = 0; k < 3; k++) {
                o[4 * k] = cvtNear(m[k] * cs);
                o[4 * k + 1] = cvtNear(m[3 + k] * cs);
                o[4 * k + 2] = cvtNear(m[6 + k] * cs);
            }
        }
        p.shift = F;
        p.ok = 1;
        st.convs++;
    }
    if (!p.ok) {
        return 0;
    }
    if (p.tss != ss) {  // the translation x st, under 2^28 (with the rotation's 2^28: no overflow)
        p.tss = ss;
        p.tok = 0;
        if (ss < -80 || ss > 40) {
            return 0;
        }
        const float ts = pow2(ss + p.shift);
        for (unsigned i = 0; i < p.n; i++) {
            const float* m = lc + i * 12;
            int32_t* o = p.m + i * 12;
            for (int k = 0; k < 3; k++) {
                const float t = m[9 + k] * ts;
                if (!(__builtin_fabsf(t) < 268435456.0f)) {  // (NaN too)
                    st.badPals++;
                    return 0;
                }
                o[4 * k + 3] = cvtNear(t);
            }
        }
        p.tok = 1;
    }
    return p.tok;
}

// positions: s16 x, y, z, matrix index -> s16 x, y, z; the vertices done (stops at an index outside the palette)
unsigned runPos(int16_t* dst, const int16_t* src, unsigned n, const IntPal& p)
{
    const int F = p.shift;
    const int32_t mask = (1 << F) - 1;
    const unsigned np = p.n;
    for (unsigned i = 0; i < n; i++) {
        uint32_t w0, w1;
        memcpy(&w0, src + i * 4, 4);
        memcpy(&w1, src + i * 4 + 2, 4);
        const unsigned idx = (unsigned) (int32_t) (int16_t) (w1 >> 16);
        if (idx >= np) {
            return i;
        }
        const int32_t* m = p.m + idx * 12;
        int16_t* out = dst + i * 3;
        for (int k = 0; k < 3; k++) {
            int32_t a = smlawb(m[4 * k], w0, m[4 * k + 3]);
            a = smlawt(m[4 * k + 1], w0, a);
            a = smlawb(m[4 * k + 2], w1, a);
            out[k] = (int16_t) ssat16((a + ((a >> 31) & mask)) >> F);
        }
    }
    return n;
}

// normals: s8 x, y, z, u8 matrix index -> s8 x, y, z
unsigned runNrm(int8_t* dst, const int8_t* src, unsigned n, const IntPal& p)
{
    const int F = p.shift;
    const int32_t mask = (1 << F) - 1;
    const unsigned np = p.n;
    for (unsigned i = 0; i < n; i++) {
        uint32_t w;
        memcpy(&w, src + i * 4, 4);
        const unsigned idx = w >> 24;
        if (idx >= np) {
            return i;
        }
        const uint32_t xz = sxtb16(w), y = (uint32_t) (int32_t) (int8_t) (w >> 8);
        const int32_t* m = p.m + idx * 12;
        int8_t* out = dst + i * 3;
        for (int k = 0; k < 3; k++) {
            int32_t a = smlawb(m[4 * k], xz, m[4 * k + 3]);
            a = smlawb(m[4 * k + 1], y, a);
            a = smlawt(m[4 * k + 2], xz, a);
            out[k] = (int8_t) ssat8((a + ((a >> 31) & mask)) >> F);
        }
    }
    return n;
}

}  // namespace

extern "C" {

// (the game's thread, once: si -1) the switch; (a skinning scratch si, a job's palette made) its count
void re4_skin_int_made(int si, unsigned n, unsigned verts)
{
    if (si < 0) {
        if (gMode < 0) {
            const char* e = getenv("RE4_SKIN_INT");
            gMode = e && *e ? atoi(e) : 1;
            re4_log("skin jobs' vertices in fixed point (patch 0394, RE4_SKIN_INT %d): %s", gMode,
                    gMode == 2 ? "checked against the float path" : gMode == 1 ? "on" : "off");
            if (gMode == 2) {  // (the counts only when checked: Codex review 2026-12-04, 1)
                re4_add_frame_hook(onFrame);
            }
        }
        return;
    }
    IntPal& p = gPal[si];
    p.n = n < kMats ? n : kMats;
    p.ok = verts >= 4 * p.n ? -1 : 0;  // few vertices a matrix: the float path (the conversion would cost more)
    if (gMode == 2) {
        gStat[si].pals++;
        gStat[si].palMats += p.n;
        gStat[si].smallPals += p.ok == 0;
    }
}

// (a job's piece) the vertices of one task: in fixed point, or flt (Sk1Pairs<kind>) as before
void re4_skin_int_verts(int kind, void* dst, const void* src, unsigned n, unsigned gqr, const unsigned char* lc, int si,
                        Re4SkFloat flt)
{
    const unsigned type = kind ? 6 : 7;
    if (gMode <= 0 || si < 0 || si > 2) {
        flt(dst, src, n, gqr, lc);
        return;
    }
    Stat& st = gStat[si];
    const bool chk = gMode == 2;
    if (((gqr >> 16) & 7) != type || (gqr & 7) != type) {
        const unsigned long long tf = chk ? ticks() : 0;
        flt(dst, src, n, gqr, lc);
        if (chk) {
            st.tFloat += ticks() - tf;
            st.typeFloat += n;
        }
        return;
    }
    if (chk) {
        st.verts[kind ? 1 : 0] += n;
    }
    IntPal& p = gPal[si];
    const unsigned long long tc = chk ? ticks() : 0;
    const int conv = convert(p, (const float*) lc, gqr, st);
    if (chk) {
        st.tConv += ticks() - tc;
    }
    if (!conv) {
        const unsigned long long tf = chk ? ticks() : 0;
        flt(dst, src, n, gqr, lc);
        if (chk) {
            st.tFloat += ticks() - tf;
            st.floatVerts += n;
        }
        return;
    }
    const unsigned bytesIn = 4u << (kind ? 0 : 1), bytesOut = 3u << (kind ? 0 : 1);
    if (gMode == 2) {
        // (both on the same vertices, by turns first - the cache's cost to each alike; the float path writes)
        const bool fixedFirst = (st.calls++ & 1) != 0;
        unsigned long long t0 = 0, tFix = 0;
        if (!fixedFirst) {
            t0 = ticks();
            flt(dst, src, n, gqr, lc);  // what the picture gets
            st.tFloat += ticks() - t0;
        }
        unsigned d = 0;
        while (d < n) {
            const unsigned k = n - d < kPiece ? n - d : kPiece;
            t0 = ticks();
            unsigned done = kind ? runNrm((int8_t*) gTmp[si], (const int8_t*) src + d * 4, k, p)
                                 : runPos(gTmp[si], (const int16_t*) src + d * 4, k, p);
            tFix += ticks() - t0;
            if (fixedFirst) {
                t0 = ticks();
                flt((char*) dst + d * bytesOut, (const char*) src + d * bytesIn, done + (done < k), gqr, lc);
                st.tFloat += ticks() - t0;
            }
            st.fixedVerts += done;
            for (unsigned v = 0; v < done * 3; v++) {
                const int a = kind ? ((const int8_t*) gTmp[si])[v] : gTmp[si][v];
                const int b = kind ? ((const int8_t*) dst)[d * 3 + v] : ((const int16_t*) dst)[d * 3 + v];
                const unsigned df = (unsigned) (a > b ? a - b : b - a);
                st.same += df == 0;
                st.one += df == 1;
                st.more += df > 1;
                st.worst = df > st.worst ? df : st.worst;
            }
            for (unsigned v = d + 1; v < d + done; v++) {
                const unsigned ia = kind ? ((const uint8_t*) src)[v * 4 + 3] : (unsigned) ((const int16_t*) src)[v * 4 + 3];
                const unsigned ib = kind ? ((const uint8_t*) src)[v * 4 - 1] : (unsigned) ((const int16_t*) src)[v * 4 - 1];
                st.sameIdx += ia == ib;
            }
            d += done;
            if (done < k) {
                st.floatVerts++;
                d++;
            }
        }
        st.tFixed += tFix;
        return;
    }
    unsigned d = 0;
    while (d < n) {
        const unsigned done = kind ? runNrm((int8_t*) dst + d * 3, (const int8_t*) src + d * 4, n - d, p)
                                   : runPos((int16_t*) dst + d * 3, (const int16_t*) src + d * 4, n - d, p);
        st.fixedVerts += done;
        d += done;
        if (d < n) {  // an index outside the palette: that vertex as before
            flt((char*) dst + d * bytesOut, (const char*) src + d * bytesIn, 1, gqr, lc);
            st.floatVerts++;
            d++;
        }
    }
}

}  // extern "C"
