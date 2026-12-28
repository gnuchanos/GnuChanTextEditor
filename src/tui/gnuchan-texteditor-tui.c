#define _XOPEN_SOURCE 700
#include "../gnuchan_crash_notify.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "gnuchan_lang.h"

typedef struct { char *data; size_t len; size_t cap; } Line;
typedef struct {
    Line *lines; size_t count; size_t cap;
    size_t cx, cy, rowoff, coloff;
    char filename[1024];
    int dirty;
    time_t mtime;
    int sudo_mode;
} Editor;

typedef enum { MODE_NORMAL=0, MODE_INSERT, MODE_COMMAND, MODE_VISUAL_LINE } Mode;

static struct termios orig_termios;
static int rawmode = 0;
static Editor E;
static void set_filename(const char *path) {
    size_t n = strlen(path);
    if (n >= sizeof(E.filename)) n = sizeof(E.filename) - 1;
    memmove(E.filename, path, n);
    E.filename[n] = '\0';
}
static Mode mode = MODE_NORMAL;
static size_t sel_start = 0;
static char cmdbuf[256];
static size_t cmdlen = 0;
static char statusmsg[256] = "";
static time_t statusmsg_time = 0;
static int screenrows = 24, screencols = 80;
static int show_line_numbers = 1;
static char last_search[256] = "";
static int cmd_is_search = 0;
static char *yankbuf = NULL; static size_t yanklen = 0;

typedef struct { char *text; size_t cx,cy; } Snap;
typedef struct {
    Editor e;
    char name[1024];
    Snap *undo_stack; size_t undo_len, undo_cap;
    Snap *redo_stack; size_t redo_len, redo_cap;
} Buffer;
static Buffer buffers[16];
static int buf_count = 0;
static int buf_cur = 0;
static int gutterWidth(void);
static void undoPush(void);
static void getSelectionRange(size_t *a,size_t *b);
static void snapFree(Snap *sn);

static void die(const char *s) {
    write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7);
    perror(s);
    exit(1);
}
static void *xrealloc(void *p,size_t n){ void *q=realloc(p,n); if(!q) die("realloc"); return q; }

static void disableRawMode(void) {
    if (rawmode) { tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios); rawmode = 0; }
}
static void enableRawMode(void) {
    if (tcgetattr(STDIN_FILENO, &orig_termios) == -1) die("tcgetattr");
    struct termios raw = orig_termios;
    raw.c_iflag &= ~(BRKINT|ICRNL|INPCK|ISTRIP|IXON);
    raw.c_oflag &= ~(OPOST);
    raw.c_cflag |= (CS8);
    raw.c_lflag &= ~(ECHO|ICANON|IEXTEN|ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 1;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) die("tcsetattr");
    rawmode = 1;
    atexit(disableRawMode);
}

static int getWindowSize(int *rows, int *cols) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0) return -1;
    *cols = ws.ws_col; *rows = ws.ws_row; return 0;
}
static void updateWindowSize(void) {
    if (getWindowSize(&screenrows, &screencols) == -1) { screenrows = 24; screencols = 80; }
    if (screenrows < 3) screenrows = 3;
}

static void setStatus(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(statusmsg, sizeof(statusmsg), fmt, ap);
    va_end(ap);
    statusmsg_time = time(NULL);
}

static void lineEnsure(Line *l, size_t need) {
    if (l->cap >= need) return;
    size_t cap = l->cap ? l->cap * 2 : 32;
    while (cap < need) cap *= 2;
    l->data = (char*)xrealloc(l->data, cap);
    l->cap = cap;
    if (l->len == 0) l->data[0] = '\0';
}
static void editorEnsure(size_t need) {
    if (E.cap >= need) return;
    size_t cap = E.cap ? E.cap * 2 : 64;
    while (cap < need) cap *= 2;
    E.lines = (Line*)xrealloc(E.lines, cap * sizeof(Line));
    for (size_t i=E.cap;i<cap;i++){ E.lines[i].data=NULL; E.lines[i].len=0; E.lines[i].cap=0; }
    E.cap = cap;
}
static void insertLine(size_t at, const char *s, size_t len) {
    if (at > E.count) at = E.count;
    editorEnsure(E.count + 2);
    memmove(&E.lines[at+1], &E.lines[at], (E.count-at)*sizeof(Line));
    E.lines[at].data=NULL; E.lines[at].len=0; E.lines[at].cap=0;
    lineEnsure(&E.lines[at], len+1);
    if (len) memcpy(E.lines[at].data, s, len);
    E.lines[at].len = len; E.lines[at].data[len]='\0';
    E.count++;
}
static void freeLine(Line *l){ free(l->data); l->data=NULL; l->len=l->cap=0; }
static void delLine(size_t at) {
    if (at >= E.count) return;
    freeLine(&E.lines[at]);
    memmove(&E.lines[at], &E.lines[at+1], (E.count-at-1)*sizeof(Line));
    E.count--;
    E.lines[E.count].data=NULL; E.lines[E.count].len=0; E.lines[E.count].cap=0;
}
static void lineInsertChar(Line *l, size_t at, int c) {
    if (at > l->len) at = l->len;
    lineEnsure(l, l->len+2);
    memmove(l->data+at+1, l->data+at, l->len-at+1);
    l->data[at] = (char)c; l->len++;
}
static void lineAppend(Line *l, const char *s, size_t len) {
    lineEnsure(l, l->len + len + 1);
    memcpy(l->data + l->len, s, len);
    l->len += len; l->data[l->len]='\0';
}
static int utf8_len(unsigned char c){
    if((c&0x80)==0) return 1;
    if((c&0xE0)==0xC0) return 2;
    if((c&0xF0)==0xE0) return 3;
    if((c&0xF8)==0xF0) return 4;
    return 1;
}
static size_t utf8_next(const char *s,size_t len,size_t pos){
    if(pos>=len) return len;
    int n=utf8_len((unsigned char)s[pos]);
    if(pos+(size_t)n>len) n=1;
    return pos+(size_t)n;
}
static size_t utf8_prev(const char *s,size_t len,size_t pos){
    (void)len;
    if(pos==0) return 0;
    size_t i=pos-1;
    while(i>0 && (((unsigned char)s[i]&0xC0)==0x80)) i--;
    int n=utf8_len((unsigned char)s[i]);
    if(i+(size_t)n==pos) return i;
    return pos-1;
}
static void lineDelRange(Line *l, size_t at, size_t n) {
    if (at >= l->len || n==0) return;
    if (at+n > l->len) n = l->len-at;
    memmove(l->data+at, l->data+at+n, l->len-at-n);
    l->len -= n;
    l->data[l->len]='\0';
}

static void editorInit(void) {
    memset(&E,0,sizeof(E));
    insertLine(0,"",0);
    snprintf(E.filename, sizeof(E.filename), "untitled.txt");
    E.dirty = 0;
    E.mtime = 0; E.sudo_mode = 0;
}

