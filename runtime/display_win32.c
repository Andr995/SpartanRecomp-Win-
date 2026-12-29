/* Windows host display, post-processing presenter (Direct3D 11 + DXGI) and 5-tab startup Launcher
 * (port of runtime/display_metal.m and runtime/launcher_pad.m).
 */
#define COBJMACROS
#include "win_compat.h"
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "display.h"
#include "rt.h"
#include "input.h"
#include "paths.h"
#include "xiso.h"
#include "prepare.h"
#include "gpu.h"

#ifndef WM_MOUSEWHEEL
#define WM_MOUSEWHEEL 0x020A
#endif
#ifndef WHEEL_DELTA
#define WHEEL_DELTA 120
#endif

/* ============================================================================================
 * Shared helpers
 * ============================================================================================ */
static void format_res_text(int idx, int wide, char *out, size_t n) {
    static const int lines[5] = { 480, 720, 1080, 1440, 2160 };
    static const char *names[5] = { "Original", "720p", "1080p", "1440p", "2160p" };
    if (idx < 0 || idx > 4) idx = 2;
    int h = lines[idx];
    int w = wide ? (h * 16 + 4) / 9 : h * 4 / 3;
    snprintf(out, n, "%s   (%d x %d)", names[idx], w, h);
}

static double sens_from_slider(double t) { return 0.0333 * pow(60.0, t); }
static double slider_from_sens(double v) {
    double r = log(v / 0.0333) / log(60.0);
    return r < 0.0 ? 0.0 : r > 1.0 ? 1.0 : r;
}

static void describe_binding(StwBinding b, char *out, size_t n) {
    if (!b.kind) { snprintf(out, n, "(not set)"); return; }
    out[0] = 0;
    if (b.mods & MOD_CTRL)  strncat(out, "Ctrl + ",  n - strlen(out) - 1);
    if (b.mods & MOD_OPT)   strncat(out, "Alt + ",   n - strlen(out) - 1);
    if (b.mods & MOD_SHIFT) strncat(out, "Shift + ", n - strlen(out) - 1);
    if (b.mods & MOD_CMD)   strncat(out, "Win + ",   n - strlen(out) - 1);
    if (b.kind == 1) {
        strncat(out, stw_key_name(b.code), n - strlen(out) - 1);
    } else {
        char mb[32];
        if (b.code == 0) snprintf(mb, sizeof mb, "Left click");
        else if (b.code == 1) snprintf(mb, sizeof mb, "Right click");
        else if (b.code == 2) snprintf(mb, sizeof mb, "Middle click");
        else snprintf(mb, sizeof mb, "Mouse button %d", b.code + 1);
        strncat(out, mb, n - strlen(out) - 1);
    }
}

