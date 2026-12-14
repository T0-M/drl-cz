/* SPDX-License-Identifier: MIT
 *
 * drl-cz: an unofficial front end for DRL (the open-source roguelike by
 * ChaosForge) on the M5Stack CardputerZero.
 *
 * Runs DRL's console version in an 80x25 terminal drawn directly on the
 * 320x170 framebuffer. DRL is a separate program (GPL-2.0) that this one
 * starts in a pseudo-terminal.
 *
 *   Fit    the whole 80x25 screen, 4x6 glyphs in 6-7 px rows
 *   Medium map at 5x8 (64x17 squares) around the player
 *   Large  map at 6x10 (53x13)
 *   XL     map at 8x13 (40x10)
 * with the two message lines above the map and the status lines below.
 * Full-screen menus and text are shown on their own in the zoom font.
 */
#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vterm.h>

#include "fb.h"
#include "fonts.h"
#include "input.h"

#ifndef CZ_VERSION
#define CZ_VERSION "dev"
#endif

#define TERM_COLS 80
#define TERM_ROWS 25
#ifndef DRL_LIB
#define DRL_LIB "/usr/lib/drl-cz"
#endif
#ifndef DRL_SHARE
#define DRL_SHARE "/usr/share/drl-cz"
#endif
#define ESC_HOLD_MS 1200
#define TAB_HOLD_MS 450

/* ---------- colours ---------- */
#define C_BG      0x000000
#define C_FG      0xc8c8c8
#define C_ACCENT  0xffb000
#define C_DIM     0x707070
#define C_PANEL   0x1c1c24
#define C_SEL     0x3a2a00

static const uint32_t palette16[16] = {
    0x000000, 0xcc3333, 0x33bb33, 0xc8a000, 0x3b6eff, 0xbb44cc, 0x22b5c8, 0xc8c8c8,
    0x666666, 0xff6655, 0x66ff66, 0xffee55, 0x77aaff, 0xff77ff, 0x66ffff, 0xffffff,
};

/* ---------- state ---------- */
typedef enum { V_FIT, V_MEDIUM, V_LARGE, V_XL, V_COUNT } view_t;
typedef enum { S_MENU, S_HELP, S_TERM, S_OVERLAY } screen_t;

static fb_t g_fb;
static input_t g_in;
static int g_headless;
static volatile sig_atomic_t g_quit;

static VTerm *g_vt;
static VTermScreen *g_vs;
static int g_pty = -1;
static pid_t g_child = -1;
static VTermPos g_cursor;
static int g_cursor_visible = 1;
static int g_dirty = 1;
static view_t g_view = V_FIT;
static int g_vx, g_vy;                 /* top-left of the zoomed map window */
static screen_t g_screen = S_MENU;
static int g_menu_sel;
static int g_overlay_sel;
static char g_toast[64];
static long g_toast_until;
static long g_esc_down_at = -1;
static long g_tab_down_at = -1;        /* plain Tab held: zoom after TAB_HOLD_MS */
static int g_tab_hold_fired;
static int g_esc_hold_fired;
static int g_esc_in_term;              /* Esc went down while playing */
static char g_status_msg[96];
static char g_userdir[512];            /* the per-user DRL folder */
static int g_ended;                    /* session over, waiting for a key */

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void toast(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_toast, sizeof g_toast, fmt, ap);
    va_end(ap);
    g_toast_until = now_ms() + 1400;
    g_dirty = 1;
}

/* ---------- drawing ---------- */
static const glyph_t *find_glyph(const font_t *f, uint32_t cp)
{
    int lo = 0, hi = f->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->glyphs[mid].cp == cp) return &f->glyphs[mid];
        if (f->glyphs[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

/* Box drawing is drawn to the full cell so lines join across line spacing.
 * Returns arms as bits: 1 left, 2 right, 4 up, 8 down; 0 if not a box char. */
static int box_arms(uint32_t cp)
{
    switch (cp) {
    case 0x2500: case 0x2501: case 0x2550: return 1 | 2;
    case 0x2502: case 0x2503: case 0x2551: return 4 | 8;
    case 0x250C: case 0x250F: case 0x2554: case 0x256D: return 2 | 8;
    case 0x2510: case 0x2513: case 0x2557: case 0x256E: return 1 | 8;
    case 0x2514: case 0x2517: case 0x255A: case 0x2570: return 2 | 4;
    case 0x2518: case 0x251B: case 0x255D: case 0x256F: return 1 | 4;
    case 0x251C: case 0x2523: case 0x2560: return 2 | 4 | 8;
    case 0x2524: case 0x252B: case 0x2563: return 1 | 4 | 8;
    case 0x252C: case 0x2533: case 0x2566: return 1 | 2 | 8;
    case 0x2534: case 0x253B: case 0x2569: return 1 | 2 | 4;
    case 0x253C: case 0x254B: case 0x256C: return 1 | 2 | 4 | 8;
    }
    return 0;
}

static int draw_special(int x, int y, int cw, int chh, uint32_t cp, uint32_t fg)
{
    int arms = box_arms(cp);
    int cx = x + (cw - 1) / 2, cy = y + (chh - 1) / 2;
    if (arms) {
        if (arms & 1) fb_rect(&g_fb, x, cy, cx - x + 1, 1, fg);
        if (arms & 2) fb_rect(&g_fb, cx, cy, x + cw - cx, 1, fg);
        if (arms & 4) fb_rect(&g_fb, cx, y, 1, cy - y + 1, fg);
        if (arms & 8) fb_rect(&g_fb, cx, cy, 1, y + chh - cy, fg);
        return 1;
    }
    if (cp == 0x2588) { fb_rect(&g_fb, x, y, cw, chh, fg); return 1; }
    if (cp >= 0x2591 && cp <= 0x2593) {
        for (int yy = 0; yy < chh; yy++)
            for (int xx = 0; xx < cw; xx++) {
                int on = cp == 0x2592 ? ((xx + yy) & 1)
                       : cp == 0x2591 ? ((xx & 1) && !(yy & 1)) : !((xx & 1) && !(yy & 1));
                if (on && x + xx >= 0 && x + xx < SCREEN_W && y + yy >= 0 && y + yy < SCREEN_H)
                    g_fb.px[(y + yy) * SCREEN_W + x + xx] = fg;
            }
        return 1;
    }
    return 0;
}

/* Draw one cell of size cw x ch; the glyph sits at the top-left. */
static void draw_cell(const font_t *f, int x, int y, int cw, int chh, uint32_t cp,
                      uint32_t fg, uint32_t bg, int underline)
{
    fb_rect(&g_fb, x, y, cw, chh, bg);
    if (cp > ' ' && !draw_special(x, y, cw, chh, cp, fg)) {
        const glyph_t *g = find_glyph(f, cp);
        if (!g) g = find_glyph(f, '?');
        if (g) {
            for (int r = 0; r < f->h && r < chh; r++) {
                uint8_t bits = g->rows[r];
                if (!bits) continue;
                int py = y + r;
                if (py < 0 || py >= SCREEN_H) continue;
                for (int c = 0; c < f->w; c++)
                    if (bits & (0x80 >> c)) {
                        int px = x + c;
                        if (px >= 0 && px < SCREEN_W) g_fb.px[py * SCREEN_W + px] = fg;
                    }
            }
        }
    }
    if (underline) fb_rect(&g_fb, x, y + chh - 1, cw, 1, fg);
}

static int draw_text(const font_t *f, int x, int y, const char *s, uint32_t fg, uint32_t bg)
{
    for (; *s; s++, x += f->w) draw_cell(f, x, y, f->w, f->h, (unsigned char)*s, fg, bg, 0);
    return x;
}

static void draw_text_center(const font_t *f, int y, const char *s, uint32_t fg, uint32_t bg)
{
    int w = (int)strlen(s) * f->w;
    draw_text(f, (SCREEN_W - w) / 2, y, s, fg, bg);
}

/* ---------- terminal ---------- */
static uint32_t vcolor_rgb(VTermColor c, int fg)
{
    if (fg ? VTERM_COLOR_IS_DEFAULT_FG(&c) : VTERM_COLOR_IS_DEFAULT_BG(&c))
        return fg ? C_FG : C_BG;
    if (VTERM_COLOR_IS_INDEXED(&c) && c.indexed.idx < 16) return palette16[c.indexed.idx];
    vterm_screen_convert_color_to_rgb(g_vs, &c);
    return ((uint32_t)c.rgb.red << 16) | ((uint32_t)c.rgb.green << 8) | c.rgb.blue;
}

static int cb_damage(VTermRect r, void *u) { (void)r; (void)u; g_dirty = 1; return 1; }
static int cb_movecursor(VTermPos pos, VTermPos old, int visible, void *u)
{
    (void)old; (void)u;
    g_cursor = pos;
    g_cursor_visible = visible;
    g_dirty = 1;
    return 1;
}
static int cb_settermprop(VTermProp p, VTermValue *v, void *u)
{
    (void)u;
    if (p == VTERM_PROP_CURSORVISIBLE) { g_cursor_visible = v->boolean; g_dirty = 1; }
    return 1;
}
static int cb_bell(void *u) { (void)u; return 1; }

static VTermScreenCallbacks screen_cbs = {
    .damage = cb_damage,
    .movecursor = cb_movecursor,
    .settermprop = cb_settermprop,
    .bell = cb_bell,
};

static void vt_output(const char *s, size_t len, void *u)
{
    (void)u;
    while (len > 0 && g_pty >= 0) {
        ssize_t w = write(g_pty, s, len);
        if (w < 0) { if (errno == EINTR || errno == EAGAIN) continue; break; }
        s += w; len -= (size_t)w;
    }
}

static void term_init(void)
{
    g_vt = vterm_new(TERM_ROWS, TERM_COLS);
    vterm_set_utf8(g_vt, 1);
    vterm_output_set_callback(g_vt, vt_output, NULL);
    g_vs = vterm_obtain_screen(g_vt);
    vterm_screen_set_callbacks(g_vs, &screen_cbs, NULL);
    VTermState *st = vterm_obtain_state(g_vt);
    vterm_state_set_bold_highbright(st, 1);
    for (int i = 0; i < 16; i++) {
        VTermColor c;
        vterm_color_rgb(&c, (palette16[i] >> 16) & 0xff, (palette16[i] >> 8) & 0xff, palette16[i] & 0xff);
        vterm_state_set_palette_color(st, i, &c);
    }
    vterm_screen_reset(g_vs, 1);
}

static void term_reset(void)
{
    vterm_screen_reset(g_vs, 1);
    g_cursor.row = g_cursor.col = 0;
    g_cursor_visible = 1;
    g_vx = g_vy = 0;
}

static void term_send(const char *s, size_t n) { vt_output(s, n, NULL); }

static const char *home_dir(void)
{
    const char *h = getenv("HOME");
    if (h && *h) return h;
    struct passwd *pw = getpwuid(getuid());
    return pw ? pw->pw_dir : "/tmp";
}

static int start_session(char *const argv[])
{
    struct winsize ws = {.ws_row = TERM_ROWS, .ws_col = TERM_COLS,
                         .ws_xpixel = TERM_COLS * 4, .ws_ypixel = TERM_ROWS * 7};
    int master;
    term_reset();
    pid_t pid = forkpty(&master, NULL, NULL, &ws);
    if (pid < 0) {
        snprintf(g_status_msg, sizeof g_status_msg, "Could not open a terminal (%s)", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        unsetenv("COLUMNS");
        unsetenv("LINES");
        if (chdir(g_userdir[0] ? g_userdir : home_dir()) != 0) { /* not fatal */ }
        execvp(argv[0], argv);
        fprintf(stderr, "\r\ndrl-cz: cannot run %s: %s\r\n", argv[0], strerror(errno));
        sleep(3);
        _exit(127);
    }
    fcntl(master, F_SETFL, fcntl(master, F_GETFL) | O_NONBLOCK);
    fcntl(master, F_SETFD, FD_CLOEXEC);
    g_pty = master;
    g_child = pid;
    g_ended = 0;
    g_screen = S_TERM;
    g_dirty = 1;
    return 0;
}

static void end_session(int kill_child)
{
    if (g_child > 0) {
        if (kill_child) {
            kill(g_child, SIGHUP);
            for (int i = 0; i < 20; i++) {
                if (waitpid(g_child, NULL, WNOHANG) == g_child) { g_child = -1; break; }
                usleep(50000);
            }
            if (g_child > 0) { kill(g_child, SIGKILL); waitpid(g_child, NULL, 0); }
        } else {
            waitpid(g_child, NULL, 0);
        }
    }
    g_child = -1;
    if (g_pty >= 0) close(g_pty);
    g_pty = -1;
    g_screen = S_MENU;
    g_dirty = 1;
}

/* ---------- DRL install and per-user game folder ----------
 * The package puts the game in DRL_LIB (binary) and DRL_SHARE (data). DRL
 * reads and writes everything relative to its working directory, so each
 * user gets ~/.local/share/drl-cz with symlinks to the shared data, their
 * own config.lua, and DRL's saves, scores and logs. Nothing is written
 * outside the home folder (the launcher runs apps sandboxed).
 */
static const char *drl_bin(void)
{
    const char *b = getenv("CZ_DRL");            /* testing override */
    return b && *b ? b : DRL_LIB "/drl";
}

static const char *drl_share(void)
{
    const char *d = getenv("CZ_DRL_SHARE");      /* testing override */
    return d && *d ? d : DRL_SHARE;
}

static int mkdir_p(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1; *p = '/'; }
    return mkdir(tmp, 0755) != 0 && errno != EEXIST ? -1 : 0;
}

/* Point dir/name at target, replacing an old symlink but never a real file. */
static void link_into(const char *dir, const char *name, const char *target)
{
    char path[640];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISLNK(st.st_mode)) return;
        unlink(path);
    }
    if (symlink(target, path) != 0) { /* reported by DRL if it matters */ }
}

