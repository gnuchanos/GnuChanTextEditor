#define _XOPEN_SOURCE 700
#include "../gnuchan_crash_notify.h"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/Xatom.h>
#include <X11/Xft/Xft.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <locale.h>

#include "gnuchan_lang.h"
#include <dirent.h>
#include <strings.h>

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Line;

typedef struct {
    Line *lines;
    size_t count;
    size_t cap;
    size_t cx;
    size_t cy;
    size_t scroll_y;
    size_t scroll_x;
    /* selection anchor; active when has_sel is 1 */
    int has_sel;
    size_t sel_cx;
    size_t sel_cy;
    char filename[1024];
    int dirty;
} Editor;

typedef enum {
    MODE_NORMAL = 0,
    MODE_OPEN,
    MODE_SAVEAS,
    MODE_FIND,
    MODE_GOTO,
    MODE_REPLACE,
    MODE_CONFIRM,
    MODE_BROWSE
} Mode;

static Display *dpy;
static Window win;
static GC gc;
static XftFont *font;
static XftDraw *xft_draw;
static XIM xim;
static XIC xic;
static XftColor xft_fg, xft_status_fg, xft_sel_fg, xft_gutter_fg;
static XftColor xft_kw, xft_type, xft_str, xft_num, xft_comment, xft_preproc;
static Atom wm_delete_window;
static Atom atom_clipboard;
static Atom atom_utf8;
static Atom atom_targets;
static Atom atom_text;
static Atom atom_xsel;
static int ui_ready = 0;
static Time last_click_time = 0;
static int last_click_x = -1;
static int last_click_y = -1;

static int win_w = 1000;
static int win_h = 680;
static int font_w = 8;
static int font_h = 16;
static int font_ascent = 12;
static int pad = 16;
static int status_h = 32;
static int gutter_w = 0;
static int tab_width = 4;
static int preferred_col = -1;
static int show_line_numbers = 1;
static int backup_on_save = 1;
static int show_whitespace = 0;
static int case_sensitive_search = 1;
static char font_name[256] = "DejaVu Sans Mono-11";

/* Theme colors (overridable via config, themed by GnuChanSettings). */
static char cfg_background[16] = "#1a0b2e";
static char cfg_text[16]       = "#e0c3fc";
static char cfg_panel[16]      = "#241033";
static char cfg_gutter[16]     = "#140826";
static char cfg_cursor[16]     = "#c77dff";
static char cfg_selection[16]  = "#32143f";
static char cfg_edge[16]       = "#7b2cbf";
static char cfg_muted[16]      = "#9d7bba";
static char cfg_accent[16]     = "#c77dff";

static unsigned long col_bg, col_fg, col_status_bg, col_status_fg, col_cursor;
static unsigned long col_gutter_bg, col_gutter_fg, col_sel_bg, col_sel_fg, col_prompt_bg;
static unsigned long col_kw, col_type, col_str, col_num, col_comment, col_preproc;
static unsigned long col_curline;

static Editor E;
static void set_filename(const char *path) {
    if (!path) {
        E.filename[0] = '\0';
        return;
    }
    size_t n = strlen(path);
    if (n >= sizeof(E.filename)) n = sizeof(E.filename) - 1;
    memmove(E.filename, path, n);
    E.filename[n] = '\0';
}
static Mode mode = MODE_NORMAL;
static char prompt_buf[1024];
static size_t prompt_len = 0;

/* Simple file browser (Ctrl+O) */
#include <dirent.h>
typedef struct { char name[256]; int is_dir; } BrowseEntry;
static BrowseEntry browse_entries[1024];
static int browse_count = 0;
static int browse_sel = 0;
static int browse_scroll = 0;
static char browse_dir[1024] = "";
static char status_msg[256] = "Ready";
static char last_search[1024] = "";

static void alloc_xft_color(XftColor *out, const char *name, unsigned long fallback_pixel) {
    if (!XftColorAllocName(dpy, DefaultVisual(dpy, DefaultScreen(dpy)),
                           DefaultColormap(dpy, DefaultScreen(dpy)), name, out)) {
        /* fallback: build from pixel */
        XRenderColor rc;
        rc.red = ((fallback_pixel >> 16) & 0xff) * 257;
        rc.green = ((fallback_pixel >> 8) & 0xff) * 257;
        rc.blue = (fallback_pixel & 0xff) * 257;
        rc.alpha = 0xffff;
        XftColorAllocValue(dpy, DefaultVisual(dpy, DefaultScreen(dpy)),
                           DefaultColormap(dpy, DefaultScreen(dpy)), &rc, out);
    }
}

static void trim_newline(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
}

static void config_set_color(char *dst, size_t dstsz, const char *val) {
    /* accept #rrggbb */
    if (val && val[0] == '#' && strlen(val) == 7) {
        strncpy(dst, val, dstsz - 1);
        dst[dstsz - 1] = '\0';
    }
}

static void load_config_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        trim_newline(line);
        if (line[0] == '#' || line[0] == '\0') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        /* trim spaces around key and val */
        while (*val == ' ' || *val == '\t') val++;
        size_t klen = strlen(key);
        while (klen > 0 && (key[klen-1] == ' ' || key[klen-1] == '\t')) key[--klen] = '\0';
        if (strcmp(key, "tab_width") == 0) { int v = atoi(val); if (v==2||v==4||v==8) tab_width = v; }
        else if (strcmp(key, "show_line_numbers") == 0) { show_line_numbers = (atoi(val) || strcmp(val,"True")==0 || strcmp(val,"true")==0) ? 1 : 0; }
        else if (strcmp(key, "backup_on_save") == 0) { backup_on_save = (atoi(val) || strcmp(val,"True")==0 || strcmp(val,"true")==0) ? 1 : 0; }
        else if (strcmp(key, "show_whitespace") == 0) { show_whitespace = (atoi(val) || strcmp(val,"True")==0 || strcmp(val,"true")==0) ? 1 : 0; }
        else if (strcmp(key, "font") == 0) { strncpy(font_name, val, sizeof(font_name)-1); font_name[sizeof(font_name)-1]='\0'; }
        else if (strcmp(key, "Background") == 0) config_set_color(cfg_background, sizeof(cfg_background), val);
        else if (strcmp(key, "Text") == 0) config_set_color(cfg_text, sizeof(cfg_text), val);
        else if (strcmp(key, "Panel") == 0) config_set_color(cfg_panel, sizeof(cfg_panel), val);
        else if (strcmp(key, "Gutter") == 0 || strcmp(key, "Sidebar") == 0) config_set_color(cfg_gutter, sizeof(cfg_gutter), val);
        else if (strcmp(key, "Cursor") == 0) config_set_color(cfg_cursor, sizeof(cfg_cursor), val);
        else if (strcmp(key, "Selection") == 0) config_set_color(cfg_selection, sizeof(cfg_selection), val);
        else if (strcmp(key, "Edge") == 0) config_set_color(cfg_edge, sizeof(cfg_edge), val);
        else if (strcmp(key, "Muted") == 0) config_set_color(cfg_muted, sizeof(cfg_muted), val);
        else if (strcmp(key, "Accent") == 0) config_set_color(cfg_accent, sizeof(cfg_accent), val);
    }
    fclose(f);
}

static char recent_files[10][1024];
static int recent_count = 0;

static void recent_path(char *out, size_t outsz){
    const char *home=getenv("HOME"); if(!home){out[0]=0;return;}
    snprintf(out,outsz,"%s/.config/GnuChanTextEditor/recent.txt",home);
}
static void recent_load(void){
    char p[1024]; recent_path(p,sizeof(p)); recent_count=0;
    FILE *f=fopen(p,"r"); if(!f) return;
    char line[1200];
    while(fgets(line,sizeof(line),f) && recent_count<10){
        size_t n=strlen(line); while(n>0&&(line[n-1]=='\n'||line[n-1]=='\r')) line[--n]=0;
        if(!line[0]) continue;
        snprintf(recent_files[recent_count], sizeof(recent_files[0]), "%s", line);
        recent_count++;
    }
    fclose(f);
}
static void recent_save(void){
    char p[1024]; recent_path(p,sizeof(p));
    /* ensure dir */
    char dir[1024]; const char *home=getenv("HOME"); if(!home) return;
    snprintf(dir,sizeof(dir),"%s/.config/GnuChanTextEditor",home);
    mkdir(dir,0755);
    FILE *f=fopen(p,"w"); if(!f) return;
    for(int i=0;i<recent_count;i++) fprintf(f,"%s\n", recent_files[i]);
    fclose(f);
}
static void recent_add(const char *path){
    if(!path||!path[0]||strcmp(path,"untitled.txt")==0) return;
    char abs[1024];
    if(path[0]=='/') { strncpy(abs,path,sizeof(abs)-1); abs[sizeof(abs)-1]=0; }
    else { if(!realpath(path,abs)) { strncpy(abs,path,sizeof(abs)-1); abs[sizeof(abs)-1]=0; } }
    int found=-1; for(int i=0;i<recent_count;i++) if(strcmp(recent_files[i],abs)==0){found=i;break;}
    if(found==0) { recent_save(); return; }
    if(found>0){ char tmp[1024]; strcpy(tmp,recent_files[found]); for(int i=found;i>0;i--) strcpy(recent_files[i],recent_files[i-1]); strcpy(recent_files[0],tmp); }
    else { for(int i = (recent_count<10?recent_count:9); i>0; i--) strcpy(recent_files[i],recent_files[i-1]); strcpy(recent_files[0],abs); if(recent_count<10) recent_count++; }
    recent_save();
}

static void load_config(void) {
    const char *home = getenv("HOME");
    if (!home) return;
    char path[1024];
    /* Legacy path (older installs) */
    snprintf(path, sizeof(path), "%s/.config/gnuchan-texteditor/config.conf", home);
    load_config_file(path);
    /* New GnuChanSettings-managed path (overrides legacy if present) */
    snprintf(path, sizeof(path), "%s/.config/GnuChanTextEditor/config.conf", home);
    load_config_file(path);
}

static void set_status(const char *msg);
static int setup_font(void);
static void apply_theme_colors(void) {
    if (!dpy) return;
    int screen = DefaultScreen(dpy);
    Colormap cmap = DefaultColormap(dpy, screen);
    XColor c;
    if (XParseColor(dpy, cmap, cfg_background, &c) && XAllocColor(dpy, cmap, &c)) col_bg = c.pixel;
    if (XParseColor(dpy, cmap, cfg_text, &c) && XAllocColor(dpy, cmap, &c)) col_fg = c.pixel;
    if (XParseColor(dpy, cmap, cfg_panel, &c) && XAllocColor(dpy, cmap, &c)) col_status_bg = c.pixel;
    if (XParseColor(dpy, cmap, cfg_text, &c) && XAllocColor(dpy, cmap, &c)) col_status_fg = c.pixel;
    if (XParseColor(dpy, cmap, cfg_cursor, &c) && XAllocColor(dpy, cmap, &c)) col_cursor = c.pixel;
    if (XParseColor(dpy, cmap, cfg_gutter, &c) && XAllocColor(dpy, cmap, &c)) col_gutter_bg = c.pixel;
    if (XParseColor(dpy, cmap, cfg_muted, &c) && XAllocColor(dpy, cmap, &c)) col_gutter_fg = c.pixel;
    if (XParseColor(dpy, cmap, cfg_selection, &c) && XAllocColor(dpy, cmap, &c)) col_sel_bg = c.pixel;
    if (XParseColor(dpy, cmap, cfg_text, &c) && XAllocColor(dpy, cmap, &c)) col_sel_fg = c.pixel;
    if (XParseColor(dpy, cmap, cfg_selection, &c) && XAllocColor(dpy, cmap, &c)) col_prompt_bg = c.pixel;
    if (XParseColor(dpy, cmap, cfg_accent, &c) && XAllocColor(dpy, cmap, &c)) col_kw = c.pixel;
    if (XParseColor(dpy, cmap, cfg_cursor, &c) && XAllocColor(dpy, cmap, &c)) col_type = c.pixel;
    if (XParseColor(dpy, cmap, "#a6e3a1", &c) && XAllocColor(dpy, cmap, &c)) col_str = c.pixel;
    if (XParseColor(dpy, cmap, "#fab387", &c) && XAllocColor(dpy, cmap, &c)) col_num = c.pixel;
    if (XParseColor(dpy, cmap, cfg_muted, &c) && XAllocColor(dpy, cmap, &c)) col_comment = c.pixel;
    if (XParseColor(dpy, cmap, "#f9e2af", &c) && XAllocColor(dpy, cmap, &c)) col_preproc = c.pixel;
    if (XParseColor(dpy, cmap, cfg_panel, &c) && XAllocColor(dpy, cmap, &c)) col_curline = c.pixel;

    if (xft_draw) {
        alloc_xft_color(&xft_fg, cfg_text, col_fg);
        alloc_xft_color(&xft_status_fg, cfg_text, col_status_fg);
        alloc_xft_color(&xft_sel_fg, cfg_text, col_sel_fg);
        alloc_xft_color(&xft_gutter_fg, cfg_muted, col_gutter_fg);
        alloc_xft_color(&xft_kw, cfg_accent, col_kw);
        alloc_xft_color(&xft_type, cfg_cursor, col_type);
        alloc_xft_color(&xft_str, "#a6e3a1", col_str);
        alloc_xft_color(&xft_num, "#fab387", col_num);
        alloc_xft_color(&xft_comment, cfg_muted, col_comment);
        alloc_xft_color(&xft_preproc, "#f9e2af", col_preproc);
    }
    if (ui_ready && win) {
        XSetWindowBackground(dpy, win, col_bg);
        XClearWindow(dpy, win);
    }
    if (gc) {
        XSetForeground(dpy, gc, col_fg);
        XSetBackground(dpy, gc, col_bg);
    }
}

static void reload_config_runtime(void) {
    gnuchan_lang_init();
    load_config();
    if (dpy) setup_font();
    apply_theme_colors();
    set_status(gnuchan_lang_is_turkish() ? "Yapılandırma yeniden yüklendi" : "Config reloaded");
}

static void update_window_title(void) {
    if (!ui_ready) return;
    char title[1200];
    snprintf(title, sizeof(title), "%s%s - GnuChanTextEditor", E.dirty ? "*" : "", E.filename);
    XStoreName(dpy, win, title);
}

static void set_status(const char *msg) {
    strncpy(status_msg, msg, sizeof(status_msg) - 1);
    status_msg[sizeof(status_msg) - 1] = '\0';
}

static void die(const char *msg) {
    fprintf(stderr, "%s\n", msg);
    exit(1);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p) die("out of memory");
    return p;
}
static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n);
    if (!q) die("out of memory");
    return q;
}

static void line_ensure(Line *l, size_t need) {
    if (l->cap >= need) return;
    size_t ncap = l->cap ? l->cap * 2 : 32;
    while (ncap < need) ncap *= 2;
    l->data = xrealloc(l->data, ncap);
    l->cap = ncap;
    if (l->len == 0) l->data[0] = '\0';
}

