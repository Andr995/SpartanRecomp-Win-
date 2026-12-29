/* Keyboard, mouse and game controller input on Windows (port of runtime/input.m).
 *
 * Uses Windows Virtual-Key codes (VK_*, 0..255). Rage moves default to Ctrl + Left click and
 * Ctrl + Shift + Left click (the Windows equivalent of macOS Cmd + click).
 */
#include "win_compat.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "input.h"
#include "nv2a.h"
#include "paths.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
void display_win32_mouselook(int on);

void input_log(const char *fmt, ...) {
    static FILE *f;
    static int off = -1;
    if (off < 0) off = getenv("STW_NOINPUTLOG") != NULL || getenv("STW_HEADLESS") != NULL || !getenv("STW_INPUTLOG");
    if (off) return;
    if (!f) {
        char lp[1100];
        stw_path(lp, sizeof lp, "stw_input.log");
        f = fopen(lp, "w");
        if (!f) { off = 1; return; }
    }
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    fprintf(f, "%8.3f ", (t.tv_sec % 100000) + t.tv_nsec / 1e9);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fflush(f);
}

static uint8_t keys[256], mbtn[8];
static int mods_held, mouselook;
static double acc_dx, acc_scroll;
static double zoom_level;

/* ---- default Windows VK_* bindings ---- */
static const struct { const char *name; StwBinding def; } actions[STW_NACTIONS] = {
    [ACT_FORWARD]  = { "Move forward",                        { 1, 'W',       0 } },
    [ACT_BACK]     = { "Move back",                           { 1, 'S',       0 } },
    [ACT_LEFT]     = { "Move left",                           { 1, 'A',       0 } },
    [ACT_RIGHT]    = { "Move right",                          { 1, 'D',       0 } },
    [ACT_WALK]     = { "Walk (hold)",                         { 1, VK_SHIFT,  0 } },
    [ACT_JUMP]     = { "Jump",                                { 1, VK_SPACE,  0 } },
    [ACT_INTERACT] = { "Interact / use object",               { 1, 'E',       0 } },
    [ACT_ATTACK1]  = { "Attack 1",                            { 2, 0,         0 } },
    [ACT_ATTACK2]  = { "Attack 2",                            { 2, 0,         MOD_SHIFT } },
    [ACT_SHIELD]   = { "Shield (+ attack = shield bash)",     { 2, 1,         0 } },
    [ACT_RAGE1]    = { "Rage move 1",                         { 2, 0,         MOD_CTRL } },
    [ACT_RAGE2]    = { "Rage move 2",                         { 2, 0,         MOD_CTRL | MOD_SHIFT } },
    [ACT_ACCEPT]   = { "Accept (menus)",                      { 1, VK_RETURN, 0 } },
    [ACT_PAUSE]    = { "Pause menu / back",                   { 1, VK_ESCAPE, 0 } },
    [ACT_SELECT]   = { "Back button",                         { 1, VK_TAB,    0 } },
    [ACT_NAV_UP]   = { "D-pad up / roll up",                  { 1, VK_UP,     0 } },
    [ACT_NAV_DOWN] = { "D-pad down / roll down",              { 1, VK_DOWN,   0 } },
    [ACT_NAV_LEFT] = { "D-pad left / roll left",              { 1, VK_LEFT,   0 } },
    [ACT_NAV_RIGHT]= { "D-pad right / roll right",            { 1, VK_RIGHT,  0 } },
    [ACT_BLACK]    = { "Black button",                        { 1, 'Z',       0 } },
    [ACT_WHITE]    = { "White button",                        { 1, 'C',       0 } },
    [ACT_RTRIGGER] = { "Right trigger",                       { 1, 'Q',       0 } },
    [ACT_START]    = { "Start button (title screen / cont.)", { 1, VK_RETURN, MOD_SHIFT } },
};

const char *stw_action_name(int a) { return a >= 0 && a < STW_NACTIONS ? actions[a].name : "?"; }
static StwBinding binds[STW_NACTIONS];
static void binds_defaults(void) { for (int i = 0; i < STW_NACTIONS; i++) binds[i] = actions[i].def; }