static int copy_file(const char *from, const char *to)
{
    FILE *in = fopen(from, "rb");
    if (!in) return -1;
    FILE *out = fopen(to, "wb");
    if (!out) { fclose(in); return -1; }
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
    fclose(in);
    return fclose(out);
}

static int prepare_userdir(void)
{
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg == '/') snprintf(g_userdir, sizeof g_userdir, "%s/drl-cz", xdg);
    else snprintf(g_userdir, sizeof g_userdir, "%s/.local/share/drl-cz", home_dir());
    if (mkdir_p(g_userdir) != 0) {
        snprintf(g_status_msg, sizeof g_status_msg, "Cannot create %.60s", g_userdir);
        return -1;
    }
    const char *share = drl_share();
    char src[512], dst[640];
    static const char *const shared[] = {"data", "font.dat", "manual.txt", "version.txt", "version_api.txt"};
    for (size_t i = 0; i < sizeof shared / sizeof shared[0]; i++) {
        snprintf(src, sizeof src, "%s/%s", share, shared[i]);
        link_into(g_userdir, shared[i], src);
    }
    /* modules/ stays a real folder so players can drop mod wads in it */
    snprintf(dst, sizeof dst, "%s/modules", g_userdir);
    mkdir_p(dst);
    snprintf(src, sizeof src, "%s/modules/classic.module", share);
    link_into(dst, "classic.module", src);
    snprintf(dst, sizeof dst, "%s/config.lua", g_userdir);
    if (access(dst, F_OK) != 0) {
        snprintf(src, sizeof src, "%s/config.lua", share);
        if (copy_file(src, dst) != 0) {
            snprintf(g_status_msg, sizeof g_status_msg, "DRL data missing: reinstall drl-cz");
            return -1;
        }
    }
    return 0;
}

static void launch_drl(void)
{
    const char *bin = drl_bin();
    if (access(bin, X_OK) != 0) {
        snprintf(g_status_msg, sizeof g_status_msg, "DRL not found: reinstall drl-cz");
        g_dirty = 1;
        return;
    }
    if (prepare_userdir() != 0) { g_dirty = 1; return; }
    char *argv[] = {(char *)bin, "-console", "-nosound", NULL};
    if (start_session(argv) == 0) toast("Hold Tab: zoom   hold Esc: menu");
}

/* ---------- key -> terminal bytes ---------- */
static void send_key_to_term(const key_event_t *k)
{
    char buf[16];
    int n = 0;
    VTermModifier vm = VTERM_MOD_NONE;
    if (k->mods & MOD_CTRL) vm |= VTERM_MOD_CTRL;
    if (k->mods & MOD_ALT) vm |= VTERM_MOD_ALT;
    if (k->mods & MOD_SHIFT) vm |= VTERM_MOD_SHIFT;

    switch (k->type) {
    case K_CHAR: {
        uint32_t c = k->ch;
        if (k->mods & MOD_ALT) buf[n++] = 0x1b;           /* Meta = ESC prefix */
        if ((k->mods & MOD_CTRL) && c < 128) {
            if (c >= 'a' && c <= 'z') c -= 'a' - 1;
            else if (c >= '@' && c <= '_') c -= '@';
            else if (c == ' ') c = 0;
            buf[n++] = (char)c;
        } else if (c < 0x80) {
            buf[n++] = (char)c;
        } else {                                          /* UTF-8 */
            if (c < 0x800) { buf[n++] = (char)(0xc0 | (c >> 6)); }
            else { buf[n++] = (char)(0xe0 | (c >> 12)); buf[n++] = (char)(0x80 | ((c >> 6) & 0x3f)); }
            buf[n++] = (char)(0x80 | (c & 0x3f));
        }
        term_send(buf, (size_t)n);
        return;
    }
    case K_ENTER: term_send("\r", 1); return;
    case K_BACKSPACE: term_send("\x7f", 1); return;
    case K_ESC: term_send("\x1b", 1); return;
    case K_TAB: term_send("\t", 1); return;
    /* Arrows go to DRL as real arrow keys (Shift+arrow is handled in arrow_event). */
    case K_UP: case K_DOWN: case K_LEFT: case K_RIGHT: {
        static const VTermKey vk[] = {VTERM_KEY_UP, VTERM_KEY_DOWN, VTERM_KEY_LEFT, VTERM_KEY_RIGHT};
        vterm_keyboard_key(g_vt, vk[k->type - K_UP], vm & ~VTERM_MOD_SHIFT);
        return;
    }
    case K_HOME: vterm_keyboard_key(g_vt, VTERM_KEY_HOME, vm); return;
    case K_END:  vterm_keyboard_key(g_vt, VTERM_KEY_END, vm); return;
    case K_PGUP: vterm_keyboard_key(g_vt, VTERM_KEY_PAGEUP, vm); return;
    case K_PGDN: vterm_keyboard_key(g_vt, VTERM_KEY_PAGEDOWN, vm); return;
    case K_DEL:  vterm_keyboard_key(g_vt, VTERM_KEY_DEL, vm); return;
    }
}

/* ---------- terminal rendering ---------- */
static const font_t *view_font(view_t v)
{
    return v == V_FIT ? &font_small : v == V_MEDIUM ? &font_medium : v == V_LARGE ? &font_large : &font_xl;
}
static int view_cell_h(view_t v) { return v == V_FIT ? 7 : view_font(v)->h; }

static void render_term_cell(const font_t *f, int cw, int chh, int px, int py, int row, int col)
{
    VTermScreenCell cell;
    VTermPos pos = {.row = row, .col = col};
    vterm_screen_get_cell(g_vs, pos, &cell);
    uint32_t fg = vcolor_rgb(cell.fg, 1), bg = vcolor_rgb(cell.bg, 0);
    if (cell.attrs.reverse) { uint32_t t = fg; fg = bg; bg = t; }
    uint32_t cp = cell.chars[0] ? cell.chars[0] : ' ';
    /* DRL parks the cursor on the player: show the @ as is, not as a block */
    int is_cursor = g_cursor_visible && row == g_cursor.row && col == g_cursor.col && cp != '@';
    if (is_cursor) { bg = fg == C_BG ? C_FG : fg; fg = C_BG; if (bg == C_BG) bg = C_FG; }
    draw_cell(f, px, py, cw, chh, cp, fg, bg, cell.attrs.underline && !is_cursor);
}

