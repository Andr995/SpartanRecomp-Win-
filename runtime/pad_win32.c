/* Game controllers on Windows via XInput (dynamically loaded so no SDK redistributable is required).
 * Supports up to 4 hot-plugged controllers, rumble with a 15 s safety timeout, button remapping,
 * dead zones, Nintendo face-button swap, and STW_FAKEPAD / STW_FAKEPAD_SCRIPT for automated testing.
 */
#include "win_compat.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "input.h"

#define MAXPADS 4

/* Minimal XInput definitions (avoid compile-time link dependency on a specific xinput version) */
typedef struct {
    WORD  wButtons;
    BYTE  bLeftTrigger;
    BYTE  bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
} StwXIGamepad;

typedef struct {
    DWORD        dwPacketNumber;
    StwXIGamepad Gamepad;
} StwXIState;

typedef struct {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
} StwXIVibration;

typedef DWORD (WINAPI *PFN_XInputGetState)(DWORD, StwXIState *);
typedef DWORD (WINAPI *PFN_XInputSetState)(DWORD, StwXIVibration *);

static PFN_XInputGetState pXInputGetState;
static PFN_XInputSetState pXInputSetState;

void stw_pad_defaults(StwPadCfg *c) {
    static const int def[PO_COUNT] = {
        PS_A, PS_B, PS_X, PS_Y, PS_LB, PS_RB, PS_LT, PS_RT,
        PS_MENU, PS_OPTIONS, PS_LS, PS_RS, PS_DUP, PS_DDOWN, PS_DLEFT, PS_DRIGHT
    };
    memcpy(c->map, def, sizeof def);
    c->dz_left = 0.05f;
    c->dz_right = 0.05f;
    c->sens_right = 1.0f;
    c->trig_thresh = 0.35f;
    c->invert_ly = c->invert_ry = 0;
    c->swap_face = 0;
    c->rumble = 1;
    c->rumble_strength = 0.8f;
}

const char *stw_pad_src_name(int s) {
    static const char *n[PS_COUNT] = {
        "A (bottom button)", "B (right button)", "X (left button)", "Y (top button)",
        "LB (left bumper)", "RB (right bumper)", "LT (left trigger)", "RT (right trigger)",
        "Menu (Start / Options)", "View (Back / Share)", "Home (guide)",
        "Left stick click", "Right stick click",
        "D-pad up", "D-pad down", "D-pad left", "D-pad right",
        "Paddle 1", "Paddle 2", "Paddle 3", "Paddle 4", "Touchpad click"
    };
    return s >= 0 && s < PS_COUNT ? n[s] : "(none)";
}

const char *stw_pad_out_name(int o) {
    static const char *n[PO_COUNT] = {
        "A", "B", "X", "Y", "Black", "White", "Left trigger", "Right trigger",
        "Start", "Back", "Left stick click", "Right stick click",
        "D-pad up", "D-pad down", "D-pad left", "D-pad right"
    };
    return o >= 0 && o < PO_COUNT ? n[o] : "?";
}

static void stick(float x, float y, float dz, float scale, int invert_y, int16_t *ox, int16_t *oy) {
    float m = hypotf(x, y);
    if (m <= dz || m < 1e-6f) { *ox = *oy = 0; return; }
    float k = (m - dz) / (1.0f - dz) * scale;
    if (k > 1.f) k = 1.f;
    float nx = x / m * k, ny = y / m * k * (invert_y ? -1.f : 1.f);
    *ox = (int16_t)lrintf(nx * 32767.f);
    *oy = (int16_t)lrintf(ny * 32767.f);
}