const char *stw_key_name(int code) {
    static char buf[24];
    if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9')) {
        buf[0] = (char)code; buf[1] = 0;
        return buf;
    }
    switch (code) {
    case VK_RETURN:  return "Enter";
    case VK_ESCAPE:  return "Esc";
    case VK_SPACE:   return "Space";
    case VK_TAB:     return "Tab";
    case VK_BACK:    return "Backspace";
    case VK_DELETE:  return "Delete";
    case VK_INSERT:  return "Insert";
    case VK_HOME:    return "Home";
    case VK_END:     return "End";
    case VK_PRIOR:   return "Page Up";
    case VK_NEXT:    return "Page Down";
    case VK_UP:      return "Up arrow";
    case VK_DOWN:    return "Down arrow";
    case VK_LEFT:    return "Left arrow";
    case VK_RIGHT:   return "Right arrow";
    case VK_SHIFT:   case VK_LSHIFT:   case VK_RSHIFT:   return "Shift";
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return "Ctrl";
    case VK_MENU:    case VK_LMENU:    case VK_RMENU:    return "Alt";
    case VK_LWIN:    case VK_RWIN:                       return "Win";
    case VK_CAPITAL: return "Caps Lock";
    case VK_OEM_1:   return ";";
    case VK_OEM_PLUS:   return "=";
    case VK_OEM_COMMA:  return ",";
    case VK_OEM_MINUS:  return "-";
    case VK_OEM_PERIOD: return ".";
    case VK_OEM_2:   return "/";
    case VK_OEM_3:   return "`";
    case VK_OEM_4:   return "[";
    case VK_OEM_5:   return "\\";
    case VK_OEM_6:   return "]";
    case VK_OEM_7:   return "'";
    }
    if (code >= VK_F1 && code <= VK_F12) { snprintf(buf, sizeof buf, "F%d", code - VK_F1 + 1); return buf; }
    if (code >= VK_NUMPAD0 && code <= VK_NUMPAD9) { snprintf(buf, sizeof buf, "Numpad %d", code - VK_NUMPAD0); return buf; }
    snprintf(buf, sizeof buf, "VK %d", code);
    return buf;
}

/* ---- settings: stw_settings.txt ---- */
#define SENS_MIN 0.01
#define SENS_MAX 2.0
static StwSettings cfg = { 0.13333, 2, 0, 0, 1, 0, "", "" };
static int cfg_loaded;

static int default_xbox_lang(void) {
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
    case LANG_ITALIAN: return 6;
    case LANG_FRENCH:  return 4;
    case LANG_GERMAN:  return 3;
    case LANG_SPANISH: return 5;
    default:           return 1;
    }
}

static int valid_xbox_lang(int v) {
    return (v == 1 || v == 3 || v == 4 || v == 5 || v == 6) ? v : 1;
}