/* ---------- DRL screen layout ----------
 * DRL's 80x25 console UI: two message lines at the top (rows 0-1), the
 * 78x20 level map at rows 2..21, columns 1..78 (the whole level, it never
 * scrolls), and the status lines at rows 22..24 (name and armour, health,
 * experience and weapon, then status effects and the level name).
 * Full-screen menus (inventory, traits, help, death screen) replace it all.
 */
#define MAP_R0 2
#define MAP_C0 1
#define MAP_ROWS 20
#define MAP_COLS 78
#define MSG_ROWS 2
#define STAT_R0 22

static uint32_t cell_ch(int r, int c)
{
    VTermScreenCell cell;
    vterm_screen_get_cell(g_vs, (VTermPos){.row = r, .col = c}, &cell);
    return cell.chars[0] ? cell.chars[0] : ' ';
}

static int match_at(int r, int c, const char *s)
{
    for (; *s; s++, c++)
        if (c >= TERM_COLS || cell_ch(r, c) != (unsigned char)*s) return 0;
    return 1;
}

static int row_has(int r, const char *s)
{
    for (int c = 0; c < TERM_COLS; c++) if (match_at(r, c, s)) return 1;
    return 0;
}

static int screen_has(const char *t)
{
    for (int r = 0; r < TERM_ROWS; r++) if (row_has(r, t)) return 1;
    return 0;
}

/* The game screen has "Health:" on row 23 and the weapon slot "W:" next to it. */
static int detect_game(void)
{
    return row_has(STAT_R0 + 1, "Health:") && row_has(STAT_R0 + 1, "W:");
}

/* A panel line: cells taken from one terminal row (not necessarily
 * contiguous, since long runs of spaces are squeezed). */
typedef struct { short row, n, indent; short col[TERM_COLS]; } pline_t;

static int is_bar(uint32_t c) { return c == '=' || c == '-' || c == ' ' || c == '.' || c == '#' || c == 0xB7; }

/* Turn terminal row `row`, columns c0..c1-1, into lines of at most `width`
 * cells: runs of 3+ spaces shrink to 2 (if squeeze), a trailing bar (====,
 * ####) that doesn't fit is cut, anything else word-wraps with a 2-cell indent. */
static int panel_row(int row, int c0, int c1, int width, int squeeze, pline_t *out, int max)
{
    uint32_t ch[TERM_COLS];
    short cols[TERM_COLS];
    int n = 0, sp = 0;
    for (int c = c0; c < c1 && c < TERM_COLS; c++) {
        ch[c] = cell_ch(row, c);
        if (ch[c] == ' ') { if (++sp <= 2 || !squeeze) cols[n++] = (short)c; }
        else { sp = 0; cols[n++] = (short)c; }
    }
    int keep_cursor = g_cursor_visible && g_cursor.row == row;
    while (n > 0 && ch[cols[n - 1]] == ' ' && !(keep_cursor && cols[n - 1] == g_cursor.col)) n--;
    if (n == 0) return 0;
    if (n > width) {
        int bar = 1;
        for (int i = width; i < n; i++) if (!is_bar(ch[cols[i]])) { bar = 0; break; }
        if (bar) n = width;
    }
    int k = 0, pos = 0, ind = 0;
    while (pos < n && k < max) {
        int w = width - ind, len = n - pos;
        if (len > w) {
            len = w;
            for (int j = w; j > w / 2; j--) if (ch[cols[pos + j]] == ' ') { len = j; break; }
        }
        out[k].row = (short)row;
        out[k].indent = (short)ind;
        out[k].n = (short)len;
        memcpy(out[k].col, cols + pos, sizeof(short) * (size_t)len);
        k++;
        pos += len;
        while (pos < n && ch[cols[pos]] == ' ') pos++;
        ind = 2;
    }
    return k;
}

static void pline_trim_left(pline_t *L)
{
    int s = 0;
    while (s < L->n && cell_ch(L->row, L->col[s]) == ' ') s++;
    if (!s) return;
    memmove(L->col, L->col + s, sizeof(short) * (size_t)(L->n - s));
    L->n = (short)(L->n - s);
}

static void draw_pline(const font_t *f, int cw, int chh, int x, int y, const pline_t *L)
{
    for (int i = 0; i < L->n; i++)
        render_term_cell(f, cw, chh, x + (L->indent + i) * cw, y, L->row, L->col[i]);
}

/* The newest message lines (rows 0-1), wrapped to `width`; fills out[] in
 * order and returns how many (at most max, keeping the newest). */
static int message_lines(int width, pline_t *out, int max)
{
    static pline_t tmp[MSG_ROWS * 4];
    int n = 0;
    for (int r = 0; r < MSG_ROWS; r++) n += panel_row(r, 0, TERM_COLS, width, 0, tmp + n, 4);
    int from = n > max ? n - max : 0;
    for (int i = from; i < n; i++) { out[i - from] = tmp[i]; if (width < TERM_COLS) pline_trim_left(&out[i - from]); }
    return n - from;
}

/* Status rows 22..24 squeezed to `width` and fitted into `slots` lines:
 * a line that doesn't fit is put at the right end of the first line if
 * there's room there (usually the level name), else dropped. Draws them
 * from y down; returns the height used. */
static int draw_status(const font_t *f, int cw, int chh, int y, int width, int slots)
{
    pline_t lines[3];
    int n = 0;
    for (int r = STAT_R0; r < TERM_ROWS; r++) {
        if (panel_row(r, 0, TERM_COLS, width, 1, &lines[n], 1)) {
            if (width < TERM_COLS) pline_trim_left(&lines[n]);
            if (lines[n].n) n++;
        }
    }
    pline_t *right = NULL;
    while (n > slots) {
        pline_t *last = &lines[n - 1];
        pline_trim_left(last);
        if (!right && lines[0].n + 2 + last->n <= width) right = last;
        n--;
    }
    for (int i = 0; i < n; i++) {
        int x = 2;
        if (width >= TERM_COLS) x = 0;
        draw_pline(f, cw, chh, x, y + i * chh, &lines[i]);
    }
    if (right) draw_pline(f, cw, chh, SCREEN_W - 2 - right->n * cw, y, right);
    return n * chh;
}

/* Draw `cols` x `rows` cells of the map, centred on the player: the @ on
 * the map. DRL also parks its cursor on the current target, so the cursor
 * is not used. If there are several @, the one nearest the last focus wins;
 * if there is none (e.g. hidden by an effect), the view stays put. */
static int g_focus_r = MAP_R0 + MAP_ROWS / 2, g_focus_c = MAP_C0 + MAP_COLS / 2;

static void find_player(void)
{
    int best = -1, br = 0, bc = 0;
    for (int r = MAP_R0; r < MAP_R0 + MAP_ROWS; r++)
        for (int c = MAP_C0; c < MAP_C0 + MAP_COLS; c++)
            if (cell_ch(r, c) == '@') {
                int d = abs(r - g_focus_r) + abs(c - g_focus_c);
                if (best < 0 || d < best) { best = d; br = r; bc = c; }
            }
    if (best >= 0) { g_focus_r = br; g_focus_c = bc; }
}

static void draw_map_window(const font_t *f, int cw, int chh, int x0, int y0, int cols, int rows)
{
    find_player();
    if (cols > MAP_COLS) cols = MAP_COLS;
    if (rows > MAP_ROWS) rows = MAP_ROWS;
    int r0 = g_focus_r - rows / 2, c0 = g_focus_c - cols / 2;
    if (r0 > MAP_R0 + MAP_ROWS - rows) r0 = MAP_R0 + MAP_ROWS - rows;
    if (r0 < MAP_R0) r0 = MAP_R0;
    if (c0 > MAP_C0 + MAP_COLS - cols) c0 = MAP_C0 + MAP_COLS - cols;
    if (c0 < MAP_C0) c0 = MAP_C0;
    x0 += (SCREEN_W - x0 - cols * cw) / 2 > 0 ? (SCREEN_W - x0 - cols * cw) / 2 : 0;
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++)
            render_term_cell(f, cw, chh, x0 + c * cw, y0 + r * chh, r0 + r, c0 + c);
}

#define C_RULE 0x262a36

/* Messages at the top (font mf), status at the bottom (font sf), the map
 * at cw x chh filling the rest. */
static void render_game(const font_t *mapf, int cw, int chh,
                        const font_t *mf, int mcw, int mch, int msg_n,
                        const font_t *sf, int scw, int sch, int stat_n)
{
    static pline_t pl[MSG_ROWS * 4];
    int mcols = (SCREEN_W - 4) / mcw;
    if (mcols >= TERM_COLS) mcols = TERM_COLS;
    int got = message_lines(mcols, pl, msg_n);
    int mx = mcols >= TERM_COLS ? 0 : 2;
    for (int i = 0; i < got; i++) draw_pline(mf, mcw, mch, mx, i * mch, &pl[i]);
    int top = msg_n * mch + 1;
    fb_rect(&g_fb, 0, top - 1, SCREEN_W, 1, C_RULE);
    int scols = (SCREEN_W - 4) / scw;
    if (scols >= TERM_COLS) scols = TERM_COLS;
    int sy = SCREEN_H - stat_n * sch;
    fb_rect(&g_fb, 0, sy - 1, SCREEN_W, 1, C_RULE);
    draw_status(sf, scw, sch, sy, scols, stat_n);
    int rows = (sy - 1 - top) / chh;
    int cols = SCREEN_W / cw;
    int y0 = top + (sy - 1 - top - rows * chh) / 2;
    draw_map_window(mapf, cw, chh, 0, y0, cols, rows);
}

/* Full-screen text (menus, inventory, character creation, help, the death
 * screen) in the current zoom font: blank-line runs shrink to one, long
 * lines wrap, and if it's still too tall Fn+K / Fn+L scroll it. */
static int g_win_scroll, g_win_max_scroll, g_win_shown, g_win_page = 4;
static uint32_t g_win_sig;

/* Text zoom treats DRL's frame lines (box drawing) as blank space. */
static int is_frame(uint32_t cp) { return box_arms(cp) != 0; }