static Snap *undo_stack=NULL; static size_t undo_len=0, undo_cap=0;
static Snap *redo_stack=NULL; static size_t redo_len=0, redo_cap=0;
static int undoing=0;
static void bufSyncName(void){
    if (buf_count<=0) return;
    snprintf(buffers[buf_cur].name, sizeof(buffers[buf_cur].name), "%s", E.filename);
    buffers[buf_cur].e = E;
    buffers[buf_cur].undo_stack = undo_stack; buffers[buf_cur].undo_len = undo_len; buffers[buf_cur].undo_cap = undo_cap;
    buffers[buf_cur].redo_stack = redo_stack; buffers[buf_cur].redo_len = redo_len; buffers[buf_cur].redo_cap = redo_cap;
}
static void bufEnsureCurrent(void){
    if (buf_count==0) {
        buffers[0].e = E;
        strncpy(buffers[0].name, E.filename, sizeof(buffers[0].name)-1);
        buffers[0].name[sizeof(buffers[0].name)-1]=0;
        buffers[0].undo_stack=undo_stack; buffers[0].undo_len=undo_len; buffers[0].undo_cap=undo_cap;
        buffers[0].redo_stack=redo_stack; buffers[0].redo_len=redo_len; buffers[0].redo_cap=redo_cap;
        buf_count=1; buf_cur=0;
    } else {
        bufSyncName();
    }
}
static void bufSwitch(int idx){
    if (idx<0 || idx>=buf_count) return;
    bufSyncName();
    buf_cur = idx;
    E = buffers[buf_cur].e;
    undo_stack = buffers[buf_cur].undo_stack; undo_len = buffers[buf_cur].undo_len; undo_cap = buffers[buf_cur].undo_cap;
    redo_stack = buffers[buf_cur].redo_stack; redo_len = buffers[buf_cur].redo_len; redo_cap = buffers[buf_cur].redo_cap;
}
static int bufAddCurrentAsNew(const char *path){
    if (buf_count >= 16) return -1;
    bufSyncName();
    int idx = buf_count++;
    memset(&buffers[idx],0,sizeof(Buffer));
    E = buffers[idx].e;
    insertLine(0,"",0);
    snprintf(E.filename,sizeof(E.filename),"%s", path?path:"untitled.txt");
    E.dirty=0; E.mtime=0; E.sudo_mode=0;
    undo_stack=NULL; undo_len=0; undo_cap=0;
    redo_stack=NULL; redo_len=0; redo_cap=0;
    buffers[idx].e = E;
    snprintf(buffers[idx].name, sizeof(buffers[idx].name), "%s", E.filename);
    buffers[idx].undo_stack=undo_stack; buffers[idx].undo_len=undo_len; buffers[idx].undo_cap=undo_cap;
    buffers[idx].redo_stack=redo_stack; buffers[idx].redo_len=redo_len; buffers[idx].redo_cap=redo_cap;
    buf_cur = idx;
    return 0;
}
static void bufList(void){
    char msg[512]; size_t off=0; msg[0]=0;
    for(int i=0;i<buf_count && off+64 < sizeof(msg); i++){
        off += snprintf(msg+off, sizeof(msg)-off, "%s%d:%s%s ", (i==buf_cur?"*":""), i+1, buffers[i].name, buffers[i].e.dirty?"+":"");
    }
    setStatus("%s", msg[0]?msg:"(no buffers)");
}

static void snapFree(Snap *sn){ free(sn->text); sn->text=NULL; }
static time_t fileMtime(const char *path){ struct stat st; if(stat(path,&st)==0) return st.st_mtime; return 0; }
static int fileChangedOnDisk(void){
    if(!E.filename[0]) return 0;
    time_t now = fileMtime(E.filename);
    if(E.mtime == 0 || now == 0) return 0;
    return now != E.mtime;
}

static int editorOpen(const char *path) {
    FILE *f = fopen(path, "r");
    int used_sudo = 0;
    FILE *pp = NULL;
    if (!f) {
        /* try sudo cat for root-owned readable-only-by-root files */
        if (access(path, F_OK) == 0) {
            char safepath[1100]; size_t j=0;
            for (size_t i=0; path[i] && j+2 < sizeof(safepath); i++) {
                if (path[i]=='\'') { safepath[j++]='\''; safepath[j++]='\\'; safepath[j++]='\''; safepath[j++]='\''; }
                else safepath[j++]=path[i];
            }
            safepath[j]='\0';
            char cmd[1400]; snprintf(cmd,sizeof(cmd),"sudo cat '%s'", safepath);
            pp = popen(cmd, "r");
            if (!pp) return -1;
            f = pp; used_sudo = 1;
        } else {
            return -1;
        }
    }
    char *line=NULL; size_t cap=0; ssize_t n;
    int ended_with_newline = 0;
    Editor previous = E;
    memset(&E, 0, sizeof(E));
    while ((n = getline(&line,&cap,f)) != -1) {
        ended_with_newline = n > 0 && line[n-1] == '\n';
        while (n>0 && (line[n-1]=='\n' || line[n-1]=='\r')) n--;
        insertLine(E.count, line, (size_t)n);
    }
    free(line);
    int read_failed = ferror(f);
    if (pp) {
        if (pclose(pp) != 0) read_failed = 1;
    } else if (fclose(f) != 0) {
        read_failed = 1;
    }
    if (read_failed) {
        for (size_t i = 0; i < E.count; i++) freeLine(&E.lines[i]);
        free(E.lines);
        E = previous;
        return -1;
    }
    if (E.count==0) insertLine(0,"",0);
    if (ended_with_newline) insertLine(E.count, "", 0);
    for (size_t i = 0; i < previous.count; i++) freeLine(&previous.lines[i]);
    free(previous.lines);
    for(size_t i=0;i<undo_len;i++) { snapFree(&undo_stack[i]); }
    undo_len=0;
    for(size_t i=0;i<redo_len;i++) { snapFree(&redo_stack[i]); }
    redo_len=0;
    set_filename(path);
    E.dirty=0; E.cx=E.cy=E.rowoff=E.coloff=0;
    E.mtime = fileMtime(path);
    E.sudo_mode = used_sudo || (access(path, W_OK) != 0);
    return 0;
}
static void makeBackup(const char *path){
    char bak[1100], bak_tmp[1200];
    snprintf(bak,sizeof(bak),"%s.bak",path);
    int tmp_len = snprintf(bak_tmp,sizeof(bak_tmp),"%s.tmp.XXXXXX",bak);
    if (tmp_len < 0 || (size_t)tmp_len >= sizeof(bak_tmp)) return;
    FILE *in=fopen(path,"r"); if(!in) return;
    int fd=mkstemp(bak_tmp);
    FILE *out=fd>=0?fdopen(fd,"w"):NULL;
    if(!out){ if(fd>=0) close(fd); unlink(bak_tmp); fclose(in); return; }
    char buf[4096]; size_t n; int failed=0;
    while((n=fread(buf,1,sizeof(buf),in))>0){
        if(fwrite(buf,1,n,out)!=n){failed=1;break;}
        if(n<sizeof(buf)) break;
    }
    if(ferror(in)) failed=1;
    if(fclose(out)!=0) failed=1;
    if(fclose(in)!=0) failed=1;
    if(failed || rename(bak_tmp,bak)!=0) unlink(bak_tmp);
}