void stw_pad_map(const PadRaw *raw, const StwPadCfg *c, PadState *o) {
    float src[PS_COUNT];
    memcpy(src, raw->src, sizeof src);
    if (c->swap_face) {
        float t = src[PS_A]; src[PS_A] = src[PS_B]; src[PS_B] = t;
        t = src[PS_X]; src[PS_X] = src[PS_Y]; src[PS_Y] = t;
    }
    memset(o, 0, sizeof *o);
    for (int out = 0; out < PO_COUNT; out++) {
        int s = c->map[out];
        float v = (s >= 0 && s < PS_COUNT) ? src[s] : 0.f;
        if (v < 0.f) v = 0.f;
        if (v > 1.f) v = 1.f;
        int is_trigger_src = (s == PS_LT || s == PS_RT);
        int on = v >= (is_trigger_src ? c->trig_thresh : 0.5f);
        if (out <= PO_RT) o->analog[out] = (uint8_t)lrintf(v * 255.f);
        else switch (out) {
            case PO_START:  if (on) o->buttons |= 0x10; break;
            case PO_BACK:   if (on) o->buttons |= 0x20; break;
            case PO_LTHUMB: if (on) o->buttons |= 0x40; break;
            case PO_RTHUMB: if (on) o->buttons |= 0x80; break;
            case PO_DUP:    if (on) o->buttons |= 0x01; break;
            case PO_DDOWN:  if (on) o->buttons |= 0x02; break;
            case PO_DLEFT:  if (on) o->buttons |= 0x04; break;
            case PO_DRIGHT: if (on) o->buttons |= 0x08; break;
        }
    }
    for (int i = 0; i <= PO_RT; i++) if (o->analog[i] < 10) o->analog[i] = 0;
    stick(raw->lx, raw->ly, c->dz_left, 1.0f, c->invert_ly, &o->lx, &o->ly);
    stick(raw->rx, raw->ry, c->dz_right, c->sens_right, c->invert_ry, &o->rx, &o->ry);
}

typedef struct {
    int used, fake, xuser;
    PadRaw fraw;
    char name[96];
    uint64_t rumble_until_ms;
    int rumbling;
} PadSlot;

static PadSlot slots[MAXPADS];
static int nslots;
static pthread_mutex_t pad_mu = PTHREAD_MUTEX_INITIALIZER;
static int started, headless;
static struct timespec t_start;
static uint64_t last_probe_ms;

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000ull + (uint64_t)(t.tv_nsec / 1000000L);
}

/* ---- fake pad support for headless / scripted tests ---- */
typedef struct { double t; char cmd[40]; } FakeEv;
static FakeEv fev[256];
static int nfev, fnext;

static int src_by_name(const char *n) {
    static const char *names[PS_COUNT] = {
        "a", "b", "x", "y", "lb", "rb", "lt", "rt", "menu", "options", "home", "ls", "rs",
        "dup", "ddown", "dleft", "dright", "paddle1", "paddle2", "paddle3", "paddle4", "touchpad"
    };
    for (int i = 0; i < PS_COUNT; i++) if (!strcmp(n, names[i])) return i;
    return -1;
}
static void add_fake_locked(void) {
    if (nslots >= MAXPADS) return;
    PadSlot *s = &slots[nslots++];
    memset(s, 0, sizeof *s);
    s->used = 1; s->fake = 1; s->xuser = -1;
    snprintf(s->name, sizeof s->name, "Fake pad");
}
static void fake_apply_locked(const char *cmd) {
    if (!strcmp(cmd, "plug")) { add_fake_locked(); return; }
    if (!strcmp(cmd, "unplug")) {
        for (int i = nslots - 1; i >= 0; i--) {
            if (slots[i].fake) {
                memmove(&slots[i], &slots[i + 1], (size_t)(nslots - i - 1) * sizeof *slots);
                nslots--;
                return;
            }
        }
        return;
    }
    char b[40]; snprintf(b, sizeof b, "%s", cmd);
    char *eq = strchr(b, '=');
    if (!eq) return;
    *eq = 0;
    float v = (float)atof(eq + 1);
    int port = 0;
    char *name = b;
    if (b[0] == 'p' && b[1] >= '0' && b[1] <= '9' && b[2] == '.') { port = b[1] - '0'; name = b + 3; }
    if (port >= nslots || !slots[port].fake) return;
    PadRaw *r = &slots[port].fraw;
    if (!strcmp(name, "lx")) r->lx = v;
    else if (!strcmp(name, "ly")) r->ly = v;
    else if (!strcmp(name, "rx")) r->rx = v;
    else if (!strcmp(name, "ry")) r->ry = v;
    else { int s = src_by_name(name); if (s >= 0) r->src[s] = v; }
}
static void fake_advance_locked(void) {
    if (fnext >= nfev) return;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    double now = (t.tv_sec - t_start.tv_sec) + (t.tv_nsec - t_start.tv_nsec) / 1e9;
    while (fnext < nfev && fev[fnext].t <= now) fake_apply_locked(fev[fnext++].cmd);
}
static void parse_fake_script(const char *s) {
    for (const char *q = s; *q && nfev < 256;) {
        double at = strtod(q, (char **)&q);
        if (*q == ':') q++;
        while (*q && *q != ';') {
            char cmd[40]; int n = 0;
            while (*q && *q != ',' && *q != ';' && n < 39) cmd[n++] = *q++;
            cmd[n] = 0;
            if (n && nfev < 256) { fev[nfev].t = at; strcpy(fev[nfev].cmd, cmd); nfev++; }
            if (*q == ',') q++;
        }
        if (*q == ';') q++;
    }
}