static int text_blank_row(int r, int c0, int c1)
{
    for (int c = c0; c < c1; c++) { uint32_t ch = cell_ch(r, c); if (ch != ' ' && !is_frame(ch)) return 0; }
    return 1;
}

/* Like panel_row, for text zoom: frame characters at the ends are dropped
 * (inner ones are drawn blank). A line that starts with a frame also loses
 * the spaces after it; other indentation is kept. */
static int text_row(int r, int c0, int c1, int width, pline_t *out, int max)
{
    int k = panel_row(r, c0, c1, width, 0, out, max);
    for (int i = 0; i < k; i++) {
        /* drop frame cells at the ends, keep inner ones (drawn blank) */
        while (out[i].n > 0 && is_frame(cell_ch(r, out[i].col[out[i].n - 1]))) out[i].n--;
        int s = 0;
        if (out[i].n > 0 && is_frame(cell_ch(r, out[i].col[0])))
            while (s < out[i].n && (is_frame(cell_ch(r, out[i].col[s])) || cell_ch(r, out[i].col[s]) == ' ')) s++;
        if (s && i == 0) {
            memmove(out[i].col, out[i].col + s, sizeof(short) * (size_t)(out[i].n - s));
            out[i].n = (short)(out[i].n - s);
        }
    }
    int n = 0;
    for (int i = 0; i < k; i++) if (out[i].n > 0) out[n++] = out[i];
    return n;
}

static void draw_text_pline(const font_t *f, int cw, int chh, int x, int y, const pline_t *L)
{
    for (int i = 0; i < L->n; i++) {
        int px = x + (L->indent + i) * cw;
        if (is_frame(cell_ch(L->row, L->col[i]))) fb_rect(&g_fb, px, y, cw, chh, C_BG);
        else render_term_cell(f, cw, chh, px, y, L->row, L->col[i]);
    }
}

static int is_selected_row(int r, int c0, int c1)
{
    for (int c = c0; c < c1; c++) {
        uint32_t ch = cell_ch(r, c);
        if (ch == ' ' || is_frame(ch)) continue;
        VTermScreenCell cell;
        vterm_screen_get_cell(g_vs, (VTermPos){.row = r, .col = c}, &cell);
        return vcolor_rgb(cell.fg, 1) == palette16[11];   /* DRL marks the choice in yellow */
    }
    return 0;
}

/* Full-screen text (menus, inventory, help, the death screen) or a pop-up
 * window, in the current zoom font. Frames are dropped, side-by-side panels
 * are stacked, blank-line runs shrink to one and long lines wrap. If it is
 * still too tall, it follows DRL's highlighted choice, and Fn+K / Fn+L
 * scroll it. */
static view_t g_text_view;            /* zoom used by render_text_region */
static int g_win_follow_end;           /* keep the newest line in view (typed story text) */
static int g_win_user_scrolled;

/* First column with text in rows r0..r1-1, columns c0..c1-1 (frames don't count). */
static int text_indent(int r0, int r1, int c0, int c1)
{
    int best = c1;
    for (int r = r0; r < r1; r++)
        for (int c = c0; c < best; c++) {
            uint32_t ch = cell_ch(r, c);
            if (ch != ' ' && !is_frame(ch)) { best = c; break; }
        }
    return best < c1 ? best : c0;
}

static void render_text_region(int R0, int R1, int C0, int C1)
{
    const font_t *f = view_font(g_text_view);
    int cw = f->w, chh = view_cell_h(g_text_view);
    const int ox = 2;
    int cols = (SCREEN_W - ox - 3) / cw, rows_avail = SCREEN_H / chh;
    static pline_t lines[TERM_ROWS * 8];
    int nl = 0, cursor_line = -1, nsel = 0;
    /* a new screen (its first line changed) starts at the top */
    uint32_t sig = 2166136261u;
    for (int r = R0; r < R1; r++) {
        if (text_blank_row(r, C0, C1)) continue;
        for (int c = C0; c < C1; c++) sig = (sig ^ cell_ch(r, c)) * 16777619u;
        break;
    }

    /* a vertical divider splits the window into two panels */
    int div = -1;
    for (int c = C0 + 4; c < C1 - 4 && div < 0; c++) {
        int v = 0;
        for (int r = R0; r < R1; r++) if (box_arms(cell_ch(r, c)) == (4 | 8)) v++;
        if (v >= (R1 - R0) / 2) div = c;
    }
    int first_split = R1, last_split = R0 - 1;
    if (div >= 0)
        for (int r = R0; r < R1; r++)
            if (box_arms(cell_ch(r, div)) == (4 | 8)) { if (r < first_split) first_split = r; last_split = r; }

    typedef struct { int r0, r1, c0, c1; } part_t;
    part_t parts[4];
    int np = 0;
    if (div >= 0 && first_split <= last_split) {
        if (first_split > R0) parts[np++] = (part_t){R0, first_split, C0, C1};
        parts[np++] = (part_t){first_split, last_split + 1, C0, div};
        parts[np++] = (part_t){first_split, last_split + 1, div + 1, C1};
        if (last_split + 1 < R1) parts[np++] = (part_t){last_split + 1, R1, C0, C1};
    } else {
        parts[np++] = (part_t){R0, R1, C0, C1};
    }
    for (int p = 0; p < np; p++) {
        int prev_blank = 1;
        if (nl > 0 && lines[nl - 1].n) lines[nl++] = (pline_t){.row = 0, .n = 0};
        for (int r = parts[p].r0; r < parts[p].r1 && nl < TERM_ROWS * 8 - 4; r++) {
            if (text_blank_row(r, parts[p].c0, parts[p].c1)) {
                if (!prev_blank) lines[nl++] = (pline_t){.row = (short)r, .n = 0};
                prev_blank = 1;
                continue;
            }
            int ind = text_indent(parts[p].r0, parts[p].r1, parts[p].c0, parts[p].c1);
            int got = text_row(r, ind, parts[p].c1, cols, lines + nl, 4);
            if (!got && !text_blank_row(r, parts[p].c0, ind))   /* a frame-led row left of the indent */
                got = text_row(r, parts[p].c0, parts[p].c1, cols, lines + nl, 4);
            if (!got) continue;
            if (g_cursor_visible && g_cursor.row == r) cursor_line = nl + got - 1;
            if (p == (np > 1 && div >= 0 && first_split > R0 ? 1 : 0) && r > R0 && r < R1 - 1 &&
                is_selected_row(r, parts[p].c0, parts[p].c1)) {
                if (!nsel++ && cursor_line < 0) cursor_line = nl;
            }
            nl += got;
            prev_blank = 0;
        }
    }
    if (nsel > 1 && !(g_cursor_visible)) cursor_line = -1;   /* not a single highlighted choice */
    while (nl > 0 && lines[nl - 1].n == 0) nl--;
    if (sig != g_win_sig) { g_win_sig = sig; g_win_scroll = 0; g_win_user_scrolled = 0; }
    g_win_page = rows_avail > 2 ? rows_avail - 1 : 1;
    g_win_max_scroll = nl > rows_avail ? nl - rows_avail : 0;
    if (cursor_line >= 0) {
        if (cursor_line < g_win_scroll) g_win_scroll = cursor_line;
        if (cursor_line >= g_win_scroll + rows_avail) g_win_scroll = cursor_line - rows_avail + 1;
    }
    if (g_win_follow_end && !g_win_user_scrolled) g_win_scroll = g_win_max_scroll;
    if (g_win_scroll > g_win_max_scroll) g_win_scroll = g_win_max_scroll;
    if (g_win_scroll < 0) g_win_scroll = 0;
    g_win_shown = 1;
    int shown = nl - g_win_scroll < rows_avail ? nl - g_win_scroll : rows_avail;
    int y = g_win_max_scroll ? 0 : (SCREEN_H - shown * chh) / 2;
    for (int i = 0; i < shown; i++, y += chh) draw_text_pline(f, cw, chh, ox, y, &lines[g_win_scroll + i]);
    if (g_win_max_scroll) {
        int bh = SCREEN_H * rows_avail / nl;
        if (bh < 6) bh = 6;
        int by = (SCREEN_H - bh) * g_win_scroll / g_win_max_scroll;
        fb_rect(&g_fb, SCREEN_W - 2, 0, 2, SCREEN_H, 0x202020);
        fb_rect(&g_fb, SCREEN_W - 2, by, 2, bh, C_ACCENT);
    }
}

static void render_text_zoom(void) { render_text_region(0, TERM_ROWS, 0, TERM_COLS); }

/* A DRL pop-up over the map (its Esc menu, confirmations, item choices):
 * a framed box with horizontal frame lines at its top and bottom. */
static int find_popup(int *R0, int *R1, int *C0, int *C1)
{
    for (int r = MAP_R0; r < MAP_R0 + MAP_ROWS; r++) {
        int run = 0, start = -1;
        for (int c = 0; c <= TERM_COLS; c++) {
            uint32_t ch = c < TERM_COLS ? cell_ch(r, c) : ' ';
            int a = box_arms(ch);
            if (a && (a & (1 | 2))) { if (!run) start = c; run++; continue; }
            if (run >= 16) {
                /* the matching bottom edge */
                for (int b = r + 2; b < TERM_ROWS; b++) {
                    int a1 = box_arms(cell_ch(b, start + run / 2));
                    if (a1 && (a1 & (1 | 2))) { *R0 = r; *R1 = b + 1; *C0 = start; *C1 = start + run; return 1; }
                }
            }
            run = 0;
        }
    }
    return 0;
}

/* ---------- reading view (intro, credits, story text) ----------
 * Lines DRL wrapped for 80 columns are joined into paragraphs again and
 * re-wrapped to the zoom width. Rows that aren't prose (the ASCII logo)
 * keep their layout. */
#define RL_MAX 96
typedef struct { short n; short row[RL_MAX], col[RL_MAX]; } rline_t;   /* row -1: a blank cell */

