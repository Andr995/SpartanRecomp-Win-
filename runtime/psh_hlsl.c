/* NV2A register combiners -> Direct3D 11 HLSL pixel shader (Shader Model 5.0).
 *
 * Mirrors runtime/psh.c (MSL), emitting HLSL ps_5_0 source compiled at run time via D3DCompile.
 * tex_flags[i].w carries render-target alias channel swizzle (0 = none, 1 = force alpha 1.0,
 * 2 = c.argb for R8G8B8A8 viewing a BGRA8 render target).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu.h"

typedef struct { char *p; size_t n, cap; } Str;
static void sadd(Str *s, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int k = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (k < 0) { va_end(ap2); return; }
    if (s->n + k + 1 > s->cap) { s->cap = (s->n + k + 1) * 2 + 256; s->p = realloc(s->p, s->cap); }
    vsnprintf(s->p + s->n, k + 1, fmt, ap2);
    va_end(ap2);
    s->n += k;
}

enum { R_ZERO = 0, R_C0 = 1, R_C1 = 2, R_FOG = 3, R_V0 = 4, R_V1 = 5, R_T0 = 8, R_T1 = 9, R_T2 = 10, R_T3 = 11,
       R_R0 = 12, R_R1 = 13, R_V1R0_SUM = 14, R_EF_PROD = 15 };
enum { UNIQUE_C0 = 0x10, UNIQUE_C1 = 0x100, MUX_MSB = 1 };

typedef struct { int reg, chan, mod; } Input;
typedef struct { Input a, b, c, d; } Inputs;
typedef struct { int ab, cd, muxsum, flags, ab_dot, cd_dot, mux, mapping, ab_b2a, cd_b2a; } Output;

typedef struct {
    const PshState *s;
    int cur_stage;
    int flags;
    int final_clamp_sum, final_inv_v1, final_inv_r0;
    char var_e[96], var_f[96];
} Ctx;

static Input parse_input(uint32_t v) { Input i = { v & 0xF, v & 0x10, v & 0xE0 }; return i; }
static Inputs parse_inputs(uint32_t v) {
    Inputs r = { parse_input(v >> 24), parse_input(v >> 16), parse_input(v >> 8), parse_input(v) };
    return r;
}
static Output parse_output(uint32_t v) {
    Output o;
    o.cd = v & 0xF; o.ab = (v >> 4) & 0xF; o.muxsum = (v >> 8) & 0xF;
    int f = v >> 12;
    o.flags = f; o.cd_dot = f & 1; o.ab_dot = f & 2; o.mux = f & 4; o.mapping = f & 0x38;
    o.ab_b2a = f & 0x80; o.cd_b2a = f & 0x40;
    return o;
}

static void reg_name(Ctx *c, int reg, int is_dest, char *out, size_t n) {
    switch (reg) {
    case R_ZERO: snprintf(out, n, "%s", is_dest ? "" : "float4(0,0,0,0)"); break;
    case R_C0: snprintf(out, n, "k_c0[%d]", (c->flags & UNIQUE_C0) || c->cur_stage == 8 ? c->cur_stage : 0); break;
    case R_C1: snprintf(out, n, "k_c1[%d]", (c->flags & UNIQUE_C1) || c->cur_stage == 8 ? c->cur_stage : 0); break;
    case R_FOG: snprintf(out, n, "pFog"); break;
    case R_V0: snprintf(out, n, "v0"); break;
    case R_V1: snprintf(out, n, "v1"); break;
    case R_T0: case R_T1: case R_T2: case R_T3: snprintf(out, n, "t%d", reg - R_T0); break;
    case R_R0: snprintf(out, n, "r0"); break;
    case R_R1: snprintf(out, n, "r1"); break;
    case R_V1R0_SUM:
        snprintf(out, n, "float4(%s%sv1%s.rgb + %sr0%s.rgb%s, 0.0)", c->final_clamp_sum ? "clamp(" : "",
                 c->final_inv_v1 ? "(1.0 - " : "", c->final_inv_v1 ? ")" : "",
                 c->final_inv_r0 ? "(1.0 - " : "", c->final_inv_r0 ? ")" : "", c->final_clamp_sum ? ", 0.0, 1.0)" : "");
        break;
    case R_EF_PROD: snprintf(out, n, "float4(_f3(%s) * _f3(%s), 0.0)", c->var_e, c->var_f); break;
    default: snprintf(out, n, "float4(0,0,0,0)"); break;
    }
}

static void input_expr(Ctx *c, Input in, int is_alpha, char *out, size_t n) {
    char reg[160], sel[200];
    reg_name(c, in.reg, 0, reg, sizeof reg);
    if (!is_alpha) snprintf(sel, sizeof sel, "(%s)%s", reg, in.chan == 0x10 ? ".aaa" : ".rgb");
    else snprintf(sel, sizeof sel, "(%s)%s", reg, in.chan == 0x10 ? ".a" : ".b");
    switch (in.mod) {
    case 0x00: snprintf(out, n, "max(%s, 0.0)", sel); break;
    case 0x20: snprintf(out, n, "(1.0 - clamp(%s, 0.0, 1.0))", sel); break;
    case 0x40: snprintf(out, n, "(2.0 * max(%s, 0.0) - 1.0)", sel); break;
    case 0x60: snprintf(out, n, "(-2.0 * max(%s, 0.0) + 1.0)", sel); break;
    case 0x80: snprintf(out, n, "(max(%s, 0.0) - 0.5)", sel); break;
    case 0xA0: snprintf(out, n, "(-max(%s, 0.0) + 0.5)", sel); break;
    case 0xC0: snprintf(out, n, "%s", sel); break;
    default:   snprintf(out, n, "(-%s)", sel); break;
    }
}

static void map_output(int mapping, const char *x, char *out, size_t n) {
    switch (mapping) {
    case 0x08: snprintf(out, n, "(%s - 0.5)", x); break;
    case 0x10: snprintf(out, n, "(%s * 2.0)", x); break;
    case 0x18: snprintf(out, n, "((%s - 0.5) * 2.0)", x); break;
    case 0x20: snprintf(out, n, "(%s * 4.0)", x); break;
    case 0x30: snprintf(out, n, "(%s / 2.0)", x); break;
    default:   snprintf(out, n, "%s", x); break;
    }
}

static void stage_half(Ctx *c, Str *code, Str *assign, Inputs in, Output o, int is_alpha, int stage) {
    const char *mask = is_alpha ? "a" : "rgb";
    const char *cast = is_alpha ? "_f1" : "_f3";
    char a[300], b[300], cc[300], d[300];
    input_expr(c, in.a, is_alpha, a, sizeof a); input_expr(c, in.b, is_alpha, b, sizeof b);
    input_expr(c, in.c, is_alpha, cc, sizeof cc); input_expr(c, in.d, is_alpha, d, sizeof d);
    char ab[700], cd[700], sum[1500], m[1700];
    if (o.ab_dot && !is_alpha) snprintf(ab, sizeof ab, "_f3(dot(%s, %s))", a, b); else snprintf(ab, sizeof ab, "(%s * %s)", a, b);
    if (o.cd_dot && !is_alpha) snprintf(cd, sizeof cd, "_f3(dot(%s, %s))", cc, d); else snprintf(cd, sizeof cd, "(%s * %s)", cc, d);
    char abdst[32], cddst[32], msdst[32];
    reg_name(c, o.ab, 1, abdst, sizeof abdst); reg_name(c, o.cd, 1, cddst, sizeof cddst); reg_name(c, o.muxsum, 1, msdst, sizeof msdst);
    char abm[1700], cdm[1700];
    map_output(o.mapping, ab, abm, sizeof abm); map_output(o.mapping, cd, cdm, sizeof cdm);
    int s = stage;
    if (abdst[0]) { sadd(code, "  ab%d_%s = clamp(%s(%s), -1.0, 1.0);\n", s, mask, cast, abm); }
    if (cddst[0]) { sadd(code, "  cd%d_%s = clamp(%s(%s), -1.0, 1.0);\n", s, mask, cast, cdm); }
    if (!o.mux) snprintf(sum, sizeof sum, "(%s + %s)", ab, cd);
    else snprintf(sum, sizeof sum, "((%s) ? %s(%s) : %s(%s))", (c->flags & MUX_MSB) ? "r0.a >= 0.5" : "(uint(r0.a * 255.0) & 1u) == 1u",
                  cast, cd, cast, ab);
    map_output(o.mapping, sum, m, sizeof m);
    if (msdst[0]) sadd(code, "  ms%d_%s = clamp(%s(%s), -1.0, 1.0);\n", s, mask, cast, m);
    if (abdst[0]) {
        sadd(assign, "  %s.%s = ab%d_%s;\n", abdst, mask, s, mask);
        if (!is_alpha && o.ab_b2a) sadd(assign, "  %s.a = ab%d_%s.b;\n", abdst, s, mask);
    }
    if (cddst[0]) {
        sadd(assign, "  %s.%s = cd%d_%s;\n", cddst, mask, s, mask);
        if (!is_alpha && o.cd_b2a) sadd(assign, "  %s.a = cd%d_%s.b;\n", cddst, s, mask);
    }
    if (msdst[0]) sadd(assign, "  %s.%s = ms%d_%s;\n", msdst, mask, s, mask);
}

char *psh_to_hlsl(const PshState *s) {
    Ctx c = { .s = s, .flags = s->control >> 8 };
    int nst = s->control & 0xFF;
    if (nst > 8) nst = 8;
    Str body = {0}, decl = {0};

    int mode[4];
    for (int i = 0; i < 4; i++) mode[i] = (s->stage_program >> (i * 5)) & 0x1F;
    int input_tex[4] = { -1, 0, (int)((s->other_stage_input >> 16) & 0xF), (int)((s->other_stage_input >> 20) & 0xF) };
    for (int i = 0; i < 4; i++) {
        if (mode[i] == 0) { sadd(&body, "  float4 t%d = float4(0,0,0,0);\n", i); continue; }
        if (mode[i] == 4) { sadd(&body, "  float4 t%d = pin.t%d;\n", i, i); continue; }        /* PASSTHRU */
        if ((mode[i] == 6 || mode[i] == 7) && i >= 1 && input_tex[i] >= 0 && input_tex[i] < i) {   /* BUMPENVMAP(_LUM) */
            int src = input_tex[i];
            sadd(&body, "  float4 t%d = float4(0,0,0,0);\n"
                        "  if (k_tex_flags[%d].y != 0u) {\n"
                        "    float2 dsdt = float2(sign3(t%d.b), sign3(t%d.g));\n"
                        "    dsdt = float2(k_bump_mat[%d].x * dsdt.x + k_bump_mat[%d].z * dsdt.y, k_bump_mat[%d].y * dsdt.x + k_bump_mat[%d].w * dsdt.y);\n"
                        "    float2 uv = pin.t%d.xy + dsdt;\n"
                        "    if (k_tex_flags[%d].x == 0u) uv /= k_tex_size[%d].xy;\n"
                        "    t%d = apply_swz(tex%d.Sample(smp%d, uv), k_tex_flags[%d].w);\n",
                 i, i, src, src, i, i, i, i, i, i, i, i, i, i, i);
            if (mode[i] == 7) sadd(&body, "    t%d = t%d * (k_bump_scale[%d].x * t%d.r + k_bump_offset[%d].x);\n", i, i, i, src, i);
            sadd(&body, "  }\n");
            continue;
        }
        sadd(&body, "  float4 t%d = float4(0,0,0,0);\n"
                    "  if (k_tex_flags[%d].y != 0u) { float w = pin.t%d.w; float2 uv = pin.t%d.xy / (w == 0.0 ? 1.0 : w);\n"
                    "    if (k_tex_flags[%d].x == 0u) uv /= k_tex_size[%d].xy;\n"
                    "    t%d = smpl(tex%d, smp%d, uv, k_tex_flags[%d].z, k_tex_flags[%d].w); }\n",
             i, i, i, i, i, i, i, i, i, i, i);
    }
    sadd(&body, "  float4 v0 = pin.d0, v1 = pin.d1;\n  float4 r0 = float4(0,0,0,0), r1 = float4(0,0,0,0);\n");
    sadd(&body, mode[0] != 0 ? "  r0.a = t0.a;\n" : "  r0.a = 1.0;\n");
    sadd(&body, "  float4 pFog = float4(k_fog.rgb, clamp(pin.fog.x, 0.0, 1.0));\n");

    for (int i = 0; i < nst; i++) {
        c.cur_stage = i;
        Str code = {0}, assign = {0};
        sadd(&decl, "  float3 ab%d_rgb=0, cd%d_rgb=0, ms%d_rgb=0; float ab%d_a=0, cd%d_a=0, ms%d_a=0;\n", i, i, i, i, i, i);
        stage_half(&c, &code, &assign, parse_inputs(s->rgb_icw[i]), parse_output(s->rgb_ocw[i]), 0, i);
        stage_half(&c, &code, &assign, parse_inputs(s->alpha_icw[i]), parse_output(s->alpha_ocw[i]), 1, i);
        sadd(&body, "  /* stage %d */\n%s%s", i, code.p ? code.p : "", assign.p ? assign.p : "");
        free(code.p); free(assign.p);
    }

    if (s->final0 || s->final1) {
        c.cur_stage = 8;
        int fl = s->final1 & 0xFF;
        c.final_clamp_sum = fl & 0x80; c.final_inv_v1 = fl & 0x40; c.final_inv_r0 = fl & 0x20;
        Inputs f0 = parse_inputs(s->final0), f1 = parse_inputs(s->final1);
        char e[300], f[300], a[300], b[300], cc[300], d[300], g[300];
        input_expr(&c, f1.a, 0, e, sizeof e); input_expr(&c, f1.b, 0, f, sizeof f);
        snprintf(c.var_e, sizeof c.var_e, "%s", e); snprintf(c.var_f, sizeof c.var_f, "%s", f);
        input_expr(&c, f0.a, 0, a, sizeof a); input_expr(&c, f0.b, 0, b, sizeof b);
        input_expr(&c, f0.c, 0, cc, sizeof cc); input_expr(&c, f0.d, 0, d, sizeof d);
        input_expr(&c, f1.c, 1, g, sizeof g);
        sadd(&body, "  /* final combiner */\n  float4 fragColor;\n  fragColor.rgb = _f3(%s) + lerp(_f3(%s), _f3(%s), _f3(%s));\n  fragColor.a = %s;\n",
             d, cc, b, a, g);
    } else {
        sadd(&body, "  float4 fragColor = float4(r0.rgb, r0.a);\n");
    }

    const char *cmp = NULL;
    switch (s->alpha_func) {
    case 0x201: cmp = "<"; break; case 0x202: cmp = "=="; break; case 0x203: cmp = "<="; break;
    case 0x204: cmp = ">"; break; case 0x205: cmp = "!="; break; case 0x206: cmp = ">="; break;
    default: break;
    }
    if (s->alpha_test) {
        if (s->alpha_func == 0x200) sadd(&body, "  discard;\n");
        else if (cmp) sadd(&body, "  { int fa = int(round(fragColor.a * 255.0)); if (!(fa %s int(k_alpha_ref))) discard; }\n", cmp);
    }

    Str out = {0};
    sadd(&out,
        "struct VSOut {\n"
        "  float4 pos : SV_Position;\n"
        "  float4 d0  : COLOR0;\n"
        "  float4 d1  : COLOR1;\n"
        "  float4 b0  : TEXCOORD0;\n"
        "  float4 b1  : TEXCOORD1;\n"
        "  float4 fog : TEXCOORD2;\n"
        "  float4 t0  : TEXCOORD3;\n"
        "  float4 t1  : TEXCOORD4;\n"
        "  float4 t2  : TEXCOORD5;\n"
        "  float4 t3  : TEXCOORD6;\n"
        "};\n"
        "cbuffer PshK : register(b0) {\n"
        "  float4 k_c0[9];\n"
        "  float4 k_c1[9];\n"
        "  float4 k_fog;\n"
        "  float4 k_tex_size[4];\n"
        "  uint4  k_tex_flags[4];\n"
        "  float4 k_bump_mat[4];\n"
        "  float4 k_bump_scale[4];\n"
        "  float4 k_bump_offset[4];\n"
        "  uint   k_alpha_ref;\n"
        "  uint3  k_pad;\n"
        "};\n"
        "Texture2D<float4> tex0 : register(t0);\n"
        "Texture2D<float4> tex1 : register(t1);\n"
        "Texture2D<float4> tex2 : register(t2);\n"
        "Texture2D<float4> tex3 : register(t3);\n"
        "SamplerState smp0 : register(s0);\n"
        "SamplerState smp1 : register(s1);\n"
        "SamplerState smp2 : register(s2);\n"
        "SamplerState smp3 : register(s3);\n"
        "SamplerState smp_lin : register(s4);\n"
        "static float3 _f3(float x)  { return float3(x, x, x); }\n"
        "static float3 _f3(float3 x) { return x; }\n"
        "static float  _f1(float x)  { return x; }\n"
        "static float sign3(float x) { x *= 255.0; return x >= 128.0 ? (x - 256.0) / 127.0 : x / 127.0; }\n"
        "static float4 apply_swz(float4 c, uint swz) {\n"
        "  if (swz == 1u) c.a = 1.0;\n"
        "  else if (swz == 2u) c = c.argb;\n"
        "  return c;\n"
        "}\n"
        "static float4 smpl(Texture2D<float4> t, SamplerState s, float2 uv, uint hq, uint swz) {\n"
        "  if (hq == 0u) return apply_swz(t.Sample(s, uv), swz);\n"
        "  uint tw, th; t.GetDimensions(tw, th);\n"
        "  float2 sz = float2(tw, th);\n"
        "  float2 x = uv * sz - 0.5, ix = floor(x), f = x - ix, f2 = f * f, f3 = f2 * f, omf = 1.0 - f;\n"
        "  float2 w0 = omf * omf * omf / 6.0, w1 = (3.0 * f3 - 6.0 * f2 + 4.0) / 6.0;\n"
        "  float2 w2 = (-3.0 * f3 + 3.0 * f2 + 3.0 * f + 1.0) / 6.0, w3 = f3 / 6.0;\n"
        "  float2 g0 = w0 + w1, g1 = w2 + w3;\n"
        "  float2 p0 = (ix - 1.0 + w1 / g0 + 0.5) / sz, p1 = (ix + 1.0 + w3 / g1 + 0.5) / sz;\n"
        "  float4 r = g0.y * (g0.x * t.Sample(smp_lin, float2(p0.x, p0.y)) + g1.x * t.Sample(smp_lin, float2(p1.x, p0.y))) +\n"
        "             g1.y * (g0.x * t.Sample(smp_lin, float2(p0.x, p1.y)) + g1.x * t.Sample(smp_lin, float2(p1.x, p1.y)));\n"
        "  return apply_swz(r, swz);\n"
        "}\n"
        "float4 fs_main(VSOut pin) : SV_Target {\n"
        "%s%s  return fragColor;\n"
        "}\n", decl.p ? decl.p : "", body.p ? body.p : "");
    free(decl.p); free(body.p);
    return out.p;
}
