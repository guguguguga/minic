/*
 * MiniC IDE - a tiny on-calculator C editor, compiler and executor
 * for the Casio fx-CG50 (gint add-in).
 *
 * Views:
 *   EDITOR  - type C source, save to the current .C or .H file
 *   FILES   - list/create/open .C and .H files in storage folders
 *   RESULT  - output of the compile/run step
 *   SYM     - symbol palette
 */
#include <gint/gint.h>
#include <gint/display.h>
#include <gint/keyboard.h>
#include <gint/clock.h>
#if defined(__sh__) || defined(MC_TEST_TIMER)
#include <gint/timer.h>
#define MC_HAS_TIMER 1
#endif

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "minic.h"

#define EDIT_MAX       16384
#define MC_PATH_CAP    256
#define FILE_NAME_MAX  64      /* long names from a PC are accepted */
#define NEW_NAME_MAX   12      /* 8.3 names created on the calculator */
#define MAX_FILES      64

#define HEADER_H       20
#define FOOTER_Y       footer_y()
#define LINE_H         13
#define EDIT_Y         24
#define VISIBLE_LINES  13
#define GUTTER_W       32
#define EDIT_X         (GUTTER_W + 6)
#define EDIT_W         (DWIDTH - EDIT_X - 8)
#define FILE_Y         26
#define FILE_ROW_H     21
#define FILE_VISIBLE_LINES 8

/* Colors (R5G6B5 via C_RGB; green channel accepts 0..63) */
#define COL_BG         C_WHITE
#define COL_PANEL      C_RGB(3, 12, 16)
#define COL_ROW_ALT    C_WHITE
#define COL_GUTTER     C_RGB(4, 8, 8)
#define COL_BORDER     C_RGB(8, 16, 16)
#define COL_TEXT       C_RGB(2, 4, 2)
#define COL_MUTED      C_RGB(8, 8, 8)
#define COL_HDR        C_RGB(3, 9, 16)
#define COL_HDR_EDIT   C_RGB(3, 12, 18)
#define COL_HDR_OK     C_RGB(2, 18, 11)
#define COL_HDR_ERR    C_RGB(20, 4, 6)
#define COL_HDR_HELP   C_RGB(8, 7, 18)
#define COL_ACCENT     C_RGB(31, 44, 4)
#define COL_SEL_BG     0x08eb
#define COL_EDIT_LINE  0x0003
#define COL_SEL_STRONG C_RGB(3, 20, 24)
#define COL_CUR        C_RGB(31, 14, 2)
#define COL_STATUS     C_RGB(3, 10, 15)
#define COL_STATUS_EMPTY C_RGB(3, 8, 12)
#define COL_KEY_FN     C_RGB(31, 48, 8)
#define COL_SEP        C_RGB(10, 23, 27)
#define COL_DIM        C_RGB(13, 26, 23)

enum { VIEW_EDIT = 0, VIEW_RESULT, VIEW_FILES, VIEW_SYM };

static char  buf[EDIT_MAX + 1];
static int   blen;
static int   cursor;
static int   pref_col = -1;
static int   dirty;
static int   top_line;
static int   hscroll;
static int   alpha_lock;
static int   alpha_pending;    /* ALPHA tapped, waiting for the next key */
enum { SHIFT_BREAK = 2 }; /* Keep SHIFT active during breakpoint navigation. */
static int   shift_pending;    /* 0 off, 1 one-shot, SHIFT_BREAK persistent on arrows */
static int   shift_from_alpha; /* the S state sits on top of the letter state */
static int   case_upper;       /* F5: letters are uppercase */
static int   exit_armed;       /* EXIT pressed once while the buffer is dirty */
static int   sym_sel;          /* selected cell in the F6 symbol palette */
static int   console_used;     /* the run asked the user for input */

static int error_row = -1;
static int highlight = 1;
static int black_bg;
static const int pool_limits[]={0,64,96,128,192,256};
enum { POOL_OPTIONS=sizeof pool_limits/sizeof *pool_limits };
enum { GAP_OPTIONS=6, SETTINGS_PER_GAP=6*POOL_OPTIONS };
_Static_assert(GAP_OPTIONS*SETTINGS_PER_GAP<=256,"settings byte capacity");
static int pool_choice, line_gap;
static int indent_choice=1, format_spaces=1;
static int indent_width(void) { return indent_choice ? 4 : 2; }

static int settings_code(void)
{
    return highlight+3*black_bg+6*pool_choice+SETTINGS_PER_GAP*line_gap;
}
static color_t editor_bg(void) { return black_bg ? 0x0000 : C_WHITE; }
static color_t editor_line(void) { return black_bg ? 0x21ee : COL_EDIT_LINE; }
static int   view = VIEW_EDIT;
static char  msg[48];

static char  cur_name[FILE_NAME_MAX];
/* Empty prefix denotes the storage root. Browsing never changes the save target. */
static char current_dir[MC_PATH_CAP], browse_dir[MC_PATH_CAP];
static unsigned char is_folder[MAX_FILES];
static int list_limited;
static char  file_list[MAX_FILES][FILE_NAME_MAX];
static int   file_count;
static int   file_sel;
static int   file_top;
enum { PROMPT_NONE = 0, PROMPT_NEW, PROMPT_RENAME, PROMPT_DELETE };
static int   prompt;                       /* modal dialog in VIEW_FILES */
static char  prompt_from[FILE_NAME_MAX];   /* file RENAME / DELETE acts on */
static char  name_buf[NEW_NAME_MAX + 2];
static int   name_len, name_cursor;

static McProgram program;      /* large, keep off the stack */
static McResult  result;
static int   compile_ok;
static int   run_ok;

static char  view_text[MC_OUTPUT_MAX + 300];
static int   result_scroll, show_stats;
static volatile uint32_t stats_ticks;
static uint32_t compile_ms, run_ms, pause_ms;
static int timed;
static uint32_t run_start;

static uint32_t elapsed_ms(int exclude_pause, void *ctx)
{
    (void)ctx;
    return stats_ticks-run_start-(exclude_pause ? pause_ms : 0);
}

#ifdef MC_HAS_TIMER
static int stats_tick(void)
{
    stats_ticks++;
    return TIMER_CONTINUE;
}
#endif

static int start_stats_clock(void)
{
    stats_ticks=compile_ms=run_ms=pause_ms=0;
#ifdef MC_HAS_TIMER
    int id=timer_configure(TIMER_ANY,1000,GINT_CALL(stats_tick));
    if (id>=0) timer_start(id);
    return id;
#else
    return -1;
#endif
}

/* Keep 64-bit counts printable on fxlibc builds without %llu support. */
static const char *decimal_count(char buf[21],uint64_t n)
{
    char *p=buf+20;
    *p=0;
    do { *--p=(char)('0'+n%10); n/=10; } while (n);
    return p;
}

static const char *elapsed_text(char buf[24],uint32_t ms)
{
    if (!timed) return "N/A";
    if (!ms) return "<1 ms";
    snprintf(buf,24,"%lu ms",(unsigned long)ms);
    return buf;
}


/* Text layout cache for the result/help text view */
#define MAX_VROWS 420
static int   vrow_off[MAX_VROWS];
static int   vrow_len[MAX_VROWS];
static int   vrow_count;

/* ---- Small helpers ---------------------------------------------------- */

static void set_msg(const char *s)
{
    strncpy(msg, s, sizeof(msg) - 1);
    msg[sizeof(msg) - 1] = 0;
}

static int footer_y(void)
{
    int text_h = dfont_default()->data_height - 1;
    return DHEIGHT - text_h - 3;
}

static int line_start_of(int pos)
{
    while (pos > 0 && buf[pos - 1] != '\n')
        pos--;
    return pos;
}

static int line_end_of(int pos)
{
    while (pos < blen && buf[pos] != '\n')
        pos++;
    return pos;
}

static int line_number_of(int pos)
{
    int n = 0;
    for (int i = 0; i < pos && i < blen; i++)
        if (buf[i] == '\n')
            n++;
    return n;
}

/* One-based editor rows. Breakpoints follow insertions and deletions. */
#define BREAK_MAX 16
static int breaks[BREAK_MAX], nbreaks;
static unsigned mark_revision;
static int break_index(int line)
{
    for (int i=0;i<nbreaks;i++) if (breaks[i]==line) return i;
    return -1;
}

static void toggle_break(int line)
{
    int i=break_index(line);
    mark_revision++;
    if (i>=0) { breaks[i]=breaks[--nbreaks]; set_msg("Break off"); }
    else if (nbreaks==BREAK_MAX) set_msg("16 breaks max");
    else { breaks[nbreaks++]=line; set_msg("Break on"); }
}

static void move_breaks(int a,int b,const char *s,int n)
{
    if (!nbreaks) return;
    int row=line_number_of(a)+1, end=row, added=0;
    for (int i=a;i<b;i++) end+=buf[i]=='\n';
    for (int i=0;i<n;i++) added+=s[i]=='\n';
    if (row==end && !added) return;
    int at_start=a==line_start_of(a);
    for (int i=nbreaks-1;i>=0;i--) {
        int old=breaks[i];
        if (old<row || (old==row && !at_start)) continue;
        if (old<end || (old==end && end>row && !at_start && !added))
            breaks[i]=breaks[--nbreaks];
        else breaks[i]+=row+added-end;
    }
}

/* ---- Editing operations ----------------------------------------------- */

/* Private clipboard survives file changes and VM runs. */
static int clip_anchor = -1, clip_len;
static char *clip_data;
static const char *const CLIP_KEYS[6] = { "COPY", "CUT", "", "", "", "BACK" };

static int selection_start(void) { return cursor < clip_anchor ? cursor : clip_anchor; }
static int selection_end(void) { return cursor > clip_anchor ? cursor : clip_anchor; }

/* A record stores only the changed span. The saved side is swapped on
   undo/redo, so even full-file formatting needs at most EDIT_MAX bytes. */
typedef struct {
    int at, saved, live, caret, count, marks[BREAK_MAX];
    unsigned revision;
    char bytes[];
} Edit;
enum { HISTORY_MAX=64, HISTORY_BYTES=32768 };
static Edit *history[HISTORY_MAX];
static int hist_count, hist_pos, hist_saved, hist_bytes;

static int edit_size(int a,int b)
{
    return (int)sizeof(Edit)+(a>b?a:b);
}

static void discard_edit(int i)
{
    Edit *e=history[i];
    hist_bytes-=edit_size(e->saved,e->live);
    free(e);
    hist_count--;
    memmove(history+i,history+i+1,(hist_count-i)*sizeof *history);
}

static void reset_history(void)
{
    while (hist_count) discard_edit(hist_count-1);
    hist_pos=hist_saved=0;
    clip_anchor=-1;
}

static void record_edit(int a,int b,const char *s,int n)
{
    while (a<b && n && buf[a]==*s) { a++; s++; n--; }
    while (a<b && n && buf[b-1]==s[n-1]) { b--; n--; }
    if (dirty && hist_saved==hist_pos) hist_saved=-1;
    if (hist_saved>hist_pos) hist_saved=-1;
    while (hist_count>hist_pos) discard_edit(hist_count-1);
    int size=edit_size(b-a,n);
    Edit *e=NULL;
    for (;;) {
        if (hist_count<HISTORY_MAX && hist_bytes+size<=HISTORY_BYTES)
            e=malloc(size);
        if (e) break;
        if (!hist_count) {
            hist_saved=-1;
            set_msg("No undo memory");
            return;
        }
        discard_edit(0);
        hist_pos--;
        if (hist_saved>=0) hist_saved--;
    }
    e->at=a; e->saved=b-a; e->live=n; e->caret=cursor;
    e->revision=mark_revision;
    e->count=nbreaks;
    memcpy(e->marks,breaks,sizeof breaks);
    memcpy(e->bytes,buf+a,b-a);
    history[hist_count++]=e;
    hist_pos=hist_count;
    hist_bytes+=size;
}

static void history_step(int redo)
{
    if (redo ? hist_pos==hist_count : !hist_pos) {
        set_msg(redo?"No redo":"No undo");
        return;
    }
    Edit *e=history[redo?hist_pos++:--hist_pos];
    int a=e->at, n=e->saved, m=e->live;
    /* Keep breakpoints the user toggled after the recorded edit. */
    if (e->revision!=mark_revision) {
        int delta=0;
        for (int i=0;i<m;i++) delta-=buf[a+i]=='\n';
        for (int i=0;i<n;i++) delta+=e->bytes[i]=='\n';
        if (delta) move_breaks(a,a+m,e->bytes,n);
    }
    memcpy(result.mem,buf+a,m);
    memmove(buf+a+n,buf+a+m,blen-a-m+1);
    memcpy(buf+a,e->bytes,n);
    memcpy(e->bytes,result.mem,m);
    blen+=n-m;
    e->saved=m; e->live=n;
    int old=cursor; cursor=e->caret; e->caret=old;
    if (e->revision==mark_revision) {
        old=nbreaks; nbreaks=e->count; e->count=old;
        for (int i=0;i<BREAK_MAX;i++) {
            old=breaks[i]; breaks[i]=e->marks[i]; e->marks[i]=old;
        }
    }
    clip_anchor=pref_col=error_row=-1;
    dirty=hist_pos!=hist_saved;
    set_msg(redo?"Redo":"Undo");
}

static void replace_range(int a, int b, const char *data, int n)
{
    if (n > EDIT_MAX - (blen - (b - a))) {
        set_msg("Buffer full");
        return;
    }
    record_edit(a,b,data,n);
    move_breaks(a,b,data,n);
    memmove(buf + a + n, buf + b, (size_t)(blen - b + 1));
    if (n) memcpy(buf + a, data, (size_t)n);
    blen += n - (b - a);
    cursor = a + n;
    clip_anchor = pref_col = -1;
    error_row = -1;
    dirty = 1;
}

static void copy_selection(int cut)
{
    int a = selection_start(), b = selection_end();
    if (a == b) { set_msg("Select text"); return; }
    char *data = realloc(clip_data, (size_t)(b - a));
    if (!data) { set_msg("No memory"); return; }
    clip_data = data;
    clip_len = b - a;
    memcpy(clip_data, buf + a, (size_t)clip_len);
    if (cut) replace_range(a, b, NULL, 0);
    clip_anchor = -1;
    set_msg(cut ? "Cut" : "Copied");
}

/* Called after navigation, only for fresh key presses. */
static int clipboard_key(int k, int shift)
{
    if (shift && k == KEY_9) {
        if (!clip_len) set_msg("Clip empty");
        else if (clip_anchor < 0) replace_range(cursor, cursor, clip_data, clip_len);
        else replace_range(selection_start(), selection_end(), clip_data, clip_len);
        return 1;
    }
    if (clip_anchor < 0) {
        if (!shift || k != KEY_8) return 0;
        clip_anchor = cursor;
        return 1;
    }
    if (k == KEY_EXIT || k == KEY_F6) clip_anchor = -1;
    else if (k == KEY_F1 || k == KEY_EXE || (shift && k == KEY_8)) copy_selection(0);
    else if (k == KEY_F2) copy_selection(1);
    return 1;
}

enum { PLAIN, WORD, FLOW, NUMBER, STRING, COMMENT, DIRECTIVE, CALL };
enum { CODE, BLOCK, SINGLE, DOUBLE, LINE_COMMENT };