static void cfg_load(void) {
    if (cfg_loaded) return;
    cfg_loaded = 1;
    cfg.bloom_hq = 1;
    cfg.aniso = 3;
    cfg.color_profile = 0;
    cfg.vibrance = 0;
    cfg.gamma = 100;
    cfg.deband = 1;
    cfg.vignette = 0;
    cfg.bicubic = 1;
    cfg.vsync = 0;
    cfg.language = default_xbox_lang();
    binds_defaults();
    stw_pad_defaults(&cfg.pad);
    char sp[1100];
    stw_path(sp, sizeof sp, "stw_settings.txt");
    FILE *f = fopen(sp, "r");
    if (f) {
        char line[1100]; double v; int n, k, c, m;
        double ver = 1;
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            if (!strncmp(line, "game_root=", 10)) snprintf(cfg.game_root, sizeof cfg.game_root, "%s", line + 10);
            else if (!strncmp(line, "iso=", 4)) snprintf(cfg.iso, sizeof cfg.iso, "%s", line + 4);
            else if (!strncmp(line, "pad_map=", 8)) {
                int pm[PO_COUNT];
                int got = sscanf(line + 8, "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d",
                                 &pm[0], &pm[1], &pm[2], &pm[3], &pm[4], &pm[5], &pm[6], &pm[7],
                                 &pm[8], &pm[9], &pm[10], &pm[11], &pm[12], &pm[13], &pm[14], &pm[15]);
                if (got == PO_COUNT)
                    for (int i = 0; i < PO_COUNT; i++) cfg.pad.map[i] = (pm[i] >= -1 && pm[i] < PS_COUNT) ? pm[i] : cfg.pad.map[i];
            }
            else if (sscanf(line, "pad_dz_left=%lf", &v) == 1) cfg.pad.dz_left = (float)fmin(fmax(v, 0), 0.5);
            else if (sscanf(line, "pad_dz_right=%lf", &v) == 1) cfg.pad.dz_right = (float)fmin(fmax(v, 0), 0.5);
            else if (sscanf(line, "pad_sens_right=%lf", &v) == 1) cfg.pad.sens_right = (float)fmin(fmax(v, 0.25), 3.0);
            else if (sscanf(line, "pad_trig=%lf", &v) == 1) cfg.pad.trig_thresh = (float)fmin(fmax(v, 0.05), 0.95);
            else if (sscanf(line, "pad_inv_ly=%lf", &v) == 1) cfg.pad.invert_ly = v != 0;
            else if (sscanf(line, "pad_inv_ry=%lf", &v) == 1) cfg.pad.invert_ry = v != 0;
            else if (sscanf(line, "pad_swap=%lf", &v) == 1) cfg.pad.swap_face = v != 0;
            else if (sscanf(line, "pad_rumble=%lf", &v) == 1) cfg.pad.rumble = v != 0;
            else if (sscanf(line, "pad_rumble_strength=%lf", &v) == 1) cfg.pad.rumble_strength = (float)fmin(fmax(v, 0), 1);
            else if (sscanf(line, "version=%lf", &v) == 1) ver = v;
            else if (sscanf(line, "sensitivity=%lf", &v) == 1 && v >= SENS_MIN && v <= SENS_MAX) cfg.sens = v;
            else if (sscanf(line, "scale=%lf", &v) == 1 && v >= 1 && v <= 4) cfg.scale = (int)v == 1 ? 0 : (int)v == 2 ? 2 : (int)v;
            else if (sscanf(line, "res=%lf", &v) == 1 && v >= 0 && v <= 4) cfg.scale = (int)v;
            else if (sscanf(line, "aa=%lf", &v) == 1 && v >= 0 && v <= 6) cfg.aa = (int)v;
            else if (sscanf(line, "sharpen=%lf", &v) == 1 && v >= 0 && v <= 100) cfg.sharpen = (int)v;
            else if (sscanf(line, "raytrace=%lf", &v) == 1) cfg.raytrace = v == 1;
            else if (sscanf(line, "cheat_health=%lf", &v) == 1) cfg.cheat_health = v == 1;
            else if (sscanf(line, "cheat_power=%lf", &v) == 1) cfg.cheat_power = v == 1;
            else if (sscanf(line, "cheat_arrows=%lf", &v) == 1) cfg.cheat_arrows = v == 1;
            else if (sscanf(line, "bloomhq=%lf", &v) == 1) cfg.bloom_hq = v != 0;
            else if (sscanf(line, "aniso=%lf", &v) == 1 && v >= 0 && v <= 3) cfg.aniso = (int)v;
            else if (sscanf(line, "color_profile=%lf", &v) == 1 && v >= 0 && v <= 3) cfg.color_profile = (int)v;
            else if (sscanf(line, "vibrance=%lf", &v) == 1 && v >= 0 && v <= 100) cfg.vibrance = (int)v;
            else if (sscanf(line, "gamma=%lf", &v) == 1 && v >= 70 && v <= 140) cfg.gamma = (int)v;
            else if (sscanf(line, "deband=%lf", &v) == 1) cfg.deband = v != 0;
            else if (sscanf(line, "vignette=%lf", &v) == 1) cfg.vignette = v != 0;
            else if (sscanf(line, "bicubic=%lf", &v) == 1) cfg.bicubic = v != 0;
            else if (sscanf(line, "vsync=%lf", &v) == 1) cfg.vsync = v != 0;
            else if (sscanf(line, "language=%lf", &v) == 1) cfg.language = valid_xbox_lang((int)v);
            else if (sscanf(line, "hud=%lf", &v) == 1) cfg.hud = v != 0;
            else if (sscanf(line, "fullscreen=%lf", &v) == 1) cfg.fullscreen = v != 0;
            else if (sscanf(line, "launcher=%lf", &v) == 1) cfg.show_launcher = v != 0;
            else if (sscanf(line, "widescreen=%lf", &v) == 1) cfg.widescreen = v != 0;
            else if (sscanf(line, "bind%d=%d,%d,%d", &n, &k, &c, &m) == 4 &&
                     n >= 0 && n < STW_NACTIONS && k >= 0 && k <= 2 && c >= 0 && c < 256)
                binds[n] = (StwBinding){ k, c, m & 15 };
        }
        fclose(f);
        if (ver < 5) binds_defaults();   /* version 4 stored macOS keycodes; reset bindings to Windows VK_* codes */
    }
    if (getenv("STW_MOUSE_SENS")) cfg.sens = atof(getenv("STW_MOUSE_SENS"));
}