static int is_prose_row(int r, int c0, int c1)
{
    int lower = 0;
    for (int c = c0; c < c1; c++) {
        uint32_t ch = cell_ch(r, c);
        if (ch == '#' && c + 1 < c1 && cell_ch(r, c + 1) == '#') return 0;
        if (ch >= 'a' && ch <= 'z') lower = 1;
    }
    return lower;
}

static int row_span(int r, int c0, int c1, int *first, int *last)
{
    *first = -1;
    for (int c = c0; c < c1; c++) if (cell_ch(r, c) != ' ') { if (*first < 0) *first = c; *last = c; }
    return *first >= 0;
}

/* Word-wrap a run of cells into lines of at most width cells. */
static int wrap_cells(const short *rows, const short *cols, int n, int width, rline_t *out, int max)
{
    int k = 0, pos = 0;
    while (pos < n && k < max) {
        int len = n - pos;
        if (len > width) {
            len = width;
            for (int j = width; j > width / 3; j--)
                if (rows[pos + j] < 0 || cell_ch(rows[pos + j], cols[pos + j]) == ' ') { len = j; break; }
        }
        out[k].n = (short)len;
        memcpy(out[k].row, rows + pos, sizeof(short) * (size_t)len);
        memcpy(out[k].col, cols + pos, sizeof(short) * (size_t)len);
        k++;
        pos += len;
        while (pos < n && (rows[pos] < 0 || cell_ch(rows[pos], cols[pos]) == ' ')) pos++;
    }
    return k;
}

static void render_reading(int R0, int R1, int C0, int C1)
{
    const font_t *f = view_font(g_text_view);
    int cw = f->w, chh = view_cell_h(g_text_view);
    const int ox = 2;
    int width = (SCREEN_W - ox - 3) / cw, rows_avail = SCREEN_H / chh;
    if (width > RL_MAX) width = RL_MAX;
    static rline_t lines[TERM_ROWS * 6];
    static short prow[TERM_ROWS * TERM_COLS], pcol[TERM_ROWS * TERM_COLS];
    const int maxl = TERM_ROWS * 6;
    int nl = 0, pn = 0, pstart = -1, prev_blank = 1;
    int ind = text_indent(R0, R1, C0, C1);
    uint32_t sig = 2166136261u;
    int sig_done = 0, margin = 0, prev_last = -1;
    for (int r = R0; r < R1; r++) {             /* the right edge DRL wrapped at */
        int a, b;
        if (row_span(r, ind, C1, &a, &b) && is_prose_row(r, ind, C1) && b + 1 > margin) margin = b + 1;
    }
#define FLUSH() do { if (pn) nl += wrap_cells(prow, pcol, pn, width, lines + nl, maxl - nl); pn = 0; pstart = -1; } while (0)
    for (int r = R0; r < R1 && nl < maxl - 4; r++) {
        int a, b;
        if (!row_span(r, ind, C1, &a, &b)) {
            FLUSH();
            if (!prev_blank) lines[nl++] = (rline_t){.n = 0};
            prev_blank = 1;
            continue;
        }
        if (!sig_done) { for (int c = a; c <= b; c++) sig = (sig ^ cell_ch(r, c)) * 16777619u; sig_done = 1; }
        prev_blank = 0;
        if (!is_prose_row(r, ind, C1)) {             /* keep as it is */
            FLUSH();
            pn = 0;
            for (int c = ind; c <= b; c++) { prow[pn] = (short)r; pcol[pn++] = (short)c; }
            nl += wrap_cells(prow, pcol, pn > width ? width : pn, width, lines + nl, maxl - nl);
            pn = 0;
            continue;
        }
        /* A row continues the paragraph if it starts at the same column and
         * its first word wouldn't have fitted on the row before (so DRL
         * wrapped it there), and isn't a list item. */
        int wl = 0;
        while (a + wl <= b && cell_ch(r, a + wl) != ' ') wl++;
        uint32_t c0ch = cell_ch(r, a);
        int cont = pn && a == pstart && prev_last + 1 + wl >= margin - 1 && c0ch != '*' && c0ch != '-';
        prev_last = b;
        if (cont) {
            prow[pn] = -1; pcol[pn++] = 0;
        } else {
            FLUSH();
            pstart = a;
            for (int c = ind; c < a && c - ind < 8; c++) { prow[pn] = -1; pcol[pn++] = 0; }
        }
        for (int c = a; c <= b; c++) { prow[pn] = (short)r; pcol[pn++] = (short)c; }
    }
    FLUSH();
#undef FLUSH
    while (nl > 0 && lines[nl - 1].n == 0) nl--;
    if (sig != g_win_sig) { g_win_sig = sig; g_win_scroll = 0; g_win_user_scrolled = 0; }
    g_win_page = rows_avail > 2 ? rows_avail - 1 : 1;
    g_win_max_scroll = nl > rows_avail ? nl - rows_avail : 0;
    if (g_win_follow_end && !g_win_user_scrolled) g_win_scroll = g_win_max_scroll;
    if (g_win_scroll > g_win_max_scroll) g_win_scroll = g_win_max_scroll;
    if (g_win_scroll < 0) g_win_scroll = 0;
    g_win_shown = 1;
    int shown = nl - g_win_scroll < rows_avail ? nl - g_win_scroll : rows_avail;
    int y = g_win_max_scroll ? 0 : (SCREEN_H - shown * chh) / 2;
    for (int i = 0; i < shown; i++, y += chh) {
        const rline_t *L = &lines[g_win_scroll + i];
        for (int j = 0; j < L->n; j++) {
            int px = ox + j * cw;
            if (L->row[j] < 0) fb_rect(&g_fb, px, y, cw, chh, C_BG);
            else render_term_cell(f, cw, chh, px, y, L->row[j], L->col[j]);
        }
    }
    if (g_win_max_scroll) {
        int bh = SCREEN_H * rows_avail / nl;
        if (bh < 6) bh = 6;
        int by = (SCREEN_H - bh) * g_win_scroll / g_win_max_scroll;
        fb_rect(&g_fb, SCREEN_W - 2, 0, 2, SCREEN_H, 0x202020);
        fb_rect(&g_fb, SCREEN_W - 2, by, 2, bh, C_ACCENT);
    }
}

/* DRL's first-run welcome, the credits ("Press <Enter> to continue") and
 * the story text between levels (a typed-out block at rows 4..18 with
 * nothing else on screen). These are read, not played, so they are always
 * shown large and word-wrapped, and the arrows scroll them. */
enum { INTRO_NONE, INTRO_PAGE, INTRO_STORY };
static int g_intro_shown;

static int intro_kind(void)
{
    if (screen_has("Press <Enter> to continue")) return INTRO_PAGE;
    for (int r = 0; r < TERM_ROWS; r++) {
        int top_or_bottom = r < 4 || r > 18;
        for (int c = 0; c < TERM_COLS; c++) {
            uint32_t ch = cell_ch(r, c);
            if (ch == ' ') continue;
            if (top_or_bottom || c < 9 || c > 71) return INTRO_NONE;
        }
    }
    return text_blank_row(4, 0, TERM_COLS) && text_blank_row(5, 0, TERM_COLS) ? INTRO_NONE : INTRO_STORY;
}

static void render_term(void)
{
    const font_t *f = view_font(g_view);
    int cw = f->w;
    fb_clear(&g_fb, C_BG);
    g_win_shown = 0;
    g_intro_shown = 0;
    g_text_view = g_view;
    g_win_follow_end = 0;
    int intro = detect_game() ? INTRO_NONE : intro_kind();
    if (intro) {
        g_text_view = g_view < V_LARGE ? V_LARGE : g_view;
        g_win_follow_end = intro == INTRO_STORY;
        g_intro_shown = 1;
        render_reading(0, TERM_ROWS, 0, TERM_COLS);
        return;
    }
    if (g_view == V_FIT) {
        /* 25 rows in 170 px: rows are 6 or 7 px tall */
        for (int r = 0; r < TERM_ROWS; r++) {
            int y = r * SCREEN_H / TERM_ROWS, h = (r + 1) * SCREEN_H / TERM_ROWS - y;
            for (int c = 0; c < TERM_COLS; c++)
                render_term_cell(f, cw, h, c * cw, y, r, c);
        }
        return;
    }
    if (!detect_game()) { render_text_zoom(); return; }
    int pr0, pr1, pc0, pc1;
    if (find_popup(&pr0, &pr1, &pc0, &pc1)) { render_text_region(pr0, pr1, pc0, pc1); return; }
    if (g_view == V_MEDIUM)      /* map 5x8, 64x17 */
        render_game(&font_medium, 5, 8, &font_small, 4, 7, 2, &font_small, 4, 7, 2);
    else if (g_view == V_LARGE)  /* map 6x10, 53x13 */
        render_game(&font_large, 6, 10, &font_medium, 5, 8, 2, &font_medium, 5, 8, 2);
    else                         /* map 8x13, 40x10 */
        render_game(&font_xl, 8, 13, &font_large, 6, 10, 2, &font_medium, 5, 8, 2);
}

/* ---------- menu / help / overlay ---------- */
typedef struct { const char *label; const char *hint; int id; } item_t;
enum { M_PLAY, M_HELP, M_QUIT };

static int menu_items(item_t *items)
{
    int n = 0;
    items[n++] = (item_t){"Play DRL", "new or saved game", M_PLAY};
    items[n++] = (item_t){"Keys & help", "", M_HELP};
    items[n++] = (item_t){"Exit", "back to launcher", M_QUIT};
    return n;
}

static const char *logo[] = {
    " ____  ____  _     ",
    "|  _ \\|  _ \\| |    ",
    "| | | | |_) | |    ",
    "| |_| |  _ <| |___ ",
    "|____/|_| \\_\\_____|",
};