static int ident_start(char c)
{
    return c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static int digit_char(char c) { return c >= '0' && c <= '9'; }

/* Both matching and coloring use this scanner. End is exclusive. */
static int scan_piece(int *pos, int end, int *state, int colorize)
{
    int a = *pos, i = a;
    char c = buf[i++];
    int kind = PLAIN;
    if (c == '\n') {
        if (*state != BLOCK) *state = CODE;
    }
    else if (*state == BLOCK || (c == '/' && i < end && buf[i] == '*')) {
        if (*state != BLOCK) i++;
        else i = a; /* closing delimiter can start at the first column */
        *state = BLOCK;
        while (i < end) {
            if (buf[i++] == '*' && i < end && buf[i] == '/') {
                i++;
                *state = CODE;
                break;
            }
        }
        kind = COMMENT;
    }
    else if (c == '/' && i < end && buf[i] == '/') {
        while (i < end && buf[i] != '\n') i++;
        *state = LINE_COMMENT;
        kind = COMMENT;
    }
    else if (c == '"' || c == 39) {
        *state = c == '"' ? DOUBLE : SINGLE;
        while (i < end && buf[i] != '\n') {
            char t = buf[i++];
            if (t == c) { *state = CODE; break; }
            if (t == '\\' && i < end) i++;
        }
        kind = STRING;
    }
    else if (ident_start(c) || c == '#') {
        if (c == '#') while (i < end && buf[i] == ' ') i++;
        while (i < end && (ident_start(buf[i]) || digit_char(buf[i]))) i++;
        if (c == '#') kind = DIRECTIVE;
        else if (colorize) {
            static const char *const words[] = {
                "void","int","unsigned","signed","char","short","long","float",
                "double","struct","static","const","typedef","enum","union","_Bool","bool","true","false","extern","volatile","register",
                "va_list","FILE","size_t","int8_t","uint8_t","int16_t","uint16_t","int32_t","uint32_t","int64_t","uint64_t","time_t","datetime_t","clock_t",
                "if","else","do","while","for","break","continue","return",
                "switch","case","default","goto","sizeof","NULL","EOF","SEEK_SET","SEEK_CUR","SEEK_END"
            };
            for (unsigned n = 0; n < sizeof words / sizeof *words; n++)
                if (strlen(words[n]) == (size_t)(i-a) &&
                    !memcmp(buf+a, words[n], i-a)) {
                    kind = n < 36 ? WORD : FLOW;
                    break;
                }
            int j = i;
            while (j < end && buf[j] == ' ') j++;
            if (!kind && j < end && buf[j] == '(') kind = CALL;
        }
    }
    else if (digit_char(c) || (c == '.' && i < end && digit_char(buf[i]))) {
        while (i < end && (digit_char(buf[i]) || ident_start(buf[i]) || buf[i] == '.'
            || ((buf[i] == '+' || buf[i] == '-') && (buf[i-1] == 'e' || buf[i-1] == 'E')))) i++;
        kind = NUMBER;
    }
    *pos = i;
    return kind;
}

static int state_before(int end)
{
    int state = CODE, i = 0;
    while (i < end) scan_piece(&i, end, &state, 0);
    return state;
}

static char closing_char(char c)
{
    switch (c) {
    case '(': return ')';
    case '[': return ']';
    case '{': return '}';
    case '"': case 39: return c;
    default: return 0;
    }
}

static void insert_newline(void)
{
    int start = line_start_of(cursor), n = 0;
    while (start + n < cursor && buf[start+n] == ' ') n++;
    int prev = cursor;
    while (prev > start && buf[prev-1] == ' ') prev--;
    int block = prev > start && buf[prev-1] == '{' && state_before(cursor) == CODE;
    int split = block && buf[cursor] == '}';
    int inner = n + (block ? indent_width() : 0);
    int count = 1 + inner + (split ? 1 + n : 0);
    if (count > EDIT_MAX - blen) { set_msg("Buffer full"); return; }
    /* VM memory is unused while editing. */
    char *text = (char *)result.mem;
    memset(text, ' ', count);
    text[0] = '\n';
    if (split) text[1 + inner] = '\n';
    replace_range(cursor, cursor, text, count);
    if (split) cursor -= 1 + n;
}

static void insert_char(char ch)
{
    if (ch == '\n') { insert_newline(); return; }
    char pair[2] = {ch, closing_char(ch)};
    if (pair[1] || strchr(")]}", ch)) {
        int state = state_before(cursor);
        int quoted = ch == '"' || ch == 39;
        int escaped = 0;
        for (int i = cursor; i && buf[i-1] == '\\'; i--) escaped ^= 1;
        if (buf[cursor] == ch &&
            ((!pair[1] && state == CODE) ||
             (quoted && !escaped && state == (ch == '"' ? DOUBLE : SINGLE)))) {
            cursor++;
            pref_col = -1;
            return;
        }
        if (state == CODE && pair[1] && !escaped &&
            (!ident_start(buf[cursor]) && !digit_char(buf[cursor]))) {
            if (blen > EDIT_MAX - 2) { set_msg("Buffer full"); return; }
            replace_range(cursor, cursor, pair, 2);
            cursor--;
            return;
        }
        if (state == CODE && ch == '}') {
            int start = line_start_of(cursor), i = start;
            while (i < cursor && buf[i] == ' ') i++;
            if (i == cursor && buf[i] == '\n') {
                int next = i + 1;
                while (buf[next] == ' ') next++;
                if (buf[next] == '}' && next - i - 1 + indent_width() == i - start) {
                    replace_range(start, i + 1, NULL, 0);
                    /* Keep the closing brace aligned with its opening line. */
                    cursor = start + (next - i);
                    return;
                }
            }
            if (i == cursor && i - start >= indent_width()) {
                replace_range(cursor-indent_width(), cursor, &ch, 1);
                return;
            }
        }
    }
    replace_range(cursor, cursor, &ch, 1);
}

static void backspace(void)
{
    if (!cursor) return;
    char close = closing_char(buf[cursor-1]);
    int both = close && close == buf[cursor] && state_before(cursor-1) == CODE;
    replace_range(cursor-1, cursor+both, NULL, 0);
}

static void move_horizontal(int dir)
{
    if (dir < 0) {
        if (cursor > 0)
            cursor--;
    }
    else {
        if (cursor < blen)
            cursor++;
    }
    pref_col = -1;
}

static void move_vertical(int dir)
{
    int ls = line_start_of(cursor);
    int le = line_end_of(cursor);
    int col = cursor - ls;
    if (pref_col < 0)
        pref_col = col;

    if (dir < 0) {
        if (ls == 0)
            return;
        int prev_end = ls - 1;
        int prev_start = line_start_of(prev_end);
        int prev_len = prev_end - prev_start;
        int c = pref_col < prev_len ? pref_col : prev_len;
        cursor = prev_start + c;
    }
    else {
        if (le >= blen)
            return;
        int next_start = le + 1;
        int next_end = line_end_of(next_start);
        int next_len = next_end - next_start;
        int c = pref_col < next_len ? pref_col : next_len;
        cursor = next_start + c;
    }
}

/* Editor only. Leave one pixel above the first row for its highlight. */
static int code_height(void)
{
    int h=dfont_default()->data_height;
    return h<10 ? 10 : h;
}

static int code_top(void)
{
    return code_height()+5;
}

/* As in footer_y(), the last font scanline is padding. Count only
   inter-row gaps, never an extra gap below the last visible glyph. */
static int code_rows(void)
{
    int height=code_height();
    int room=FOOTER_Y-code_top();
    int pitch=height+line_gap;
    int rows=1+(room-height+1)/pitch;
    if (line_gap>=2 && line_gap<=4) {
        int target=17-line_gap;
        if (rows<target && (target-1)*(pitch-1)+height-1<=room)
            rows=target;
    }
    return rows;
}

static int code_pitch(void)
{
    int pitch=code_height()+line_gap;
    int room=FOOTER_Y-code_top();
    if ((code_rows()-1)*pitch+code_height()-1>room) pitch--;
    return pitch;
}

static void ensure_visible(void)
{
    int cl = line_number_of(cursor);
    if (cl < top_line)
        top_line = cl;
    if (cl >= top_line + code_rows())
        top_line = cl - code_rows() + 1;
    if (top_line < 0)
        top_line = 0;
}

/* ---- File I/O --------------------------------------------------------- */

static void clear_editor(void)
{
    reset_history();
    nbreaks=0;
    blen = 0;
    buf[0] = 0;
    cursor = 0;
    pref_col = -1;
    top_line = 0;
    hscroll = 0;
    error_row = -1;
    dirty = 1;
}

static int ci_equal(const char *a, const char *b)
{
    while (*a && *b) {
        char x = *a, y = *b;
        if (x >= 'a' && x <= 'z') x = (char)(x - 'a' + 'A');
        if (y >= 'a' && y <= 'z') y = (char)(y - 'a' + 'A');
        if (x != y)
            return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static int has_c_ext(const char *name)
{
    int n = (int)strlen(name);
    return n >= 3 && name[n - 2] == '.' && (name[n - 1] == 'C' || name[n - 1] == 'c');
}

static int has_h_ext(const char *name)
{
    size_t n = strlen(name);
    return n >= 3 && ci_equal(name+n-2, ".h");
}

static int make_path(char *out, const char *dir, const char *name)
{
    int n = snprintf(out, MC_PATH_CAP, "%s/%s", dir, name);
    if (n >= 0 && n < MC_PATH_CAP) return 1;
    set_msg("Path too long");
    return 0;
}

static int is_current(const char *name)
{
    return ci_equal(browse_dir, current_dir) && ci_equal(name, cur_name);
}

static int scan_dir(const char *dir)
{
    DIR *d = opendir(*dir ? dir : "/");
    if (!d && !*dir) d = opendir("");
    if (!d) { set_msg("Cannot open folder"); return 0; }
    file_count = list_limited = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        if (!*nm || !strcmp(nm, ".") || !strcmp(nm, "..") ||
            strchr(nm, '/') || strchr(nm, 92)) continue;
        int folder = e->d_type == DT_DIR;
        if (e->d_type == 0) { /* DT_UNKNOWN */
            char path[MC_PATH_CAP];
            if (!make_path(path, dir, nm)) { list_limited = 1; continue; }
            DIR *test = opendir(path);
            if (test) { folder = 1; closedir(test); }
        }
        if (!folder && !has_c_ext(nm) && !has_h_ext(nm)) continue;
        if (strlen(nm) >= FILE_NAME_MAX) { list_limited = 1; continue; }
        if (file_count >= MAX_FILES) { list_limited = 1; break; }
        is_folder[file_count] = folder;
        strcpy(file_list[file_count++], nm);
    }
    closedir(d);
    if (dir != browse_dir) strcpy(browse_dir, dir);

    /* Sort alphabetically (case-insensitive) */
    for (int i = 0; i < file_count; i++) {
        for (int j = i + 1; j < file_count; j++) {
            const char *a = file_list[i], *b = file_list[j];
            int cmp = 0;
            while (*a && *b) {
                char x = *a, y = *b;
                if (x >= 'a' && x <= 'z') x = (char)(x - 'a' + 'A');
                if (y >= 'a' && y <= 'z') y = (char)(y - 'a' + 'A');
                if (x != y) {
                    cmp = x - y;
                    break;
                }
                a++;
                b++;
            }
            if (cmp == 0)
                cmp = (unsigned char)*a - (unsigned char)*b;
            if (is_folder[i] != is_folder[j]) cmp = is_folder[j] - is_folder[i];
            if (cmp > 0) {
                unsigned char flag = is_folder[i];
                is_folder[i] = is_folder[j];
                is_folder[j] = flag;
                char t[FILE_NAME_MAX];
                strcpy(t, file_list[i]);
                strcpy(file_list[i], file_list[j]);
                strcpy(file_list[j], t);
            }
        }
    }
    return 1;
}

static void scan_files(void)
{
    if (!scan_dir(browse_dir)) file_count = 0;
}

/* Only replace a file after a successful load or creation. */
static int current_exists;

enum { CFG_PATH_CAP=128 };
static char last_path[CFG_PATH_CAP];
static int save_settings(void);

static void remember_current(void)
{
    if (!current_exists) last_path[0]=0;
    else {
        int n=snprintf(last_path,sizeof last_path,"%s/%s",current_dir,cur_name);
        if (n<0 || n>=CFG_PATH_CAP) last_path[0]=0;
    }
    if (!save_settings()) set_msg("Cannot save configuration");
}

#define SAVE_TEMP "MCEDIT.TMP"
#define SAVE_BACKUP "MCEDIT.BAK"

static int path_missing(const char *name)
{
    int fd = open(name, O_RDONLY);
    if (fd < 0) return errno == ENOENT;
    close(fd);
    return 0;
}

static int save_file(void)
{
    char path[MC_PATH_CAP], temp[MC_PATH_CAP], backup[MC_PATH_CAP];
    if (!make_path(path, current_dir, cur_name) ||
        !make_path(temp, current_dir, SAVE_TEMP) ||
        !make_path(backup, current_dir, SAVE_BACKUP)) return 0;
    /* Keep any recovery files left by an interrupted save. */
    if (!path_missing(backup)) {
        set_msg("Check MCEDIT.BAK");
        return 0;
    }
    if (!current_exists && !path_missing(path)) {
        set_msg("Open file first");
        return 0;
    }
    int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) {
        set_msg("Check MCEDIT.TMP / space");
        return 0;
    }
    int off = 0;
    while (off < blen) {
        ssize_t n = write(fd, buf + off, (size_t)(blen - off));
        if (n <= 0) break;
        off += (int)n;
    }
    int closed = close(fd);
    if (closed != 0 || off != blen) {
        unlink(temp);
        set_msg("Write failed");
        return 0;
    }
    /* gint may require the destination of rename() to be absent. */
    if (current_exists && rename(path, backup) != 0) {
        unlink(temp);
        set_msg("Backup failed");
        return 0;
    }
    if (rename(temp, path) != 0) {
        if (current_exists && rename(backup, path) != 0) {
            set_msg("Recover MCEDIT.BAK");
            return 0;
        }
        unlink(temp);
        set_msg("Save failed");
        return 0;
    }
    dirty = 0;
    hist_saved=hist_pos;
    int backup_left = current_exists && unlink(backup) != 0;
    int recreated=!current_exists;
    current_exists = 1;
    if (recreated) remember_current();
    set_msg(backup_left ? "Saved; check MCEDIT.BAK" : "Saved");
    return 1;
}

static int open_file_by_name(const char *name)
{
    char path[MC_PATH_CAP];
    if (!make_path(path, browse_dir, name)) return 0;
    /* The VM is idle here. Reuse its memory to avoid another 16 KiB buffer. */
    _Static_assert(sizeof result.mem >= EDIT_MAX, "editor staging capacity");
    uint8_t *stage = result.mem;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        if (errno != ENOENT) set_msg("Open failed");
        return 0;
    }
    int m = 0;
    char chunk[256];
    const char *error = NULL;
    while (!error) {
        ssize_t n = read(fd, chunk, sizeof chunk);
        if (n < 0) error = "Read failed";
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            char ch = chunk[i];
            if (ch == '\r' || ch == 0) continue;
            int count = ch == '\t' ? 4 : 1;
            if (count > EDIT_MAX - m) {
                error = "File too large";
                break;
            }
            if (ch == '\t') ch = ' ';
            while (count-- > 0) stage[m++] = (uint8_t)ch;
        }
    }
    if (close(fd) != 0 && !error) error = "Read failed";
    if (error) {
        set_msg(error);
        return 0;
    }
    error_row = -1;
    reset_history();
    nbreaks=0;
    memcpy(buf, stage, (size_t)m);
    blen = m;
    buf[blen] = 0;
    cursor = top_line = hscroll = dirty = 0;
    pref_col = -1;
    strcpy(current_dir, browse_dir);
    strcpy(cur_name, name);
    current_exists = 1;
    set_msg("Loaded");
    return 1;
}

/* Validate an 8.3 source name without folding case.
   Returns 1 if the name is valid (s is modified in place). */
static int normalize_new_name(char *s)
{
    for (char *p = s; *p; p++) {
        if (!(ident_start(*p) || digit_char(*p) ||
              *p == '-' || *p == '.'))
            return 0;
    }

    char *dot = strrchr(s, '.');
    if (dot) {
        if (!ci_equal(dot + 1, "C") && !ci_equal(dot + 1, "H"))
            return 0;
        int base_len = (int)(dot - s);
        if (base_len < 1 || base_len > 8)
            return 0;
        for (int i = 0; i < base_len; i++)
            if (s[i] == '.')
                return 0;
    }
    else {
        int base_len = (int)strlen(s);
        if (base_len < 1 || base_len > 8)
            return 0;
        const char *ext = prompt == PROMPT_RENAME ? strrchr(prompt_from, '.') : NULL;
        strcat(s, ext && (ci_equal(ext, ".C") || ci_equal(ext, ".H")) ? ext : ".C");
    }
    return 1;
}

static void default_new_name(char *out)
{
    for (int n = 1; n < 1000; n++) {
        snprintf(out, NEW_NAME_MAX + 1, "PROG%d.C", n);
        int exists = 0;
        for (int i = 0; i < file_count; i++) {
            if (ci_equal(file_list[i], out)) {
                exists = 1;
                break;
            }
        }
        if (!exists)
            return;
    }
    strcpy(out, "PROG.C");
}

/* ---- Compile & run ---------------------------------------------------- */

static int ui_read_line(char *buf, int size, void *ctx);

/* Services handed to the VM for <gint.h>.  Keys are reported as gint key
   codes, colors as R5G6B5 values. */
/* Drain the keyboard even in tight loops. Keep down events for keypoll/getkey
   and independent, consumable press/release flags for each key. */
static unsigned char edges[256], pending_keys[32];
static int pending_count, stop_requested;

static int pump_keys(void *ctx)
{
    (void)ctx;
    for (;;) {
        key_event_t e = pollevent();
        if (e.type == KEYEV_NONE) break;
        unsigned k = (unsigned char)e.key;
        if (e.type == KEYEV_DOWN) {
            if (k == KEY_ACON) { stop_requested = 1; break; }
            edges[k] |= 1;
            if (pending_count == (int)sizeof pending_keys) {
                pending_count--;
                memmove(pending_keys, pending_keys + 1, pending_count);
            }
            pending_keys[pending_count++] = k;
        }
        if (e.type == KEYEV_UP) edges[k] |= 2;
    }
    if (keydown(KEY_ACON)) stop_requested = 1;
    return stop_requested;
}

static void clear_vm_keys(void *ctx)
{
    pump_keys(ctx);
    pending_count = 0;
    memset(edges, 0, sizeof edges);
}

static int vm_key_state(int k, int mode, void *ctx)
{
    if (pump_keys(ctx) || k < 0 || k > 255) return 0;
    if (!mode) {
        if (k != KEY_ACON && (k < 0x11 || k > 0x96 || !(k & 15) || (k & 15) > 6))
            return 0;
        return !!keydown(k);
    }
    int flag = edges[k] & mode;
    edges[k] &= ~mode;
    return !!flag;
}

static int gint_keypoll(void *ctx)
{
    if (pump_keys(ctx) || !pending_count) return 0;
    int k = pending_keys[0];
    memmove(pending_keys, pending_keys + 1, --pending_count);
    return k;
}

static int gint_getkey(void *ctx)
{
    while (!stop_requested) {
        int k = gint_keypoll(ctx);
        if (k) return k;
        sleep_ms(5);
    }
    return 0;
}

static void gint_clear(int color, void *ctx)
{
    (void)ctx;
    dclear((color_t)color);
}

static void gint_pixel(int x, int y, int color, void *ctx)
{
    (void)ctx;
    dpixel(x, y, color);
}

static void gint_line(int x1, int y1, int x2, int y2, int color, void *ctx)
{
    (void)ctx;
    dline(x1, y1, x2, y2, color);
}

static void gint_rect(int x1, int y1, int x2, int y2, int color, void *ctx)
{
    (void)ctx;
    drect(x1, y1, x2, y2, color);
}

static void gint_text(int x, int y, int color, const char *s, void *ctx)
{
    (void)ctx;
    dtext(x, y, color, s);
}

static void gint_update(void *ctx)
{
    (void)ctx;
    dupdate();
}

#if defined(__sh__) || defined(MC_TEST_RTC)
#include <gint/rtc.h>
#ifndef MC_RTC_MONTH_BASE
/* gint decodes RMONCNT directly (01..12). */
#define MC_RTC_MONTH_BASE 1
#endif
static int gint_read_rtc(int32_t v[8], void *ctx)
{
    (void)ctx;
    rtc_time_t t={0};
    rtc_get_time(&t);
    v[0]=t.year;
    v[1]=t.month+1-MC_RTC_MONTH_BASE;
    v[2]=t.month_day;
    v[3]=t.hours;
    v[4]=t.minutes;
    v[5]=t.seconds;
    v[7]=t.ticks*1000/128;
    return 0;
}
#endif