static void cfg_save(void) {
    char sp[1100];
    stw_path(sp, sizeof sp, "stw_settings.txt");
    FILE *f = fopen(sp, "w");
    if (!f) return;
    fprintf(f, "version=5\nsensitivity=%.5f\nres=%d\nhud=%d\nfullscreen=%d\nlauncher=%d\nwidescreen=%d\n",
            cfg.sens, cfg.scale, cfg.hud, cfg.fullscreen, cfg.show_launcher, cfg.widescreen);
    for (int i = 0; i < STW_NACTIONS; i++)
        fprintf(f, "bind%d=%d,%d,%d\n", i, binds[i].kind, binds[i].code, binds[i].mods);
    fprintf(f, "aa=%d\nsharpen=%d\nbloomhq=%d\n", cfg.aa, cfg.sharpen, cfg.bloom_hq);
    fprintf(f, "aniso=%d\ncolor_profile=%d\nvibrance=%d\ngamma=%d\ndeband=%d\nvignette=%d\nbicubic=%d\nvsync=%d\nlanguage=%d\n",
            cfg.aniso, cfg.color_profile, cfg.vibrance, cfg.gamma, cfg.deband, cfg.vignette, cfg.bicubic, cfg.vsync, cfg.language);
    fprintf(f, "raytrace=%d\ncheat_health=%d\ncheat_power=%d\ncheat_arrows=%d\n",
            cfg.raytrace, cfg.cheat_health, cfg.cheat_power, cfg.cheat_arrows);
    fprintf(f, "game_root=%s\niso=%s\n", cfg.game_root, cfg.iso);
    fprintf(f, "pad_map=");
    for (int i = 0; i < PO_COUNT; i++) fprintf(f, "%d%s", cfg.pad.map[i], i + 1 < PO_COUNT ? "," : "\n");
    fprintf(f, "pad_dz_left=%.3f\npad_dz_right=%.3f\npad_sens_right=%.3f\npad_trig=%.3f\npad_inv_ly=%d\npad_inv_ry=%d\npad_swap=%d\npad_rumble=%d\npad_rumble_strength=%.3f\n",
            cfg.pad.dz_left, cfg.pad.dz_right, cfg.pad.sens_right, cfg.pad.trig_thresh,
            cfg.pad.invert_ly, cfg.pad.invert_ry, cfg.pad.swap_face, cfg.pad.rumble, cfg.pad.rumble_strength);
    fclose(f);
}