static void render_menu(void)
{
    fb_clear(&g_fb, C_BG);
    for (int i = 0; i < 5; i++)
        draw_text_center(&font_small, 4 + i * 7, logo[i], C_ACCENT, C_BG);
    draw_text_center(&font_small, 42, "the open-source roguelike, for CardputerZero  v" CZ_VERSION, C_DIM, C_BG);

    item_t items[8];
    int n = menu_items(items);
    if (g_menu_sel >= n) g_menu_sel = n - 1;
    const font_t *f = &font_large;
    int y = 62;
    for (int i = 0; i < n; i++) {
        int sel = i == g_menu_sel;
        uint32_t bg = sel ? C_SEL : C_BG;
        fb_rect(&g_fb, 8, y - 1, SCREEN_W - 16, f->h + 2, bg);
        if (sel) fb_rect(&g_fb, 8, y - 1, 2, f->h + 2, C_ACCENT);
        char num[4] = {(char)('1' + i), ' ', 0};
        int x = draw_text(f, 14, y, num, sel ? C_ACCENT : C_DIM, bg);
        x = draw_text(f, x, y, items[i].label, sel ? 0xffffff : C_FG, bg);
        if (items[i].hint[0]) draw_text(&font_medium, x + 6, y + 1, items[i].hint, C_DIM, bg);
        y += f->h + 4;
    }
    if (g_status_msg[0]) {
        fb_rect(&g_fb, 0, SCREEN_H - 10, SCREEN_W, 10, 0x401010);
        draw_text_center(&font_small, SCREEN_H - 8, g_status_msg, 0xffd0d0, 0x401010);
    } else {
        char hint[64];
        snprintf(hint, sizeof hint, "F/X (up/down) or 1-%d to choose, Enter to start", n);
        draw_text_center(&font_small, SCREEN_H - 8, hint, C_DIM, C_BG);
    }
}

/* Lines starting with '#' are section headings. Two-column rows are
 * laid out as 31 + 31 characters so they fit the 64-column medium font. */
static const char *help_lines[] = {
    "#MOVING AND FIGHTING",
    "Fn+F/Z/X/C   move up / left / down / right",
    "Two arrows   pressed together: move diagonally",
    "Fn+N Fn+K    diagonal up-left / up-right",
    "Fn+M Fn+L    diagonal down-left / down-right",
    "Shift+arrow  run (or , then a direction)",
    "Move into a monster to attack it in melee.",
    "f  fire at the current target  t  choose a target",
    "Tab (tap)    next target",
    "F  alternate fire              T  alternate target",
    "r  reload                      R  alternate reload",
    "z  swap weapons                u  unload a weapon",
    "Space  doors, stairs, buttons  x  use active skill",
    "w  wait a turn                 W  wait several turns",
    "#ITEMS",
    "g  pick up                     G  use / equip from floor",
    "i  inventory                   e  equipment",
    "1-9  quick keys (set them in the inventory)",
    "#INFORMATION",
    "l  look around                 m  more on the target",
    "p  player screen               M  more on yourself",
    "y  traits                      a  assemblies",
    "s  message log                 h  DRL's own help",
    "#THIS APP",
    "Hold Esc     pause menu: zoom, this help, save",
    "Hold Tab     zoom: Fit / Medium / Large / XL",
    "Fn+Tab       zoom as well",
    "Esc (tap)    DRL's menu, cancel, close screens",
    "Fn+K / Fn+L  scroll a zoomed screen that's too tall",
    "Arrows       scroll the intro and story text",
    "Sym + key    the symbol printed on the key",
    "#SAVING",
    "Pause menu > Save and exit saves and quits.",
    "DRL's own Esc menu has Save & Quit too.",
    "Games and scores: ~/.local/share/drl-cz",
    "#ABOUT",
    "DRL 0.10.9 by Kornel Kisielewicz / ChaosForge,",
    "GPL-2.0. This is an unofficial port.",
};
#define HELP_N ((int)(sizeof help_lines / sizeof help_lines[0]))
#define HELP_TOP 13
#define HELP_PITCH 10
#define HELP_ROWS 14
static int g_help_scroll;
static screen_t g_help_back = S_MENU;

static void open_help(screen_t back)
{
    g_help_back = back;
    g_help_scroll = 0;
    g_screen = S_HELP;
}

static void help_scroll_by(int d)
{
    int max = HELP_N - HELP_ROWS;
    if (max < 0) max = 0;
    g_help_scroll += d;
    if (g_help_scroll > max) g_help_scroll = max;
    if (g_help_scroll < 0) g_help_scroll = 0;
}

static void render_help(void)
{
    fb_clear(&g_fb, C_BG);
    const font_t *f = &font_medium;
    fb_rect(&g_fb, 0, 0, SCREEN_W, 11, C_PANEL);
    draw_text(f, 4, 2, "KEYS & HELP", C_ACCENT, C_PANEL);
    char pos[40];
    int last = g_help_scroll + HELP_ROWS < HELP_N ? g_help_scroll + HELP_ROWS : HELP_N;
    snprintf(pos, sizeof pos, "%d-%d of %d", g_help_scroll + 1, last, HELP_N);
    draw_text(&font_small, SCREEN_W - 4 - (int)strlen(pos) * font_small.w, 3, pos, C_DIM, C_PANEL);
    for (int r = 0; r < HELP_ROWS; r++) {
        int i = g_help_scroll + r;
        if (i >= HELP_N) break;
        int y = HELP_TOP + r * HELP_PITCH;
        const char *l = help_lines[i];
        if (l[0] == '#') {
            draw_text(f, 4, y, l + 1, C_ACCENT, C_BG);
            fb_rect(&g_fb, 4 + (int)strlen(l + 1) * f->w + 4, y + 4, SCREEN_W - 16 - (int)strlen(l + 1) * f->w, 1, C_PANEL);
        } else {
            draw_text(f, 8, y, l, C_FG, C_BG);
        }
    }
    /* scroll bar */
    if (HELP_N > HELP_ROWS) {
        int th = HELP_ROWS * HELP_PITCH;
        int bh = th * HELP_ROWS / HELP_N;
        int by = HELP_TOP + (th - bh) * g_help_scroll / (HELP_N - HELP_ROWS);
        fb_rect(&g_fb, SCREEN_W - 3, HELP_TOP, 2, th, C_PANEL);
        fb_rect(&g_fb, SCREEN_W - 3, by, 2, bh, C_ACCENT);
    }
    draw_text_center(&font_small, SCREEN_H - 8,
                     "F/X scroll   Fn+K/L or Space page   Esc/Enter back", C_DIM, C_BG);
}

static const char *view_names[V_COUNT] = {"Fit 80x25", "Medium", "Large", "Extra large"};
enum { O_RESUME, O_ZOOM, O_HELP, O_SAVE, O_COUNT };

static void render_overlay(void)
{
    render_term();
    /* dim background */
    for (int i = 0; i < SCREEN_W * SCREEN_H; i++) g_fb.px[i] = (g_fb.px[i] >> 2) & 0x3f3f3f;
    const font_t *f = &font_large;
    int w = 200, h = 16 + O_COUNT * (f->h + 6) + 6;
    int x = (SCREEN_W - w) / 2, y = (SCREEN_H - h) / 2;
    fb_rect(&g_fb, x, y, w, h, C_PANEL);
    fb_rect(&g_fb, x, y, w, 1, C_ACCENT);
    draw_text(&font_medium, x + 8, y + 4, "Paused", C_ACCENT, C_PANEL);
    char zoom[48];
    snprintf(zoom, sizeof zoom, "Zoom: %s", view_names[g_view]);
    const char *labels[O_COUNT] = {"Resume", zoom, "Keys & help", "Save and exit"};
    int yy = y + 16;
    for (int i = 0; i < O_COUNT; i++, yy += f->h + 6) {
        int sel = i == g_overlay_sel;
        uint32_t bg = sel ? C_SEL : C_PANEL;
        fb_rect(&g_fb, x + 6, yy - 2, w - 12, f->h + 4, bg);
        draw_text(f, x + 12, yy, labels[i], sel ? 0xffffff : C_FG, bg);
    }
}

static void render(void)
{
    switch (g_screen) {
    case S_MENU: render_menu(); break;
    case S_HELP: render_help(); break;
    case S_TERM:
        render_term();
        if (g_ended) {
            const char *msg = "Session ended - press any key";
            int w = (int)strlen(msg) * font_medium.w + 12;
            int x = (SCREEN_W - w) / 2, y = SCREEN_H - font_medium.h - 6;
            fb_rect(&g_fb, x, y - 2, w, font_medium.h + 4, C_ACCENT);
            draw_text(&font_medium, x + 6, y, msg, C_BG, C_ACCENT);
        }
        break;
    case S_OVERLAY: render_overlay(); break;
    }
    if (g_toast[0] && now_ms() < g_toast_until) {
        const font_t *f = &font_medium;
        int w = (int)strlen(g_toast) * f->w + 10;
        int x = (SCREEN_W - w) / 2, y = g_screen == S_TERM ? 12 : SCREEN_H - f->h - 8;
        fb_rect(&g_fb, x, y, w, f->h + 4, C_PANEL);
        fb_rect(&g_fb, x, y, 1, f->h + 4, C_ACCENT);
        draw_text(f, x + 5, y + 2, g_toast, 0xffffff, C_PANEL);
    }
    fb_flush(&g_fb);
}

/* ---------- Save and exit ----------
 * DRL saves from its own Esc menu ("Save & Quit", the last item) and then
 * returns to its main menu, whose last item is "Exit". The pause menu's
 * "Save and exit" drives those menus with keys, watching the screen, and
 * kills DRL only if that doesn't work within the time limit.
 */
enum { SX_IDLE, SX_BACK, SX_MENU, SX_SAVING, SX_EXITING };
static int g_sx = SX_IDLE, g_sx_tries;
static long g_sx_next, g_sx_deadline;

static int at_main_menu(void) { return screen_has("Challenge game") && screen_has("Show highscores"); }

static void send_named(int type)
{
    key_event_t k = {.type = type, .pressed = 1};
    send_key_to_term(&k);
}

static void save_and_exit(void)
{
    g_sx = SX_BACK;
    g_sx_tries = 0;
    g_sx_next = now_ms();
    g_sx_deadline = now_ms() + 15000;
    g_screen = S_TERM;
    toast("Saving...");
}