static void gint_delay_ms(int ms, void *ctx)
{
    while (ms > 0 && !pump_keys(ctx)) {
        int part = ms > 10 ? 10 : ms;
        sleep_ms(part);
        ms -= part;
    }
}

/* The VM is idle throughout preprocessing. Keep all included text in its
   arena until the compiler finishes, without another large static buffer. */
static size_t header_bytes;
static const char *load_header(const char *path, const char **text)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return "cannot open header";
    size_t start = header_bytes;
    const char *error = NULL;
    for (;;) {
        size_t room = sizeof result.mem - header_bytes;
        if (!room) { error = "headers exceed 64 KiB"; break; }
        size_t chunk = room > 512 ? 512 : room;
        ssize_t n = read(fd, result.mem + header_bytes, chunk);
        if (n < 0) { error = "header read failed"; break; }
        if (!n) break;
        if (memchr(result.mem + header_bytes, 0, (size_t)n)) {
            error = "binary header"; break;
        }
        header_bytes += (size_t)n;
    }
    if (close(fd) != 0 && !error) error = "header close failed";
    if (error) return error;
    result.mem[header_bytes++] = 0;
    *text = (const char *)result.mem + start;
    return NULL;
}

enum { DBG_INTO, DBG_NEXT, DBG_OUT, DBG_CONT };
static int debug_start, debug_action, debug_depth;
static int pause_debug(const McProgram *,const McResult *,int,void *);

static void run_program(void)
{
    error_row = -1;
    buf[blen] = 0;
    result_scroll = show_stats = 0;
    console_used = 0;
    memset(&result, 0, sizeof result);
    result.read_line = ui_read_line;
    if (debug_start) {
        result.plat.debug=pause_debug;
        debug_action=DBG_INTO;
        debug_depth=0;
        debug_start=0;
    }
    result.plat.file_dir=current_dir;
    result.plat.cancel = pump_keys;
    result.plat.key_state = vm_key_state;
    result.plat.clear_keys = clear_vm_keys;
    result.plat.getkey = gint_getkey;
    result.plat.keypoll = gint_keypoll;
    result.plat.clear = gint_clear;
    result.plat.pixel = gint_pixel;
    result.plat.line = gint_line;
    result.plat.rect = gint_rect;
    result.plat.text = gint_text;
    result.plat.update = gint_update;
    result.plat.delay_ms = gint_delay_ms;
#if defined(__sh__) || defined(MC_TEST_RTC)
    result.plat.read_rtc = gint_read_rtc;
#endif
    header_bytes = 0;
    int timer_id=start_stats_clock();
    timed=timer_id>=0;
    uint32_t start=stats_ticks;
    compile_ok = (mc_compile_file(&program, buf, current_dir, load_header, cur_name) == 0);
    compile_ms=stats_ticks-start;
    run_ok = 0;
    /* Keys pressed around the run belong to neither the editor nor the
       program: drop them so neither side reacts to a stale event. */
    clearevents();
    stop_requested = pending_count = 0;
    memset(edges, 0, sizeof edges);
    if (compile_ok) {
        run_start=stats_ticks;
        result.plat.elapsed_ms=timed ? elapsed_ms : NULL;
        run_ok = (mc_run(&program, &result, pool_limits[pool_choice]) == 0);
        run_ms=elapsed_ms(1,NULL);
    }
#ifdef MC_HAS_TIMER
    if (timed) timer_stop(timer_id);
#endif
    clearevents();
    if (result.stopped) {
        shift_pending = shift_from_alpha = alpha_pending = 0;
        set_msg("Stopped");
    }
    int line = !compile_ok ? program.error_line : !run_ok ? result.error_line : 0;
    if (line > 0 && !result.stopped) {
        cursor = 0;
        while (--line > 0 && cursor < blen) {
            int end = line_end_of(cursor);
            if (end == blen) break;
            cursor = end + 1;
        }
        error_row = line_number_of(cursor);
        top_line = error_row - code_rows() / 2;
        if (top_line < 0) top_line = 0;
        hscroll = 0;
        pref_col = -1;
    }
    if (console_used)
        result_scroll = MAX_VROWS;   /* show the tail of an interactive run */
    view = VIEW_RESULT;
}

static void prepare_result_text(void)
{
    if (result.stopped) {
        snprintf(view_text, sizeof view_text, "[Stopped]\n%s", result.output);
    }
    else if (!compile_ok) {
        snprintf(view_text, sizeof view_text, "%s", program.error);
    }
    else if (!run_ok) {
        int n = snprintf(view_text, sizeof view_text, "%s", result.output);
        if (result.truncated)
            n += snprintf(view_text + n, sizeof(view_text) - (size_t)n, "[output truncated]\n");
        snprintf(view_text + n, sizeof(view_text) - (size_t)n,
                 "%sRuntime error: %s",
                 (n > 0 && view_text[n - 1] != '\n') ? "\n" : "",
                 result.error);
    }
    else {
        if (result.out_len == 0) {
            snprintf(view_text, sizeof view_text, "(program finished with no output)");
        }
        else {
            int n = snprintf(view_text, sizeof view_text, "%s", result.output);
            if (result.truncated)
                snprintf(view_text + n, sizeof(view_text) - (size_t)n, "\n[output truncated]");
        }
    }
}

/* ---- Rendering -------------------------------------------------------- */

static void draw_scrollbar(int y, int h, int top, int visible, int total)
{
    if (total <= visible || h < 12)
        return;
    int x = DWIDTH - 3;
    int thumb_h = h * visible / total;
    if (thumb_h < 8)
        thumb_h = 8;
    int max_top = total - visible;
    int thumb_y = y + (h - thumb_h) * top / max_top;
    drect(x, y, x + 1, y + h - 1, COL_BORDER);
    drect(x - 1, thumb_y, x + 2, thumb_y + thumb_h - 1, COL_ACCENT);
}

static void draw_footer(const char *const labels[6])
{
    int w = DWIDTH / 6;
    drect(0, FOOTER_Y, DWIDTH - 1, DHEIGHT - 1, COL_STATUS);
    for (int i = 0; i < 6; i++) {
        int x = i * w;
        int active = labels[i] && labels[i][0];
        if (!active)
            drect(x, FOOTER_Y + 1, x + w - 1, DHEIGHT - 1, COL_STATUS_EMPTY);
        if (i > 0)
            drect(x - 1, FOOTER_Y, x - 1, DHEIGHT - 1, COL_SEP);
        if (active) {
            int tw = 0;
            dsize(labels[i], NULL, &tw, NULL);
            dtext_opt(x + (w - tw) / 2, FOOTER_Y + 2, C_WHITE, C_NONE,
                      DTEXT_LEFT, DTEXT_TOP, labels[i], -1);
        }
    }
    drect(0, FOOTER_Y, DWIDTH - 1, FOOTER_Y, COL_SEP);
}

static int pause_debug(const McProgram *p,const McResult *r,int pc,void *ctx)
{
    (void)ctx;
    if (!mc_statement(pc)) return 0;
    int line=p->code[pc].line, depth=r->nframes;
    if (break_index(line)<0 &&
        (debug_action==DBG_CONT || (debug_action==DBG_NEXT && depth>debug_depth) ||
         (debug_action==DBG_OUT && depth>=debug_depth))) return 0;
    uint32_t paused_at=stats_ticks;
    static const char *const labels[6]={"NEXT","INTO","OUT","VIEW","CONT","STOP"};
    int page=0,scroll=0,xoff=0;
    int start=line>3 ? line-3 : 1, pos=0;
    for (int i=1;i<start && pos<blen;i++) pos=line_end_of(pos)+1;
    for (;;) {
        char text[100];
        dclear(COL_BG);
        drect(0,0,DWIDTH-1,19,COL_HDR_HELP);
        char count[21];
        snprintf(text,sizeof text,"DBG  L%d  %.18s  #%d  %s",line,mc_function(pc),depth,decimal_count(count,r->steps));
        dtext(5,4,C_WHITE,text);
        int end=pos;
        for (int i=0;i<6 && end<=blen;i++) {
            int row=start+i,y=24+i*14,begin=end;
            end=line_end_of(begin);
            int active=row==line;
            if (active) drect(0,y-1,DWIDTH-1,y+12,COL_SEL_BG);
            snprintf(text,sizeof text,"%d",row);
            dtext(5,y,active ? COL_KEY_FN : COL_MUTED,text);
            if (break_index(row)>=0) drect(0,y,3,y+10,COL_CUR);
            if (begin+xoff<end)
                dtext_opt(45,y,active ? C_WHITE : COL_TEXT,C_NONE,DTEXT_LEFT,DTEXT_TOP,
                          buf+begin+xoff,end-begin-xoff);
            end++;
        }
        drect(0,109,DWIDTH-1,124,COL_PANEL);
        snprintf(text,sizeof text,"%s  %d    Stack %d   Free %d",
                 page ? "CALLS" : "VARS",scroll+1,(int)r->capacity-r->msp,mc_heap_free(r));
        dtext(5,111,C_WHITE,text);
        int more=0;
        for (int i=0;i<7;i++) {
            int n=i+scroll;
            if (page) {
                if (n>=depth) break;
                int at=n ? (int)r->frames[depth-n].pc-1 : pc;
                snprintf(text,sizeof text,"#%d  %.23s  L%d",depth-n,mc_function(at),p->code[at].line);
            } else if (!mc_variable(r,pc,n,text,sizeof text)) break;
            if (i==6) { more=1; break; }
            dtext(6,127+i*13,COL_TEXT,text);
        }
        draw_footer(labels);
        dupdate();
        key_event_t e=getkey_opt(GETKEY_REP_ARROWS,NULL);
        if (e.type!=KEYEV_DOWN && e.type!=KEYEV_HOLD) continue;
        if (e.key==KEY_UP && scroll>0) scroll--;
        if (e.key==KEY_DOWN && more) scroll++;
        if (e.key==KEY_LEFT && xoff>=4) xoff-=4;
        if (e.key==KEY_RIGHT && xoff<blen) xoff+=4;
        if (e.type!=KEYEV_DOWN) continue;
        if (e.key==KEY_F4) { page=!page; scroll=0; continue; }
        if (e.key==KEY_F6 || e.key==KEY_ACON || e.key==KEY_EXIT) {
            pause_ms+=stats_ticks-paused_at;
            return 1;
        }
        if (e.key==KEY_F1 || e.key==KEY_EXE) debug_action=DBG_NEXT;
        else if (e.key==KEY_F2) debug_action=DBG_INTO;
        else if (e.key==KEY_F3) debug_action=DBG_OUT;
        else if (e.key==KEY_F5) debug_action=DBG_CONT;
        else continue;
        pause_ms+=stats_ticks-paused_at;
        debug_depth=depth;
        return 0;
    }
}

static void draw_footer_label(int x, int w, const char *label)
{
    if (!label || !label[0])
        return;
    int tw = 0;
    dsize(label, NULL, &tw, NULL);
    dtext_opt(x + (w - tw) / 2, FOOTER_Y + 2, C_WHITE, C_NONE,
              DTEXT_LEFT, DTEXT_TOP, label, -1);
}

/* F5 slot: only the case indicator; modifier state is shown in the header. */
static void draw_status_panel(int x, int w)
{
    int y = FOOTER_Y + 2;
    int wA = 0, wM = 0, wa = 0;
    dsize("A", NULL, &wA, NULL);
    dsize("<>", NULL, &wM, NULL);
    dsize("a", NULL, &wa, NULL);
    int bx = x + (w - (wA + wM + wa)) / 2;
    dtext(bx, y, case_upper ? COL_KEY_FN : COL_DIM, "A");
    dtext(bx + wA, y, COL_DIM, "<>");
    dtext(bx + wA + wM, y, case_upper ? COL_DIM : COL_KEY_FN, "a");
}

static void draw_editor_footer(void)
{
    if (shift_pending) {
        static const char *const shifted[6]={"DEBUG","BREAK","FORMAT","FIND","UNDO","REDO"};
        draw_footer(shifted);
        return;
    }
    int w = DWIDTH / 6;
    const char *labels[4] = {"RUN","SAVE","FILES","INSERT"};

    drect(0, FOOTER_Y, DWIDTH - 1, DHEIGHT - 1, COL_STATUS);
    for (int i = 0; i < 4; i++) {
        if (i > 0)
            drect(i * w - 1, FOOTER_Y, i * w - 1, DHEIGHT - 1, COL_SEP);
        draw_footer_label(i * w, w, labels[i]);
    }
    drect(4 * w - 1, FOOTER_Y, 4 * w - 1, DHEIGHT - 1, COL_SEP);
    draw_status_panel(4 * w, w);
    drect(5 * w - 1, FOOTER_Y, 5 * w - 1, DHEIGHT - 1, COL_SEP);
    draw_footer_label(5 * w, w, "SYM");
    drect(0, FOOTER_Y, DWIDTH - 1, FOOTER_Y, COL_SEP);
}

static const char *const FILE_KEYS[6] = { "OPEN", "NEW", "RENAME", "DELETE", "UP", "BACK" };
static const char *const RESULT_KEYS[6] = { "EDIT", "RUN", "STATS", "", "", "" };
static const char *const STATS_KEYS[6] = { "EDIT", "RUN", "OUT", "", "", "" };



static int draw_input_state(int x, int y)
{
    const char *label = "123";
    int underline = 0;

    if (shift_pending)
        label = "S";
    else if (alpha_pending || alpha_lock) {
        label = case_upper ? "A" : "a";
        underline = alpha_lock;
    }

    int tw = 0, th = 0;
    dsize(label, NULL, &tw, &th);
    dtext(x, y, COL_KEY_FN, label);
    if (underline)
        drect(x, y + th, x + tw - 1, y + th, COL_KEY_FN);
    return tw;
}

/* Palette 0 disables coloring. Keep light text over the cursor line and CLIP. */
static color_t token_color(int kind, int dark)
{
    /* RGB565: plain, type, control, number, string, comment, directive, call. */
    static const color_t ink[2][8] = {
        {0x0000, 0x0018, 0x600f, 0x7000, 0x0202, 0x2188, 0x680d, 0x3015},
        {0x0000, 0x7000, 0x600d, 0x60e0, 0x0201, 0x3982, 0x4812, 0x0018}
    };
    static const color_t light[2][8] = {
        {0xffff, 0x47ff, 0xfdff, 0xffe0, 0x6ff0, 0xc69f, 0xff10, 0xbfff},
        {0xffff, 0xffe0, 0xfdb9, 0xfe48, 0x97eb, 0xe6b6, 0xedff, 0x67ff}
    };
    int warm = highlight == 2;
    return dark ? light[warm][kind] : ink[warm][kind];
}