static int editorSaveTo(const char *path, int use_sudo) {
    makeBackup(path);
    char tmp[2048];
    int tmp_len = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
    if (tmp_len < 0 || (size_t)tmp_len >= sizeof(tmp)) return -1;
    int tmp_fd = mkstemp(tmp);
    FILE *f = tmp_fd >= 0 ? fdopen(tmp_fd, "w") : NULL;
    if (f == NULL && tmp_fd >= 0) { close(tmp_fd); unlink(tmp); }
    if (f) {
        for (size_t i=0;i<E.count;i++) {
            if (E.lines[i].len && fwrite(E.lines[i].data,1,E.lines[i].len,f) != E.lines[i].len) { fclose(f); unlink(tmp); return -1; }
            if (i+1 < E.count && fputc('\n', f) == EOF) { fclose(f); unlink(tmp); return -1; }
        }
        if (fflush(f)!=0) { fclose(f); unlink(tmp); return -1; }
        if (fsync(fileno(f)) != 0) { fclose(f); unlink(tmp); return -1; }
        if (fclose(f)!=0) { unlink(tmp); return -1; }
        if (rename(tmp, path) == 0) {
            set_filename(path);
            E.dirty=0; E.mtime=fileMtime(path); return 0;
        }
        /* rename failed (maybe cross-device or perms) - fall through to direct/sudo */
        unlink(tmp);
    }

    /* direct write or sudo tee fallback */
    if (!use_sudo) {
        /* try direct */
        FILE *fd = fopen(path, "w");
        if (!fd) return -1;
        for (size_t i=0;i<E.count;i++) {
            if (E.lines[i].len && fwrite(E.lines[i].data,1,E.lines[i].len,fd) != E.lines[i].len) { fclose(fd); return -1; }
            if (i+1 < E.count && fputc('\n', fd) == EOF) { fclose(fd); return -1; }
        }
        int failed = fflush(fd) != 0;
        if (!failed && fsync(fileno(fd)) != 0) failed = 1;
        if (fclose(fd) != 0) failed = 1;
        if (failed) return -1;
        set_filename(path);
        E.dirty=0; E.mtime=fileMtime(path); return 0;
    }

    /* sudo fallback: write local temp then sudo dd to preserve target mode/owner */
    char ltmp[1200];
    snprintf(ltmp, sizeof(ltmp), "/tmp/gcte-XXXXXX");
    int tfd = mkstemp(ltmp);
    if (tfd < 0) return -1;
    FILE *tf = fdopen(tfd, "w");
    if (!tf) { close(tfd); unlink(ltmp); return -1; }
    for (size_t i=0;i<E.count;i++) {
        if (E.lines[i].len) fwrite(E.lines[i].data,1,E.lines[i].len,tf);
        if (i+1 < E.count) fputc('\n', tf);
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
    int rc = system(cmd);
    unlink(ltmp);
    if (rc != 0) return -1;
    set_filename(path);
    E.dirty=0; E.mtime=fileMtime(path); return 0;
}

static int editorSave(void) {
    int ok = 0;
    if (E.sudo_mode) {
        if (editorSaveTo(E.filename, 1) == 0) ok = 1;
    }
    if (!ok && editorSaveTo(E.filename, 0) == 0) ok = 1;
    if (!ok && editorSaveTo(E.filename, 1) == 0) { E.sudo_mode = 1; ok = 1; }
    if (ok) { if (buf_count>0) bufSyncName(); }
    return ok ? 0 : -1;
}

static void editorInsertChar(int c) {
    if (E.cy == E.count) insertLine(E.count, "", 0);
    undoPush();
    lineInsertChar(&E.lines[E.cy], E.cx, c);
    E.cx++; E.dirty=1;
}
static void editorInsertNewline(void) {
    undoPush();
    if (E.cx == 0) {
        insertLine(E.cy, "", 0);
    } else {
        Line *l = &E.lines[E.cy];
        insertLine(E.cy+1, l->data + E.cx, l->len - E.cx);
        l = &E.lines[E.cy];
        l->len = E.cx;
        l->data[l->len] = '\0';
    }
    E.cy++; E.cx = 0; E.dirty=1;
}
static void editorDelChar(void) {
    if (E.cy >= E.count) return;
    if (E.cx == 0 && E.cy == 0) return;
    undoPush();
    Line *l = &E.lines[E.cy];
    if (E.cx > 0) {
        size_t prev = utf8_prev(l->data, l->len, E.cx);
        lineDelRange(l, prev, E.cx - prev);
        E.cx = prev; E.dirty=1;
    } else {
        size_t prev_len = E.lines[E.cy-1].len;
        lineAppend(&E.lines[E.cy-1], l->data, l->len);
        delLine(E.cy);
        E.cy--; E.cx = prev_len; E.dirty=1;
    }
}

static char *editorToString(size_t *out){
    size_t total=0; for(size_t i=0;i<E.count;i++){ total+=E.lines[i].len; if(i+1<E.count) total++; }
    char *s=(char*)xrealloc(NULL,total+1); size_t p=0;
    for(size_t i=0;i<E.count;i++){ if(E.lines[i].len){memcpy(s+p,E.lines[i].data,E.lines[i].len); p+=E.lines[i].len;} if(i+1<E.count) s[p++]='\n'; }
    s[p]='\0'; if(out)*out=p; return s;
}
static void editorFromString(const char *s,size_t len){
    for(size_t i=0;i<E.count;i++) freeLine(&E.lines[i]);
    E.count=0; size_t start=0;
    for(size_t i=0;i<=len;i++){ if(i==len||s[i]=='\n'){ insertLine(E.count, s+start, i-start); start=i+1; } }
    if(E.count==0) insertLine(0,"",0);
}
static void stackPush(Snap **st,size_t *len,size_t *cap,Snap sn){
    if(*len+1>*cap){ size_t ncap=*cap?*cap*2:64; *st=(Snap*)xrealloc(*st,ncap*sizeof(Snap)); *cap=ncap; }
    (*st)[(*len)++]=sn;
}
static void undoPush(void){
    if(undoing) return;
    size_t len=0; char *t=editorToString(&len);
    if(undo_len>0){ Snap *top=&undo_stack[undo_len-1]; if(top->cx==E.cx && top->cy==E.cy && strlen(top->text)==len && memcmp(top->text,t,len)==0){ free(t); return; } }
    Snap sn; sn.text=t; sn.cx=E.cx; sn.cy=E.cy; stackPush(&undo_stack,&undo_len,&undo_cap,sn);
    if(undo_len>200){ snapFree(&undo_stack[0]); memmove(&undo_stack[0],&undo_stack[1],(undo_len-1)*sizeof(Snap)); undo_len--; }
    for(size_t i=0;i<redo_len;i++) snapFree(&redo_stack[i]);
    redo_len=0;
}
static void editorUndo(void){
    if(undo_len==0){ setStatus(gnuchan_lang_is_turkish()?"Geri alinacak yok":"Nothing to undo"); return; }
    size_t len=0; char *t=editorToString(&len); Snap cur; cur.text=t; cur.cx=E.cx; cur.cy=E.cy; stackPush(&redo_stack,&redo_len,&redo_cap,cur);
    Snap sn=undo_stack[--undo_len]; undoing=1; editorFromString(sn.text, strlen(sn.text)); E.cx=sn.cx; E.cy=sn.cy; undoing=0; snapFree(&sn); E.dirty=1;
    setStatus(gnuchan_lang_is_turkish()?"Geri alindi":"Undo");
}
static void editorRedo(void){
    if(redo_len==0){ setStatus(gnuchan_lang_is_turkish()?"Yinelenecek yok":"Nothing to redo"); return; }
    size_t len=0; char *t=editorToString(&len); Snap cur; cur.text=t; cur.cx=E.cx; cur.cy=E.cy; stackPush(&undo_stack,&undo_len,&undo_cap,cur);
    Snap sn=redo_stack[--redo_len]; undoing=1; editorFromString(sn.text, strlen(sn.text)); E.cx=sn.cx; E.cy=sn.cy; undoing=0; snapFree(&sn); E.dirty=1;
    setStatus(gnuchan_lang_is_turkish()?"Yinelendi":"Redo");
}

static void editorDelForward(void) {
    if (E.cy >= E.count) return;
    undoPush();
    Line *l = &E.lines[E.cy];
    if (E.cx < l->len) {
        size_t next = utf8_next(l->data, l->len, E.cx);
        lineDelRange(l, E.cx, next - E.cx); E.dirty=1;
    } else if (E.cy + 1 < E.count) {
        lineAppend(l, E.lines[E.cy+1].data, E.lines[E.cy+1].len);
        delLine(E.cy+1); E.dirty=1;
    }
}

enum EditorKey {
  KEY_NULL = 0,
  CTRL_C = 3,
  CTRL_S = 19,
  CTRL_Q = 17,
  BACKSPACE = 127,
  ARROW_LEFT = 1000,
  ARROW_RIGHT,
  ARROW_UP,
  ARROW_DOWN,
  DEL_KEY,
  HOME_KEY,
  END_KEY,
  PAGE_UP,
  PAGE_DOWN,
  ESC_KEY = 27
};

static int readKey(void) {
    int nread; char c;
    while ((nread = (int)read(STDIN_FILENO, &c, 1)) != 1) {
        if (nread == -1 && errno != EAGAIN) die("read");
    }
    if (c == '\x1b') {
        char seq[3];
        if (read(STDIN_FILENO, &seq[0], 1) != 1) return ESC_KEY;
        if (read(STDIN_FILENO, &seq[1], 1) != 1) return ESC_KEY;
        if (seq[0] == '[') {
            if (seq[1] >= '0' && seq[1] <= '9') {
                if (read(STDIN_FILENO, &seq[2], 1) != 1) return ESC_KEY;
                if (seq[2] == '~') {
                    switch (seq[1]) {
                        case '1': return HOME_KEY;
                        case '3': return DEL_KEY;
                        case '4': return END_KEY;
                        case '5': return PAGE_UP;
                        case '6': return PAGE_DOWN;
                        case '7': return HOME_KEY;
                        case '8': return END_KEY;
                    }
                }
            } else {
                switch (seq[1]) {
                    case 'A': return ARROW_UP;
                    case 'B': return ARROW_DOWN;
                    case 'C': return ARROW_RIGHT;
                    case 'D': return ARROW_LEFT;
                    case 'H': return HOME_KEY;
                    case 'F': return END_KEY;
                }
            }
        } else if (seq[0] == 'O') {
            switch (seq[1]) {
                case 'H': return HOME_KEY;
                case 'F': return END_KEY;
            }
        }
        return ESC_KEY;
    }
    return (unsigned char)c;
}

static void editorScroll(void) {
    int gw = gutterWidth();
    int textcols = screencols - gw;
    if (textcols < 1) textcols = 1;
    if (E.cy < E.rowoff) E.rowoff = E.cy;
    if (E.cy >= E.rowoff + (size_t)(screenrows - 2)) E.rowoff = E.cy - (size_t)(screenrows - 2) + 1;
    size_t rx = 0;
    if (E.cy < E.count) {
        for (size_t i=0;i<E.cx && i<E.lines[E.cy].len;i++) {
            if (E.lines[E.cy].data[i] == '\t') rx += 4 - (rx % 4);
            else rx++;
        }
    }
    if (rx < E.coloff) E.coloff = rx;
    if (rx >= E.coloff + (size_t)textcols) E.coloff = rx - (size_t)textcols + 1;
}

static void abAppend(char **b, size_t *len, size_t *cap, const char *s, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t ncap = *cap ? *cap * 2 : 1024;
        while (ncap < *len + n + 1) ncap *= 2;
        *b = (char*)xrealloc(*b, ncap); *cap = ncap;
    }
    memcpy(*b + *len, s, n); *len += n; (*b)[*len] = '\0';
}