static void line_insert_char(Line *l, size_t at, char c) {
    if (at > l->len) at = l->len;
    line_ensure(l, l->len + 2);
    memmove(l->data + at + 1, l->data + at, l->len - at);
    l->data[at] = c;
    l->len++;
    l->data[l->len] = '\0';
}
static void line_insert_str(Line *l, size_t at, const char *s, size_t n) {
    if (n == 0) return;
    if (at > l->len) at = l->len;
    line_ensure(l, l->len + n + 1);
    memmove(l->data + at + n, l->data + at, l->len - at);
    memcpy(l->data + at, s, n);
    l->len += n;
    l->data[l->len] = '\0';
}
static void line_delete_range(Line *l, size_t at, size_t n) {
    if (at >= l->len || n == 0) return;
    if (at + n > l->len) n = l->len - at;
    memmove(l->data + at, l->data + at + n, l->len - at - n);
    l->len -= n;
    l->data[l->len] = '\0';
}

static void editor_ensure_lines(size_t need) {
    if (E.cap >= need) return;
    size_t ncap = E.cap ? E.cap * 2 : 64;
    while (ncap < need) ncap *= 2;
    E.lines = xrealloc(E.lines, ncap * sizeof(Line));
    for (size_t i = E.cap; i < ncap; i++) { E.lines[i].data = NULL; E.lines[i].len = 0; E.lines[i].cap = 0; }
    E.cap = ncap;
}

static void editor_insert_line(size_t at, const char *s, size_t len) {
    if (at > E.count) at = E.count;
    editor_ensure_lines(E.count + 2);
    memmove(&E.lines[at + 1], &E.lines[at], (E.count - at) * sizeof(Line));
    E.lines[at].data = NULL; E.lines[at].len = 0; E.lines[at].cap = 0;
    line_ensure(&E.lines[at], len + 1);
    if (len > 0) memcpy(E.lines[at].data, s, len);
    E.lines[at].len = len;
    E.lines[at].data[len] = '\0';
    E.count++;
}

static void editor_delete_line(size_t at) {
    if (at >= E.count) return;
    free(E.lines[at].data);
    memmove(&E.lines[at], &E.lines[at + 1], (E.count - at - 1) * sizeof(Line));
    E.count--;
    E.lines[E.count].data = NULL; E.lines[E.count].len = 0; E.lines[E.count].cap = 0;
}

static void editor_init(void) {
    memset(&E, 0, sizeof(E));
    editor_insert_line(0, "", 0);
    strcpy(E.filename, "untitled.txt");
    set_status(gnuchan_lang_t("te_ready"));
}

static size_t utf8_next(const char *s, size_t len, size_t pos);
static size_t utf8_prev(const char *s, size_t len, size_t pos);
static int col_to_x(const Line *l, size_t col) {
    int x = 0;
    size_t n = col;
    if (n > l->len) n = l->len;
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)l->data[i];
        if (c == '\t') { x += tab_width - (x % tab_width); i++; }
        else {
            size_t next = utf8_next(l->data, l->len, i);
            if (next > n) break;
            x += 1;
            i = next;
        }
    }
    return x;
}

static size_t x_to_col(const Line *l, int target_x) {
    int x = 0;
    size_t i = 0;
    while (i < l->len) {
        unsigned char c = (unsigned char)l->data[i];
        int w = (c == '\t') ? (tab_width - (x % tab_width)) : 1;
        if (x + w > target_x) break;
        x += w;
        if (c == '\t') i++;
        else i = utf8_next(l->data, l->len, i);
    }
    return i;
}

static int utf8_char_len(unsigned char c) {
    if ((c & 0x80) == 0x00) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static size_t utf8_next(const char *s, size_t len, size_t pos) {
    if (pos >= len) return len;
    unsigned char c = (unsigned char)s[pos];
    int n = utf8_char_len(c);
    if (pos + (size_t)n > len) n = 1;
    return pos + (size_t)n;
}

static size_t utf8_prev(const char *s, size_t len, size_t pos) {
    if (pos == 0 || len == 0) return 0;
    size_t i = pos - 1;
    /* skip continuation bytes */
    while (i > 0 && (((unsigned char)s[i] & 0xC0) == 0x80)) i--;
    /* validate */
    int n = utf8_char_len((unsigned char)s[i]);
    if (i + (size_t)n == pos) return i;
    /* fallback: just move one byte */
    return pos - 1;
}

static void clamp_cursor(void) {
    if (E.count == 0) editor_insert_line(0, "", 0);
    if (E.cy >= E.count) E.cy = E.count - 1;
    if (E.cx > E.lines[E.cy].len) E.cx = E.lines[E.cy].len;
}

static int has_selection(void) { return E.has_sel && (E.sel_cx != E.cx || E.sel_cy != E.cy); }

static void sel_normalize(size_t *sy, size_t *sx, size_t *ey, size_t *ex) {
    size_t ay = E.sel_cy, ax = E.sel_cx, by = E.cy, bx = E.cx;
    if (ay > by || (ay == by && ax > bx)) { *sy = by; *sx = bx; *ey = ay; *ex = ax; }
    else { *sy = ay; *sx = ax; *ey = by; *ex = bx; }
}

static void clear_selection(void) { E.has_sel = 0; }

static void start_selection_if_needed(int shift) {
    if (shift) {
        if (!E.has_sel) { E.has_sel = 1; E.sel_cx = E.cx; E.sel_cy = E.cy; }
    } else {
        clear_selection();
    }
}

static char *editor_get_selection(size_t *out_len) {
    *out_len = 0;
    if (!has_selection()) return NULL;
    size_t sy,sx,ey,ex; sel_normalize(&sy,&sx,&ey,&ex);
    /* compute size */
    size_t total = 0;
    for (size_t y = sy; y <= ey; y++) {
        size_t start = (y == sy) ? sx : 0;
        size_t end = (y == ey) ? ex : E.lines[y].len;
        if (end < start) end = start;
        total += (end - start);
        if (y < ey) total += 1;
    }
    char *buf = xmalloc(total + 1);
    size_t pos = 0;
    for (size_t y = sy; y <= ey; y++) {
        size_t start = (y == sy) ? sx : 0;
        size_t end = (y == ey) ? ex : E.lines[y].len;
        if (end > E.lines[y].len) end = E.lines[y].len;
        if (end < start) end = start;
        if (end > start) { memcpy(buf + pos, E.lines[y].data + start, end - start); pos += end - start; }
        if (y < ey) { buf[pos++] = '\n'; }
    }
    buf[pos] = '\0';
    *out_len = pos;
    return buf;
}

static void undo_push(void);
static void editor_delete_selection(void) {
    if (!has_selection()) return;
    undo_push();
    size_t sy,sx,ey,ex; sel_normalize(&sy,&sx,&ey,&ex);
    clamp_cursor();
    if (sy == ey) {
        line_delete_range(&E.lines[sy], sx, ex - sx);
    } else {
        Line *first = &E.lines[sy];
        Line *last = &E.lines[ey];
        size_t tail_len = last->len - ex;
        /* keep first up to sx, append tail of last */
        line_ensure(first, sx + tail_len + 1);
        if (tail_len > 0) memcpy(first->data + sx, last->data + ex, tail_len);
        first->len = sx + tail_len;
        first->data[first->len] = '\0';
        /* delete lines from ey down to sy+1 */
        for (size_t y = ey; y > sy; y--) {
            editor_delete_line(y);
        }
    }
    E.cy = sy; E.cx = sx;
    clear_selection();
    E.dirty = 1;
    clamp_cursor();
}

typedef struct {
    char *text;
    size_t cx, cy;
} Snapshot;

static Snapshot *undo_stack = NULL;
static size_t undo_len = 0, undo_cap = 0;
static Snapshot *redo_stack = NULL;
static size_t redo_len = 0, redo_cap = 0;
static int undoing = 0;

static char *editor_to_string(size_t *out_len) {
    size_t total = 0;
    for (size_t i = 0; i < E.count; i++) {
        total += E.lines[i].len;
        if (i + 1 < E.count) total += 1;
    }
    char *s = xmalloc(total + 1);
    size_t pos = 0;
    for (size_t i = 0; i < E.count; i++) {
        if (E.lines[i].len > 0) { memcpy(s + pos, E.lines[i].data, E.lines[i].len); pos += E.lines[i].len; }
        if (i + 1 < E.count) s[pos++] = '\n';
    }
    s[pos] = '\0';
    *out_len = pos;
    return s;
}

static void editor_from_string(const char *s, size_t len) {
    for (size_t i = 0; i < E.count; i++) free(E.lines[i].data);
    E.count = 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || s[i] == '\n') {
            editor_insert_line(E.count, s + start, i - start);
            start = i + 1;
        }
    }
    if (E.count == 0) editor_insert_line(0, "", 0);
}

static void snapshot_free(Snapshot *sn) { free(sn->text); sn->text = NULL; }

static void stack_push(Snapshot **stack, size_t *len, size_t *cap, Snapshot sn) {
    if (*len + 1 > *cap) {
        size_t ncap = *cap ? (*cap * 2) : 64;
        *stack = xrealloc(*stack, ncap * sizeof(Snapshot));
        *cap = ncap;
    }
    (*stack)[(*len)++] = sn;
}

static Snapshot stack_pop(Snapshot *stack, size_t *len) {
    Snapshot sn = stack[*len - 1];
    (*len)--;
    return sn;
}

static void redo_clear(void) {
    for (size_t i = 0; i < redo_len; i++) snapshot_free(&redo_stack[i]);
    redo_len = 0;
}

static void undo_push(void) {
    if (undoing) return;
    size_t len = 0;
    char *text = editor_to_string(&len);
    /* avoid duplicate consecutive snapshots */
    if (undo_len > 0) {
        Snapshot *top = &undo_stack[undo_len - 1];
        if (top->cx == E.cx && top->cy == E.cy && strlen(top->text) == len && memcmp(top->text, text, len) == 0) {
            free(text);
            return;
        }
    }
    Snapshot sn; sn.text = text; sn.cx = E.cx; sn.cy = E.cy;
    stack_push(&undo_stack, &undo_len, &undo_cap, sn);
    /* limit */
    if (undo_len > 200) {
        snapshot_free(&undo_stack[0]);
        memmove(&undo_stack[0], &undo_stack[1], (undo_len - 1) * sizeof(Snapshot));
        undo_len--;
    }
    redo_clear();
}

static void editor_undo(void) {
    if (undo_len == 0) { set_status(gnuchan_lang_t("te_nothing_undo")); return; }
    /* push current state to redo */
    size_t len = 0; char *text = editor_to_string(&len);
    Snapshot cur; cur.text = text; cur.cx = E.cx; cur.cy = E.cy;
    stack_push(&redo_stack, &redo_len, &redo_cap, cur);

    Snapshot sn = stack_pop(undo_stack, &undo_len);
    undoing = 1;
    editor_from_string(sn.text, strlen(sn.text));
    E.cx = sn.cx; E.cy = sn.cy;
    clamp_cursor();
    undoing = 0;
    snapshot_free(&sn);
    E.dirty = 1;
    clear_selection();
    set_status(gnuchan_lang_t("te_undo"));
}

static void editor_redo(void) {
    if (redo_len == 0) { set_status(gnuchan_lang_t("te_nothing_redo")); return; }
    size_t len = 0; char *text = editor_to_string(&len);
    Snapshot cur; cur.text = text; cur.cx = E.cx; cur.cy = E.cy;
    stack_push(&undo_stack, &undo_len, &undo_cap, cur);

    Snapshot sn = stack_pop(redo_stack, &redo_len);
    undoing = 1;
    editor_from_string(sn.text, strlen(sn.text));
    E.cx = sn.cx; E.cy = sn.cy;
    clamp_cursor();
    undoing = 0;
    snapshot_free(&sn);
    E.dirty = 1;
    clear_selection();
    set_status(gnuchan_lang_t("te_redo"));
}


static void insert_char_raw(char c) {
    line_insert_char(&E.lines[E.cy], E.cx, c);
    E.cx++;
    E.dirty = 1;
    preferred_col = -1;
}

static void insert_char(char c) {
    clamp_cursor();
    /* skip-over closing bracket/quote */
    if (!has_selection()) {
        Line *l = &E.lines[E.cy];
        char next = (E.cx < l->len) ? l->data[E.cx] : '\0';
        if ((c == ')' || c == ']' || c == '}') && next == c) {
            E.cx++;
            preferred_col = -1;
            return;
        }
        if ((c == '"' || c == '\'') && next == c) {
            /* skip only when there's an opening quote before on same line */
            int has_open = 0;
            for (size_t i = 0; i < E.cx; i++) if (l->data[i] == c) has_open = !has_open;
            if (has_open) { E.cx++; preferred_col = -1; return; }
        }
    }

    undo_push();
    if (has_selection()) editor_delete_selection();

    Line *l = &E.lines[E.cy];
    char next = (E.cx < l->len) ? l->data[E.cx] : '\0';
    char prev = (E.cx > 0) ? l->data[E.cx - 1] : '\0';

    /* auto-pair */
    const char *pair = NULL;
    if (c == '(') pair = ")";
    else if (c == '[') pair = "]";
    else if (c == '{') pair = "}";
    else if (c == '"') {
        if (next == '"') { /* handled by skip-over above */ }
        pair = "\"";
    } else if (c == '\'') {
        /* avoid pairing in contractions/identifiers */
        if (isalnum((unsigned char)prev) || prev == '_') pair = NULL;
        else pair = "'";
    }

    if (pair && (c == '"' || c == '\'')) {
        /* don't pair quotes if next is alnum */
        if (isalnum((unsigned char)next) || next == '_') pair = NULL;
    }

    insert_char_raw(c);
    if (pair) {
        /* insert closing pair but don't move cursor past it */
        line_insert_char(&E.lines[E.cy], E.cx, pair[0]);
        /* E.cx already moved by insert_char_raw; keep it before closing pair */
        /* insert_char_raw incremented cx, so closing pair is after cursor - correct */
        E.dirty = 1;
    }
}

static void insert_text(const char *s, size_t n) {
    if (n == 0) return;
    undo_push();
    if (has_selection()) editor_delete_selection();
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\r') continue;
        if (c == '\n') {
            /* split line */
            Line *l = &E.lines[E.cy];
            char *right = l->data + E.cx;
            size_t right_len = l->len - E.cx;
            editor_insert_line(E.cy + 1, right, right_len);
            l = &E.lines[E.cy];
            l->len = E.cx;
            l->data[l->len] = '\0';
            E.cy++;
            E.cx = 0;
        } else {
            line_insert_char(&E.lines[E.cy], E.cx, c);
            E.cx++;
        }
    }
    E.dirty = 1;
}