/* | marks the cursor after insertion. NULL text opens a submenu. */
typedef struct { const char *name, *text; } InsertItem;
static const InsertItem keyword_items[] = {
    {"int", "int |"},
    {"char", "char |"},
    {"void", "void |"},
    {"short", "short |"},
    {"long", "long |"},
    {"float", "float |"},
    {"double", "double |"},
    {"signed", "signed |"},
    {"unsigned", "unsigned |"},
    {"_Bool", "_Bool |"},
    {"const", "const |"},
    {"static", "static |"},
    {"extern", "extern |"},
    {"volatile", "volatile |"},
    {"register", "register |"},
    {"typedef", "typedef |"},
    {"struct", "struct |"},
    {"union", "union |"},
    {"enum", "enum |"},
    {"sizeof", "sizeof(|)"},
    {"return", "return |;"},
    {"continue", "continue;|"},
    {"goto", "goto |;"}
};
static const InsertItem switch_items[] = {
    {"switch(){}", "switch(|){\n    \n}"},
    {"case  :", "case | :"},
    {"default:", "default:|"},
    {"break;", "break;|"}
};
static const InsertItem include_items[] = {
    {"<stdio.h>", "#include <stdio.h>\n|"},
    {"<stdlib.h>", "#include <stdlib.h>\n|"},
    {"<string.h>", "#include <string.h>\n|"},
    {"<math.h>", "#include <math.h>\n|"},
    {"<gint.h>", "#include <gint.h>\n|"},
    {"<ctype.h>", "#include <ctype.h>\n|"},
    {"<stdbool.h>", "#include <stdbool.h>\n|"},
    {"<stdint.h>", "#include <stdint.h>\n|"},
    {"<stddef.h>", "#include <stddef.h>\n|"},
    {"<limits.h>", "#include <limits.h>\n|"},
    {"<float.h>", "#include <float.h>\n|"},
    {"<stdarg.h>", "#include <stdarg.h>\n|"},
    {"<assert.h>", "#include <assert.h>\n|"},
    {"<time.h>", "#include <time.h>\n|"},
    {"<...>", "#include <|>\n"},
    {"local .h", "#include \"|.h\"\n"}
};
static const InsertItem templates[] = {
    {"Keywords", NULL},
    {"main", "#include <stdio.h>\n\nint main()\n{\n    |\n    return 0;\n}\n"},
    {"if", "if (|) {\n    \n}"},
    {"if / else", "if (|) {\n    \n} else {\n    \n}"},
    {"for", "for(|;;){\n    \n}"},
    {"while", "while (|) {\n    \n}"},
    {"do / while", "do {\n    |\n} while (0);"},
    {"switch", NULL},
    {"#include", NULL},
    {"gint loop", "#include <gint.h>\n\nint main() {\n    while (!keydown(KEY_EXIT)) {\n        dclear(C_WHITE);\n        |\n        dupdate();\n        sleep_ms(16);\n    }\n    return 0;\n}\n"},
    {"printf", "printf(\"|\");"},
    {"putchar", "putchar(|);"},
    {"puts", "puts(|);"},
    {"scanf", "scanf(\"|\");"},
    {"sprintf", "sprintf(|,);"},
    {"snprintf", "snprintf(|,,);"},
    {"sscanf", "sscanf(|,);"},
    {"getchar", "getchar();|"},
    {"fopen", "fopen(|,);"},
    {"fclose", "fclose(|);"},
    {"fread", "fread(|,,,);"},
    {"fwrite", "fwrite(|,,,);"},
    {"fseek", "fseek(|,,);"},
    {"ftell", "ftell(|);"},
    {"rewind", "rewind(|);"},
    {"fgets", "fgets(|,,);"},
    {"fputs", "fputs(|,);"},
    {"fgetc", "fgetc(|);"},
    {"fputc", "fputc(|,);"},
    {"fprintf", "fprintf(|,);"},
    {"fscanf", "fscanf(|,);"},
    {"feof", "feof(|);"},
    {"ferror", "ferror(|);"},
    {"clearerr", "clearerr(|);"},
    {"fflush", "fflush(|);"},
    {"vprintf", "vprintf(|,);"},
    {"vfprintf", "vfprintf(|,,);"},
    {"vsprintf", "vsprintf(|,,);"},
    {"vsnprintf", "vsnprintf(|,,,);"},
    {"vscanf", "vscanf(|,);"},
    {"vfscanf", "vfscanf(|,,);"},
    {"vsscanf", "vsscanf(|,,);"},
    {"malloc", "malloc(|);"},
    {"strtol", "strtol(|,,);"},
    {"strtoul", "strtoul(|,,);"},
    {"strtod", "strtod(|,);"},
    {"atof", "atof(|);"},
    {"realloc", "realloc(|,);"},
    {"free", "free(|);"},
    {"calloc", "calloc(|,);"},
    {"abs", "abs(|);"},
    {"atoi", "atoi(|);"},
    {"exit", "exit(|);"},
    {"rand", "rand();|"},
    {"srand", "srand(|);"},
    {"strlen", "strlen(|);"},
    {"strncpy", "strncpy(|,,);"},
    {"strncat", "strncat(|,,);"},
    {"strchr", "strchr(|,);"},
    {"strrchr", "strrchr(|,);"},
    {"strstr", "strstr(|,);"},
    {"memcmp", "memcmp(|,,);"},
    {"memmove", "memmove(|,,);"},
    {"memchr", "memchr(|,,);"},
    {"strtok", "strtok(|,);"},
    {"strcpy", "strcpy(|,);"},
    {"strcat", "strcat(|,);"},
    {"strcmp", "strcmp(|,);"},
    {"strncmp", "strncmp(|,,);"},
    {"memset", "memset(|,,);"},
    {"memcpy", "memcpy(|,,);"},
    {"sqrt", "sqrt(|);"},
    {"log10", "log10(|);"},
    {"log2", "log2(|);"},
    {"exp2", "exp2(|);"},
    {"round", "round(|);"},
    {"trunc", "trunc(|);"},
    {"sinh", "sinh(|);"},
    {"cosh", "cosh(|);"},
    {"tanh", "tanh(|);"},
    {"cbrt", "cbrt(|);"},
    {"atan2", "atan2(|,);"},
    {"hypot", "hypot(|,);"},
    {"fmin", "fmin(|,);"},
    {"fmax", "fmax(|,);"},
    {"isnan", "isnan(|);"},
    {"isinf", "isinf(|);"},
    {"pow", "pow(|,);"},
    {"sin", "sin(|);"},
    {"cos", "cos(|);"},
    {"tan", "tan(|);"},
    {"fabs", "fabs(|);"},
    {"floor", "floor(|);"},
    {"ceil", "ceil(|);"},
    {"log", "log(|);"},
    {"exp", "exp(|);"},
    {"atan", "atan(|);"},
    {"asin", "asin(|);"},
    {"acos", "acos(|);"},
    {"fmod", "fmod(|,);"},
    {"getkey", "getkey();|"},
    {"keydown", "keydown(|);"},
    {"keypressed", "keypressed(|);"},
    {"keyreleased", "keyreleased(|);"},
    {"clearevents", "clearevents();|"},
    {"keypoll", "keypoll();|"},
    {"dclear", "dclear(|);"},
    {"dpixel", "dpixel(|,,);"},
    {"dline", "dline(|,,,,);"},
    {"drect", "drect(|,,,,);"},
    {"dtext", "dtext(|,,,);"},
    {"dupdate", "dupdate();|"},
    {"rgb", "rgb(|,,);"},
    {"delay_ms", "delay_ms(|);"},
    {"sleep_ms", "sleep_ms(|);"},
    {"getyear", "getyear();|"},
    {"getmonth", "getmonth();|"},
    {"getday", "getday();|"},
    {"gethour", "gethour();|"},
    {"getminute", "getminute();|"},
    {"getsecond", "getsecond();|"},
    {"getweekday", "getweekday();|"},
    {"getdatetime", "getdatetime(|);"},
    {"millis", "millis();|"},
    {"datetime_t", "datetime_t |"},
    {"isalnum", "isalnum(|);"},
    {"isalpha", "isalpha(|);"},
    {"isblank", "isblank(|);"},
    {"iscntrl", "iscntrl(|);"},
    {"isdigit", "isdigit(|);"},
    {"isgraph", "isgraph(|);"},
    {"islower", "islower(|);"},
    {"isprint", "isprint(|);"},
    {"ispunct", "ispunct(|);"},
    {"isspace", "isspace(|);"},
    {"isupper", "isupper(|);"},
    {"isxdigit", "isxdigit(|);"},
    {"tolower", "tolower(|);"},
    {"toupper", "toupper(|);"},
    {"assert", "assert(|);"},
    {"va_start", "va_start(|,);"},
    {"va_arg", "va_arg(|,);"},
    {"va_copy", "va_copy(|,);"},
    {"va_end", "va_end(|);"},
    {"va_list", "va_list |"},
    /* stdbool.h */
    {"bool", "bool |"},
    {"true", "true|"},
    {"false", "false|"},
    {"__bool_true_false_are_defined", "__bool_true_false_are_defined|"},
    /* stdint.h */
    {"int8_t", "int8_t |"},
    {"uint8_t", "uint8_t |"},
    {"int16_t", "int16_t |"},
    {"uint16_t", "uint16_t |"},
    {"int64_t", "int64_t |"},
    {"uint64_t", "uint64_t |"},
    {"int32_t", "int32_t |"},
    {"uint32_t", "uint32_t |"},
    {"intptr_t", "intptr_t |"},
    {"uintptr_t", "uintptr_t |"},
    {"INT8_MIN", "INT8_MIN|"},
    {"INT8_MAX", "INT8_MAX|"},
    {"UINT8_MAX", "UINT8_MAX|"},
    {"INT16_MIN", "INT16_MIN|"},
    {"INT16_MAX", "INT16_MAX|"},
    {"UINT16_MAX", "UINT16_MAX|"},
    {"INT32_MIN", "INT32_MIN|"},
    {"INT32_MAX", "INT32_MAX|"},
    {"UINT32_MAX", "UINT32_MAX|"},
    {"INT64_MIN", "INT64_MIN|"},
    {"INT64_MAX", "INT64_MAX|"},
    {"UINT64_MAX", "UINT64_MAX|"},
    {"SIZE_MAX", "SIZE_MAX|"},
    /* stddef.h */
    {"size_t", "size_t |"},
    {"ptrdiff_t", "ptrdiff_t |"},
    {"NULL", "NULL|"},
    {"offsetof", "offsetof(|,)"},
    /* limits.h */
    {"CHAR_BIT", "CHAR_BIT|"},
    {"CHAR_MAX", "CHAR_MAX|"},
    {"CHAR_MIN", "CHAR_MIN|"},
    {"SCHAR_MIN", "SCHAR_MIN|"},
    {"SCHAR_MAX", "SCHAR_MAX|"},
    {"UCHAR_MAX", "UCHAR_MAX|"},
    {"SHRT_MIN", "SHRT_MIN|"},
    {"SHRT_MAX", "SHRT_MAX|"},
    {"USHRT_MAX", "USHRT_MAX|"},
    {"INT_MIN", "INT_MIN|"},
    {"INT_MAX", "INT_MAX|"},
    {"UINT_MAX", "UINT_MAX|"},
    {"LONG_MIN", "LONG_MIN|"},
    {"LONG_MAX", "LONG_MAX|"},
    {"ULONG_MAX", "ULONG_MAX|"},
    {"LLONG_MIN", "LLONG_MIN|"},
    {"LLONG_MAX", "LLONG_MAX|"},
    {"ULLONG_MAX", "ULLONG_MAX|"},
    /* float.h */
    {"FLT_RADIX", "FLT_RADIX|"},
    {"FLT_DIG", "FLT_DIG|"},
    {"DBL_DIG", "DBL_DIG|"},
    {"FLT_MIN", "FLT_MIN|"},
    {"FLT_MAX", "FLT_MAX|"},
    {"DBL_MIN", "DBL_MIN|"},
    {"DBL_MAX", "DBL_MAX|"},
    {"FLT_EPSILON", "FLT_EPSILON|"},
    {"DBL_EPSILON", "DBL_EPSILON|"},
    {"time", "time(NULL);|"},
    {"time_t", "time_t |"},
    {"clock", "clock();|"},
    {"clock_t", "clock_t |"},
    {"CLOCKS_PER_SEC", "CLOCKS_PER_SEC|"},
};
enum { CODE_TEMPLATES = 10 };
#define TEMPLATE_COUNT ((int)(sizeof templates / sizeof templates[0]))

static void insert_template(const char *text)
{
    int start = line_start_of(cursor), indent = 0;
    while (start + indent < cursor && buf[start + indent] == ' ') indent++;
    char *out = (char *)result.mem;
    size_t last = strlen(text);
    if (last && text[last-1] == '|') last--;
    int end = cursor + (last && text[last-1] == ';' && buf[cursor] == ';');
    int n = 0, mark = 0, room = EDIT_MAX - blen + end - cursor;
    for (const char *p = text; *p; p++) {
        if (*p == '|') { mark = n; continue; }
        char ch=*p;
        int pad=0;
        if (ch=='\n') {
            pad=indent;
            /* Template source uses four spaces per indentation level. */
            while (!strncmp(p+1,"    ",4)) {
                pad+=indent_width();
                p+=4;
            }
        }
        if (n + 1 + pad > room) { set_msg("Buffer full"); return; }
        out[n++] = ch;
        if (pad) { memset(out+n, ' ', pad); n += pad; }
    }
    int at = cursor;
    replace_range(at, end, out, n);
    cursor = at + mark;
}



/* Each group covers consecutive entries in templates[]. */
static const struct { const char *label; int count; } insert_groups[] = {
    {"Common", CODE_TEMPLATES}, {"stdio.h", 32}, {"stdlib.h", 13},
    {"string.h", 16}, {"math.h", 29}, {"gint.h", 25}, {"ctype.h", 14}, {"assert.h", 1}, {"stdarg.h", 5},
    {"stdbool.h", 4}, {"stdint.h", 23}, {"stddef.h", 4}, {"limits.h", 18}, {"float.h", 9}, {"time.h", 5}
};
#define GROUP_COUNT ((int)(sizeof insert_groups / sizeof *insert_groups))

static void template_menu(void)
{
    static int group, selection[GROUP_COUNT];
    int right = 0, shift = 0, subrow = 0;
    const InsertItem *branch = NULL;
    for (;;) {
        int first = 0;
        for (int i = 0; i < group; i++) first += insert_groups[i].count;
        int count = insert_groups[group].count, row = selection[group];
        const InsertItem *items = templates + first;
        enum { LEFT_W = 88 };
        const InsertItem *children = NULL;
        int child_count = 0;
        if (right && !items[row].text) {
            if (!strcmp(items[row].name, "Keywords")) {
                children = keyword_items;
                child_count = sizeof keyword_items / sizeof *keyword_items;
            } else if (!strcmp(items[row].name, "switch")) {
                children = switch_items;
                child_count = sizeof switch_items / sizeof *switch_items;
            } else {
                children = include_items;
                child_count = sizeof include_items / sizeof *include_items;
            }
        }
        int visible = (DHEIGHT - HEADER_H - 4) / LINE_H;
        int top = row < visible ? 0 : row - visible + 1;
        int columns = children == keyword_items ? 2 : 1;
        int sub_x = columns == 2 ? 190 : 238;
        int sub_rows = (child_count + columns - 1) / columns;
        int edge = children ? sub_x : DWIDTH;
        dclear(C_WHITE);
        drect(0, 0, DWIDTH-1, HEADER_H-1, COL_HDR_EDIT);
        dtext(8, 5, C_WHITE, "INSERT");
        dtext(LEFT_W+9, 5, COL_KEY_FN, group ? insert_groups[group].label : "Templates");
        if (children) dtext(sub_x+9, 5, COL_KEY_FN, items[row].name);
        dprint_opt(DWIDTH-8, 5, C_WHITE, C_NONE, DTEXT_RIGHT, DTEXT_TOP,
                   "%d / %d", branch ? subrow+1 : row+1, branch ? child_count : count);
        drect(0, HEADER_H, LEFT_W-1, DHEIGHT-1, COL_PANEL);
        for (int i = 0; i < GROUP_COUNT; i++) {
            int y = HEADER_H + 3 + i*((DHEIGHT-HEADER_H-2)/GROUP_COUNT);
            if (i == group)
                drect(3, y-2, LEFT_W-4, y+LINE_H-2, right ? COL_SEL_STRONG : COL_KEY_FN);
            dtext(8, y, i == group && !right ? C_BLACK : C_WHITE, insert_groups[i].label);
        }
        for (int i = top; i < count && i < top+visible; i++) {
            int y = HEADER_H + 3 + (i-top)*LINE_H;
            int selected = right && i == row;
            if (selected)
                drect(LEFT_W+1, y-1, edge-3, y+LINE_H-2, branch ? COL_KEY_FN : COL_SEL_STRONG);
            color_t fg = selected && !branch ? C_WHITE : COL_TEXT;
            dprint_opt(LEFT_W+9, y, fg, C_NONE, DTEXT_LEFT, DTEXT_TOP,
                       "%s%s", items[i].name, group && strchr(items[i].text, '(') ? "()" : "");
            if (!items[i].text) dtext(edge-16, y, fg, ">");
        }
        if (children) {
            int width = (DWIDTH-sub_x)/columns;
            int subtop = branch && subrow%sub_rows >= visible ? subrow%sub_rows-visible+1 : 0;
            for (int col=0; col<columns; col++) {
                int x=sub_x+col*width;
                drect(x,HEADER_H,x,DHEIGHT-1,COL_BORDER);
                for (int j=subtop; j<sub_rows && j<subtop+visible; j++) {
                    int i=col*sub_rows+j;
                    if (i>=child_count) break;
                    int y=HEADER_H+3+(j-subtop)*LINE_H;
                    int selected=branch && i==subrow;
                    if (selected)
                        drect(x+2,y-1,x+width-3,y+LINE_H-2,COL_SEL_STRONG);
                    dtext(x+7,y,selected ? C_WHITE : COL_TEXT,children[i].name);
                }
            }
            if (sub_rows > visible)
                draw_scrollbar(HEADER_H+2,visible*LINE_H,subtop,visible,sub_rows);
        } else if (count > visible)
            draw_scrollbar(HEADER_H+2, visible*LINE_H, top, visible, count);
        dupdate();
        key_event_t e = getkey_opt(GETKEY_REP_ARROWS, NULL);
        if (e.type != KEYEV_DOWN && e.type != KEYEV_HOLD) continue;
        if (e.key == KEY_SHIFT) {
            if (e.type == KEYEV_DOWN) shift = !shift;
            continue;
        }
        int equals = shift && e.key == KEY_DOT;
        shift = 0;
        if (e.key == KEY_UP || e.key == KEY_DOWN) {
            int dir = e.key == KEY_UP ? -1 : 1;
            if (branch) {
                int base = subrow/sub_rows*sub_rows;
                int rows = child_count-base < sub_rows ? child_count-base : sub_rows;
                subrow = base+(subrow-base+rows+dir)%rows;
            }
            else if (right) selection[group] = (row + count + dir) % count;
            else group = (group + GROUP_COUNT + dir) % GROUP_COUNT;
            continue;
        }
        if (e.type != KEYEV_DOWN) continue;
        if (branch && columns==2) {
            if (e.key==KEY_RIGHT) {
                if (subrow<sub_rows) {
                    subrow+=sub_rows;
                    if (subrow>=child_count) subrow=child_count-1;
                }
                continue;
            }
            if (e.key==KEY_LEFT && subrow>=sub_rows) {
                subrow-=sub_rows;
                continue;
            }
        }
        if (branch && (e.key == KEY_LEFT || e.key == KEY_EXIT)) {
            branch = NULL;
            continue;
        }
        if (e.key == KEY_EXIT || e.key == KEY_F6) return;
        if (e.key == KEY_LEFT) { right = 0; continue; }
        int confirm = equals || e.key == KEY_F1 || e.key == KEY_EXE;
        if (!right && (confirm || e.key == KEY_RIGHT)) { right = 1; continue; }
        if (children && !branch && (confirm || e.key == KEY_RIGHT)) {
            branch = children;
            subrow = 0;
            continue;
        }
        if (confirm) {
            insert_template(branch ? branch[subrow].text : items[row].text);
            return;
        }
    }
}

/* Use idle VM storage for a stack of byte offsets, including on deeply
   nested input. The same scanner used for coloring skips quotes/comments. */