static void sx_step(void)
{
    if (g_sx == SX_IDLE || now_ms() < g_sx_next) return;
    if (g_child <= 0) { g_sx = SX_IDLE; return; }
    if (now_ms() > g_sx_deadline) { g_sx = SX_IDLE; end_session(1); toast("DRL didn't respond: closed"); return; }
    g_sx_next = now_ms() + 250;
    switch (g_sx) {
    case SX_BACK:                         /* get to the map or the main menu */
        if (at_main_menu()) { send_named(K_UP); send_named(K_ENTER); g_sx = SX_EXITING; break; }
        if (detect_game() && !screen_has("Save & Quit")) { send_named(K_ESC); g_sx = SX_MENU; g_sx_next = now_ms() + 400; break; }
        if (screen_has("Save & Quit")) { g_sx = SX_MENU; break; }
        if (g_sx_tries++ < 6) send_named(K_ESC);
        g_sx_next = now_ms() + 400;
        break;
    case SX_MENU:                         /* DRL's menu is open: last item */
        if (!screen_has("Save & Quit")) { g_sx = SX_BACK; break; }
        send_named(K_UP);
        send_named(K_ENTER);
        g_sx = SX_SAVING;
        g_sx_next = now_ms() + 800;
        break;
    case SX_SAVING:                       /* back at the main menu: Exit */
        if (at_main_menu()) { send_named(K_UP); send_named(K_ENTER); g_sx = SX_EXITING; }
        break;
    case SX_EXITING:                      /* wait for DRL to quit */
        break;
    }
}

/* ---------- input dispatch ---------- */
static void cycle_view(void)
{
    g_view = (view_t)((g_view + 1) % V_COUNT);
    toast("Zoom: %s", view_names[g_view]);
}

static void menu_activate(int id)
{
    g_status_msg[0] = 0;
    switch (id) {
    case M_PLAY: launch_drl(); break;
    case M_HELP: open_help(S_MENU); break;
    case M_QUIT: g_quit = 1; break;
    }
    g_dirty = 1;
}

/* ---------- arrows and diagonals ----------
 * DRL moves diagonally with Home / PgUp / End / PgDn. On the Cardputer,
 * pressing two arrows together (e.g. Fn+F and Fn+Z) sends the diagonal
 * between them. A lone arrow is held back for CHORD_MS in case its partner
 * follows. Shift+arrow runs: DRL's console version doesn't see Shift, so it
 * gets its "run" key (,) before the direction.
 */
#define CHORD_MS 70
enum { A_UP, A_DOWN, A_LEFT, A_RIGHT };
static int g_arrow_held[4];
static int g_arrow_pending = -1, g_arrow_pending_mods;
static long g_arrow_deadline;

static int is_arrow(const key_event_t *k)
{
    return k->type >= K_UP && k->type <= K_RIGHT && !(k->mods & (MOD_CTRL | MOD_ALT));
}

static void send_move(int type, int mods)
{
    key_event_t m = {.type = type, .pressed = 1};
    if (mods & MOD_SHIFT) term_send(",", 1);
    send_key_to_term(&m);
}

static void flush_arrow(void)
{
    if (g_arrow_pending < 0) return;
    int a = g_arrow_pending;
    g_arrow_pending = -1;
    send_move(K_UP + a, g_arrow_pending_mods);
}

/* The diagonal made by arrow a and a held perpendicular arrow, or 0. */
static int diagonal_with(int a)
{
    int vert = a == A_UP || a == A_DOWN;
    int other = -1;
    if (vert) { if (g_arrow_held[A_LEFT]) other = A_LEFT; else if (g_arrow_held[A_RIGHT]) other = A_RIGHT; }
    else      { if (g_arrow_held[A_UP]) other = A_UP; else if (g_arrow_held[A_DOWN]) other = A_DOWN; }
    if (other < 0) return 0;
    int up = a == A_UP || other == A_UP;
    int left = a == A_LEFT || other == A_LEFT;
    return up ? (left ? K_HOME : K_PGUP) : (left ? K_END : K_PGDN);
}

static void arrow_event(const key_event_t *k)
{
    int a = k->type - K_UP;
    if (!k->pressed) {
        g_arrow_held[a] = 0;
        if (g_arrow_pending == a) flush_arrow();
        return;
    }
    g_arrow_held[a] = 1;
    int diag = diagonal_with(a);
    if (diag) {
        g_arrow_pending = -1;               /* the partner was waiting: use both */
        send_move(diag, k->mods);
        return;
    }
    if (k->repeat) { flush_arrow(); send_move(k->type, k->mods); return; }
    flush_arrow();
    g_arrow_pending = a;
    g_arrow_pending_mods = k->mods;
    g_arrow_deadline = now_ms() + CHORD_MS;
}

static void check_arrow_chord(void)
{
    if (g_arrow_pending >= 0 && now_ms() >= g_arrow_deadline) { flush_arrow(); g_dirty = 1; }
}

static void handle_key(const key_event_t *k)
{
    g_dirty = 1;
    /* Tab and arrow releases only matter while playing (hold Tab = zoom,
     * two arrows together = diagonal) */
    if ((k->type == K_TAB || is_arrow(k)) && !k->pressed && g_screen != S_TERM) return;
    if (k->type == K_ESC) {
        if (!k->pressed) {
            int fired = g_esc_hold_fired;
            g_esc_down_at = -1;
            g_esc_hold_fired = 0;
            /* While playing, a tap of Esc goes to DRL on release, so that
             * holding it opens only our pause menu, not DRL's menu too. */
            if (!fired && g_esc_in_term && g_screen == S_TERM && !g_ended && g_child > 0) send_key_to_term(k);
            return;
        }
        if (!k->repeat) { g_esc_down_at = now_ms(); g_esc_hold_fired = 0; g_esc_in_term = g_screen == S_TERM; }
        if (g_esc_hold_fired) return;
    }
    switch (g_screen) {
    case S_MENU: {
        item_t items[8];
        int n = menu_items(items);
        /* The Cardputer's printed arrows are on F, X, Z and C (Fn layer);
         * accept them without Fn here. Left/right also move through the list. */
        if (k->type == K_UP || k->type == K_LEFT ||
            (k->type == K_CHAR && (k->ch == 'k' || k->ch == 'w' || k->ch == 'f' || k->ch == 'z')))
            g_menu_sel = (g_menu_sel + n - 1) % n;
        else if (k->type == K_DOWN || k->type == K_RIGHT ||
                 (k->type == K_CHAR && (k->ch == 'j' || k->ch == 's' || k->ch == 'x' || k->ch == 'c')))
            g_menu_sel = (g_menu_sel + 1) % n;
        else if (k->type == K_ENTER || (k->type == K_CHAR && k->ch == ' '))
            menu_activate(items[g_menu_sel].id);
        else if (k->type == K_CHAR && k->ch >= '1' && k->ch < (uint32_t)('1' + n)) {
            g_menu_sel = (int)(k->ch - '1');
            menu_activate(items[g_menu_sel].id);
        } else if (k->type == K_ESC && !k->repeat)
            g_quit = 1;
        break;
    }
    case S_HELP:
        if (k->type == K_UP || (k->type == K_CHAR && (k->ch == 'k' || k->ch == 'f' || k->ch == 'w')))
            help_scroll_by(-1);
        else if (k->type == K_DOWN || (k->type == K_CHAR && (k->ch == 'j' || k->ch == 'x' || k->ch == 's')))
            help_scroll_by(1);
        else if (k->type == K_PGUP || k->type == K_LEFT || (k->type == K_CHAR && (k->ch == 'z' || k->ch == 'b')))
            help_scroll_by(-(HELP_ROWS - 1));
        else if (k->type == K_PGDN || k->type == K_RIGHT || (k->type == K_CHAR && (k->ch == ' ' || k->ch == 'c')))
            help_scroll_by(HELP_ROWS - 1);
        else if (k->type == K_HOME) g_help_scroll = 0;
        else if (k->type == K_END) help_scroll_by(HELP_N);
        else if (!k->repeat && k->type != K_TAB) {
            /* back where we came from, unless the game ended meanwhile */
            int live = g_child >= 0;
            g_screen = g_help_back == S_OVERLAY && live && !g_ended ? S_OVERLAY : S_MENU;
        }
        break;
    case S_TERM:
        if (g_ended) {
            if (k->pressed && !k->repeat) { g_ended = 0; g_screen = S_MENU; g_esc_down_at = -1; }
            break;
        }
        /* Tab is DRL's "next target", so zoom is Fn+Tab, or holding Tab:
         * a quick tap is sent to DRL when it's released. */
        if (k->type == K_TAB && (k->mods & MOD_FN)) { if (k->pressed && !k->repeat) cycle_view(); break; }
        if (k->type == K_TAB && !(k->mods & (MOD_CTRL | MOD_ALT))) {
            if (k->pressed) {
                if (!k->repeat && g_tab_down_at < 0) { g_tab_down_at = now_ms(); g_tab_hold_fired = 0; }
                break;
            }
            int fired = g_tab_hold_fired;
            g_tab_down_at = -1;
            g_tab_hold_fired = 0;
            if (fired) break;
            key_event_t t = *k;
            t.pressed = 1;
            send_key_to_term(&t);
            break;
        }
        if (k->type == K_ESC) break;                /* sent on release, unless held */
        if (g_intro_shown && (is_arrow(k) || k->type == K_PGUP || k->type == K_PGDN)) {
            if (!k->pressed) break;
            int d = k->type == K_UP ? -1 : k->type == K_DOWN ? 1 :
                    (k->type == K_LEFT || k->type == K_PGUP) ? -g_win_page : g_win_page;
            g_win_scroll += d;
            if (g_win_scroll > g_win_max_scroll) g_win_scroll = g_win_max_scroll;
            if (g_win_scroll < 0) g_win_scroll = 0;
            g_win_user_scrolled = 1;
            break;
        }
        if (is_arrow(k)) { arrow_event(k); break; }
        if (g_win_shown && g_win_max_scroll && (k->type == K_PGUP || k->type == K_PGDN) &&
            ((k->type == K_PGUP && g_win_scroll > 0) || (k->type == K_PGDN && g_win_scroll < g_win_max_scroll))) {
            int step = g_win_page;
            g_win_scroll += k->type == K_PGDN ? step : -step;
            break;
        }
        send_key_to_term(k);
        break;
    case S_OVERLAY:
        if (k->type == K_UP || k->type == K_LEFT ||
            (k->type == K_CHAR && (k->ch == 'k' || k->ch == 'f' || k->ch == 'z')))
            g_overlay_sel = (g_overlay_sel + O_COUNT - 1) % O_COUNT;
        else if (k->type == K_DOWN || k->type == K_RIGHT ||
                 (k->type == K_CHAR && (k->ch == 'j' || k->ch == 'x' || k->ch == 'c')))
            g_overlay_sel = (g_overlay_sel + 1) % O_COUNT;
        else if (k->type == K_TAB && k->pressed && !k->repeat) cycle_view();
        else if (k->type == K_ESC && !k->repeat) g_screen = S_TERM;
        else if (k->type == K_ENTER || (k->type == K_CHAR && k->ch == ' ')) {
            if (g_overlay_sel == O_RESUME) g_screen = S_TERM;
            else if (g_overlay_sel == O_ZOOM) cycle_view();
            else if (g_overlay_sel == O_HELP) open_help(S_OVERLAY);
            else save_and_exit();
        }
        break;
    }
}