static void insert_newline(void) {
    clamp_cursor();
    undo_push();
    if (has_selection()) editor_delete_selection();
    Line *l = &E.lines[E.cy];
    /* capture indent */
    size_t indent = 0;
    while (indent < l->len && (l->data[indent] == ' ' || l->data[indent] == '\t')) indent++;
    char indent_buf[256];
    if (indent > sizeof(indent_buf)) indent = sizeof(indent_buf);
    memcpy(indent_buf, l->data, indent);

    char prev = (E.cx > 0) ? l->data[E.cx - 1] : '\0';
    char next = (E.cx < l->len) ? l->data[E.cx] : '\0';
    int brace_expand = (prev == '{' && next == '}');

    char *right = l->data + E.cx;
    size_t right_len = l->len - E.cx;
    editor_insert_line(E.cy + 1, right, right_len);
    l = &E.lines[E.cy];
    l->len = E.cx;
    l->data[l->len] = '\0';
    E.cy++;
    E.cx = 0;

    /* base indent */
    if (indent > 0) {
        line_insert_str(&E.lines[E.cy], 0, indent_buf, indent);
        E.cx = indent;
    }

    if (brace_expand) {
        /* add an extra indented line and put closing brace after */
        size_t inner_indent = indent + 4;
        char inner_buf[260];
        size_t n = 0;
        for (size_t i = 0; i < indent && n < sizeof(inner_buf); i++) inner_buf[n++] = indent_buf[i];
        for (int i = 0; i < 4 && n < sizeof(inner_buf); i++) inner_buf[n++] = ' ';
        /* current line (E.cy) should be inner indent only; next line should be base indent + } */
        line_insert_str(&E.lines[E.cy], E.cx, inner_buf + indent, 4);
        E.cx = inner_indent;
        /* move the } (which is at end of current line content after split) to a new line below */
        /* Actually after split, line E.cy contains "" + indent + "}"? Wait - we split at E.cx which was between { and } */
        /* So right side was "}" and we inserted it as line E.cy+1 content, then trimmed E.cy-1. */
        /* Then we added indent to E.cy. So E.cy currently = indent + "}" */
        /* We want: E.cy = indent+4 spaces, E.cy+1 = indent + "}" */
        Line *cur = &E.lines[E.cy];
        /* cur currently has: indent + "}" (and we appended 4 spaces after indent) => indent + 4spaces + "}" */
        /* Remove the trailing "}" from cur */
        if (cur->len > 0 && cur->data[cur->len - 1] == '}') {
            cur->len--;
            cur->data[cur->len] = '\0';
            /* insert new line below with base indent + } */
            char closing[260];
            size_t m = 0;
            for (size_t i = 0; i < indent && m < sizeof(closing)-2; i++) closing[m++] = indent_buf[i];
            closing[m++] = '}';
            closing[m] = '\0';
            editor_insert_line(E.cy + 1, closing, m);
        }
    }

    E.dirty = 1;
    preferred_col = -1;
}

static void backspace(void) {
    clamp_cursor();
    if (has_selection()) { undo_push(); editor_delete_selection(); return; }
    undo_push();
    if (E.cx > 0) {
        size_t prev = utf8_prev(E.lines[E.cy].data, E.lines[E.cy].len, E.cx);
        line_delete_range(&E.lines[E.cy], prev, E.cx - prev);
        E.cx = prev;
        E.dirty = 1;
        preferred_col = -1;
        return;
    }
    if (E.cy > 0) {
        Line *prev = &E.lines[E.cy - 1];
        Line *cur = &E.lines[E.cy];
        size_t prev_len = prev->len;
        line_ensure(prev, prev->len + cur->len + 1);
        if (cur->len > 0) {
            memcpy(prev->data + prev->len, cur->data, cur->len);
            prev->len += cur->len;
            prev->data[prev->len] = '\0';
        }
        editor_delete_line(E.cy);
        E.cy--;
        E.cx = prev_len;
        E.dirty = 1;
        preferred_col = -1;
    }
}

static void delete_forward(void) {
    clamp_cursor();
    if (has_selection()) { undo_push(); editor_delete_selection(); return; }
    undo_push();
    Line *l = &E.lines[E.cy];
    if (E.cx < l->len) {
        size_t next = utf8_next(l->data, l->len, E.cx);
        line_delete_range(l, E.cx, next - E.cx);
        E.dirty = 1;
        preferred_col = -1;
        return;
    }
    if (E.cy + 1 < E.count) {
        Line *next = &E.lines[E.cy + 1];
        line_ensure(l, l->len + next->len + 1);
        if (next->len > 0) {
            memcpy(l->data + l->len, next->data, next->len);
            l->len += next->len;
            l->data[l->len] = '\0';
        }
        editor_delete_line(E.cy + 1);
        E.dirty = 1;
        preferred_col = -1;
    }
}

static int is_word_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static void move_left(int shift) {
    start_selection_if_needed(shift);
    clamp_cursor();
    if (E.cx > 0) E.cx = utf8_prev(E.lines[E.cy].data, E.lines[E.cy].len, E.cx);
    else if (E.cy > 0) { E.cy--; E.cx = E.lines[E.cy].len; }
    preferred_col = -1;
    if (!shift) clear_selection();
}
static void move_right(int shift) {
    start_selection_if_needed(shift);
    clamp_cursor();
    if (E.cx < E.lines[E.cy].len) E.cx = utf8_next(E.lines[E.cy].data, E.lines[E.cy].len, E.cx);
    else if (E.cy + 1 < E.count) { E.cy++; E.cx = 0; }
    preferred_col = -1;
    if (!shift) clear_selection();
}
static int current_display_col(void) {
    clamp_cursor();
    return col_to_x(&E.lines[E.cy], E.cx);
}

static void move_up(int shift) {
    start_selection_if_needed(shift);
    if (preferred_col < 0) preferred_col = current_display_col();
    if (E.cy > 0) {
        E.cy--;
        E.cx = x_to_col(&E.lines[E.cy], preferred_col);
    }
    if (!shift) clear_selection();
}
static void move_down(int shift) {
    start_selection_if_needed(shift);
    if (preferred_col < 0) preferred_col = current_display_col();
    if (E.cy + 1 < E.count) {
        E.cy++;
        E.cx = x_to_col(&E.lines[E.cy], preferred_col);
    }
    if (!shift) clear_selection();
}
static void move_home(int shift) {
    start_selection_if_needed(shift);
    clamp_cursor();
    Line *l = &E.lines[E.cy];
    size_t first = 0;
    while (first < l->len && (l->data[first] == ' ' || l->data[first] == '\t')) first++;
    if (E.cx == first) E.cx = 0;
    else E.cx = first;
    preferred_col = -1;
    if (!shift) clear_selection();
}
static void move_end(int shift) {
    start_selection_if_needed(shift);
    clamp_cursor();
    E.cx = E.lines[E.cy].len;
    preferred_col = -1;
    if (!shift) clear_selection();
}
static void move_word_left(int shift) {
    start_selection_if_needed(shift);
    clamp_cursor();
    if (E.cx == 0) {
        if (E.cy > 0) { E.cy--; E.cx = E.lines[E.cy].len; }
    } else {
        Line *l = &E.lines[E.cy];
        size_t x = E.cx;
        while (x > 0 && !is_word_char(l->data[x-1])) x--;
        while (x > 0 && is_word_char(l->data[x-1])) x--;
        E.cx = x;
    }
    preferred_col = -1;
    if (!shift) clear_selection();
}
static void move_word_right(int shift) {
    start_selection_if_needed(shift);
    clamp_cursor();
    Line *l = &E.lines[E.cy];
    size_t x = E.cx;
    if (x >= l->len) {
        if (E.cy + 1 < E.count) { E.cy++; E.cx = 0; preferred_col = -1; if (!shift) clear_selection(); return; }
    } else {
        while (x < l->len && is_word_char(l->data[x])) x++;
        while (x < l->len && !is_word_char(l->data[x])) x++;
        E.cx = x;
    }
    preferred_col = -1;
    if (!shift) clear_selection();
}

static void page_up(int shift) {
    int text_h = win_h - status_h - pad * 2;
    int lines = text_h / font_h;
    if (lines < 1) lines = 1;
    start_selection_if_needed(shift);
    if (preferred_col < 0) preferred_col = current_display_col();
    for (int i = 0; i < lines; i++) {
        if (E.cy == 0) break;
        E.cy--;
    }
    E.cx = x_to_col(&E.lines[E.cy], preferred_col);
    if (!shift) clear_selection();
}
static void page_down(int shift) {
    int text_h = win_h - status_h - pad * 2;
    int lines = text_h / font_h;
    if (lines < 1) lines = 1;
    start_selection_if_needed(shift);
    if (preferred_col < 0) preferred_col = current_display_col();
    for (int i = 0; i < lines; i++) {
        if (E.cy + 1 >= E.count) break;
        E.cy++;
    }
    E.cx = x_to_col(&E.lines[E.cy], preferred_col);
    if (!shift) clear_selection();
}

static int editor_save_to(const char *path) {
    if (backup_on_save) {
        /* simple backup: write to .bak once per save when original exists */
        char bak[1100];
        char bak_tmp[1200];
        snprintf(bak, sizeof(bak), "%s.bak", path);
        int tmp_len = snprintf(bak_tmp, sizeof(bak_tmp), "%s.tmp.XXXXXX", bak);
        if (tmp_len < 0 || (size_t)tmp_len >= sizeof(bak_tmp)) return -1;
        FILE *in = fopen(path, "r");
        if (in) {
            int backup_fd = mkstemp(bak_tmp);
            FILE *out = backup_fd >= 0 ? fdopen(backup_fd, "w") : NULL;
            if (out) {
                char buf[4096];
                size_t n;
                int failed = 0;
                while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
                    if (fwrite(buf, 1, n, out) != n) {
                        failed = 1;
                        break;
                    }
                    if (n < sizeof(buf)) break;
                }
                if (ferror(in)) failed = 1;
                if (fclose(out) != 0) failed = 1;
                if (fclose(in) != 0) failed = 1;
                if (failed || rename(bak_tmp, bak) != 0) unlink(bak_tmp);
            } else {
                if (backup_fd >= 0) close(backup_fd);
                unlink(bak_tmp);
                fclose(in);
            }
        }
    }

    /* atomic save: write temp file then rename */
    char tmp[2048];
    int tmp_len = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
    if (tmp_len < 0 || (size_t)tmp_len >= sizeof(tmp)) return -1;
    struct stat st;
    int has_st = (stat(path, &st) == 0);
    int tmp_fd = mkstemp(tmp);
    FILE *f = tmp_fd >= 0 ? fdopen(tmp_fd, "w") : NULL;
    if (!f) {
        if (tmp_fd >= 0) { close(tmp_fd); unlink(tmp); }
        /* no permission to create temp file; sudo fallback via local temp + cat>target */
        char ltmp[] = "/tmp/gcte-XXXXXX";
        int local_fd = mkstemp(ltmp);
        FILE *tf = local_fd >= 0 ? fdopen(local_fd, "w") : NULL;
        if (!tf) { if (local_fd >= 0) close(local_fd); unlink(ltmp); return -1; }
        for (size_t i2=0;i2<E.count;i2++) {
            if (E.lines[i2].len) fwrite(E.lines[i2].data,1,E.lines[i2].len,tf);
            if (i2+1 < E.count) fputc('\n', tf);
        }
        if (fclose(tf)!=0) { unlink(ltmp); return -1; }
        char safepath[1100]; size_t j=0;
        for (size_t i=0; path[i] && j+4 < sizeof(safepath); i++) {
            if (path[i]=='\'') { safepath[j++]='\''; safepath[j++]='\\'; safepath[j++]='\''; safepath[j++]='\''; }
            else safepath[j++]=path[i];
        }
        safepath[j]='\0';
        char safetmp[1200]; j=0;
        for (size_t i=0; ltmp[i] && j+4 < sizeof(safetmp); i++) {
            if (ltmp[i]=='\'') { safetmp[j++]='\''; safetmp[j++]='\\'; safetmp[j++]='\''; safetmp[j++]='\''; }
            else safetmp[j++]=ltmp[i];
        }
        safetmp[j]='\0';
        char cmd[2400];
        int cmd_length = snprintf(cmd, sizeof(cmd), "sudo sh -c \"cat '%s' > '%s'\"", safetmp, safepath);
        if (cmd_length < 0 || (size_t)cmd_length >= sizeof(cmd)) { unlink(ltmp); return -1; }
        int rc = system(cmd); unlink(ltmp);
        if (rc != 0) return -1;
        goto save_ok;
    }
    if (has_st && fchmod(fileno(f), st.st_mode & 07777) != 0) {
        fclose(f); unlink(tmp); return -1;
    }
    for (size_t i = 0; i < E.count; i++) {
        if (E.lines[i].len > 0 && fwrite(E.lines[i].data, 1, E.lines[i].len, f) != E.lines[i].len) { fclose(f); unlink(tmp); return -1; }
        if (i + 1 < E.count && fputc('\n', f) == EOF) { fclose(f); unlink(tmp); return -1; }
    }
    if (fflush(f) != 0) { fclose(f); unlink(tmp); return -1; }
    /* best-effort fsync */
    int fd = fileno(f);
    if (fd >= 0) fsync(fd);
    if (fclose(f) != 0) { unlink(tmp); return -1; }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        /* permission fallback: local temp + sudo cat>target (preserve inode/mode) */
        char ltmp[] = "/tmp/gcte-XXXXXX";
        int local_fd = mkstemp(ltmp);
        FILE *tf = local_fd >= 0 ? fdopen(local_fd, "w") : NULL;
        if (!tf) { if (local_fd >= 0) close(local_fd); unlink(ltmp); return -1; }
        for (size_t i2=0;i2<E.count;i2++) {
            if (E.lines[i2].len) fwrite(E.lines[i2].data,1,E.lines[i2].len,tf);
            if (i2+1 < E.count) fputc('\n', tf);
        }
        if (fclose(tf)!=0) { unlink(ltmp); return -1; }
        char safepath[1100]; size_t j=0;
        for (size_t i=0; path[i] && j+4 < sizeof(safepath); i++) {
            if (path[i]=='\'') { safepath[j++]='\''; safepath[j++]='\\'; safepath[j++]='\''; safepath[j++]='\''; }
            else safepath[j++]=path[i];
        }
        safepath[j]='\0';
        char safetmp[1200]; j=0;
        for (size_t i=0; ltmp[i] && j+4 < sizeof(safetmp); i++) {
            if (ltmp[i]=='\'') { safetmp[j++]='\''; safetmp[j++]='\\'; safetmp[j++]='\''; safetmp[j++]='\''; }
            else safetmp[j++]=ltmp[i];
        }
        safetmp[j]='\0';
        char cmd[2400];
        int cmd_length = snprintf(cmd, sizeof(cmd), "sudo sh -c \"cat '%s' > '%s'\"", safetmp, safepath);
        if (cmd_length < 0 || (size_t)cmd_length >= sizeof(cmd)) { unlink(ltmp); return -1; }
        int rc = system(cmd); unlink(ltmp);
        if (rc != 0) return -1;
    }

save_ok:
    set_filename(path);
    E.dirty = 0;
    set_status(gnuchan_lang_t("te_saved"));
    update_window_title();
    recent_add(E.filename);
    return 0;
}

static int editor_save(void) {
    return editor_save_to(E.filename);
}