static int find_brackets(int *first)
{
    _Static_assert(EDIT_MAX <= 65535 && sizeof result.mem >= 2 * EDIT_MAX,
                   "bracket stack capacity");
    *first = -1;
    if (cursor < blen && strchr("()[]{}", buf[cursor])) *first = cursor;
    else if (cursor && strchr("()[]{}", buf[cursor-1])) *first = cursor-1;
    if (*first < 0) return -1;
    int state = CODE, i = 0, depth = 0;
    while (i < blen) {
        int a = i;
        int kind = scan_piece(&i, blen, &state, 0);
        if (kind != PLAIN) {
            if (a <= *first && *first < i) { *first = -1; return -1; }
            continue;
        }
        char c = buf[a];
        if (c == '(' || c == '[' || c == '{') {
            uint16_t offset = (uint16_t)a;
            memcpy(result.mem + 2*depth++, &offset, 2);
        }
        else if (c == ')' || c == ']' || c == '}') {
            if (!depth) { if (a == *first) return -1; continue; }
            uint16_t open;
            memcpy(&open, result.mem + 2*(--depth), 2);
            if (closing_char(buf[open]) != c) {
                if (a >= *first) return -1;
                depth = 0;
                continue;
            }
            if (open == *first) return a;
            if (a == *first) return open;
        }
    }
    return -1;
}

static void draw_source(int start, int end, int y, int current, int *state, int first, int mate)
{
    /* dnsize omits the gap between separately drawn text fragments. */
    static int gap = -1;
    if (gap < 0) {
        int one = 0, two = 0;
        dsize("M", NULL, &one, NULL);
        dsize("MM", NULL, &two, NULL);
        gap = two > 2 * one ? two - 2 * one : 0;
    }
    int x = EDIT_X - hscroll;
    int sel = clip_anchor >= 0 && clip_anchor != cursor;
    int lo = sel ? selection_start() : -1, hi = sel ? selection_end() : -1;
    int i = start;
    while (i < end) {
        int a = i;
        int kind = PLAIN;
        if (highlight) kind = scan_piece(&i, end, state, 1);
        else i = end;
        if (x >= DWIDTH) continue;
        while (a < i) {
            int b = i, width = 0;
            if (a < lo && lo < b) b = lo;
            if (a < hi && hi < b) b = hi;
            int marked = a == first || a == mate;
            if (marked) b = a+1;
            else {
                if (first > a && first < b) b = first;
                if (mate > a && mate < b) b = mate;
            }
            dnsize(buf+a, b-a, NULL, &width, NULL);
            color_t fg = token_color(kind, black_bg || current || (a >= lo && a < hi));
            if (marked && x + width >= EDIT_X) {
                drect(x, y, x + width + gap - 1, y + code_height() - 2,
                      mate < 0 ? COL_HDR_ERR : COL_KEY_FN);
                fg = mate < 0 ? C_WHITE : COL_TEXT;
            }
            if (x + width >= EDIT_X)
                dtext_opt(x, y, fg,
                          C_NONE, DTEXT_LEFT, DTEXT_TOP, buf+a, b-a);
            x += width + gap;
            a = b;
        }
    }
    if (*state != BLOCK) *state = CODE;
}

#ifndef CONFIG_PATH
#define CONFIG_PATH "/MINIC.CFG"
#endif

/* MCF2 | packed settings | indent/spacing | path | CRC16 */
enum { CFG_SIZE=6+CFG_PATH_CAP+2 };

static int valid_last_path(const char *path)
{
    if (!*path) return 1;
    if (*path!='/' || strchr(path,92) || strstr(path,"//") ||
        strstr(path,"/../") || strstr(path,"/./")) return 0;
    const char *name=strrchr(path,'/')+1;
    return strlen(name)<FILE_NAME_MAX && (has_c_ext(name) || has_h_ext(name));
}

static unsigned cfg_crc(const unsigned char *b)
{
    uint16_t crc=0xffff;
    for (int i=0;i<CFG_SIZE-2;i++) {
        crc^=(uint16_t)b[i]<<8;
        for (int j=0;j<8;j++) crc=(crc<<1)^((crc&0x8000)?0x1021:0);
    }
    return crc;
}

static int read_config(unsigned char *b)
{
    int fd=open(CONFIG_PATH,O_RDONLY);
    if (fd<0) return -1;
    int n=read(fd,b,CFG_SIZE+1);
    close(fd);
    return n;
}

static int save_settings(void)
{
    unsigned char b[CFG_SIZE]="MCF2", check[CFG_SIZE+1];
    b[4]=settings_code();
    b[5]=indent_choice+2*format_spaces;
    strcpy((char *)b+6,last_path);
    unsigned crc=cfg_crc(b);
    b[CFG_SIZE-2]=crc>>8;
    b[CFG_SIZE-1]=crc&255;

    int n=read_config(check);
    int flags=O_WRONLY|O_CREAT|O_EXCL;
    if (n>=0) {
        if (n==CFG_SIZE && !memcmp(b,check,CFG_SIZE)) return 1;
        /* Replace known MiniC formats only. No legacy settings import. */
        if (n<4 || (memcmp(check,"MCF2",4) && memcmp(check,"MCF1",4))) return 0;
        flags=O_WRONLY|O_TRUNC;
    }
    int fd=open(CONFIG_PATH,flags,0666);
    if (fd<0) return 0;
    int ok=write(fd,b,CFG_SIZE)==CFG_SIZE;
    if (close(fd)!=0 || !ok) return 0;
    return read_config(check)==CFG_SIZE && !memcmp(check,b,CFG_SIZE);
}

static void apply_settings(int code,int flags)
{
    indent_choice=flags&1;
    format_spaces=flags>>1;
    highlight=code%3;
    black_bg=code/3%2;
    pool_choice=code/6%POOL_OPTIONS;
    line_gap=code/SETTINGS_PER_GAP;
}

static void load_settings(void)
{
    unsigned char b[CFG_SIZE+1];
    last_path[0]=0;
    apply_settings(1,3);
    if (read_config(b)!=CFG_SIZE || memcmp(b,"MCF2",4) ||
        b[4]>=GAP_OPTIONS*SETTINGS_PER_GAP || b[5]>=4 ||
        cfg_crc(b)!=(unsigned)(b[CFG_SIZE-2]*256+b[CFG_SIZE-1]) ||
        !memchr(b+6,0,CFG_PATH_CAP) || !valid_last_path((char *)b+6)) return;
    apply_settings(b[4],b[5]);
    strcpy(last_path,(char *)b+6);
}

static void setup_editor(void)
{
    static const char *const labels[]={"Syntax highlighting","Background","VM pool (KiB)","Line spacing (px)","Auto indent (spaces)","Format: add spaces"};
    static const char *const options[][6]={
        {"OFF","COOL","WARM"},
        {"WHITE","BLACK"},
        {"AUTO","64","96","128","192","256"},
        {"0","1","2","3","4","5"},
        {"2","4"},
        {"OFF","ON"}
    };
    static const int counts[]={3,2,POOL_OPTIONS,GAP_OPTIONS,2,2};
    static const int keys[]={KEY_F1,KEY_F2,KEY_F3,KEY_F4,KEY_F5,KEY_F6};
    int *const values[]={&highlight,&black_bg,&pool_choice,&line_gap,&indent_choice,&format_spaces};
    enum { ROWS=sizeof labels/sizeof *labels };
    int previous=settings_code(), old_indent=indent_choice, old_spaces=format_spaces, row=0;
    for (;;) {
        dclear(C_WHITE);
        drect(0,0,DWIDTH-1,HEADER_H-1,COL_HDR_EDIT);
        dtext(8,5,C_WHITE,"SET UP");
        dtext_opt(DWIDTH-9,5,C_WHITE,C_NONE,DTEXT_RIGHT,DTEXT_TOP,"EXIT / EXE  Save",-1);
        for (int i=0;i<ROWS;i++) {
            int y=HEADER_H+2+i*18;
            int active=i==row;
            drect(8,y,DWIDTH-9,y+16,active ? COL_SEL_BG : 0xef7e);
            if (active) drect(8,y,11,y+16,COL_KEY_FN);
            dtext(19,y+3,active ? C_WHITE : COL_TEXT,labels[i]);
            dtext_opt(DWIDTH-19,y+3,active ? COL_KEY_FN : COL_HDR_HELP,
                      C_NONE,DTEXT_RIGHT,DTEXT_TOP,options[i][*values[i]],-1);
        }

        static const char *const sample[]={"int ","main","() { ","return ","42","; } ","// C"};
        static const char *const compact[]={"int ","main","(){","return ","42",";} ","// C"};
        const char *const *preview=format_spaces ? sample : compact;
        static const int kinds[]={WORD,CALL,PLAIN,FLOW,NUMBER,PLAIN,COMMENT};
        int pitch=code_pitch(), y=174-pitch;
        dtext(9,133,COL_MUTED,"PREVIEW");
        dprint_opt(DWIDTH-9,133,COL_MUTED,C_NONE,DTEXT_RIGHT,DTEXT_TOP,"%d lines",code_rows());
        drect(8,151,DWIDTH-9,198,COL_BORDER);
        drect(9,152,DWIDTH-10,197,editor_bg());
        drect(9,y+pitch-1,DWIDTH-10,y+pitch+code_height()-2,editor_line());
        int x=17;
        for (int i=0;i<7;i++) {
            int w=0, kind=highlight ? kinds[i] : PLAIN;
            dtext(x,y,token_color(kind,black_bg),preview[i]);
            dtext(x,y+pitch,token_color(kind,1),preview[i]);
            dsize(preview[i],NULL,&w,NULL);
            x+=w;
        }
        draw_footer(options[row]);
        int cell=DWIDTH/6, left=cell * *values[row];
        drect(left+1,FOOTER_Y-2,left+cell-2,FOOTER_Y,COL_KEY_FN);
        dupdate();
        key_event_t e=getkey_opt(0,NULL);
        if (e.type!=KEYEV_DOWN) continue;
        int k=e.key;
        if (k==KEY_EXIT || k==KEY_EXE) break;
        if (k==KEY_UP || k==KEY_DOWN) {
            row=(row+(k==KEY_UP ? ROWS-1 : 1))%ROWS;
            continue;
        }
        int n=counts[row];
        if (k==KEY_LEFT || k==KEY_RIGHT)
            *values[row]=(*values[row]+(k==KEY_LEFT ? n-1 : 1))%n;
        for (int i=0;i<n;i++)
            if (k==keys[i]) *values[row]=i;
    }
    if ((previous!=settings_code() || old_indent!=indent_choice || old_spaces!=format_spaces) && !save_settings())
        set_msg("Settings not saved");
}

static void render_editor(void)
{
    const int pitch=code_pitch(), first_y=code_top(), header=first_y-1;
    const int visible=code_rows();
    dclear(editor_bg());

    int cl = line_number_of(cursor);
    int ls = line_start_of(cursor);
    int col = cursor - ls;
    int cw = 0, ch = 0;
    dnsize(buf + ls, cursor - ls, NULL, &cw, &ch);

    if (cw - hscroll > EDIT_W - 12)
        hscroll = cw - EDIT_W + 24;
    if (cw - hscroll < 0)
        hscroll = cw;
    if (hscroll < 0)
        hscroll = 0;

    /* Header */
    drect(0, 0, DWIDTH - 1, header - 1, COL_HDR_EDIT);
    drect(0, header - 1, DWIDTH - 1, header - 1, COL_ACCENT);
    dtext(6, 2, COL_ACCENT, "MiniC");
    int tw = 0;
    dsize("MiniC", NULL, &tw, NULL);
    char shown[20];
    strncpy(shown, cur_name, 10);
    shown[10] = 0;
    int file_x = 6 + tw + 6;
    int file_w = 0;
    dsize(shown, NULL, &file_w, NULL);
    dtext(file_x, 2, C_WHITE, shown);
    if (dirty) {
        dtext(file_x + file_w + 3, 2, COL_KEY_FN, "*");
        file_w += 11;
    }

    char info[32];
    snprintf(info, sizeof info, "Ln %d Col %d", cl + 1, col + 1);
    int info_w = 0;
    dsize(info, NULL, &info_w, NULL);
    int info_x = DWIDTH - 6 - info_w;
    dtext(info_x, 2, C_WHITE, info);
    int state_x = file_x + file_w + 8;
    int state_w = draw_input_state(state_x, 2);
    if (msg[0]) {
        int msg_x = state_x + state_w + 8;
        if (info_x - msg_x > 14) {
            struct dwindow old = dwindow_set((struct dwindow){
                msg_x, 0, info_x - 6, header
            });
            dtext(msg_x, 2, COL_KEY_FN, msg);
            dwindow_set(old);
        }
    }

    drect(0, header, GUTTER_W - 1, FOOTER_Y - 1, COL_GUTTER);
    drect(GUTTER_W, header, GUTTER_W, FOOTER_Y - 1, COL_BORDER);

    /* Current line highlight */
    if (cl >= top_line && cl < top_line + code_rows()) {
        int y = first_y + (cl - top_line) * pitch;
        drect(0, y - 1, GUTTER_W - 1, y + code_height() - 2, editor_line());
        drect(GUTTER_W + 1, y - 1, DWIDTH - 1, y + code_height() - 2, editor_line());
        drect(GUTTER_W + 1, y - 1, GUTTER_W + 2, y + code_height() - 2, COL_ACCENT);
    }

    /* Locate the visible lines */
    int row_start[visible];
    int row_end[visible];
    int row_lno[visible];
    int rows = 0;
    int start = 0, lno = 0;
    while (lno < top_line && start < blen) {
        while (start < blen && buf[start] != '\n')
            start++;
        if (start < blen)
            start++;
        lno++;
    }
    for (int r = 0; r < visible && start <= blen; r++) {
        int end = start;
        while (end < blen && buf[end] != '\n')
            end++;
        row_start[rows] = start;
        row_end[rows] = end;
        row_lno[rows] = lno;
        rows++;
        if (end >= blen)
            break;
        start = end + 1;
        lno++;
    }

    /* Gutter line numbers */
    for (int r = 0; r < rows; r++) {
        int y = first_y + r * pitch;
        if (row_lno[r] == error_row)
            drect(0, y - 1, GUTTER_W - 1, y + code_height() - 2, COL_HDR_ERR);
        if (break_index(row_lno[r]+1)>=0)
            drect(0,y,3,y+code_height()-3,COL_CUR);
        color_t fg = (row_lno[r] == cl) ? COL_KEY_FN : C_WHITE;
        dprint_opt(GUTTER_W - 5, y, fg, C_NONE, DTEXT_RIGHT, DTEXT_TOP,
                   "%d", row_lno[r] + 1);
    }

    int first, mate = find_brackets(&first);
    int lex_state = highlight && rows ? state_before(row_start[0]) : CODE;
    /* Line text and cursor, clipped to the text column */
    struct dwindow old = dwindow_set((struct dwindow){ EDIT_X, first_y, DWIDTH, FOOTER_Y });
    for (int r = 0; r < rows; r++) {
        int y = first_y + r * pitch;
        if (clip_anchor >= 0 && cursor != clip_anchor) {
            int a = selection_start(), b = selection_end();
            int start_pos = row_start[r], end_pos = row_end[r];
            if (a <= end_pos && b > start_pos) {
                int left = 0, right = 0;
                if (a > start_pos)
                    dnsize(buf + start_pos, a - start_pos, NULL, &left, NULL);
                if (b <= end_pos)
                    dnsize(buf + start_pos, b - start_pos, NULL, &right, NULL);
                else
                    right = DWIDTH + hscroll - EDIT_X; /* selected newline */
                int x = EDIT_X - hscroll;
                drect(x + left, y, x + right - 1, y + code_height() - 2, black_bg ? 0x50a8 : 0x20a9);
            }
        }
        draw_source(row_start[r], row_end[r], y, row_lno[r] == cl, &lex_state, first, mate);
        if (row_lno[r] == cl) {
            int cx = EDIT_X + cw - hscroll;
            drect(cx, y, cx + 1, y + code_height() - 2, COL_KEY_FN);
        }
    }
    dwindow_set(old);

    draw_scrollbar(first_y, (visible-1)*pitch + code_height()-1,
                   top_line, visible, line_number_of(blen) + 1);
    if (clip_anchor >= 0) draw_footer(CLIP_KEYS);
    else draw_editor_footer();
}

/* Pixel stops keep columns aligned even with a proportional font.
   Use the same walk for wrapping, painting and the input cursor. */
static int console_row(int start,int end,int maxw,int y,int *width)
{
    static int stop;
    if (!stop) {
        dsize("00000000",NULL,&stop,NULL);
        if (stop<=0) stop=64;
    }
    int x=0, pos=start;
    while (pos<end && x<maxw) {
        if (view_text[pos]=='\t') {
            x=(x/stop+1)*stop;
            if (x>maxw) x=maxw;
            pos++;
            continue;
        }
        int limit=pos;
        while (limit<end && view_text[limit]!='\t') limit++;
        int w=0;
        char saved=view_text[limit];
        view_text[limit]=0;
        const char *next=drsize(view_text+pos,NULL,maxw-x,&w);
        view_text[limit]=saved;
        int to=(int)(next-view_text);
        if (to<=pos) {
            if (pos!=start) break;
            to=pos+1;
        }
        if (to>limit) to=limit;
        dnsize(view_text+pos,to-pos,NULL,&w,NULL);
        if (y>=0)
            dtext_opt(12+x,y,COL_TEXT,C_NONE,DTEXT_LEFT,DTEXT_TOP,view_text+pos,to-pos);
        x+=w;
        pos=to;
        if (to<limit) break;
    }
    if (width) *width=x;
    return pos;
}

static void layout_text(int maxw)
{
    int n = (int)strlen(view_text);
    vrow_count = 0;
    if (n == 0) {
        vrow_off[0] = 0;
        vrow_len[0] = 0;
        vrow_count = 1;
        return;
    }

    int pos = 0;
    while (vrow_count < MAX_VROWS) {
        if (pos >= n)
            break;
        int end = pos;
        while (end < n && view_text[end] != '\n')
            end++;

        int first=pos;
        do {
            int next=console_row(first,end,maxw,-1,NULL);
            vrow_off[vrow_count]=first;
            vrow_len[vrow_count++]=next-first;
            first=next;
        } while (first<end && vrow_count<MAX_VROWS);

        if (end >= n)
            break;
        pos = end + 1;
    }
}