StwSettings stw_settings_get(void) { pthread_mutex_lock(&lock); cfg_load(); StwSettings c = cfg; pthread_mutex_unlock(&lock); return c; }
void stw_settings_put(const StwSettings *c) {
    pthread_mutex_lock(&lock);
    cfg_load();
    cfg = *c;
    if (cfg.sens < SENS_MIN) cfg.sens = SENS_MIN;
    if (cfg.sens > SENS_MAX) cfg.sens = SENS_MAX;
    if (cfg.aa < 0) cfg.aa = 0; else if (cfg.aa > 6) cfg.aa = 6;
    if (cfg.sharpen < 0) cfg.sharpen = 0; else if (cfg.sharpen > 100) cfg.sharpen = 100;
    if (cfg.aniso < 0) cfg.aniso = 0; else if (cfg.aniso > 3) cfg.aniso = 3;
    if (cfg.color_profile < 0) cfg.color_profile = 0; else if (cfg.color_profile > 3) cfg.color_profile = 3;
    if (cfg.vibrance < 0) cfg.vibrance = 0; else if (cfg.vibrance > 100) cfg.vibrance = 100;
    if (cfg.gamma < 70) cfg.gamma = 70; else if (cfg.gamma > 140) cfg.gamma = 140;
    cfg.language = valid_xbox_lang(cfg.language);
    cfg_save();
    pthread_mutex_unlock(&lock);
}
StwBinding stw_binding_get(int a) { pthread_mutex_lock(&lock); cfg_load(); StwBinding b = binds[a]; pthread_mutex_unlock(&lock); return b; }
void stw_binding_put(int a, StwBinding b) { pthread_mutex_lock(&lock); cfg_load(); binds[a] = b; cfg_save(); pthread_mutex_unlock(&lock); }
StwBinding stw_binding_default(int a) { return actions[a].def; }
void stw_bindings_reset(void) { pthread_mutex_lock(&lock); cfg_load(); binds_defaults(); cfg_save(); pthread_mutex_unlock(&lock); }
double input_sensitivity(void) { return stw_settings_get().sens; }

/* ---- window events ---- */
void input_scroll(double d) { pthread_mutex_lock(&lock); acc_scroll += d; pthread_mutex_unlock(&lock); }

static uint16_t canon_vk(uint16_t vk) {
    if (vk == VK_LSHIFT || vk == VK_RSHIFT) return VK_SHIFT;
    if (vk == VK_LCONTROL || vk == VK_RCONTROL) return VK_CONTROL;
    if (vk == VK_LMENU || vk == VK_RMENU) return VK_MENU;
    if (vk == VK_RWIN) return VK_LWIN;
    return vk;
}

void input_key(uint16_t code, int down) {
    code = canon_vk(code);
    if (code >= 256) return;
    pthread_mutex_lock(&lock);
    keys[code] = (uint8_t)(down != 0);
    int m = 0;
    if (keys[VK_SHIFT])   m |= MOD_SHIFT;
    if (keys[VK_LWIN])    m |= MOD_CMD;
    if (keys[VK_CONTROL]) m |= MOD_CTRL;
    if (keys[VK_MENU])    m |= MOD_OPT;
    mods_held = m;
    pthread_mutex_unlock(&lock);
}

void input_mods(int mask) {
    pthread_mutex_lock(&lock);
    mods_held = mask;
    keys[VK_SHIFT]   = (mask & MOD_SHIFT) != 0;
    keys[VK_LWIN]    = (mask & MOD_CMD)   != 0;
    keys[VK_CONTROL] = (mask & MOD_CTRL)  != 0;
    keys[VK_MENU]    = (mask & MOD_OPT)   != 0;
    pthread_mutex_unlock(&lock);
}

void input_release_all(void) {
    pthread_mutex_lock(&lock);
    memset(keys, 0, sizeof keys);
    memset(mbtn, 0, sizeof mbtn);
    mods_held = 0;
    pthread_mutex_unlock(&lock);
}
void input_mouse_button(int b, int down) {
    if (b >= 0 && b < 8) { pthread_mutex_lock(&lock); mbtn[b] = (uint8_t)(down != 0); pthread_mutex_unlock(&lock); }
}
void input_mouse_move(double dx, double dy) {
    (void)dy;
    pthread_mutex_lock(&lock);
    acc_dx += dx;
    pthread_mutex_unlock(&lock);
}
int input_mouselook(void) { return mouselook; }
void input_set_mouselook(int on) {
    if (on == mouselook) return;
    mouselook = on;
    pthread_mutex_lock(&lock);
    acc_dx = acc_scroll = 0;
    zoom_level = 0;
    pthread_mutex_unlock(&lock);
    display_win32_mouselook(on);
}

static int16_t axis(float v) { v = v > 1.f ? 1.f : v < -1.f ? -1.f : v; return (int16_t)(v * 32767.f); }