static int editor_open(const char *path) {
    FILE *f = fopen(path, "r");
    FILE *pp = NULL;
    if (!f) {
        if (access(path, F_OK) == 0) {
            char safepath[1100]; size_t j=0;
            for (size_t i=0; path[i] && j+4 < sizeof(safepath); i++) {
                if (path[i]=='\'') { safepath[j++]='\''; safepath[j++]='\\'; safepath[j++]='\''; safepath[j++]='\''; }
                else safepath[j++]=path[i];
            }
            safepath[j]='\0';
            char cmd[1400]; snprintf(cmd,sizeof(cmd),"sudo cat '%s'", safepath);
            pp = popen(cmd, "r");
            if (!pp) return -1;
            f = pp;
        } else {
            return -1;
        }
    }
    Editor previous = E;
    memset(&E, 0, sizeof(E));

    char *line = NULL;
    size_t cap = 256;
    size_t len = 0;
    line = xmalloc(cap);
    int saw_any = 0;
    int ended_with_newline = 0;
    char buf[4096];
    ssize_t nread;
    while ((nread = (ssize_t)fread(buf, 1, sizeof(buf), f)) > 0) {
        saw_any = 1;
        for (ssize_t i = 0; i < nread; i++) {
            char c = buf[i];
            if (c == '\n') {
                editor_insert_line(E.count, line, len);
                len = 0;
                ended_with_newline = 1;
            } else if (c == '\r') {
            } else {
                ended_with_newline = 0;
                if (len + 2 > cap) { cap *= 2; line = xrealloc(line, cap); }
                line[len++] = c;
            }
        }
    }
    if (len > 0 || E.count == 0) {
        if (saw_any) editor_insert_line(E.count, line, len);
        else editor_insert_line(0, "", 0);
    }
    if (ended_with_newline) editor_insert_line(E.count, "", 0);
    if (E.count == 0) editor_insert_line(0, "", 0);
    free(line);
    int read_failed = ferror(f);
    if (pp) {
        if (pclose(pp) != 0) read_failed = 1;
    } else if (fclose(f) != 0) {
        read_failed = 1;
    }
    if (read_failed) {
        for (size_t i = 0; i < E.count; i++) free(E.lines[i].data);
        free(E.lines);
        E = previous;
        return -1;
    }
    for (size_t i = 0; i < previous.count; i++) free(previous.lines[i].data);
    free(previous.lines);
    for (size_t i = 0; i < undo_len; i++) snapshot_free(&undo_stack[i]);
    for (size_t i = 0; i < redo_len; i++) snapshot_free(&redo_stack[i]);
    undo_len = 0; redo_len = 0;
    set_filename(path);
    E.dirty = 0; E.cx = 0; E.cy = 0; E.scroll_x = 0; E.scroll_y = 0;
    set_status(gnuchan_lang_t("te_opened"));
    update_window_title();
    recent_add(E.filename);
    return 0;
}

static int strncasecmp_local(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (tolower(ca) != tolower(cb)) return 1;
    }
    return 0;
}

static int match_at(const char *hay, size_t hay_len, size_t pos, const char *needle, size_t nlen) {
    if (pos + nlen > hay_len) return 0;
    if (case_sensitive_search) return memcmp(hay + pos, needle, nlen) == 0;
    return strncasecmp_local(hay + pos, needle, nlen) == 0;
}

static void editor_find_next(const char *needle) {
    if (!needle || !needle[0]) return;
    size_t nlen = strlen(needle);
    size_t start_y = E.cy;
    size_t start_x = E.cx + 1;
    for (size_t pass = 0; pass < 2; pass++) {
        size_t y_begin = (pass == 0) ? start_y : 0;
        size_t y_end = (pass == 0) ? E.count : start_y + 1;
        for (size_t y = y_begin; y < y_end; y++) {
            Line *l = &E.lines[y];
            size_t x_begin = (pass == 0 && y == start_y) ? start_x : 0;
            if (x_begin > l->len) x_begin = l->len;
            if (l->len >= nlen) {
                for (size_t x = x_begin; x + nlen <= l->len; x++) {
                    if (match_at(l->data, l->len, x, needle, nlen)) {
                        E.cy = y; E.cx = x + nlen; E.sel_cy = y; E.sel_cx = x; E.has_sel = 1;
                        set_status(gnuchan_lang_t("te_found"));
                        return;
                    }
                }
            }
        }
    }
    set_status(gnuchan_lang_t("te_not_found"));
}

static void editor_find_prev(const char *needle) {
    if (!needle || !needle[0]) return;
    size_t nlen = strlen(needle);
    ssize_t start_y = (ssize_t)E.cy;
    ssize_t start_x = (ssize_t)E.cx - 1;
    for (int pass = 0; pass < 2; pass++) {
        ssize_t y_begin = (pass == 0) ? start_y : (ssize_t)E.count - 1;
        ssize_t y_end = (pass == 0) ? -1 : start_y - 1;
        for (ssize_t y = y_begin; y > y_end; y--) {
            Line *l = &E.lines[y];
            ssize_t x_begin = (pass == 0 && y == start_y) ? start_x : (ssize_t)l->len - (ssize_t)nlen;
            if (x_begin > (ssize_t)l->len - (ssize_t)nlen) x_begin = (ssize_t)l->len - (ssize_t)nlen;
            for (ssize_t x = x_begin; x >= 0; x--) {
                if ((size_t)x + nlen <= l->len && match_at(l->data, l->len, (size_t)x, needle, nlen)) {
                    E.cy = (size_t)y; E.cx = (size_t)x + nlen; E.sel_cy = (size_t)y; E.sel_cx = (size_t)x; E.has_sel = 1;
                    set_status(gnuchan_lang_t("te_found"));
                    return;
                }
            }
        }
    }
    set_status(gnuchan_lang_t("te_not_found"));
}

static char *clipboard_text = NULL;
static size_t clipboard_len = 0;

static void clipboard_set(const char *text, size_t len) {
    free(clipboard_text);
    clipboard_text = xmalloc(len + 1);
    memcpy(clipboard_text, text, len);
    clipboard_text[len] = '\0';
    clipboard_len = len;
    XSetSelectionOwner(dpy, atom_clipboard, win, CurrentTime);
    XSetSelectionOwner(dpy, XA_PRIMARY, win, CurrentTime);
}

static void editor_delete_line_current(void);
static void editor_copy(void) {
    size_t len = 0;
    char *s = editor_get_selection(&len);
    int whole_line = 0;
    if (!s) {
        /* copy current line */
        clamp_cursor();
        Line *l = &E.lines[E.cy];
        size_t alloc = l->len + 2;
        s = xmalloc(alloc);
        memcpy(s, l->data, l->len);
        s[l->len] = '\n';
        s[l->len + 1] = '\0';
        len = l->len + 1;
        whole_line = 1;
    }
    clipboard_set(s, len);
    free(s);
    set_status(gnuchan_lang_t(whole_line ? "te_line_copied" : "te_copied"));
}

static void editor_cut(void) {
    if (!has_selection()) {
        /* cut current line */
        clamp_cursor();
        size_t len = 0;
        Line *l = &E.lines[E.cy];
        size_t alloc = l->len + 2;
        char *s = xmalloc(alloc);
        memcpy(s, l->data, l->len);
        s[l->len] = '\n';
        s[l->len + 1] = '\0';
        len = l->len + 1;
        clipboard_set(s, len);
        free(s);
        editor_delete_line_current();
        set_status(gnuchan_lang_t("te_line_cut"));
        return;
    }
    editor_copy();
    editor_delete_selection();
    set_status(gnuchan_lang_t("te_cut"));
}

static void editor_paste_text(const char *s, size_t len) {
    if (!s || len == 0) return;
    insert_text(s, len);
}

static void request_clipboard(void) {
    Atom sel = atom_clipboard;
    Window owner = XGetSelectionOwner(dpy, sel);
    if (owner == None) { sel = XA_PRIMARY; owner = XGetSelectionOwner(dpy, sel); }
    if (owner == None) { set_status(gnuchan_lang_t("te_clipboard_empty")); return; }
    if (owner == win) {
        if (clipboard_text) editor_paste_text(clipboard_text, clipboard_len);
        return;
    }
    XConvertSelection(dpy, sel, atom_utf8, atom_xsel, win, CurrentTime);
}

static void handle_selection_request(XSelectionRequestEvent *req) {
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xselection.type = SelectionNotify;
    ev.xselection.display = req->display;
    ev.xselection.requestor = req->requestor;
    ev.xselection.selection = req->selection;
    ev.xselection.target = req->target;
    ev.xselection.property = None;
    ev.xselection.time = req->time;

    if (!clipboard_text) {
        XSendEvent(dpy, req->requestor, False, 0, &ev);
        return;
    }

    if (req->target == atom_targets) {
        Atom targets[4] = { atom_targets, atom_utf8, atom_text, XA_STRING };
        XChangeProperty(dpy, req->requestor, req->property, XA_ATOM, 32, PropModeReplace,
                        (unsigned char*)targets, 4);
        ev.xselection.property = req->property;
    } else if (req->target == atom_utf8 || req->target == atom_text || req->target == XA_STRING) {
        XChangeProperty(dpy, req->requestor, req->property, req->target, 8, PropModeReplace,
                        (unsigned char*)clipboard_text, (int)clipboard_len);
        ev.xselection.property = req->property;
    } else {
        /* unsupported */
    }
    XSendEvent(dpy, req->requestor, False, 0, &ev);
}

static void handle_selection_notify(XSelectionEvent *sev) {
    if (sev->property == None) return;
    Atom actual_type;
    int actual_format;
    unsigned long nitems, bytes_after;
    unsigned char *data = NULL;
    /* Clipboard owners are external processes; cap the transfer so a malformed
       or enormous selection cannot force an unbounded allocation here. */
    int r = XGetWindowProperty(dpy, win, atom_xsel, 0, 1024L * 1024L, True, AnyPropertyType,
                               &actual_type, &actual_format, &nitems, &bytes_after, &data);
    if (r == Success && data) {
        if (actual_format == 8 && nitems > 0 && bytes_after == 0 &&
            nitems <= 4UL * 1024UL * 1024UL) {
            editor_paste_text((const char*)data, (size_t)nitems);
            set_status(gnuchan_lang_t("te_pasted"));
        }
        XFree(data);
    }
}

static void update_gutter_width(void) {
    if (!show_line_numbers) { gutter_w = pad; return; }
    int digits = 1;
    size_t n = E.count;
    while (n >= 10) { n /= 10; digits++; }
    if (digits < 3) digits = 3;
    gutter_w = pad + digits * font_w + pad;
}

static void ensure_scroll(void) {
    update_gutter_width();
    int text_h = win_h - status_h - pad * 2;
    int text_w = win_w - gutter_w - pad * 2 - 10;
    if (text_h < font_h) text_h = font_h;
    if (text_w < font_w) text_w = font_w;
    size_t visible_lines = (size_t)(text_h / font_h);
    size_t visible_cols = (size_t)(text_w / font_w);
    if (visible_lines < 1) visible_lines = 1;
    if (visible_cols < 1) visible_cols = 1;

    if (E.cy < E.scroll_y) E.scroll_y = E.cy;
    if (E.cy >= E.scroll_y + visible_lines) E.scroll_y = E.cy - visible_lines + 1;

    int cur_col = col_to_x(&E.lines[E.cy], E.cx);
    int scroll_col = (int)E.scroll_x; /* scroll_x stored as display column */
    if (cur_col < scroll_col) E.scroll_x = (size_t)cur_col;
    if (cur_col >= scroll_col + (int)visible_cols) E.scroll_x = (size_t)(cur_col - (int)visible_cols + 1);
}

static int pos_in_selection(size_t y, size_t x) {
    if (!has_selection()) return 0;
    size_t sy,sx,ey,ex; sel_normalize(&sy,&sx,&ey,&ex);
    if (y < sy || y > ey) return 0;
    if (sy == ey) return (x >= sx && x < ex);
    if (y == sy) return x >= sx;
    if (y == ey) return x < ex;
    return 1; /* middle line fully selected */
}

static int is_c_file(void) {
    const char *ext = strrchr(E.filename, '.');
    if (!ext) return 0;
    return strcmp(ext, ".c") == 0 || strcmp(ext, ".h") == 0 ||
           strcmp(ext, ".cpp") == 0 || strcmp(ext, ".cc") == 0 ||
           strcmp(ext, ".hpp") == 0 || strcmp(ext, ".x") == 0;
}

static int is_kw(const char *s, size_t len) {
    static const char *kws[] = {
        "if","else","for","while","do","switch","case","default","break","continue","return",
        "goto","sizeof","struct","union","enum","typedef","static","extern","const","volatile",
        "inline","restrict","_Bool","_Alignof","_Alignas","_Static_assert","NULL","true","false",
        NULL
    };
    for (int i = 0; kws[i]; i++) {
        if (strlen(kws[i]) == len && memcmp(s, kws[i], len) == 0) return 1;
    }
    return 0;
}

static int is_type_kw(const char *s, size_t len) {
    static const char *kws[] = {
        "void","char","short","int","long","float","double","signed","unsigned",
        "size_t","ssize_t","uint8_t","uint16_t","uint32_t","uint64_t",
        "int8_t","int16_t","int32_t","int64_t","FILE","bool",
        NULL
    };
    for (int i = 0; kws[i]; i++) {
        if (strlen(kws[i]) == len && memcmp(s, kws[i], len) == 0) return 1;
    }
    return 0;
}

typedef enum { HL_NORMAL=0, HL_KW, HL_TYPE, HL_STR, HL_NUM, HL_COMMENT, HL_PREPROC } HL;