static void rmdirs_local(const char *dir) {
    char pat[1400];
    snprintf(pat, sizeof pat, "%s\\*", dir);
    for (char *q = pat; *q; q++) if (*q == '/') *q = '\\';
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char sub[1400];
            snprintf(sub, sizeof sub, "%s/%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) rmdirs_local(sub);
            else { SetFileAttributesA(sub, FILE_ATTRIBUTE_NORMAL); DeleteFileA(sub); }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(dir);
}

/* ============================================================================================
 * Startup 5-Tab Win32 Launcher
 * ============================================================================================ */
enum {
    IDC_TABS = 100,
    IDC_PLAY = 101,
    IDC_QUIT = 102,
    /* Tab 0: Display & Mouse */
    IDC_CHOOSE_ISO = 201,
    IDC_CHOOSE_DIR = 202,
    IDC_CANCEL_EXT = 203,
    IDC_RES_COMBO  = 204,
    IDC_ASP_COMBO  = 205,
    IDC_SENS_SLIDER= 206,
    IDC_HUD_CHK    = 207,
    IDC_FULL_CHK   = 208,
    IDC_SHOW_CHK   = 209,
    IDC_PREP_CANCEL= 210,
    IDC_PREP_RETRY = 211,
    IDC_LANG_COMBO = 212,
    /* Tab 1: Controls */
    IDC_BIND_LIST  = 301,
    IDC_BIND_KEY   = 302,
    IDC_BIND_MOUSE = 303,
    IDC_MOD_SHIFT  = 304,
    IDC_MOD_CTRL   = 305,
    IDC_MOD_ALT    = 306,
    IDC_MOD_WIN    = 307,
    IDC_BIND_DEF   = 308,
    IDC_BIND_CLR   = 309,
    IDC_BIND_RESET = 310,
    /* Tab 2: Controller */
    IDC_PAD_RUMBLE = 401,
    IDC_PAD_RSTR   = 402,
    IDC_PAD_DZL    = 403,
    IDC_PAD_DZR    = 404,
    IDC_PAD_SENSR  = 405,
    IDC_PAD_TRIG   = 406,
    IDC_PAD_INVRY  = 407,
    IDC_PAD_INVLY  = 408,
    IDC_PAD_SWAP   = 409,
    IDC_PAD_LIST   = 410,
    IDC_PAD_CAP    = 411,
    IDC_PAD_SRC    = 412,
    IDC_PAD_RESET  = 413,
    /* Tab 3: Quality */
    IDC_QUAL_AA          = 501,
    IDC_QUAL_SHARP       = 502,
    IDC_QUAL_BLOOM       = 503,
    IDC_QUAL_ANISO       = 504,
    IDC_QUAL_PROF        = 505,
    IDC_QUAL_VIB         = 506,
    IDC_QUAL_GAMMA       = 507,
    IDC_QUAL_DEBAND      = 508,
    IDC_QUAL_VIG         = 509,
    IDC_QUAL_BICUBIC     = 510,
    IDC_QUAL_VSYNC       = 511,
    IDC_QUAL_PRESET_ENH  = 512,
    IDC_QUAL_PRESET_ORIG = 513,
    IDC_QUAL_RT          = 514,
    IDC_CHEAT_HEALTH     = 601,
    IDC_CHEAT_POWER      = 602,
    IDC_CHEAT_ARROWS     = 603
};

#define WM_LAUNCH_EXT_PROG  (WM_APP + 1)
#define WM_LAUNCH_EXT_DONE  (WM_APP + 2)
#define WM_LAUNCH_PREP_LOG  (WM_APP + 3)
#define WM_LAUNCH_PREP_STEP (WM_APP + 4)
#define WM_LAUNCH_PREP_DONE (WM_APP + 5)

enum { TAB_COUNT = 5 };
typedef struct {
    HWND hwnd, tabs, play_btn, quit_btn;
    HFONT font, font_bold, font_mono;
    int cur_tab, done_modal, play_clicked;

    /* Tab containers (arrays of child HWNDs per tab) */
    HWND tab_views[TAB_COUNT][64];
    int  ntab_views[TAB_COUNT];

    /* Display & mouse controls */
    HWND game_status, choose_iso_btn, choose_dir_btn, ext_bar, ext_cancel_btn;
    HWND res_combo, asp_combo, lang_combo, sens_slider, sens_val;
    HWND hud_chk, full_chk, show_chk;
    /* Preparation controls (on Tab 0) */
    HWND prep_title, prep_step, prep_bar, prep_cancel_btn, prep_retry_btn, prep_log;
    int  prep_visible;

    /* Background extraction & preparation state */
    int extracting;
    volatile int cancel_extract;
    char ext_iso[1100], ext_dest[1100], ext_tmp[1100], ext_err[320];
    XIso *ext_xiso;

    int prep_busy;
    volatile int cancel_prep;
    char prep_root[1100], prep_err[512];

    /* Controls tab */
    HWND bind_list, bind_key_btn, bind_mouse_combo;
    HWND mod_shift, mod_ctrl, mod_alt, mod_win;
    int  rec_action;

    /* Controller tab */
    HWND pad_status, pad_rumble, pad_rstr, pad_rstr_val;
    HWND pad_dzl, pad_dzl_val, pad_dzr, pad_dzr_val, pad_sensr, pad_sensr_val, pad_trig, pad_trig_val;
    HWND pad_invry, pad_invly, pad_swap, pad_list, pad_cap_btn, pad_src_combo;
    int  rec_pad_out;
    uint64_t rec_pad_start_ms;

    /* Quality tab */
    HWND qual_aa, qual_aniso, qual_sharp, qual_sharp_val;
    HWND qual_prof, qual_vib, qual_vib_val, qual_gamma, qual_gamma_val;
    HWND qual_bloom, qual_deband, qual_bicubic, qual_vig, qual_vsync;
    HWND qual_rt, cheat_health, cheat_power, cheat_arrows;
} LauncherUI;

static LauncherUI g_lu;

static HWND lu_add(int tab, const char *cls, const char *txt, DWORD style, int x, int y, int w, int h, int id, HFONT f) {
    HWND c = CreateWindowExA((!strcmp(cls, "EDIT") || !strcmp(cls, "LISTBOX")) ? WS_EX_CLIENTEDGE : 0,
                             cls, txt, WS_CHILD | (tab == 0 ? WS_VISIBLE : 0) | style,
                             x, y, w, h, g_lu.hwnd, (HMENU)(uintptr_t)id, GetModuleHandleA(NULL), NULL);
    SendMessageA(c, WM_SETFONT, (WPARAM)(f ? f : g_lu.font), TRUE);
    if (tab >= 0 && tab < TAB_COUNT && g_lu.ntab_views[tab] < 64)
        g_lu.tab_views[tab][g_lu.ntab_views[tab]++] = c;
    return c;
}

static void lu_show_prep_panel(int show) {
    g_lu.prep_visible = show;
    int vis = (show && g_lu.cur_tab == 0) ? SW_SHOW : SW_HIDE;
    ShowWindow(g_lu.prep_title, vis);
    ShowWindow(g_lu.prep_step, vis);
    ShowWindow(g_lu.prep_bar, vis);
    ShowWindow(g_lu.prep_log, vis);
    ShowWindow(g_lu.prep_cancel_btn, (vis == SW_SHOW && g_lu.prep_busy) ? SW_SHOW : SW_HIDE);
    ShowWindow(g_lu.prep_retry_btn,  (vis == SW_SHOW && !g_lu.prep_busy) ? SW_SHOW : SW_HIDE);
}

static void lu_switch_tab(int tab) {
    g_lu.cur_tab = tab;
    g_lu.rec_action = -1;
    g_lu.rec_pad_out = -1;
    for (int t = 0; t < TAB_COUNT; t++) {
        for (int i = 0; i < g_lu.ntab_views[t]; i++)
            ShowWindow(g_lu.tab_views[t][i], t == tab ? SW_SHOW : SW_HIDE);
    }
    if (tab == 0) {
        ShowWindow(g_lu.ext_bar, g_lu.extracting ? SW_SHOW : SW_HIDE);
        ShowWindow(g_lu.ext_cancel_btn, g_lu.extracting ? SW_SHOW : SW_HIDE);
        ShowWindow(g_lu.choose_iso_btn, g_lu.extracting ? SW_HIDE : SW_SHOW);
        ShowWindow(g_lu.choose_dir_btn, g_lu.extracting ? SW_HIDE : SW_SHOW);
        lu_show_prep_panel(g_lu.prep_visible);
    }
}

static int lu_game_ready(void) {
    char err[256];
    return stw_game_valid(stw_game_root(), err, sizeof err) && stw_lifted_ready();
}

/* ---- preparation thread callbacks ---- */
static void prep_cb_log(const char *line, void *ctx) {
    (void)ctx;
    if (getenv("STW_PREPLOG")) fprintf(stderr, "[prepare] %s\n", line);
    char *dup = _strdup(line ? line : "");
    if (dup && g_lu.hwnd) PostMessageA(g_lu.hwnd, WM_LAUNCH_PREP_LOG, 0, (LPARAM)dup);
    else free(dup);
}
static void prep_cb_step(int i, int n, const char *title, void *ctx) {
    (void)ctx;
    char buf[256];
    snprintf(buf, sizeof buf, "Step %d of %d: %s", i < n ? i + 1 : n, n, title);
    if (getenv("STW_PREPLOG")) fprintf(stderr, "[prepare] === %s\n", buf);
    char *dup = _strdup(buf);
    int pct = n > 0 ? (i * 100 / n) : 0;
    if (dup && g_lu.hwnd) PostMessageA(g_lu.hwnd, WM_LAUNCH_PREP_STEP, (WPARAM)pct, (LPARAM)dup);
    else free(dup);
}
static void *prep_worker(void *arg) {
    (void)arg;
    g_lu.prep_err[0] = 0;
    int rc = stw_prepare_game(g_lu.prep_root, prep_cb_log, prep_cb_step, &g_lu.cancel_prep, NULL,
                              g_lu.prep_err, sizeof g_lu.prep_err);
    if (g_lu.hwnd) PostMessageA(g_lu.hwnd, WM_LAUNCH_PREP_DONE, (WPARAM)rc, 0);
    return NULL;
}

static void lu_start_prepare(const char *root) {
    if (g_lu.prep_busy) return;
    snprintf(g_lu.prep_root, sizeof g_lu.prep_root, "%s", root);
    g_lu.prep_busy = 1;
    g_lu.cancel_prep = 0;
    SetWindowTextA(g_lu.prep_title, "Preparing the game for Windows (about 2-5 minutes, only once)");
    SetWindowTextA(g_lu.prep_step, "Starting...");
    SetWindowTextA(g_lu.prep_log, "");
    SendMessageA(g_lu.prep_bar, PBM_SETPOS, 0, 0);
    lu_show_prep_panel(1);
    EnableWindow(g_lu.play_btn, FALSE);
    pthread_t th;
    pthread_create(&th, NULL, prep_worker, NULL);
    pthread_detach(th);
}

static void lu_refresh_game(void) {
    if (g_lu.extracting || g_lu.prep_busy) return;
    char verr[256];
    if (stw_game_valid(stw_game_root(), verr, sizeof verr) && !stw_lifted_ready()) {
        char msg[1200];
        snprintf(msg, sizeof msg, "Game files verified: %s\r\nTranslating game executable to native Windows code...", stw_game_root());
        SetWindowTextA(g_lu.game_status, msg);
        EnableWindow(g_lu.play_btn, FALSE);
        lu_start_prepare(stw_game_root());
        return;
    }
    int ok = lu_game_ready();
    if (ok) {
        char msg[1200];
        snprintf(msg, sizeof msg, "Ready: %s", stw_game_root());
        SetWindowTextA(g_lu.game_status, msg);
        lu_show_prep_panel(0);
    } else {
        SetWindowTextA(g_lu.game_status,
            "No game found. Choose your Spartan: Total Warrior (Xbox, PAL / Europe) disc image (.iso), or an extracted folder holding default.xbe.");
    }
    EnableWindow(g_lu.play_btn, ok ? TRUE : FALSE);
    if (g_lu.cur_tab == 0) {
        ShowWindow(g_lu.choose_iso_btn, SW_SHOW);
        ShowWindow(g_lu.choose_dir_btn, SW_SHOW);
        ShowWindow(g_lu.ext_bar, SW_HIDE);
        ShowWindow(g_lu.ext_cancel_btn, SW_HIDE);
    }
    if (ok && getenv("STW_LAUNCHERAUTOPLAY")) {
        g_lu.play_clicked = 1;
        g_lu.done_modal = 1;
    }
}

/* ---- ISO extraction worker ---- */
static int ext_progress_cb(uint64_t done, uint64_t total, const char *name, void *ctx) {
    (void)ctx;
    static uint64_t last;
    if (done - last > (4u << 20) || done == total || done < last) {
        last = done;
        int pct = total ? (int)((double)done / (double)total * 100.0) : 0;
        char buf[380];
        snprintf(buf, sizeof buf, "Copying game files from ISO: %d%%   (%s)", pct, name ? name : "");
        char *dup = _strdup(buf);
        if (dup && g_lu.hwnd) PostMessageA(g_lu.hwnd, WM_LAUNCH_EXT_PROG, (WPARAM)pct, (LPARAM)dup);
        else free(dup);
    }
    return g_lu.cancel_extract;
}
static void *ext_worker(void *arg) {
    (void)arg;
    g_lu.ext_err[0] = 0;
    rmdirs_local(g_lu.ext_tmp);
    int rc = xiso_extract(g_lu.ext_xiso, g_lu.ext_tmp, ext_progress_cb, NULL, g_lu.ext_err, sizeof g_lu.ext_err);
    xiso_close(g_lu.ext_xiso);
    g_lu.ext_xiso = NULL;
    if (rc == 0) {
        rmdirs_local(g_lu.ext_dest);
        if (!MoveFileExA(g_lu.ext_tmp, g_lu.ext_dest, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
            rc = -1;
            snprintf(g_lu.ext_err, sizeof g_lu.ext_err, "could not move extracted files into %s", g_lu.ext_dest);
        }
    } else {
        rmdirs_local(g_lu.ext_tmp);
    }
    if (g_lu.hwnd) PostMessageA(g_lu.hwnd, WM_LAUNCH_EXT_DONE, (WPARAM)rc, 0);
    return NULL;
}

static void lu_use_game_root(const char *root, const char *iso) {
    StwSettings c = stw_settings_get();
    snprintf(c.game_root, sizeof c.game_root, "%s", root);
    snprintf(c.iso, sizeof c.iso, "%s", iso);
    stw_settings_put(&c);
    stw_set_game_root(root);
    lu_refresh_game();
}

static void lu_handle_path(const char *raw_path) {
    char path[1100];
    snprintf(path, sizeof path, "%s", raw_path);
    for (char *q = path; *q; q++) if (*q == '\\') *q = '/';
    size_t plen = strlen(path);
    while (plen > 3 && path[plen - 1] == '/') path[--plen] = 0;

    struct _stat64 st;
    char err[256];
    if (_stat64(path, &st)) return;
    if (S_ISDIR(st.st_mode)) {
        if (!stw_game_valid(path, err, sizeof err)) {
            MessageBoxA(g_lu.hwnd, err, "Spartan: Total Warrior", MB_ICONWARNING | MB_OK);
            return;
        }
        lu_use_game_root(path, "");
        return;
    }
    XIso *x = xiso_open(path);
    if (!x) {
        MessageBoxA(g_lu.hwnd, "That file is not an Xbox disc image (XDVDFS .iso).", "Spartan: Total Warrior", MB_ICONWARNING | MB_OK);
        return;
    }
    uint32_t n = 0;
    uint8_t *xbe = xiso_read_file(x, "default.xbe", &n);
    if (!xbe) {
        xiso_close(x);
        MessageBoxA(g_lu.hwnd, "That disc image contains no default.xbe.", "Spartan: Total Warrior", MB_ICONWARNING | MB_OK);
        return;
    }
    int match = stw_bytes_match_build(xbe, n);
    free(xbe);
    if (!match) {
        xiso_close(x);
        MessageBoxA(g_lu.hwnd,
            "This disc is not the supported PAL / Europe release of Spartan: Total Warrior.\n"
            "To use a different release, run scripts\\prepare.ps1 with your disc.",
            "Spartan: Total Warrior", MB_ICONWARNING | MB_OK);
        return;
    }
    char dest[1100];
    stw_path(dest, sizeof dest, "game_disc");
    if (stw_game_valid(dest, err, sizeof err)) {
        xiso_close(x);
        lu_use_game_root(dest, path);
        return;
    }

    snprintf(g_lu.ext_iso, sizeof g_lu.ext_iso, "%s", path);
    snprintf(g_lu.ext_dest, sizeof g_lu.ext_dest, "%s", dest);
    snprintf(g_lu.ext_tmp, sizeof g_lu.ext_tmp, "%s.partial", dest);
    g_lu.ext_xiso = x;
    g_lu.extracting = 1;
    g_lu.cancel_extract = 0;
    ShowWindow(g_lu.choose_iso_btn, SW_HIDE);
    ShowWindow(g_lu.choose_dir_btn, SW_HIDE);
    ShowWindow(g_lu.ext_bar, SW_SHOW);
    ShowWindow(g_lu.ext_cancel_btn, SW_SHOW);
    SendMessageA(g_lu.ext_bar, PBM_SETPOS, 0, 0);
    EnableWindow(g_lu.play_btn, FALSE);
    SetWindowTextA(g_lu.game_status, "Copying game files from the disc image (about 2 GB, once)...");

    pthread_t th;
    pthread_create(&th, NULL, ext_worker, NULL);
    pthread_detach(th);
}

/* ---- UI refresh helpers for Controls & Controller tabs ---- */
static void lu_refresh_bind_list(int keep_sel) {
    int sel = keep_sel >= 0 ? keep_sel : (int)SendMessageA(g_lu.bind_list, LB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= STW_NACTIONS) sel = 0;
    SendMessageA(g_lu.bind_list, LB_RESETCONTENT, 0, 0);
    for (int i = 0; i < STW_NACTIONS; i++) {
        char desc[128], row[256];
        describe_binding(stw_binding_get(i), desc, sizeof desc);
        snprintf(row, sizeof row, "%-36s %s", stw_action_name(i), desc);
        SendMessageA(g_lu.bind_list, LB_ADDSTRING, 0, (LPARAM)row);
    }
    SendMessageA(g_lu.bind_list, LB_SETCURSEL, (WPARAM)sel, 0);
    StwBinding b = stw_binding_get(sel);
    SendMessageA(g_lu.mod_shift, BM_SETCHECK, (b.mods & MOD_SHIFT) ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.mod_ctrl,  BM_SETCHECK, (b.mods & MOD_CTRL)  ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.mod_alt,   BM_SETCHECK, (b.mods & MOD_OPT)   ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.mod_win,   BM_SETCHECK, (b.mods & MOD_CMD)   ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.bind_mouse_combo, CB_SETCURSEL, (b.kind == 2 && b.code >= 0 && b.code <= 4) ? (WPARAM)(b.code + 1) : 0, 0);
    SetWindowTextA(g_lu.bind_key_btn, g_lu.rec_action == sel ? "Press any key (Esc cancels)..." : "Bind keyboard key...");
}

static void lu_refresh_pad_ui(int keep_sel) {
    StwPadCfg c = stw_settings_get().pad;
    SendMessageA(g_lu.pad_rumble, BM_SETCHECK, c.rumble ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.pad_invry,  BM_SETCHECK, c.invert_ry ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.pad_invly,  BM_SETCHECK, c.invert_ly ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.pad_swap,   BM_SETCHECK, c.swap_face ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.pad_rstr,   TBM_SETPOS, TRUE, (LPARAM)lrintf(c.rumble_strength * 100.f));
    SendMessageA(g_lu.pad_dzl,    TBM_SETPOS, TRUE, (LPARAM)lrintf(c.dz_left * 100.f));
    SendMessageA(g_lu.pad_dzr,    TBM_SETPOS, TRUE, (LPARAM)lrintf(c.dz_right * 100.f));
    SendMessageA(g_lu.pad_sensr,  TBM_SETPOS, TRUE, (LPARAM)lrintf(c.sens_right * 100.f));
    SendMessageA(g_lu.pad_trig,   TBM_SETPOS, TRUE, (LPARAM)lrintf(c.trig_thresh * 100.f));
    char buf[32];
    snprintf(buf, sizeof buf, "%.0f%%", c.rumble_strength * 100.f); SetWindowTextA(g_lu.pad_rstr_val, buf);
    snprintf(buf, sizeof buf, "%.0f%%", c.dz_left * 100.f);         SetWindowTextA(g_lu.pad_dzl_val, buf);
    snprintf(buf, sizeof buf, "%.0f%%", c.dz_right * 100.f);        SetWindowTextA(g_lu.pad_dzr_val, buf);
    snprintf(buf, sizeof buf, "%.0f%%", c.sens_right * 100.f);      SetWindowTextA(g_lu.pad_sensr_val, buf);
    snprintf(buf, sizeof buf, "%.0f%%", c.trig_thresh * 100.f);     SetWindowTextA(g_lu.pad_trig_val, buf);

    int sel = keep_sel >= 0 ? keep_sel : (int)SendMessageA(g_lu.pad_list, LB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= PO_COUNT) sel = 0;
    SendMessageA(g_lu.pad_list, LB_RESETCONTENT, 0, 0);
    for (int o = 0; o < PO_COUNT; o++) {
        char row[160];
        int s = c.map[o];
        snprintf(row, sizeof row, "%-22s ->  %s", stw_pad_out_name(o), s < 0 ? "(none)" : stw_pad_src_name(s));
        SendMessageA(g_lu.pad_list, LB_ADDSTRING, 0, (LPARAM)row);
    }
    SendMessageA(g_lu.pad_list, LB_SETCURSEL, (WPARAM)sel, 0);
    SendMessageA(g_lu.pad_src_combo, CB_SETCURSEL, (WPARAM)(c.map[sel] < 0 ? 0 : c.map[sel] + 1), 0);
    SetWindowTextA(g_lu.pad_cap_btn, g_lu.rec_pad_out == sel ? "Press pad button..." : "Press controller button...");
}

static void lu_refresh_pad_status(void) {
    int n = stw_pad_count();
    char s[512] = "";
    if (!n) {
        snprintf(s, sizeof s, "No XInput controller detected: connect one (USB or Bluetooth) and it appears here. Keyboard & mouse always work.");
    } else {
        snprintf(s, sizeof s, "Detected: ");
        for (int i = 0; i < n; i++) {
            char part[128];
            snprintf(part, sizeof part, "%s%s (port %d)", i ? ", " : "", stw_pad_name(i), i + 1);
            strncat(s, part, sizeof s - strlen(s) - 1);
        }
    }
    char cur[512] = "";
    GetWindowTextA(g_lu.pad_status, cur, sizeof cur);
    if (strcmp(cur, s)) SetWindowTextA(g_lu.pad_status, s);
}

static void lu_save_pad_sliders(void) {
    StwSettings c = stw_settings_get();
    c.pad.rumble          = SendMessageA(g_lu.pad_rumble, BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.pad.invert_ry       = SendMessageA(g_lu.pad_invry,  BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.pad.invert_ly       = SendMessageA(g_lu.pad_invly,  BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.pad.swap_face       = SendMessageA(g_lu.pad_swap,   BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.pad.rumble_strength = (float)SendMessageA(g_lu.pad_rstr,  TBM_GETPOS, 0, 0) / 100.f;
    c.pad.dz_left         = (float)SendMessageA(g_lu.pad_dzl,   TBM_GETPOS, 0, 0) / 100.f;
    c.pad.dz_right        = (float)SendMessageA(g_lu.pad_dzr,   TBM_GETPOS, 0, 0) / 100.f;
    c.pad.sens_right      = (float)SendMessageA(g_lu.pad_sensr, TBM_GETPOS, 0, 0) / 100.f;
    c.pad.trig_thresh     = (float)SendMessageA(g_lu.pad_trig,  TBM_GETPOS, 0, 0) / 100.f;
    stw_settings_put(&c);
    int sel = (int)SendMessageA(g_lu.pad_list, LB_GETCURSEL, 0, 0);
    lu_refresh_pad_ui(sel);
}

static const int lang_xc_codes[5] = { 6, 1, 4, 3, 5 };
static int lang_to_combo(int xc) {
    for (int i = 0; i < 5; i++) if (lang_xc_codes[i] == xc) return i;
    return 1;
}
static int combo_to_lang(int idx) {
    return (idx >= 0 && idx < 5) ? lang_xc_codes[idx] : 1;
}

static void lu_apply_quality_to_ui(const StwSettings *c) {
    char b[32];
    SendMessageA(g_lu.qual_aa,    CB_SETCURSEL, (WPARAM)c->aa, 0);
    SendMessageA(g_lu.qual_aniso, CB_SETCURSEL, (WPARAM)c->aniso, 0);
    SendMessageA(g_lu.qual_sharp, TBM_SETPOS,   TRUE, (LPARAM)c->sharpen);
    if (c->sharpen) snprintf(b, sizeof b, "%d%%", c->sharpen); else snprintf(b, sizeof b, "off");
    SetWindowTextA(g_lu.qual_sharp_val, b);

    SendMessageA(g_lu.qual_prof,  CB_SETCURSEL, (WPARAM)c->color_profile, 0);
    SendMessageA(g_lu.qual_vib,   TBM_SETPOS,   TRUE, (LPARAM)c->vibrance);
    if (c->vibrance) snprintf(b, sizeof b, "+%d%%", c->vibrance); else snprintf(b, sizeof b, "off");
    SetWindowTextA(g_lu.qual_vib_val, b);

    SendMessageA(g_lu.qual_gamma, TBM_SETPOS,   TRUE, (LPARAM)c->gamma);
    snprintf(b, sizeof b, "%.2f", c->gamma / 100.0);
    SetWindowTextA(g_lu.qual_gamma_val, b);

    SendMessageA(g_lu.qual_rt, BM_SETCHECK, c->raytrace ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.qual_bloom,   BM_SETCHECK, c->bloom_hq ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.qual_deband,  BM_SETCHECK, c->deband   ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.qual_bicubic, BM_SETCHECK, c->bicubic  ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.qual_vig,     BM_SETCHECK, c->vignette ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.qual_vsync,   BM_SETCHECK, c->vsync    ? BST_CHECKED : BST_UNCHECKED, 0);
}

static void lu_save_main_settings(void) {
    StwSettings c = stw_settings_get();
    int r = (int)SendMessageA(g_lu.res_combo, CB_GETCURSEL, 0, 0);
    if (r >= 0 && r <= 4) c.scale = r;
    c.widescreen = SendMessageA(g_lu.asp_combo, CB_GETCURSEL, 0, 0) == 1;
    c.language   = combo_to_lang((int)SendMessageA(g_lu.lang_combo, CB_GETCURSEL, 0, 0));
    double st = (double)SendMessageA(g_lu.sens_slider, TBM_GETPOS, 0, 0) / 1000.0;
    c.sens = sens_from_slider(st);
    c.hud = SendMessageA(g_lu.hud_chk, BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.fullscreen = SendMessageA(g_lu.full_chk, BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.show_launcher = SendMessageA(g_lu.show_chk, BM_GETCHECK, 0, 0) == BST_CHECKED;
    int aa = (int)SendMessageA(g_lu.qual_aa, CB_GETCURSEL, 0, 0);
    if (aa >= 0 && aa <= 6) c.aa = aa;
    int an = (int)SendMessageA(g_lu.qual_aniso, CB_GETCURSEL, 0, 0);
    if (an >= 0 && an <= 3) c.aniso = an;
    c.sharpen = (int)SendMessageA(g_lu.qual_sharp, TBM_GETPOS, 0, 0);
    int pr = (int)SendMessageA(g_lu.qual_prof, CB_GETCURSEL, 0, 0);
    if (pr >= 0 && pr <= 3) c.color_profile = pr;
    c.vibrance = (int)SendMessageA(g_lu.qual_vib, TBM_GETPOS, 0, 0);
    c.gamma    = (int)SendMessageA(g_lu.qual_gamma, TBM_GETPOS, 0, 0);
    c.raytrace = SendMessageA(g_lu.qual_rt, BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.cheat_health = SendMessageA(g_lu.cheat_health, BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.cheat_power = SendMessageA(g_lu.cheat_power, BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.cheat_arrows = SendMessageA(g_lu.cheat_arrows, BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.bloom_hq = SendMessageA(g_lu.qual_bloom,   BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.deband   = SendMessageA(g_lu.qual_deband,  BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.bicubic  = SendMessageA(g_lu.qual_bicubic, BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.vignette = SendMessageA(g_lu.qual_vig,     BM_GETCHECK, 0, 0) == BST_CHECKED;
    c.vsync    = SendMessageA(g_lu.qual_vsync,   BM_GETCHECK, 0, 0) == BST_CHECKED;
    stw_settings_put(&c);
}

static LRESULT CALLBACK launcher_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NOTIFY: {
        NMHDR *nm = (NMHDR *)lp;
        if (nm && nm->idFrom == IDC_TABS && nm->code == TCN_SELCHANGE) {
            int t = (int)SendMessageA(g_lu.tabs, TCM_GETCURSEL, 0, 0);
            if (t >= 0 && t < TAB_COUNT) lu_switch_tab(t);
        }
        break;
    }
    case WM_HSCROLL: {
        HWND src = (HWND)lp;
        if (src == g_lu.sens_slider) {
            double st = (double)SendMessageA(g_lu.sens_slider, TBM_GETPOS, 0, 0) / 1000.0;
            char b[32];
            snprintf(b, sizeof b, "%.0f%%", sens_from_slider(st) / 0.13333 * 100.0);
            SetWindowTextA(g_lu.sens_val, b);
        } else if (src == g_lu.qual_sharp) {
            int v = (int)SendMessageA(g_lu.qual_sharp, TBM_GETPOS, 0, 0);
            char b[32];
            if (v) snprintf(b, sizeof b, "%d%%", v); else snprintf(b, sizeof b, "off");
            SetWindowTextA(g_lu.qual_sharp_val, b);
        } else if (src == g_lu.qual_vib) {
            int v = (int)SendMessageA(g_lu.qual_vib, TBM_GETPOS, 0, 0);
            char b[32];
            if (v) snprintf(b, sizeof b, "+%d%%", v); else snprintf(b, sizeof b, "off");
            SetWindowTextA(g_lu.qual_vib_val, b);
        } else if (src == g_lu.qual_gamma) {
            int v = (int)SendMessageA(g_lu.qual_gamma, TBM_GETPOS, 0, 0);
            char b[32];
            snprintf(b, sizeof b, "%.2f", v / 100.0);
            SetWindowTextA(g_lu.qual_gamma_val, b);
        } else if (src == g_lu.pad_rstr || src == g_lu.pad_dzl || src == g_lu.pad_dzr || src == g_lu.pad_sensr || src == g_lu.pad_trig) {
            lu_save_pad_sliders();
        }
        break;
    }
    case WM_TIMER: {
        lu_refresh_pad_status();
        if (g_lu.rec_pad_out >= 0) {
            int s = stw_pad_capture();
            struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t ms = (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000L);
            if (s >= 0) {
                StwSettings c = stw_settings_get();
                c.pad.map[g_lu.rec_pad_out] = s;
                stw_settings_put(&c);
                int out = g_lu.rec_pad_out;
                g_lu.rec_pad_out = -1;
                lu_refresh_pad_ui(out);
            } else if (ms - g_lu.rec_pad_start_ms > 8000ull) {
                int out = g_lu.rec_pad_out;
                g_lu.rec_pad_out = -1;
                lu_refresh_pad_ui(out);
            }
        }
        break;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (id == IDC_PLAY) {
            if (!g_lu.extracting && !g_lu.prep_busy && lu_game_ready()) {
                g_lu.play_clicked = 1;
                g_lu.done_modal = 1;
            }
            return 0;
        }
        if (id == IDC_QUIT) { lu_save_main_settings(); _exit(0); }
        if (id == IDC_ASP_COMBO && code == CBN_SELCHANGE) {
            int wide = SendMessageA(g_lu.asp_combo, CB_GETCURSEL, 0, 0) == 1;
            int sel = (int)SendMessageA(g_lu.res_combo, CB_GETCURSEL, 0, 0);
            SendMessageA(g_lu.res_combo, CB_RESETCONTENT, 0, 0);
            for (int s = 0; s <= 4; s++) {
                char rt[64]; format_res_text(s, wide, rt, sizeof rt);
                SendMessageA(g_lu.res_combo, CB_ADDSTRING, 0, (LPARAM)rt);
            }
            SendMessageA(g_lu.res_combo, CB_SETCURSEL, (WPARAM)(sel >= 0 ? sel : 2), 0);
            return 0;
        }
        if (id == IDC_LANG_COMBO && code == CBN_SELCHANGE) {
            StwSettings c = stw_settings_get();
            c.language = combo_to_lang((int)SendMessageA(g_lu.lang_combo, CB_GETCURSEL, 0, 0));
            stw_settings_put(&c);
            return 0;
        }
        if (id == IDC_CHOOSE_ISO) {
            char file[1100] = "";
            OPENFILENAMEA ofn;
            memset(&ofn, 0, sizeof ofn);
            ofn.lStructSize = sizeof ofn;
            ofn.hwndOwner = hwnd;
            ofn.lpstrFilter = "Xbox Disc Image (*.iso)\0*.iso\0All Files (*.*)\0*.*\0";
            ofn.lpstrFile = file;
            ofn.nMaxFile = sizeof file;
            ofn.lpstrTitle = "Choose Spartan: Total Warrior (PAL) .iso disc image";
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
            if (GetOpenFileNameA(&ofn) && file[0]) lu_handle_path(file);
            return 0;
        }
        if (id == IDC_CHOOSE_DIR) {
            BROWSEINFOA bi;
            memset(&bi, 0, sizeof bi);
            bi.hwndOwner = hwnd;
            bi.lpszTitle = "Choose extracted game folder (containing default.xbe)";
            bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
            PIDLIST_ABSOLUTE pidl = SHBrowseForFolderA(&bi);
            if (pidl) {
                char dir[1100] = "";
                if (SHGetPathFromIDListA(pidl, dir) && dir[0]) lu_handle_path(dir);
                CoTaskMemFree(pidl);
            }
            return 0;
        }
        if (id == IDC_CANCEL_EXT)  { g_lu.cancel_extract = 1; return 0; }
        if (id == IDC_PREP_CANCEL) { g_lu.cancel_prep = 1; return 0; }
        if (id == IDC_PREP_RETRY)  { lu_start_prepare(stw_game_root()); return 0; }

        if (id == IDC_QUAL_PRESET_ENH) {
            StwSettings c = stw_settings_get();
            c.raytrace = SendMessageA(g_lu.qual_rt, BM_GETCHECK, 0, 0) == BST_CHECKED;
            c.aa = 5;            /* MSAA 4x + FXAA 3.11 */
            c.aniso = 3;         /* 16x anisotropic */
            c.sharpen = 35;      /* CAS 35% */
            c.color_profile = 1; /* Enhanced Balanced */
            c.vibrance = 15;     /* +15% */
            c.gamma = 100;       /* 1.00 */
            c.bloom_hq = 1;
            c.deband = 1;
            c.bicubic = 1;
            c.vignette = 0;
            c.vsync = 0;
            stw_settings_put(&c);
            lu_apply_quality_to_ui(&c);
            return 0;
        }
        if (id == IDC_QUAL_PRESET_ORIG) {
            StwSettings c = stw_settings_get();
            c.raytrace = 0;
            c.aa = 0;
            c.aniso = 0;
            c.sharpen = 0;
            c.color_profile = 0;
            c.vibrance = 0;
            c.gamma = 100;
            c.bloom_hq = 0;
            c.deband = 0;
            c.bicubic = 0;
            c.vignette = 0;
            c.vsync = 0;
            stw_settings_put(&c);
            lu_apply_quality_to_ui(&c);
            return 0;
        }
        /* Controls tab */
        if (id == IDC_BIND_LIST && code == LBN_SELCHANGE) {
            g_lu.rec_action = -1;
            lu_refresh_bind_list(-1);
            return 0;
        }
        if (id == IDC_BIND_KEY) {
            int sel = (int)SendMessageA(g_lu.bind_list, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < STW_NACTIONS) {
                g_lu.rec_action = (g_lu.rec_action == sel) ? -1 : sel;
                lu_refresh_bind_list(sel);
                SetFocus(hwnd);
            }
            return 0;
        }
        if (id == IDC_BIND_MOUSE && code == CBN_SELCHANGE) {
            int sel = (int)SendMessageA(g_lu.bind_list, LB_GETCURSEL, 0, 0);
            int msel = (int)SendMessageA(g_lu.bind_mouse_combo, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < STW_NACTIONS && msel >= 1 && msel <= 5) {
                StwBinding b = stw_binding_get(sel);
                b.kind = 2; b.code = msel - 1;
                stw_binding_put(sel, b);
                g_lu.rec_action = -1;
                lu_refresh_bind_list(sel);
            }
            return 0;
        }
        if (id == IDC_MOD_SHIFT || id == IDC_MOD_CTRL || id == IDC_MOD_ALT || id == IDC_MOD_WIN) {
            int sel = (int)SendMessageA(g_lu.bind_list, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < STW_NACTIONS) {
                StwBinding b = stw_binding_get(sel);
                int m = 0;
                if (SendMessageA(g_lu.mod_shift, BM_GETCHECK, 0, 0) == BST_CHECKED) m |= MOD_SHIFT;
                if (SendMessageA(g_lu.mod_ctrl,  BM_GETCHECK, 0, 0) == BST_CHECKED) m |= MOD_CTRL;
                if (SendMessageA(g_lu.mod_alt,   BM_GETCHECK, 0, 0) == BST_CHECKED) m |= MOD_OPT;
                if (SendMessageA(g_lu.mod_win,   BM_GETCHECK, 0, 0) == BST_CHECKED) m |= MOD_CMD;
                b.mods = m;
                stw_binding_put(sel, b);
                lu_refresh_bind_list(sel);
            }
            return 0;
        }
        if (id == IDC_BIND_DEF || id == IDC_BIND_CLR) {
            int sel = (int)SendMessageA(g_lu.bind_list, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < STW_NACTIONS) {
                StwBinding b = (id == IDC_BIND_DEF) ? stw_binding_default(sel) : (StwBinding){ 0, 0, 0 };
                stw_binding_put(sel, b);
                g_lu.rec_action = -1;
                lu_refresh_bind_list(sel);
            }
            return 0;
        }
        if (id == IDC_BIND_RESET) {
            g_lu.rec_action = -1;
            stw_bindings_reset();
            lu_refresh_bind_list(0);
            return 0;
        }

        /* Controller tab */
        if (id == IDC_PAD_RUMBLE || id == IDC_PAD_INVRY || id == IDC_PAD_INVLY || id == IDC_PAD_SWAP) {
            lu_save_pad_sliders();
            return 0;
        }
        if (id == IDC_PAD_LIST && code == LBN_SELCHANGE) {
            g_lu.rec_pad_out = -1;
            lu_refresh_pad_ui(-1);
            return 0;
        }
        if (id == IDC_PAD_CAP) {
            int sel = (int)SendMessageA(g_lu.pad_list, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < PO_COUNT) {
                if (!stw_pad_count()) {
                    MessageBoxA(hwnd, "No XInput controller is currently connected.", "Controller", MB_ICONINFORMATION | MB_OK);
                    return 0;
                }
                g_lu.rec_pad_out = sel;
                struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
                g_lu.rec_pad_start_ms = (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000L);
                lu_refresh_pad_ui(sel);
            }
            return 0;
        }
        if (id == IDC_PAD_SRC && code == CBN_SELCHANGE) {
            int sel = (int)SendMessageA(g_lu.pad_list, LB_GETCURSEL, 0, 0);
            int ssel = (int)SendMessageA(g_lu.pad_src_combo, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < PO_COUNT && ssel >= 0) {
                StwSettings c = stw_settings_get();
                c.pad.map[sel] = ssel == 0 ? -1 : ssel - 1;
                stw_settings_put(&c);
                g_lu.rec_pad_out = -1;
                lu_refresh_pad_ui(sel);
            }
            return 0;
        }
        if (id == IDC_PAD_RESET) {
            StwSettings c = stw_settings_get();
            stw_pad_defaults(&c.pad);
            stw_settings_put(&c);
            g_lu.rec_pad_out = -1;
            lu_refresh_pad_ui(0);
            return 0;
        }
        break;
    }
    case WM_LAUNCH_EXT_PROG: {
        char *txt = (char *)lp;
        SendMessageA(g_lu.ext_bar, PBM_SETPOS, wp, 0);
        if (txt) { SetWindowTextA(g_lu.game_status, txt); free(txt); }
        return 0;
    }
    case WM_LAUNCH_EXT_DONE: {
        g_lu.extracting = 0;
        ShowWindow(g_lu.ext_bar, SW_HIDE);
        ShowWindow(g_lu.ext_cancel_btn, SW_HIDE);
        if (g_lu.cur_tab == 0) {
            ShowWindow(g_lu.choose_iso_btn, SW_SHOW);
            ShowWindow(g_lu.choose_dir_btn, SW_SHOW);
        }
        if ((int)wp == 0) {
            lu_use_game_root(g_lu.ext_dest, g_lu.ext_iso);
        } else {
            lu_refresh_game();
            if (!g_lu.cancel_extract) {
                char msg[400];
                snprintf(msg, sizeof msg, "Could not copy game files: %s", g_lu.ext_err);
                MessageBoxA(hwnd, msg, "Spartan: Total Warrior", MB_ICONWARNING | MB_OK);
            }
        }
        return 0;
    }
    case WM_LAUNCH_PREP_LOG: {
        char *line = (char *)lp;
        if (line) {
            int len = GetWindowTextLengthA(g_lu.prep_log);
            if (len > 48000) {
                SendMessageA(g_lu.prep_log, EM_SETSEL, 0, 16000);
                SendMessageA(g_lu.prep_log, EM_REPLACESEL, FALSE, (LPARAM)"");
                len = GetWindowTextLengthA(g_lu.prep_log);
            }
            SendMessageA(g_lu.prep_log, EM_SETSEL, (WPARAM)len, (LPARAM)len);
            SendMessageA(g_lu.prep_log, EM_REPLACESEL, FALSE, (LPARAM)line);
            SendMessageA(g_lu.prep_log, EM_REPLACESEL, FALSE, (LPARAM)"\r\n");
            free(line);
        }
        return 0;
    }
    case WM_LAUNCH_PREP_STEP: {
        char *txt = (char *)lp;
        SendMessageA(g_lu.prep_bar, PBM_SETPOS, wp, 0);
        if (txt) { SetWindowTextA(g_lu.prep_step, txt); free(txt); }
        return 0;
    }
    case WM_LAUNCH_PREP_DONE: {
        g_lu.prep_busy = 0;
        if ((int)wp == 0) {
            lu_show_prep_panel(0);
            lu_refresh_game();
        } else {
            char msg[600];
            snprintf(msg, sizeof msg, "Could not prepare the game: %s", g_lu.prep_err);
            SetWindowTextA(g_lu.prep_title, msg);
            lu_show_prep_panel(1);
        }
        return 0;
    }
    case WM_CLOSE:
        lu_save_main_settings();
        _exit(0);
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void set_app_icons(WNDCLASSEXA *wc) {
    wc->hIcon = LoadIconA(wc->hInstance, MAKEINTRESOURCEA(1));
    if (!wc->hIcon) wc->hIcon = LoadIconA(NULL, IDI_APPLICATION);
    wc->hIconSm = (HICON)LoadImageA(wc->hInstance, MAKEINTRESOURCEA(1), IMAGE_ICON,
                                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!wc->hIconSm) wc->hIconSm = wc->hIcon;
}

static void run_launcher_win32(void) {
    memset(&g_lu, 0, sizeof g_lu);
    g_lu.rec_action = -1;
    g_lu.rec_pad_out = -1;

    StwSettings c = stw_settings_get();
    if (getenv("STW_RES")) { int v = atoi(getenv("STW_RES")); if (v >= 0 && v <= 4) c.scale = v; }

    g_lu.font      = CreateFontA(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
    g_lu.font_bold = CreateFontA(-14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
    g_lu.font_mono = CreateFontA(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, "Consolas");

    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = launcher_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    set_app_icons(&wc);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = "StwLauncherWnd";
    RegisterClassExA(&wc);

    int ww = 600, wh = 650;
    RECT wr = { 0, 0, ww, wh };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&wr, style, FALSE);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    int wx = (sw - (wr.right - wr.left)) / 2, wy = (sh - (wr.bottom - wr.top)) / 2;

    g_lu.hwnd = CreateWindowExA(0, "StwLauncherWnd", "Spartan: Total Warrior - Launcher (Windows)", style,
                                wx, wy, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, wc.hInstance, NULL);

    g_lu.tabs = CreateWindowExA(0, WC_TABCONTROLA, "", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                12, 12, ww - 24, wh - 68, g_lu.hwnd, (HMENU)(uintptr_t)IDC_TABS, wc.hInstance, NULL);
    SendMessageA(g_lu.tabs, WM_SETFONT, (WPARAM)g_lu.font, TRUE);
    const char *tnames[TAB_COUNT] = { "Display and mouse", "Controls", "Controller", "Quality", "Cheats" };
    for (int i = 0; i < TAB_COUNT; i++) {
        TCITEMA ti; memset(&ti, 0, sizeof ti);
        ti.mask = TCIF_TEXT; ti.pszText = (char *)tnames[i];
        SendMessageA(g_lu.tabs, TCM_INSERTITEMA, i, (LPARAM)&ti);
    }

    /* ---- Tab 0: Display & Mouse ---- */
    int ox = 28, oy = 52;
    lu_add(0, "STATIC", "Game", 0, ox, oy, 120, 20, 0, g_lu.font_bold);
    g_lu.game_status    = lu_add(0, "STATIC", "", 0, ox + 135, oy, 405, 42, 0, g_lu.font);
    g_lu.choose_iso_btn = lu_add(0, "BUTTON", "Choose disc image (.iso)...", BS_PUSHBUTTON, ox + 135, oy + 46, 195, 28, IDC_CHOOSE_ISO, g_lu.font);
    g_lu.choose_dir_btn = lu_add(0, "BUTTON", "Choose game folder...",       BS_PUSHBUTTON, ox + 340, oy + 46, 180, 28, IDC_CHOOSE_DIR, g_lu.font);
    g_lu.ext_bar        = lu_add(0, PROGRESS_CLASSA, "", 0, ox + 135, oy + 52, 305, 18, 0, g_lu.font);
    SendMessageA(g_lu.ext_bar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    g_lu.ext_cancel_btn = lu_add(0, "BUTTON", "Cancel", BS_PUSHBUTTON, ox + 450, oy + 46, 75, 28, IDC_CANCEL_EXT, g_lu.font);

    lu_add(0, "STATIC", "Resolution", 0, ox, oy + 88, 120, 20, 0, g_lu.font_bold);
    g_lu.res_combo = lu_add(0, "COMBOBOX", "", CBS_DROPDOWNLIST | WS_VSCROLL, ox + 135, oy + 84, 360, 200, IDC_RES_COMBO, g_lu.font);
    for (int s = 0; s <= 4; s++) {
        char rt[64]; format_res_text(s, c.widescreen, rt, sizeof rt);
        SendMessageA(g_lu.res_combo, CB_ADDSTRING, 0, (LPARAM)rt);
    }
    SendMessageA(g_lu.res_combo, CB_SETCURSEL, (WPARAM)c.scale, 0);
    lu_add(0, "STATIC", "In game: F1 / F2 = lower / higher resolution", 0, ox + 135, oy + 112, 360, 18, 0, g_lu.font);

    lu_add(0, "STATIC", "Aspect ratio", 0, ox, oy + 140, 120, 20, 0, g_lu.font_bold);
    g_lu.asp_combo = lu_add(0, "COMBOBOX", "", CBS_DROPDOWNLIST, ox + 135, oy + 136, 360, 120, IDC_ASP_COMBO, g_lu.font);
    SendMessageA(g_lu.asp_combo, CB_ADDSTRING, 0, (LPARAM)"4:3   original picture");
    SendMessageA(g_lu.asp_combo, CB_ADDSTRING, 0, (LPARAM)"16:9   widescreen (wider view, HUD kept proportional)");
    SendMessageA(g_lu.asp_combo, CB_SETCURSEL, c.widescreen ? 1 : 0, 0);

    lu_add(0, "STATIC", "Language", 0, ox, oy + 174, 120, 20, 0, g_lu.font_bold);
    g_lu.lang_combo = lu_add(0, "COMBOBOX", "", CBS_DROPDOWNLIST, ox + 135, oy + 170, 360, 160, IDC_LANG_COMBO, g_lu.font);
    SendMessageA(g_lu.lang_combo, CB_ADDSTRING, 0, (LPARAM)"Italiano");
    SendMessageA(g_lu.lang_combo, CB_ADDSTRING, 0, (LPARAM)"English");
    SendMessageA(g_lu.lang_combo, CB_ADDSTRING, 0, (LPARAM)"Fran\xe7" "ais");
    SendMessageA(g_lu.lang_combo, CB_ADDSTRING, 0, (LPARAM)"Deutsch");
    SendMessageA(g_lu.lang_combo, CB_ADDSTRING, 0, (LPARAM)"Espa\xf1" "ol");
    SendMessageA(g_lu.lang_combo, CB_SETCURSEL, (WPARAM)lang_to_combo(c.language), 0);

    lu_add(0, "STATIC", "Mouse look", 0, ox, oy + 212, 120, 20, 0, g_lu.font_bold);
    g_lu.sens_slider = lu_add(0, TRACKBAR_CLASSA, "", TBS_AUTOTICKS, ox + 130, oy + 208, 300, 28, IDC_SENS_SLIDER, g_lu.font);
    SendMessageA(g_lu.sens_slider, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
    SendMessageA(g_lu.sens_slider, TBM_SETPOS, TRUE, (LPARAM)lrint(slider_from_sens(c.sens) * 1000.0));
    {
        char sb[32];
        snprintf(sb, sizeof sb, "%.0f%%", c.sens / 0.13333 * 100.0);
        g_lu.sens_val = lu_add(0, "STATIC", sb, 0, ox + 438, oy + 212, 65, 20, 0, g_lu.font);
    }

    g_lu.hud_chk  = lu_add(0, "BUTTON", "Performance HUD in title bar (F3 toggles in game)", BS_AUTOCHECKBOX, ox, oy + 246, 480, 22, IDC_HUD_CHK, g_lu.font);
    g_lu.full_chk = lu_add(0, "BUTTON", "Full screen (F10 or Alt+Enter in game)",             BS_AUTOCHECKBOX, ox, oy + 270, 480, 22, IDC_FULL_CHK, g_lu.font);
    g_lu.show_chk = lu_add(0, "BUTTON", "Show this launcher at startup (hold Alt to bring it back)", BS_AUTOCHECKBOX, ox, oy + 294, 480, 22, IDC_SHOW_CHK, g_lu.font);
    SendMessageA(g_lu.hud_chk,  BM_SETCHECK, c.hud ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.full_chk, BM_SETCHECK, c.fullscreen ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(g_lu.show_chk, BM_SETCHECK, c.show_launcher ? BST_CHECKED : BST_UNCHECKED, 0);

    /* Preparation sub-panel on Tab 0 */
    g_lu.prep_title      = lu_add(0, "STATIC", "", 0, ox, oy + 324, 535, 20, 0, g_lu.font_bold);
    g_lu.prep_step       = lu_add(0, "STATIC", "", 0, ox, oy + 344, 440, 18, 0, g_lu.font);
    g_lu.prep_bar        = lu_add(0, PROGRESS_CLASSA, "", 0, ox, oy + 364, 440, 16, 0, g_lu.font);
    SendMessageA(g_lu.prep_bar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    g_lu.prep_cancel_btn = lu_add(0, "BUTTON", "Cancel", BS_PUSHBUTTON, ox + 452, oy + 356, 82, 26, IDC_PREP_CANCEL, g_lu.font);
    g_lu.prep_retry_btn  = lu_add(0, "BUTTON", "Retry",  BS_PUSHBUTTON, ox + 452, oy + 356, 82, 26, IDC_PREP_RETRY,  g_lu.font);
    g_lu.prep_log        = lu_add(0, "EDIT", "", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, ox, oy + 386, 535, 132, 0, g_lu.font_mono);

    /* ---- Tab 1: Controls ---- */
    lu_add(1, "STATIC", "Select an action below to rebind its keyboard key, mouse button, or modifiers:", 0, ox, oy, 535, 20, 0, g_lu.font_bold);
    g_lu.bind_list = lu_add(1, "LISTBOX", "", LBS_NOTIFY | WS_VSCROLL, ox, oy + 24, 535, 340, IDC_BIND_LIST, g_lu.font_mono);
    g_lu.bind_key_btn = lu_add(1, "BUTTON", "Bind keyboard key...", BS_PUSHBUTTON, ox, oy + 372, 210, 28, IDC_BIND_KEY, g_lu.font);
    g_lu.bind_mouse_combo = lu_add(1, "COMBOBOX", "", CBS_DROPDOWNLIST, ox + 220, oy + 374, 170, 160, IDC_BIND_MOUSE, g_lu.font);
    SendMessageA(g_lu.bind_mouse_combo, CB_ADDSTRING, 0, (LPARAM)"(Bind mouse button...)");
    SendMessageA(g_lu.bind_mouse_combo, CB_ADDSTRING, 0, (LPARAM)"Left click");
    SendMessageA(g_lu.bind_mouse_combo, CB_ADDSTRING, 0, (LPARAM)"Right click");
    SendMessageA(g_lu.bind_mouse_combo, CB_ADDSTRING, 0, (LPARAM)"Middle click");
    SendMessageA(g_lu.bind_mouse_combo, CB_ADDSTRING, 0, (LPARAM)"Mouse button 4");
    SendMessageA(g_lu.bind_mouse_combo, CB_ADDSTRING, 0, (LPARAM)"Mouse button 5");
    lu_add(1, "BUTTON", "Default", BS_PUSHBUTTON, ox + 400, oy + 372, 64, 28, IDC_BIND_DEF, g_lu.font);
    lu_add(1, "BUTTON", "Clear",   BS_PUSHBUTTON, ox + 470, oy + 372, 64, 28, IDC_BIND_CLR, g_lu.font);

    lu_add(1, "STATIC", "Required modifiers:", 0, ox, oy + 412, 130, 20, 0, g_lu.font);
    g_lu.mod_shift = lu_add(1, "BUTTON", "Shift", BS_AUTOCHECKBOX, ox + 135, oy + 410, 75, 22, IDC_MOD_SHIFT, g_lu.font);
    g_lu.mod_ctrl  = lu_add(1, "BUTTON", "Ctrl",  BS_AUTOCHECKBOX, ox + 215, oy + 410, 75, 22, IDC_MOD_CTRL,  g_lu.font);
    g_lu.mod_alt   = lu_add(1, "BUTTON", "Alt",   BS_AUTOCHECKBOX, ox + 295, oy + 410, 75, 22, IDC_MOD_ALT,   g_lu.font);
    g_lu.mod_win   = lu_add(1, "BUTTON", "Win",   BS_AUTOCHECKBOX, ox + 375, oy + 410, 75, 22, IDC_MOD_WIN,   g_lu.font);

    lu_add(1, "BUTTON", "Reset all controls to defaults", BS_PUSHBUTTON, ox, oy + 446, 220, 28, IDC_BIND_RESET, g_lu.font);
    lu_add(1, "STATIC", "Mouse turns the camera and wheel zooms. F9 releases/captures the cursor.", 0, ox, oy + 484, 535, 20, 0, g_lu.font);
    lu_refresh_bind_list(0);

    /* ---- Tab 2: Controller ---- */
    g_lu.pad_status = lu_add(2, "STATIC", "", 0, ox, oy, 535, 36, 0, g_lu.font);
    g_lu.pad_rumble = lu_add(2, "BUTTON", "Enable controller rumble", BS_AUTOCHECKBOX, ox, oy + 40, 220, 22, IDC_PAD_RUMBLE, g_lu.font);
    lu_add(2, "STATIC", "Rumble strength", 0, ox + 235, oy + 42, 110, 20, 0, g_lu.font);
    g_lu.pad_rstr = lu_add(2, TRACKBAR_CLASSA, "", 0, ox + 345, oy + 38, 140, 26, IDC_PAD_RSTR, g_lu.font);
    SendMessageA(g_lu.pad_rstr, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    g_lu.pad_rstr_val = lu_add(2, "STATIC", "", 0, ox + 490, oy + 42, 48, 20, 0, g_lu.font);

    lu_add(2, "STATIC", "Left stick dead zone", 0, ox, oy + 72, 160, 20, 0, g_lu.font);
    g_lu.pad_dzl = lu_add(2, TRACKBAR_CLASSA, "", 0, ox + 165, oy + 68, 130, 26, IDC_PAD_DZL, g_lu.font);
    SendMessageA(g_lu.pad_dzl, TBM_SETRANGE, TRUE, MAKELPARAM(0, 30));
    g_lu.pad_dzl_val = lu_add(2, "STATIC", "", 0, ox + 300, oy + 72, 45, 20, 0, g_lu.font);

    lu_add(2, "STATIC", "Right stick dead zone", 0, ox, oy + 100, 160, 20, 0, g_lu.font);
    g_lu.pad_dzr = lu_add(2, TRACKBAR_CLASSA, "", 0, ox + 165, oy + 96, 130, 26, IDC_PAD_DZR, g_lu.font);
    SendMessageA(g_lu.pad_dzr, TBM_SETRANGE, TRUE, MAKELPARAM(0, 30));
    g_lu.pad_dzr_val = lu_add(2, "STATIC", "", 0, ox + 300, oy + 100, 45, 20, 0, g_lu.font);

    lu_add(2, "STATIC", "Camera stick sensitivity", 0, ox, oy + 128, 160, 20, 0, g_lu.font);
    g_lu.pad_sensr = lu_add(2, TRACKBAR_CLASSA, "", 0, ox + 165, oy + 124, 130, 26, IDC_PAD_SENSR, g_lu.font);
    SendMessageA(g_lu.pad_sensr, TBM_SETRANGE, TRUE, MAKELPARAM(50, 200));
    g_lu.pad_sensr_val = lu_add(2, "STATIC", "", 0, ox + 300, oy + 128, 45, 20, 0, g_lu.font);

    lu_add(2, "STATIC", "Trigger threshold", 0, ox, oy + 156, 160, 20, 0, g_lu.font);
    g_lu.pad_trig = lu_add(2, TRACKBAR_CLASSA, "", 0, ox + 165, oy + 152, 130, 26, IDC_PAD_TRIG, g_lu.font);
    SendMessageA(g_lu.pad_trig, TBM_SETRANGE, TRUE, MAKELPARAM(5, 95));
    g_lu.pad_trig_val = lu_add(2, "STATIC", "", 0, ox + 300, oy + 156, 45, 20, 0, g_lu.font);

    g_lu.pad_invry = lu_add(2, "BUTTON", "Invert camera Y", BS_AUTOCHECKBOX, ox + 360, oy + 72,  175, 22, IDC_PAD_INVRY, g_lu.font);
    g_lu.pad_invly = lu_add(2, "BUTTON", "Invert left Y",   BS_AUTOCHECKBOX, ox + 360, oy + 100, 175, 22, IDC_PAD_INVLY, g_lu.font);
    g_lu.pad_swap  = lu_add(2, "BUTTON", "Swap A/B & X/Y",  BS_AUTOCHECKBOX, ox + 360, oy + 128, 175, 22, IDC_PAD_SWAP,  g_lu.font);

    lu_add(2, "STATIC", "Xbox button mapping:", 0, ox, oy + 188, 300, 20, 0, g_lu.font_bold);
    g_lu.pad_list = lu_add(2, "LISTBOX", "", LBS_NOTIFY | WS_VSCROLL, ox, oy + 210, 535, 224, IDC_PAD_LIST, g_lu.font_mono);
    g_lu.pad_cap_btn = lu_add(2, "BUTTON", "Press controller button...", BS_PUSHBUTTON, ox, oy + 442, 200, 28, IDC_PAD_CAP, g_lu.font);
    g_lu.pad_src_combo = lu_add(2, "COMBOBOX", "", CBS_DROPDOWNLIST | WS_VSCROLL, ox + 210, oy + 444, 325, 220, IDC_PAD_SRC, g_lu.font);
    SendMessageA(g_lu.pad_src_combo, CB_ADDSTRING, 0, (LPARAM)"(none)");
    for (int s = 0; s < PS_COUNT; s++) SendMessageA(g_lu.pad_src_combo, CB_ADDSTRING, 0, (LPARAM)stw_pad_src_name(s));
    lu_add(2, "BUTTON", "Reset controller settings", BS_PUSHBUTTON, ox, oy + 478, 200, 28, IDC_PAD_RESET, g_lu.font);
    lu_refresh_pad_ui(0);
    lu_refresh_pad_status();

    /* ---- Tab 3: Quality ---- */
    lu_add(3, "STATIC", "Anti-aliasing", 0, ox, oy + 10, 125, 20, 0, g_lu.font_bold);
    g_lu.qual_aa = lu_add(3, "COMBOBOX", "", CBS_DROPDOWNLIST, ox + 135, oy + 6, 360, 200, IDC_QUAL_AA, g_lu.font);
    SendMessageA(g_lu.qual_aa, CB_ADDSTRING, 0, (LPARAM)"Off");
    SendMessageA(g_lu.qual_aa, CB_ADDSTRING, 0, (LPARAM)"FXAA 3.11 Quality (post-process)");
    SendMessageA(g_lu.qual_aa, CB_ADDSTRING, 0, (LPARAM)"MSAA 2x (3D scene)");
    SendMessageA(g_lu.qual_aa, CB_ADDSTRING, 0, (LPARAM)"MSAA 4x (3D scene)");
    SendMessageA(g_lu.qual_aa, CB_ADDSTRING, 0, (LPARAM)"MSAA 8x (3D scene)");
    SendMessageA(g_lu.qual_aa, CB_ADDSTRING, 0, (LPARAM)"MSAA 4x + FXAA 3.11 (recommended)");
    SendMessageA(g_lu.qual_aa, CB_ADDSTRING, 0, (LPARAM)"MSAA 8x + FXAA 3.11 (maximum)");

    lu_add(3, "STATIC", "Texture filtering", 0, ox, oy + 42, 125, 20, 0, g_lu.font_bold);
    g_lu.qual_aniso = lu_add(3, "COMBOBOX", "", CBS_DROPDOWNLIST, ox + 135, oy + 38, 360, 160, IDC_QUAL_ANISO, g_lu.font);
    SendMessageA(g_lu.qual_aniso, CB_ADDSTRING, 0, (LPARAM)"Original (no anisotropic)");
    SendMessageA(g_lu.qual_aniso, CB_ADDSTRING, 0, (LPARAM)"Anisotropic 4x");
    SendMessageA(g_lu.qual_aniso, CB_ADDSTRING, 0, (LPARAM)"Anisotropic 8x");
    SendMessageA(g_lu.qual_aniso, CB_ADDSTRING, 0, (LPARAM)"Anisotropic 16x (recommended)");

    lu_add(3, "STATIC", "Sharpening (CAS)", 0, ox, oy + 78, 125, 20, 0, g_lu.font_bold);
    g_lu.qual_sharp = lu_add(3, TRACKBAR_CLASSA, "", 0, ox + 130, oy + 74, 300, 26, IDC_QUAL_SHARP, g_lu.font);
    SendMessageA(g_lu.qual_sharp, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    g_lu.qual_sharp_val = lu_add(3, "STATIC", "", 0, ox + 438, oy + 78, 60, 20, 0, g_lu.font);

    lu_add(3, "STATIC", "Color & tone", 0, ox, oy + 114, 125, 20, 0, g_lu.font_bold);
    g_lu.qual_prof = lu_add(3, "COMBOBOX", "", CBS_DROPDOWNLIST, ox + 135, oy + 110, 360, 160, IDC_QUAL_PROF, g_lu.font);
    SendMessageA(g_lu.qual_prof, CB_ADDSTRING, 0, (LPARAM)"Original (faithful Xbox colors)");
    SendMessageA(g_lu.qual_prof, CB_ADDSTRING, 0, (LPARAM)"Enhanced (balanced contrast & clarity)");
    SendMessageA(g_lu.qual_prof, CB_ADDSTRING, 0, (LPARAM)"Cinematic (filmic ACES + warm highlights)");
    SendMessageA(g_lu.qual_prof, CB_ADDSTRING, 0, (LPARAM)"Vivid (punchy colors & contrast)");

    lu_add(3, "STATIC", "Vibrance", 0, ox, oy + 150, 125, 20, 0, g_lu.font_bold);
    g_lu.qual_vib = lu_add(3, TRACKBAR_CLASSA, "", 0, ox + 130, oy + 146, 300, 26, IDC_QUAL_VIB, g_lu.font);
    SendMessageA(g_lu.qual_vib, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    g_lu.qual_vib_val = lu_add(3, "STATIC", "", 0, ox + 438, oy + 150, 60, 20, 0, g_lu.font);

    lu_add(3, "STATIC", "Gamma", 0, ox, oy + 184, 125, 20, 0, g_lu.font_bold);
    g_lu.qual_gamma = lu_add(3, TRACKBAR_CLASSA, "", 0, ox + 130, oy + 180, 300, 26, IDC_QUAL_GAMMA, g_lu.font);
    SendMessageA(g_lu.qual_gamma, TBM_SETRANGE, TRUE, MAKELPARAM(70, 140));
    g_lu.qual_gamma_val = lu_add(3, "STATIC", "", 0, ox + 438, oy + 184, 60, 20, 0, g_lu.font);

    g_lu.qual_bloom   = lu_add(3, "BUTTON", "Smooth bicubic bloom (HQ)",      BS_AUTOCHECKBOX, ox,       oy + 224, 250, 22, IDC_QUAL_BLOOM,   g_lu.font);
    g_lu.qual_deband  = lu_add(3, "BUTTON", "Gradient debanding",             BS_AUTOCHECKBOX, ox + 265, oy + 224, 250, 22, IDC_QUAL_DEBAND,  g_lu.font);
    g_lu.qual_bicubic = lu_add(3, "BUTTON", "Catmull-Rom sharp scaling",      BS_AUTOCHECKBOX, ox,       oy + 252, 250, 22, IDC_QUAL_BICUBIC, g_lu.font);
    g_lu.qual_vig     = lu_add(3, "BUTTON", "Subtle cinematic vignette",      BS_AUTOCHECKBOX, ox + 265, oy + 252, 250, 22, IDC_QUAL_VIG,     g_lu.font);
    g_lu.qual_vsync   = lu_add(3, "BUTTON", "VSync (reduce screen tearing)",  BS_AUTOCHECKBOX, ox,       oy + 280, 250, 22, IDC_QUAL_VSYNC,   g_lu.font);
    g_lu.qual_rt = lu_add(3, "BUTTON", "Screen-space ray tracing (F8)", BS_AUTOCHECKBOX,
                          ox + 265, oy + 280, 265, 22, IDC_QUAL_RT, g_lu.font);

    lu_add(3, "BUTTON", "Apply Recommended Enhanced", BS_PUSHBUTTON, ox,       oy + 318, 220, 30, IDC_QUAL_PRESET_ENH,  g_lu.font_bold);
    lu_add(3, "BUTTON", "Reset to Original",          BS_PUSHBUTTON, ox + 232, oy + 318, 160, 30, IDC_QUAL_PRESET_ORIG, g_lu.font);

    lu_add(3, "STATIC", "MSAA smooths 3D geometry edges; FXAA 3.11 cleans transparent edges & shaders. 16x Anisotropic sharpens angled ground textures.",
           0, ox, oy + 362, 535, 36, 0, g_lu.font);
    lu_add(3, "STATIC", "In game: F4 = Color profile, F5 = Toggle filters (A/B), F6 = Cycle AA, F7 = Sharpening",
           0, ox, oy + 404, 535, 22, 0, g_lu.font_bold);
    lu_add(3, "STATIC", "Ray tracing adds contact shadows and indirect light from visible surfaces. It may reduce frame rate, especially at high resolutions.",
           0, ox, oy + 440, 535, 52, 0, g_lu.font);
    lu_apply_quality_to_ui(&c);

    /* Tab 4: Cheats */
    lu_add(4, "STATIC", "Player cheats", 0, ox, oy, 530, 24, 0, g_lu.font_bold);
    lu_add(4, "STATIC", "Choose any combination. You can also switch each cheat on or off during play.",
           0, ox, oy + 30, 530, 38, 0, g_lu.font);
    g_lu.cheat_health = lu_add(4, "BUTTON", "Refill health    (Ctrl+1)", BS_AUTOCHECKBOX,
                               ox, oy + 78, 510, 24, IDC_CHEAT_HEALTH, g_lu.font_bold);
    lu_add(4, "STATIC", "Restores health while alive. A single lethal hit can still kill you.",
           0, ox + 20, oy + 108, 505, 38, 0, g_lu.font);
    g_lu.cheat_power = lu_add(4, "BUTTON", "Refill power    (Ctrl+2)", BS_AUTOCHECKBOX,
                              ox, oy + 162, 510, 24, IDC_CHEAT_POWER, g_lu.font_bold);
    lu_add(4, "STATIC", "Keeps the power bar full for special attacks.",
           0, ox + 20, oy + 192, 505, 38, 0, g_lu.font);
    g_lu.cheat_arrows = lu_add(4, "BUTTON", "Unlimited arrows    (Ctrl+3)", BS_AUTOCHECKBOX,
                               ox, oy + 246, 510, 24, IDC_CHEAT_ARROWS, g_lu.font_bold);
    lu_add(4, "STATIC", "Refills your quiver to 30 arrows.",
           0, ox + 20, oy + 276, 505, 38, 0, g_lu.font);
    lu_add(4, "STATIC", "These settings persist between sessions. Switching a cheat off stops future refills.",
           0, ox, oy + 342, 530, 46, 0, g_lu.font);
    SendMessageA(g_lu.cheat_health, BM_SETCHECK, c.cheat_health, 0);
    SendMessageA(g_lu.cheat_power, BM_SETCHECK, c.cheat_power, 0);
    SendMessageA(g_lu.cheat_arrows, BM_SETCHECK, c.cheat_arrows, 0);

    /* Bottom buttons */
    g_lu.quit_btn = CreateWindowExA(0, "BUTTON", "Quit", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                    20, wh - 44, 100, 32, g_lu.hwnd, (HMENU)(uintptr_t)IDC_QUIT, wc.hInstance, NULL);
    g_lu.play_btn = CreateWindowExA(0, "BUTTON", "Play", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                    ww - 120, wh - 44, 100, 32, g_lu.hwnd, (HMENU)(uintptr_t)IDC_PLAY, wc.hInstance, NULL);
    SendMessageA(g_lu.quit_btn, WM_SETFONT, (WPARAM)g_lu.font, TRUE);
    SendMessageA(g_lu.play_btn, WM_SETFONT, (WPARAM)g_lu.font_bold, TRUE);

    lu_switch_tab(0);
    lu_refresh_game();

    ShowWindow(g_lu.hwnd, SW_SHOW);
    UpdateWindow(g_lu.hwnd);
    SetTimer(g_lu.hwnd, 1, 200, NULL);

    if (getenv("STW_LAUNCHERPICK"))
        lu_handle_path(getenv("STW_LAUNCHERPICK"));

    MSG m;
    while (!g_lu.done_modal && GetMessageA(&m, NULL, 0, 0) > 0) {
        if (g_lu.rec_action >= 0 && (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN)) {
            int vk = (int)m.wParam;
            if (vk == VK_LSHIFT || vk == VK_RSHIFT) vk = VK_SHIFT;
            if (vk == VK_LCONTROL || vk == VK_RCONTROL) vk = VK_CONTROL;
            if (vk == VK_LMENU || vk == VK_RMENU) vk = VK_MENU;
            if (vk == VK_RWIN) vk = VK_LWIN;
            if (vk == VK_ESCAPE) {
                int a = g_lu.rec_action;
                g_lu.rec_action = -1;
                lu_refresh_bind_list(a);
                continue;
            }
            StwBinding nb = stw_binding_get(g_lu.rec_action);
            nb.kind = 1;
            nb.code = vk;
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN) {
                nb.mods = 0;
            } else {
                int mods = 0;
                if (GetAsyncKeyState(VK_SHIFT)   & 0x8000) mods |= MOD_SHIFT;
                if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CTRL;
                if (GetAsyncKeyState(VK_MENU)    & 0x8000) mods |= MOD_OPT;
                if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) mods |= MOD_CMD;
                nb.mods = mods;
            }
            int a = g_lu.rec_action;
            g_lu.rec_action = -1;
            stw_binding_put(a, nb);
            lu_refresh_bind_list(a);
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }

    KillTimer(g_lu.hwnd, 1);
    lu_save_main_settings();
    DestroyWindow(g_lu.hwnd);
    g_lu.hwnd = NULL;
}

static int launcher_wanted(void) {
    char err[256];
    if (getenv("STW_HEADLESS")) return 0;
    if ((!stw_game_valid(stw_game_root(), err, sizeof err) || !stw_lifted_ready()) && !getenv("STW_NOLAUNCHER")) return 1;
    if (getenv("STW_NOLAUNCHER")) return 0;
    if (GetAsyncKeyState(VK_MENU) & 0x8000) return 1;
    return stw_settings_get().show_launcher;
}

/* ============================================================================================
 * Game Window & DXGI / Direct3D 11 Presenter
 * ============================================================================================ */
#define WM_GAME_MOUSELOOK (WM_APP + 10)

static HWND g_hwnd;
static ID3D11Device *p_dev;
static ID3D11DeviceContext *p_ctx;
static IDXGISwapChain *p_swap;
static ID3D11RenderTargetView *p_bb_rtv;
static uint32_t bb_w, bb_h;
static volatile LONG pending_resize;
static volatile uint32_t pend_w, pend_h;

static ID3D11VertexShader *p_vs;
static ID3D11PixelShader  *p_ps_copy, *p_ps_fxaa, *p_ps_cas, *p_ps_grade, *p_ps_present;
static ID3D11SamplerState *p_smp_lin, *p_smp_near;
static ID3D11BlendState   *p_bs_opaque;
static ID3D11DepthStencilState *p_dss_off;
static ID3D11RasterizerState   *p_rs_none;
static ID3D11Buffer       *p_cb_post;

static ID3D11Texture2D          *ptr_tex;
static ID3D11ShaderResourceView *ptr_srv;
static uint32_t ptr_w, ptr_h;

static ID3D11Texture2D          *filt_tex[2];
static ID3D11RenderTargetView   *filt_rtv[2];
static ID3D11ShaderResourceView *filt_srv[2];
static uint32_t filt_w[2], filt_h[2];

static int q_aa, q_fxaa, q_sharpen, q_profile, q_vibrance, q_gamma = 100, q_deband = 1, q_vignette, q_bicubic = 1, q_vsync;
static int q_filters_on = 1;
static int hud_on, is_fullscreen;
static WINDOWPLACEMENT prev_wp = { sizeof(WINDOWPLACEMENT) };
static double present_aspect = 4.0 / 3.0;
static volatile uint32_t hud_frames;
static uint64_t flash_until_ms;
static char flash_msg[160];
static int cursor_hidden;

static uint64_t game_now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000ull + (uint64_t)(t.tv_nsec / 1000000L);
}

static void apply_cursor_capture_ui(int on) {
    if (!g_hwnd) return;
    if (on) {
        RECT rc;
        GetClientRect(g_hwnd, &rc);
        POINT tl = { rc.left, rc.top }, br = { rc.right, rc.bottom };
        ClientToScreen(g_hwnd, &tl);
        ClientToScreen(g_hwnd, &br);
        RECT clip = { tl.x, tl.y, br.x, br.y };
        ClipCursor(&clip);
        if (!cursor_hidden) { while (ShowCursor(FALSE) >= 0) {} cursor_hidden = 1; }
    } else {
        ClipCursor(NULL);
        if (cursor_hidden) { while (ShowCursor(TRUE) < 0) {} cursor_hidden = 0; }
    }
}

void display_win32_mouselook(int on) {
    if (g_hwnd) PostMessageA(g_hwnd, WM_GAME_MOUSELOOK, (WPARAM)on, 0);
}

static void update_window_title_ui(float fps) {
    if (!g_hwnd) return;
    uint64_t now = game_now_ms();
    if (now < flash_until_ms && flash_msg[0]) {
        SetWindowTextA(g_hwnd, flash_msg);
        return;
    }
    if (hud_on) {
        char rt[64], title[256];
        int wide = stw_settings_get().widescreen;
        format_res_text(gpu_res(), wide, rt, sizeof rt);
        snprintf(title, sizeof title, "Spartan: Total Warrior  |  %.0f FPS  |  %s  %s  |  %s",
                 fps, rt, wide ? "16:9" : "4:3", gpu_adapter_name());
        SetWindowTextA(g_hwnd, title);
    } else {
        SetWindowTextA(g_hwnd, "Spartan: Total Warrior (native recomp)");
    }
}

static void flash_title(const char *msg) {
    snprintf(flash_msg, sizeof flash_msg, "%s", msg);
    flash_until_ms = game_now_ms() + 2000ull;
    if (g_hwnd) SetWindowTextA(g_hwnd, flash_msg);
}

static void act_scale(int dir) {
    int s = gpu_res() + dir;
    if (s < 0) s = 0;
    if (s > 4) s = 4;
    gpu_set_res(s);
    StwSettings c = stw_settings_get(); c.scale = s; stw_settings_put(&c);
    char rt[64], msg[128];
    format_res_text(s, c.widescreen, rt, sizeof rt);
    snprintf(msg, sizeof msg, "Internal resolution: %s", rt);
    flash_title(msg);
}

static void act_hud(void) {
    hud_on = !hud_on;
    StwSettings c = stw_settings_get(); c.hud = hud_on; stw_settings_put(&c);
    flash_title(hud_on ? "Performance HUD: ON" : "Performance HUD: OFF");
}

static void load_quality(void);

static void act_profile(void) {
    load_quality();
    static const char *pnames[4] = { "Original", "Enhanced (Balanced)", "Cinematic (ACES)", "Vivid" };
    q_profile = (q_profile + 1) & 3;
    q_filters_on = 1;
    StwSettings c = stw_settings_get(); c.color_profile = q_profile; stw_settings_put(&c);
    char msg[128];
    snprintf(msg, sizeof msg, "Color profile: %s", pnames[q_profile]);
    flash_title(msg);
}

static void act_filters_toggle(void) {
    load_quality();
    q_filters_on = !q_filters_on;
    flash_title(q_filters_on ? "Post-processing filters: ON" : "Post-processing filters: OFF (raw comparison)");
}

static void act_extra(int key) {
    StwSettings c = stw_settings_get();
    int *setting;
    const char *label;
    switch (key) {
    case VK_F8: setting = &c.raytrace; label = "Screen-space ray tracing"; break;
    case '1': setting = &c.cheat_health; label = "Health refill"; break;
    case '2': setting = &c.cheat_power; label = "Power refill"; break;
    case '3': setting = &c.cheat_arrows; label = "Unlimited arrows"; break;
    default: return;
    }
    *setting = !*setting;
    if (key == VK_F8 && *setting) q_filters_on = 1;
    stw_settings_put(&c);
    char msg[96];
    snprintf(msg, sizeof msg, "%s: %s", label, *setting ? "ON" : "OFF");
    flash_title(msg);
}

static void act_aa(void) {
    load_quality();
    static const char *anames[7] = { "Off", "FXAA 3.11", "MSAA 2x", "MSAA 4x", "MSAA 8x", "MSAA 4x + FXAA 3.11", "MSAA 8x + FXAA 3.11" };
    static const int ms_req[7] = { 1, 1, 2, 4, 8, 4, 8 };
    q_aa = (q_aa + 1) % 7;
    q_fxaa = (q_aa == 1 || q_aa == 5 || q_aa == 6);
    q_filters_on = 1;
    gpu_set_msaa(ms_req[q_aa]);
    StwSettings c = stw_settings_get(); c.aa = q_aa; stw_settings_put(&c);
    char msg[128];
    snprintf(msg, sizeof msg, "Anti-aliasing: %s (active MSAA: %dx)", anames[q_aa], gpu_msaa_samples());
    flash_title(msg);
}

static void act_sharpen(void) {
    load_quality();
    static const int steps[4] = { 0, 25, 50, 75 };
    int next = steps[1];
    for (int i = 0; i < 4; i++) {
        if (q_sharpen < steps[i]) { next = steps[i]; break; }
        if (i == 3) next = 0;
    }
    q_sharpen = next;
    q_filters_on = 1;
    StwSettings c = stw_settings_get(); c.sharpen = q_sharpen; stw_settings_put(&c);
    char msg[128];
    if (q_sharpen) snprintf(msg, sizeof msg, "Sharpening (CAS): %d%%", q_sharpen);
    else snprintf(msg, sizeof msg, "Sharpening (CAS): OFF");
    flash_title(msg);
}

static void set_fullscreen(int want) {
    if (!g_hwnd || want == is_fullscreen) return;
    DWORD st = (DWORD)GetWindowLongPtrA(g_hwnd, GWL_STYLE);
    if (want) {
        MONITORINFO mi = { sizeof mi };
        if (GetWindowPlacement(g_hwnd, &prev_wp) &&
            GetMonitorInfoA(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongPtrA(g_hwnd, GWL_STYLE, st & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(g_hwnd, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            is_fullscreen = 1;
        }
    } else {
        SetWindowLongPtrA(g_hwnd, GWL_STYLE, st | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_hwnd, &prev_wp);
        SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        is_fullscreen = 0;
    }
    if (input_mouselook()) apply_cursor_capture_ui(1);
}

static void act_full(void) {
    set_fullscreen(!is_fullscreen);
    StwSettings c = stw_settings_get(); c.fullscreen = is_fullscreen; stw_settings_put(&c);
}

static void quit_now(void) {
    ClipCursor(NULL);
    fflush(NULL);
    _exit(0);
}

static LRESULT CALLBACK game_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_GAME_MOUSELOOK:
        apply_cursor_capture_ui((int)wp);
        return 0;
    case WM_SETFOCUS:
        input_set_mouselook(1);
        apply_cursor_capture_ui(1);
        return 0;
    case WM_KILLFOCUS:
        input_set_mouselook(0);
        apply_cursor_capture_ui(0);
        input_release_all();
        return 0;
    case WM_MOVE:
        if (input_mouselook()) apply_cursor_capture_ui(1);
        return 0;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            uint32_t nw = LOWORD(lp), nh = HIWORD(lp);
            if (nw > 0 && nh > 0) {
                pend_w = nw; pend_h = nh;
                InterlockedExchange(&pending_resize, 1);
            }
            if (input_mouselook()) apply_cursor_capture_ui(1);
        }
        return 0;
    case WM_TIMER: {
        static uint64_t last_ms;
        static float cur_fps;
        uint64_t now = game_now_ms();
        uint32_t f = __atomic_exchange_n(&hud_frames, 0, __ATOMIC_RELAXED);
        if (last_ms && now > last_ms) cur_fps = (float)f * 1000.f / (float)(now - last_ms);
        last_ms = now;
        update_window_title_ui(cur_fps);
        return 0;
    }
    case WM_INPUT: {
        if (!input_mouselook()) break;
        RAWINPUT ri;
        UINT sz = sizeof ri;
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1) {
            if (ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                if (ri.data.mouse.lLastX || ri.data.mouse.lLastY)
                    input_mouse_move((double)ri.data.mouse.lLastX, (double)ri.data.mouse.lLastY);
            }
        }
        return 0;
    }
    case WM_LBUTTONDOWN:
        if (!input_mouselook()) { input_set_mouselook(1); apply_cursor_capture_ui(1); }
        input_mouse_button(0, 1);
        return 0;
    case WM_LBUTTONUP:   input_mouse_button(0, 0); return 0;
    case WM_RBUTTONDOWN: input_mouse_button(1, 1); return 0;
    case WM_RBUTTONUP:   input_mouse_button(1, 0); return 0;
    case WM_MBUTTONDOWN: input_mouse_button(2, 1); return 0;
    case WM_MBUTTONUP:   input_mouse_button(2, 0); return 0;
    case WM_XBUTTONDOWN: input_mouse_button(HIWORD(wp) == XBUTTON1 ? 3 : 4, 1); return TRUE;
    case WM_XBUTTONUP:   input_mouse_button(HIWORD(wp) == XBUTTON1 ? 3 : 4, 0); return TRUE;
    case WM_MOUSEWHEEL:
        input_scroll((double)(SHORT)HIWORD(wp) / (double)WHEEL_DELTA);
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && (lp & (1 << 29))) { act_full(); return 0; }   /* Alt+Enter */
        if (wp == VK_F4 && (lp & (1 << 29))) { quit_now(); return 0; }       /* Alt+F4 */
        if (wp == VK_F10) { if (!(lp & (1 << 30))) act_full(); return 0; }   /* F10 is a syskey on Win32 */
        input_key((uint16_t)wp, 1);
        return 0;
    case WM_SYSKEYUP:
        if (wp == VK_F10) return 0;
        input_key((uint16_t)wp, 0);
        return 0;
    case WM_KEYDOWN: {
        int repeat = (lp & (1 << 30)) != 0;
        if (wp == VK_F8 || ((GetKeyState(VK_CONTROL) & 0x8000) && wp >= '1' && wp <= '3')) {
            if (!repeat) act_extra((int)wp);
            return 0;
        }
        if (!repeat) {
            if (wp == VK_F1)  { act_scale(-1); return 0; }
            if (wp == VK_F2)  { act_scale(1);  return 0; }
            if (wp == VK_F3)  { act_hud();     return 0; }
            if (wp == VK_F4)  { act_profile(); return 0; }
            if (wp == VK_F5)  { act_filters_toggle(); return 0; }
            if (wp == VK_F6)  { act_aa();      return 0; }
            if (wp == VK_F7)  { act_sharpen(); return 0; }
            if (wp == VK_F9)  { int n = !input_mouselook(); input_set_mouselook(n); apply_cursor_capture_ui(n); flash_title(n ? "Mouse captured (F9 releases)" : "Mouse released (click or F9 captures)"); return 0; }
            if (wp == VK_F10) { act_full();    return 0; }
            if (wp == 'Q' && (GetKeyState(VK_CONTROL) & 0x8000)) { quit_now(); return 0; }
            input_log("key down %u", (unsigned)wp);
        }
        input_key((uint16_t)wp, 1);
        return 0;
    }
    case WM_KEYUP:
        input_log("key up %u", (unsigned)wp);
        input_key((uint16_t)wp, 0);
        return 0;
    case WM_CLOSE:
    case WM_DESTROY:
        quit_now();
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static int compile_disp_hlsl(const char *src, const char *entry, const char *target, ID3DBlob **out) {
    ID3DBlob *err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, out, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "stw: presenter HLSL %s failed: %s\n", entry, err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?");
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    if (err) ID3D10Blob_Release(err);
    return 1;
}

static void create_bb_rtv(void) {
    if (p_bb_rtv) { ID3D11RenderTargetView_Release(p_bb_rtv); p_bb_rtv = NULL; }
    ID3D11Texture2D *bb = NULL;
    if (SUCCEEDED(IDXGISwapChain_GetBuffer(p_swap, 0, &IID_ID3D11Texture2D, (void **)&bb))) {
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D_GetDesc(bb, &td);
        bb_w = td.Width; bb_h = td.Height;
        ID3D11Device_CreateRenderTargetView(p_dev, (ID3D11Resource *)bb, NULL, &p_bb_rtv);
        ID3D11Texture2D_Release(bb);
    }
}

static void setup_d3d11_presenter(HWND hwnd, uint32_t init_w, uint32_t init_h) {
    void *sd = NULL, *sc = NULL;
    if (!gpu_d3d11_shared(&sd, &sc)) {
        MessageBoxA(hwnd, "Direct3D 11 initialization failed.", "Spartan: Total Warrior", MB_ICONERROR | MB_OK);
        exit(1);
    }
    p_dev = (ID3D11Device *)sd;
    p_ctx = (ID3D11DeviceContext *)sc;

    gpu_d3d11_lock();
    IDXGIFactory *factory = NULL;
    IDXGIFactory1 *factory1 = NULL;
    if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory1)) && factory1) {
        IDXGIFactory1_QueryInterface(factory1, &IID_IDXGIFactory, (void **)&factory);
        IDXGIFactory1_Release(factory1);
    } else {
        IDXGIDevice *dxgi_dev = NULL;
        IDXGIAdapter *adapter = NULL;
        ID3D11Device_QueryInterface(p_dev, &IID_IDXGIDevice, (void **)&dxgi_dev);
        if (dxgi_dev) { IDXGIDevice_GetAdapter(dxgi_dev, &adapter); IDXGIDevice_Release(dxgi_dev); }
        if (adapter)  { IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory, (void **)&factory); IDXGIAdapter_Release(adapter); }
    }

    DXGI_SWAP_CHAIN_DESC scd;
    memset(&scd, 0, sizeof scd);
    scd.BufferCount = 2;
    scd.BufferDesc.Width = init_w;
    scd.BufferDesc.Height = init_h;
    scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    HRESULT hr = factory ? IDXGIFactory_CreateSwapChain(factory, (IUnknown *)p_dev, &scd, &p_swap) : E_FAIL;
    if (FAILED(hr) || !p_swap) {
        fprintf(stderr, "stw: CreateSwapChain failed (%#lx)\n", (unsigned long)hr);
        exit(1);
    }
    IDXGIFactory_MakeWindowAssociation(factory, hwnd, DXGI_MWA_NO_ALT_ENTER);
    IDXGIFactory_Release(factory);

    create_bb_rtv();

    static const char *disp_hlsl =
        "struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "VOut vs(uint vid : SV_VertexID) {\n"
        "  float2 p = float2((vid << 1) & 2, vid & 2);\n"
        "  VOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;\n"
        "}\n"
        "Texture2D<float4> t : register(t0);\n"
        "SamplerState s_lin  : register(s0);\n"
        "SamplerState s_near : register(s1);\n"
        "cbuffer PostCB : register(b0) { float4 p0; float4 p1; };\n"
        "float4 fs_copy(VOut pin) : SV_Target { return float4(t.Sample(s_lin, pin.uv).rgb, 1.0); }\n"
        "static float lum(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
        "float4 fs_fxaa(VOut pin) : SV_Target {\n"
        "  uint tw, th; t.GetDimensions(tw, th);\n"
        "  float2 px = 1.0 / float2(tw, th);\n"
        "  float2 uv = pin.uv;\n"
        "  float3 rgbM  = t.SampleLevel(s_lin, uv, 0).rgb;\n"
        "  float3 rgbN  = t.SampleLevel(s_lin, uv + float2( 0, -1) * px, 0).rgb;\n"
        "  float3 rgbS  = t.SampleLevel(s_lin, uv + float2( 0,  1) * px, 0).rgb;\n"
        "  float3 rgbE  = t.SampleLevel(s_lin, uv + float2( 1,  0) * px, 0).rgb;\n"
        "  float3 rgbW  = t.SampleLevel(s_lin, uv + float2(-1,  0) * px, 0).rgb;\n"
        "  float lM = lum(rgbM), lN = lum(rgbN), lS = lum(rgbS), lE = lum(rgbE), lW = lum(rgbW);\n"
        "  float lMin = min(lM, min(min(lN, lS), min(lE, lW)));\n"
        "  float lMax = max(lM, max(max(lN, lS), max(lE, lW)));\n"
        "  float range = lMax - lMin;\n"
        "  if (range < max(0.0312, lMax * 0.125)) return float4(rgbM, 1.0);\n"
        "  float lNW = lum(t.SampleLevel(s_lin, uv + float2(-1, -1) * px, 0).rgb);\n"
        "  float lNE = lum(t.SampleLevel(s_lin, uv + float2( 1, -1) * px, 0).rgb);\n"
        "  float lSW = lum(t.SampleLevel(s_lin, uv + float2(-1,  1) * px, 0).rgb);\n"
        "  float lSE = lum(t.SampleLevel(s_lin, uv + float2( 1,  1) * px, 0).rgb);\n"
        "  float lumaL = (lN + lS + lE + lW) * 0.25;\n"
        "  float rangeL = abs(lumaL - lM);\n"
        "  float blendL = saturate(max(0.0, (rangeL / range) - 0.25) * (1.0 / 0.75)) * 0.75;\n"
        "  float edgeH = abs(lNW - 2.0 * lN + lNE) + 2.0 * abs(lW - 2.0 * lM + lE) + abs(lSW - 2.0 * lS + lSE);\n"
        "  float edgeV = abs(lNW - 2.0 * lW + lSW) + 2.0 * abs(lN - 2.0 * lM + lS) + abs(lNE - 2.0 * lE + lSE);\n"
        "  bool horz = edgeH >= edgeV;\n"
        "  float stepLen = horz ? px.y : px.x;\n"
        "  float luma1 = horz ? lN : lW;\n"
        "  float luma2 = horz ? lS : lE;\n"
        "  float grad1 = abs(luma1 - lM), grad2 = abs(luma2 - lM);\n"
        "  bool is1Steeper = grad1 >= grad2;\n"
        "  float gradScaled = 0.25 * max(grad1, grad2);\n"
        "  float lumaLocalAvg = 0.5 * ((is1Steeper ? luma1 : luma2) + lM);\n"
        "  if (is1Steeper) stepLen = -stepLen;\n"
        "  float2 curUv = uv + (horz ? float2(0.0, stepLen * 0.5) : float2(stepLen * 0.5, 0.0));\n"
        "  float2 off = horz ? float2(px.x, 0.0) : float2(0.0, px.y);\n"
        "  float2 uv1 = curUv - off, uv2 = curUv + off;\n"
        "  float end1 = lum(t.SampleLevel(s_lin, uv1, 0).rgb) - lumaLocalAvg;\n"
        "  float end2 = lum(t.SampleLevel(s_lin, uv2, 0).rgb) - lumaLocalAvg;\n"
        "  bool r1 = abs(end1) >= gradScaled, r2 = abs(end2) >= gradScaled;\n"
        "  [unroll] for (int it = 0; it < 8; it++) {\n"
        "    float mul = (it < 4) ? 1.0 : 2.0;\n"
        "    if (!r1) { uv1 -= off * mul; end1 = lum(t.SampleLevel(s_lin, uv1, 0).rgb) - lumaLocalAvg; r1 = abs(end1) >= gradScaled; }\n"
        "    if (!r2) { uv2 += off * mul; end2 = lum(t.SampleLevel(s_lin, uv2, 0).rgb) - lumaLocalAvg; r2 = abs(end2) >= gradScaled; }\n"
        "  }\n"
        "  float dst1 = horz ? (uv.x - uv1.x) : (uv.y - uv1.y);\n"
        "  float dst2 = horz ? (uv2.x - uv.x) : (uv2.y - uv.y);\n"
        "  float dstMin = min(dst1, dst2);\n"
        "  float spanLen = max(dst1 + dst2, 1e-5);\n"
        "  bool goodSpan = (((dst1 < dst2) ? end1 : end2) < 0.0) != ((lM - lumaLocalAvg) < 0.0);\n"
        "  float edgeBlend = goodSpan ? max(0.0, 0.5 - dstMin / spanLen) : 0.0;\n"
        "  float finalBlend = max(edgeBlend, blendL);\n"
        "  float2 finalUv = uv + (horz ? float2(0.0, finalBlend * stepLen) : float2(finalBlend * stepLen, 0.0));\n"
        "  return float4(t.SampleLevel(s_lin, finalUv, 0).rgb, 1.0);\n"
        "}\n"
        "float4 fs_cas(VOut pin) : SV_Target {\n"
        "  uint tw, th; t.GetDimensions(tw, th);\n"
        "  float2 sz = float2(tw, th);\n"
        "  int2 p = int2(pin.uv * sz), mxp = int2(sz) - 1;\n"
        "  float3 e = t.Load(int3(clamp(p, int2(0,0), mxp), 0)).rgb;\n"
        "  float3 b = t.Load(int3(clamp(p + int2(0,-1), int2(0,0), mxp), 0)).rgb;\n"
        "  float3 d = t.Load(int3(clamp(p + int2(-1,0), int2(0,0), mxp), 0)).rgb;\n"
        "  float3 f = t.Load(int3(clamp(p + int2(1, 0), int2(0,0), mxp), 0)).rgb;\n"
        "  float3 h = t.Load(int3(clamp(p + int2(0, 1), int2(0,0), mxp), 0)).rgb;\n"
        "  float3 mn = min(min(min(d, e), min(f, b)), h), mx = max(max(max(d, e), max(f, b)), h);\n"
        "  float3 amp = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1e-4)));\n"
        "  float3 w = amp * (-1.0 / lerp(8.0, 5.0, p0.x));\n"
        "  float3 rcpW = 1.0 / (1.0 + 4.0 * w);\n"
        "  return float4(saturate(((b + d + f + h) * w + e) * rcpW), 1.0);\n"
        "}\n"
        "static float3 apply_contrast(float3 c, float amt) {\n"
        "  float3 sc = c * c * (3.0 - 2.0 * c);\n"
        "  return lerp(c, sc, amt);\n"
        "}\n"
        "static float3 apply_vibrance(float3 c, float vib) {\n"
        "  float l = lum(c);\n"
        "  float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b));\n"
        "  float sat = mx - mn;\n"
        "  return saturate(lerp(float3(l, l, l), c, 1.0 + vib * (1.0 - sat)));\n"
        "}\n"
        "static float3 aces_filmic(float3 x) {\n"
        "  return saturate((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14));\n"
        "}\n"
        "float4 fs_grade(VOut pin) : SV_Target {\n"
        "  uint tw, th; t.GetDimensions(tw, th);\n"
        "  float2 px = 1.0 / float2(tw, th);\n"
        "  float3 col = t.SampleLevel(s_lin, pin.uv, 0).rgb;\n"
        "  if (p1.x > 0.5) {\n"
        "    float3 d0 = t.SampleLevel(s_lin, pin.uv + float2(-2.0, -1.0) * px, 0).rgb;\n"
        "    float3 d1 = t.SampleLevel(s_lin, pin.uv + float2( 2.0,  1.0) * px, 0).rgb;\n"
        "    float3 d2 = t.SampleLevel(s_lin, pin.uv + float2( 1.0, -2.0) * px, 0).rgb;\n"
        "    float3 d3 = t.SampleLevel(s_lin, pin.uv + float2(-1.0,  2.0) * px, 0).rgb;\n"
        "    float3 avg = (d0 + d1 + d2 + d3) * 0.25;\n"
        "    float3 md = max(max(abs(d0 - col), abs(d1 - col)), max(abs(d2 - col), abs(d3 - col)));\n"
        "    float maxd = max(md.r, max(md.g, md.b));\n"
        "    float w = saturate(1.0 - maxd / 0.024);\n"
        "    w *= w;\n"
        "    col = lerp(col, avg, w * 0.75);\n"
        "    float ign = frac(52.9829189 * frac(dot(pin.pos.xy, float2(0.06711056, 0.00583715))));\n"
        "    col = saturate(col + (ign - 0.5) * (1.2 / 255.0) * (0.25 + 0.75 * w));\n"
        "  }\n"
        "  if (abs(p0.z - 1.0) > 0.005)\n"
        "    col = pow(max(col, 1e-5), 1.0 / clamp(p0.z, 0.5, 2.0));\n"
        "  int prof = (int)(p0.w + 0.5);\n"
        "  if (prof == 1) {\n"
        "    col = apply_contrast(col, 0.16);\n"
        "    col = apply_vibrance(col, 0.10);\n"
        "  } else if (prof == 2) {\n"
        "    float3 lin = pow(max(col, 1e-5), 2.2);\n"
        "    float3 film = pow(aces_filmic(lin * 1.15), 1.0 / 2.2);\n"
        "    col = lerp(col, film * float3(1.03, 1.00, 0.96), 0.65);\n"
        "  } else if (prof == 3) {\n"
        "    col = apply_contrast(col, 0.28);\n"
        "    col = apply_vibrance(col, 0.28);\n"
        "  }\n"
        "  if (p0.y > 0.001)\n"
        "    col = apply_vibrance(col, p0.y * 0.75);\n"
        "  if (p1.y > 0.5) {\n"
        "    float2 d = pin.uv - 0.5;\n"
        "    col *= saturate(1.0 - dot(d, d) * 0.55);\n"
        "  }\n"
        "  return float4(saturate(col), 1.0);\n"
        "}\n"
        "float4 fs_present(VOut pin) : SV_Target {\n"
        "  if (p1.z < 0.5) return float4(t.Sample(s_lin, pin.uv).rgb, 1.0);\n"
        "  uint tw, th; t.GetDimensions(tw, th);\n"
        "  float2 texSize = float2(tw, th);\n"
        "  float2 samplePos = pin.uv * texSize;\n"
        "  float2 tc1 = floor(samplePos - 0.5) + 0.5;\n"
        "  float2 f = samplePos - tc1;\n"
        "  float2 f2 = f * f, f3 = f2 * f;\n"
        "  float2 w0 = f2 - 0.5 * (f3 + f);\n"
        "  float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;\n"
        "  float2 w3 = 0.5 * (f3 - f2);\n"
        "  float2 w2 = 1.0 - w0 - w1 - w3;\n"
        "  float2 w12 = w1 + w2;\n"
        "  float2 o12 = w2 / max(w12, 1e-5);\n"
        "  float2 tc0  = (tc1 - 1.0) / texSize;\n"
        "  float2 tc3  = (tc1 + 2.0) / texSize;\n"
        "  float2 tc12 = (tc1 + o12) / texSize;\n"
        "  float3 r = 0.0;\n"
        "  r += t.SampleLevel(s_lin, float2(tc12.x, tc0.y ), 0).rgb * (w12.x * w0.y);\n"
        "  r += t.SampleLevel(s_lin, float2(tc0.x,  tc12.y), 0).rgb * (w0.x  * w12.y);\n"
        "  r += t.SampleLevel(s_lin, float2(tc12.x, tc12.y), 0).rgb * (w12.x * w12.y);\n"
        "  r += t.SampleLevel(s_lin, float2(tc3.x,  tc12.y), 0).rgb * (w3.x  * w12.y);\n"
        "  r += t.SampleLevel(s_lin, float2(tc12.x, tc3.y ), 0).rgb * (w12.x * w3.y);\n"
        "  float totalW = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;\n"
        "  return float4(saturate(r / max(totalW, 1e-5)), 1.0);\n"
        "}\n";

    ID3DBlob *b = NULL;
    if (!compile_disp_hlsl(disp_hlsl, "vs", "vs_5_0", &b)) exit(1);
    ID3D11Device_CreateVertexShader(p_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &p_vs);
    ID3D10Blob_Release(b);
    if (!compile_disp_hlsl(disp_hlsl, "fs_copy", "ps_5_0", &b)) exit(1);
    ID3D11Device_CreatePixelShader(p_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &p_ps_copy);
    ID3D10Blob_Release(b);
    if (!compile_disp_hlsl(disp_hlsl, "fs_fxaa", "ps_5_0", &b)) exit(1);
    ID3D11Device_CreatePixelShader(p_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &p_ps_fxaa);
    ID3D10Blob_Release(b);
    if (!compile_disp_hlsl(disp_hlsl, "fs_cas", "ps_5_0", &b)) exit(1);
    ID3D11Device_CreatePixelShader(p_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &p_ps_cas);
    ID3D10Blob_Release(b);
    if (!compile_disp_hlsl(disp_hlsl, "fs_grade", "ps_5_0", &b)) exit(1);
    ID3D11Device_CreatePixelShader(p_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &p_ps_grade);
    ID3D10Blob_Release(b);
    if (!compile_disp_hlsl(disp_hlsl, "fs_present", "ps_5_0", &b)) exit(1);
    ID3D11Device_CreatePixelShader(p_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &p_ps_present);
    ID3D10Blob_Release(b);

    {
        D3D11_SAMPLER_DESC sd; memset(&sd, 0, sizeof sd);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ID3D11Device_CreateSamplerState(p_dev, &sd, &p_smp_lin);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        ID3D11Device_CreateSamplerState(p_dev, &sd, &p_smp_near);
    }
    {
        D3D11_BLEND_DESC bd; memset(&bd, 0, sizeof bd);
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ID3D11Device_CreateBlendState(p_dev, &bd, &p_bs_opaque);
    }
    {
        D3D11_DEPTH_STENCIL_DESC dd; memset(&dd, 0, sizeof dd);
        ID3D11Device_CreateDepthStencilState(p_dev, &dd, &p_dss_off);
    }
    {
        D3D11_RASTERIZER_DESC rd; memset(&rd, 0, sizeof rd);
        rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
        ID3D11Device_CreateRasterizerState(p_dev, &rd, &p_rs_none);
    }
    {
        D3D11_BUFFER_DESC bd; memset(&bd, 0, sizeof bd);
        bd.ByteWidth = 32; bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Device_CreateBuffer(p_dev, &bd, NULL, &p_cb_post);
    }
    gpu_d3d11_unlock();
}

void display_main_loop(void (*start_guest)(void)) {
    SetProcessDPIAware();
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_TAB_CLASSES | ICC_BAR_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    stw_pad_start();
    int had_launcher = launcher_wanted();
    if (had_launcher) run_launcher_win32();

    StwSettings cfg = stw_settings_get();
    hud_on = cfg.hud;
    if ((!getenv("STW_RES") && !getenv("STW_SCALE")) || had_launcher) {
        char sc[8];
        snprintf(sc, sizeof sc, "%d", cfg.scale);
        stw_setenv("STW_RES", sc, 1);
        stw_unsetenv("STW_SCALE");
    }

    int wide = cfg.widescreen || (getenv("STW_WIDE") && atoi(getenv("STW_WIDE")));
    int cw = wide ? 1280 : 960, ch = 720;
    if (getenv("STW_WINSIZE")) sscanf(getenv("STW_WINSIZE"), "%dx%d", &cw, &ch);

    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = game_wnd_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    set_app_icons(&wc);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "StwGameWnd";
    RegisterClassExA(&wc);

    RECT wr = { 0, 0, cw, ch };
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    int wx = (sw - (wr.right - wr.left)) / 2, wy = (sh - (wr.bottom - wr.top)) / 2;

    g_hwnd = CreateWindowExA(0, "StwGameWnd", "Spartan: Total Warrior (native recomp)", WS_OVERLAPPEDWINDOW,
                             wx, wy, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, wc.hInstance, NULL);

    RAWINPUTDEVICE rid = { 0x01, 0x02, 0, g_hwnd };
    RegisterRawInputDevices(&rid, 1, sizeof rid);

    setup_d3d11_presenter(g_hwnd, (uint32_t)cw, (uint32_t)ch);

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
    SetForegroundWindow(g_hwnd);
    if (cfg.fullscreen) set_fullscreen(1);
    SetTimer(g_hwnd, 1, 500, NULL);

    start_guest();

    double quit_after = getenv("STW_QUITAFTER") ? atof(getenv("STW_QUITAFTER")) : 0.0;
    uint64_t t0 = game_now_ms();

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
        if (quit_after > 0 && (double)(game_now_ms() - t0) >= quit_after * 1000.0) quit_now();
    }
    quit_now();
}

/* ---- Frame presentation (called from the vblank thread) ---- */
static void load_quality(void) {
    static int done;
    if (done) return;
    done = 1;
    StwSettings qs = stw_settings_get();
    q_aa = getenv("STW_AA") ? atoi(getenv("STW_AA")) : qs.aa;
    if (q_aa < 0) q_aa = 0;
    if (q_aa > 6) q_aa = 6;
    q_fxaa = (q_aa == 1 || q_aa == 5 || q_aa == 6);
    q_sharpen = getenv("STW_SHARPEN") ? atoi(getenv("STW_SHARPEN")) : qs.sharpen;
    if (q_sharpen < 0) q_sharpen = 0;
    if (q_sharpen > 100) q_sharpen = 100;
    q_profile = getenv("STW_PROFILE") ? atoi(getenv("STW_PROFILE")) : qs.color_profile;
    if (q_profile < 0) q_profile = 0;
    if (q_profile > 3) q_profile = 3;
    q_vibrance = qs.vibrance;
    q_gamma    = qs.gamma ? qs.gamma : 100;
    q_deband   = qs.deband;
    q_vignette = qs.vignette;
    q_bicubic  = qs.bicubic;
    q_vsync    = getenv("STW_VSYNC") ? (atoi(getenv("STW_VSYNC")) != 0) : qs.vsync;
}

static void ensure_filt_slot(int slot, uint32_t w, uint32_t h) {
    if (filt_tex[slot] && filt_w[slot] == w && filt_h[slot] == h) return;
    if (filt_rtv[slot]) { ID3D11RenderTargetView_Release(filt_rtv[slot]); filt_rtv[slot] = NULL; }
    if (filt_srv[slot]) { ID3D11ShaderResourceView_Release(filt_srv[slot]); filt_srv[slot] = NULL; }
    if (filt_tex[slot]) { ID3D11Texture2D_Release(filt_tex[slot]); filt_tex[slot] = NULL; }
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(p_dev, &td, NULL, &filt_tex[slot]))) {
        ID3D11Device_CreateRenderTargetView(p_dev, (ID3D11Resource *)filt_tex[slot], NULL, &filt_rtv[slot]);
        ID3D11Device_CreateShaderResourceView(p_dev, (ID3D11Resource *)filt_tex[slot], NULL, &filt_srv[slot]);
        filt_w[slot] = w; filt_h[slot] = h;
    }
}

static void upload_post_cb(float bicubic_on) {
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ID3D11DeviceContext_Map(p_ctx, (ID3D11Resource *)p_cb_post, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        float cb[8] = {
            q_sharpen / 100.f,
            q_vibrance / 100.f,
            q_gamma / 100.f,
            (float)q_profile,
            q_deband ? 1.f : 0.f,
            q_vignette ? 1.f : 0.f,
            bicubic_on,
            0.f
        };
        memcpy(ms.pData, cb, 32);
        ID3D11DeviceContext_Unmap(p_ctx, (ID3D11Resource *)p_cb_post, 0);
    }
}

/* Trace a short hemisphere of rays through the depth of the visible scene.
 * Positions are in units of the center pixel's view distance. The original
 * game uses perspective depth with a far clear of 1. Approximate its FOV
 * since the guest vertex programs don't expose a common projection matrix. */
static ID3D11PixelShader *screen_trace_shader(void) {
    static int tried;
    static ID3D11PixelShader *shader;
    if (tried) return shader;
    tried = 1;
    static const char *src =
        "Texture2D<float4> colorTex : register(t0);\n"
        "Texture2D<float> depthTex : register(t1);\n"
        "SamplerState linearClamp : register(s0);\n"
        "float zAt(int2 p) { return rcp(max(1.001 - depthTex.Load(int3(p,0)), 0.001)); }\n"
        "float3 tangentAt(int2 p, int2 stepDir, float z, float2 xy, float2 delta) {\n"
        "  float a = zAt(p + stepDir) / z, b = zAt(p - stepDir) / z;\n"
        "  float3 center = float3(xy,1);\n"
        "  return abs(a-1) < abs(b-1) ? float3(xy+delta,1)*a-center : center-float3(xy-delta,1)*b;\n"
        "}\n"
        "float4 fs_trace(float4 pos: SV_Position, float2 uv: TEXCOORD0): SV_Target {\n"
        "  int2 p = int2(pos.xy); uint w,h; depthTex.GetDimensions(w,h);\n"
        "  float2 size = float2(w,h); float3 base = colorTex.Load(int3(p,0)).rgb;\n"
        "  float raw = depthTex.Load(int3(p,0));\n"
        "  if(raw <= 0.0001 || raw >= 0.99999 || any(pos.xy < 1) || any(pos.xy > size-1)) return float4(base,1);\n"
        "  float2 view = float2(1.6,1.2), xy = (uv-0.5)*view;\n"
        "  float z = zAt(p);\n"
        "  float3 dx = tangentAt(p,int2(1,0),z,xy,float2(view.x/w,0));\n"
        "  float3 dy = tangentAt(p,int2(0,1),z,xy,float2(0,view.y/h));\n"
        "  float3 n = normalize(cross(dy,dx));\n"
        "  float3 axis = normalize(cross(n,abs(n.x)<0.9 ? float3(1,0,0) : float3(0,1,0)));\n"
        "  float3 side = cross(n,axis);\n"
        "  float3 origin = float3(xy,1)+n*0.0015;\n"
        "  float occ = 0; float3 bounce = 0;\n"
        "  [loop] for(int i=0;i<8;i++) {\n"
        "    float angle = i*2.39996323, cosTheta = sqrt((i+0.5)/8.0);\n"
        "    float3 dir = cosTheta*n+sqrt(1-cosTheta*cosTheta)*(cos(angle)*axis+sin(angle)*side);\n"
        "    float previous = -1;\n"
        "    [loop] for(int j=1;j<=8;j++) {\n"
        "      float travel = 0.002*j*(j+1);\n"
        "      float3 ray = origin + dir*travel;\n"
        "      float2 q = ray.xy/(ray.z*view)+0.5;\n"
        "      if(any(q<=0) || any(q>=1)) break;\n"
        "      float dz = ray.z-zAt(int2(q*size))/z;\n"
        "      float thickness = 0.006+travel*0.28;\n"
        "      if(previous<0 && dz>=0 && dz<thickness) {\n"
        "        float weight = (1-smoothstep(0.03,0.15,travel))*(1-smoothstep(thickness*0.5,thickness,dz));\n"
        "        float3 hit = colorTex.SampleLevel(linearClamp,q,0).rgb;\n"
        "        occ += weight; bounce += weight*hit*hit; break;\n"
        "      }\n"
        "      previous = dz;\n"
        "    }\n"
        "  }\n"
        "  float3 lit = base*(1-0.48*occ/8.0) + (0.25+base)*bounce*(0.6/8.0);\n"
        "  return float4(saturate(lit),1);\n"
        "}\n";
    ID3DBlob *b = NULL;
    if (!compile_disp_hlsl(src, "fs_trace", "ps_5_0", &b)) return NULL;
    ID3D11Device_CreatePixelShader(p_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &shader);
    ID3D10Blob_Release(b);
    if (!shader) fprintf(stderr, "stw: could not create screen-space tracing shader\n");
    return shader;
}

static void run_filter_pass(ID3D11PixelShader *ps, ID3D11ShaderResourceView *src, ID3D11RenderTargetView *dst,
                            uint32_t w, uint32_t h) {
    ID3D11ShaderResourceView *null_srv = NULL;
    ID3D11DeviceContext_PSSetShaderResources(p_ctx, 0, 1, &null_srv);
    ID3D11DeviceContext_OMSetRenderTargets(p_ctx, 1, &dst, NULL);
    D3D11_VIEWPORT vp = { 0.f, 0.f, (float)w, (float)h, 0.f, 1.f };
    ID3D11DeviceContext_RSSetViewports(p_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(p_ctx, p_rs_none);
    ID3D11DeviceContext_OMSetBlendState(p_ctx, p_bs_opaque, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(p_ctx, p_dss_off, 0);
    ID3D11DeviceContext_IASetInputLayout(p_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(p_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(p_ctx, p_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(p_ctx, ps, NULL, 0);
    upload_post_cb(0.f);
    ID3D11DeviceContext_PSSetConstantBuffers(p_ctx, 0, 1, &p_cb_post);
    ID3D11SamplerState *smps[2] = { p_smp_lin, p_smp_near };
    ID3D11DeviceContext_PSSetSamplers(p_ctx, 0, 2, smps);
    ID3D11DeviceContext_PSSetShaderResources(p_ctx, 0, 1, &src);
    ID3D11DeviceContext_Draw(p_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(p_ctx, 0, 1, &null_srv);
}

static void draw_srv_locked(ID3D11ShaderResourceView *srv, uint32_t src_w, uint32_t src_h, int filters) {
    if (!p_swap || !srv) return;
    load_quality();

    if (InterlockedExchange(&pending_resize, 0)) {
        uint32_t nw = pend_w, nh = pend_h;
        if (nw > 0 && nh > 0 && (nw != bb_w || nh != bb_h)) {
            ID3D11DeviceContext_OMSetRenderTargets(p_ctx, 0, NULL, NULL);
            if (p_bb_rtv) { ID3D11RenderTargetView_Release(p_bb_rtv); p_bb_rtv = NULL; }
            IDXGISwapChain_ResizeBuffers(p_swap, 0, nw, nh, DXGI_FORMAT_UNKNOWN, 0);
            create_bb_rtv();
        }
    }
    if (!p_bb_rtv || !bb_w || !bb_h) return;

    int apply_fx = filters && q_filters_on && src_w > 0 && src_h > 0;
    ID3D11ShaderResourceView *depth = gpu_scene_depth(srv, apply_fx && stw_settings_get().raytrace);
    if (apply_fx) {
        int ping = 0;
        if (depth) {
            ID3D11PixelShader *trace = screen_trace_shader();
            ensure_filt_slot(ping, src_w, src_h);
            if (trace && filt_rtv[ping] && filt_srv[ping]) {
                ID3D11ShaderResourceView *empty = NULL;
                ID3D11DeviceContext_OMSetRenderTargets(p_ctx, 0, NULL, NULL);
                ID3D11DeviceContext_PSSetShaderResources(p_ctx, 1, 1, &depth);
                run_filter_pass(trace, srv, filt_rtv[ping], src_w, src_h);
                ID3D11DeviceContext_PSSetShaderResources(p_ctx, 1, 1, &empty);
                srv = filt_srv[ping];
                ping ^= 1;
            }
        }
        if (q_fxaa) {
            ensure_filt_slot(ping, src_w, src_h);
            if (filt_rtv[ping]) { run_filter_pass(p_ps_fxaa, srv, filt_rtv[ping], src_w, src_h); srv = filt_srv[ping]; ping ^= 1; }
        }
        if (q_sharpen > 0) {
            ensure_filt_slot(ping, src_w, src_h);
            if (filt_rtv[ping]) { run_filter_pass(p_ps_cas, srv, filt_rtv[ping], src_w, src_h); srv = filt_srv[ping]; ping ^= 1; }
        }
        if (q_profile > 0 || q_vibrance > 0 || q_gamma != 100 || q_deband || q_vignette) {
            ensure_filt_slot(ping, src_w, src_h);
            if (filt_rtv[ping]) { run_filter_pass(p_ps_grade, srv, filt_rtv[ping], src_w, src_h); srv = filt_srv[ping]; ping ^= 1; }
        }
    }

    ID3D11ShaderResourceView *null_srv = NULL;
    ID3D11DeviceContext_PSSetShaderResources(p_ctx, 0, 1, &null_srv);
    float black[4] = { 0.f, 0.f, 0.f, 1.f };
    ID3D11DeviceContext_ClearRenderTargetView(p_ctx, p_bb_rtv, black);
    ID3D11DeviceContext_OMSetRenderTargets(p_ctx, 1, &p_bb_rtv, NULL);

    double dw = (double)bb_w, dh = (double)bb_h, a = present_aspect, vw = dw, vh = dh;
    if (dw / dh > a) vw = dh * a; else vh = dw / a;
    D3D11_VIEWPORT vp = { (float)floor((dw - vw) / 2.0), (float)floor((dh - vh) / 2.0), (float)vw, (float)vh, 0.f, 1.f };
    ID3D11DeviceContext_RSSetViewports(p_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(p_ctx, p_rs_none);
    ID3D11DeviceContext_OMSetBlendState(p_ctx, p_bs_opaque, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(p_ctx, p_dss_off, 0);
    ID3D11DeviceContext_IASetInputLayout(p_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(p_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(p_ctx, p_vs, NULL, 0);
    int use_bicubic = (apply_fx && q_bicubic && (src_w != (uint32_t)vw || src_h != (uint32_t)vh));
    upload_post_cb(use_bicubic ? 1.f : 0.f);
    ID3D11DeviceContext_PSSetShader(p_ctx, p_ps_present, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(p_ctx, 0, 1, &p_cb_post);
    ID3D11DeviceContext_PSSetSamplers(p_ctx, 0, 1, &p_smp_lin);
    ID3D11DeviceContext_PSSetShaderResources(p_ctx, 0, 1, &srv);
    ID3D11DeviceContext_Draw(p_ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(p_ctx, 0, 1, &null_srv);

    IDXGISwapChain_Present(p_swap, q_vsync ? 1 : 0, 0);
    __atomic_add_fetch(&hud_frames, 1, __ATOMIC_RELAXED);
}

void display_set_aspect(double a) { present_aspect = a; }

void display_present(uint32_t fb, uint32_t pitch, uint32_t width, uint32_t height, uint32_t format) {
    (void)format;
    display_present_ptr(G + fb, pitch, width, height);
}

void display_present_tex(void *gpu_srv, uint32_t width, uint32_t height) {
    if (!p_swap || !gpu_srv) return;
    gpu_d3d11_lock();
    draw_srv_locked((ID3D11ShaderResourceView *)gpu_srv, width, height, 1);
    gpu_d3d11_unlock();
}

void display_present_ptr(const void *px, uint32_t pitch, uint32_t width, uint32_t height) {
    if (!p_swap || !px || !width || !height) return;
    gpu_d3d11_lock();
    if (!ptr_tex || ptr_w != width || ptr_h != height) {
        if (ptr_srv) { ID3D11ShaderResourceView_Release(ptr_srv); ptr_srv = NULL; }
        if (ptr_tex) { ID3D11Texture2D_Release(ptr_tex); ptr_tex = NULL; }
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = width; td.Height = height; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(ID3D11Device_CreateTexture2D(p_dev, &td, NULL, &ptr_tex))) {
            ID3D11Device_CreateShaderResourceView(p_dev, (ID3D11Resource *)ptr_tex, NULL, &ptr_srv);
            ptr_w = width; ptr_h = height;
        }
    }
    if (ptr_tex && ptr_srv) {
        ID3D11DeviceContext_UpdateSubresource(p_ctx, (ID3D11Resource *)ptr_tex, 0, NULL, px, pitch, 0);
        draw_srv_locked(ptr_srv, width, height, 0);
    }
    gpu_d3d11_unlock();
}