static void check_tab_hold(void)
{
    if (g_tab_down_at < 0 || g_tab_hold_fired || g_screen != S_TERM) return;
    if (now_ms() - g_tab_down_at < TAB_HOLD_MS) return;
    g_tab_hold_fired = 1;
    cycle_view();
}

static void check_esc_hold(void)
{
    if (g_esc_down_at < 0 || g_esc_hold_fired || g_ended) return;
    if (now_ms() - g_esc_down_at < ESC_HOLD_MS) return;
    g_esc_hold_fired = 1;
    if (g_screen == S_TERM) { g_screen = S_OVERLAY; g_overlay_sel = 0; g_dirty = 1; }
}

/* ---------- scripted mode (testing & store screenshots) ----------
 * CZ_SCRIPT="wait 1500; type abc\r; key tab; snap /tmp/a.ppm; quit"
 * keys: enter esc tab up down left right bs; type supports \r \e \t \n.
 */
static char *g_script, *g_script_pos;
static long g_script_next;

static key_event_t key_named(const char *s)
{
    key_event_t k = {.pressed = 1};
    if (!strcmp(s, "enter")) k.type = K_ENTER;
    else if (!strcmp(s, "esc")) k.type = K_ESC;
    else if (!strcmp(s, "tab")) k.type = K_TAB;
    else if (!strcmp(s, "up")) k.type = K_UP;
    else if (!strcmp(s, "down")) k.type = K_DOWN;
    else if (!strcmp(s, "left")) k.type = K_LEFT;
    else if (!strcmp(s, "right")) k.type = K_RIGHT;
    else if (!strcmp(s, "bs")) k.type = K_BACKSPACE;
    else if (!strcmp(s, "pgup")) k.type = K_PGUP;
    else if (!strcmp(s, "pgdn")) k.type = K_PGDN;
    else if (!strcmp(s, "holdesc")) k.type = -1;
    else if (!strcmp(s, "zoom")) { k.type = K_TAB; k.mods = MOD_FN; }
    else if (!strcmp(s, "tabdown")) { k.type = K_TAB; }
    else if (!strcmp(s, "tabup")) { k.type = K_TAB; k.pressed = 0; }
    return k;
}

static void script_step(void)
{
    if (!g_script_pos || now_ms() < g_script_next) return;
    while (*g_script_pos == ' ' || *g_script_pos == ';') g_script_pos++;
    if (!*g_script_pos) { g_script_pos = NULL; return; }
    char *end = strchr(g_script_pos, ';');
    char cmd[512];
    size_t len = end ? (size_t)(end - g_script_pos) : strlen(g_script_pos);
    if (len >= sizeof cmd) len = sizeof cmd - 1;
    memcpy(cmd, g_script_pos, len);
    cmd[len] = 0;
    g_script_pos = end ? end + 1 : g_script_pos + strlen(g_script_pos);
    g_script_next = now_ms() + 60;

    if (!strncmp(cmd, "wait ", 5)) g_script_next = now_ms() + atol(cmd + 5);
    else if (!strncmp(cmd, "snap ", 5)) { render(); fb_write_ppm(&g_fb, cmd + 5); }
    else if (!strcmp(cmd, "quit")) g_quit = 1;
    else if (!strncmp(cmd, "dump ", 5)) {
        FILE *df = fopen(cmd + 5, "w");
        if (df) {
            for (int r = 0; r < TERM_ROWS; r++) {
                for (int c = 0; c < TERM_COLS; c++) { uint32_t ch = cell_ch(r, c); fputc(ch < 128 ? (int)ch : '#', df); }
                fputc('\n', df);
            }
            fprintf(df, "cursor %d,%d vis %d\n", g_cursor.row, g_cursor.col, g_cursor_visible);
            fclose(df);
        }
    }
    else if (!strncmp(cmd, "key ", 4)) {
        key_event_t k = key_named(cmd + 4);
        if (k.type == -1) { g_screen = g_screen == S_TERM ? S_OVERLAY : g_screen; g_overlay_sel = 0; g_dirty = 1; }
        else if (k.type) {
            handle_key(&k);
            if (!strcmp(cmd + 4, "tab") || k.type == K_ESC || (k.type >= K_UP && k.type <= K_RIGHT)) {
                k.pressed = 0;
                handle_key(&k);
            }
        }
    } else if (!strncmp(cmd, "chord ", 6)) {      /* chord up left: two arrows together */
        char a[16] = "", b[16] = "";
        sscanf(cmd + 6, "%15s %15s", a, b);
        key_event_t ka = key_named(a), kb = key_named(b);
        handle_key(&ka); handle_key(&kb);
        ka.pressed = kb.pressed = 0;
        handle_key(&kb); handle_key(&ka);
    } else if (!strncmp(cmd, "type ", 5)) {
        for (const char *p = cmd + 5; *p; p++) {
            key_event_t k = {.type = K_CHAR, .pressed = 1, .ch = (unsigned char)*p};
            if (*p == '\\' && p[1]) {
                p++;
                if (*p == 'r' || *p == 'n') { k.type = K_ENTER; }
                else if (*p == 'e') { k.type = K_ESC; }
                else if (*p == 't') { k.type = K_TAB; }
                else k.ch = (unsigned char)*p;
            }
            handle_key(&k);
            if (k.type == K_ESC || k.type == K_TAB) { k.pressed = 0; handle_key(&k); }
        }
    }
}

/* ---------- main ---------- */
static void on_signal(int s) { (void)s; g_quit = 1; }

static void pump_pty(void)
{
    char buf[8192];
    for (;;) {
        ssize_t n = read(g_pty, buf, sizeof buf);
        if (n > 0) {
            vterm_input_write(g_vt, buf, (size_t)n); g_dirty = 1; continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        /* EOF / EIO: the program exited */
        int status = 0;
        pid_t done = waitpid(g_child, &status, WNOHANG);
        if (done == g_child) g_child = -1;
        end_session(1);
        if (g_sx != SX_IDLE) {             /* Save and exit finished */
            g_sx = SX_IDLE;
            toast("Game saved");
            return;
        }
        /* Keep the last screen until a key press. */
        g_screen = S_TERM;
        g_ended = 1;
        g_dirty = 1;
        return;
    }
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--version")) { puts("drl-cz " CZ_VERSION); return 0; }
        if (!strcmp(argv[i], "--play")) setenv("CZ_AUTOSTART", "play", 1);
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);

    const char *fbdev = getenv("CZ_FBDEV") ? getenv("CZ_FBDEV") : "/dev/fb0";
    g_headless = getenv("CZ_HEADLESS") != NULL;
    if (!g_headless && fb_open(&g_fb, fbdev) != 0) {
        fprintf(stderr, "drl-cz: cannot open %s (%s); running headless\n", fbdev, strerror(errno));
        g_headless = 1;
    }
    if (!g_headless) input_open(&g_in);
    term_init();

    if ((g_script = getenv("CZ_SCRIPT"))) { g_script = strdup(g_script); g_script_pos = g_script; }
    if (getenv("CZ_AUTOSTART")) {
        launch_drl();
    }

    long last_render = 0;
    while (!g_quit) {
        struct pollfd pfd[INPUT_MAX_FDS + 1];
        int n = 0, pty_idx = -1;
        for (int i = 0; i < g_in.nfds; i++) pfd[n++] = (struct pollfd){.fd = g_in.fds[i], .events = POLLIN};
        if (g_pty >= 0) { pty_idx = n; pfd[n++] = (struct pollfd){.fd = g_pty, .events = POLLIN}; }
        int timeout = (g_arrow_pending >= 0 || g_esc_down_at >= 0 || g_tab_down_at >= 0 || g_toast_until > now_ms() || g_script_pos) ? 30 : 250;
        if (poll(pfd, (nfds_t)n, timeout) < 0 && errno != EINTR) break;

        for (int i = 0; i < g_in.nfds; i++) {
            if (!(pfd[i].revents & POLLIN)) continue;
            key_event_t evs[32];
            int m = input_read(&g_in, i, evs, 32);
            for (int j = 0; j < m; j++) handle_key(&evs[j]);
        }
        if (pty_idx >= 0 && (pfd[pty_idx].revents & (POLLIN | POLLHUP | POLLERR))) pump_pty();
        check_esc_hold();
        check_tab_hold();
        check_arrow_chord();
        script_step();
        sx_step();
        if (g_toast[0] && g_toast_until && now_ms() >= g_toast_until) { g_toast[0] = 0; g_toast_until = 0; g_dirty = 1; }

        long t = now_ms();
        if (g_dirty && t - last_render >= 33) {
            render();
            g_dirty = 0;
            last_render = t;
        }
    }

    if (g_child > 0) end_session(1);
    fb_clear(&g_fb, C_BG);
    fb_flush(&g_fb);
    input_close(&g_in);
    fb_close(&g_fb);
    vterm_free(g_vt);
    free(g_script);
    return 0;
}