static int gutterWidth(void){
    if(!show_line_numbers) return 0;
    int n=1; size_t c=E.count?E.count:1; while(c>=10){c/=10;n++;}
    if(n<3) n=3;
    return n+1; /* "NNN " */
}

static void editorDrawRows(char **ab, size_t *len, size_t *cap) {
    int gw = gutterWidth();
    size_t sel_a=0, sel_b=0; int has_sel = 0;
    if (mode == MODE_VISUAL_LINE) { getSelectionRange(&sel_a,&sel_b); has_sel=1; }
    for (int y=0; y<screenrows-2; y++) {
        size_t filerow = E.rowoff + (size_t)y;
        int selected = (has_sel && filerow >= sel_a && filerow <= sel_b);
        if (selected) abAppend(ab,len,cap,"\x1b[7m",4);
        if (filerow >= E.count) {
            if (gw>0) { for(int i=0;i<gw-1;i++) abAppend(ab,len,cap," ",1); abAppend(ab,len,cap,"~",1); }
            else abAppend(ab,len,cap,"~",1);
        } else {
            if (gw>0) {
                char gn[32]; int w = gw-1; if (w<1) w=1; if (w>20) w=20; snprintf(gn,sizeof(gn),"%*zu ", w, filerow+1);
                abAppend(ab,len,cap,gn,strlen(gn));
            }
            /* render line with tabs expanded */
            char rbuf[4096]; size_t rlen=0;
            Line *l = &E.lines[filerow];
            for (size_t i=0;i<l->len && rlen+8 < sizeof(rbuf); i++) {
                if (l->data[i] == '\t') { do { rbuf[rlen++]=' '; } while ((rlen % 4)!=0 && rlen+1 < sizeof(rbuf)); }
                else rbuf[rlen++] = l->data[i];
            }
            size_t start = E.coloff;
            if (start > rlen) start = rlen;
            size_t avail = rlen - start;
            int textcols = screencols - gw;
            if (textcols < 1) textcols = 1;
            if (avail > (size_t)textcols) avail = (size_t)textcols;
            if (avail > 0) abAppend(ab,len,cap, rbuf + start, avail);
        }
        abAppend(ab,len,cap,"\x1b[K",3);
        if (selected) abAppend(ab,len,cap,"\x1b[m",3);
        abAppend(ab,len,cap,"\r\n",2);
    }
}

static void editorDrawStatusBar(char **ab, size_t *len, size_t *cap) {
    abAppend(ab,len,cap,"\x1b[7m",4);
    char status[256], rstatus[256];
    const char *mname = (mode==MODE_INSERT) ? (gnuchan_lang_is_turkish()?"EKLE":"INSERT")
                      : (mode==MODE_COMMAND ? (gnuchan_lang_is_turkish()?"KOMUT":"COMMAND")
                      : (mode==MODE_VISUAL_LINE ? (gnuchan_lang_is_turkish()?"GORSEL":"VISUAL")
                      : "NORMAL"));
    snprintf(status, sizeof(status), " [%d/%d] %.35s %s%s", buf_cur+1, buf_count>0?buf_count:1, E.filename, E.dirty?"[+]":"", E.sudo_mode?" [sudo]":"");
    snprintf(rstatus, sizeof(rstatus), " %s | Ln %zu/%zu Col %zu ", mname, E.cy+1, E.count, E.cx+1);
    int slen = (int)strlen(status);
    int rlen = (int)strlen(rstatus);
    if (slen > screencols) slen = screencols;
    abAppend(ab,len,cap,status,(size_t)slen);
    while (slen < screencols) {
        if (screencols - slen == rlen) { abAppend(ab,len,cap,rstatus,(size_t)rlen); break; }
        abAppend(ab,len,cap," ",1); slen++;
    }
    abAppend(ab,len,cap,"\x1b[m",3);
    abAppend(ab,len,cap,"\r\n",2);
}

static void editorDrawMessageBar(char **ab, size_t *len, size_t *cap) {
    abAppend(ab,len,cap,"\x1b[K",3);
    if (mode == MODE_COMMAND) {
        char buf[300];
        snprintf(buf,sizeof(buf),"%c%.*s", cmd_is_search ? '/' : ':', (int)cmdlen, cmdbuf);
        size_t bl = strlen(buf); if (bl > (size_t)screencols) bl = (size_t)screencols;
        abAppend(ab,len,cap,buf,bl);
    } else {
        int msglen = (int)strlen(statusmsg);
        if (msglen && time(NULL) - statusmsg_time < 5) {
            if (msglen > screencols) msglen = screencols;
            abAppend(ab,len,cap,statusmsg,(size_t)msglen);
        }
    }
}