static void refresh_xinput_locked(int force) {
    if (headless || !pXInputGetState) return;
    uint64_t t = now_ms();
    /* Stop any expired 15 s rumble */
    for (int i = 0; i < nslots; i++) {
        if (!slots[i].fake && slots[i].rumbling && t >= slots[i].rumble_until_ms && pXInputSetState) {
            StwXIVibration z = { 0, 0 };
            pXInputSetState((DWORD)slots[i].xuser, &z);
            slots[i].rumbling = 0;
        }
    }
    if (!force && t - last_probe_ms < 500) return;   /* avoid polling disconnected XInput slots every frame */
    last_probe_ms = t;

    int present[4] = {0};
    for (int u = 0; u < 4; u++) {
        StwXIState st;
        present[u] = (pXInputGetState((DWORD)u, &st) == ERROR_SUCCESS);
    }
    /* Remove disconnected real controllers */
    for (int i = 0; i < nslots;) {
        if (!slots[i].fake && (slots[i].xuser < 0 || !present[slots[i].xuser])) {
            if (getenv("STW_PADLOG")) fprintf(stderr, "[pad] disconnected: %s\n", slots[i].name);
            memmove(&slots[i], &slots[i + 1], (size_t)(nslots - i - 1) * sizeof *slots);
            nslots--;
        } else i++;
    }
    /* Add newly connected real controllers */
    for (int u = 0; u < 4 && nslots < MAXPADS; u++) {
        if (!present[u]) continue;
        int already = 0;
        for (int i = 0; i < nslots; i++) if (!slots[i].fake && slots[i].xuser == u) already = 1;
        if (!already) {
            PadSlot *s = &slots[nslots++];
            memset(s, 0, sizeof *s);
            s->used = 1; s->fake = 0; s->xuser = u;
            snprintf(s->name, sizeof s->name, "Xbox / XInput Controller %d", u + 1);
            if (getenv("STW_PADLOG")) fprintf(stderr, "[pad] connected: %s on port %d\n", s->name, nslots - 1);
        }
    }
}