static void clamp_result_scroll(void)
{
    if (result_scroll > vrow_count - VISIBLE_LINES)
        result_scroll = vrow_count - VISIBLE_LINES;
    if (result_scroll < 0)
        result_scroll = 0;
}

static void stat_row(int row,const char *label,const char *value)
{
    int y=EDIT_Y+row*14;
    if (!(row&1)) drect(0,y-1,DWIDTH-1,y+12,C_RGB(28,60,30));
    dtext(9,y,COL_TEXT,label);
    dtext_opt(DWIDTH-9,y,COL_HDR_EDIT,C_NONE,DTEXT_RIGHT,DTEXT_TOP,value,-1);
}

static void render_stats(void)
{
    char a[24],b[24],s[64];
    dclear(COL_BG);
    const char *status=!compile_ok ? "COMPILE ERROR" : result.stopped ? "STOPPED" :
                       !run_ok ? "RUNTIME ERROR" : "FINISHED";
    if (compile_ok && run_ok && !result.stopped && result.has_exit_code) {
        snprintf(s,sizeof s,"EXIT %d",result.exit_code);
        status=s;
    }
    drect(0,0,DWIDTH-1,HEADER_H-1,!compile_ok || !run_ok ? COL_HDR_ERR : COL_HDR_EDIT);
    dtext(8,5,C_WHITE,"RUN STATS");
    dtext_opt(DWIDTH-8,5,COL_KEY_FN,C_NONE,DTEXT_RIGHT,DTEXT_TOP,status,-1);
    stat_row(0,"Compile",elapsed_text(a,compile_ms));
    snprintf(s,sizeof s,"%d B",blen);
    stat_row(1,"Source",s);
    if (compile_ok) {
        stat_row(2,"Run",elapsed_text(a,run_ms));
        stat_row(3,"Debug pause",!result.plat.debug ? "-" : elapsed_text(a,pause_ms));
        stat_row(4,"VM steps",decimal_count(a,result.steps));
        snprintf(s,sizeof s,"%s / %s",decimal_count(a,result.calls),decimal_count(b,result.native_calls));
        stat_row(5,"Calls C / lib",s);
        snprintf(s,sizeof s,"%d ops / %u B",program.ninstr,(unsigned)(program.ninstr*sizeof(McInstr)));
        stat_row(6,"Bytecode",s);
        snprintf(s,sizeof s,"%d / %d B",program.data_size,MC_DATA_MAX);
        stat_row(7,"Static data",s);
        snprintf(s,sizeof s,"%lu KiB / %lu B / %d B",
                 (unsigned long)(result.capacity/1024),(unsigned long)result.pool_peak,result.free_end);
        stat_row(8,"Pool / peak / free",s);
        snprintf(s,sizeof s,"%lu / %lu B",(unsigned long)result.heap_peak,(unsigned long)result.heap_used);
        stat_row(9,"Heap peak / end",s);
        snprintf(s,sizeof s,"%d / %d",result.frames_peak,MC_MAX_FRAMES);
        stat_row(10,"Call depth",s);
        snprintf(s,sizeof s,"%d B / %d",result.stack_peak,result.values_peak);
        stat_row(11,"Stack / values peak",s);
        snprintf(s,sizeof s,"%d B%s",result.out_len,result.truncated ? " (truncated)" : "");
        stat_row(12,"Output",s);
    } else {
        snprintf(s,sizeof s,"%d",program.error_line);
        stat_row(2,"Error line",s);
        stat_row(3,"Run","Not started");
    }
    draw_footer(STATS_KEYS);
}

static void render_result(void)
{
    if (show_stats) { render_stats(); return; }
    dclear(COL_BG);

    const char *title;
    color_t hdr;
    if (!compile_ok) {
        title = "COMPILE ERROR";
        hdr = COL_HDR_ERR;
    }
    else if (!run_ok) {
        title = "RUNTIME ERROR";
        hdr = COL_HDR_ERR;
    }
    else {
        title = "OUTPUT";
        hdr = COL_HDR_OK;
    }

    if (result.stopped) title = "STOPPED";
    prepare_result_text();
    layout_text(DWIDTH - 28);
    clamp_result_scroll();

    drect(0, 0, DWIDTH - 1, HEADER_H - 1, hdr);
    drect(0, HEADER_H - 1, DWIDTH - 1, HEADER_H - 1, COL_ACCENT);
    dtext(8, 5, C_WHITE, title);
    char info[64],ticks[24],count[21];
    if (!compile_ok)
        snprintf(info, sizeof info, "LINE %d", program.error_line);
    else if (!run_ok)
        snprintf(info, sizeof info, "LINE %d", result.error_line);
    else
        snprintf(info,sizeof info,"%s  %s STEPS",elapsed_text(ticks,run_ms),
                 decimal_count(count,result.steps));
    dtext_opt(DWIDTH - 8, 5, C_WHITE, C_NONE, DTEXT_RIGHT, DTEXT_TOP, info, -1);

    for (int r = 0; r < VISIBLE_LINES; r++) {
        int idx = result_scroll + r;
        if (idx >= vrow_count)
            break;
        console_row(vrow_off[idx],vrow_off[idx]+vrow_len[idx],DWIDTH-28,EDIT_Y+r*LINE_H,NULL);
    }

    draw_scrollbar(EDIT_Y, VISIBLE_LINES * LINE_H - 3,
                   result_scroll, VISIBLE_LINES, vrow_count);
    draw_footer(RESULT_KEYS);
}


/* ---- F6 symbol palette ------------------------------------------------ */

#define SYM_COLS 5
static const char SYM_CHARS[] = {
    ';', ',', '(', ')', '?',
    '&', '|', '%', '#', '!',
    '_', '\\', '\'', '~', 0,
    '<', '>', '^', ':', 0
};
#define SYM_COUNT ((int)sizeof SYM_CHARS)
#define SYM_ROWS ((SYM_COUNT + SYM_COLS - 1) / SYM_COLS)

static void draw_sym_grid(int left, int top)
{
    enum { CELL_W = 26, CELL_H = 20, GAP = 1, PAD = 3 };
    const int width = SYM_COLS * (CELL_W + GAP) - GAP + 2 * PAD;
    const int height = SYM_ROWS * (CELL_H + GAP) - GAP + 2 * PAD;
    drect(left, top, left+width-1, top+height-1, COL_BORDER);
    for (int i = 0; i < SYM_COUNT; i++) {
        if (!SYM_CHARS[i]) continue;
        int x = left + PAD + i % SYM_COLS * (CELL_W + GAP);
        int y = top + PAD + i / SYM_COLS * (CELL_H + GAP);
        int active = i == sym_sel;
        char label[2] = {SYM_CHARS[i], 0};
        int w = 0, h = 0;
        dsize(label, NULL, &w, &h);
        drect(x, y, x+CELL_W-1, y+CELL_H-1, active ? COL_KEY_FN : COL_PANEL);
        dtext(x+(CELL_W-w)/2, y+(CELL_H-h)/2, active ? C_BLACK : C_WHITE, label);
    }
}

static void render_sym(void)
{
    render_editor();
    draw_sym_grid(EDIT_X, code_top());
}

/* ---- File manager view ------------------------------------------------ */

static void render_files(void)
{
    dclear(COL_BG);
    drect(0, 0, DWIDTH - 1, HEADER_H - 1, COL_HDR_EDIT);
    drect(0, HEADER_H - 1, DWIDTH - 1, HEADER_H - 1, COL_ACCENT);
    dtext(6, 5, COL_ACCENT, "MiniC");
    const char *title = *browse_dir ? browse_dir : "/";
    if (msg[0] && !prompt) title = msg;
    int width = 0;
    dsize(title, NULL, &width, NULL);
    struct dwindow header = dwindow_set((struct dwindow){58,0,DWIDTH-7,HEADER_H});
    int x = DWIDTH - 8 - width;
    dtext(x < 58 ? x : 58, 5, msg[0] ? COL_KEY_FN : C_WHITE, title);
    dwindow_set(header);
    if (list_limited) dtext(10, FILE_Y + FILE_VISIBLE_LINES * FILE_ROW_H,
                             COL_HDR_ERR, "Some entries omitted");

    if (file_count == 0) {
        dtext(42, 66, COL_TEXT, "EMPTY FOLDER");
        dtext(42, 88, COL_MUTED, "F2 creates a .C or .H file.");
        dtext(42, 106, COL_MUTED, "F5 goes to the parent folder.");
    }

    for (int r = 0; r < FILE_VISIBLE_LINES; r++) {
        int idx = file_top + r;
        if (idx >= file_count)
            break;
        int y = FILE_Y + r * FILE_ROW_H;
        int selected = (idx == file_sel);
        int current = !is_folder[idx] && is_current(file_list[idx]);
        color_t fg = selected ? C_WHITE : COL_TEXT;
        if (selected)
            drect(6, y - 2, DWIDTH - 7, y + FILE_ROW_H - 4, COL_SEL_STRONG);
        else if (r & 1)
            drect(6, y - 2, DWIDTH - 7, y + FILE_ROW_H - 4, COL_ROW_ALT);

        if (selected)
            dtext(10, y + 2, COL_KEY_FN, ">");
        drect_border(25, y + 1, 35, y + 13,
                     selected ? COL_SEL_STRONG : C_WHITE, 1, fg);
        dtext(27, y + 2, fg, is_folder[idx] ? "+" : has_h_ext(file_list[idx]) ? "H" : "C");

        struct dwindow old = dwindow_set((struct dwindow){
            42, y - 1, DWIDTH - 76, y + 15
        });
        dtext(42, y + 2, fg, file_list[idx]);
        dwindow_set(old);
        if (is_folder[idx]) dtext(DWIDTH - 52, y + 2, fg, "DIR");
        if (current)
            dtext_opt(DWIDTH - 14, y + 2, selected ? C_WHITE : COL_MUTED, C_NONE,
                      DTEXT_RIGHT, DTEXT_TOP, "CURRENT", -1);
    }

    draw_scrollbar(FILE_Y, FILE_VISIBLE_LINES * FILE_ROW_H - 4,
                   file_top, FILE_VISIBLE_LINES, file_count);
    static const char *const initial_keys[6]={"OPEN","NEW","RENAME","DELETE","UP","MENU"};
    draw_footer(*cur_name ? FILE_KEYS : initial_keys);

    if (prompt == PROMPT_NEW || prompt == PROMPT_RENAME) {
        int renaming = (prompt == PROMPT_RENAME);
        drect_border(18, 48, 377, 172, C_WHITE, 2, COL_ACCENT);
        drect(20, 50, 375, 71, COL_HDR_EDIT);
        dtext(30, 55, C_WHITE, renaming ? "RENAME FILE" : "NEW FILE");
        if (msg[0])
            dtext_opt(365, 55, COL_KEY_FN, C_NONE,
                      DTEXT_RIGHT, DTEXT_TOP, msg, -1);
        dtext(30, 80, COL_MUTED, "File name (8.3)");
        draw_input_state(316, 78);
        static const char *const name_keys[] = {".C/.H", "", "", "", "", "BACK"};
        draw_footer(name_keys);
        draw_status_panel(4 * (DWIDTH/6), DWIDTH/6);
        drect_border(30, 94, 365, 116, C_WHITE, 1, COL_BORDER);
        dtext(38, 99, COL_TEXT, name_buf);
        int w = 0;
        dnsize(name_buf, name_cursor, NULL, &w, NULL);
        drect(38 + w, 99, 39 + w, 109, COL_CUR);
        dtext(30, 126, COL_TEXT, renaming ? "EXE Rename      EXIT Cancel"
                                          : "EXE Create      EXIT Cancel");
        dtext(30, 142, COL_MUTED, "F1 .C/.H     AC Clear     F5 A<>a");
        if (renaming) {
            char from[FILE_NAME_MAX + 8];
            snprintf(from, sizeof from, "From: %s", prompt_from);
            dtext(30, 157, COL_MUTED, from);
        }
        else {
            dtext(30, 157, COL_MUTED, "Allowed: A-Z  a-z  0-9  _  -  .");
        }
    }
    else if (prompt == PROMPT_DELETE) {
        drect_border(18, 48, 377, 172, C_WHITE, 2, COL_ACCENT);
        drect(20, 50, 375, 71, COL_HDR_EDIT);
        dtext(30, 55, C_WHITE, "DELETE FILE");
        if (msg[0])
            dtext_opt(365, 55, COL_KEY_FN, C_NONE,
                      DTEXT_RIGHT, DTEXT_TOP, msg, -1);
        dtext(30, 84, COL_TEXT, "Delete this file?");
        dtext(30, 104, COL_MUTED, prompt_from);
        dtext(30, 132, COL_TEXT, "EXE Delete      EXIT Cancel");
        dtext(30, 150, COL_MUTED, "This cannot be undone.");
    }
}

/* ---- Key input -------------------------------------------------------- */

static char alpha_letter(int key)
{
    switch (key) {
    case KEY_XOT: return 'a';
    case KEY_LOG: return 'b';
    case KEY_LN: return 'c';
    case KEY_SIN: return 'd';
    case KEY_COS: return 'e';
    case KEY_TAN: return 'f';
    case KEY_FRAC: return 'g';
    case KEY_FD: return 'h';
    case KEY_LEFTP: return 'i';
    case KEY_RIGHTP: return 'j';
    case KEY_COMMA: return 'k';
    case KEY_ARROW: return 'l';
    case KEY_7: return 'm';
    case KEY_8: return 'n';
    case KEY_9: return 'o';
    case KEY_4: return 'p';
    case KEY_5: return 'q';
    case KEY_6: return 'r';
    case KEY_MUL: return 's';
    case KEY_DIV: return 't';
    case KEY_1: return 'u';
    case KEY_2: return 'v';
    case KEY_3: return 'w';
    case KEY_ADD: return 'x';
    case KEY_SUB: return 'y';
    case KEY_0: return 'z';
    case KEY_DOT: return ' ';
    case KEY_EXP: return '"';
    default: return 0;
    }
}

static char input_letter(int key)
{
    char c = alpha_letter(key);
    return case_upper && c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
}

static char shift_symbol(int key)
{
    switch (key) {
    case KEY_MUL: return '{';
    case KEY_DIV: return '}';
    case KEY_ADD: return '[';
    case KEY_SUB: return ']';
    case KEY_DOT: return '=';
    default: return 0;
    }
}

/* Modifier keys, shared by the editor, the file-name prompt and the console.
   ALPHA switches between number and letter input, SHIFT+ALPHA toggles A-LOCK,
   and SHIFT enters the one-shot S state.  S entered from the letter state
   sits on top of it: the next key can only yield a shift symbol, and the
   letter state comes back afterwards. */

static int in_letter_state(void)
{
    return alpha_pending || alpha_lock;
}

static void input_shift_key(void)
{
    shift_pending = !shift_pending;
    shift_from_alpha = shift_pending && in_letter_state();
}

/* Returns 1 when A-LOCK was toggled. */
static int input_alpha_key(void)
{
    if (shift_pending) {
        alpha_lock = !alpha_lock;
        alpha_pending = 0;
        shift_pending = 0;
        shift_from_alpha = 0;
        return 1;
    }
    if (in_letter_state()) {
        alpha_pending = 0;
        alpha_lock = 0;
        return 0;
    }
    alpha_pending = 1;
    return 0;
}

/* Consumes the modifier state for one key.  s_over_alpha tells the caller
   that the key was pressed in an S state entered from the letter state: the
   letter state underneath is kept, and only a shift symbol may be typed. */
static int consume_modifiers(int *use_alpha, int *use_shift)
{
    int s_over_alpha = shift_pending && shift_from_alpha;
    *use_alpha = in_letter_state() && !s_over_alpha;
    *use_shift = !!shift_pending;
    if (!s_over_alpha)
        alpha_pending = 0;
    shift_pending = 0;
    shift_from_alpha = 0;
    return s_over_alpha;
}

/* ---- File manager input ----------------------------------------------- */

static void ensure_file_visible(void)
{
    if (file_sel < file_top)
        file_top = file_sel;
    if (file_sel >= file_top + FILE_VISIBLE_LINES)
        file_top = file_sel - FILE_VISIBLE_LINES + 1;
    if (file_top < 0)
        file_top = 0;
}

static void enter_files_view(void)
{
    if (!scan_dir(current_dir) && !scan_dir("")) return;
    file_sel = 0;
    file_top = 0;
    for (int i = 0; i < file_count; i++) {
        if (is_current(file_list[i])) {
            file_sel = i;
            break;
        }
    }
    ensure_file_visible();
    prompt = PROMPT_NONE;
    view = VIEW_FILES;
    msg[0] = 0;
}

static void parent_folder(void)
{
    if (!*browse_dir) return;
    char path[MC_PATH_CAP];
    strcpy(path, browse_dir);
    char *child = strrchr(path, '/');
    *child++ = 0;
    if (!scan_dir(path)) return;
    file_top = file_sel = 0;
    for (int i = 0; i < file_count; i++)
        if (is_folder[i] && ci_equal(file_list[i], child)) file_sel = i;
    ensure_file_visible();
}

static void open_selected_file(void)
{
    if (file_count <= 0 || file_sel < 0 || file_sel >= file_count) {
        set_msg("No file");
        return;
    }
    if (is_folder[file_sel]) {
        char path[MC_PATH_CAP];
        if (make_path(path, browse_dir, file_list[file_sel]) && scan_dir(path))
            file_top = file_sel = 0;
        return;
    }
    char name[FILE_NAME_MAX];
    strcpy(name, file_list[file_sel]);
    if (!open_file_by_name(name)) {
        if (!msg[0]) set_msg("Open failed");
        return;
    }
    remember_current();
    view = VIEW_EDIT;
}

static void start_new_prompt(void)
{
    default_new_name(name_buf);
    name_len = (int)strlen(name_buf);
    name_cursor = name_len - 2; /* before .C */
    prompt = PROMPT_NEW;
    msg[0] = 0;
}