static void editorRefreshScreen(void) {
    editorScroll();
    char *ab=NULL; size_t len=0, cap=0;
    abAppend(&ab,&len,&cap,"\x1b[?25l",6);
    abAppend(&ab,&len,&cap,"\x1b[H",3);
    editorDrawRows(&ab,&len,&cap);
    editorDrawStatusBar(&ab,&len,&cap);
    editorDrawMessageBar(&ab,&len,&cap);

    /* cursor position */
    size_t rx = 0;
    if (E.cy < E.count) {
        for (size_t i=0;i<E.cx && i<E.lines[E.cy].len;i++) {
            if (E.lines[E.cy].data[i] == '\t') rx += 4 - (rx % 4);
            else rx++;
        }
    }
    char buf[64];
    int gw = gutterWidth();
    int currow = (int)(E.cy - E.rowoff) + 1;
    int curcol = (int)(rx - E.coloff) + 1 + gw;
    if (mode == MODE_COMMAND) { currow = screenrows; curcol = (int)cmdlen + 2; }
    snprintf(buf,sizeof(buf),"\x1b[%d;%dH", currow, curcol);
    abAppend(&ab,&len,&cap,buf,strlen(buf));
    abAppend(&ab,&len,&cap,"\x1b[?25h",6);
    write(STDOUT_FILENO, ab, len);
    free(ab);
}