void stw_pad_start(void) {
    if (started) return;
    pthread_mutex_lock(&pad_mu);
    if (!started) {
        started = 1;
        headless = getenv("STW_HEADLESS") != NULL && !getenv("STW_REALPAD");
        clock_gettime(CLOCK_MONOTONIC, &t_start);
        if (!headless) {
            static const char *dlls[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
            for (int i = 0; i < 3 && !pXInputGetState; i++) {
                HMODULE h = LoadLibraryA(dlls[i]);
                if (h) {
                    pXInputGetState = (PFN_XInputGetState)(uintptr_t)GetProcAddress(h, "XInputGetState");
                    pXInputSetState = (PFN_XInputSetState)(uintptr_t)GetProcAddress(h, "XInputSetState");
                }
            }
            refresh_xinput_locked(1);
        }
        int nf = getenv("STW_FAKEPAD") ? atoi(getenv("STW_FAKEPAD")) : 0;
        for (int i = 0; i < nf; i++) add_fake_locked();
        if (getenv("STW_FAKEPAD_SCRIPT")) parse_fake_script(getenv("STW_FAKEPAD_SCRIPT"));
    }
    pthread_mutex_unlock(&pad_mu);
}

static float norm_stick(SHORT v) {
    return v < 0 ? (float)v / 32768.f : (float)v / 32767.f;
}

static int read_xinput(int xuser, PadRaw *r) {
    memset(r, 0, sizeof *r);
    if (!pXInputGetState) return 0;
    StwXIState st;
    if (pXInputGetState((DWORD)xuser, &st) != ERROR_SUCCESS) return 0;
    WORD b = st.Gamepad.wButtons;
    r->src[PS_DUP]     = (b & 0x0001) ? 1.f : 0.f;
    r->src[PS_DDOWN]   = (b & 0x0002) ? 1.f : 0.f;
    r->src[PS_DLEFT]   = (b & 0x0004) ? 1.f : 0.f;
    r->src[PS_DRIGHT]  = (b & 0x0008) ? 1.f : 0.f;
    r->src[PS_MENU]    = (b & 0x0010) ? 1.f : 0.f;
    r->src[PS_OPTIONS] = (b & 0x0020) ? 1.f : 0.f;
    r->src[PS_LS]      = (b & 0x0040) ? 1.f : 0.f;
    r->src[PS_RS]      = (b & 0x0080) ? 1.f : 0.f;
    r->src[PS_LB]      = (b & 0x0100) ? 1.f : 0.f;
    r->src[PS_RB]      = (b & 0x0200) ? 1.f : 0.f;
    r->src[PS_HOME]    = (b & 0x0400) ? 1.f : 0.f;
    r->src[PS_A]       = (b & 0x1000) ? 1.f : 0.f;
    r->src[PS_B]       = (b & 0x2000) ? 1.f : 0.f;
    r->src[PS_X]       = (b & 0x4000) ? 1.f : 0.f;
    r->src[PS_Y]       = (b & 0x8000) ? 1.f : 0.f;
    r->src[PS_LT]      = st.Gamepad.bLeftTrigger  / 255.f;
    r->src[PS_RT]      = st.Gamepad.bRightTrigger / 255.f;
    r->lx = norm_stick(st.Gamepad.sThumbLX);
    r->ly = norm_stick(st.Gamepad.sThumbLY);
    r->rx = norm_stick(st.Gamepad.sThumbRX);
    r->ry = norm_stick(st.Gamepad.sThumbRY);
    return 1;
}

int stw_pad_count(void) {
    stw_pad_start();
    pthread_mutex_lock(&pad_mu);
    fake_advance_locked();
    refresh_xinput_locked(0);
    int n = nslots;
    pthread_mutex_unlock(&pad_mu);
    return n;
}

int stw_pad_read(int port, PadRaw *raw) {
    stw_pad_start();
    pthread_mutex_lock(&pad_mu);
    fake_advance_locked();
    refresh_xinput_locked(0);
    if (port < 0 || port >= nslots) {
        pthread_mutex_unlock(&pad_mu);
        return 0;
    }
    int ok = 1;
    if (slots[port].fake) *raw = slots[port].fraw;
    else ok = read_xinput(slots[port].xuser, raw);
    pthread_mutex_unlock(&pad_mu);
    return ok;
}

const char *stw_pad_name(int port) {
    stw_pad_start();
    static char buf[4][96];
    pthread_mutex_lock(&pad_mu);
    if (port < 0 || port >= nslots || port > 3) {
        pthread_mutex_unlock(&pad_mu);
        return "";
    }
    snprintf(buf[port], sizeof buf[port], "%s", slots[port].name);
    pthread_mutex_unlock(&pad_mu);
    return buf[port];
}

unsigned stw_pad_port_mask(void) {
    int n = stw_pad_count();
    return 1u | ((1u << n) - 1u);
}

int stw_pad_changes(unsigned *ins, unsigned *rem) {
    static unsigned reported;
    unsigned cur = stw_pad_port_mask();
    *ins = cur & ~reported;
    *rem = reported & ~cur;
    reported = cur;
    if (*ins || *rem) {
        if (getenv("STW_PADLOG"))
            fprintf(stderr, "[pad] device changes: inserted %#x removed %#x (now %#x)\n", *ins, *rem, cur);
        return 1;
    }
    return 0;
}

int stw_pad_capture(void) {
    stw_pad_start();
    for (int p = 0; p < MAXPADS; p++) {
        PadRaw r;
        if (!stw_pad_read(p, &r)) break;
        for (int s = 0; s < PS_COUNT; s++) if (r.src[s] > 0.6f) return s;
    }
    return -1;
}

void stw_pad_rumble(int port, unsigned left, unsigned right) {
    stw_pad_start();
    StwPadCfg c = stw_settings_get().pad;
    float l = c.rumble ? (left / 65535.f * c.rumble_strength) : 0.f;
    float r = c.rumble ? (right / 65535.f * c.rumble_strength) : 0.f;
    if (l > 1.f) l = 1.f;
    if (r > 1.f) r = 1.f;
    pthread_mutex_lock(&pad_mu);
    if (port >= 0 && port < nslots && !slots[port].fake && pXInputSetState) {
        StwXIVibration vib = { (WORD)lrintf(l * 65535.f), (WORD)lrintf(r * 65535.f) };
        pXInputSetState((DWORD)slots[port].xuser, &vib);
        slots[port].rumbling = (vib.wLeftMotorSpeed || vib.wRightMotorSpeed) ? 1 : 0;
        slots[port].rumble_until_ms = now_ms() + 15000ull;
    }
    pthread_mutex_unlock(&pad_mu);
}