#define ZOOM_IN_STICK -1
#define LOOK_STICK_CAP 32767.0
static int16_t look_stick(double px, double sens) {
    static double dz = -1;
    if (dz < 0) dz = getenv("STW_MOUSE_DEADZONE") ? atof(getenv("STW_MOUSE_DEADZONE")) : 9000;
    double v = px * sens / 4.0;
    if (v == 0) return 0;
    double a = fabs(v) > 1 ? 1 : fabs(v);
    return (int16_t)((v < 0 ? -1 : 1) * (dz + a * (LOOK_STICK_CAP - dz)));
}
void input_look_reset(void) {}

static int16_t look_axis(double v, double dz) {
    if (v == 0) return 0;
    double a = fabs(v) > 1 ? 1 : fabs(v);
    return (int16_t)((v < 0 ? -1 : 1) * (dz + a * (32767 - dz)));
}
static void apply_look(PadState *p, double dx, double zoom) {
    int16_t lk = look_stick(dx, input_sensitivity());
    if (lk) p->rx = lk;
    static int flip = -1;
    if (flip < 0) flip = getenv("STW_SCROLL_INVERT") && atoi(getenv("STW_SCROLL_INVERT"));
    if (zoom != 0) p->ry = look_axis(zoom, 9000) * ZOOM_IN_STICK * (flip ? -1 : 1);
}

void input_script_mouse(PadState *p, int left, int right, int shift, double dx, double zoom) {
    if (left) p->analog[shift ? 1 : 0] = 255;
    if (right) p->analog[6] = 255;
    apply_look(p, dx, zoom);
}

static int src_down(StwBinding b, const uint8_t *k, const uint8_t *mb) {
    return b.kind == 1 ? (b.code >= 0 && b.code < 256 && k[b.code]) : b.kind == 2 ? (b.code >= 0 && b.code < 8 && mb[b.code]) : 0;
}
static int popcount4(int m) { return (m & 1) + ((m >> 1) & 1) + ((m >> 2) & 1) + ((m >> 3) & 1); }
static int is_active(int act, const uint8_t *k, const uint8_t *mb, int mods) {
    StwBinding b = binds[act];
    if (!b.kind || !src_down(b, k, mb) || (b.mods & ~mods)) return 0;
    for (int j = 0; j < STW_NACTIONS; j++) {
        if (j == act || binds[j].kind != b.kind || binds[j].code != b.code) continue;
        if (!(binds[j].mods & ~mods) && popcount4(binds[j].mods) > popcount4(b.mods)) return 0;
    }
    return 1;
}

static void pad_merge(PadState *d, const PadState *s) {
    d->buttons |= s->buttons;
    for (int i = 0; i < 8; i++) if (s->analog[i] > d->analog[i]) d->analog[i] = s->analog[i];
    if (abs(s->lx) + abs(s->ly) > abs(d->lx) + abs(d->ly)) { d->lx = s->lx; d->ly = s->ly; }
    if (abs(s->rx) + abs(s->ry) > abs(d->rx) + abs(d->ry)) { d->rx = s->rx; d->ry = s->ry; }
}