static int editorFindNext(const char *needle) {
    if (!needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (size_t i=0;i<E.count;i++) {
        size_t row = (E.cy + i) % E.count;
        size_t start = 0;
        if (row == E.cy) start = E.cx + 1;
        if (start > E.lines[row].len) start = E.lines[row].len;
        for (size_t x=start; x + nlen <= E.lines[row].len; x++) {
            if (memcmp(E.lines[row].data + x, needle, nlen)==0) { E.cy=row; E.cx=x; return 1; }
        }
        if (row != E.cy) {
            for (size_t x=0; x + nlen <= E.lines[row].len; x++) {
                if (memcmp(E.lines[row].data + x, needle, nlen)==0) { E.cy=row; E.cx=x; return 1; }
            }
        }
    }
    return 0;
}

static void editorMoveCursor(int key) {
    if (E.count == 0 || !E.lines) {
        E.count = 0;
        E.cx = E.cy = 0;
        return;
    }
    if (E.cy >= E.count) {
        E.cy = E.count - 1;
    }
    Line *row = &E.lines[E.cy];
    switch (key) {
        case ARROW_LEFT:
            if (row && E.cx > 0) E.cx = utf8_prev(row->data, row->len, E.cx);
            else if (E.cy > 0) { E.cy--; E.cx = E.lines[E.cy].len; }
            break;
        case ARROW_RIGHT:
            if (row && E.cx < row->len) E.cx = utf8_next(row->data, row->len, E.cx);
            else if (row && E.cy + 1 < E.count) { E.cy++; E.cx = 0; }
            break;
        case ARROW_UP:
            if (E.cy > 0) E.cy--;
            break;
        case ARROW_DOWN:
            if (E.cy + 1 < E.count) E.cy++;
            break;
    }
    row = (E.cy >= E.count) ? NULL : &E.lines[E.cy];
    size_t rowlen = row ? row->len : 0;
    if (E.cx > rowlen) E.cx = rowlen;
    /* snap to utf8 boundary */
    if (row && E.cx < row->len) {
        while (E.cx > 0 && (((unsigned char)row->data[E.cx] & 0xC0) == 0x80)) E.cx--;
    }
}

static void execCommand(const char *cmd) {
    while (*cmd == ' ') cmd++;
    if (fileChangedOnDisk() && strcmp(cmd,"e!")!=0 && strcmp(cmd,"q!")!=0 && strcmp(cmd,"w")!=0 && strcmp(cmd,"w!")!=0 && strcmp(cmd,"wq")!=0 && strcmp(cmd,"wq!")!=0 && strcmp(cmd,"q")!=0) {
        setStatus(gnuchan_lang_is_turkish()?"Uyari: dosya diskte degisti (:e! yukle / :w! ustune yaz)":"Warning: file changed on disk (:e! reload / :w! overwrite)");
        return;
    }
    if (strcmp(cmd, "q") == 0) {
        if (E.dirty) { setStatus(gnuchan_lang_is_turkish()?"Kaydedilmemis degisiklik! :q! veya :wq":"Unsaved changes! Use :q! or :wq"); return; }
        write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7); disableRawMode(); exit(0);
    } else if (strcmp(cmd, "q!") == 0) {
        write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7); disableRawMode(); exit(0);
    } else if (strcmp(cmd, "w") == 0) {
        if (strcmp(E.filename, "untitled.txt")==0) {
            mode = MODE_COMMAND; cmd_is_search=0;
            const char *pref = "w ";
            cmdlen = strlen(pref); if(cmdlen>=sizeof(cmdbuf)) cmdlen=sizeof(cmdbuf)-1;
            memcpy(cmdbuf,pref,cmdlen); cmdbuf[cmdlen]='\0';
            setStatus(gnuchan_lang_is_turkish()?"Dosya adi girin: :w <ad>":"Enter filename: :w <name>");
            return;
        }
        if (editorSave() == 0) setStatus(gnuchan_lang_is_turkish()?"Kaydedildi: %s":"Saved: %s", E.filename);
        else setStatus(gnuchan_lang_is_turkish()?"Kaydetme hatasi: %s":"Save failed: %s", strerror(errno));
    } else if (strncmp(cmd, "w ", 2) == 0) {
        const char *path = cmd+2; while (*path==' ') path++;
        if (editorSaveTo(path, 0) == 0) setStatus(gnuchan_lang_is_turkish()?"Kaydedildi: %s":"Saved: %s", path);
        else if (editorSaveTo(path, 1) == 0) setStatus(gnuchan_lang_is_turkish()?"Kaydedildi (sudo): %s":"Saved (sudo): %s", path);
        else setStatus(gnuchan_lang_is_turkish()?"Kaydetme hatasi: %s":"Save failed: %s", strerror(errno));
    } else if (strcmp(cmd, "wq") == 0 || strcmp(cmd, "x") == 0) {
        if (strcmp(E.filename,"untitled.txt")==0) {
            mode = MODE_COMMAND; cmd_is_search=0;
            const char *pref = "w ";
            cmdlen = strlen(pref); if(cmdlen>=sizeof(cmdbuf)) cmdlen=sizeof(cmdbuf)-1;
            memcpy(cmdbuf,pref,cmdlen); cmdbuf[cmdlen]='\0';
            setStatus(gnuchan_lang_is_turkish()?"Dosya adi girin (:w <ad> sonra :q)":"Enter filename (:w <name> then :q)");
            return;
        }
        if (editorSave() == 0) { write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7); disableRawMode(); exit(0); }
        else setStatus(gnuchan_lang_is_turkish()?"Kaydetme hatasi: %s":"Save failed: %s", strerror(errno));
    } else if (strcmp(cmd, "wq!") == 0) {
        if (editorSaveTo(E.filename,1) == 0) { write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7); disableRawMode(); exit(0); }
        else setStatus(gnuchan_lang_is_turkish()?"Kaydetme hatasi: %s":"Save failed: %s", strerror(errno));
    } else if (strcmp(cmd, "ls") == 0 || strcmp(cmd, "buffers") == 0) {
        bufEnsureCurrent(); bufList();
    } else if (strcmp(cmd, "bn") == 0 || strcmp(cmd, "bnext") == 0) {
        bufEnsureCurrent(); if (buf_count>0) { bufSwitch((buf_cur+1)%buf_count); setStatus("Buffer %d/%d: %s", buf_cur+1, buf_count, E.filename); }
    } else if (strcmp(cmd, "bp") == 0 || strcmp(cmd, "bprev") == 0) {
        bufEnsureCurrent(); if (buf_count>0) { bufSwitch((buf_cur-1+buf_count)%buf_count); setStatus("Buffer %d/%d: %s", buf_cur+1, buf_count, E.filename); }
    } else if (strncmp(cmd, "b ", 2) == 0) {
        int n = atoi(cmd+2);
        if (n>=1 && n<=buf_count) { bufEnsureCurrent(); bufSwitch(n-1); setStatus("Buffer %d/%d: %s", buf_cur+1, buf_count, E.filename); }
        else setStatus("Buffer not found");
    } else if (strcmp(cmd, "bd") == 0 || strcmp(cmd, "bdelete") == 0) {
        bufEnsureCurrent();
        if (E.dirty) { setStatus(gnuchan_lang_is_turkish()?"Kaydedilmemis degisiklik!":"Unsaved changes!"); return; }
        if (buf_count <= 1) { setStatus(gnuchan_lang_is_turkish()?"Son tampon":"Last buffer"); return; }
        /* free current buffer lines */
        for(size_t i=0;i<E.count;i++) freeLine(&E.lines[i]);
        free(E.lines);
        for(int i=buf_cur;i<buf_count-1;i++) buffers[i]=buffers[i+1];
        buf_count--; if(buf_cur>=buf_count) buf_cur=buf_count-1;
        E = buffers[buf_cur].e;
        setStatus("Buffer %d/%d: %s", buf_cur+1, buf_count, E.filename);
    } else if (strcmp(cmd, "e!") == 0) {
        if (editorOpen(E.filename) == 0) { bufSyncName(); setStatus(gnuchan_lang_is_turkish()?"Yeniden yuklendi":"Reloaded"); }
        else setStatus(gnuchan_lang_is_turkish()?"Acilamadi":"Open failed");
    } else if (strncmp(cmd, "e ", 2) == 0) {
        const char *path = cmd+2; while (*path==' ') path++;
        if (E.dirty) { setStatus(gnuchan_lang_is_turkish()?"Kaydedilmemis degisiklik! (:e! zorla)":"Unsaved changes! (:e! to force)"); return; }
        bufEnsureCurrent();
        /* if current is just an empty untitled buffer, reuse it */
        int reuse = (buf_count==1 && !E.dirty && strcmp(E.filename,"untitled.txt")==0 && E.count==1 && E.lines[0].len==0);
        if (!reuse) {
            if (bufAddCurrentAsNew(path) != 0) { setStatus("Buffer limit"); return; }
        }
        if (editorOpen(path) == 0) {
            bufSyncName();
            if (access(path, R_OK)==0) setStatus(gnuchan_lang_is_turkish()?"Acildi: %s":"Opened: %s", path);
            else setStatus(gnuchan_lang_is_turkish()?"Acildi (sudo): %s":"Opened (sudo): %s", path);
        } else if (access(path, F_OK) == 0) {
            setStatus(gnuchan_lang_is_turkish()?"Dosya okunamadi":"Could not read existing file");
        } else { /* new file */
            set_filename(path); E.dirty=0; E.mtime=0; E.sudo_mode=0; bufSyncName();
            setStatus(gnuchan_lang_is_turkish()?"Yeni dosya: %s":"New file: %s", path);
        }
    } else if (strcmp(cmd, "set nu") == 0 || strcmp(cmd, "set number") == 0 || strcmp(cmd, "nu") == 0) {
        show_line_numbers = 1;
    } else if (strcmp(cmd, "set nonu") == 0 || strcmp(cmd, "set nonumber") == 0 || strcmp(cmd, "nonu") == 0) {
        show_line_numbers = 0;
    } else if (strcmp(cmd, "version") == 0 || strcmp(cmd, "ver") == 0) {
        setStatus("GnuChanTextEditor-tui 1.0");
    } else if (strcmp(cmd, "help") == 0) {
        setStatus("i/Esc  :w :q :wq :q! :w!  /search n  u/Ctrl+R undo/redo  yy p/P  :%s/a/b/g  :N  :set nu/nonu");
    } else if (strncmp(cmd, "%s/", 3) == 0 || strncmp(cmd, "s/", 2) == 0) {
        int all_lines = (cmd[0] == '%');
        const char *p = all_lines ? cmd+3 : cmd+2;
        /* parse /old/new/g */
        char old[256]={0}, newv[256]={0}; int gflag=0;
        size_t i=0; while(p[i] && p[i] != '/' && i < sizeof(old)-1){ old[i]=p[i]; i++; } old[i]='\0';
        if (p[i]=='/') i++;
        size_t j=0; while(p[i] && p[i] != '/' && j < sizeof(newv)-1){ newv[j++]=p[i++]; } newv[j]='\0';
        if (p[i]=='/') { i++; if (strchr(p+i,'g')) gflag=1; }
        if (old[0]) {
            undoPush();
            int count=0;
            size_t y0 = all_lines ? 0 : E.cy;
            size_t y1 = all_lines ? E.count : (E.cy+1);
            for (size_t y=y0; y<y1 && y<E.count; y++) {
                Line *l=&E.lines[y]; size_t pos=0; size_t olen=strlen(old), nlen=strlen(newv);
                while (pos + olen <= l->len) {
                    if (memcmp(l->data+pos, old, olen)==0) {
                        char *nb=(char*)malloc(l->len - olen + nlen + 1);
                        memcpy(nb, l->data, pos); memcpy(nb+pos, newv, nlen); memcpy(nb+pos+nlen, l->data+pos+olen, l->len-pos-olen);
                        size_t nsz = l->len - olen + nlen; nb[nsz]='\0';
                        free(l->data); l->data=nb; l->len=nsz; l->cap=nsz+1;
                        pos += nlen; count++; E.dirty=1;
                        if (!gflag) break;
                    } else pos++;
                }
            }
            setStatus(count ? (gnuchan_lang_is_turkish()?"Degistirildi: %d":"Replaced: %d") : (gnuchan_lang_is_turkish()?"Bulunamadi":"Not found"), count);
        }
    } else if (cmd[0] == '\0') {
        /* nothing */
    } else {
        /* :N goto line */
        char *endp=NULL; long ln = strtol(cmd,&endp,10);
        if (endp && *endp=='\0' && ln>0) {
            if ((size_t)ln > E.count) ln = (long)E.count;
            E.cy = (size_t)ln - 1; E.cx = 0;
        } else {
            setStatus(gnuchan_lang_is_turkish()?"Bilinmeyen komut: %s":"Unknown command: %s", cmd);
        }
    }
}

static void editorYankLine(void){
    if(E.cy>=E.count) return;
    free(yankbuf);
    yanklen = E.lines[E.cy].len;
    yankbuf = (char*)malloc(yanklen+1);
    if(!yankbuf){ yanklen=0; return; }
    memcpy(yankbuf, E.lines[E.cy].data, yanklen); yankbuf[yanklen]='\0';
    setStatus(gnuchan_lang_is_turkish()?"Satir kopyalandi":"Line yanked");
}
static void editorPaste(int after){
    if(!yankbuf) { setStatus(gnuchan_lang_is_turkish()?"Pano bos":"Nothing to paste"); return; }
    undoPush();
    size_t at = after ? (E.cy + 1) : E.cy;
    if(at > E.count) at = E.count;
    /* handle multi-line yank */
    size_t start=0; size_t last_at=at;
    for(size_t i=0;i<=yanklen;i++){
        if(i==yanklen || yankbuf[i]=='\n'){
            insertLine(last_at, yankbuf+start, i-start);
            last_at++;
            start=i+1;
        }
    }
    E.cy = (last_at>at) ? (last_at-1) : at;
    E.cx = 0; E.dirty=1;
    setStatus(gnuchan_lang_is_turkish()?"Yapistirildi":"Pasted");
}