/* Put the name of the selected file into prompt_from; 0 when there is none. */
static int pick_selected_file(void)
{
    if (file_count <= 0 || file_sel < 0 || file_sel >= file_count) {
        set_msg("No file");
        return 0;
    }
    if (is_folder[file_sel]) { set_msg("Select a source file"); return 0; }
    strncpy(prompt_from, file_list[file_sel], FILE_NAME_MAX - 1);
    prompt_from[FILE_NAME_MAX - 1] = 0;
    return 1;
}

/* Keep the original extension unless the user enters another one. */
static void start_rename_prompt(void)
{
    if (!pick_selected_file())
        return;

    const char *dot = strrchr(prompt_from, '.');
    int base_len = dot ? (int)(dot - prompt_from) : (int)strlen(prompt_from);
    if (base_len > NEW_NAME_MAX)
        base_len = NEW_NAME_MAX;
    memcpy(name_buf, prompt_from, (size_t)base_len);
    name_buf[base_len] = 0;
    name_cursor = name_len = base_len;
    prompt = PROMPT_RENAME;
    msg[0] = 0;
}

static void start_delete_prompt(void)
{
    if (!pick_selected_file())
        return;
    prompt = PROMPT_DELETE;
    msg[0] = 0;
}

static void confirm_new_file(void)
{
    char name[NEW_NAME_MAX + 2];
    strncpy(name, name_buf, NEW_NAME_MAX + 1);
    name[NEW_NAME_MAX + 1] = 0;
    if (!normalize_new_name(name)) {
        set_msg("Bad name");
        return;
    }
    for (int i = 0; i < file_count; i++) {
        if (ci_equal(file_list[i], name)) {
            set_msg("File exists");
            return;
        }
    }
    char path[MC_PATH_CAP];
    if (!make_path(path, browse_dir, name)) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) {
        set_msg("Create failed");
        return;
    }
    close(fd);
    clear_editor();
    dirty = 0;
    strcpy(current_dir, browse_dir);
    strcpy(cur_name, name);
    current_exists = 1;
    prompt = PROMPT_NONE;
    view = VIEW_EDIT;
    set_msg("New file");
    remember_current();
}

static void confirm_rename(void)
{
    char name[NEW_NAME_MAX + 2];
    strncpy(name, name_buf, NEW_NAME_MAX + 1);
    name[NEW_NAME_MAX + 1] = 0;
    if (!normalize_new_name(name)) {
        set_msg("Bad name");
        return;
    }
    if (strcmp(name, prompt_from) == 0) {
        prompt = PROMPT_NONE;
        set_msg("Unchanged");
        return;
    }
    for (int i = 0; i < file_count; i++) {
        if (strcmp(file_list[i], prompt_from) == 0)
            continue;   /* the file being renamed */
        if (ci_equal(file_list[i], name)) {
            set_msg("File exists");
            return;
        }
    }
    char src[MC_PATH_CAP], dst[MC_PATH_CAP];
    if (!make_path(src, browse_dir, prompt_from) || !make_path(dst, browse_dir, name)) return;
    if (!ci_equal(name, prompt_from) && !path_missing(dst)) {
        set_msg("File exists");
        return;
    }
    if (rename(src, dst) != 0) {
        set_msg("Rename failed");
        return;
    }

    if (is_current(prompt_from)) {
        strncpy(cur_name, name, FILE_NAME_MAX - 1);
        cur_name[FILE_NAME_MAX - 1] = 0;
        remember_current();
    }
    prompt = PROMPT_NONE;
    scan_files();
    file_sel = 0;
    for (int i = 0; i < file_count; i++) {
        if (ci_equal(file_list[i], name)) {
            file_sel = i;
            break;
        }
    }
    ensure_file_visible();
    set_msg("Renamed");
}

static void confirm_delete(void)
{
    char path[MC_PATH_CAP];
    if (!make_path(path, browse_dir, prompt_from)) return;
    if (unlink(path) != 0) {
        set_msg("Delete failed");
        return;
    }

    int was_current = is_current(prompt_from);
    if (was_current) { current_exists = 0; remember_current(); }
    prompt = PROMPT_NONE;
    scan_files();
    if (file_sel >= file_count)
        file_sel = file_count > 0 ? file_count - 1 : 0;
    ensure_file_visible();
    /* The editor keeps the text of a deleted current file; saving recreates it. */
    set_msg(was_current ? "Deleted - buffer kept" : "Deleted");
}

static void prompt_key(key_event_t e)
{
    int k = e.key;
    if (e.type != KEYEV_DOWN && !(e.type == KEYEV_HOLD &&
        (k == KEY_LEFT || k == KEY_RIGHT))) return;
    if (prompt != PROMPT_DELETE && k == KEY_F1) {
        char *dot = strrchr(name_buf, '.');
        int base = dot ? (int)(dot-name_buf) : name_len;
        if (base+2 > NEW_NAME_MAX) { set_msg("Name too long"); return; }
        int header = dot ? ci_equal(dot,".H") :
                     prompt == PROMPT_RENAME && has_h_ext(prompt_from);
        strcpy(name_buf+base, header ? ".C" : ".H");
        name_len = base+2;
        name_cursor = base;
        return;
    }
    if (prompt != PROMPT_DELETE && k == KEY_F5) {
        case_upper = !case_upper;
        return;
    }
    if (k == KEY_SHIFT) {
        input_shift_key();
        return;
    }
    if (k == KEY_ALPHA) {
        if (input_alpha_key())
            set_msg(alpha_lock ? "A-LOCK on" : "A-LOCK off");
        return;
    }

    int use_alpha, use_shift;
    int s_over_alpha = consume_modifiers(&use_alpha, &use_shift);

    if (k == KEY_EXE) {
        if (prompt == PROMPT_NEW)
            confirm_new_file();
        else if (prompt == PROMPT_RENAME)
            confirm_rename();
        else if (prompt == PROMPT_DELETE)
            confirm_delete();
        return;
    }
    if (k == KEY_EXIT || k == KEY_F6) {
        prompt = PROMPT_NONE;
        return;
    }
    if (prompt == PROMPT_DELETE)
        return;
    if (k == KEY_LEFT || k == KEY_RIGHT) {
        if (k == KEY_LEFT) {
            if (use_shift) name_cursor = 0;
            else if (name_cursor) name_cursor--;
        } else {
            if (use_shift) name_cursor = name_len;
            else if (name_cursor < name_len) name_cursor++;
        }
        return;
    }
    if (k == KEY_ACON) {
        name_buf[0] = 0;
        name_cursor = name_len = 0;
        return;
    }
    if (k == KEY_DEL) {
        if (name_cursor) {
            memmove(name_buf + name_cursor - 1, name_buf + name_cursor,
                    (size_t)(name_len - name_cursor + 1));
            name_cursor--;
            name_len--;
        }
        return;
    }

    char ch = use_alpha ? input_letter(k) : 0;
    if (ch && !ident_start(ch)) return;
    if (!ch && use_shift && k == KEY_0)
        ch = '_';
    if (!ch && !s_over_alpha) {
        int d = keycode_digit(k);
        if (d >= 0)
            ch = (char)('0' + d);
        else if (k == KEY_DOT)
            ch = '.';
        else if (k == KEY_SUB)
            ch = '-';
    }
    if (ch) {
        if (name_len >= NEW_NAME_MAX) {
            set_msg("Name too long");
            return;
        }
        memmove(name_buf + name_cursor + 1, name_buf + name_cursor,
                (size_t)(name_len - name_cursor + 1));
        name_buf[name_cursor++] = ch;
        name_len++;
    }
}

static void return_to_menu(void);

static void files_key(key_event_t e)
{
    if (prompt) {
        prompt_key(e);
        return;
    }
    int k = e.key;
    if (e.type != KEYEV_DOWN && e.type != KEYEV_HOLD)
        return;

    if (k == KEY_UP) {
        if (file_sel > 0)
            file_sel--;
        ensure_file_visible();
        return;
    }
    if (k == KEY_DOWN) {
        if (file_sel + 1 < file_count)
            file_sel++;
        ensure_file_visible();
        return;
    }
    if (e.type != KEYEV_DOWN)
        return;

    if (k == KEY_F5 || k == KEY_LEFT || (k == KEY_EXIT && *browse_dir)) {
        parent_folder();
        return;
    }
    if (k == KEY_EXE || k == KEY_F1 || k == KEY_RIGHT) {
        open_selected_file();
        return;
    }
    if (k == KEY_F2) {
        start_new_prompt();
        return;
    }
    if (k == KEY_F3) {
        start_rename_prompt();
        return;
    }
    if (k == KEY_F4) {
        start_delete_prompt();
        return;
    }
    if (k == KEY_F6 || k == KEY_EXIT) {
        prompt = PROMPT_NONE;
        if (*cur_name) view = VIEW_EDIT;
        else return_to_menu();
    }
}

/* Use gint's repeat timing. Only a fresh editor press starts a run. */
static int repeat_arrow;
static int arrow_holds;

static int editor_arrow(int k, int down, int shift)
{
    if (down) {
        repeat_arrow = 0;
        arrow_holds = 0;
        if (k != KEY_LEFT && k != KEY_RIGHT && k != KEY_UP && k != KEY_DOWN)
            return 0;
        if (shift && (k == KEY_LEFT || k == KEY_RIGHT)) {
            cursor = k == KEY_LEFT ? line_start_of(cursor) : line_end_of(cursor);
            pref_col = -1;
            return 1;
        }
        if (shift) { /* SHIFT + Up/Down: one page per press */
            int dir = k == KEY_UP ? -1 : 1;
            int page=code_rows();
            for (int i = 0; i < page; i++)
                move_vertical(dir);
            top_line += dir * page;
            int last_top = line_number_of(blen) + 1 - page;
            if (top_line > last_top) top_line = last_top;
            if (top_line < 0) top_line = 0;
            ensure_visible();
            return 1;
        }
        repeat_arrow = k;
    }
    else {
        if (!repeat_arrow || k != repeat_arrow || !keydown(k)) return 0;
        if (arrow_holds < 5) arrow_holds++;
    }
    if (k == KEY_UP || k == KEY_DOWN)
        move_vertical(k == KEY_UP ? -1 : 1);
    else {
        int steps = (clip_anchor < 0 && arrow_holds >= 5) ? 2 : 1;
        while (steps-- > 0) move_horizontal(k == KEY_LEFT ? -1 : 1);
    }
    return 1;
}

/* Re-selecting this add-in can resume the same process. Keep the editor
   loop alive and do not pass the triggering EXIT press across the switch. */
static void return_to_menu(void)
{
    exit_armed = repeat_arrow = arrow_holds = 0;
    shift_pending = shift_from_alpha = alpha_pending = 0;
    msg[0] = 0;
    do {
        clearevents();
        if (!keydown(KEY_EXIT)) break;
        sleep_ms(5);
    } while (1);
    gint_osmenu();
    clearevents();
}

static int format_word(int a,int end,const char *word)
{
    int n=strlen(word);
    return end-a>=n && !memcmp(buf+a,word,n) &&
        (a+n==end || (!ident_start(buf[a+n]) && !digit_char(buf[a+n])));
}

/* Stage the whole edit in idle VM memory. Keep physical line numbers stable
   for breakpoints, diagnostics and __LINE__. Never join existing tokens. */
static void format_source(void)
{
    char *out=(char *)result.mem;
    int used=0, next_cursor=cursor, depth=0, parens=0, state=CODE, continued=0;
    for (int start=0;start<blen;) {
        int end=line_end_of(start), first=start;
        while (first<end && (buf[first]==' ' || buf[first]=='\t')) first++;
        int splice=end>start && buf[end-1]=='\\';
        int directive=continued || (state==CODE && first<end && buf[first]=='#');
        int keep=directive || splice || state==BLOCK;
        continued=splice;
        int level=depth+(parens>0 && buf[first]!=')');
        if (level && (buf[first]=='}' || format_word(first,end,"case") ||
                      format_word(first,end,"default"))) level--;
        int pad=keep ? first-start : first==end ? 0 : level*indent_width();
        if (pad>EDIT_MAX-used) goto full;
        if (keep) memcpy(out+used,buf+start,pad);
        else memset(out+used,' ',pad);
        if (cursor>=start && cursor<=first)
            next_cursor=used+(cursor==first ? pad : cursor-start<pad ? cursor-start : pad);
        used+=pad;
        int space=0;
        for (int i=first;i<end;) {
            int a=i;
            int kind=scan_piece(&i,end,&state,0);
            char c=buf[a];
            int blank=c==' ' || c=='\t';
            int syntax=kind==PLAIN && !directive && !splice;
            int control=syntax && (format_word(a,i,"if") || format_word(a,i,"for") ||
                format_word(a,i,"while") || format_word(a,i,"switch"));
            int assign=syntax && c=='=' && buf[i]!='=' &&
                (a==first || !strchr("=!<>+-*/%&|^",buf[a-1]));
            int add=format_spaces && !keep && !blank && a>first && buf[a-1]!=' ' && buf[a-1]!='\t' &&
                ((space==1 && !strchr(");,}",c)) || (space==2 && c=='(') ||
                 assign || (syntax && c=='{' && buf[a-1]!= '{') ||
                 (syntax && c=='}' && buf[a-1]!='{') || (buf[a-1]=='}' && ident_start(c)));
            if (add+i-a>EDIT_MAX-used) goto full;
            if (add) out[used++]=' ';
            if (cursor>=a && cursor<i) next_cursor=used+cursor-a;
            memcpy(out+used,buf+a,i-a);
            used+=i-a;
            space=0;
            if (syntax) {
                if (c=='{') depth++;
                if (c=='}' && depth) depth--;
                if (c=='(') parens++;
                if (c==')' && parens) parens--;
                if (control) space=2;
                if (assign || c==',' || c==';' || c=='{') space=1;
            }
        }
        if (state!=BLOCK) state=CODE;
        if (cursor==end) next_cursor=used;
        if (end<blen) {
            if (used==EDIT_MAX) goto full;
            out[used++]='\n';
        }
        start=end+1;
    }
    if (used==blen && !memcmp(buf,out,used)) { set_msg("No change"); return; }
    if (cursor==blen) next_cursor=used;
    record_edit(0,blen,out,used);
    memcpy(buf,out,used);
    buf[used]=0;
    blen=used;
    cursor=next_cursor;
    pref_col=-1;
    dirty=1;
    ensure_visible();
    set_msg("Formatted");
    return;
full:
    set_msg("Buffer full");
}

static void search_menu(void);

static void editor_key(key_event_t e)
{
    int k = e.key;
    int down = (e.type == KEYEV_DOWN);
    if (!down) {
        if (e.type == KEYEV_HOLD) editor_arrow(k, 0, 0);
        return;
    }

    if (k == KEY_SHIFT || k == KEY_ALPHA) repeat_arrow = 0;
    if (k == KEY_SHIFT) {
        input_shift_key();
        exit_armed = 0;
        return;
    }
    if (k == KEY_ALPHA) {
        if (input_alpha_key())
            set_msg(alpha_lock ? "A-LOCK on" : "A-LOCK off");
        exit_armed = 0;
        return;
    }

    int previous_shift=shift_pending;
    if (shift_pending == SHIFT_BREAK && editor_arrow(k, 1, 0)) {
        exit_armed = 0;
        return;
    }
    int use_alpha, use_shift;
    int s_over_alpha = consume_modifiers(&use_alpha, &use_shift);

    if (k != KEY_EXIT) exit_armed = 0;
    if (editor_arrow(k, 1, use_shift)) return;
    if (use_shift && k == KEY_MENU) { setup_editor(); return; }
    if (clipboard_key(k, use_shift)) return;

    /* Softkeys */
    if (use_shift && k==KEY_F3) { format_source(); return; }
    if (use_shift && k==KEY_F4) { search_menu(); return; }
    if (use_shift && (k==KEY_F5 || k==KEY_F6)) {
        history_step(k==KEY_F6);
        shift_pending=previous_shift;
        shift_from_alpha=s_over_alpha;
        ensure_visible();
        return;
    }
    if (k == KEY_F1) {
        if (has_h_ext(cur_name)) set_msg("Run the .C file");
        else { debug_start=use_shift; run_program(); }
        return;
    }
    if (k == KEY_F2) {
        if (!use_shift) save_file();
        else if (has_h_ext(cur_name)) set_msg("Break in .C");
        else {
            toggle_break(line_number_of(cursor)+1);
            shift_pending = SHIFT_BREAK;
            shift_from_alpha = s_over_alpha;
        }
        return;
    }
    if (k == KEY_F3) {
        if (dirty) {
            set_msg("Unsaved!");
            return;
        }
        enter_files_view();
        return;
    }
    if (k == KEY_F4) {
        template_menu();
        return;
    }
    if (k == KEY_F5) {
        case_upper = !case_upper;
        return;
    }
    if (k == KEY_F6) {
        sym_sel = 0; view = VIEW_SYM;
        return;
    }
    if (k == KEY_EXIT) {
        if (!dirty || exit_armed) {
            return_to_menu();
            return;
        }
        exit_armed = 1;
        set_msg("Unsaved! EXIT again: MENU");
        return;
    }

    /* Text input (ALPHA / SHIFT are handled manually as sticky modifiers) */
    if (use_alpha) {
        char ch = input_letter(k);
        if (ch) {
            insert_char(ch);
            return;
        }
    }

    if (use_shift && !use_alpha) {
        char sym = shift_symbol(k);
        if (sym) {
            insert_char(sym);
            return;
        }
    }

    /* S state on top of the letter state: a key without a shift symbol
       types nothing, and the letter state is back. */
    if (s_over_alpha) {
        if (k == KEY_DEL)
            backspace();
        return;
    }

    int d = keycode_digit(k);
    if (d >= 0) {
        insert_char((char)('0' + d));
        return;
    }

    switch (k) {
    case KEY_ADD: insert_char('+'); return;
    case KEY_SUB: insert_char('-'); return;
    case KEY_MUL: insert_char('*'); return;
    case KEY_DIV: insert_char('/'); return;
    case KEY_DOT: insert_char('.'); return;
    case KEY_COMMA: insert_char(','); return;
    case KEY_LEFTP: insert_char('('); return;
    case KEY_RIGHTP: insert_char(')'); return;
    case KEY_NEG: insert_char('-'); return;
    case KEY_EXE: insert_char('\n'); return;
    case KEY_DEL: backspace(); return;
    default: break;
    }
}