void input_poll(PadState *p) {
    memset(p, 0, sizeof *p);
    uint8_t k[256], mb[8];
    int mods;
    double dx, scroll;
    pthread_mutex_lock(&lock);
    cfg_load();
    memcpy(k, keys, sizeof k);
    memcpy(mb, mbtn, sizeof mb);
    mods = mods_held;
    dx = acc_dx; scroll = acc_scroll; acc_dx = acc_scroll = 0;
    int on[STW_NACTIONS];
    for (int i = 0; i < STW_NACTIONS; i++) on[i] = is_active(i, k, mb, mods);
    pthread_mutex_unlock(&lock);

    int scene = nv2a_scene_3d();
    int nav = on[ACT_NAV_UP] | on[ACT_NAV_DOWN] | on[ACT_NAV_LEFT] | on[ACT_NAV_RIGHT];
    int roll = on[ACT_SHIELD] && on[ACT_JUMP] && nav;
    float mx = (float)(on[ACT_RIGHT] - on[ACT_LEFT]), my = (float)(on[ACT_FORWARD] - on[ACT_BACK]);
    if (roll) { mx = (float)(on[ACT_NAV_RIGHT] - on[ACT_NAV_LEFT]); my = (float)(on[ACT_NAV_UP] - on[ACT_NAV_DOWN]); }
    float len = sqrtf(mx * mx + my * my);
    if (len > 0.f) {
        float mag = (on[ACT_WALK] && !roll) ? 0.45f : 1.0f;
        p->lx = axis(mx / len * mag);
        p->ly = axis(my / len * mag);
    }
    if (!roll) {
        if (on[ACT_NAV_UP])    p->buttons |= 0x1;
        if (on[ACT_NAV_DOWN])  p->buttons |= 0x2;
        if (on[ACT_NAV_LEFT])  p->buttons |= 0x4;
        if (on[ACT_NAV_RIGHT]) p->buttons |= 0x8;
    }
    if (!scene) {
        if (on[ACT_FORWARD]) p->buttons |= 0x1;
        if (on[ACT_BACK])    p->buttons |= 0x2;
        if (on[ACT_LEFT])    p->buttons |= 0x4;
        if (on[ACT_RIGHT])   p->buttons |= 0x8;
        float ax = (float)((on[ACT_RIGHT] | on[ACT_NAV_RIGHT]) - (on[ACT_LEFT] | on[ACT_NAV_LEFT]));
        float ay = (float)((on[ACT_FORWARD] | on[ACT_NAV_UP]) - (on[ACT_BACK] | on[ACT_NAV_DOWN]));
        float al = sqrtf(ax * ax + ay * ay);
        if (al > 0.f) { p->lx = axis(ax / al); p->ly = axis(ay / al); }
    }
    if (on[ACT_PAUSE]) { if (scene) p->buttons |= 0x10; else p->analog[1] = 255; }
    if (on[ACT_ACCEPT]) p->analog[0] = 255;
    if (!scene && (on[ACT_ACCEPT] || on[ACT_ATTACK1])) p->buttons |= 0x10;
    if (on[ACT_START]) p->buttons |= 0x10;
    if (on[ACT_SELECT]) p->buttons |= 0x20;
    if (on[ACT_INTERACT]) p->analog[2] = 255;
    if (on[ACT_JUMP]) p->analog[3] = 255;
    if (on[ACT_BLACK]) p->analog[4] = 255;
    if (on[ACT_WHITE]) p->analog[5] = 255;
    if (on[ACT_ATTACK1]) p->analog[0] = 255;
    if (on[ACT_ATTACK2]) p->analog[1] = 255;
    if (on[ACT_SHIELD]) p->analog[6] = 255;
    if (on[ACT_RTRIGGER]) p->analog[7] = 255;
    if (on[ACT_RAGE1]) { p->buttons |= 0x40; p->analog[0] = 255; }
    if (on[ACT_RAGE2]) { p->buttons |= 0x40; p->analog[1] = 255; }

    static double scroll_gain = -1;
    if (scroll_gain < 0) scroll_gain = getenv("STW_SCROLL_SENS") ? atof(getenv("STW_SCROLL_SENS")) : 1.0;
    zoom_level = zoom_level * 0.8 + scroll * 0.5 * scroll_gain;
    if (fabs(zoom_level) < 0.02) zoom_level = 0;
    if (mouselook && scene) apply_look(p, dx, zoom_level);

    PadRaw raw;
    if (stw_pad_read(0, &raw)) {
        PadState gp;
        pthread_mutex_lock(&lock);
        StwPadCfg pc = cfg.pad;
        pthread_mutex_unlock(&lock);
        stw_pad_map(&raw, &pc, &gp);
        pad_merge(p, &gp);
    }
}

int input_poll_port(int port, PadState *p) {
    if (port == 0) { input_poll(p); return 0; }
    memset(p, 0, sizeof *p);
    PadRaw raw;
    if (port < 0 || port >= 4 || !stw_pad_read(port, &raw)) return 1;
    pthread_mutex_lock(&lock);
    cfg_load();
    StwPadCfg pc = cfg.pad;
    pthread_mutex_unlock(&lock);
    stw_pad_map(&raw, &pc, p);
    return 0;
}