static void processNormal(int c) {
    static int pending_d = 0;
    static int pending_y = 0;
    static int pending_g = 0;
    static int pending_Z = 0;
    if (pending_d) {
        pending_d = 0;
        if (c == 'd') {
            /* delete line (yank) */
            editorYankLine();
            undoPush();
            if (E.count > 1) { delLine(E.cy); if (E.cy >= E.count) E.cy = E.count-1; E.cx=0; E.dirty=1; }
            else { E.lines[0].len=0; E.lines[0].data[0]='\0'; E.cx=0; E.dirty=1; }
            setStatus(gnuchan_lang_is_turkish()?"Satir silindi":"Line deleted");
            return;
        }
        /* unknown sequence, ignore */
    }
    if (pending_y) {
        pending_y = 0;
        if (c == 'y') { editorYankLine(); return; }
    }
    if (pending_g) {
        pending_g = 0;
        if (c == 'g') { E.cy = 0; E.cx = 0; return; }
        /* else ignore */
    }
    if (pending_Z) {
        pending_Z = 0;
        if (c == 'Z') {
            if (E.dirty) { if (editorSave()!=0) { setStatus(gnuchan_lang_is_turkish()?"Kaydetme hatasi":"Save failed"); return; } }
            write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7); disableRawMode(); exit(0);
        }
        return;
    }
    switch (c) {
        case ':': mode = MODE_COMMAND; cmd_is_search=0; cmdlen=0; cmdbuf[0]='\0'; break;
        case '/': mode = MODE_COMMAND; cmd_is_search=1; cmdlen=0; cmdbuf[0]='\0'; break;
        case 'n':
            if (last_search[0]) { if (!editorFindNext(last_search)) setStatus(gnuchan_lang_is_turkish()?"Bulunamadi":"Not found"); }
            else setStatus(gnuchan_lang_is_turkish()?"Arama yok":"No search");
            break;
        case 'u': editorUndo(); break;
        case 18: editorRedo(); break; /* Ctrl+R */
        case 'i': mode = MODE_INSERT; break;
        case 'a': mode = MODE_INSERT; if (E.cy < E.count && E.cx < E.lines[E.cy].len) E.cx++; break;
        case 'I': mode = MODE_INSERT; E.cx = 0; break;
        case 'A': mode = MODE_INSERT; if (E.cy < E.count) E.cx = E.lines[E.cy].len; break;
        case 'o':
            if (E.cy >= E.count) insertLine(E.count,"",0);
            insertLine(E.cy+1, "", 0); E.cy++; E.cx=0; E.dirty=1; mode = MODE_INSERT; break;
        case 'O':
            insertLine(E.cy, "", 0); E.cx=0; E.dirty=1; mode = MODE_INSERT; break;
        case 'h': case ARROW_LEFT: editorMoveCursor(ARROW_LEFT); break;
        case 'l': case ARROW_RIGHT: editorMoveCursor(ARROW_RIGHT); break;
        case 'j': case ARROW_DOWN: editorMoveCursor(ARROW_DOWN); break;
        case 'k': case ARROW_UP: editorMoveCursor(ARROW_UP); break;
        case '0': case HOME_KEY: E.cx = 0; break;
        case '$': case END_KEY: if (E.cy < E.count) E.cx = E.lines[E.cy].len; break;
        case 'G': E.cy = E.count ? E.count-1 : 0; E.cx = 0; break;
        case 'g': pending_g = 1; break;
        case 'x': if (E.cy < E.count && E.cx < E.lines[E.cy].len) { editorDelForward(); } break;
        case 'd': pending_d = 1; break;
        case 'y': pending_y = 1; break;
        case 'p': editorPaste(1); break;
        case 'P': editorPaste(0); break;
        case 'Z': pending_Z = 1; break;
        case 'V': mode = MODE_VISUAL_LINE; sel_start = E.cy; setStatus(gnuchan_lang_is_turkish()?"VISUAL LINE (y:kopyala d:sil Esc:iptal)":"VISUAL LINE (y:yank d:delete Esc:cancel)"); break;
        case PAGE_DOWN: {
            int times = screenrows-2; while(times--) editorMoveCursor(ARROW_DOWN); break; }
        case PAGE_UP: {
            int times = screenrows-2; while(times--) editorMoveCursor(ARROW_UP); break; }
        case CTRL_S:
            if (editorSave()==0) setStatus(gnuchan_lang_is_turkish()?"Kaydedildi":"Saved");
            else setStatus(gnuchan_lang_is_turkish()?"Kaydetme hatasi (sudo dene: :w)":"Save failed (try :w)");
            break;
        case CTRL_Q:
            if (E.dirty) setStatus(gnuchan_lang_is_turkish()?"Kaydedilmemis degisiklik! :q! kullan":"Unsaved changes! Use :q!");
            else { write(STDOUT_FILENO, "\x1b[2J\x1b[H", 7); disableRawMode(); exit(0); }
            break;
        case 12: /* Ctrl+L redraw */ break;
        case BACKSPACE:
        case 8: editorMoveCursor(ARROW_LEFT); break;
        case '\r':
        case '\n': editorMoveCursor(ARROW_DOWN); break;
        case 7: /* Ctrl+G info */
            setStatus("%s%s  Ln %zu/%zu Col %zu%s", E.filename, E.dirty?" [+]":"", E.cy+1, E.count, E.cx+1, fileChangedOnDisk()?" [disk-changed]":"");
            break;
        default: break;
    }
}

static void processInsert(int c) {
    switch (c) {
        case ESC_KEY: mode = MODE_NORMAL; if (E.cx>0) E.cx--; break;
        case '\r':
        case '\n': editorInsertNewline(); break;
        case BACKSPACE:
        case 8: editorDelChar(); break;
        case DEL_KEY: editorDelForward(); break;
        case ARROW_LEFT: editorMoveCursor(ARROW_LEFT); break;
        case ARROW_RIGHT: editorMoveCursor(ARROW_RIGHT); break;
        case ARROW_UP: editorMoveCursor(ARROW_UP); break;
        case ARROW_DOWN: editorMoveCursor(ARROW_DOWN); break;
        case HOME_KEY: E.cx = 0; break;
        case END_KEY: if (E.cy < E.count) E.cx = E.lines[E.cy].len; break;
        case PAGE_UP: { int t=screenrows-2; while(t--) editorMoveCursor(ARROW_UP); } break;
        case PAGE_DOWN: { int t=screenrows-2; while(t--) editorMoveCursor(ARROW_DOWN); } break;
        case CTRL_S:
            if (strcmp(E.filename,"untitled.txt")==0) {
                mode = MODE_COMMAND; cmd_is_search=0;
                const char *pref = "w ";
                cmdlen = strlen(pref); if(cmdlen>=sizeof(cmdbuf)) cmdlen=sizeof(cmdbuf)-1;
                memcpy(cmdbuf,pref,cmdlen); cmdbuf[cmdlen]='\0';
                setStatus(gnuchan_lang_is_turkish()?"Dosya adi girin: :w <ad>":"Enter filename: :w <name>");
            } else if (editorSave()==0) setStatus(gnuchan_lang_is_turkish()?"Kaydedildi":"Saved");
            else setStatus(gnuchan_lang_is_turkish()?"Kaydetme hatasi (:w! sudo)":"Save failed (:w! sudo)");
            break;
        case CTRL_Q: break;
        case '\t': {
            /* insert spaces for tab */
            for (int i=0;i<4;i++) editorInsertChar(' ');
            break; }
        default:
            if (c >= 32 && c < 127) editorInsertChar(c);
            /* basic utf-8 passthrough: read remaining bytes */
            else if ((unsigned char)c >= 0xC0) {
                char ub[8]; int ulen = 0; ub[ulen++] = (char)c;
                int need = ((unsigned char)c >= 0xF0) ? 4 : ((unsigned char)c >= 0xE0) ? 3 : 2;
                while (ulen < need) {
                    char b; if (read(STDIN_FILENO,&b,1)!=1) break; ub[ulen++]=b;
                }
                /* insert raw bytes */
                for (int i=0;i<ulen;i++) editorInsertChar((unsigned char)ub[i]);
            }
            break;
    }
}