static void result_key(key_event_t e)
{
    if (e.type==KEYEV_DOWN && (e.key==KEY_F3 || (show_stats && e.key==KEY_EXIT))) {
        show_stats=!show_stats;
        return;
    }
    if (show_stats && (e.key==KEY_UP || e.key==KEY_DOWN)) return;
    int k = e.key;
    if (e.type != KEYEV_DOWN && e.type != KEYEV_HOLD)
        return;

    if (k == KEY_UP) {
        if (result_scroll > 0)
            result_scroll--;
        return;
    }
    if (k == KEY_DOWN) {
        result_scroll++;
        return;
    }
    if (e.type != KEYEV_DOWN)
        return;

    if (k == KEY_F1 || k == KEY_EXE || k == KEY_EXIT) {
        view = VIEW_EDIT;
        if (error_row >= 0) set_msg("Error here");
        return;
    }
    if (k == KEY_F2) {
        run_program();
        return;
    }
}

static void sym_key(key_event_t e)
{
    int k = e.key;
    if (e.type != KEYEV_DOWN && e.type != KEYEV_HOLD)
        return;

    if (k == KEY_UP) {
        if (sym_sel >= SYM_COLS)
            sym_sel -= SYM_COLS;
        return;
    }
    if (k == KEY_DOWN) {
        if (sym_sel + SYM_COLS < SYM_COUNT && SYM_CHARS[sym_sel + SYM_COLS])
            sym_sel += SYM_COLS;
        return;
    }
    if (k == KEY_LEFT) {
        if (sym_sel > 0 && (sym_sel % SYM_COLS) != 0)
            sym_sel--;
        return;
    }
    if (k == KEY_RIGHT) {
        if (sym_sel + 1 < SYM_COUNT && SYM_CHARS[sym_sel + 1] && (sym_sel % SYM_COLS) != SYM_COLS - 1)
            sym_sel++;
        return;
    }
    if (e.type != KEYEV_DOWN)
        return;

    if (k == KEY_EXE || k == KEY_F1) {
        insert_char(SYM_CHARS[sym_sel]);
        view = VIEW_EDIT;
        return;
    }
    if (k == KEY_F6 || k == KEY_EXIT) {
        view = VIEW_EDIT;
        return;
    }
}




/* Literal single-line search, with wraparound in either direction. */
enum { FIND_MAX=96 };
static char fields[2][FIND_MAX+1];

static int find_at(int from,int reverse)
{
    int n=strlen(fields[0]);
    if (!n || n>blen) return -1;
    int last=blen-n;
    int p=from<0 ? last : from>last ? (reverse?last:0) : from;
    for (int i=0;i<=last;i++) {
        if (!memcmp(buf+p,fields[0],n)) return p;
        p+=reverse?-1:1;
        if (p<0) p=last;
        if (p>last) p=0;
    }
    return -1;
}

/* Replacements never contain newlines. Preserve breakpoints by line. */
static int replace_matches(int hit,int all)
{
    int n=strlen(fields[0]), m=strlen(fields[1]);
    if (!n || (!all && hit<0)) return 0;
    char *out=(char *)result.mem;
    int pos=0,used=0,count=0,after=0;
    while (pos<blen) {
        int match=(all || pos==hit) && pos+n<=blen && !memcmp(buf+pos,fields[0],n);
        int len=match?m:1;
        if (len>EDIT_MAX-used) return -1;
        memcpy(out+used,match?fields[1]:buf+pos,len);
        used+=len;
        pos+=match?n:1;
        if (match) {
            if (!count) after=used;
            count++;
        }
    }
    if (!count) return 0;
    if (used!=blen || memcmp(out,buf,used)) {
        record_edit(0,blen,out,used);
        memcpy(buf,out,used);
        buf[used]=0;
        blen=used;
        dirty=1;
        error_row=-1;
    }
    cursor=after;
    pref_col=-1;
    return count;
}

static void draw_search_fields(int active, const int at[2])
{
    dclear(C_WHITE);
    drect(0,0,DWIDTH-1,HEADER_H-1,COL_HDR_EDIT);
    dtext(8,4,C_WHITE,"FIND / REPLACE");
    draw_input_state(DWIDTH-42,4);
    for (int i=0;i<2;i++) {
        int y=30+i*36,w=0;
        dtext(8,y+5,COL_TEXT,i?"Replace":"Find");
        drect(87,y,DWIDTH-9,y+22,i==active?COL_SEL_BG:0xef7e);
        dnsize(fields[i],at[i],NULL,&w,NULL);
        int x=94-(w>DWIDTH-116?w-DWIDTH+116:0);
        struct dwindow old=dwindow_set((struct dwindow){90,y,DWIDTH-11,y+23});
        dtext(x,y+5,i==active?C_WHITE:COL_TEXT,fields[i]);
        if (i==active) drect(x+w,y+3,x+w+1,y+19,COL_KEY_FN);
        dwindow_set(old);
    }
}

static char search_symbol(int active, const int at[2])
{
    static const char *const actions[]={"OK",NULL,NULL,NULL,NULL,"CANCEL"};
    sym_sel=0;
    for (;;) {
        draw_search_fields(active,at);
        draw_sym_grid(87,98);
        draw_footer(actions);
        dupdate();
        key_event_t e=getkey_opt(GETKEY_REP_ARROWS,NULL);
        if (e.type==KEYEV_DOWN) {
            if (e.key==KEY_EXE || e.key==KEY_F1) return SYM_CHARS[sym_sel];
            if (e.key==KEY_EXIT || e.key==KEY_F6) return 0;
        }
        if (e.key==KEY_UP || e.key==KEY_DOWN || e.key==KEY_LEFT || e.key==KEY_RIGHT)
            sym_key(e);
    }
}

static void search_menu(void)
{
    static const char *const keys[]={"NEXT","PREV","REPL","ALL","A<>a","SYM"};
    int active=0, hit=-1, at[2]={strlen(fields[0]),strlen(fields[1])};
    int lock=alpha_lock, upper=case_upper, pending=alpha_pending;
    char status[48]="Up/Down: field    EXIT: editor";
    alpha_pending=0;
    for (;;) {
        draw_search_fields(active,at);
        dtext(8,101,COL_HDR_HELP,status);
        if (hit>=0) {
            int start=line_start_of(hit), end=line_end_of(hit), w=0, span=0;
            dnsize(buf+start,hit-start,NULL,&w,NULL);
            dnsize(buf+hit,strlen(fields[0]),NULL,&span,NULL);
            int x=w>90?98-w:8;
            drect(x+w,127,x+w+span,146,COL_KEY_FN);
            dtext_opt(x,131,COL_TEXT,C_NONE,DTEXT_LEFT,DTEXT_TOP,buf+start,end-start);
        }
        dtext(8,165,COL_MUTED,case_upper?"ABC   Case-sensitive":"abc   Case-sensitive");
        draw_footer(keys); dupdate();
        key_event_t e=getkey_opt(GETKEY_REP_ARROWS,NULL);
        int k=e.key;
        if (e.type!=KEYEV_DOWN && !(e.type==KEYEV_HOLD && (k==KEY_LEFT || k==KEY_RIGHT))) continue;
        if (k==KEY_EXIT) break;
        if (k==KEY_SHIFT) { input_shift_key(); continue; }
        if (k==KEY_ALPHA) { input_alpha_key(); continue; }
        int alpha,shift;
        consume_modifiers(&alpha,&shift);
        if (k==KEY_UP || k==KEY_DOWN) { active^=1; continue; }
        if (k==KEY_F5) { case_upper=!case_upper; continue; }
        if (k==KEY_F1 || k==KEY_EXE || k==KEY_F2 || k==KEY_F3 || k==KEY_F4) {
            if (!fields[0][0]) { strcpy(status,"Enter search text"); continue; }
            int rev=k==KEY_F2;
            if (k==KEY_F3 || k==KEY_F4) {
                if (hit<0 && k==KEY_F3) hit=find_at(cursor,0);
                int count=replace_matches(hit,k==KEY_F4);
                if (count<0) { strcpy(status,"Buffer full"); continue; }
                if (!count) { strcpy(status,"Not found"); continue; }
                snprintf(status,sizeof status,"Replaced: %d",count);
                hit=k==KEY_F4?-1:find_at(cursor,0);
            } else {
                hit=find_at(hit<0?cursor:hit+(rev?-1:1),rev);
                if (hit<0) strcpy(status,"Not found");
                else snprintf(status,sizeof status,"Line %d   Col %d",line_number_of(hit)+1,hit-line_start_of(hit)+1);
            }
            if (hit>=0) cursor=hit;
            pref_col=-1;
            ensure_visible();
            continue;
        }
        char *s=fields[active];
        int *p=&at[active], len=strlen(s);
        if (k==KEY_LEFT) { if (*p) (*p)--; continue; }
        if (k==KEY_RIGHT) { if (*p<len) (*p)++; continue; }
        if (k==KEY_ACON) { *p=0; *s=0; }
        else if (k==KEY_DEL) {
            if (!*p) continue;
            memmove(s+*p-1,s+*p,len-*p+1); (*p)--;
        } else {
            char ch=0;
            if (k==KEY_F6) ch=search_symbol(active,at);
            else if (shift) ch=shift_symbol(k);
            else if (alpha) ch=input_letter(k);
            else {
                int d=keycode_digit(k);
                if (d>=0) ch='0'+d;
                else switch(k) {
                case KEY_ADD:ch='+';break; case KEY_SUB:case KEY_NEG:ch='-';break;
                case KEY_MUL:ch='*';break; case KEY_DIV:ch='/';break;
                case KEY_LEFTP:ch='(';break; case KEY_RIGHTP:ch=')';break;
                case KEY_DOT:ch='.';break; case KEY_COMMA:ch=',';break;
                }
            }
            if (!ch || len==FIND_MAX) continue;
            memmove(s+*p+1,s+*p,len-*p+1); s[(*p)++]=ch;
        }
        if (!active) hit=-1;
        status[0]=0;
    }
    alpha_pending=pending; alpha_lock=lock; case_upper=upper;
    shift_pending=shift_from_alpha=0;
}

/* ---- Console input (scanf) -------------------------------------------- */

static const char *const CONSOLE_KEYS[6] = { "OK", "", "", "", "", "EOF" };

/* Console view used while scanf() waits: the output collected so far with the
   characters typed so far appended to it, and a cursor right behind them. */
static void render_console(const char *text, int len)
{
    dclear(COL_BG);

    drect(0, 0, DWIDTH - 1, HEADER_H - 1, COL_HDR_OK);
    drect(0, HEADER_H - 1, DWIDTH - 1, HEADER_H - 1, COL_ACCENT);
    dtext(8, 5, C_WHITE, "OUTPUT");
    draw_input_state(DWIDTH - 40, 5);

    const int maxw = DWIDTH - 28;
    const int rows = VISIBLE_LINES;
    const int cap = (int)sizeof(view_text) - 1;

    /* Output so far followed by the characters typed so far.  The calculator's
       snprintf() mis-handles "%.*s", so the text is assembled by hand. */
    int n = result.out_len;
    if (n < 0)
        n = 0;
    if (n > cap)
        n = cap;
    memcpy(view_text, result.output, (size_t)n);

    int typed = len;
    if (typed > cap - n)
        typed = cap - n;
    memcpy(view_text + n, text, (size_t)typed);
    n += typed;
    view_text[n] = 0;

    layout_text(maxw);

    /* The cursor sits behind the last character; it moves to a fresh row when
       the text ends with a newline or exactly fills the row. */
    int cur_row = vrow_count;
    int cw = 0;
    if (n > 0 && view_text[n - 1] != '\n') {
        cur_row = vrow_count - 1;
        console_row(vrow_off[cur_row],vrow_off[cur_row]+vrow_len[cur_row],maxw,-1,&cw);
        if (cw >= maxw) {
            cur_row = vrow_count;
            cw = 0;
        }
    }

    int total = (cur_row + 1 > vrow_count) ? cur_row + 1 : vrow_count;
    int top = total - rows;
    if (top < 0)
        top = 0;

    for (int r = 0; r < rows; r++) {
        int idx = top + r;
        if (idx >= vrow_count)
            break;
        console_row(vrow_off[idx],vrow_off[idx]+vrow_len[idx],maxw,EDIT_Y+r*LINE_H,NULL);
    }
    draw_scrollbar(EDIT_Y, rows * LINE_H - 3, top, rows, total);

    if (cur_row >= top && cur_row < top + rows) {
        int x = 12 + cw;
        int y = EDIT_Y + (cur_row - top) * LINE_H;
        drect(x, y, x + 1, y + 10, COL_CUR);
    }

    draw_footer(CONSOLE_KEYS);
}

/* Echo what the user typed into the program output, like a real console. */
static void console_echo(char ch)
{
    if (result.out_len >= MC_OUTPUT_MAX - 1) {
        result.truncated = 1;
        return;
    }
    result.output[result.out_len++] = ch;
    result.output[result.out_len] = 0;
}

/* Called by the VM when scanf() needs more input.  Returns the number of
   bytes stored, or -1 when the user ends the input with EXIT / F6. */
static int ui_read_line(char *buf, int size, void *ctx)
{
    (void)ctx;
    static char line[MC_INPUT_MAX];
    int len = 0;
    line[0] = 0;
    console_used = 1;

    int maxlen = size - 1;
    if (maxlen > MC_INPUT_MAX - 1)
        maxlen = MC_INPUT_MAX - 1;
    if (maxlen < 0)
        maxlen = 0;

    alpha_pending = 0;
    shift_pending = 0;
    shift_from_alpha = 0;

    for (;;) {
        if (stop_requested || keydown(KEY_ACON)) {
            stop_requested = 1;
            return -1;
        }
        render_console(line, len);
        dupdate();

        key_event_t e = getkey_opt(GETKEY_DEFAULT & ~GETKEY_FEATURES
                                                & ~GETKEY_MOD_ALPHA & ~GETKEY_MOD_SHIFT,
                                   NULL);
        if (e.type != KEYEV_DOWN)
            continue;
        int k = e.key;
        if (k == KEY_ACON) { stop_requested = 1; return -1; }

        if (k == KEY_SHIFT) {
            input_shift_key();
            continue;
        }
        if (k == KEY_ALPHA) {
            input_alpha_key();
            continue;
        }

        int use_alpha, use_shift;
        int s_over_alpha = consume_modifiers(&use_alpha, &use_shift);

        if (k == KEY_EXE || k == KEY_F1) {
            for (int i = 0; i < len; i++)
                console_echo(line[i]);
            console_echo('\n');
            memcpy(buf, line, (size_t)len);
            buf[len] = 0;
            return len;
        }
        if (k == KEY_EXIT || k == KEY_F6) {
            alpha_lock = 0;
            return -1;
        }
        if (k == KEY_DEL) {
            if (len > 0)
                line[--len] = 0;
            continue;
        }

        char ch = 0;
        if (use_alpha) {
            ch = input_letter(k);
        }
        if (!ch && use_shift && !use_alpha)
            ch = shift_symbol(k);
        if (!ch && !s_over_alpha) {
            int d = keycode_digit(k);
            if (d >= 0) {
                ch = (char)('0' + d);
            }
            else {
                switch (k) {
                case KEY_ADD:    ch = '+'; break;
                case KEY_SUB:    ch = '-'; break;
                case KEY_MUL:    ch = '*'; break;
                case KEY_DIV:    ch = '/'; break;
                case KEY_DOT:    ch = '.'; break;
                case KEY_COMMA:  ch = ','; break;
                case KEY_LEFTP:  ch = '('; break;
                case KEY_RIGHTP: ch = ')'; break;
                case KEY_NEG:    ch = '-'; break;
                default: break;
                }
            }
        }
        if (ch && len < maxlen) {
            line[len++] = ch;
            line[len] = 0;
        }
    }
}

/* ---- Entry point ------------------------------------------------------ */

static int restore_last_file(void)
{
    if (!*last_path || !valid_last_path(last_path)) return 0;
    char path[MC_PATH_CAP];
    strcpy(path,last_path);
    char *slash=strrchr(path,'/'), *name=slash+1;
    *slash=0;
    strcpy(browse_dir,path);
    return open_file_by_name(name);
}

static void startup_view(void)
{
    if (restore_last_file()) { view=VIEW_EDIT; return; }
    current_exists=0;
    cur_name[0]=current_dir[0]=browse_dir[0]=0;
    view=VIEW_FILES;
    enter_files_view();
}

int main(void)
{
    load_settings();
    startup_view();
    for (;;) {
        if (view == VIEW_EDIT) {
            ensure_visible();
            render_editor();
        }
        else if (view == VIEW_RESULT) {
            render_result();
        }
        else if (view == VIEW_FILES) {
            render_files();
        }
        else {
            render_sym();
        }
        dupdate();

        int options = GETKEY_DEFAULT & ~GETKEY_FEATURES & ~GETKEY_MOD_ALPHA
                                     & ~GETKEY_MOD_SHIFT;
        if (view == VIEW_EDIT) {
            if (shift_pending) options = 0; /* receive MENU directly */
            else options |= GETKEY_REP_ARROWS;
        }
        key_event_t e = getkey_opt(options, NULL);
        if (e.type != KEYEV_DOWN && e.type != KEYEV_HOLD)
            continue;
        if (e.type == KEYEV_DOWN)
            msg[0] = 0;

        if (view == VIEW_EDIT)
            editor_key(e);
        else if (view == VIEW_RESULT)
            result_key(e);
        else if (view == VIEW_FILES)
            files_key(e);
        else
            sym_key(e);

        if (view == VIEW_RESULT || view == VIEW_SYM ||
            (view == VIEW_FILES && !prompt)) {
            alpha_pending = 0;
            shift_pending = 0;
            shift_from_alpha = 0;
        }
    }
}