static void highlight_line(const Line *l, unsigned char *hl, int in_comment) {
    /* hl array must be l->len bytes */
    memset(hl, HL_NORMAL, l->len);
    size_t i = 0;

    /* preprocessor */
    size_t j = 0;
    while (j < l->len && (l->data[j] == ' ' || l->data[j] == '\t')) j++;
    if (j < l->len && l->data[j] == '#') {
        for (size_t k = 0; k < l->len; k++) hl[k] = HL_PREPROC;
        /* still allow strings/numbers inside? keep simple: all preproc */
        return;
    }

    if (in_comment) {
        while (i < l->len) {
            hl[i] = HL_COMMENT;
            if (i + 1 < l->len && l->data[i] == '*' && l->data[i+1] == '/') {
                hl[i+1] = HL_COMMENT;
                i += 2;
                in_comment = 0;
                break;
            }
            i++;
        }
    }

    while (i < l->len) {
        char c = l->data[i];
        char n = (i + 1 < l->len) ? l->data[i+1] : '\0';

        if (c == '/' && n == '/') {
            for (size_t k = i; k < l->len; k++) hl[k] = HL_COMMENT;
            break;
        }
        if (c == '/' && n == '*') {
            hl[i] = HL_COMMENT; hl[i+1] = HL_COMMENT;
            i += 2;
            while (i < l->len) {
                hl[i] = HL_COMMENT;
                if (i + 1 < l->len && l->data[i] == '*' && l->data[i+1] == '/') {
                    hl[i+1] = HL_COMMENT; i += 2; break;
                }
                i++;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            char quote = c;
            hl[i++] = HL_STR;
            while (i < l->len) {
                hl[i] = HL_STR;
                if (l->data[i] == '\\' && i + 1 < l->len) { hl[i+1] = HL_STR; i += 2; continue; }
                if (l->data[i] == quote) { i++; break; }
                i++;
            }
            continue;
        }
        if (isdigit((unsigned char)c) || (c == '.' && isdigit((unsigned char)n))) {
            while (i < l->len && (isalnum((unsigned char)l->data[i]) || l->data[i]=='.' || l->data[i]=='x' || l->data[i]=='X')) {
                hl[i++] = HL_NUM;
            }
            continue;
        }
        if (isalpha((unsigned char)c) || c == '_') {
            size_t start = i;
            while (i < l->len && (isalnum((unsigned char)l->data[i]) || l->data[i]=='_')) i++;
            size_t wlen = i - start;
            int kind = HL_NORMAL;
            if (is_kw(l->data + start, wlen)) kind = HL_KW;
            else if (is_type_kw(l->data + start, wlen)) kind = HL_TYPE;
            if (kind != HL_NORMAL) for (size_t k = start; k < i; k++) hl[k] = (unsigned char)kind;
            continue;
        }
        i++;
    }
}

static int line_starts_in_comment(size_t upto) {
    /* compute whether line 'upto' starts inside a block comment */
    int in_comment = 0;
    for (size_t li = 0; li < upto && li < E.count; li++) {
        Line *l = &E.lines[li];
        for (size_t i = 0; i < l->len; i++) {
            char c = l->data[i];
            char n = (i + 1 < l->len) ? l->data[i+1] : '\0';
            if (in_comment) {
                if (c == '*' && n == '/') { in_comment = 0; i++; }
            } else {
                if (c == '/' && n == '/') break;
                if (c == '/' && n == '*') { in_comment = 1; i++; }
                else if (c == '"' || c == '\'') {
                    char q = c; i++;
                    while (i < l->len) {
                        if (l->data[i] == '\\' && i + 1 < l->len) { i += 2; continue; }
                        if (l->data[i] == q) break;
                        i++;
                    }
                }
            }
        }
    }
    return in_comment;
}

static XftColor *hl_xft_color(unsigned char h) {
    switch (h) {
        case HL_KW: return &xft_kw;
        case HL_TYPE: return &xft_type;
        case HL_STR: return &xft_str;
        case HL_NUM: return &xft_num;
        case HL_COMMENT: return &xft_comment;
        case HL_PREPROC: return &xft_preproc;
        default: return &xft_fg;
    }
}

static int find_matching_bracket(size_t cy, size_t cx, size_t *out_y, size_t *out_x) {
    if (cy >= E.count) return 0;
    Line *l = &E.lines[cy];
    if (cx >= l->len) return 0;
    char c = l->data[cx];
    char match = 0;
    int dir = 0;
    if (c == '(') { match = ')'; dir = 1; }
    else if (c == '[') { match = ']'; dir = 1; }
    else if (c == '{') { match = '}'; dir = 1; }
    else if (c == ')') { match = '('; dir = -1; }
    else if (c == ']') { match = '['; dir = -1; }
    else if (c == '}') { match = '{'; dir = -1; }
    else return 0;

    int depth = 0;
    if (dir == 1) {
        for (size_t y = cy; y < E.count; y++) {
            Line *ln = &E.lines[y];
            size_t x = (y == cy) ? cx : 0;
            for (; x < ln->len; x++) {
                char ch = ln->data[x];
                if (ch == c) depth++;
                else if (ch == match) { depth--; if (depth == 0) { *out_y = y; *out_x = x; return 1; } }
            }
        }
    } else {
        for (ssize_t y = (ssize_t)cy; y >= 0; y--) {
            Line *ln = &E.lines[y];
            ssize_t start = (y == (ssize_t)cy) ? (ssize_t)cx : (ssize_t)ln->len - 1;
            for (ssize_t x = start; x >= 0; x--) {
                char ch = ln->data[x];
                if (ch == c) depth++;
                else if (ch == match) { depth--; if (depth == 0) { *out_y = (size_t)y; *out_x = (size_t)x; return 1; } }
            }
        }
    }
    return 0;
}

static void draw_text(void) {
    XClearWindow(dpy, win);
    ensure_scroll();

    int text_x0 = gutter_w;
    int text_h = win_h - status_h - pad * 2;
    if (text_h < font_h) text_h = font_h;
    size_t visible_lines = (size_t)(text_h / font_h);
    if (visible_lines < 1) visible_lines = 1;
    int scrollbar_w = 10;
    int max_cols = (win_w - text_x0 - pad - scrollbar_w) / font_w;
    if (max_cols < 0) max_cols = 0;

    /* gutter background */
    XSetForeground(dpy, gc, col_gutter_bg);
    XFillRectangle(dpy, win, gc, 0, 0, gutter_w, win_h - status_h);

    for (size_t i = 0; i < visible_lines; i++) {
        size_t li = E.scroll_y + i;
        int y = pad + (int)i * font_h;
        int ytext = y + font_ascent;

        /* line number */
        if (show_line_numbers) {
            char lnbuf[32];
            if (li < E.count) snprintf(lnbuf, sizeof(lnbuf), "%zu", li + 1);
            else lnbuf[0] = '\0';
            int lnlen = (int)strlen(lnbuf);
            int lnx = gutter_w - pad - lnlen * font_w;
            if (lnx < 2) lnx = 2;
            if (lnbuf[0]) XftDrawStringUtf8(xft_draw, &xft_gutter_fg, font, lnx, ytext, (const FcChar8*)lnbuf, lnlen);
        }

        if (li >= E.count) continue;
        Line *l = &E.lines[li];

        /* current line highlight */
        if (li == E.cy && mode == MODE_NORMAL && !has_selection()) {
            XSetForeground(dpy, gc, col_curline);
            XFillRectangle(dpy, win, gc, text_x0, y, win_w - text_x0, font_h);
        }

        unsigned char *hl = NULL;
        if (is_c_file() && l->len > 0) {
            hl = (unsigned char*)xmalloc(l->len);
            int in_com = line_starts_in_comment(li);
            highlight_line(l, hl, in_com);
        }

        int xcol = 0;
        size_t j = 0;
        while (j <= l->len) {
            int is_eol = (j == l->len);
            int char_w = 1;
            size_t next_j = j + 1;
            if (!is_eol) {
                unsigned char c = (unsigned char)l->data[j];
                if (c == '\t') { char_w = tab_width - (xcol % tab_width); next_j = j + 1; }
                else { next_j = utf8_next(l->data, l->len, j); char_w = 1; }
            }

            int draw_xcol = xcol - (int)E.scroll_x;
            for (int k = 0; k < char_w; k++) {
                int cell_xcol = draw_xcol + k;
                if (cell_xcol < 0 || cell_xcol >= max_cols) continue;
                int px = text_x0 + pad + cell_xcol * font_w;
                int selected = (!is_eol && pos_in_selection(li, j));
                if (is_eol && has_selection()) {
                    size_t sy,sx,ey,ex; sel_normalize(&sy,&sx,&ey,&ex);
                    if (li >= sy && li < ey && k == 0) selected = 1;
                }

                if (selected) {
                    XSetForeground(dpy, gc, col_sel_bg);
                    XFillRectangle(dpy, win, gc, px, y, font_w, font_h);
                }

                if (!is_eol) {
                    unsigned char c = (unsigned char)l->data[j];
                    if (c == '\t') {
                        if (show_whitespace && k == 0) {
                            XSetForeground(dpy, gc, col_gutter_fg);
                            XDrawLine(dpy, win, gc, px + 2, y + font_h/2, px + font_w*char_w - 3, y + font_h/2);
                        }
                    } else if (k == 0) {
                        if (show_whitespace && c == ' ') {
                            XSetForeground(dpy, gc, col_gutter_fg);
                            XDrawPoint(dpy, win, gc, px + font_w/2, y + font_h/2 + 1);
                        } else {
                            XftColor *fgc = &xft_fg;
                            if (hl && !selected) fgc = hl_xft_color(hl[j]);
                            XftDrawStringUtf8(xft_draw, selected ? &xft_sel_fg : fgc, font, px, ytext,
                                              (const FcChar8*)(l->data + j), (int)(next_j - j));
                        }
                    }
                }
            }

            if (is_eol) break;
            xcol += char_w;
            j = next_j;
        }
        free(hl);
    }

    /* cursor */
    clamp_cursor();
    if (E.cy >= E.scroll_y && E.cy < E.scroll_y + visible_lines) {
        int cur_col = col_to_x(&E.lines[E.cy], E.cx) - (int)E.scroll_x;
        if (cur_col >= 0 && cur_col <= max_cols) {
            int cx_screen = text_x0 + pad + cur_col * font_w;
            int cy_screen = pad + (int)(E.cy - E.scroll_y) * font_h;
            XSetForeground(dpy, gc, col_cursor);
            XFillRectangle(dpy, win, gc, cx_screen, cy_screen, 2, font_h);
        }
    }

    /* matching bracket highlight */
    {
        size_t my, mx;
        if (find_matching_bracket(E.cy, E.cx, &my, &mx)) {
            if (my >= E.scroll_y && my < E.scroll_y + visible_lines) {
                int mcol = col_to_x(&E.lines[my], mx) - (int)E.scroll_x;
                if (mcol >= 0 && mcol <= max_cols) {
                    int bx = text_x0 + pad + mcol * font_w;
                    int by = pad + (int)(my - E.scroll_y) * font_h;
                    XSetForeground(dpy, gc, col_cursor);
                    XDrawRectangle(dpy, win, gc, bx, by, (unsigned)font_w - 1, (unsigned)font_h - 1);
                }
            }
        }
    }

    /* scrollbar */
    {
        int sbw = 10;
        int sbx = win_w - sbw;
        int sbh = win_h - status_h;
        if (sbh < 1) sbh = 1;
        XSetForeground(dpy, gc, col_gutter_bg);
        XFillRectangle(dpy, win, gc, sbx, 0, sbw, sbh);
        if (E.count > 0) {
            int visible_lines_i = (int)visible_lines;
            int thumb_h = (int)((double)visible_lines_i / (double)E.count * sbh);
            if (thumb_h < 20) thumb_h = 20;
            if (thumb_h > sbh) thumb_h = sbh;
            int max_scroll = (int)E.count - visible_lines_i;
            if (max_scroll < 1) max_scroll = 1;
            int thumb_y = (int)((double)E.scroll_y / (double)max_scroll * (sbh - thumb_h));
            if (thumb_y < 0) thumb_y = 0;
            if (thumb_y > sbh - thumb_h) thumb_y = sbh - thumb_h;
            XSetForeground(dpy, gc, col_sel_bg);
            if (thumb_h > 4)
                XFillRectangle(dpy, win, gc, sbx + 2, thumb_y + 2,
                               sbw - 4, thumb_h - 4);
            else
                XFillRectangle(dpy, win, gc, sbx + 2, thumb_y + 2,
                               sbw - 4, thumb_h);
        }
    }

    /* file browser overlay */
    if (mode == MODE_BROWSE) {
        int bw = win_w * 70 / 100; if (bw < 400) bw = win_w - 40; if (bw > win_w-20) bw = win_w-20;
        int bh = win_h * 70 / 100; if (bh < 200) bh = win_h - 60; if (bh > win_h-40) bh = win_h-40;
        int bx = (win_w - bw) / 2;
        int by = (win_h - bh) / 2;
        XSetForeground(dpy, gc, col_gutter_bg);
        XFillRectangle(dpy, win, gc, bx, by, bw, bh);
        XSetForeground(dpy, gc, col_gutter_fg);
        XDrawRectangle(dpy, win, gc, bx, by, bw, bh);
        char title[1300];
        snprintf(title,sizeof(title)," Open file: %s  (Enter=open  Backspace=up  Esc=cancel  Tab=path)", browse_dir);
        XSetForeground(dpy, gc, col_status_bg);
        XFillRectangle(dpy, win, gc, bx+1, by+1, bw-2, font_h+8);
        int tmax = (bw-16)/font_w; if(tmax<0) tmax=0;
        int tlen=(int)strlen(title); if(tlen>tmax) tlen=tmax;
        XftDrawStringUtf8(xft_draw, &xft_status_fg, font, bx+8, by+font_h+2, (const FcChar8*)title, tlen);
        int list_y = by + font_h + 14;
        int max_rows = (bh - (font_h + 20)) / font_h;
        if(max_rows < 1) max_rows = 1;
        if(browse_sel < browse_scroll) browse_scroll = browse_sel;
        if(browse_sel >= browse_scroll + max_rows) browse_scroll = browse_sel - max_rows + 1;
        if(browse_scroll < 0) browse_scroll = 0;
        for(int i=0;i<max_rows && (browse_scroll+i) < browse_count;i++){
            int idx = browse_scroll + i;
            BrowseEntry *en = &browse_entries[idx];
            int rowy = list_y + i*font_h;
            if(idx == browse_sel){
                XSetForeground(dpy, gc, col_sel_bg);
                XFillRectangle(dpy, win, gc, bx+4, rowy - font_h + 4, bw-8, font_h);
            }
            char line[400];
            snprintf(line,sizeof(line),"%s %s", en->is_dir?"[DIR]":"     ", en->name);
            int lmax=(bw-20)/font_w; if(lmax<0) lmax=0;
            int llen=(int)strlen(line); if(llen>lmax) llen=lmax;
            XftDrawStringUtf8(xft_draw, idx==browse_sel?&xft_sel_fg:&xft_fg, font, bx+10, rowy, (const FcChar8*)line, llen);
        }
    }

    /* status / prompt bar */
    int sy = win_h - status_h;
    XSetForeground(dpy, gc, mode == MODE_NORMAL ? col_status_bg : col_prompt_bg);
    XFillRectangle(dpy, win, gc, 0, sy, win_w, status_h);
    XSetForeground(dpy, gc, col_status_fg);

    char left[1200];
    if (mode == MODE_OPEN) {
        snprintf(left, sizeof(left), " %s: %s", gnuchan_lang_t("te_prompt_open"), prompt_buf);
    } else if (mode == MODE_SAVEAS) {
        snprintf(left, sizeof(left), " %s: %s", gnuchan_lang_t("te_prompt_save_as"), prompt_buf);
    } else if (mode == MODE_FIND) {
        snprintf(left, sizeof(left), " %s: %s", gnuchan_lang_t("te_prompt_find"), prompt_buf);
    } else if (mode == MODE_GOTO) {
        snprintf(left, sizeof(left), " %s: %s", gnuchan_lang_t("te_prompt_goto"), prompt_buf);
    } else if (mode == MODE_REPLACE) {
        snprintf(left, sizeof(left), " %s: %s", gnuchan_lang_t("te_prompt_replace"), prompt_buf);
    } else if (mode == MODE_CONFIRM) {
        snprintf(left, sizeof(left), " %.200s (%s/%s): %.200s", status_msg,
                 gnuchan_lang_t("te_yes"), gnuchan_lang_t("te_no"), prompt_buf);
    } else {
        char selinfo[64] = "";
        if (has_selection()) {
            size_t slen = 0; char *tmp = editor_get_selection(&slen); free(tmp);
            snprintf(selinfo, sizeof(selinfo), " %s:%zu", gnuchan_lang_t("te_sel"), slen);
        }
        snprintf(left, sizeof(left), " %.450s%s  %s %zu/%zu %s %zu%s  | %.160s",
                 E.filename, E.dirty ? " *" : "",
                 gnuchan_lang_t("te_ln"), E.cy + 1, E.count,
                 gnuchan_lang_t("te_col"), E.cx + 1, selinfo, status_msg);
    }
    int maxc = win_w / font_w - 1;
    if (maxc < 0) maxc = 0;
    int slen = (int)strlen(left);
    if (slen > maxc) slen = maxc;
    XftDrawStringUtf8(xft_draw, &xft_status_fg, font, 4, sy + status_h - 6, (const FcChar8*)left, slen);

    XFlush(dpy);
}

static void editor_new_file(void) {
    for (size_t i = 0; i < E.count; i++) free(E.lines[i].data);
    E.count = 0;
    editor_insert_line(0, "", 0);
    E.cx = E.cy = E.scroll_x = E.scroll_y = 0;
    clear_selection();
    strcpy(E.filename, "untitled.txt");
    E.dirty = 0;
    /* reset undo/redo */
    for (size_t i = 0; i < undo_len; i++) snapshot_free(&undo_stack[i]);
    for (size_t i = 0; i < redo_len; i++) snapshot_free(&redo_stack[i]);
    undo_len = 0; redo_len = 0;
    set_status(gnuchan_lang_t("te_new_file"));
    update_window_title();
}

static void editor_goto_line(size_t line_no) {
    if (line_no == 0) line_no = 1;
    if (line_no > E.count) line_no = E.count;
    E.cy = line_no - 1;
    E.cx = 0;
    clear_selection();
    ensure_scroll();
}

static void editor_delete_line_current(void) {
    clamp_cursor();
    undo_push();
    if (E.count == 1) {
        line_delete_range(&E.lines[0], 0, E.lines[0].len);
        E.cx = 0;
        E.dirty = 1;
        clear_selection();
        return;
    }
    editor_delete_line(E.cy);
    if (E.cy >= E.count) E.cy = E.count - 1;
    if (E.cx > E.lines[E.cy].len) E.cx = E.lines[E.cy].len;
    E.dirty = 1;
    clear_selection();
}

static void editor_duplicate_line(void) {
    clamp_cursor();
    undo_push();
    Line *l = &E.lines[E.cy];
    editor_insert_line(E.cy + 1, l->data, l->len);
    E.cy++;
    E.dirty = 1;
    clear_selection();
}

static void editor_trim_trailing_spaces(void) {
    undo_push();
    int changed = 0;
    for (size_t y = 0; y < E.count; y++) {
        Line *l = &E.lines[y];
        size_t n = l->len;
        while (n > 0 && (l->data[n-1] == ' ' || l->data[n-1] == '\t')) n--;
        if (n != l->len) { l->len = n; l->data[l->len] = '\0'; changed = 1; }
    }
    if (changed) { E.dirty = 1; clamp_cursor(); set_status(gnuchan_lang_t("te_trimmed")); }
    else set_status(gnuchan_lang_t("te_no_trailing"));
}

static void editor_join_lines(void) {
    clamp_cursor();
    if (E.cy + 1 >= E.count) return;
    undo_push();
    Line *cur = &E.lines[E.cy];
    Line *next = &E.lines[E.cy + 1];
    /* trim leading spaces of next line */
    size_t start = 0;
    while (start < next->len && (next->data[start] == ' ' || next->data[start] == '\t')) start++;
    size_t add = next->len - start;
    line_ensure(cur, cur->len + 1 + add + 1);
    if (cur->len > 0) cur->data[cur->len++] = ' ';
    if (add > 0) { memcpy(cur->data + cur->len, next->data + start, add); cur->len += add; }
    cur->data[cur->len] = '\0';
    editor_delete_line(E.cy + 1);
    E.dirty = 1;
    clear_selection();
}

static void editor_toggle_comment(void) {
    clamp_cursor();
    size_t sy = E.cy, ey = E.cy;
    if (has_selection()) {
        size_t sx, ex;
        sel_normalize(&sy,&sx,&ey,&ex);
        if (ey > sy && ex == 0) ey = ey - 1;
    }
    /* determine if all non-empty lines are commented */
    int all_commented = 1;
    for (size_t y = sy; y <= ey && y < E.count; y++) {
        Line *l = &E.lines[y];
        size_t i = 0; while (i < l->len && (l->data[i]==' '||l->data[i]=='\t')) i++;
        if (i >= l->len) continue;
        if (!(i + 1 < l->len && l->data[i]=='/' && l->data[i+1]=='/')) { all_commented = 0; break; }
    }
    undo_push();
    for (size_t y = sy; y <= ey && y < E.count; y++) {
        Line *l = &E.lines[y];
        size_t i = 0; while (i < l->len && (l->data[i]==' '||l->data[i]=='\t')) i++;
        if (all_commented) {
            if (i + 1 < l->len && l->data[i]=='/' && l->data[i+1]=='/') {
                size_t remove = 2;
                if (i + 2 < l->len && l->data[i+2]==' ') remove = 3;
                line_delete_range(l, i, remove);
                if (y == E.cy && E.cx > i) E.cx = (E.cx >= i+remove) ? E.cx-remove : i;
                if (y == E.sel_cy && E.has_sel && E.sel_cx > i) E.sel_cx = (E.sel_cx >= i+remove) ? E.sel_cx-remove : i;
            }
        } else {
            if (l->len == 0) continue;
            line_insert_str(l, i, "// ", 3);
            if (y == E.cy && E.cx >= i) E.cx += 3;
            if (y == E.sel_cy && E.has_sel && E.sel_cx >= i) E.sel_cx += 3;
        }
    }
    E.dirty = 1;
}

static void editor_indent_selection(int unindent) {
    clamp_cursor();
    int tw = tab_width;
    if (tw < 1) tw = 4;
    if (has_selection()) {
        size_t sy,sx,ey,ex; sel_normalize(&sy,&sx,&ey,&ex);
        /* if selection ends at column 0 of a later line, don't indent that line */
        size_t end_line = ey;
        if (ey > sy && ex == 0) end_line = ey - 1;
        undo_push();
        for (size_t y = sy; y <= end_line && y < E.count; y++) {
            Line *l = &E.lines[y];
            if (!unindent) {
                char spaces[16];
                for (int i=0;i<tw && i<16;i++) spaces[i]=' ';
                line_insert_str(l, 0, spaces, (size_t)tw);
                if (y == E.sel_cy) E.sel_cx += (size_t)tw;
                if (y == E.cy) E.cx += (size_t)tw;
            } else {
                size_t remove = 0;
                while (remove < (size_t)tw && remove < l->len && l->data[remove] == ' ') remove++;
                if (remove == 0 && l->len > 0 && l->data[0] == '\t') remove = 1;
                if (remove > 0) {
                    line_delete_range(l, 0, remove);
                    if (y == E.sel_cy) E.sel_cx = (E.sel_cx > remove) ? E.sel_cx - remove : 0;
                    if (y == E.cy) E.cx = (E.cx > remove) ? E.cx - remove : 0;
                }
            }
        }
        E.dirty = 1;
    } else {
        if (!unindent) {
            for (int i = 0; i < tw; i++) insert_char(' ');
        } else {
            /* unindent current line */
            Line *l = &E.lines[E.cy];
            size_t remove = 0;
            while (remove < (size_t)tw && remove < l->len && l->data[remove] == ' ') remove++;
            if (remove == 0 && l->len > 0 && l->data[0] == '\t') remove = 1;
            if (remove > 0) { undo_push(); line_delete_range(l, 0, remove); if (E.cx > remove) E.cx -= remove; else E.cx = 0; E.dirty = 1; }
        }
    }
}

static void editor_replace(const char *needle, const char *repl, int all) {
    if (!needle || !needle[0]) return;
    size_t nlen = strlen(needle);
    size_t rlen = repl ? strlen(repl) : 0;
    int count = 0;

    if (all) {
        undo_push();
        for (size_t y = 0; y < E.count; y++) {
            Line *l = &E.lines[y];
            size_t x = 0;
            while (x + nlen <= l->len) {
                if (match_at(l->data, l->len, x, needle, nlen)) {
                    line_delete_range(l, x, nlen);
                    line_insert_str(l, x, repl ? repl : "", rlen);
                    x += rlen;
                    count++;
                } else {
                    x++;
                }
            }
        }
        if (count > 0) { E.dirty = 1; clear_selection(); set_status(gnuchan_lang_t("te_replaced_all")); }
        else set_status(gnuchan_lang_t("te_not_found"));
        return;
    }

    /* replace next occurrence from cursor */
    size_t start_y = E.cy;
    size_t start_x = E.cx;
    for (size_t pass = 0; pass < 2; pass++) {
        size_t y_begin = (pass == 0) ? start_y : 0;
        size_t y_end = (pass == 0) ? E.count : start_y + 1;
        for (size_t y = y_begin; y < y_end; y++) {
            Line *l = &E.lines[y];
            size_t x_begin = (pass == 0 && y == start_y) ? start_x : 0;
            if (x_begin > l->len) x_begin = l->len;
            if (l->len >= nlen) {
                for (size_t x = x_begin; x + nlen <= l->len; x++) {
                    if (match_at(l->data, l->len, x, needle, nlen)) {
                        undo_push();
                        line_delete_range(l, x, nlen);
                        line_insert_str(l, x, repl ? repl : "", rlen);
                        E.cy = y; E.cx = x + rlen;
                        E.has_sel = 1; E.sel_cy = y; E.sel_cx = x;
                        E.dirty = 1;
                        set_status(gnuchan_lang_t("te_replaced"));
                        return;
                    }
                }
            }
        }
    }
    set_status(gnuchan_lang_t("te_not_found"));
}

static char pending_confirm_action = 0; /* 'q' quit, 'o' open, 'n' new */
static char pending_open_path[1024];

static void do_open_path(const char *path) {
    if (editor_open(path) == 0) {
        if (access(path, W_OK) != 0) set_status(gnuchan_lang_is_turkish() ? "Acildi (salt okunur/izin yok)" : "Opened (read-only/no write permission)");
        return;
    }
    /* If file does not exist, start a new buffer with that name.
       If it exists but cannot be read, keep current buffer and report error. */
    if (access(path, F_OK) != 0) {
        for (size_t i=0;i<E.count;i++) free(E.lines[i].data);
        E.count=0; editor_insert_line(0,"",0);
        E.cx=E.cy=E.scroll_x=E.scroll_y=0; E.dirty=0; clear_selection();
        for (size_t i = 0; i < undo_len; i++) snapshot_free(&undo_stack[i]);
        for (size_t i = 0; i < redo_len; i++) snapshot_free(&redo_stack[i]);
        undo_len = 0; redo_len = 0;
        set_filename(path);
        set_status(gnuchan_lang_t("te_new_file"));
        update_window_title();
    } else {
        set_status(gnuchan_lang_t("te_open_failed"));
    }
}

#ifndef DT_DIR
#define DT_DIR 4
#endif
#ifndef DT_UNKNOWN
#define DT_UNKNOWN 0
#endif
static int browse_cmp(const void *a, const void *b){
    const BrowseEntry *ea=a,*eb=b;
    if(ea->is_dir!=eb->is_dir) return eb->is_dir-ea->is_dir;
    return strcasecmp(ea->name, eb->name);
}

static void browse_load(const char *dir){
    browse_count=0; browse_sel=0; browse_scroll=0;
    strncpy(browse_dir, dir?dir:".", sizeof(browse_dir)-1);
    browse_dir[sizeof(browse_dir)-1]='\0';
    /* normalize */
    if(browse_dir[0]=='\0') strcpy(browse_dir,".");
    DIR *d = opendir(browse_dir);
    if(!d){
        /* fallback to home */
        const char *home=getenv("HOME"); if(!home) home="/";
        strncpy(browse_dir, home, sizeof(browse_dir)-1); browse_dir[sizeof(browse_dir)-1]='\0';
        d = opendir(browse_dir);
        if(!d) return;
    }
    /* add parent */
    snprintf(browse_entries[browse_count].name, sizeof(browse_entries[browse_count].name), "..");
    browse_entries[browse_count].is_dir=1; browse_count++;
    struct dirent *e;
    while((e=readdir(d)) && browse_count < 1024){
        if(strcmp(e->d_name,".")==0 || strcmp(e->d_name,"..")==0) continue;
        if(e->d_name[0]=='.') continue; /* hide dotfiles for simplicity */
        snprintf(browse_entries[browse_count].name, sizeof(browse_entries[browse_count].name), "%s", e->d_name);
        browse_entries[browse_count].is_dir = (e->d_type==DT_DIR);
        /* if d_type unknown, stat */
        if(e->d_type==DT_UNKNOWN){
            char full[1400]; snprintf(full,sizeof(full),"%.900s/%.255s",browse_dir,e->d_name);
            struct stat st; if(stat(full,&st)==0) browse_entries[browse_count].is_dir=S_ISDIR(st.st_mode);
        }
        browse_count++;
    }
    closedir(d);
    if(browse_count>1) qsort(browse_entries+1, browse_count-1, sizeof(BrowseEntry), browse_cmp);
}

static void browse_open_selected(void){
    if(browse_sel < 0 || browse_sel >= browse_count) return;
    BrowseEntry *en = &browse_entries[browse_sel];
    char full[1400];
    if(strcmp(en->name,"..")==0){
        /* go up */
        char tmp[1024]; strncpy(tmp,browse_dir,sizeof(tmp)-1); tmp[sizeof(tmp)-1]='\0';
        char *sl = strrchr(tmp,'/');
        if(sl && sl!=tmp) *sl='\0';
        else if(sl==tmp) sl[1]='\0';
        else strcpy(tmp,"/");
        browse_load(tmp);
        return;
    }
    snprintf(full,sizeof(full),"%.900s/%.255s",browse_dir,en->name);
    if(en->is_dir){
        browse_load(full);
    } else {
        mode = MODE_NORMAL;
        do_open_path(full);
    }
}

static void prompt_begin(Mode m, const char *initial) {
    mode = m;
    strncpy(prompt_buf, initial ? initial : "", sizeof(prompt_buf)-1);
    prompt_buf[sizeof(prompt_buf)-1] = '\0';
    prompt_len = strlen(prompt_buf);
}

static void prompt_cancel(void) {
    mode = MODE_NORMAL;
    prompt_buf[0] = '\0';
    prompt_len = 0;
    set_status(gnuchan_lang_t("te_cancelled"));
}

static void prompt_accept(void) {
    if (mode == MODE_OPEN) {
        char path[1024];
        strncpy(path, prompt_buf, sizeof(path)-1); path[sizeof(path)-1]='\0';
        mode = MODE_NORMAL;
        do_open_path(path);
    } else if (mode == MODE_SAVEAS) {
        char path[1024];
        strncpy(path, prompt_buf, sizeof(path)-1); path[sizeof(path)-1]='\0';
        mode = MODE_NORMAL;
        if (editor_save_to(path) != 0) set_status(gnuchan_lang_t("te_save_failed"));
    } else if (mode == MODE_FIND) {
        char needle[256];
        strncpy(needle, prompt_buf, sizeof(needle)-1); needle[sizeof(needle)-1]='\0';
        snprintf(last_search, sizeof(last_search), "%s", needle);
        mode = MODE_NORMAL;
        editor_find_next(needle);
    } else if (mode == MODE_GOTO) {
        int line_no = atoi(prompt_buf);
        mode = MODE_NORMAL;
        if (line_no > 0) editor_goto_line((size_t)line_no);
        else set_status(gnuchan_lang_t("te_invalid_line"));
    } else if (mode == MODE_REPLACE) {
        char tmp[1024];
        strncpy(tmp, prompt_buf, sizeof(tmp)-1); tmp[sizeof(tmp)-1]='\0';
        mode = MODE_NORMAL;
        char *sep = strstr(tmp, "==>");
        int all = 0;
        char *repl = NULL;
        char *needle = tmp;
        if (sep) { all = 1; *sep = '\0'; repl = sep + 3; }
        else {
            sep = strstr(tmp, "=>");
            if (!sep) { set_status(gnuchan_lang_t("te_replace_format")); return; }
            *sep = '\0'; repl = sep + 2;
        }
        snprintf(last_search, sizeof(last_search), "%s", needle);
        editor_replace(needle, repl, all);
    } else if (mode == MODE_CONFIRM) {
        char ans = prompt_buf[0];
        mode = MODE_NORMAL;
        char action = pending_confirm_action;
        pending_confirm_action = 0;
        if (ans == 'y' || ans == 'Y' || ans == 'e' || ans == 'E') {
            if (editor_save() != 0) { set_status(gnuchan_lang_t("te_save_failed")); return; }
        } else if (ans != 'n' && ans != 'N' && ans != 'h' && ans != 'H') {
            set_status(gnuchan_lang_t("te_cancelled"));
            return;
        }
        /* proceed with pending action */
        if (action == 'q') {
            XCloseDisplay(dpy);
            exit(0);
        } else if (action == 'o') {
            {
                const char *start = browse_dir[0] ? browse_dir : (getenv("HOME")?getenv("HOME"):".");
                /* if current file has a dir, start there */
                char pth[1024]; strncpy(pth, E.filename, sizeof(pth)-1); pth[sizeof(pth)-1]='\0';
                char *sl=strrchr(pth,'/'); if(sl && sl!=pth){ *sl='\0'; start=pth; } else if(sl==pth){ start="/"; }
                browse_load(start);
                mode = MODE_BROWSE;
            }
        } else if (action == 'n') {
            editor_new_file();
        }
    }
}

static void handle_browse_key(XKeyEvent *kev){
    char buf[64]; KeySym ks=0; Status st=0; int len=0;
    if (xic) len = Xutf8LookupString(xic, kev, buf, sizeof(buf)-1, &ks, &st);
    else len = XLookupString(kev, buf, sizeof(buf)-1, &ks, NULL);
    if(len<0) len=0;
    buf[len]='\0';
    if(ks==XK_Escape){ mode=MODE_NORMAL; set_status(gnuchan_lang_t("te_cancelled")); return; }
    if(ks==XK_Up){ if(browse_sel>0) browse_sel--; return; }
    if(ks==XK_Down){ if(browse_sel+1<browse_count) browse_sel++; return; }
    if(ks==XK_Page_Up){ browse_sel -= 10; if(browse_sel<0) browse_sel=0; return; }
    if(ks==XK_Page_Down){ browse_sel += 10; if(browse_sel>=browse_count) browse_sel=browse_count-1; return; }
    if(ks==XK_Home){ browse_sel=0; return; }
    if(ks==XK_End){ if(browse_count>0) browse_sel=browse_count-1; return; }
    if(ks==XK_BackSpace){
        /* go to parent */
        if(browse_count>0){ browse_sel=0; strcpy(browse_entries[0].name,".."); browse_open_selected(); }
        return;
    }
    if(ks==XK_Return || ks==XK_KP_Enter){ browse_open_selected(); return; }
    if(ks==XK_Tab){
        /* switch to manual path input */
        char full[1024];
        if(browse_sel>=0 && browse_sel<browse_count && strcmp(browse_entries[browse_sel].name,"..")!=0)
            snprintf(full,sizeof(full),"%.900s/%.120s", browse_dir, browse_entries[browse_sel].name);
        else
            snprintf(full,sizeof(full),"%.1020s/", browse_dir);
        prompt_begin(MODE_OPEN, full);
        return;
    }
    /* type-to-jump: first letter */
    if(len>0 && (unsigned char)buf[0] >= 32){
        char c = (char)tolower((unsigned char)buf[0]);
        for(int i=browse_sel+1;i<browse_count;i++){
            if(tolower((unsigned char)browse_entries[i].name[0])==c){ browse_sel=i; return; }
        }
        for(int i=0;i<=browse_sel && i<browse_count;i++){
            if(tolower((unsigned char)browse_entries[i].name[0])==c){ browse_sel=i; return; }
        }
    }
}

static void handle_prompt_key(XKeyEvent *kev) {
    char buf[64];
    KeySym ks = 0;
    Status st = 0;
    int len = 0;
    if (xic) len = Xutf8LookupString(xic, kev, buf, sizeof(buf)-1, &ks, &st);
    else len = XLookupString(kev, buf, sizeof(buf)-1, &ks, NULL);
    if (len < 0) len = 0;
    buf[len] = '\0';
    (void)len;
    if (ks == XK_Escape) { prompt_cancel(); return; }
    if (ks == XK_Return || ks == XK_KP_Enter) { prompt_accept(); return; }
    if (ks == XK_BackSpace) {
        if (prompt_len > 0) { prompt_len--; prompt_buf[prompt_len] = '\0'; }
        return;
    }
    if (len > 0 && (unsigned char)buf[0] >= 32 && (unsigned char)buf[0] != 127) {
        for (int i = 0; i < len; i++) {
            if (prompt_len + 1 < sizeof(prompt_buf)) {
                prompt_buf[prompt_len++] = buf[i];
                prompt_buf[prompt_len] = '\0';
            }
        }
    }
}

static void select_all(void) {
    if (E.count == 0) return;
    E.sel_cy = 0; E.sel_cx = 0;
    E.cy = E.count - 1;
    E.cx = E.lines[E.cy].len;
    E.has_sel = 1;
}

static void handle_key(XKeyEvent *kev) {
    if (mode == MODE_BROWSE) { handle_browse_key(kev); return; }
    if (mode != MODE_NORMAL) { handle_prompt_key(kev); return; }

    char buf[64];
    KeySym ks = 0;
    Status st = 0;
    int len = 0;
    if (xic) len = Xutf8LookupString(xic, kev, buf, sizeof(buf)-1, &ks, &st);
    else len = XLookupString(kev, buf, sizeof(buf)-1, &ks, NULL);
    if (len < 0) len = 0;
    buf[len] = '\0';
    unsigned int ctrl = kev->state & ControlMask;
    unsigned int shift = kev->state & ShiftMask;
    unsigned int alt = kev->state & Mod1Mask;

    if (alt && mode == MODE_NORMAL) {
        if (ks == XK_Up && E.cy > 0) {
            undo_push();
            Line tmp = E.lines[E.cy];
            E.lines[E.cy] = E.lines[E.cy - 1];
            E.lines[E.cy - 1] = tmp;
            E.cy--; E.dirty = 1; clear_selection();
            return;
        } else if (ks == XK_Down && E.cy + 1 < E.count) {
            undo_push();
            Line tmp = E.lines[E.cy];
            E.lines[E.cy] = E.lines[E.cy + 1];
            E.lines[E.cy + 1] = tmp;
            E.cy++; E.dirty = 1; clear_selection();
            return;
        }
    }

    if (ctrl) {
        switch (ks) {
            case XK_s: case XK_S:
                if (shift || strcmp(E.filename, "untitled.txt") == 0) prompt_begin(MODE_SAVEAS, E.filename);
                else { if (editor_save() != 0) set_status(gnuchan_lang_t("te_save_failed")); }
                return;
            case XK_o: case XK_O:
                if (E.dirty) {
                    pending_confirm_action = 'o';
                    strncpy(pending_open_path, E.filename, sizeof(pending_open_path)-1);
                    pending_open_path[sizeof(pending_open_path)-1] = '\0';
                    prompt_begin(MODE_CONFIRM, "");
                    set_status(gnuchan_lang_t("te_unsaved_changes"));
                } else {
                    {
                const char *start = browse_dir[0] ? browse_dir : (getenv("HOME")?getenv("HOME"):".");
                /* if current file has a dir, start there */
                char pth[1024]; strncpy(pth, E.filename, sizeof(pth)-1); pth[sizeof(pth)-1]='\0';
                char *sl=strrchr(pth,'/'); if(sl && sl!=pth){ *sl='\0'; start=pth; } else if(sl==pth){ start="/"; }
                browse_load(start);
                mode = MODE_BROWSE;
            }
                }
                return;
            case XK_f: case XK_F:
                prompt_begin(MODE_FIND, last_search);
                return;
            case XK_g: case XK_G:
                if (last_search[0]) editor_find_next(last_search);
                else set_status(gnuchan_lang_t("te_not_found"));
                return;
            case XK_h: case XK_H:
                prompt_begin(MODE_REPLACE, "");
                return;
            case XK_r: case XK_R:
                reload_config_runtime();
                return;
            case XK_l: case XK_L:
                prompt_begin(MODE_GOTO, "");
                return;
            case XK_n: case XK_N:
                if (E.dirty) {
                    pending_confirm_action = 'n';
                    prompt_begin(MODE_CONFIRM, "");
                    set_status(gnuchan_lang_t("te_unsaved_changes"));
                } else {
                    editor_new_file();
                }
                return;
            case XK_d: case XK_D:
                editor_duplicate_line();
                return;
            case XK_k: case XK_K:
                editor_delete_line_current();
                return;
            case XK_j: case XK_J:
                editor_join_lines();
                return;
            case XK_t: case XK_T:
                editor_trim_trailing_spaces();
                return;
            case XK_slash:
                editor_toggle_comment();
                return;
            case XK_b: case XK_B:
                {
                    size_t my,mx;
                    if (find_matching_bracket(E.cy, E.cx, &my, &mx)) { E.cy = my; E.cx = mx; clear_selection(); preferred_col = -1; }
                    else set_status(gnuchan_lang_t("te_not_found"));
                }
                return;
            case XK_Up:
                if (E.scroll_y > 0) E.scroll_y--;
                return;
            case XK_Down:
                {
                    size_t max_scroll = E.count ? E.count - 1 : 0;
                    if (E.scroll_y < max_scroll) E.scroll_y++;
                }
                return;
            case XK_BackSpace:
                /* delete word left */
                {
                    start_selection_if_needed(0);
                    if (has_selection()) { editor_delete_selection(); return; }
                    clamp_cursor();
                    if (E.cx == 0 && E.cy == 0) return;
                    undo_push();
                    if (E.cx == 0) {
                        /* join with previous line */
                        Line *prev = &E.lines[E.cy - 1];
                        Line *cur = &E.lines[E.cy];
                        size_t prev_len = prev->len;
                        line_ensure(prev, prev->len + cur->len + 1);
                        if (cur->len > 0) { memcpy(prev->data + prev->len, cur->data, cur->len); prev->len += cur->len; prev->data[prev->len] = '\0'; }
                        editor_delete_line(E.cy);
                        E.cy--; E.cx = prev_len;
                    } else {
                        Line *l = &E.lines[E.cy];
                        size_t x = E.cx;
                        while (x > 0 && !is_word_char(l->data[x-1])) x--;
                        while (x > 0 && is_word_char(l->data[x-1])) x--;
                        size_t del = E.cx - x;
                        line_delete_range(l, x, del);
                        E.cx = x;
                    }
                    E.dirty = 1;
                    preferred_col = -1;
                }
                return;
            case XK_Delete:
                /* delete word right */
                {
                    start_selection_if_needed(0);
                    if (has_selection()) { editor_delete_selection(); return; }
                    clamp_cursor();
                    Line *l = &E.lines[E.cy];
                    if (E.cx >= l->len) {
                        if (E.cy + 1 < E.count) {
                            Line *next = &E.lines[E.cy + 1];
                            undo_push();
                            line_ensure(l, l->len + next->len + 1);
                            if (next->len > 0) { memcpy(l->data + l->len, next->data, next->len); l->len += next->len; l->data[l->len] = '\0'; }
                            editor_delete_line(E.cy + 1);
                            E.dirty = 1;
                        }
                    } else {
                        size_t x = E.cx;
                        while (x < l->len && is_word_char(l->data[x])) x++;
                        while (x < l->len && !is_word_char(l->data[x])) x++;
                        if (x > E.cx) { undo_push(); line_delete_range(l, E.cx, x - E.cx); E.dirty = 1; }
                    }
                    preferred_col = -1;
                }
                return;
            case XK_z: case XK_Z:
                if (shift) editor_redo(); else editor_undo();
                return;
            case XK_y: case XK_Y:
                editor_redo();
                return;
            case XK_a: case XK_A:
                select_all();
                return;
            case XK_c: case XK_C:
                editor_copy();
                return;
            case XK_x: case XK_X:
                editor_cut();
                return;
            case XK_v: case XK_V:
                request_clipboard();
                return;
            case XK_q: case XK_Q:
                if (E.dirty) {
                    pending_confirm_action = 'q';
                    prompt_begin(MODE_CONFIRM, "");
                    set_status(gnuchan_lang_t("te_unsaved_changes"));
                } else {
                    XCloseDisplay(dpy);
                    exit(0);
                }
                return;
            case XK_Left:
                move_word_left(shift);
                return;
            case XK_Right:
                move_word_right(shift);
                return;
            case XK_Home:
                start_selection_if_needed(shift);
                E.cy = 0; E.cx = 0;
                if (!shift) clear_selection();
                return;
            case XK_End:
                start_selection_if_needed(shift);
                E.cy = E.count ? E.count - 1 : 0;
                E.cx = E.lines[E.cy].len;
                if (!shift) clear_selection();
                return;
            default:
                return;
        }
    }

    switch (ks) {
        case XK_Left:
            if (ctrl) move_word_left(shift);
            else move_left(shift);
            break;
        case XK_Right:
            if (ctrl) move_word_right(shift);
            else move_right(shift);
            break;
        case XK_Up:    move_up(shift); break;
        case XK_Down:  move_down(shift); break;
        case XK_Home:  move_home(shift); break;
        case XK_End:   move_end(shift); break;
        case XK_Page_Up: page_up(shift); break;
        case XK_Page_Down: page_down(shift); break;
        case XK_BackSpace: backspace(); break;
        case XK_Delete: delete_forward(); break;
        case XK_Return:
        case XK_KP_Enter:
            insert_newline();
            break;
        case XK_Tab:
            editor_indent_selection(0);
            break;
        case XK_ISO_Left_Tab:
            editor_indent_selection(1);
            break;
        case XK_F3:
            if (last_search[0]) {
                if (shift) editor_find_prev(last_search);
                else editor_find_next(last_search);
            } else prompt_begin(MODE_FIND, "");
            break;
        case XK_F2:
            show_line_numbers = !show_line_numbers;
            set_status(gnuchan_lang_t(show_line_numbers ? "te_line_numbers_on" : "te_line_numbers_off"));
            break;
        case XK_F4:
            tab_width = (tab_width == 2) ? 4 : (tab_width == 4 ? 8 : 2);
            { char msg[64]; snprintf(msg, sizeof(msg), "%s: %d", gnuchan_lang_t("te_tab_width"), tab_width); set_status(msg); }
            break;
        case XK_F5:
            show_whitespace = !show_whitespace;
            set_status(gnuchan_lang_t(show_whitespace ? "te_whitespace_on" : "te_whitespace_off"));
            break;
        case XK_F6:
            case_sensitive_search = !case_sensitive_search;
            set_status(gnuchan_lang_t(case_sensitive_search ? "te_case_on" : "te_case_off"));
            break;
        case XK_F1:
            set_status(gnuchan_lang_t("te_help"));
            break;
        case XK_Escape:
            clear_selection();
            set_status("Secim temizlendi / Selection cleared");
            break;
        default:
            if (len > 0 && ((unsigned char)buf[0] >= 32 || (unsigned char)buf[0] >= 0x80)) {
                /* insert as UTF-8/text block; avoid auto-pair for multibyte */
                int has_high = 0;
                for (int i = 0; i < len; i++) if ((unsigned char)buf[i] >= 0x80) { has_high = 1; break; }
                if (has_high) {
                    insert_text(buf, (size_t)len);
                } else {
                    for (int i = 0; i < len; i++) {
                        unsigned char c = (unsigned char)buf[i];
                        if (c >= 32 && c != 127) insert_char((char)c);
                    }
                }
            }
            break;
    }
}

static void handle_button_press(XButtonEvent *bev) {
    if (bev->button == Button1) {
        ensure_scroll();
        int scrollbar_w = 10;
        int sbx = win_w - scrollbar_w;
        if (bev->x >= sbx) {
            int sbh = win_h - status_h;
            int text_h = win_h - status_h - pad * 2;
            int visible_lines_i = text_h / font_h;
            if (visible_lines_i < 1) visible_lines_i = 1;
            int max_scroll = (int)E.count - visible_lines_i;
            if (max_scroll < 0) max_scroll = 0;
            double ratio = (double)bev->y / (double)(sbh > 0 ? sbh : 1);
            int target = (int)(ratio * max_scroll);
            if (target < 0) target = 0;
            if (target > max_scroll) target = max_scroll;
            E.scroll_y = (size_t)target;
            return;
        }
        int text_x0 = gutter_w;
        int click_col = (bev->x - text_x0 - pad) / font_w;
        int row = (bev->y - pad) / font_h;
        if (click_col < 0) click_col = 0;
        if (row < 0) row = 0;
        size_t new_y = E.scroll_y + (size_t)row;
        if (new_y >= E.count) new_y = E.count ? E.count - 1 : 0;
        int target_x = click_col + (int)E.scroll_x;
        size_t new_x = x_to_col(&E.lines[new_y], target_x);

        int is_double = 0;
        if ((bev->time - last_click_time) < 400 && abs(bev->x - last_click_x) < 6 && abs(bev->y - last_click_y) < 6) {
            is_double = 1;
        }
        last_click_time = bev->time;
        last_click_x = bev->x;
        last_click_y = bev->y;

        if (bev->state & ShiftMask) {
            if (!E.has_sel) { E.has_sel = 1; E.sel_cx = E.cx; E.sel_cy = E.cy; }
            E.cy = new_y; E.cx = new_x;
        } else {
            E.cy = new_y; E.cx = new_x;
            clear_selection();
            if (is_double) {
                Line *l = &E.lines[E.cy];
                if (E.cx < l->len && is_word_char(l->data[E.cx])) {
                    size_t a = E.cx, b = E.cx;
                    while (a > 0 && is_word_char(l->data[a-1])) a--;
                    while (b < l->len && is_word_char(l->data[b])) b++;
                    E.sel_cy = E.cy; E.sel_cx = a;
                    E.cy = E.cy; E.cx = b;
                    E.has_sel = 1;
                }
            }
        }
        preferred_col = -1;
    } else if (bev->button == Button4) { /* wheel up */
        if (E.scroll_y >= 3) E.scroll_y -= 3; else E.scroll_y = 0;
    } else if (bev->button == Button5) { /* wheel down */
        size_t max_scroll = E.count ? E.count - 1 : 0;
        E.scroll_y += 3;
        if (E.scroll_y > max_scroll) E.scroll_y = max_scroll;
    }
}

static int setup_font(void) {
    const char *fallbacks[] = {
        "DejaVu Sans Mono-11",
        "Liberation Mono-11",
        "monospace-11",
        "fixed",
        NULL
    };
    XftFont *newfont = NULL;
    if (font_name[0]) newfont = XftFontOpenName(dpy, DefaultScreen(dpy), font_name);
    for (int i = 0; !newfont && fallbacks[i]; i++) {
        newfont = XftFontOpenName(dpy, DefaultScreen(dpy), fallbacks[i]);
        if (newfont) break;
    }
    if (!newfont) return -1;
    if (font) XftFontClose(dpy, font);
    font = newfont;
    font_ascent = font->ascent;
    font_h = font->ascent + font->descent;
    if (font_h < 10) font_h = 16;
    XGlyphInfo ext;
    XftTextExtentsUtf8(dpy, font, (const FcChar8*)"M", 1, &ext);
    font_w = ext.xOff;
    if (font_w <= 0) font_w = 8;
    return 0;
}

int main(int argc, char **argv) {
    (void)gnuchan_crash_notify_install("GnuChanTextEditor");
    setlocale(LC_ALL, "");
    gnuchan_lang_init();
    load_config();
    recent_load();
    editor_init();
    if (argc >= 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
        printf("GnuChanTextEditor-gui 1.0\n");
        return 0;
    }
    if (argc >= 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        printf("GnuChanTextEditor - simple X11 text editor\n");
        printf("Usage: %s [file]\n\n", argv[0]);
        printf("Keys:\n");
        printf("  Ctrl+O Open  Ctrl+S Save  Ctrl+Shift+S Save As  Ctrl+N New  Ctrl+Q Quit\n");
        printf("  Ctrl+F Find  Ctrl+G/F3 Next  Ctrl+H Replace  Ctrl+L Go to line\n");
        printf("  Ctrl+Z Undo  Ctrl+Y/Ctrl+Shift+Z Redo\n");
        printf("  Ctrl+C/X/V Copy/Cut/Paste  Ctrl+A Select all\n");
        printf("  Ctrl+D Duplicate line  Ctrl+K Delete line  Ctrl+J Join lines\n");
        printf("  Ctrl+/ Toggle comment  Ctrl+B Match bracket  Ctrl+T Trim trailing spaces\n");
        printf("  Tab/Shift+Tab Indent/Unindent  Alt+Up/Down Move line\n");
        printf("  F1 Help  F2 Line numbers  F4 Tab width\n");
        return 0;
    }
    if (argc >= 2) {
        if (editor_open(argv[1]) != 0) {
            set_filename(argv[1]);
            E.dirty = 0;
            if (access(argv[1], F_OK) != 0)
                set_status(gnuchan_lang_t("te_new_file"));
            else
                set_status(gnuchan_lang_t("te_open_failed"));
        } else if (access(argv[1], W_OK) != 0) {
            set_status(gnuchan_lang_is_turkish() ? "Acildi (salt okunur/izin yok)" : "Opened (read-only/no write permission)");
        }
    }

    dpy = XOpenDisplay(NULL);
    if (!dpy) die("Cannot open X display. Is DISPLAY set?");

    atom_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
    atom_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    atom_targets = XInternAtom(dpy, "TARGETS", False);
    atom_text = XInternAtom(dpy, "TEXT", False);
    atom_xsel = XInternAtom(dpy, "GCTE_SELECTION", False);
    wm_delete_window = XInternAtom(dpy, "WM_DELETE_WINDOW", False);

    int screen = DefaultScreen(dpy);
    col_bg = WhitePixel(dpy, screen);
    col_fg = BlackPixel(dpy, screen);
    col_status_bg = BlackPixel(dpy, screen);
    col_status_fg = WhitePixel(dpy, screen);
    col_cursor = BlackPixel(dpy, screen);
    col_gutter_bg = WhitePixel(dpy, screen);
    col_gutter_fg = BlackPixel(dpy, screen);
    col_sel_bg = BlackPixel(dpy, screen);
    col_sel_fg = WhitePixel(dpy, screen);
    col_prompt_bg = BlackPixel(dpy, screen);
    col_kw = col_fg; col_type = col_fg; col_str = col_fg; col_num = col_fg; col_comment = col_fg; col_preproc = col_fg;
    col_curline = col_bg;

    {
        Colormap cmap = DefaultColormap(dpy, screen);
        XColor c;
        if (XParseColor(dpy, cmap, cfg_background, &c) && XAllocColor(dpy, cmap, &c)) col_bg = c.pixel;
        if (XParseColor(dpy, cmap, cfg_text, &c) && XAllocColor(dpy, cmap, &c)) col_fg = c.pixel;
        if (XParseColor(dpy, cmap, cfg_panel, &c) && XAllocColor(dpy, cmap, &c)) col_status_bg = c.pixel;
        if (XParseColor(dpy, cmap, cfg_text, &c) && XAllocColor(dpy, cmap, &c)) col_status_fg = c.pixel;
        if (XParseColor(dpy, cmap, cfg_cursor, &c) && XAllocColor(dpy, cmap, &c)) col_cursor = c.pixel;
        if (XParseColor(dpy, cmap, cfg_gutter, &c) && XAllocColor(dpy, cmap, &c)) col_gutter_bg = c.pixel;
        if (XParseColor(dpy, cmap, cfg_muted, &c) && XAllocColor(dpy, cmap, &c)) col_gutter_fg = c.pixel;
        if (XParseColor(dpy, cmap, cfg_selection, &c) && XAllocColor(dpy, cmap, &c)) col_sel_bg = c.pixel;
        if (XParseColor(dpy, cmap, cfg_text, &c) && XAllocColor(dpy, cmap, &c)) col_sel_fg = c.pixel;
        if (XParseColor(dpy, cmap, cfg_selection, &c) && XAllocColor(dpy, cmap, &c)) col_prompt_bg = c.pixel;
        /* Syntax colors: derive from theme accents but keep readable defaults */
        if (XParseColor(dpy, cmap, cfg_accent, &c) && XAllocColor(dpy, cmap, &c)) col_kw = c.pixel;
        if (XParseColor(dpy, cmap, cfg_cursor, &c) && XAllocColor(dpy, cmap, &c)) col_type = c.pixel;
        if (XParseColor(dpy, cmap, "#a6e3a1", &c) && XAllocColor(dpy, cmap, &c)) col_str = c.pixel;
        if (XParseColor(dpy, cmap, "#fab387", &c) && XAllocColor(dpy, cmap, &c)) col_num = c.pixel;
        if (XParseColor(dpy, cmap, cfg_muted, &c) && XAllocColor(dpy, cmap, &c)) col_comment = c.pixel;
        if (XParseColor(dpy, cmap, "#f9e2af", &c) && XAllocColor(dpy, cmap, &c)) col_preproc = c.pixel;
        if (XParseColor(dpy, cmap, cfg_panel, &c) && XAllocColor(dpy, cmap, &c)) col_curline = c.pixel;
    }

    win = XCreateSimpleWindow(dpy, RootWindow(dpy, screen), 100, 100,
                              (unsigned)win_w, (unsigned)win_h, 0, col_fg, col_bg);
    XStoreName(dpy, win, "GnuChanTextEditor");
    XSelectInput(dpy, win, ExposureMask | KeyPressMask | StructureNotifyMask |
                           ButtonPressMask);
    XSetWMProtocols(dpy, win, &wm_delete_window, 1);

    if (setup_font() != 0) die("Could not load any Xft font");
    gc = XCreateGC(dpy, win, 0, NULL);
    XSetForeground(dpy, gc, col_fg);
    XSetBackground(dpy, gc, col_bg);

    xft_draw = XftDrawCreate(dpy, win, DefaultVisual(dpy, DefaultScreen(dpy)), DefaultColormap(dpy, DefaultScreen(dpy)));
    alloc_xft_color(&xft_fg, cfg_text, col_fg);
    alloc_xft_color(&xft_status_fg, cfg_text, col_status_fg);
    alloc_xft_color(&xft_sel_fg, cfg_text, col_sel_fg);
    alloc_xft_color(&xft_gutter_fg, cfg_muted, col_gutter_fg);
    alloc_xft_color(&xft_kw, cfg_accent, col_kw);
    alloc_xft_color(&xft_type, cfg_cursor, col_type);
    alloc_xft_color(&xft_str, "#a6e3a1", col_str);
    alloc_xft_color(&xft_num, "#fab387", col_num);
    alloc_xft_color(&xft_comment, cfg_muted, col_comment);
    alloc_xft_color(&xft_preproc, "#f9e2af", col_preproc);

    xim = XOpenIM(dpy, NULL, NULL, NULL);
    xic = NULL;
    if (xim) {
        xic = XCreateIC(xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                        XNClientWindow, win, XNFocusWindow, win, NULL);
    }

    XMapWindow(dpy, win);
    ui_ready = 1;
    update_window_title();

    for (;;) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        switch (ev.type) {
            case Expose:
                if (ev.xexpose.count == 0) { update_window_title(); draw_text(); }
                break;
            case ConfigureNotify:
                {
                    int width = ev.xconfigure.width;
                    int height = ev.xconfigure.height;
                    XEvent newer;
                    while (XCheckTypedWindowEvent(dpy, win, ConfigureNotify,
                                                  &newer)) {
                        width = newer.xconfigure.width;
                        height = newer.xconfigure.height;
                    }
                    if (width > 0 && height > 0 &&
                        (width != win_w || height != win_h)) {
                        win_w = width;
                        win_h = height;
                        update_window_title();
                        draw_text();
                    }
                }
                break;
            case KeyPress:
                handle_key(&ev.xkey);
                ensure_scroll();
                update_window_title();
                draw_text();
                break;
            case ButtonPress:
                handle_button_press(&ev.xbutton);
                ensure_scroll();
                update_window_title();
                draw_text();
                break;
            case ClientMessage:
                if ((Atom)ev.xclient.data.l[0] == wm_delete_window) {
                    goto out;
                }
                break;
            case SelectionRequest:
                handle_selection_request(&ev.xselectionrequest);
                break;
            case SelectionNotify:
                handle_selection_notify(&ev.xselection);
                update_window_title();
                draw_text();
                break;
            case SelectionClear:
                /* lost selection ownership; keep internal clipboard text */
                break;
            default:
                break;
        }
    }
out:
    free(clipboard_text);
    for (size_t i = 0; i < E.count; i++) free(E.lines[i].data);
    free(E.lines);
    XFreeGC(dpy, gc);
    if (xft_draw) XftDrawDestroy(xft_draw);
    if (font) XftFontClose(dpy, font);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}