static void processCommand(int c) {
    switch (c) {
        case ESC_KEY:
            mode = MODE_NORMAL; cmdlen=0; cmdbuf[0]='\0'; cmd_is_search=0; break;
        case '\r': case '\n': {
            char cmd[256]; memcpy(cmd, cmdbuf, cmdlen); cmd[cmdlen]='\0';
            int was_search = cmd_is_search;
            mode = MODE_NORMAL; cmdlen=0; cmdbuf[0]='\0'; cmd_is_search=0;
            if (was_search) {
                if (cmd[0]) { strncpy(last_search, cmd, sizeof(last_search)-1); last_search[sizeof(last_search)-1]='\0'; }
                if (last_search[0]) { if (!editorFindNext(last_search)) setStatus(gnuchan_lang_is_turkish()?"Bulunamadi: %s":"Not found: %s", last_search); }
            } else {
                execCommand(cmd);
            }
            break; }
        case BACKSPACE: case 8:
            if (cmdlen>0) { cmdlen--; cmdbuf[cmdlen]='\0'; }
            else { mode = MODE_NORMAL; }
            break;
        default:
            if (c >= 32 && c < 127 && cmdlen + 1 < sizeof(cmdbuf)) {
                cmdbuf[cmdlen++] = (char)c; cmdbuf[cmdlen]='\0';
            }
            break;
    }
}

static void getSelectionRange(size_t *a,size_t *b){
    *a = sel_start < E.cy ? sel_start : E.cy;
    *b = sel_start < E.cy ? E.cy : sel_start;
    if (*b >= E.count) *b = E.count ? E.count-1 : 0;
}
static void yankRange(size_t a,size_t b){
    /* store as multiple lines joined by \n */
    size_t total=0; for(size_t i=a;i<=b && i<E.count;i++){ total += E.lines[i].len + 1; }
    free(yankbuf); yankbuf=(char*)malloc(total+1); yanklen=0;
    if(!yankbuf) return;
    for(size_t i=a;i<=b && i<E.count;i++){
        memcpy(yankbuf+yanklen, E.lines[i].data, E.lines[i].len); yanklen+=E.lines[i].len;
        if(i<b) { yankbuf[yanklen++]='\n'; }
    }
    yankbuf[yanklen]='\0';
}
static void deleteRange(size_t a,size_t b){
    if (E.count == 0) return;
    if(b>=E.count) b=E.count-1;
    if(a>b) return;
    undoPush();
    for(size_t i=b+1;i> a; i--) { delLine(i-1); }
    if (E.count == 0) insertLine(0, "", 0);
    E.cy = a < E.count ? a : E.count - 1;
    E.cx=0; E.dirty=1;
}
static void processVisualLine(int c){
    switch(c){
        case ESC_KEY: mode=MODE_NORMAL; setStatus(""); return;
        case 'h': case ARROW_LEFT: editorMoveCursor(ARROW_LEFT); break;
        case 'j': case ARROW_DOWN: editorMoveCursor(ARROW_DOWN); break;
        case 'k': case ARROW_UP: editorMoveCursor(ARROW_UP); break;
        case 'l': case ARROW_RIGHT: editorMoveCursor(ARROW_RIGHT); break;
        case 'G': E.cy = E.count?E.count-1:0; E.cx=0; break;
        case 'g': E.cy = 0; E.cx=0; break;
        case 'y': {
            size_t a,b; getSelectionRange(&a,&b); yankRange(a,b); mode=MODE_NORMAL; setStatus(gnuchan_lang_is_turkish()?"Secim kopyalandi":"Selection yanked"); return;
        }
        case 'd': case 'x': {
            size_t a,b; getSelectionRange(&a,&b); yankRange(a,b); deleteRange(a,b); mode=MODE_NORMAL; setStatus(gnuchan_lang_is_turkish()?"Secim silindi":"Selection deleted"); return;
        }
        default: break;
    }
    /* clamp */
    if(E.cy>=E.count) E.cy=E.count?E.count-1:0;
}

static void editorProcessKeypress(void) {
    int c = readKey();
    if (mode == MODE_NORMAL) processNormal(c);
    else if (mode == MODE_INSERT) processInsert(c);
    else if (mode == MODE_COMMAND) processCommand(c);
    else if (mode == MODE_VISUAL_LINE) processVisualLine(c);
}

static void handleSigWinch(int sig) { (void)sig; updateWindowSize(); /* redraw happens in loop */ }

int main(int argc, char **argv) {
    (void)gnuchan_crash_notify_install("GnuChanTextEditor");
    setlocale(LC_ALL, "");
    gnuchan_lang_init();
    editorInit();

    if (argc >= 2 && (strcmp(argv[1], "--version")==0 || strcmp(argv[1], "-v")==0)) {
        printf("GnuChanTextEditor-tui 1.0\n");
        return 0;
    }
    if (argc >= 2 && (strcmp(argv[1], "--help")==0 || strcmp(argv[1], "-h")==0)) {
        printf("GnuChanTextEditor-tui - terminal text editor\n");
        printf("Usage: %s [file]\n\n", argv[0]);
        printf("Modes: NORMAL / INSERT / COMMAND (:)\n");
        printf("  i,a,o,O  enter insert mode\n");
        printf("  Esc      back to normal mode\n");
        printf("  :w :q :wq :q!  save/quit\n");
        printf("  Ctrl+S save, Ctrl+Q quit\n");
        printf("  h j k l / arrows move, dd delete line, x delete char\n");
        printf("Saves with sudo tee fallback when permission denied.\n");
        return 0;
    }

    if (argc >= 2) {
        if (editorOpen(argv[1]) != 0) {
            set_filename(argv[1]);
            if (access(argv[1], F_OK) == 0) setStatus(gnuchan_lang_is_turkish()?"Dosya okunamadi (izin?) - bos tampon":"Cannot open file (permission?) - empty buffer");
            else setStatus(gnuchan_lang_is_turkish()?"Yeni dosya: %s":"New file: %s", E.filename);
        } else if (access(E.filename, W_OK) != 0) {
            setStatus(gnuchan_lang_is_turkish()?"Salt okunur/izinsiz dosya (kayit icin :w! sudo)":"Read-only/no-write file (use :w! for sudo save)");
        }
    }
    bufEnsureCurrent();

    enableRawMode();
    updateWindowSize();
    signal(SIGWINCH, handleSigWinch);

    setStatus(gnuchan_lang_is_turkish()
        ? "NORMAL | i:ekle :w kaydet :q cik :wq :w! sudo /ara n sonraki u geri"
        : "NORMAL | i:insert :w save :q quit :wq :w! sudo /search n next u undo");

    while (1) {
        updateWindowSize();
        editorRefreshScreen();
        editorProcessKeypress();
    }
    return 0;
}
