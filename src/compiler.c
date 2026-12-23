/* MiniC compiler: recursive-descent parser with direct bytecode generation. */
#include "minic.h"

#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <stdlib.h>

/* ---- Compiler limits ------------------------------------------------- */

#define MAX_TYPES    512
#define MAX_SYMS     512
#define MAX_FUNCS    MC_TARGETS
#define MAX_STRUCTS  32
#define MAX_FIELDS   160
#define MAX_LABELS   128
#define MAX_SCOPES   32
#define MAX_CTX      24
#define MAX_CASES    32
#define MAX_DIM      8
#define MAX_BREAK    32
#define MAX_CONT     16
#define MAX_CALLPATCH 512
#define MC_MAX_NAME  32

/* ---- Tokens ---------------------------------------------------------- */

enum { TK_EOF = 0, TK_IDENT, TK_NUM, TK_FNUM, TK_STR, TK_CHAR, TK_OP };

enum {
    T_EOF = 0,
    T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PERCENT,
    T_ASSIGN, T_EQ, T_NE, T_LT, T_LE, T_GT, T_GE,
    T_ANDAND, T_OROR, T_NOT, T_AMP,
    T_PIPE, T_CARET, T_TILDE, T_SHL, T_SHR,
    T_LPAREN, T_RPAREN, T_LBRACE, T_RBRACE, T_LBRACKET, T_RBRACKET,
    T_SEMI, T_COMMA, T_DOT, T_ARROW, T_QUESTION, T_COLON, T_HASH,
    T_ELLIPSIS,
    T_INC, T_DEC,
    T_PLUSEQ, T_MINUSEQ, T_STAREQ, T_SLASHEQ, T_PERCENTEQ,
    T_UNKNOWN
};

typedef struct {
    int      kind;
    int      op;              /* TK_OP */
    int wide;
    int64_t  num;             /* TK_NUM, TK_CHAR */
    double   fnum;            /* TK_FNUM */
    int      is_unsigned;     /* TK_NUM with a u suffix */
    int      str_bytes;       /* decoded length including terminator */
    int      str_addr;        /* TK_STR: address in the static data segment */
    int      start;           /* source offset of the first character */
    char     ident[MC_MAX_NAME];
    int      line;
} Token;

typedef struct {
    int   pos;
    int   line;
    Token tok;
} LexState;

/* ---- Types, symbols and other tables --------------------------------- */

enum {
    TY_VOID = 0, TY_CHAR, TY_UCHAR, TY_INT, TY_UINT,
    TY_FLOAT, TY_DOUBLE, TY_SHORT, TY_USHORT, TY_BOOL, TY_VA, TY_I64, TY_U64, TY_PTR, TY_ARRAY, TY_STRUCT, TY_FUNCTION, TY_FORMAL
};

typedef struct {
    uint8_t  kind;
    uint8_t  complete;
    uint16_t size;
    int      elem;            /* TY_PTR / TY_ARRAY element type */
    int      count;           /* TY_ARRAY element count, -1 when unsized */
    int      sidx;            /* TY_STRUCT index */
} McType;

typedef struct {
    char name[MC_MAX_NAME];
    int  first_field;
    int  nfields;
    int  size;
    int  align;
    int  complete, is_union;
} StructDef;

typedef struct {
    char name[MC_MAX_NAME];
    int  type;
    int  offset;
} FieldDef;

enum { STORAGE_AUTO, STORAGE_STATIC, STORAGE_TYPEDEF, STORAGE_EXTERN };
enum { SYM_VAR = 0, SYM_FUNC, SYM_ALIAS, SYM_NUMBER, SYM_TAG };

typedef struct {
    char    name[MC_MAX_NAME];
    uint8_t kind;
    uint8_t is_global;
    int     type;
    int     addr;             /* global address or frame offset */
    int     func;             /* function index, or -2/-3 for unused/used pending extern */
} Sym;

typedef struct {
    uint16_t symbol, ret_type;
    uint16_t param_type[MC_MAX_ARGS];
    int16_t entry, ret_slot;
    uint16_t native;
    uint8_t nparams, defined, internal, variadic;
} FuncDef;
_Static_assert(MC_MAX_INSTR<=INT16_MAX && MAX_SYMS<=UINT16_MAX &&
               MAX_TYPES<=UINT16_MAX && MC_MAX_ARGS<=UINT8_MAX, "function table widths");

typedef struct { char name[MC_MAX_NAME]; int pc; } LabelDef;
typedef struct { char name[MC_MAX_NAME]; int pc; int line; } GotoRef;
typedef struct { int pc; int func; } CallPatch;

enum { CTX_LOOP = 0, CTX_SWITCH };

typedef struct {
    int kind;
    int cont_target;
    int cont_patches[MAX_CONT];
    int ncont;
    int break_patches[MAX_BREAK];
    int nbreak;
    int switch_lk; /* wide case_val entries hold static data offsets */
    int value_type;
    int case_val[MAX_CASES];
    int case_pc[MAX_CASES];
    int ncases;
    int default_pc;
} Ctx;

typedef struct {
    int nsyms;
    int frame_off;
} ScopeMark;

enum { HDR_STDIO = 0, HDR_STDLIB, HDR_STRING, HDR_MATH, HDR_GINT, HDR_CTYPE, HDR_BOOL, HDR_INT, HDR_DEF, HDR_LIMITS, HDR_FLOAT, HDR_ASSERT, HDR_VA, HDR_TIME, HDR_COUNT };

typedef struct {
    McProgram *p;
    const char *src;
    int   pos;
    int   line;
    Token tok;
    int   err;
    char  errmsg[MC_MAX_ERROR];
    int   errline;
    int   frame_off;          /* next free frame offset in the function */
    int   max_frame_off;      /* largest frame offset ever used in the function */
    uint16_t param_off[MC_MAX_ARGS]; /* only needed while compiling this body */
    int   cur_func;           /* function being defined, -1 at file scope */
    int const_skip; /* nesting of unevaluated constant operands */
} Compiler;

static McType     types[MAX_TYPES];
/* A qualified type shares layout with its unqualified counterpart. */
static uint16_t plain[MAX_TYPES];
static int        ntypes;
static StructDef  structs[MAX_STRUCTS];
static int        nstructs;
static FieldDef   fields[MAX_FIELDS];
static int        nfields;
#define MAX_MACROS     32
#define MAX_MPARAMS    8
#define MACRO_BODY_MAX 256
#define PP_DEPTH_MAX   16
#define PP_OUT_MAX     (MC_SOURCE_MAX * 2)

typedef struct {
    char name[MC_MAX_NAME];
    char params[MAX_MPARAMS][MC_MAX_NAME];
    int  nparams;              /* -1 for an object-like macro */
    char body[MACRO_BODY_MAX];
    int  body_len;
    int  active;               /* set while the macro is being expanded */
} Macro;

/* Preprocessing finishes before the first symbol is installed. */
static union {
    Macro definitions[MAX_MACROS];
    Sym symbols[MAX_SYMS];
} phase;
#define macros phase.definitions
#define syms phase.symbols

static int        nsyms;
static FuncDef    funcs[MAX_FUNCS];
static int        nfuncs;
static LabelDef   labels[MAX_LABELS];
static int        nlabels;
static GotoRef    gotos[MAX_LABELS];
static int        ngotos;
static CallPatch  call_patches[MAX_CALLPATCH];
static int        ncall_patches;
static Ctx        ctxs[MAX_CTX];
static int        nctxs;
static ScopeMark  scopes[MAX_SCOPES];
static int        nscopes;
static int        included[HDR_COUNT];

/* ---- Small helpers --------------------------------------------------- */

static int is_digit(char ch) { return ch >= '0' && ch <= '9'; }

static int is_ident_start(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
}

static int is_ident_char(char ch)
{
    return is_ident_start(ch) || is_digit(ch);
}

static int is_hex_digit(char ch)
{
    return is_digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

static int align_up(int v, int a)
{
    if (a < 1)
        a = 1;
    return (v + a - 1) / a * a;
}

/* ---- Diagnostics ----------------------------------------------------- */

static void fail_at(Compiler *c, int line, const char *msg)
{
    if (c->err)
        return;
    c->err = 1;
    c->errline = line;
    strncpy(c->errmsg, msg, sizeof(c->errmsg) - 1);
    c->errmsg[sizeof(c->errmsg) - 1] = 0;
}

static void fail(Compiler *c, const char *msg)
{
    fail_at(c, c->tok.line, msg);
}

/* ---- Code emission --------------------------------------------------- */

#define WATCH_MAX 128
typedef struct {
    char name[MC_MAX_NAME];
    uint16_t first, end, type, offset, symbol;
    uint8_t absolute;
} Watch;
static Watch watches[WATCH_MAX];
static int watch_count, watch_full;
static unsigned char statements[(MC_MAX_INSTR+7)/8];

int mc_statement(int pc)
{
    return pc>=0 && pc<MC_MAX_INSTR && (statements[pc/8] & (1u<<(pc%8)));
}

static void mark_statement(Compiler *c,int start,int line)
{
    if (!c->err && start<c->p->ninstr && line>0) {
        statements[start/8] |= 1u<<(start%8);
        c->p->code[start].line = (uint16_t)line;
    }
}

static int emit(Compiler *c, int op, int line)
{
    if (c->err)
        return 0;
    if (c->p->ninstr >= MC_MAX_INSTR) {
        fail_at(c, line, "program too large (too many instructions)");
        return 0;
    }
    McInstr *in = &c->p->code[c->p->ninstr];
    in->op = (uint8_t)op;
    in->b = 0;
    in->imm = 0;
    in->line = (uint16_t)(line > 65535 ? 65535 : line);
    return c->p->ninstr++;
}

static int emit_a(Compiler *c, int op, int a, int line)
{
    int pc = emit(c, op, line);
    if (!c->err && pc < MC_MAX_INSTR)
        c->p->code[pc].a = (uint16_t)a;
    return pc;
}

static int emit_ab(Compiler *c, int op, int a, int b, int line)
{
    int pc = emit(c, op, line);
    if (!c->err && pc < MC_MAX_INSTR) {
        c->p->code[pc].a = (uint16_t)a;
        c->p->code[pc].b = (uint8_t)b;
    }
    return pc;
}

static int emit_imm(Compiler *c, int op, int imm, int line)
{
    int pc = emit(c, op, line);
    if (!c->err && pc < MC_MAX_INSTR)
        c->p->code[pc].imm = imm;
    return pc;
}

static int emit_push(Compiler *c, int32_t v, int line)
{
    return emit_imm(c, OP_PUSH, v, line);
}

static int emit_push_u(Compiler *c, uint32_t v, int line)
{
    return emit_imm(c, OP_PUSH_U, (int32_t)v, line);
}

static void patch_jump(Compiler *c, int pc, int target)
{
    if (c->err || pc < 0 || pc >= c->p->ninstr)
        return;
    c->p->code[pc].a = (uint16_t)target;
}

/* ---- Static data segment --------------------------------------------- */

static int data_alloc(Compiler *c, int size, int align)
{
    int a = align_up(c->p->data_size, align);
    if (a + size > MC_DATA_MAX) {
        fail_at(c, c->tok.line, "too much static data");
        return 16;
    }
    c->p->data_size = a + size;
    return a;
}

/* ---- Lexer ----------------------------------------------------------- */

static void next_token(Compiler *c);

static LexState save_lex(Compiler *c)
{
    LexState s;
    s.pos = c->pos;
    s.line = c->line;
    s.tok = c->tok;
    return s;
}

static void restore_lex(Compiler *c, LexState s)
{
    c->pos = s.pos;
    c->line = s.line;
    c->tok = s.tok;
}

static void advance(Compiler *c)
{
    if (!c->err)
        next_token(c);
}

static int tok_is_op(Compiler *c, int op)
{
    return c->tok.kind == TK_OP && c->tok.op == op;
}

static int accept_op(Compiler *c, int op)
{
    if (tok_is_op(c, op)) {
        advance(c);
        return 1;
    }
    return 0;
}

static void expect_op(Compiler *c, int op, const char *what)
{
    if (c->err)
        return;
    if (!tok_is_op(c, op)) {
        char msg[80];
        strcpy(msg, "expected ");
        strncat(msg, what, sizeof(msg) - strlen(msg) - 1);
        fail(c, msg);
        return;
    }
    advance(c);
}

static int is_kw(Compiler *c, const char *kw)
{
    return c->tok.kind == TK_IDENT && strcmp(c->tok.ident, kw) == 0;
}

static int accept_kw(Compiler *c, const char *kw)
{
    if (is_kw(c, kw)) {
        advance(c);
        return 1;
    }
    return 0;
}

static int scan_string(Compiler *c, int line)
{
    const char *s = c->src;
    char buf[256];
    int n = 0;

    c->pos++; /* opening quote */
    for (;;) {
        char ch = s[c->pos];
        if (ch == 0 || ch == '\n') {
            fail_at(c, line, "unterminated string literal");
            return -1;
        }
        c->pos++;
        if (ch == '"')
            break;
        if (ch == '\\') {
            char e = s[c->pos];
            if (e == 0) {
                fail_at(c, line, "unterminated string literal");
                return -1;
            }
            c->pos++;
            switch (e) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case '\\': ch = '\\'; break;
            case '"': ch = '"'; break;
            case '\'': ch = '\''; break;
            case '0': ch = '\0'; break;
            default: ch = e; break;
            }
        }
        if (n >= (int)sizeof(buf) - 1) {
            fail_at(c, line, "string literal too long");
            return -1;
        }
        buf[n++] = ch;
    }

    int addr = data_alloc(c, n + 1, 1);
    if (c->err)
        return -1;
    memcpy(c->p->data + addr, buf, (size_t)n);
    c->p->data[addr + n] = 0;

    c->tok.kind = TK_STR;
    c->tok.line = line;
    c->tok.str_addr = addr;
    c->tok.str_bytes = n + 1;
    return 0;
}

static int scan_char(Compiler *c, int line)
{
    const char *s = c->src;
    int n = 0;
    int v = 0;

    c->pos++; /* opening quote */
    for (;;) {
        char ch = s[c->pos];
        if (ch == 0 || ch == '\n') {
            fail_at(c, line, "unterminated character literal");
            return -1;
        }
        c->pos++;
        if (ch == '\'')
            break;
        if (ch == '\\') {
            char e = s[c->pos];
            if (e == 0 || e == '\n') {
                fail_at(c, line, "unterminated character literal");
                return -1;
            }
            c->pos++;
            switch (e) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case '\\': ch = '\\'; break;
            case '"': ch = '"'; break;
            case '\'': ch = '\''; break;
            case '0': ch = '\0'; break;
            default: ch = e; break;
            }
        }
        if (n > 0) {
            fail_at(c, line, "character literal must contain exactly one character");
            return -1;
        }
        v = (unsigned char)ch;
        n++;
    }

    if (n == 0) {
        fail_at(c, line, "empty character literal");
        return -1;
    }

    c->tok.kind = TK_CHAR;
    c->tok.line = line;
    c->tok.num = v;
    return 0;
}

static void scan_number(Compiler *c, int line)
{
    const char *s = c->src;
    int i = c->pos;
    int is_hex = (s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X'));
    int is_float = 0;

    if (is_hex) {
        i += 2;
        while (is_hex_digit(s[i]))
            i++;
    }
    else {
        while (is_digit(s[i]))
            i++;
        if (s[i] == '.') {
            is_float = 1;
            i++;
            while (is_digit(s[i]))
                i++;
        }
        if (s[i] == 'e' || s[i] == 'E') {
            int save = i;
            i++;
            if (s[i] == '+' || s[i] == '-')
                i++;
            if (is_digit(s[i])) {
                is_float = 1;
                while (is_digit(s[i]))
                    i++;
            }
            else {
                i = save;
            }
        }
    }

    int is_uns = 0, longs = 0;
    if (is_float) {
        while (s[i] == 'f' || s[i] == 'F' || s[i] == 'l' || s[i] == 'L')
            i++;
    }
    else {
        while (s[i] == 'u' || s[i] == 'U' || s[i] == 'l' || s[i] == 'L') {
            if (s[i] == 'u' || s[i] == 'U')
                is_uns = 1;
            else longs++;
            i++;
        }
    }

    int len = i - c->pos;
    if (len <= 0 || len >= 64) {
        fail_at(c, line, "number literal too long");
        return;
    }

    char nb[64];
    memcpy(nb, s + c->pos, (size_t)len);
    nb[len] = 0;
    c->pos = i;

    if (is_float) {
        c->tok.kind = TK_FNUM;
        c->tok.fnum = strtod(nb, NULL);
        return;
    }

    uint64_t v = 0;
    int too_big = 0;
    if (is_hex) {
        int digits = 0;
        for (int k = 2; k < len; k++) {
            char h = nb[k];
            int d;
            if (h >= '0' && h <= '9') d = h - '0';
            else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
            else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
            else break;
            if (v > (UINT64_MAX - (uint32_t)d) / 16u) {
                too_big = 1;
                break;
            }
            v = v * 16u + (uint32_t)d;
            digits++;
        }
        if (too_big) {
            fail_at(c, line, "integer literal too large");
            return;
        }
        if (!digits) {
            fail_at(c, line, "invalid hexadecimal literal");
            return;
        }
    }
    else {
        for (int k = 0; k < len; k++) {
            char h = nb[k];
            if (!is_digit(h))
                break;
            uint32_t d = (uint32_t)(h - '0');
            if (v > (UINT64_MAX - d) / 10u) {
                too_big = 1;
                break;
            }
            v = v * 10u + d;
        }
        if (too_big) {
            fail_at(c, line, "integer literal too large");
            return;
        }
    }

    c->tok.kind = TK_NUM;
    c->tok.num = (int64_t)v;
    if (longs>2) fail_at(c,line,"invalid integer suffix");
    c->tok.wide = longs==2 || v>UINT32_MAX || (!is_hex && !is_uns && v>INT32_MAX);
    c->tok.is_unsigned = is_uns || v>(c->tok.wide ? (uint64_t)INT64_MAX : INT32_MAX);
}

static void next_token(Compiler *c)
{
    const char *s = c->src;
    char ch;

    c->tok.kind = TK_EOF;
    c->tok.op = T_EOF;
    c->tok.line = c->line;
    c->tok.start = c->pos;
    c->tok.wide = c->tok.is_unsigned = 0;
    if (c->err)
        return;

    /* Skip whitespace and comments */
    for (;;) {
        ch = s[c->pos];
        if (ch == 0)
            return;
        if (ch == '\n') {
            c->line++;
            c->pos++;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r') {
            c->pos++;
            continue;
        }
        if (ch == '/' && s[c->pos + 1] == '/') {
            while (s[c->pos] && s[c->pos] != '\n')
                c->pos++;
            continue;
        }
        if (ch == '/' && s[c->pos + 1] == '*') {
            int cline = c->line;
            c->pos += 2;
            for (;;) {
                if (s[c->pos] == 0) {
                    fail_at(c, cline, "unterminated comment");
                    return;
                }
                if (s[c->pos] == '\n')
                    c->line++;
                if (s[c->pos] == '*' && s[c->pos + 1] == '/') {
                    c->pos += 2;
                    break;
                }
                c->pos++;
            }
            continue;
        }
        break;
    }

    int line = c->line;
    c->tok.line = line;
    c->tok.start = c->pos;
    ch = s[c->pos];

    /* Identifier or keyword */
    if (is_ident_start(ch)) {
        int n = 0;
        while (is_ident_char(s[c->pos])) {
            if (n < MC_MAX_NAME - 1)
                c->tok.ident[n++] = s[c->pos];
            else {
                fail_at(c, line, "identifier too long");
                return;
            }
            c->pos++;
        }
        c->tok.ident[n] = 0;
        c->tok.kind = TK_IDENT;
        return;
    }

    /* Number */
    if (is_digit(ch) || (ch == '.' && is_digit(s[c->pos + 1]))) {
        scan_number(c, line);
        return;
    }

    /* String literal */
    if (ch == '"') {
        scan_string(c, line);
        return;
    }

    if (ch == '\'') {
        scan_char(c, line);
        return;
    }

    /* Operators */
    c->tok.kind = TK_OP;
    char n1 = s[c->pos + 1];
    switch (ch) {
    case '+':
        if (n1 == '+') { c->pos += 2; c->tok.op = T_INC; return; }
        if (n1 == '=') { c->pos += 2; c->tok.op = T_PLUSEQ; return; }
        c->pos++; c->tok.op = T_PLUS; return;
    case '-':
        if (n1 == '-') { c->pos += 2; c->tok.op = T_DEC; return; }
        if (n1 == '=') { c->pos += 2; c->tok.op = T_MINUSEQ; return; }
        if (n1 == '>') { c->pos += 2; c->tok.op = T_ARROW; return; }
        c->pos++; c->tok.op = T_MINUS; return;
    case '*':
        if (n1 == '=') { c->pos += 2; c->tok.op = T_STAREQ; return; }
        c->pos++; c->tok.op = T_STAR; return;
    case '/':
        if (n1 == '=') { c->pos += 2; c->tok.op = T_SLASHEQ; return; }
        c->pos++; c->tok.op = T_SLASH; return;
    case '%':
        if (n1 == '=') { c->pos += 2; c->tok.op = T_PERCENTEQ; return; }
        c->pos++; c->tok.op = T_PERCENT; return;
    case '=':
        if (n1 == '=') { c->pos += 2; c->tok.op = T_EQ; return; }
        c->pos++; c->tok.op = T_ASSIGN; return;
    case '!':
        if (n1 == '=') { c->pos += 2; c->tok.op = T_NE; return; }
        c->pos++; c->tok.op = T_NOT; return;
    case '<':
        if (n1 == '=') { c->pos += 2; c->tok.op = T_LE; return; }
        if (n1 == '<') { c->pos += 2; c->tok.op = T_SHL; return; }
        c->pos++; c->tok.op = T_LT; return;
    case '>':
        if (n1 == '=') { c->pos += 2; c->tok.op = T_GE; return; }
        if (n1 == '>') { c->pos += 2; c->tok.op = T_SHR; return; }
        c->pos++; c->tok.op = T_GT; return;
    case '&':
        if (n1 == '&') { c->pos += 2; c->tok.op = T_ANDAND; return; }
        c->pos++; c->tok.op = T_AMP; return;
    case '|':
        if (n1 == '|') { c->pos += 2; c->tok.op = T_OROR; return; }
        c->pos++; c->tok.op = T_PIPE; return;
    case '^': c->pos++; c->tok.op = T_CARET; return;
    case '~': c->pos++; c->tok.op = T_TILDE; return;
    case '(': c->pos++; c->tok.op = T_LPAREN; return;
    case ')': c->pos++; c->tok.op = T_RPAREN; return;
    case '{': c->pos++; c->tok.op = T_LBRACE; return;
    case '}': c->pos++; c->tok.op = T_RBRACE; return;
    case '[': c->pos++; c->tok.op = T_LBRACKET; return;
    case ']': c->pos++; c->tok.op = T_RBRACKET; return;
    case ';': c->pos++; c->tok.op = T_SEMI; return;
    case ',': c->pos++; c->tok.op = T_COMMA; return;
    case '?': c->pos++; c->tok.op = T_QUESTION; return;
    case ':': c->pos++; c->tok.op = T_COLON; return;
    case '#': c->pos++; c->tok.op = T_HASH; return;
    case '.':
        if (n1 == '.' && s[c->pos + 2] == '.') {
            c->pos += 3;
            c->tok.op = T_ELLIPSIS;
            return;
        }
        c->pos++;
        c->tok.op = T_DOT;
        return;
    default:
        fail_at(c, line, "unexpected character");
        return;
    }
}

/* ---- Types ----------------------------------------------------------- */

static int type_add(int kind, int size, int elem, int count, int sidx, int complete)
{
    int idx = ntypes++;
    plain[idx] = idx;
    types[idx].kind = (uint8_t)kind;
    types[idx].complete = (uint8_t)complete;
    types[idx].size = (uint16_t)size;
    types[idx].elem = elem;
    types[idx].count = count;
    types[idx].sidx = sidx;
    return idx;
}

static void types_init(void)
{
    ntypes = 0;
    /* The first entries must stay in step with the TY_* values. */
    type_add(TY_VOID, 0, -1, -1, -1, 1);
    type_add(TY_CHAR, 1, -1, -1, -1, 1);
    type_add(TY_UCHAR, 1, -1, -1, -1, 1);
    type_add(TY_INT, 4, -1, -1, -1, 1);
    type_add(TY_UINT, 4, -1, -1, -1, 1);
    type_add(TY_FLOAT, 4, -1, -1, -1, 1);
    type_add(TY_DOUBLE, 8, -1, -1, -1, 1);
    type_add(TY_SHORT, 2, -1, -1, -1, 1);
    type_add(TY_USHORT, 2, -1, -1, -1, 1);
    type_add(TY_BOOL, 1, -1, -1, -1, 1);
    type_add(TY_VA, 4, -1, -1, -1, 1);
    type_add(TY_I64, 8, -1, -1, -1, 1);
    type_add(TY_U64, 8, -1, -1, -1, 1);
}

static int type_new(Compiler *c, int kind, int size, int elem, int count, int sidx, int complete)
{
    if (ntypes >= MAX_TYPES) {
        fail(c, "too many types");
        return TY_INT;
    }
    return type_add(kind, size, elem, count, sidx, complete);
}

static int type_ptr(Compiler *c, int elem)
{
    for (int i = 0; i < ntypes; i++)
        if (plain[i] == i && types[i].kind == TY_PTR && types[i].elem == elem)
            return i;
    return type_new(c, TY_PTR, 4, elem, -1, -1, 1);
}

/* Intern signatures in the ordinary type table. Parameter tails are
   shared across signatures; function objects themselves have no data size. */
static int signature_node(Compiler *c,int kind,int elem,int next,int variadic)
{
    for (int i=0;i<ntypes;i++)
        if (types[i].kind==kind && types[i].elem==elem &&
            types[i].count==next && types[i].sidx==variadic) return i;
    return type_new(c,kind,0,elem,next,variadic,0);
}

static int function_signature(Compiler *c,int ret,int n,const uint16_t *params,int variadic)
{
    int next=-1;
    while (n>0 && !c->err)
        next=signature_node(c,TY_FORMAL,plain[params[--n]],next,0);
    return signature_node(c,TY_FUNCTION,plain[ret],next,variadic);
}

static int function_pointer(int t)
{
    return types[t].kind==TY_PTR && types[types[t].elem].kind==TY_FUNCTION;
}

static int address_type(Compiler *c,int index)
{
    FuncDef *f=&funcs[index];
    int sig=function_signature(c,f->ret_type,f->nparams,f->param_type,f->variadic);
    c->p->targets[index].signature=sig;
    return type_ptr(c,sig);
}

static int type_array(Compiler *c, int elem, int count)
{
    for (int i = 0; i < ntypes; i++)
        if (types[i].kind == TY_ARRAY && types[i].elem == elem && types[i].count == count)
            return i;
    if (count < 0)
        return type_new(c, TY_ARRAY, 0, elem, -1, -1, 0);
    if (count && types[elem].size > UINT16_MAX / count) {
        fail(c,"array exceeds VM memory"); return TY_INT;
    }
    if (types[elem].size == 0)
        return type_new(c, TY_ARRAY, 0, elem, count, -1, 0);
    return type_new(c, TY_ARRAY, count * types[elem].size, elem, count, -1, 1);
}

static int is_const(int t)
{
    while (types[t].kind == TY_ARRAY) t = types[t].elem;
    return plain[t] != t;
}

static int qualify(Compiler *c, int t)
{
    if (is_const(t)) return t;
    if (types[t].kind == TY_ARRAY) {
        int elem = qualify(c, types[t].elem);
        return type_array(c, elem, types[t].count);
    }
    for (int i = t+1; i < ntypes; i++)
        if (plain[i] == t) return i;
    if (ntypes >= MAX_TYPES) { fail(c, "too many types"); return t; }
    types[ntypes] = types[t];
    plain[ntypes] = t;
    return ntypes++;
}

/* Whole-struct assignment also writes its nested members. */
static int readonly_object(int t)
{
    while (types[t].kind == TY_ARRAY) t = types[t].elem;
    if (is_const(t)) return 1;
    if (types[t].kind != TY_STRUCT) return 0;
    StructDef *sd = &structs[types[t].sidx];
    for (int i=0; i<sd->nfields; i++)
        if (readonly_object(fields[sd->first_field+i].type)) return 1;
    return 0;
}

static int type_struct(Compiler *c, int sidx)
{
    for (int i = 0; i < ntypes; i++)
        if (types[i].kind == TY_STRUCT && types[i].sidx == sidx)
            return i;
    return type_new(c, TY_STRUCT, structs[sidx].complete ? structs[sidx].size : 0,
                    -1, -1, sidx, structs[sidx].complete);
}

static int type_align(int t)
{
    switch (types[t].kind) {
    case TY_VOID: return 1;
    case TY_CHAR:
    case TY_BOOL: case TY_UCHAR: return 1;
    case TY_SHORT: case TY_USHORT: return 2;
    case TY_ARRAY: return type_align(types[t].elem);
    case TY_STRUCT: return structs[types[t].sidx].align > 0 ? structs[types[t].sidx].align : 1;
    default: return 4;
    }
}

static int is_char_type(int t)
{
    return types[t].kind == TY_CHAR || types[t].kind == TY_UCHAR;
}

static int is_char_array(int t)
{
    return types[t].kind == TY_ARRAY && is_char_type(types[t].elem);
}

static int is_integer_type(int t)
{
    int k = types[t].kind;
    return k == TY_SHORT || k == TY_USHORT || k == TY_BOOL || k == TY_CHAR || k == TY_UCHAR || k == TY_INT || k == TY_UINT || k == TY_I64 || k == TY_U64;
}

static int is_float_type(int t)
{
    int k = types[t].kind;
    return k == TY_FLOAT || k == TY_DOUBLE;
}

static int is_arith_type(int t)
{
    return is_integer_type(t) || is_float_type(t);
}

static int is_ptr_type(int t)
{
    int k = types[t].kind;
    return k == TY_PTR || k == TY_ARRAY;
}

/* Runtime value kind used to represent a value of this type on the stack. */
static int vk_of(int t)
{
    switch (types[t].kind) {
    case TY_UCHAR:
    case TY_I64: return VK_I64;
    case TY_U64: return VK_U64;
    case TY_VA: case TY_UINT: return VK_UINT;
    case TY_FLOAT: return VK_FLOAT;
    case TY_DOUBLE: return VK_DOUBLE;
    case TY_PTR:
    case TY_ARRAY: return VK_PTR;
    default: return VK_INT;
    }
}

/* Memory access kind used by OP_LOAD / OP_STORE for this type. */
static int lk_of(int t)
{
    switch (types[t].kind) {
    case TY_SHORT: return LK_I16;
    case TY_USHORT: return LK_U16;
    case TY_BOOL: return LK_BOOL;
    case TY_CHAR: return LK_I8;
    case TY_UCHAR: return LK_U8;
    case TY_I64: return LK_I64;
    case TY_U64: return LK_U64;
    case TY_VA: case TY_UINT: return LK_U32;
    case TY_FLOAT: return LK_F32;
    case TY_DOUBLE: return LK_F64;
    default: return LK_I32;
    }
}

/* ---- Structs and fields ---------------------------------------------- */

static int find_struct(const char *name)
{
    for (int i = 0; i < nstructs; i++)
        if (strcmp(structs[i].name, name) == 0)
            return i;
    return -1;
}

static int find_field(int sidx, const char *name)
{
    StructDef *sd = &structs[sidx];
    for (int i = 0; i < sd->nfields; i++)
        if (strcmp(fields[sd->first_field + i].name, name) == 0)
            return sd->first_field + i;
    return -1;
}

/* ---- Symbols and scopes ---------------------------------------------- */

/* Library names are looked up only after lexical symbols. A library
   call cannot consume a user function or symbol slot. */
static int native_index(const char *name);
static int native_address(Compiler *c,int index,int *token);

static Sym *find_sym(const char *name)
{
    for (int i = nsyms - 1; i >= 0; i--)
        if (strcmp(syms[i].name, name) == 0)
            return &syms[i];
    return NULL;
}

static Sym *declare_sym(Compiler *c, const char *name, int kind, int is_global,
                        int type, int addr, int func)
{
    if (c->err)
        return NULL;
    if (!nscopes && native_index(name)>=0) {
        fail(c,"conflicting declaration of a library function");
        return NULL;
    }
    int start = (nscopes > 0) ? scopes[nscopes - 1].nsyms : 0;
    for (int i = start; i < nsyms; i++) {
        if (strcmp(syms[i].name, name) == 0) {
            fail(c, "redefinition of an identifier");
            return NULL;
        }
    }
    if (nsyms >= MAX_SYMS) {
        fail(c, "too many symbols");
        return NULL;
    }
    Sym *s = &syms[nsyms++];
    strncpy(s->name, name, MC_MAX_NAME - 1);
    s->name[MC_MAX_NAME - 1] = 0;
    s->kind = (uint8_t)kind;
    s->is_global = (uint8_t)is_global;
    s->type = type;
    s->addr = addr;
    s->func = func;
    if (kind == SYM_VAR && nscopes) {
        if (watch_count==WATCH_MAX) watch_full=1;
        else {
            Watch *w=&watches[watch_count++];
            strcpy(w->name,s->name);
            w->type=type; w->offset=addr; w->absolute=is_global;
            w->first=c->p->ninstr; w->end=MC_MAX_INSTR;
            w->symbol=nsyms-1;
        }
    }
    return s;
}

static void scope_push(Compiler *c)
{
    if (c->err)
        return;
    if (nscopes >= MAX_SCOPES) {
        fail(c, "too many nested scopes");
        return;
    }
    scopes[nscopes].nsyms = nsyms;
    scopes[nscopes].frame_off = c->frame_off;
    nscopes++;
}

static void scope_pop(Compiler *c)
{
    if (nscopes <= 0)
        return;
    nscopes--;
    nsyms = scopes[nscopes].nsyms;
    for (int i=watch_count-1;i>=0;i--)
        if (watches[i].end==MC_MAX_INSTR && watches[i].symbol>=nsyms)
            watches[i].end=c->p->ninstr;
    c->frame_off = scopes[nscopes].frame_off;
}

/* ---- Expression and declarator records ------------------------------- */

typedef struct {
    int type;
    int lval;        /* 1 when the expression designates an object */
} Expr;

typedef struct {
    char name[MC_MAX_NAME];
    int  type;        /* declared type, or the return type when is_func */
    int  is_func;
    int  nparams;
    uint16_t param_type[MC_MAX_ARGS];
    char param_name[MC_MAX_ARGS][MC_MAX_NAME];
    int  variadic;
} Decl;

enum { CV_INT = 0, CV_FLOAT, CV_ADDR };

typedef struct {
    int     kind;
    int64_t i;
    double  f;
    int     addr;
    int     type;      /* type of a CV_ADDR value; TY_INT / TY_DOUBLE otherwise */
} CVal;

/* ---- Forward declarations -------------------------------------------- */

static int  parse_expression(Compiler *c, Expr *e);
static int  parse_assign(Compiler *c, Expr *e);
static int  parse_cond(Compiler *c, Expr *e);
static int  parse_binary(Compiler *c, Expr *e, int minprec);
static int  parse_unary(Compiler *c, Expr *e);
static int  parse_postfix(Compiler *c, Expr *e);
static int  parse_primary(Compiler *c, Expr *e);
static int  parse_statement(Compiler *c);
static int  parse_block(Compiler *c);
static int  parse_sizeof_operand(Compiler *c, int *type_out);
static int  try_parse_type_name(Compiler *c, int *type_out);
static int  parse_decl_spec(Compiler *c, int *type_out, int *storage);
static int  parse_struct_spec(Compiler *c, int shared);
static void parse_declarator(Compiler *c, int base, Decl *d);
static void parse_params(Compiler *c, Decl *d);
static int  const_expr(Compiler *c, CVal *out);
static void init_local(Compiler *c, int type, int off);
static void init_global(Compiler *c, int type, int addr);
static void write_const(Compiler *c, int type, int addr, const CVal *cv);
static int  count_init_elements(Compiler *c);
static int  is_type_kw(const char *kw);

/* ---- Compile-time constant expressions ------------------------------- */

static int is_type_kw(const char *kw)
{
    return strcmp(kw, "void") == 0 || strcmp(kw, "char") == 0 ||
           strcmp(kw, "int") == 0 || strcmp(kw, "float") == 0 ||
           strcmp(kw, "double") == 0 || strcmp(kw, "unsigned") == 0 ||
           strcmp(kw, "signed") == 0 || strcmp(kw, "short") == 0 ||
           strcmp(kw, "long") == 0 || strcmp(kw, "struct") == 0 ||
           strcmp(kw, "const") == 0 || strcmp(kw, "static") == 0 ||
           strcmp(kw, "extern") == 0 || strcmp(kw, "volatile") == 0 ||
           strcmp(kw, "register") == 0 || !strcmp(kw,"typedef") ||
           !strcmp(kw,"enum") || !strcmp(kw,"union") || !strcmp(kw,"_Bool");
}

static void cv_int(CVal *v, int64_t x)
{
    v->kind = CV_INT;
    v->i = x;
    v->f = 0;
    v->addr = 0;
    v->type = TY_INT;
}

static void cv_flt(CVal *v, double x)
{
    v->kind = CV_FLOAT;
    v->f = x;
    v->i = 0;
    v->addr = 0;
    v->type = TY_DOUBLE;
}

static void cv_addr(CVal *v, int a)
{
    v->kind = CV_ADDR;
    v->addr = a;
    v->i = 0;
    v->f = 0;
    v->type = TY_INT;   /* callers set the type of the address */
}

static int const_truth(const CVal *v)
{
    if (v->kind == CV_FLOAT) return v->f != 0.0;
    if (v->kind == CV_ADDR) return v->addr != 0;
    return v->i != 0;
}

static int const_apply(Compiler *c, CVal *a, const CVal *b, int op, int line)
{
    if (a->kind == CV_ADDR || b->kind == CV_ADDR) {
        if (a->kind == CV_ADDR && b->kind == CV_INT && (op == T_PLUS || op == T_MINUS)) {
            int delta = (op == T_PLUS) ? b->i : -b->i;
            int t = a->type;
            cv_addr(a, a->addr + delta);
            a->type = t;
            return 1;
        }
        if (a->kind == CV_INT && b->kind == CV_ADDR && op == T_PLUS) {
            int t = b->type;
            cv_addr(a, b->addr + a->i);
            a->type = t;
            return 1;
        }
        if (a->kind == CV_ADDR && b->kind == CV_ADDR && op == T_MINUS) {
            cv_int(a, a->addr - b->addr);
            return 1;
        }
        fail_at(c, line, "invalid constant expression");
        return 0;
    }

    if (a->kind == CV_FLOAT || b->kind == CV_FLOAT) {
        double x = (a->kind == CV_FLOAT) ? a->f : (double)a->i;
        double y = (b->kind == CV_FLOAT) ? b->f : (double)b->i;
        double r;
        switch (op) {
        case T_PLUS: r = x + y; break;
        case T_MINUS: r = x - y; break;
        case T_STAR: r = x * y; break;
        case T_SLASH:
            if (y == 0) { fail_at(c, line, "division by zero in constant"); return 0; }
            r = x / y;
            break;
        case T_LT: cv_int(a, x < y); return 1;
        case T_LE: cv_int(a, x <= y); return 1;
        case T_GT: cv_int(a, x > y); return 1;
        case T_GE: cv_int(a, x >= y); return 1;
        case T_EQ: cv_int(a, x == y); return 1;
        case T_NE: cv_int(a, x != y); return 1;
        default: fail_at(c, line, "invalid constant expression"); return 0;
        }
        cv_flt(a, r);
        return 1;
    }

    if (a->type==TY_I64 || a->type==TY_U64 || b->type==TY_I64 || b->type==TY_U64) {
        int uns=a->type==TY_U64 || b->type==TY_U64;
        uint64_t x=a->i,y=b->i,z;
        int64_t sx=x,sy=y;
        if ((op==T_SLASH || op==T_PERCENT) && (!y || (!uns && sx==INT64_MIN && sy==-1))) {
            fail_at(c,line,"invalid constant division"); return 0;
        }
        switch(op) {
        case T_PLUS:z=x+y;break;
        case T_MINUS:z=x-y;break;
        case T_STAR:z=x*y;break;
        case T_SLASH:z=uns?x/y:(uint64_t)(sx/sy);break;
        case T_PERCENT:z=uns?x%y:(uint64_t)(sx%sy);break;
        case T_AMP:z=x&y;break;
        case T_PIPE:z=x|y;break;
        case T_CARET:z=x^y;break;
        case T_SHL:z=x<<(y&63);break;
        case T_SHR:z=uns?x>>(y&63):(uint64_t)(sx>>(y&63));break;
        case T_EQ:cv_int(a,x==y);return 1;
        case T_NE:cv_int(a,x!=y);return 1;
        case T_LT:cv_int(a,uns?x<y:sx<sy);return 1;
        case T_LE:cv_int(a,uns?x<=y:sx<=sy);return 1;
        case T_GT:cv_int(a,uns?x>y:sx>sy);return 1;
        case T_GE:cv_int(a,uns?x>=y:sx>=sy);return 1;
        default:fail_at(c,line,"invalid constant expression");return 0;
        }
        cv_int(a,z);
        a->type=uns?TY_U64:TY_I64;
        return 1;
    }
    int32_t x = a->i;
    int32_t y = b->i;
    int32_t r;
    switch (op) {
    case T_PLUS: r = x + y; break;
    case T_MINUS: r = x - y; break;
    case T_STAR: r = x * y; break;
    case T_SLASH:
        if (y == 0) { fail_at(c, line, "division by zero in constant"); return 0; }
        r = x / y;
        break;
    case T_PERCENT:
        if (y == 0) { fail_at(c, line, "division by zero in constant"); return 0; }
        r = x % y;
        break;
    case T_LT: r = x < y; break;
    case T_LE: r = x <= y; break;
    case T_GT: r = x > y; break;
    case T_GE: r = x >= y; break;
    case T_EQ: r = x == y; break;
    case T_NE: r = x != y; break;
    case T_AMP: r = x & y; break;
    case T_PIPE: r = x | y; break;
    case T_CARET: r = x ^ y; break;
    case T_SHL: r = (int32_t)((uint32_t)x << (y & 31)); break;
    case T_SHR: r = x >> (y & 31); break;


    default: fail_at(c, line, "invalid constant expression"); return 0;
    }
    cv_int(a, r);
    return 1;
}

static int parse_offset(Compiler *c)
{
    advance(c);
    expect_op(c,T_LPAREN,"'('");
    int t;
    if (!parse_decl_spec(c,&t,NULL) || types[t].kind != TY_STRUCT) {
        fail(c,"offsetof needs a struct or union"); return 0;
    }
    expect_op(c,T_COMMA,"','");
    int fi = c->tok.kind == TK_IDENT ? find_field(types[t].sidx,c->tok.ident) : -1;
    if (fi < 0) { fail(c,"unknown member"); return 0; }
    advance(c);
    expect_op(c,T_RPAREN,"')'");
    return fields[fi].offset;
}

static int const_primary(Compiler *c, CVal *out)
{
    if (c->err)
        return 0;

    if (c->tok.kind == TK_NUM) {
        cv_int(out, c->tok.num);
        if (c->tok.wide) out->type=c->tok.is_unsigned ? TY_U64 : TY_I64;
        advance(c);
        return 1;
    }
    if (c->tok.kind == TK_FNUM) {
        cv_flt(out, c->tok.fnum);
        advance(c);
        return 1;
    }
    if (c->tok.kind == TK_CHAR) {
        cv_int(out, c->tok.num);
        advance(c);
        return 1;
    }
    if (c->tok.kind == TK_STR) {
        cv_addr(out, c->tok.str_addr);
        out->type = type_ptr(c, TY_CHAR);
        advance(c);
        return 1;
    }
    if (c->tok.kind == TK_IDENT) {
        if (included[HDR_DEF] && !strcmp(c->tok.ident,"offsetof")) {
            cv_int(out,parse_offset(c)); return !c->err;
        }
        if (strcmp(c->tok.ident, "NULL") == 0) {
            cv_int(out, 0);
            advance(c);
            return 1;
        }
        Sym *s = find_sym(c->tok.ident);
        if (!s) {
            int i=native_index(c->tok.ident);
            if (i>=0) {
                int token;
                int t=native_address(c,i,&token);
                cv_addr(out,token);
                out->type=t;
                advance(c);
                return !c->err;
            }
        }
        if (s && s->kind==SYM_FUNC) {
            cv_addr(out,(int)MC_FN_BASE+s->func);
            out->type=address_type(c,s->func);
            advance(c); return !c->err;
        }
        if (s && s->kind == SYM_NUMBER) { cv_int(out,s->addr); advance(c); return 1; }
        if (s && s->kind == SYM_VAR && s->func == -2) s->func = -3;
        if (s && s->kind == SYM_VAR && s->is_global && types[s->type].kind == TY_ARRAY) {
            cv_addr(out, s->addr);
            out->type = type_ptr(c, types[s->type].elem);
            advance(c);
            return 1;
        }
        fail(c, "expression is not a compile-time constant");
        return 0;
    }
    if (tok_is_op(c, T_LPAREN)) {
        advance(c);
        if (!const_expr(c, out))
            return 0;
        expect_op(c, T_RPAREN, "')'");
        return !c->err;
    }

    fail(c, "expression is not a compile-time constant");
    return 0;
}

static int const_unary(Compiler *c, CVal *out)
{
    if (c->err)
        return 0;

    if (tok_is_op(c, T_MINUS)) {
        advance(c);
        if (!const_unary(c, out))
            return 0;
        if (out->kind == CV_FLOAT)
            out->f = -out->f;
        else if (out->kind == CV_INT)
            out->i = (int64_t)(0-(uint64_t)out->i);
        else {
            fail(c, "invalid constant expression");
            return 0;
        }
        return 1;
    }
    if (tok_is_op(c, T_PLUS)) {
        advance(c);
        return const_unary(c, out);
    }
    if (tok_is_op(c, T_TILDE)) {
        advance(c);
        if (!const_unary(c, out))
            return 0;
        if (out->kind != CV_INT) {
            fail(c, "invalid constant expression");
            return 0;
        }
        out->i = ~out->i;
        return 1;
    }
    if (tok_is_op(c, T_AMP)) {
        advance(c);
        if (c->tok.kind == TK_IDENT) {
            Sym *s = find_sym(c->tok.ident);
            if ((s && s->kind==SYM_FUNC) || (!s && native_index(c->tok.ident)>=0))
                return const_primary(c,out);
            if (s && s->kind == SYM_VAR && s->func == -2) s->func = -3;
            if (s && s->kind == SYM_VAR && s->is_global) {
                cv_addr(out, s->addr);
                out->type = type_ptr(c, s->type);
                advance(c);
                return 1;
            }
        }
        fail(c, "expression is not a compile-time constant");
        return 0;
    }
    if (c->tok.kind == TK_IDENT && strcmp(c->tok.ident, "sizeof") == 0) {
        advance(c);
        int t = TY_INT;
        if (!parse_sizeof_operand(c, &t))
            return 0;
        cv_int(out, types[t].size);
        return 1;
    }
    return const_primary(c, out);
}

static int const_prec(int op)
{
    switch (op) {
    case T_STAR:
    case T_SLASH:
    case T_PERCENT: return 10;
    case T_PLUS:
    case T_MINUS: return 9;
    case T_SHL:
    case T_SHR: return 8;
    case T_LT:
    case T_LE:
    case T_GT:
    case T_GE: return 7;
    case T_EQ:
    case T_NE: return 6;
    case T_AMP: return 5;
    case T_CARET: return 4;
    case T_PIPE: return 3;
    case T_ANDAND: return 2;
    case T_OROR: return 1;
    default: return -1;
    }
}

static int const_bin(Compiler *c, CVal *out, int minprec)
{
    if (!const_unary(c, out))
        return 0;
    while (!c->err) {
        if (c->tok.kind != TK_OP)
            break;
        int op = c->tok.op;
        int prec = const_prec(op);
        if (prec < 0 || prec < minprec)
            break;
        int line = c->tok.line;
        advance(c);
        CVal rhs;
        int skip = (op == T_ANDAND && !const_truth(out)) ||
                   (op == T_OROR && const_truth(out));
        c->const_skip += skip;
        int ok = const_bin(c, &rhs, prec + 1);
        c->const_skip -= skip;
        if (!ok) return 0;
        if (c->const_skip) continue;
        if (op == T_ANDAND || op == T_OROR) {
            cv_int(out, skip ? (op == T_OROR) : const_truth(&rhs));
            continue;
        }
        if (!const_apply(c, out, &rhs, op, line))
            return 0;
    }
    return !c->err;
}

static int const_expr(Compiler *c, CVal *out)
{
    return const_bin(c, out, 1);
}

/* ---- Declaration specifiers ------------------------------------------ */

static void parse_enum_spec(Compiler *c)
{
    char tag[MC_MAX_NAME] = {0};
    if (c->tok.kind == TK_IDENT) {
        snprintf(tag,sizeof tag,"@%.*s",MC_MAX_NAME-2,c->tok.ident);
        advance(c);
    }
    if (!accept_op(c,T_LBRACE)) {
        if (!tag[0] || !find_sym(tag)) fail(c,"unknown enum tag");
        return;
    }
    if (tag[0]) declare_sym(c,tag,SYM_TAG,0,TY_INT,0,0);
    int32_t value = 0;
    do {
        if (c->tok.kind != TK_IDENT) { fail(c,"expected enumerator"); return; }
        char name[MC_MAX_NAME];
        strcpy(name,c->tok.ident);
        advance(c);
        if (accept_op(c,T_ASSIGN)) {
            CVal cv;
            if (!const_expr(c,&cv)) return;
            if (cv.kind != CV_INT) { fail(c,"integer required"); return; }
            value = cv.i;
        }
        if (!declare_sym(c,name,SYM_NUMBER,0,TY_INT,value,0)) return;
        value = (int32_t)((uint32_t)value + 1);
    } while (accept_op(c,T_COMMA) && !tok_is_op(c,T_RBRACE));
    expect_op(c,T_RBRACE,"'}'");
}

static int parse_struct_spec(Compiler *c, int shared)
{
    char name[MC_MAX_NAME];
    name[0] = 0;
    if (c->tok.kind == TK_IDENT && !is_type_kw(c->tok.ident)) {
        strncpy(name, c->tok.ident, MC_MAX_NAME - 1);
        name[MC_MAX_NAME - 1] = 0;
        advance(c);
    }

    int sidx = name[0] ? find_struct(name) : -1;
    if (sidx >= 0 && structs[sidx].is_union != shared)
        fail(c,"different tag kind");

    if (!tok_is_op(c, T_LBRACE)) {
        if (!name[0]) {
            fail(c, "expected a struct name or '{'");
            return TY_INT;
        }
        if (sidx < 0) {
            if (nstructs >= MAX_STRUCTS) {
                fail(c, "too many struct types");
                return TY_INT;
            }
            sidx = nstructs++;
            memset(&structs[sidx], 0, sizeof(structs[sidx]));
            strncpy(structs[sidx].name, name, MC_MAX_NAME - 1);
            structs[sidx].is_union = shared;
            structs[sidx].first_field = nfields;
            structs[sidx].align = 1;
            structs[sidx].complete = 0;
        }
        return type_struct(c, sidx);
    }

    if (sidx >= 0 && structs[sidx].complete) {
        fail(c, "redefinition of a struct");
        return TY_INT;
    }
    if (sidx < 0) {
        if (nstructs >= MAX_STRUCTS) {
            fail(c, "too many struct types");
            return TY_INT;
        }
        sidx = nstructs++;
        memset(&structs[sidx], 0, sizeof(structs[sidx]));
        if (name[0])
            strncpy(structs[sidx].name, name, MC_MAX_NAME - 1);
        structs[sidx].align = 1;
        structs[sidx].complete = 0;
    }

    StructDef *sd = &structs[sidx];
    sd->is_union = shared;
    sd->first_field = nfields;
    sd->nfields = 0;
    sd->size = 0;
    sd->align = 1;
    advance(c); /* '{' */

    while (!tok_is_op(c, T_RBRACE)) {
        if (c->err)
            return TY_INT;
        if (c->tok.kind == TK_EOF) {
            fail(c, "expected '}' at the end of the struct");
            return TY_INT;
        }
        int base;
        if (!parse_decl_spec(c, &base, NULL)) {
            fail(c, "expected a member type");
            return TY_INT;
        }
        for (;;) {
            Decl fd;
            parse_declarator(c, base, &fd);
            if (c->err)
                return TY_INT;
            if (fd.is_func) {
                fail(c, "member functions are not supported");
                return TY_INT;
            }
            if (!fd.name[0]) {
                fail(c, "expected a member name");
                return TY_INT;
            }
            if (!types[fd.type].complete) {
                fail(c, "member has an incomplete type");
                return TY_INT;
            }
            if (nfields >= MAX_FIELDS) {
                fail(c, "too many struct members");
                return TY_INT;
            }
            if (find_field(sidx, fd.name) >= 0) {
                fail(c, "duplicate member name");
                return TY_INT;
            }
            int sz = types[fd.type].size;
            int al = type_align(fd.type);
            int off = shared ? 0 : align_up(sd->size, al);
            FieldDef *f = &fields[nfields++];
            strncpy(f->name, fd.name, MC_MAX_NAME - 1);
            f->name[MC_MAX_NAME - 1] = 0;
            f->type = fd.type;
            f->offset = off;
            sd->nfields++;
            if (sd->size < off + sz) sd->size = off + sz;
            if (al > sd->align)
                sd->align = al;
            if (!accept_op(c, T_COMMA))
                break;
        }
        expect_op(c, T_SEMI, "';'");
    }
    advance(c); /* '}' */

    sd->size = align_up(sd->size, sd->align);
    if (sd->size>UINT16_MAX) { fail(c,"aggregate exceeds VM memory"); return TY_INT; }
    sd->complete = 1;

    int t = type_struct(c, sidx);
    types[t].size = (uint16_t)sd->size;
    types[t].complete = 1;
    for (int i = t+1; i < ntypes; i++)
        if (plain[i] == t) types[i] = types[t];
    return t;
}

static int parse_decl_spec(Compiler *c, int *type_out, int *storage)
{
    int base = -1;
    int is_unsigned = 0, longs=0;
    int nspec = 0;
    int qualified = 0, other_storage = 0, narrow = 0;
    if (storage) *storage = STORAGE_AUTO;

    for (;;) {
        if (c->err)
            return 0;
        if (c->tok.kind != TK_IDENT)
            break;
        const char *kw = c->tok.ident;

        if (strcmp(kw, "const") == 0 || strcmp(kw, "static") == 0 ||
            strcmp(kw, "extern") == 0 || strcmp(kw, "volatile") == 0 ||
            strcmp(kw, "register") == 0) {
            if (!strcmp(kw,"const")) qualified = 1;
            if (!strcmp(kw,"extern")) {
                if (!storage || *storage) { fail(c,"invalid extern"); return 0; }
                *storage = STORAGE_EXTERN;
                advance(c); nspec++; continue;
            }
            if (!strcmp(kw,"static")) {
                if (!storage || *storage || other_storage) {
                    fail(c, "invalid static declaration");
                    return 0;
                }
                *storage = STORAGE_STATIC;
            }
            if (!strcmp(kw,"extern") || !strcmp(kw,"register")) {
                if (storage && *storage) { fail(c,"conflicting storage classes"); return 0; }
                other_storage = 1;
            }
            advance(c);
            nspec++;
            continue;
        }
        if (!strcmp(kw,"typedef")) {
            if (!storage || *storage) { fail(c,"invalid typedef"); return 0; }
            *storage = STORAGE_TYPEDEF; advance(c); nspec++; continue;
        }
        if (base < 0) {
            Sym *a = find_sym(kw);
            if (a && a->kind == SYM_ALIAS) {
                base = a->type; advance(c); nspec++; continue;
            }
            if (!strcmp(kw,"enum")) {
                advance(c); parse_enum_spec(c); base = TY_INT; nspec++; continue;
            }
            if (!strcmp(kw,"_Bool")) {
                base = TY_BOOL; advance(c); nspec++; continue;
            }
        }
        if (!strcmp(kw,"long")) longs++;
        if (!strcmp(kw,"short")) narrow = 1;
        if (strcmp(kw, "unsigned") == 0) {
            is_unsigned = 1;
            advance(c);
            nspec++;
            continue;
        }
        if (strcmp(kw, "signed") == 0 || strcmp(kw, "short") == 0 || strcmp(kw, "long") == 0) {
            advance(c);
            nspec++;
            continue;
        }
        if (strcmp(kw, "void") == 0 || strcmp(kw, "char") == 0 || strcmp(kw, "int") == 0 ||
            strcmp(kw, "float") == 0 || strcmp(kw, "double") == 0) {
            if (base >= 0) {
                fail(c, "two or more data types in one declaration");
                return 0;
            }
            if (strcmp(kw, "void") == 0) base = TY_VOID;
            else if (strcmp(kw, "char") == 0) base = TY_CHAR;
            else if (strcmp(kw, "int") == 0) base = TY_INT;
            else if (strcmp(kw, "float") == 0) base = TY_FLOAT;
            else base = TY_DOUBLE;
            advance(c);
            nspec++;
            continue;
        }
        if (!strcmp(kw,"union") || !strcmp(kw,"struct")) {
            int shared = !strcmp(kw,"union");
            if (base >= 0) {
                fail(c, "two or more data types in one declaration");
                return 0;
            }
            advance(c);
            base = parse_struct_spec(c,shared);
            if (c->err)
                return 0;
            nspec++;
            continue;
        }
        break;
    }

    if (nspec == 0)
        return 0;
    if (base < 0)
        base = TY_INT;
    if (is_unsigned) {
        if (base == TY_CHAR)
            base = TY_UCHAR;
        else if (base == TY_INT)
            base = TY_UINT;
        else if (base != TY_VOID && types[base].kind != TY_STRUCT) {
            fail(c, "invalid unsigned type");
            return 0;
        }
    }
    if (longs>=2) {
        if (longs!=2 || narrow || (base!=TY_INT && base!=TY_UINT)) {
            fail(c,"invalid long long type"); return 0;
        }
        base=is_unsigned ? TY_U64 : TY_I64;
    }
    if (narrow) {
        if (base != TY_INT && base != TY_UINT) { fail(c,"invalid short"); return 0; }
        base = is_unsigned ? TY_USHORT : TY_SHORT;
    }
    *type_out = qualified ? qualify(c,base) : base;
    return 1;
}

/* ---- Declarators ----------------------------------------------------- */

static void parse_params(Compiler *c, Decl *d)
{
    d->nparams = 0;
    d->variadic = 0;

    if (accept_op(c, T_RPAREN))
        return;

    for (;;) {
        if (c->err)
            return;
        if (tok_is_op(c, T_ELLIPSIS)) {
            if (!d->nparams) { fail(c,"... needs a fixed parameter"); return; }
            advance(c);
            d->variadic = 1;
            expect_op(c, T_RPAREN, "')'");
            return;
        }
        if (d->nparams >= MC_MAX_ARGS) {
            fail(c, "too many parameters");
            return;
        }

        int base;
        if (!parse_decl_spec(c, &base, NULL)) {
            fail(c, "expected a parameter type");
            return;
        }
        Decl pd;
        parse_declarator(c, base, &pd);
        if (c->err)
            return;

        if (types[pd.type].kind == TY_VOID && !pd.name[0] && !pd.is_func &&
            d->nparams == 0 && tok_is_op(c, T_RPAREN)) {
            advance(c);
            d->nparams = 0;
            return;
        }
        /* C adjusts function parameters to pointers to those functions. */
        if (pd.is_func)
            pd.type=function_signature(c,pd.type,pd.nparams,pd.param_type,pd.variadic);
        if (types[pd.type].kind==TY_FUNCTION) pd.type=type_ptr(c,pd.type);
        if (!types[pd.type].complete && types[pd.type].kind != TY_ARRAY) {
            fail(c, "parameter has an incomplete type");
            return;
        }
        if (types[pd.type].kind == TY_ARRAY) {
            /* arrays decay to pointers in parameter lists */
            pd.type = type_ptr(c, types[pd.type].elem);
        }

        d->param_type[d->nparams] = pd.type;
        strncpy(d->param_name[d->nparams], pd.name, MC_MAX_NAME - 1);
        d->param_name[d->nparams][MC_MAX_NAME - 1] = 0;
        d->nparams++;

        if (accept_op(c, T_COMMA))
            continue;
        expect_op(c, T_RPAREN, "')'");
        return;
    }
}

static void parse_declarator(Compiler *c, int base, Decl *d)
{
    d->name[0] = 0;
    d->type = base;
    d->is_func = 0;
    d->nparams = 0;
    d->variadic = 0;

    if (c->err)
        return;

    int t = base;
    while (accept_op(c, T_STAR)) {
        t = type_ptr(c, t);
        while (accept_kw(c, "const")) t = qualify(c,t);
    }

    int callback=accept_op(c,T_LPAREN), fixed=0;
    if (callback) {
        expect_op(c,T_STAR,"'*' in callback declarator");
        fixed=accept_kw(c,"const");
        if (c->err) return;
    }

    if (c->tok.kind == TK_IDENT) {
        if (is_type_kw(c->tok.ident)) {
            fail(c, "expected a declarator");
            return;
        }
        strncpy(d->name, c->tok.ident, MC_MAX_NAME - 1);
        d->name[MC_MAX_NAME - 1] = 0;
        advance(c);
    }

    int dims[MAX_DIM];
    int ndims = 0;
    while (tok_is_op(c, T_LBRACKET)) {
        advance(c);
        int count = -1;
        if (!tok_is_op(c, T_RBRACKET)) {
            CVal cv;
            if (!const_expr(c, &cv))
                return;
            if (cv.kind != CV_INT) {
                fail(c, "array size must be an integer constant");
                return;
            }
            if (cv.i < 0) {
                fail(c, "array size must not be negative");
                return;
            }
            count = cv.i;
        }
        expect_op(c, T_RBRACKET, "']'");
        if (c->err)
            return;
        if (ndims >= MAX_DIM) {
            fail(c, "array has too many dimensions");
            return;
        }
        dims[ndims++] = count;
    }

    if (callback) {
        expect_op(c,T_RPAREN,"')'");
        expect_op(c,T_LPAREN,"'('");
        if (c->err) return;
        parse_params(c,d);
        if (c->err) return;
        t=type_ptr(c,function_signature(c,t,d->nparams,d->param_type,d->variadic));
        if (fixed) t=qualify(c,t);
        d->nparams=d->variadic=0;
    }
    for (int i = ndims - 1; i >= 0; i--) {
        if (dims[i] < 0 && i != 0) {
            fail(c, "only the outermost dimension may be omitted");
            return;
        }
        if (types[t].kind == TY_VOID || !types[t].complete) {
            fail(c, "array of an incomplete type");
            return;
        }
        t = type_array(c, t, dims[i]);
    }

    if (tok_is_op(c, T_LPAREN)) {
        if (ndims > 0) {
            fail(c, "a function cannot return an array");
            return;
        }
        advance(c); /* '(' */
        d->is_func = 1;
        parse_params(c, d);
    }

    d->type = t;
}

/* Parses a type name (declaration specifier plus an abstract declarator).
   Returns 0 and restores the lexer when the input is not a type name. */
static int try_parse_type_name(Compiler *c, int *type_out)
{
    LexState save = save_lex(c);

    int base;
    if (!parse_decl_spec(c, &base, NULL)) {
        restore_lex(c, save);
        return 0;
    }

    Decl d;
    parse_declarator(c, base, &d);
    if (c->err)
        return 0;
    if (d.is_func) {
        fail(c, "function types are not supported");
        return 0;
    }
    if (d.name[0]) {
        fail(c, "expected a type name");
        return 0;
    }
    if (!types[d.type].complete) {
        fail(c, "incomplete type");
        return 0;
    }
    *type_out = d.type;
    return 1;
}

/* ---- Expression helpers ---------------------------------------------- */

static void set_imm(Compiler *c, int pc, int imm)
{
    if (c->err || pc < 0 || pc >= c->p->ninstr)
        return;
    c->p->code[pc].imm = imm;
}

static void patch_cast(Compiler *c, int pc, int from_kind, int to_kind)
{
    if (c->err || pc < 0 || pc >= c->p->ninstr)
        return;
    if (from_kind == to_kind)
        return;
    c->p->code[pc].op = (uint16_t)OP_CAST;
    c->p->code[pc].b = (uint8_t)to_kind;
}

static int lk_kind(int lk)
{
    switch (lk) {
    case LK_U8:
    case LK_U32: return VK_UINT;
    case LK_F32: return VK_FLOAT;
    case LK_I64: return VK_I64;
    case LK_U64: return VK_U64;
    case LK_F64: return VK_DOUBLE;
    default: return VK_INT;
    }
}

static int alloc_temp(Compiler *c, int size)
{
    int off = align_up(c->frame_off, 4);
    if (off + size > MC_STACK_SIZE) {
        fail(c, "function frame is too large");
        return 0;
    }
    c->frame_off = off + size;
    if (c->frame_off > c->max_frame_off)
        c->max_frame_off = c->frame_off;
    return off;
}

static int promote_type(int t)
{
    int k = types[t].kind;
    if (k == TY_SHORT || k == TY_USHORT || k == TY_BOOL || k == TY_CHAR || k == TY_UCHAR || k == TY_INT)
        return TY_INT;
    if (k == TY_UINT)
        return TY_UINT;
    return t;
}

static int arith_type(int a, int b)
{
    a = promote_type(a);
    b = promote_type(b);
    int ka = types[a].kind;
    int kb = types[b].kind;
    if (ka == TY_DOUBLE || kb == TY_DOUBLE)
        return TY_DOUBLE;
    if (ka == TY_FLOAT || kb == TY_FLOAT)
        return TY_FLOAT;
    if (ka==TY_U64 || kb==TY_U64) return TY_U64;
    if (ka==TY_I64 || kb==TY_I64) return TY_I64;
    if (ka == TY_UINT || kb == TY_UINT)
        return TY_UINT;
    return TY_INT;
}

/* Turns an lvalue into a value.  Arrays decay to pointers and structs keep
   their address, so both stay on the stack as an address. */
static void rvalue(Compiler *c, Expr *e)
{
    if (!e->lval)
        return;
    e->lval = 0;
    int k = types[e->type].kind;
    if (k == TY_ARRAY) {
        e->type = type_ptr(c, types[e->type].elem);
        return;
    }
    if (k == TY_STRUCT)
        return;
    emit_ab(c, OP_LOAD, 0, lk_of(e->type), c->tok.line);
}

static int cast_kind(int t)
{
    switch (types[t].kind) {
    case TY_SHORT: return CAST_I16;
    case TY_USHORT: return CAST_U16;
    case TY_BOOL: return CAST_BOOL;
    case TY_CHAR: return CAST_I8;
    case TY_UCHAR: return CAST_U8;
    default: return vk_of(t);
    }
}

static void convert(Compiler *c, Expr *e, int target)
{
    rvalue(c, e);
    int from = vk_of(e->type);
    int to = cast_kind(target);
    if (from != to)
        emit_ab(c, OP_CAST, 0, to, c->tok.line);
    e->type = target;
}

/* ---- Assignment and format checking ---------------------------------- */

/* Two pointer types may be assigned to each other when they point to the
   same type, when either side is void *, or when both point to a character
   type, which the runtime treats as one byte of text either way. */
static int ptr_types_compatible(int a, int b)
{
    int ea = types[a].elem;
    int eb = types[b].elem;
    if (is_const(eb) && !is_const(ea)) return 0;
    if (plain[ea] == plain[eb]) return 1;
    if (types[ea].kind == TY_VOID || types[eb].kind == TY_VOID)
        return 1;
    return is_char_type(ea) && is_char_type(eb);
}

/* Reports a diagnostic and returns 0 when a value of type `rt` cannot be
   stored in an object of type `lt` without an explicit conversion.  An
   integer constant zero is accepted for a pointer when `null_const` is set. */
static int check_assign(Compiler *c, int lt, int rt, int line, int null_const,
                        const char *what)
{
    char msg[MC_MAX_ERROR];
    int lk = types[lt].kind;
    int rk = types[rt].kind;

    if (lk==TY_VA && rk==TY_VA) return 1;
    if (lk == TY_STRUCT || rk == TY_STRUCT) {
        if (lk == TY_STRUCT && rk == TY_STRUCT && types[lt].sidx == types[rt].sidx)
            return 1;
        snprintf(msg, sizeof(msg), "invalid %s between struct types", what);
        fail_at(c, line, msg);
        return 0;
    }

    if (lk == TY_PTR) {
        if (rk == TY_PTR || rk == TY_ARRAY) {
            if (ptr_types_compatible(lt, rt))
                return 1;
            snprintf(msg, sizeof(msg), "invalid %s between pointer types", what);
            fail_at(c, line, msg);
            return 0;
        }
        if (null_const && is_integer_type(rt))
            return 1;
        snprintf(msg, sizeof(msg), "invalid %s: number to pointer", what);
        fail_at(c, line, msg);
        return 0;
    }

    if (lk == TY_BOOL && (rk == TY_PTR || rk == TY_ARRAY)) return 1;
    if (is_arith_type(lt)) {
        if (is_arith_type(rt))
            return 1;
        snprintf(msg, sizeof(msg), "invalid %s: pointer to number", what);
        fail_at(c, line, msg);
        return 0;
    }

    snprintf(msg, sizeof(msg), "invalid %s", what);
    fail_at(c, line, msg);
    return 0;
}

/* The same check for static initialisers, which are compile-time constants. */
static int check_const_init(Compiler *c, int type, const CVal *cv, int line)
{
    int lk = types[type].kind;

    if (lk == TY_PTR) {
        if (cv->kind == CV_ADDR) {
            if (ptr_types_compatible(type, cv->type))
                return 1;
            fail_at(c, line, "invalid initialisation between pointer types");
            return 0;
        }
        if (cv->kind == CV_INT && cv->i == 0)
            return 1;
        fail_at(c, line, "invalid initialisation: number to pointer");
        return 0;
    }

    if (is_arith_type(type)) {
        if (cv->kind != CV_ADDR)
            return 1;
        fail_at(c, line, "invalid initialisation: pointer to number");
        return 0;
    }

    return 1;
}

/* True when the expression starting at the current token is an integer
   constant zero, which may be stored in a pointer as a null pointer. */
static int ahead_is_null_constant(Compiler *c)
{
    LexState save = save_lex(c);
    int saved_err = c->err;
    int ok = 0;

    while (tok_is_op(c, T_LPAREN))
        advance(c);
    if (c->tok.kind == TK_NUM && c->tok.num == 0) {
        advance(c);
        if (c->tok.kind == TK_OP &&
            (c->tok.op == T_SEMI || c->tok.op == T_COMMA || c->tok.op == T_RPAREN ||
             c->tok.op == T_RBRACKET || c->tok.op == T_RBRACE || c->tok.op == T_COLON))
            ok = 1;
    }

    c->err = saved_err;
    restore_lex(c, save);
    return ok;
}

/* Checks a printf() call whose format is a string literal against the types
   of the arguments that follow it, mirroring what native_printf() accepts. */
static void check_printf_format(Compiler *c, const char *fmt, const int *argtype,
                                int nargs, int line)
{
    char msg[MC_MAX_ERROR];
    int argi = 1;

    for (int i = 0; fmt[i]; i++) {
        if (fmt[i] != '%')
            continue;
        i++;
        while (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' ||
               fmt[i] == '#' || fmt[i] == '0')
            i++;
        while (fmt[i] >= '0' && fmt[i] <= '9')
            i++;
        if (fmt[i] == '.') {
            i++;
            while (fmt[i] >= '0' && fmt[i] <= '9')
                i++;
        }
        while (fmt[i] == 'l' || fmt[i] == 'h' || fmt[i] == 'z' ||
               fmt[i] == 'j' || fmt[i] == 't')
            i++;

        char conv = fmt[i];
        if (!conv) {
            fail_at(c, line, "printf format ends with an incomplete conversion");
            return;
        }
        if (conv == '%')
            continue;

        int want;   /* 0 integer, 1 floating point, 2 string, 3 pointer */
        const char *need;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c':
            want = 0; need = "an integer"; break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
            want = 1; need = "a floating-point number"; break;
        case 's':
            want = 2; need = "a string"; break;
        case 'p':
            want = 3; need = "a pointer"; break;
        default:
            snprintf(msg, sizeof(msg), "unknown printf conversion '%c'", conv);
            fail_at(c, line, msg);
            return;
        }

        if (argi >= nargs) {
            fail_at(c, line, "too few arguments for printf");
            return;
        }
        int t = argtype[argi++];
        int ok;
        switch (want) {
        case 0: ok = is_integer_type(t); break;
        case 1: ok = is_float_type(t); break;
        case 2: ok = types[t].kind == TY_PTR && is_char_type(types[t].elem); break;
        default: ok = is_ptr_type(t); break;
        }
        if (!ok) {
            snprintf(msg, sizeof(msg), "printf '%%%c' expects %s argument", conv, need);
            fail_at(c, line, msg);
            return;
        }
    }
}

/* ---- Function calls -------------------------------------------------- */

static int parse_call(Compiler *c, int index,FuncDef *f,int signature,Expr *e)
{
    int line = c->tok.line;
    advance(c); /* '(' */

    if (types[f->ret_type].kind == TY_STRUCT) {
        int tmp = alloc_temp(c, types[f->ret_type].size);
        emit_ab(c, OP_PUSH_ADDR, tmp, 1, line);
    }

    int nargs = 0;
    int argtype[MC_MAX_ARGS] = {0};
    int fmt_addr = -1;
    int fmt_index = f->native == NAT_PRINTF ? 0 : (f->native == NAT_SPRINTF || f->native == NAT_FPRINTF) ? 1 :
                    f->native == NAT_SNPRINTF ? 2 : -1;
    if (!tok_is_op(c, T_RPAREN)) {
        for (;;) {
            if (c->err)
                return 0;
            if (nargs >= MC_MAX_ARGS) {
                fail(c, "too many arguments");
                return 0;
            }
            if (nargs == fmt_index && c->tok.kind == TK_STR) fmt_addr = c->tok.str_addr;
            Expr a;
            if (!parse_assign(c, &a))
                return 0;
            rvalue(c, &a);
            argtype[nargs] = a.type;
            if (types[a.type].kind == TY_PTR) {
                if (nargs < f->nparams) {
                    int pt = f->param_type[nargs];
                    if (types[pt].kind == TY_PTR && !ptr_types_compatible(pt, a.type)) {
                        fail(c, "incompatible pointer argument or discarded const");
                        return 0;
                    }
                }
                else if ((f->native == NAT_SCANF || f->native == NAT_SSCANF || f->native == NAT_FSCANF) && is_const(types[a.type].elem)) {
                    fail(c, "scanf cannot write to const object");
                    return 0;
                }
            }
            if (nargs < f->nparams) {
                int pt = f->param_type[nargs];
                if ((types[pt].kind==TY_VA) != (types[a.type].kind==TY_VA)) {
                    fail(c,"va_list argument mismatch"); return 0;
                }
                if (types[pt].kind == TY_STRUCT) {
                    if (types[a.type].kind != TY_STRUCT) {
                        fail(c, "argument type mismatch");
                        return 0;
                    }
                }
                else if (types[a.type].kind == TY_STRUCT) {
                    fail(c, "argument type mismatch");
                    return 0;
                }
                else {
                    convert(c, &a, pt);
                }
            }
            else {
                int kind=types[a.type].kind;
                if (kind==TY_FLOAT) convert(c,&a,TY_DOUBLE);
                else if (kind==TY_CHAR || kind==TY_UCHAR || kind==TY_BOOL ||
                         kind==TY_SHORT || kind==TY_USHORT) convert(c,&a,TY_INT);
                else if (kind==TY_PTR) emit_ab(c,OP_CAST,0,VK_PTR,line);
                else if (kind==TY_STRUCT || kind==TY_VOID || kind==TY_VA) {
                    fail(c,"pass aggregates and va_list by pointer after ..."); return 0;
                }
            }
            nargs++;

            if (accept_op(c, T_COMMA))
                continue;
            break;
        }
    }
    expect_op(c, T_RPAREN, "')'");
    if (c->err)
        return 0;

    if (nargs < f->nparams) {
        fail(c, "too few arguments");
        return 0;
    }
    if (nargs > f->nparams && !f->variadic) {
        fail(c, "too many arguments");
        return 0;
    }

    if (fmt_index >= 0) {
        int ft = argtype[fmt_index];
        if (types[ft].kind != TY_PTR || !is_char_type(types[ft].elem)) {
            fail_at(c, line, "printf needs a format string as its first argument");
            return 0;
        }
        if (fmt_addr >= 0)
            check_printf_format(c, (const char *)c->p->data + fmt_addr, argtype + fmt_index,
                                nargs - fmt_index, line);
        if (c->err)
            return 0;
    }

    if (signature) {
        int tail=f->variadic ? 1+nargs-f->nparams : 0;
        int pc=emit_ab(c,OP_ICALL,signature,tail,line);
        if (!c->err) c->p->code[pc].size=nargs+(types[f->ret_type].kind==TY_STRUCT);
    }
    else if (f->native != NAT_NONE) {
        emit_ab(c, OP_NATIVE, f->native, nargs, line);
    }
    else {
        int tail=f->variadic ? 1+nargs-f->nparams : 0;
        if (f->entry < 0) {
            /* recursion, or a call to a function defined further down */
            if (ncall_patches >= MAX_CALLPATCH) {
                fail(c, "too many forward calls");
                return 0;
            }
            int pc = emit_ab(c, OP_CALL, 0, tail, line);
            call_patches[ncall_patches].pc = pc;
            call_patches[ncall_patches].func = index;
            ncall_patches++;
        }
        else {
            emit_ab(c, OP_CALL, f->entry, tail, line);
        }
    }

    e->type = f->ret_type;
    e->lval = 0;
    return 1;
}

/* ---- sizeof ---------------------------------------------------------- */

static int parse_sizeof_operand(Compiler *c, int *type_out)
{
    if (tok_is_op(c, T_LPAREN)) {
        LexState save = save_lex(c);
        advance(c);
        int t;
        if (try_parse_type_name(c, &t)) {
            if (!tok_is_op(c, T_RPAREN)) {
                fail(c, "expected ')' after the type name");
                return 0;
            }
            advance(c);
            *type_out = t;
            return 1;
        }
        restore_lex(c, save);
    }

    /* sizeof expression: parse it, then discard whatever was emitted */
    int ninstr = c->p->ninstr;
    int dsize = c->p->data_size;
    int nsy = nsyms;
    int fo = c->frame_off;
    Expr e;
    if (!parse_unary(c, &e))
        return 0;
    if (c->err)
        return 0;
    *type_out = e.type;
    c->p->ninstr = ninstr;
    c->p->data_size = dsize;
    nsyms = nsy;
    c->frame_off = fo;
    return 1;
}

/* ---- Primary expressions --------------------------------------------- */

/* stdarg operations need type names and writable lvalues, so parse them
   as intrinsics instead of evaluating their arguments like normal calls. */
static int parse_stdarg(Compiler *c,Expr *e,int op)
{
    int line=c->tok.line;
    advance(c);
    expect_op(c,T_LPAREN,"'('");
    Expr list;
    if (!parse_assign(c,&list)) return 0;
    if (!list.lval || is_const(list.type) || types[list.type].kind!=TY_VA) {
        fail(c,"expected a writable va_list"); return 0;
    }
    e->type=TY_VOID; e->lval=0;
    int want=0;
    if (op!=OP_VA_END) expect_op(c,T_COMMA,"','");
    if (op==OP_VA_START) {
        if (c->cur_func<0 || !funcs[c->cur_func].variadic) {
            fail(c,"va_start outside variadic function"); return 0;
        }
        FuncDef *f=&funcs[c->cur_func];
        Sym *s=c->tok.kind==TK_IDENT ? find_sym(c->tok.ident) : NULL;
        if (!s || s->kind!=SYM_VAR || s->is_global ||
            s->addr!=c->param_off[f->nparams-1]) {
            fail(c,"va_start requires the last fixed parameter"); return 0;
        }
        advance(c);
    } else if (op==OP_VA_COPY) {
        Expr from;
        if (!parse_assign(c,&from)) return 0;
        if (types[from.type].kind!=TY_VA) { fail(c,"va_copy expects va_list"); return 0; }
        rvalue(c,&from);
    } else if (op==OP_VA_ARG) {
        int t;
        if (!try_parse_type_name(c,&t)) { fail(c,"va_arg needs a type"); return 0; }
        int k=types[t].kind;
        if (k!=TY_INT && k!=TY_UINT && k!=TY_I64 && k!=TY_U64 && k!=TY_DOUBLE && k!=TY_PTR) {
            fail(c,"va_arg expects int, unsigned, double or pointer after promotion");
            return 0;
        }
        e->type=t; want=vk_of(t);
    }
    expect_op(c,T_RPAREN,"')'");
    emit_ab(c,op,0,want,line);
    return !c->err;
}

static int native_expression(Compiler *c,int index,Expr *e);

static int parse_primary(Compiler *c, Expr *e)
{
    if (!c->err && included[HDR_VA]) {
        if (is_kw(c,"va_start")) return parse_stdarg(c,e,OP_VA_START);
        if (is_kw(c,"va_arg")) return parse_stdarg(c,e,OP_VA_ARG);
        if (is_kw(c,"va_copy")) return parse_stdarg(c,e,OP_VA_COPY);
        if (is_kw(c,"va_end")) return parse_stdarg(c,e,OP_VA_END);
    }
    if (c->err)
        return 0;
    int line = c->tok.line;

    if (c->tok.kind == TK_NUM) {
        if (c->tok.wide) {
            int addr=data_alloc(c,8,4);
            if (c->err) return 0;
            memcpy(c->p->data+addr,&c->tok.num,8);
            emit_ab(c,OP_PUSH_CONST,addr,c->tok.is_unsigned ? LK_U64 : LK_I64,line);
            e->type=c->tok.is_unsigned ? TY_U64 : TY_I64;
        } else if (c->tok.is_unsigned) {
            emit_push_u(c, (uint32_t)c->tok.num, line);
            e->type = TY_UINT;
        }
        else {
            emit_push(c, c->tok.num, line);
            e->type = TY_INT;
        }
        e->lval = 0;
        advance(c);
        return 1;
    }

    if (c->tok.kind == TK_FNUM) {
        int addr = data_alloc(c, 8, 4);
        if (c->err)
            return 0;
        double d = c->tok.fnum;
        memcpy(c->p->data + addr, &d, 8);
        emit_ab(c, OP_PUSH_CONST, addr, LK_F64, line);
        e->type = TY_DOUBLE;
        e->lval = 0;
        advance(c);
        return 1;
    }

    if (c->tok.kind == TK_CHAR) {
        emit_push(c, c->tok.num, line);
        e->type = TY_INT;
        e->lval = 0;
        advance(c);
        return 1;
    }

    if (c->tok.kind == TK_STR) {
        emit_a(c, OP_PUSH_STR, c->tok.str_addr, line);
        e->type = type_array(c, TY_CHAR, c->tok.str_bytes);
        e->lval = 1; /* rvalue() handles decay except under sizeof and & */
        advance(c);
        return 1;
    }

    if (c->tok.kind == TK_IDENT) {
        if (included[HDR_DEF] && !strcmp(c->tok.ident,"offsetof")) {
            int off=parse_offset(c);
            emit_push(c,off,line); e->type=TY_INT; e->lval=0; return !c->err;
        }
        if (strcmp(c->tok.ident, "NULL") == 0) {
            emit_push(c, 0, line);
            e->type = type_ptr(c, TY_VOID);
            e->lval = 0;
            advance(c);
            return 1;
        }
        if (strcmp(c->tok.ident, "sizeof") == 0) {
            advance(c);
            int t = TY_INT;
            if (!parse_sizeof_operand(c, &t))
                return 0;
            emit_push(c, types[t].size, line);
            e->type = TY_INT;
            e->lval = 0;
            return 1;
        }

        Sym *s = find_sym(c->tok.ident);
        if (!s) {
            int i=native_index(c->tok.ident);
            if (i>=0) return native_expression(c,i,e);
            fail(c, "undeclared identifier");
            return 0;
        }
        if (s->kind == SYM_NUMBER) {
            emit_push(c,s->addr,line); e->type = TY_INT; e->lval = 0;
            advance(c); return 1;
        }
        if (s->kind == SYM_ALIAS) { fail(c,"expected expression"); return 0; }
        if (s->kind == SYM_VAR && s->func == -2) s->func = -3;
        if (s->kind == SYM_FUNC) {
            advance(c);
            if (!tok_is_op(c, T_LPAREN)) {
                e->type=address_type(c,s->func);
                e->lval=0;
                emit_push(c,(int)MC_FN_BASE+s->func,line);
                return !c->err;
            }
            return parse_call(c,s->func,&funcs[s->func],0,e);
        }
        emit_ab(c, OP_PUSH_ADDR, s->addr, s->is_global ? 0 : 1, line);
        e->type = s->type;
        e->lval = 1;
        advance(c);
        return 1;
    }

    if (tok_is_op(c, T_LPAREN)) {
        advance(c);
        if (!parse_expression(c, e))
            return 0;
        expect_op(c, T_RPAREN, "')'");
        return !c->err;
    }

    fail(c, "expected an expression");
    return 0;
}

/* ---- Postfix expressions --------------------------------------------- */

static int indirect_call(Compiler *c,Expr *e)
{
    rvalue(c,e);
    if (!function_pointer(e->type)) { fail(c,"expected function pointer"); return 0; }
    int sig=types[e->type].elem;
    FuncDef prototype={0};
    prototype.ret_type=types[sig].elem;
    prototype.variadic=types[sig].sidx;
    for (int p=types[sig].count;p>=0;p=types[p].count)
        prototype.param_type[prototype.nparams++]=types[p].elem;
    return parse_call(c,-1,&prototype,sig,e);
}

static int parse_postfix(Compiler *c, Expr *e)
{
    if (!parse_primary(c, e))
        return 0;

    for (;;) {
        if (c->err)
            return 0;
        int line = c->tok.line;

        if (tok_is_op(c,T_LPAREN)) {
            if (!indirect_call(c,e)) return 0;
            continue;
        }
        if (tok_is_op(c, T_LBRACKET)) {
            advance(c);
            rvalue(c, e);
            if (function_pointer(e->type)) {fail(c,"cannot index a function"); return 0;}
            if (!is_ptr_type(e->type)) {
                fail(c, "subscripted value is not an array or pointer");
                return 0;
            }
            int et = types[e->type].elem;
            Expr idx;
            if (!parse_expression(c, &idx))
                return 0;
            expect_op(c, T_RBRACKET, "']'");
            if (c->err)
                return 0;
            rvalue(c, &idx);
            if (!is_integer_type(idx.type)) {
                fail(c, "array subscript is not an integer");
                return 0;
            }
            convert(c, &idx, TY_INT);
            emit_push(c, types[et].size, line);
            emit(c, OP_MUL, line);
            emit(c, OP_ADD, line);
            e->type = et;
            e->lval = 1;
            continue;
        }

        if (tok_is_op(c, T_DOT) || tok_is_op(c, T_ARROW)) {
            int arrow = tok_is_op(c, T_ARROW);
            advance(c);
            if (c->tok.kind != TK_IDENT) {
                fail(c, "expected a member name");
                return 0;
            }
            char name[MC_MAX_NAME];
            strncpy(name, c->tok.ident, MC_MAX_NAME - 1);
            name[MC_MAX_NAME - 1] = 0;
            advance(c);

            if (arrow) {
                rvalue(c, e);
                if (types[e->type].kind != TY_PTR ||
                    types[types[e->type].elem].kind != TY_STRUCT) {
                    fail(c, "'->' requires a pointer to a struct");
                    return 0;
                }
                e->type = types[e->type].elem;
                e->lval = 1;
            }
            if (types[e->type].kind != TY_STRUCT) {
                fail(c, "member access requires a struct");
                return 0;
            }
            if (!e->lval)
                e->lval = 1;   /* a struct value is represented by its address */
            int sidx = types[e->type].sidx;
            if (!structs[sidx].complete) {
                fail(c, "member access on an incomplete struct");
                return 0;
            }
            int fi = find_field(sidx, name);
            if (fi < 0) {
                fail(c, "no such member");
                return 0;
            }
            if (fields[fi].offset != 0) {
                emit_push(c, fields[fi].offset, line);
                emit(c, OP_ADD, line);
            }
            e->type = is_const(e->type) ? qualify(c, fields[fi].type) : fields[fi].type;
            e->lval = 1;
            continue;
        }

        if (tok_is_op(c, T_INC) || tok_is_op(c, T_DEC)) {
            int dec = tok_is_op(c, T_DEC);
            advance(c);
            if (!e->lval) {
                fail(c, "'++' and '--' require an lvalue");
                return 0;
            }
            int k = types[e->type].kind;
            if (k == TY_STRUCT || k == TY_ARRAY || k == TY_VOID || function_pointer(e->type)) {
                fail(c, "'++' and '--' require a scalar");
                return 0;
            }
            if (is_const(e->type)) { fail_at(c,line,"cannot modify const object"); return 0; }
            int delta = (k == TY_PTR) ? types[types[e->type].elem].size : 1;
            if (dec)
                delta = -delta;
            int pc = emit_ab(c, OP_INC, 0, lk_of(e->type) | 128, line);
            set_imm(c, pc, delta);
            e->lval = 0;
            continue;
        }

        return 1;
    }
}

/* ---- Unary expressions ----------------------------------------------- */

static int parse_unary(Compiler *c, Expr *e)
{
    if (c->err)
        return 0;
    int line = c->tok.line;

    if (tok_is_op(c, T_INC) || tok_is_op(c, T_DEC)) {
        int dec = tok_is_op(c, T_DEC);
        advance(c);
        if (!parse_unary(c, e))
            return 0;
        if (!e->lval) {
            fail(c, "'++' and '--' require an lvalue");
            return 0;
        }
        int k = types[e->type].kind;
        if (k == TY_STRUCT || k == TY_ARRAY || k == TY_VOID || function_pointer(e->type)) {
            fail(c, "'++' and '--' require a scalar");
            return 0;
        }
        if (is_const(e->type)) { fail_at(c,line,"cannot modify const object"); return 0; }
        int delta = (k == TY_PTR) ? types[types[e->type].elem].size : 1;
        if (dec)
            delta = -delta;
        int pc = emit_ab(c, OP_INC, 0, lk_of(e->type), line);
        set_imm(c, pc, delta);
        e->lval = 0;
        return 1;
    }

    if (tok_is_op(c, T_AMP)) {
        advance(c);
        if (!parse_unary(c, e))
            return 0;
        if (!e->lval && function_pointer(e->type)) return 1;
        if (!e->lval) {
            fail(c, "cannot take the address of an rvalue");
            return 0;
        }
        if (types[e->type].kind == TY_ARRAY)
            e->type = type_ptr(c, types[e->type].elem);
        else
            e->type = type_ptr(c, e->type);
        e->lval = 0;
        return 1;
    }

    if (tok_is_op(c, T_STAR)) {
        advance(c);
        if (!parse_unary(c, e))
            return 0;
        rvalue(c, e);
        if (types[e->type].kind != TY_PTR) {
            fail(c, "cannot dereference a value that is not a pointer");
            return 0;
        }
        int et = types[e->type].elem;
        if (types[et].kind==TY_FUNCTION) return 1;
        if (types[et].kind == TY_VOID) {
            fail(c, "cannot dereference a void pointer");
            return 0;
        }
        e->type = et;
        e->lval = 1;
        return 1;
    }

    if (tok_is_op(c, T_PLUS)) {
        advance(c);
        if (!parse_unary(c, e))
            return 0;
        rvalue(c, e);
        if (!is_arith_type(e->type)) {
            fail(c, "unary '+' requires a number");
            return 0;
        }
        e->type = promote_type(e->type);
        return 1;
    }

    if (tok_is_op(c, T_MINUS)) {
        int at=c->p->ninstr;
        advance(c);
        if (!parse_unary(c, e))
            return 0;
        rvalue(c, e);
        if (!is_arith_type(e->type)) {
            fail(c, "unary '-' requires a number");
            return 0;
        }
        e->type = promote_type(e->type);
        if (c->p->ninstr==at+1 && (c->p->code[at].op==OP_PUSH || c->p->code[at].op==OP_PUSH_U)) {
            McInstr *k=&c->p->code[at];
            k->imm=(int32_t)(0u-(uint32_t)k->imm);
        } else emit(c, OP_NEG, line);
        return 1;
    }

    if (tok_is_op(c, T_NOT)) {
        int at=c->p->ninstr;
        advance(c);
        if (!parse_unary(c, e))
            return 0;
        rvalue(c, e);
        if (types[e->type].kind == TY_STRUCT) {
            fail(c, "'!' requires a scalar");
            return 0;
        }
        if (c->p->ninstr==at+1 && (c->p->code[at].op==OP_PUSH || c->p->code[at].op==OP_PUSH_U)) {
            McInstr *k=&c->p->code[at];
            k->op=OP_PUSH; k->imm=!k->imm;
        } else emit(c, OP_NOT, line);
        e->type = TY_INT;
        e->lval = 0;
        return 1;
    }

    if (tok_is_op(c, T_TILDE)) {
        int at=c->p->ninstr;
        advance(c);
        if (!parse_unary(c, e))
            return 0;
        rvalue(c, e);
        if (!is_integer_type(e->type)) {
            fail(c, "'~' requires an integer operand");
            return 0;
        }
        e->type = promote_type(e->type);
        if (c->p->ninstr==at+1 && (c->p->code[at].op==OP_PUSH || c->p->code[at].op==OP_PUSH_U)) {
            McInstr *k=&c->p->code[at];
            k->imm=~k->imm;
        } else emit(c, OP_BITNOT, line);
        e->lval = 0;
        return 1;
    }

    if (tok_is_op(c, T_LPAREN)) {
        LexState save = save_lex(c);
        advance(c);
        int t;
        if (try_parse_type_name(c, &t)) {
            expect_op(c, T_RPAREN, "')'");
            if (c->err)
                return 0;
            if (!parse_unary(c, e))
                return 0;
            rvalue(c, e);
            if (types[t].kind == TY_STRUCT || types[t].kind == TY_VOID) {
                fail(c, "invalid cast target type");
                return 0;
            }
            if (types[e->type].kind == TY_STRUCT) {
                fail(c, "cannot cast a struct");
                return 0;
            }
            int from = vk_of(e->type);
            int to = cast_kind(t);
            if (from != to)
                emit_ab(c, OP_CAST, 0, to, line);
            e->type = t;
            e->lval = 0;
            return 1;
        }
        restore_lex(c, save);
    }

    return parse_postfix(c, e);
}

/* ---- Binary and conditional expressions ------------------------------ */

static int bin_prec(int op)
{
    switch (op) {
    case T_STAR:
    case T_SLASH:
    case T_PERCENT: return 10;
    case T_PLUS:
    case T_MINUS: return 9;
    case T_SHL:
    case T_SHR: return 8;
    case T_LT:
    case T_LE:
    case T_GT:
    case T_GE: return 7;
    case T_EQ:
    case T_NE: return 6;
    case T_AMP: return 5;
    case T_CARET: return 4;
    case T_PIPE: return 3;
    case T_ANDAND: return 2;
    case T_OROR: return 1;
    default: return -1;
    }
}

static int literal_value(const McInstr *i)
{
    return i->op==OP_PUSH || i->op==OP_PUSH_U ||
           (i->op==OP_PUSH_CONST && i->b==LK_F64);
}

static double literal_double(Compiler *c,McInstr i)
{
    if (i.op==OP_PUSH) return (double)i.imm;
    if (i.op==OP_PUSH_U) return (double)(uint32_t)i.imm;
    double d;
    memcpy(&d,c->p->data+i.a,8);
    return d;
}

/* Avoid post-link rewriting: jumps, source stops and pending patches never
   enter either operand when each emitted exactly one literal instruction. */
static int fold_pair(Compiler *c,int start,int middle,int op,Expr *left,int rt)
{
    if (c->err || middle!=start+1 || c->p->ninstr!=middle+1 ||
        !is_arith_type(left->type) || !is_arith_type(rt)) return 0;
    McInstr *a=&c->p->code[start], b=c->p->code[middle];
    if (!literal_value(a) || !literal_value(&b)) return 0;
    int t=arith_type(left->type,rt);
    if (a->op==OP_PUSH_CONST || b.op==OP_PUSH_CONST) {
        double x=literal_double(c,*a), y=literal_double(c,b), d;
        switch (op) {
        case T_PLUS:d=x+y;break;
        case T_MINUS:d=x-y;break;
        case T_STAR:d=x*y;break;
        case T_SLASH:if (y==0.0) return 0; d=x/y;break;
        default:return 0;
        }
        if (a->op!=OP_PUSH_CONST) *a=b;
        else if (b.op==OP_PUSH_CONST && b.a+8==c->p->data_size)
            c->p->data_size-=8;
        memcpy(c->p->data+a->a,&d,8);
    } else {
        uint32_t x=(uint32_t)a->imm, y=(uint32_t)b.imm, z;
        int u=t==TY_UINT, cmp=0;
        int64_t sx=u ? (int64_t)x : (int64_t)a->imm;
        int64_t sy=u ? (int64_t)y : (int64_t)b.imm;
        switch (op) {
        case T_PLUS:z=x+y;break;
        case T_MINUS:z=x-y;break;
        case T_STAR:z=x*y;break;
        case T_SLASH:if (!y) return 0; z=(uint32_t)(sx/sy);break;
        case T_PERCENT:if (!y) return 0; z=(uint32_t)(sx%sy);break;
        case T_AMP:z=x&y;break;
        case T_PIPE:z=x|y;break;
        case T_CARET:z=x^y;break;
        case T_SHL:case T_SHR:
            if (y>=32) return 0;
            t=promote_type(left->type);
            z=op==T_SHL ? x<<y : t==TY_UINT ? x>>y : (uint32_t)(a->imm>>y);
            break;
        case T_EQ:cmp=1;z=x==y;break;
        case T_NE:cmp=1;z=x!=y;break;
        case T_LT:cmp=1;z=sx<sy;break;
        case T_GT:cmp=1;z=sx>sy;break;
        case T_LE:cmp=1;z=sx<=sy;break;
        case T_GE:cmp=1;z=sx>=sy;break;
        default:return 0;
        }
        if (cmp) t=TY_INT;
        a->op=t==TY_UINT ? OP_PUSH_U : OP_PUSH;
        a->imm=(int32_t)z;
    }
    c->p->ninstr--;
    left->type=t; left->lval=0;
    return 1;
}

static int parse_binary(Compiler *c, Expr *e, int minprec)
{
    int start=c->p->ninstr;
    if (!parse_unary(c, e))
        return 0;

    while (!c->err) {
        if (c->tok.kind != TK_OP)
            break;
        int op = c->tok.op;
        int prec = bin_prec(op);
        if (prec < 0 || prec < minprec)
            break;
        int line = c->tok.line;
        advance(c);

        if (op == T_ANDAND || op == T_OROR) {
            rvalue(c, e);
            if (types[e->type].kind == TY_STRUCT) {
                fail(c, "invalid operand for a logical operator");
                return 0;
            }
            emit(c, OP_DUP, line);
            int jshort = emit_a(c, (op == T_ANDAND) ? OP_JZ : OP_JNZ, 0, line);
            emit(c, OP_POP, line);
            Expr rhs;
            if (!parse_binary(c, &rhs, prec + 1))
                return 0;
            rvalue(c, &rhs);
            if (types[rhs.type].kind == TY_STRUCT) {
                fail(c, "invalid operand for a logical operator");
                return 0;
            }
            /* Test truth before any narrowing conversion. */
            emit(c, OP_NOT, line);
            emit(c, OP_NOT, line);
            int jend = emit_a(c, OP_JMP, 0, line);
            patch_jump(c, jshort, c->p->ninstr);
            emit(c, OP_POP, line);
            emit_push(c, (op == T_ANDAND) ? 0 : 1, line);
            patch_jump(c, jend, c->p->ninstr);
            e->type = TY_INT;
            e->lval = 0;
            continue;
        }

        rvalue(c, e);
        int middle=c->p->ninstr;
        Expr rhs;
        if (!parse_binary(c, &rhs, prec + 1))
            return 0;
        rvalue(c, &rhs);
        int lt = e->type;
        int rt = rhs.type;
        if (fold_pair(c,start,middle,op,e,rt)) continue;

        if (op == T_PLUS || op == T_MINUS) {
            if (function_pointer(lt) || function_pointer(rt)) {
                fail(c,"function pointer arithmetic"); return 0;
            }
            if (is_ptr_type(lt) && is_integer_type(rt)) {
                int et = types[lt].elem;
                convert(c, &rhs, TY_INT);
                emit_push(c, types[et].size, line);
                emit(c, OP_MUL, line);
                emit(c, (op == T_PLUS) ? OP_ADD : OP_SUB, line);
                e->type = (types[lt].kind == TY_ARRAY) ? type_ptr(c, et) : lt;
                e->lval = 0;
                continue;
            }
            if (op == T_PLUS && is_integer_type(lt) && is_ptr_type(rt)) {
                int et = types[rt].elem;
                /* The pointer sits below the integer; swap so the scaled
                   integer is what gets added to it. */
                emit(c, OP_SWAP, line);
                convert(c, e, TY_INT);
                emit_push(c, types[et].size, line);
                emit(c, OP_MUL, line);
                emit(c, OP_ADD, line);
                e->type = (types[rt].kind == TY_ARRAY) ? type_ptr(c, et) : rt;
                e->lval = 0;
                continue;
            }
            if (op == T_MINUS && is_ptr_type(lt) && is_ptr_type(rt)) {
                int esz = types[types[lt].elem].size;
                /* Both operands are VK_PTR, so the subtraction is unsigned;
                   cast the difference before dividing, otherwise a negative
                   one is divided as 2^32-4. */
                emit(c, OP_SUB, line);
                emit_ab(c, OP_CAST, 0, VK_INT, line);
                emit_push(c, esz, line);
                emit(c, OP_DIV, line);
                e->type = TY_INT;
                e->lval = 0;
                continue;
            }
        }

        if (op == T_LT || op == T_LE || op == T_GT || op == T_GE || op == T_EQ || op == T_NE) {
            if (types[lt].kind == TY_STRUCT || types[rt].kind == TY_STRUCT) {
                fail(c, "cannot compare structs");
                return 0;
            }
            if (is_ptr_type(lt) || is_ptr_type(rt)) {
                convert(c, e, TY_INT);
                convert(c, &rhs, TY_INT);
            }
            else {
                int t = arith_type(lt, rt);
                convert(c, e, t);
                convert(c, &rhs, t);
            }
            int opc;
            switch (op) {
            case T_LT: opc = OP_LT; break;
            case T_LE: opc = OP_LE; break;
            case T_GT: opc = OP_GT; break;
            case T_GE: opc = OP_GE; break;
            case T_EQ: opc = OP_EQ; break;
            default: opc = OP_NE; break;
            }
            emit(c, opc, line);
            e->type = TY_INT;
            e->lval = 0;
            continue;
        }

        if (op == T_AMP || op == T_PIPE || op == T_CARET || op == T_SHL || op == T_SHR) {
            if (!is_integer_type(lt) || !is_integer_type(rt)) {
                fail(c, "bitwise operators require integer operands");
                return 0;
            }
            if (op == T_SHL || op == T_SHR) {
                /* The result type of a shift is the promoted left operand. */
                int t = promote_type(lt);
                convert(c, e, t);
                convert(c, &rhs, TY_INT);
                emit(c, (op == T_SHL) ? OP_SHL : OP_SHR, line);
                e->type = t;
            }
            else {
                int t = arith_type(lt, rt);
                convert(c, e, t);
                convert(c, &rhs, t);
                int opc;
                switch (op) {
                case T_AMP: opc = OP_AND; break;
                case T_PIPE: opc = OP_OR; break;
                default: opc = OP_XOR; break;
                }
                emit(c, opc, line);
                e->type = t;
            }
            e->lval = 0;
            continue;
        }

        if (types[lt].kind == TY_STRUCT || types[rt].kind == TY_STRUCT) {
            fail(c, "invalid operands");
            return 0;
        }
        if (!is_arith_type(lt) || !is_arith_type(rt)) {
            fail(c, "invalid operands");
            return 0;
        }
        if (op == T_PERCENT && (is_float_type(lt) || is_float_type(rt))) {
            fail(c, "'%' requires integer operands");
            return 0;
        }
        int t = arith_type(lt, rt);
        convert(c, e, t);
        convert(c, &rhs, t);
        int opc;
        switch (op) {
        case T_PLUS: opc = OP_ADD; break;
        case T_MINUS: opc = OP_SUB; break;
        case T_STAR: opc = OP_MUL; break;
        case T_SLASH: opc = OP_DIV; break;
        default: opc = OP_MOD; break;
        }
        emit(c, opc, line);
        e->type = t;
        e->lval = 0;
    }

    return !c->err;
}

static int parse_cond(Compiler *c, Expr *e)
{
    if (!parse_binary(c, e, 1))
        return 0;
    if (!tok_is_op(c, T_QUESTION))
        return 1;

    int line = c->tok.line;
    advance(c);

    rvalue(c, e);
    if (types[e->type].kind == TY_STRUCT) {
        fail(c, "invalid condition");
        return 0;
    }
    int jfalse = emit_a(c, OP_JZ, 0, line);

    Expr a;
    if (!parse_expression(c, &a))
        return 0;
    rvalue(c, &a);
    expect_op(c, T_COLON, "':'");
    if (c->err)
        return 0;
    int cast_a = emit(c, OP_NOP, line);
    int jend = emit_a(c, OP_JMP, 0, line);

    patch_jump(c, jfalse, c->p->ninstr);

    Expr b;
    if (!parse_cond(c, &b))
        return 0;
    rvalue(c, &b);
    int cast_b = emit(c, OP_NOP, line);
    patch_jump(c, jend, c->p->ninstr);

    int t;
    if (types[a.type].kind == TY_STRUCT || types[b.type].kind == TY_STRUCT) {
        if (types[a.type].kind == TY_STRUCT && a.type == b.type) {
            t = a.type;
        }
        else {
            fail(c, "incompatible types in '?:'");
            return 0;
        }
    }
    else if (is_ptr_type(a.type) || is_ptr_type(b.type)) {
        t = is_ptr_type(a.type) ? a.type : b.type;
        if (is_ptr_type(b.type) && is_const(types[b.type].elem))
            t = type_ptr(c,qualify(c,types[t].elem));
        if (types[t].kind == TY_ARRAY)
            t = type_ptr(c, types[t].elem);
    }
    else {
        t = arith_type(a.type, b.type);
    }

    patch_cast(c, cast_a, vk_of(a.type), vk_of(t));
    patch_cast(c, cast_b, vk_of(b.type), vk_of(t));

    e->type = t;
    e->lval = 0;
    return 1;
}

/* ---- Assignment and comma -------------------------------------------- */

static int parse_assign(Compiler *c, Expr *e)
{
    if (!parse_cond(c, e))
        return 0;
    if (c->err)
        return 0;

    int op;
    if (tok_is_op(c, T_ASSIGN)) op = T_ASSIGN;
    else if (tok_is_op(c, T_PLUSEQ)) op = T_PLUSEQ;
    else if (tok_is_op(c, T_MINUSEQ)) op = T_MINUSEQ;
    else if (tok_is_op(c, T_STAREQ)) op = T_STAREQ;
    else if (tok_is_op(c, T_SLASHEQ)) op = T_SLASHEQ;
    else if (tok_is_op(c, T_PERCENTEQ)) op = T_PERCENTEQ;
    else return 1;

    int line = c->tok.line;
    if (!e->lval) {
        fail(c, "assignment requires an lvalue");
        return 0;
    }
    int lt = e->type;
    if (readonly_object(lt)) {
        fail_at(c,line,"cannot assign to const object");
        return 0;
    }
    int lkind = types[lt].kind;
    if (lkind == TY_ARRAY) {
        fail(c, "cannot assign to an array");
        return 0;
    }
    if (lkind == TY_VOID) {
        fail(c, "cannot assign to void");
        return 0;
    }
    advance(c);

    /* The address of the assignment target is already on the stack, so the
       left operand has to be loaded before the right operand emits anything. */
    int cast_val = -1;
    if (op!=T_ASSIGN && function_pointer(lt)) {fail(c,"function pointer arithmetic");return 0;}
    if (op != T_ASSIGN) {
        emit(c, OP_DUP, line);
        emit_ab(c, OP_LOAD, 0, lk_of(lt), line);
        cast_val = emit(c, OP_NOP, line);
    }

    int rhs_null = ahead_is_null_constant(c);
    Expr rhs;
    if (!parse_assign(c, &rhs))
        return 0;

    if (op == T_ASSIGN) {
        rvalue(c, &rhs);
        if (!check_assign(c, lt, rhs.type, line, rhs_null, "assignment"))
            return 0;
        if (lkind == TY_STRUCT) {
            emit_imm(c, OP_COPY, types[lt].size, line);
        }
        else {
            convert(c, &rhs, lt);
            emit_ab(c, OP_STORE, 0, lk_of(lt), line);
        }
        e->type = lt;
        e->lval = 0;
        return 1;
    }

    if (lkind == TY_STRUCT) {
        fail(c, "invalid compound assignment");
        return 0;
    }

    int aop;
    switch (op) {
    case T_PLUSEQ: aop = T_PLUS; break;
    case T_MINUSEQ: aop = T_MINUS; break;
    case T_STAREQ: aop = T_STAR; break;
    case T_SLASHEQ: aop = T_SLASH; break;
    default: aop = T_PERCENT; break;
    }

    /* [addr] -> [addr, value] with a placeholder for the conversion */
    rvalue(c, &rhs);
    int rt = rhs.type;
    int restype;
    int scale = 0;

    if (lkind == TY_PTR) {
        if (!is_integer_type(rt)) {
            fail(c, "invalid operands for a compound assignment");
            return 0;
        }
        scale = types[types[lt].elem].size;
        restype = lt;
    }
    else if (is_arith_type(lt)) {
        if (!is_arith_type(rt)) {
            fail(c, "invalid operands for a compound assignment");
            return 0;
        }
        if (aop == T_PERCENT && (is_float_type(lt) || is_float_type(rt))) {
            fail(c, "'%' requires integer operands");
            return 0;
        }
        restype = arith_type(lt, rt);
    }
    else {
        fail(c, "invalid compound assignment");
        return 0;
    }

    patch_cast(c, cast_val, lk_kind(lk_of(lt)), vk_of(restype));

    if (scale > 0) {
        convert(c, &rhs, TY_INT);
        emit_push(c, scale, line);
        emit(c, OP_MUL, line);
    }
    else {
        convert(c, &rhs, restype);
    }

    int opc;
    switch (aop) {
    case T_PLUS: opc = OP_ADD; break;
    case T_MINUS: opc = OP_SUB; break;
    case T_STAR: opc = OP_MUL; break;
    case T_SLASH: opc = OP_DIV; break;
    default: opc = OP_MOD; break;
    }
    emit(c, opc, line);

    int cast_res = emit(c, OP_NOP, line);
    patch_cast(c, cast_res, vk_of(restype), cast_kind(lt));
    emit_ab(c, OP_STORE, 0, lk_of(lt), line);

    e->type = lt;
    e->lval = 0;
    return 1;
}

static int parse_expression(Compiler *c, Expr *e)
{
    if (!parse_assign(c, e))
        return 0;
    while (!c->err && tok_is_op(c, T_COMMA)) {
        int line = c->tok.line;
        advance(c);
        rvalue(c, e);
        emit(c, OP_POP, line);
        Expr next;
        if (!parse_assign(c, &next))
            return 0;
        *e = next;
    }
    return !c->err;
}

/* ---- Initialisers ---------------------------------------------------- */

/* Counts the top level items of a brace group; the current token must be '{'. */
static int count_init_elements(Compiler *c)
{
    const char *s = c->src;
    int i = c->tok.start;
    int depth = 0;
    int count = 0;
    int pending = 1;
    int in_str = 0;

    for (; s[i]; i++) {
        char ch = s[i];
        if (in_str) {
            if (ch == '\\') {
                i++;
                continue;
            }
            if (ch == '"')
                in_str = 0;
            continue;
        }
        if (ch == '{') {
            if (depth == 0) {
                depth = 1;
                continue;
            }
            if (depth == 1 && pending) {
                count++;
                pending = 0;
            }
            depth++;
            continue;
        }
        if (ch == '}') {
            depth--;
            if (depth == 0)
                break;
            continue;
        }
        if (depth != 1)
            continue;
        if (ch == ',') {
            pending = 1;
            continue;
        }
        if (ch == '"') {
            in_str = 1;
            if (pending) {
                count++;
                pending = 0;
            }
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')
            continue;
        if (pending) {
            count++;
            pending = 0;
        }
    }
    return count;
}

static void write_const(Compiler *c, int type, int addr, const CVal *cv)
{
    if (c->err)
        return;
    int sz = types[type].size;
    if (addr < 0 || addr + sz > MC_DATA_MAX) {
        fail(c, "initialiser does not fit in static data");
        return;
    }

    uint8_t *p = c->p->data + addr;
    double d = (cv->kind == CV_FLOAT) ? cv->f : (double)cv->i;
    int32_t iv = cv->kind == CV_FLOAT ?
        (d >= INT32_MIN && d <= INT32_MAX ? (int32_t)d : 0) : cv->i;

    switch (types[type].kind) {
    case TY_I64: case TY_U64: {
        uint64_t q=(uint64_t)cv->i;
        if (cv->kind==CV_FLOAT) {
            if (!(d>=-0x1p63 && d<0x1p64)) { fail(c,"integer overflow"); return; }
            q=d<0 ? (uint64_t)(int64_t)d : (uint64_t)d;
        }
        memcpy(p,&q,8); break;
    }
    case TY_SHORT: case TY_USHORT: {
        uint16_t w = (uint16_t)iv;
        memcpy(p,&w,2);
        break;
    }
    case TY_BOOL: p[0] = d != 0; break;
    case TY_CHAR:
    case TY_UCHAR:
        p[0] = (uint8_t)iv;
        break;
    case TY_INT: {
        int32_t v = iv;
        memcpy(p, &v, 4);
        break;
    }
    case TY_UINT: {
        uint32_t v = (uint32_t)iv;
        memcpy(p, &v, 4);
        break;
    }
    case TY_FLOAT: {
        float f = (float)d;
        memcpy(p, &f, 4);
        break;
    }
    case TY_DOUBLE: {
        double v = d;
        memcpy(p, &v, 8);
        break;
    }
    case TY_PTR:
    case TY_ARRAY: {
        int32_t v = (cv->kind == CV_ADDR) ? cv->addr : iv;
        memcpy(p, &v, 4);
        break;
    }
    default:
        fail(c, "invalid static initialiser");
        break;
    }
}

static void init_global_elements(Compiler *c, int type, int addr);

static void init_global(Compiler *c, int type, int addr)
{
    if (c->err)
        return;
    int line = c->tok.line;
    int k = types[type].kind;

    if (k == TY_ARRAY || k == TY_STRUCT) {
        if (c->tok.kind == TK_STR && is_char_array(type)) {
            int n = c->tok.str_bytes;
            if (types[type].count >= 0 && n > types[type].count) {
                fail(c, "string literal is too long for the array");
                return;
            }
            memcpy(c->p->data + addr, c->p->data + c->tok.str_addr, (size_t)n);
            advance(c);
            return;
        }
        if (!tok_is_op(c, T_LBRACE)) {
            fail(c, "expected '{' in the initialiser");
            return;
        }
        advance(c);
        init_global_elements(c, type, addr);
        expect_op(c, T_RBRACE, "'}'");
        return;
    }

    CVal cv;
    if (!const_expr(c, &cv))
        return;
    if (!check_const_init(c, type, &cv, line))
        return;
    write_const(c, type, addr, &cv);
}

static void init_global_elements(Compiler *c, int type, int addr)
{
    int k = types[type].kind;

    if (k == TY_ARRAY) {
        int et = types[type].elem;
        int esz = types[et].size;
        int max = types[type].count;
        int i = 0;
        while (!c->err && !tok_is_op(c, T_RBRACE)) {
            if (accept_op(c,T_LBRACKET)) {
                CVal idx;
                if (!const_expr(c,&idx)) return;
                if (idx.kind != CV_INT || idx.i < 0) { fail(c,"invalid index"); return; }
                i = idx.i;
                expect_op(c,T_RBRACKET,"']'");
                expect_op(c,T_ASSIGN,"'='");
            }
            if (max >= 0 && i >= max) {
                fail(c, "too many initialisers");
                return;
            }
            int eaddr = addr + i * esz;
            if (tok_is_op(c, T_LBRACE)) {
                advance(c);
                if (types[et].kind == TY_ARRAY || types[et].kind == TY_STRUCT)
                    init_global_elements(c, et, eaddr);
                else
                    init_global(c, et, eaddr);
                expect_op(c, T_RBRACE, "'}'");
            }
            else {
                init_global(c, et, eaddr);
            }
            i++;
            if (!accept_op(c, T_COMMA))
                break;
        }
        return;
    }

    if (k == TY_STRUCT) {
        StructDef *sd = &structs[types[type].sidx];
        int i = 0;
        while (!c->err && !tok_is_op(c, T_RBRACE)) {
            int designated = accept_op(c,T_DOT);
            if (designated) {
                if (c->tok.kind != TK_IDENT) { fail(c,"expected member"); return; }
                int fi = find_field(types[type].sidx,c->tok.ident);
                if (fi < 0) { fail(c,"unknown member"); return; }
                i = fi - sd->first_field;
                advance(c);
                expect_op(c,T_ASSIGN,"'='");
            }
            if (i >= sd->nfields || (sd->is_union && i && !designated)) {
                fail(c, "too many initialisers");
                return;
            }
            FieldDef *f = &fields[sd->first_field + i];
            int faddr = addr + f->offset;
            if (tok_is_op(c, T_LBRACE)) {
                advance(c);
                if (types[f->type].kind == TY_ARRAY || types[f->type].kind == TY_STRUCT)
                    init_global_elements(c, f->type, faddr);
                else
                    init_global(c, f->type, faddr);
                expect_op(c, T_RBRACE, "'}'");
            }
            else {
                init_global(c, f->type, faddr);
            }
            i++;
            if (!accept_op(c, T_COMMA))
                break;
        }
        return;
    }
}

static void init_local_elements(Compiler *c, int type, int off);

static void init_local(Compiler *c, int type, int off)
{
    if (c->err)
        return;
    int line = c->tok.line;
    int k = types[type].kind;

    if (k == TY_ARRAY || k == TY_STRUCT) {
        if (c->tok.kind == TK_STR && is_char_array(type)) {
            int n = c->tok.str_bytes;
            if (types[type].count >= 0 && n > types[type].count) {
                fail(c, "string literal is too long for the array");
                return;
            }
            emit_ab(c, OP_PUSH_ADDR, off, 1, line);
            emit_a(c, OP_PUSH_STR, c->tok.str_addr, line);
            int pc = emit(c, OP_COPY, line);
            set_imm(c, pc, n);
            emit(c, OP_POP, line);
            advance(c);
            return;
        }
        if (k == TY_STRUCT && !tok_is_op(c, T_LBRACE)) {
            emit_ab(c, OP_PUSH_ADDR, off, 1, line);
            Expr e;
            if (!parse_assign(c, &e))
                return;
            rvalue(c, &e);
            if (!check_assign(c, type, e.type, line, 0, "initialisation"))
                return;
            int pc = emit(c, OP_COPY, line);
            set_imm(c, pc, types[type].size);
            emit(c, OP_POP, line);
            return;
        }
        if (!tok_is_op(c, T_LBRACE)) {
            fail(c, "expected '{' in the initialiser");
            return;
        }
        advance(c);
        emit_ab(c, OP_PUSH_ADDR, off, 1, line);
        int zpc = emit(c, OP_ZERO, line);
        set_imm(c, zpc, types[type].size);
        init_local_elements(c, type, off);
        expect_op(c, T_RBRACE, "'}'");
        return;
    }

    int null_const = ahead_is_null_constant(c);
    emit_ab(c, OP_PUSH_ADDR, off, 1, line);
    Expr e;
    if (!parse_assign(c, &e))
        return;
    rvalue(c, &e);
    if (!check_assign(c, type, e.type, line, null_const, "initialisation"))
        return;
    convert(c, &e, type);
    emit_ab(c, OP_STORE, 0, lk_of(type), line);
    emit(c, OP_POP, line);
}

static void init_local_elements(Compiler *c, int type, int off)
{
    int k = types[type].kind;

    if (k == TY_ARRAY) {
        int et = types[type].elem;
        int esz = types[et].size;
        int max = types[type].count;
        int i = 0;
        while (!c->err && !tok_is_op(c, T_RBRACE)) {
            if (accept_op(c,T_LBRACKET)) {
                CVal idx;
                if (!const_expr(c,&idx)) return;
                if (idx.kind != CV_INT || idx.i < 0) { fail(c,"invalid index"); return; }
                i = idx.i;
                expect_op(c,T_RBRACKET,"']'");
                expect_op(c,T_ASSIGN,"'='");
            }
            if (max >= 0 && i >= max) {
                fail(c, "too many initialisers");
                return;
            }
            int eoff = off + i * esz;
            if (tok_is_op(c, T_LBRACE)) {
                advance(c);
                if (types[et].kind == TY_ARRAY || types[et].kind == TY_STRUCT)
                    init_local_elements(c, et, eoff);
                else
                    init_local(c, et, eoff);
                expect_op(c, T_RBRACE, "'}'");
            }
            else {
                init_local(c, et, eoff);
            }
            i++;
            if (!accept_op(c, T_COMMA))
                break;
        }
        return;
    }

    if (k == TY_STRUCT) {
        StructDef *sd = &structs[types[type].sidx];
        int i = 0;
        while (!c->err && !tok_is_op(c, T_RBRACE)) {
            int designated = accept_op(c,T_DOT);
            if (designated) {
                if (c->tok.kind != TK_IDENT) { fail(c,"expected member"); return; }
                int fi = find_field(types[type].sidx,c->tok.ident);
                if (fi < 0) { fail(c,"unknown member"); return; }
                i = fi - sd->first_field;
                advance(c);
                expect_op(c,T_ASSIGN,"'='");
            }
            if (i >= sd->nfields || (sd->is_union && i && !designated)) {
                fail(c, "too many initialisers");
                return;
            }
            FieldDef *f = &fields[sd->first_field + i];
            int foff = off + f->offset;
            if (tok_is_op(c, T_LBRACE)) {
                advance(c);
                if (types[f->type].kind == TY_ARRAY || types[f->type].kind == TY_STRUCT)
                    init_local_elements(c, f->type, foff);
                else
                    init_local(c, f->type, foff);
                expect_op(c, T_RBRACE, "'}'");
            }
            else {
                init_local(c, f->type, foff);
            }
            i++;
            if (!accept_op(c, T_COMMA))
                break;
        }
        return;
    }
}

/* ---- Statements ------------------------------------------------------ */


static int  parse_decl_list(Compiler *c, int base, int file_scope, int storage);
static int  parse_block_item(Compiler *c);

static int emit_test(Compiler *c, int jump_op)
{
    Expr e;
    if (!parse_expression(c, &e))
        return -1;
    rvalue(c, &e);
    if (types[e.type].kind == TY_STRUCT) {
        fail(c, "invalid condition");
        return -1;
    }
    return emit_a(c, jump_op, 0, c->tok.line);
}

static void ctx_push(Compiler *c, int kind)
{
    if (c->err)
        return;
    if (nctxs >= MAX_CTX) {
        fail(c, "too many nested loops or switches");
        return;
    }
    Ctx *x = &ctxs[nctxs++];
    memset(x, 0, sizeof(*x));
    x->kind = kind;
    x->switch_lk = LK_I32;
    x->default_pc = -1;
}

static int find_loop_ctx(void)
{
    for (int i = nctxs - 1; i >= 0; i--)
        if (ctxs[i].kind == CTX_LOOP)
            return i;
    return -1;
}

static int find_switch_ctx(void)
{
    for (int i = nctxs - 1; i >= 0; i--)
        if (ctxs[i].kind == CTX_SWITCH)
            return i;
    return -1;
}

static void patch_list(Compiler *c, const int *list, int n, int target)
{
    for (int i = 0; i < n; i++)
        patch_jump(c, list[i], target);
}

static int statement_body(Compiler *c);
static int parse_statement(Compiler *c)
{
    int start=c->p->ninstr, line=c->tok.line;
    int skip=tok_is_op(c,T_LBRACE) || is_kw(c,"for") || is_kw(c,"case") || is_kw(c,"default");
    int ok=statement_body(c);
    if (ok && !skip && !mc_statement(start)) mark_statement(c,start,line);
    return ok;
}

static int statement_body(Compiler *c)
{
    if (c->err)
        return 0;
    int line = c->tok.line;

    if (tok_is_op(c, T_LBRACE))
        return parse_block(c);

    if (accept_op(c, T_SEMI))
        return 1;

    if (c->tok.kind == TK_IDENT) {
        const char *kw = c->tok.ident;

        if (strcmp(kw, "if") == 0) {
            advance(c);
            expect_op(c, T_LPAREN, "'('");
            if (c->err)
                return 0;
            int jfalse = emit_test(c, OP_JZ);
            if (c->err)
                return 0;
            expect_op(c, T_RPAREN, "')'");
            if (c->err)
                return 0;
            if (!parse_statement(c))
                return 0;
            if (is_kw(c, "else")) {
                int jend = emit_a(c, OP_JMP, 0, c->tok.line);
                patch_jump(c, jfalse, c->p->ninstr);
                advance(c);
                if (!parse_statement(c))
                    return 0;
                patch_jump(c, jend, c->p->ninstr);
            }
            else {
                patch_jump(c, jfalse, c->p->ninstr);
            }
            return !c->err;
        }

        if (strcmp(kw, "while") == 0) {
            advance(c);
            expect_op(c, T_LPAREN, "'('");
            if (c->err)
                return 0;
            int top = c->p->ninstr;
            int jfalse = emit_test(c, OP_JZ);
            if (c->err)
                return 0;
            expect_op(c, T_RPAREN, "')'");
            if (c->err)
                return 0;
            ctx_push(c, CTX_LOOP);
            if (c->err)
                return 0;
            int ci = nctxs - 1;
            if (!parse_statement(c))
                return 0;
            emit_a(c, OP_JMP, top, c->tok.line);
            patch_jump(c, jfalse, c->p->ninstr);
            patch_list(c, ctxs[ci].cont_patches, ctxs[ci].ncont, top);
            patch_list(c, ctxs[ci].break_patches, ctxs[ci].nbreak, c->p->ninstr);
            nctxs--;
            return !c->err;
        }

        if (strcmp(kw, "do") == 0) {
            advance(c);
            int top = c->p->ninstr;
            ctx_push(c, CTX_LOOP);
            if (c->err)
                return 0;
            int ci = nctxs - 1;
            if (!parse_statement(c))
                return 0;
            if (!is_kw(c, "while")) {
                fail(c, "expected 'while' after the body of 'do'");
                return 0;
            }
            advance(c);
            expect_op(c, T_LPAREN, "'('");
            if (c->err)
                return 0;
            int cond_pc = c->p->ninstr;
            int jfalse = emit_test(c, OP_JZ);
            if (c->err)
                return 0;
            expect_op(c, T_RPAREN, "')'");
            expect_op(c, T_SEMI, "';'");
            if (c->err)
                return 0;
            emit_a(c, OP_JMP, top, c->tok.line);
            patch_jump(c, jfalse, c->p->ninstr);
            patch_list(c, ctxs[ci].cont_patches, ctxs[ci].ncont, cond_pc);
            patch_list(c, ctxs[ci].break_patches, ctxs[ci].nbreak, c->p->ninstr);
            nctxs--;
            return !c->err;
        }

        if (strcmp(kw, "for") == 0) {
            advance(c);
            expect_op(c, T_LPAREN, "'('");
            if (c->err)
                return 0;
            scope_push(c);
            if (c->err)
                return 0;

            if (!accept_op(c, T_SEMI)) {
                int t;
                LexState save = save_lex(c);
                int storage;
                if (parse_decl_spec(c, &t, &storage)) {
                    if (!parse_decl_list(c, t, 0, storage))
                        return 0;
                }
                else {
                    restore_lex(c, save);
                    Expr e;
                    if (!parse_expression(c, &e))
                        return 0;
                    rvalue(c, &e);
                    emit(c, OP_POP, c->tok.line);
                    expect_op(c, T_SEMI, "';'");
                    if (c->err)
                        return 0;
                }
            }

            int top = c->p->ninstr;
            int jfalse = -1;
            if (!tok_is_op(c, T_SEMI)) {
                jfalse = emit_test(c, OP_JZ);
                if (c->err)
                    return 0;
            }
            expect_op(c, T_SEMI, "';'");
            if (c->err)
                return 0;

            int jbody = emit_a(c, OP_JMP, 0, c->tok.line);
            mark_statement(c,top,line);
            int inc_pc = c->p->ninstr;
            if (!tok_is_op(c, T_RPAREN)) {
                Expr e;
                if (!parse_expression(c, &e))
                    return 0;
                rvalue(c, &e);
                emit(c, OP_POP, c->tok.line);
            }
            expect_op(c, T_RPAREN, "')'");
            if (c->err)
                return 0;
            emit_a(c, OP_JMP, top, c->tok.line);
            patch_jump(c, jbody, c->p->ninstr);

            ctx_push(c, CTX_LOOP);
            if (c->err)
                return 0;
            int ci = nctxs - 1;
            if (!parse_statement(c))
                return 0;
            emit_a(c, OP_JMP, inc_pc, c->tok.line);
            if (jfalse >= 0)
                patch_jump(c, jfalse, c->p->ninstr);
            patch_list(c, ctxs[ci].cont_patches, ctxs[ci].ncont, inc_pc);
            patch_list(c, ctxs[ci].break_patches, ctxs[ci].nbreak, c->p->ninstr);
            nctxs--;
            scope_pop(c);
            return !c->err;
        }

        if (strcmp(kw, "switch") == 0) {
            advance(c);
            expect_op(c, T_LPAREN, "'('");
            if (c->err)
                return 0;
            Expr e;
            if (!parse_expression(c, &e))
                return 0;
            rvalue(c, &e);
            if (!is_integer_type(e.type)) {
                fail(c, "switch requires an integer expression");
                return 0;
            }
            int load=lk_of(e.type);
            if (load!=LK_I64 && load!=LK_U64) {
                convert(c,&e,TY_INT);
                load=LK_I32;
            }
            expect_op(c, T_RPAREN, "')'");
            if (c->err)
                return 0;

            int tmp = alloc_temp(c,load==LK_I32?4:8);
            emit_ab(c, OP_POP_LOCAL, tmp, load, c->tok.line);
            int jdispatch = emit_a(c, OP_JMP, 0, c->tok.line);

            ctx_push(c, CTX_SWITCH);
            if (c->err)
                return 0;
            int ci = nctxs - 1;
            ctxs[ci].switch_lk = load;

            if (!parse_statement(c))
                return 0;

            int jend = emit_a(c, OP_JMP, 0, c->tok.line);
            patch_jump(c, jdispatch, c->p->ninstr);

            Ctx *x = &ctxs[ci];
            for (int i = 0; i < x->ncases; i++) {
                emit_ab(c, OP_PUSH_ADDR, tmp, 1, c->tok.line);
                emit_ab(c, OP_LOAD, 0, load, c->tok.line);
                if (load==LK_I32) emit_push(c,x->case_val[i],c->tok.line);
                else emit_ab(c,OP_PUSH_CONST,x->case_val[i],load,c->tok.line);
                emit(c, OP_EQ, c->tok.line);
                emit_a(c, OP_JNZ, x->case_pc[i], c->tok.line);
            }
            int jfall = -1;
            if (x->default_pc >= 0)
                emit_a(c, OP_JMP, x->default_pc, c->tok.line);
            else
                jfall = emit_a(c, OP_JMP, 0, c->tok.line);

            int lend = c->p->ninstr;
            if (jfall >= 0)
                patch_jump(c, jfall, lend);
            patch_jump(c, jend, lend);
            patch_list(c, x->break_patches, x->nbreak, lend);
            nctxs--;
            return !c->err;
        }

        if (strcmp(kw, "case") == 0) {
            advance(c);
            int ci = find_switch_ctx();
            if (ci < 0) {
                fail(c, "'case' outside of a switch");
                return 0;
            }
            CVal cv;
            if (!const_expr(c, &cv))
                return 0;
            if (cv.kind != CV_INT) {
                fail(c, "a case label must be an integer constant");
                return 0;
            }
            expect_op(c, T_COLON, "':'");
            if (c->err)
                return 0;
            Ctx *x = &ctxs[ci];
            for (int i = 0; i < x->ncases; i++) {
                int64_t key=x->case_val[i];
                if (x->switch_lk!=LK_I32) memcpy(&key,c->p->data+x->case_val[i],8);
                if (key == (x->switch_lk==LK_I32?(int32_t)cv.i:cv.i)) {
                    fail(c, "duplicate case value");
                    return 0;
                }
            }
            if (x->ncases >= MAX_CASES) {
                fail(c, "too many case labels");
                return 0;
            }
            if (x->switch_lk==LK_I32) x->case_val[x->ncases]=(int32_t)cv.i;
            else {
                int addr=data_alloc(c,8,4);
                if (c->err) return 0;
                memcpy(c->p->data+addr,&cv.i,8);
                x->case_val[x->ncases]=addr;
            }
            x->case_pc[x->ncases] = c->p->ninstr;
            x->ncases++;
            return parse_statement(c);
        }

        if (strcmp(kw, "default") == 0) {
            advance(c);
            int ci = find_switch_ctx();
            if (ci < 0) {
                fail(c, "'default' outside of a switch");
                return 0;
            }
            expect_op(c, T_COLON, "':'");
            if (c->err)
                return 0;
            Ctx *x = &ctxs[ci];
            if (x->default_pc >= 0) {
                fail(c, "more than one default label");
                return 0;
            }
            x->default_pc = c->p->ninstr;
            return parse_statement(c);
        }

        if (strcmp(kw, "break") == 0) {
            advance(c);
            if (nctxs == 0) {
                fail(c, "'break' outside of a loop or switch");
                return 0;
            }
            Ctx *x = &ctxs[nctxs - 1];
            if (x->nbreak >= MAX_BREAK) {
                fail(c, "too many 'break' statements");
                return 0;
            }
            x->break_patches[x->nbreak++] = emit_a(c, OP_JMP, 0, c->tok.line);
            expect_op(c, T_SEMI, "';'");
            return !c->err;
        }

        if (strcmp(kw, "continue") == 0) {
            advance(c);
            int ci = find_loop_ctx();
            if (ci < 0) {
                fail(c, "'continue' outside of a loop");
                return 0;
            }
            Ctx *x = &ctxs[ci];
            if (x->ncont >= MAX_CONT) {
                fail(c, "too many 'continue' statements");
                return 0;
            }
            x->cont_patches[x->ncont++] = emit_a(c, OP_JMP, 0, c->tok.line);
            expect_op(c, T_SEMI, "';'");
            return !c->err;
        }

        if (strcmp(kw, "return") == 0) {
            advance(c);
            FuncDef *f = &funcs[c->cur_func];
            int rt = f->ret_type;
            if (accept_op(c, T_SEMI)) {
                if (types[rt].kind != TY_VOID) {
                    fail(c, "return requires a value");
                    return 0;
                }
                emit_push(c, 0, c->tok.line);
            }
            else {
                Expr e;
                if (!parse_expression(c, &e))
                    return 0;
                rvalue(c, &e);
                if (types[rt].kind == TY_VOID) {
                    emit(c, OP_POP, c->tok.line);
                    emit_push(c, 0, c->tok.line);
                }
                else if (types[rt].kind == TY_STRUCT) {
                    if (types[e.type].kind != TY_STRUCT) {
                        fail(c, "return type mismatch");
                        return 0;
                    }
                    /* copy the value into the caller supplied slot */
                    emit_ab(c, OP_PUSH_ADDR, f->ret_slot, 1, c->tok.line);
                    emit_ab(c, OP_LOAD, 0, LK_I32, c->tok.line);
                    emit(c, OP_SWAP, c->tok.line);
                    int pc = emit(c, OP_COPY, c->tok.line);
                    set_imm(c, pc, types[rt].size);
                }
                else {
                    if (types[e.type].kind == TY_STRUCT) {
                        fail(c, "return type mismatch");
                        return 0;
                    }
                    if (types[rt].kind == TY_PTR && types[e.type].kind == TY_PTR &&
                        !ptr_types_compatible(rt, e.type)) {
                        fail(c, "incompatible pointer return or discarded const");
                        return 0;
                    }
                    convert(c, &e, rt);
                }
                expect_op(c, T_SEMI, "';'");
                if (c->err)
                    return 0;
            }
            emit(c, OP_RET, c->tok.line);
            return !c->err;
        }

        if (strcmp(kw, "goto") == 0) {
            advance(c);
            if (c->tok.kind != TK_IDENT) {
                fail(c, "expected a label name");
                return 0;
            }
            if (ngotos >= MAX_LABELS) {
                fail(c, "too many goto statements");
                return 0;
            }
            GotoRef *g = &gotos[ngotos++];
            strncpy(g->name, c->tok.ident, MC_MAX_NAME - 1);
            g->name[MC_MAX_NAME - 1] = 0;
            g->line = c->tok.line;
            g->pc = emit_a(c, OP_JMP, 0, c->tok.line);
            advance(c);
            expect_op(c, T_SEMI, "';'");
            return !c->err;
        }

        /* label */
        LexState save = save_lex(c);
        char name[MC_MAX_NAME];
        strncpy(name, kw, MC_MAX_NAME - 1);
        name[MC_MAX_NAME - 1] = 0;
        advance(c);
        if (tok_is_op(c, T_COLON)) {
            advance(c);
            if (nlabels >= MAX_LABELS) {
                fail(c, "too many labels");
                return 0;
            }
            for (int i = 0; i < nlabels; i++) {
                if (strcmp(labels[i].name, name) == 0) {
                    fail(c, "duplicate label");
                    return 0;
                }
            }
            LabelDef *l = &labels[nlabels++];
            strncpy(l->name, name, MC_MAX_NAME - 1);
            l->name[MC_MAX_NAME - 1] = 0;
            l->pc = c->p->ninstr;
            return parse_statement(c);
        }
        restore_lex(c, save);
    }

    Expr e;
    if (!parse_expression(c, &e))
        return 0;
    rvalue(c, &e);
    emit(c, OP_POP, line);
    expect_op(c, T_SEMI, "';'");
    return !c->err;
}

static int parse_block_item(Compiler *c)
{
    int t;
    LexState save = save_lex(c);
    int storage;
    int start=c->p->ninstr, line=c->tok.line;
    if (parse_decl_spec(c, &t, &storage)) {
        int ok=parse_decl_list(c,t,0,storage);
        if (ok) mark_statement(c,start,line);
        return ok;
    }
    restore_lex(c, save);
    return parse_statement(c);
}

static int parse_block(Compiler *c)
{
    expect_op(c, T_LBRACE, "'{'");
    if (c->err)
        return 0;
    scope_push(c);
    if (c->err)
        return 0;
    while (!tok_is_op(c, T_RBRACE)) {
        if (c->err)
            return 0;
        if (c->tok.kind == TK_EOF) {
            fail(c, "expected '}'");
            return 0;
        }
        if (!parse_block_item(c))
            return 0;
    }
    advance(c);
    scope_pop(c);
    return !c->err;
}

/* ---- Declarations ---------------------------------------------------- */

static int declare_function(Compiler *c, Decl *d, int is_static);
static int parse_function_body(Compiler *c, int fi, Decl *d);

static int parse_decl_list(Compiler *c, int base, int file_scope, int storage)
{
    for (;;) {
        if (c->err)
            return 0;

        /* 'struct S { ... };' declares a type without declaring an object */
        if (tok_is_op(c, T_SEMI) && !storage && (types[base].kind == TY_STRUCT || base == TY_INT)) {
            advance(c);
            return 1;
        }

        Decl d;
        parse_declarator(c, base, &d);
        if (c->err)
            return 0;

        if (storage == STORAGE_TYPEDEF) {
            if (!d.name[0]) { fail(c,"invalid typedef"); return 0; }
            if (d.is_func) d.type=function_signature(c,d.type,d.nparams,d.param_type,d.variadic);
            if (!declare_sym(c,d.name,SYM_ALIAS,0,d.type,0,0)) return 0;
        }
        else if (d.is_func) {
            if (!file_scope) {
                fail(c, "functions cannot be declared inside a function");
                return 0;
            }
            int fi = declare_function(c, &d, storage == STORAGE_STATIC);
            if (c->err)
                return 0;
            if (tok_is_op(c, T_LBRACE))
                return parse_function_body(c, fi, &d);
        }
        else {
            if (!d.name[0]) {
                fail(c, "expected a declarator");
                return 0;
            }
            int type = d.type;
            if (!types[type].complete) {
                if (types[type].kind == TY_ARRAY && tok_is_op(c, T_ASSIGN)) {
                    LexState save = save_lex(c);
                    advance(c);
                    int n;
                    if (c->tok.kind == TK_STR && is_char_array(type))
                        n = c->tok.str_bytes;
                    else if (tok_is_op(c, T_LBRACE))
                        n = count_init_elements(c);
                    else {
                        fail(c, "expected '{' in the initialiser");
                        return 0;
                    }
                    restore_lex(c, save);
                    type = type_array(c, types[type].elem, n);
                    if (!types[type].complete) {
                        fail(c, "invalid array size");
                        return 0;
                    }
                }
                else {
                    fail(c, "variable has an incomplete type");
                    return 0;
                }
            }

            /* Absolute storage, but declare_sym still uses the current scope. */
            if (file_scope || storage) {
                Sym *prior = find_sym(d.name);
                int ext = storage == STORAGE_EXTERN && !tok_is_op(c,T_ASSIGN);
                int addr;
                if (!file_scope && storage == STORAGE_EXTERN && (!ext || !prior)) {
                    fail(c,"declare extern at file scope first"); return 0;
                }
                if (prior && (ext || (file_scope && prior->kind == SYM_VAR && prior->func <= -2))) {
                    if (prior->kind != SYM_VAR || !prior->is_global || prior->type != type || storage == STORAGE_STATIC) {
                        fail(c,"conflicting extern"); return 0;
                    }
                    addr = prior->addr;
                    if (!ext) prior->func = -1;
                } else {
                    addr = data_alloc(c, types[type].size, type_align(type));
                    if (!declare_sym(c,d.name,SYM_VAR,1,type,addr,ext ? -2 : -1)) return 0;
                }
                if (accept_op(c, T_ASSIGN))
                    init_global(c, type, addr);
            }
            else {
                int watch_start=watch_count;
                int off = alloc_temp(c, types[type].size);
                if (c->err)
                    return 0;
                if (!declare_sym(c, d.name, SYM_VAR, 0, type, off, -1))
                    return 0;
                if (accept_op(c, T_ASSIGN)) {
                    init_local(c, type, off);
                }
                else {
                    emit_ab(c, OP_PUSH_ADDR, off, 1, c->tok.line);
                    int zpc = emit(c, OP_ZERO, c->tok.line);
                    set_imm(c, zpc, types[type].size);
                }
                if (watch_count>watch_start) watches[watch_start].first=c->p->ninstr;
            }
        }

        if (accept_op(c, T_COMMA))
            continue;
        expect_op(c, T_SEMI, "';'");
        return !c->err;
    }
}

static int declare_function(Compiler *c, Decl *d, int is_static)
{
    Sym *s = find_sym(d->name);
    if (s) {
        if (s->kind != SYM_FUNC) {
            fail(c, "redeclared as a different kind of symbol");
            return -1;
        }
        FuncDef *f = &funcs[s->func];
        if (f->native != NAT_NONE) {
            fail(c, "cannot redeclare a library function");
            return -1;
        }
        if (is_static && !f->internal) {
            fail(c, "static follows non-static function declaration");
            return -1;
        }
        if (f->nparams != d->nparams || f->ret_type != d->type || f->variadic != d->variadic) {
            fail(c, "conflicting declaration of a function");
            return -1;
        }
        for (int i=0; i<d->nparams; i++) {
            if (plain[f->param_type[i]] != plain[d->param_type[i]]) {
                fail(c,"conflicting parameter types"); return -1;
            }
        }
        return s->func;
    }

    if (nfuncs >= MAX_FUNCS) {
        fail(c, "too many functions");
        return -1;
    }
    int fi = nfuncs++;
    FuncDef *f = &funcs[fi];
    memset(f, 0, sizeof(*f));
    f->symbol=(uint16_t)nsyms;
    f->internal = is_static;
    f->ret_type = d->type;
    f->nparams = d->nparams;
    f->variadic = d->variadic;
    for (int i = 0; i < d->nparams; i++)
        f->param_type[i] = d->param_type[i];
    f->entry = -1;
    f->native = NAT_NONE;
    f->ret_slot = -1;

    if (!declare_sym(c, d->name, SYM_FUNC, 1, d->type, 0, fi))
        return -1;
    return fi;
}

static int parse_function_body(Compiler *c, int fi, Decl *d)
{
    FuncDef *f = &funcs[fi];
    if (f->defined) {
        fail(c, "redefinition of a function");
        return 0;
    }
    if (d->variadic && (!d->nparams || !d->param_name[d->nparams-1][0] ||
                        !strcmp(d->name,"main"))) {
        fail(c,"variadic function needs a named final parameter and cannot be main");
        return 0;
    }

    c->cur_func = fi;
    c->frame_off = 0;
    c->max_frame_off = 0;
    nlabels = 0;
    ngotos = 0;
    nctxs = 0;

    int alloc_pc = emit_imm(c, OP_ALLOC, 0, c->tok.line);

    scope_push(c);
    if (c->err)
        return 0;

    if (types[f->ret_type].kind == TY_STRUCT)
        f->ret_slot = alloc_temp(c, 4);
    for (int i = 0; i < f->nparams; i++)
        c->param_off[i] = alloc_temp(c, types[f->param_type[i]].size);

    for (int i = 0; i < f->nparams; i++) {
        if (d->param_name[i][0]) {
            if (!declare_sym(c, d->param_name[i], SYM_VAR, 0, d->param_type[i],
                             c->param_off[i], -1))
                return 0;
        }
    }

    /* the caller pushes the arguments left to right, so pop them in reverse */
    for (int i = f->nparams - 1; i >= 0; i--) {
        int pt = f->param_type[i];
        if (types[pt].kind == TY_STRUCT) {
            int pc = emit_a(c, OP_ARG_COPY, c->param_off[i], c->tok.line);
            if (!c->err) c->p->code[pc].size = (uint16_t)types[pt].size;
        }
        else {
            emit_ab(c, OP_POP_LOCAL, c->param_off[i], lk_of(pt), c->tok.line);
        }
    }
    if (f->ret_slot >= 0)
        emit_ab(c, OP_POP_LOCAL, f->ret_slot, LK_I32, c->tok.line);

    if (!parse_block(c))
        return 0;
    scope_pop(c);

    emit_push(c, 0, c->tok.line);
    emit(c, OP_RET, c->tok.line);

    set_imm(c, alloc_pc, align_up(c->max_frame_off,4));
    f->entry = alloc_pc;
    f->defined = 1;

    for (int i = 0; i < ngotos; i++) {
        int target = -1;
        for (int j = 0; j < nlabels; j++) {
            if (strcmp(labels[j].name, gotos[i].name) == 0) {
                target = labels[j].pc;
                break;
            }
        }
        if (target < 0) {
            fail_at(c, gotos[i].line, "undefined label");
            return 0;
        }
        patch_jump(c, gotos[i].pc, target);
    }
    nlabels = 0;
    ngotos = 0;

    c->cur_func = -1;
    return !c->err;
}

/* ---- Internal headers ------------------------------------------------ */

enum {
    PT_VOID = 0, PT_CHAR, PT_INT, PT_UINT, PT_FLOAT, PT_DOUBLE,
    PT_CHARP, PT_CONSTCHARP, PT_VOIDP, PT_INTP, PT_CONSTVOIDP, PT_CHARPP, PT_BOOL, PT_LIST, PT_TIME, PT_TIMEP, PT_DATETIMEP
};

static int datetime_type;
static int nat_type(Compiler *c, int code)
{
    switch (code) {
    case PT_VOID: return TY_VOID;
    case PT_CHAR: return TY_CHAR;
    case PT_INT: return TY_INT;
    case PT_UINT: return TY_UINT;
    case PT_FLOAT: return TY_FLOAT;
    case PT_DOUBLE: return TY_DOUBLE;
    case PT_CHARP: return type_ptr(c, TY_CHAR);
    case PT_CONSTCHARP: return type_ptr(c, qualify(c, TY_CHAR));
    case PT_CONSTVOIDP: return type_ptr(c, qualify(c, TY_VOID));
    case PT_VOIDP: return type_ptr(c, TY_VOID);
    case PT_INTP: return type_ptr(c, TY_INT);
    case PT_CHARPP: return type_ptr(c,type_ptr(c,TY_CHAR));
    case PT_LIST: return TY_VA;
    case PT_TIME: return TY_I64;
    case PT_TIMEP: return type_ptr(c,TY_I64);
    case PT_DATETIMEP: return type_ptr(c,datetime_type);
    case PT_BOOL: return TY_BOOL;
    default: return TY_INT;
    }
}

typedef struct {
    const char *name;
    int hdr;
    int id;
    int ret;
    int nparams;
    int params[6];
    int variadic;
} NativeDef;

/* Keep sorted by ASCII name for native_index(). IDs are independent of order. */
static const NativeDef native_table[] = {
    { "abs",     HDR_STDLIB, NAT_ABS,     PT_INT,    1, { PT_INT }, 0 },
    { "acos",  HDR_MATH, NAT_ACOS,  PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "asin",  HDR_MATH, NAT_ASIN,  PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "assert", HDR_ASSERT, NAT_ASSERT, PT_VOID, 1, { PT_BOOL }, 0 },
    { "atan",  HDR_MATH, NAT_ATAN,  PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "atan2", HDR_MATH, NAT_ATAN2, PT_DOUBLE, 2, { PT_DOUBLE, PT_DOUBLE }, 0 },
    { "atof", HDR_STDLIB, NAT_ATOF, PT_DOUBLE, 1, { PT_CONSTCHARP }, 0 },
    { "atoi",    HDR_STDLIB, NAT_ATOI,    PT_INT,    1, { PT_CONSTCHARP }, 0 },
    { "calloc",  HDR_STDLIB, NAT_CALLOC,  PT_VOIDP,  2, { PT_INT, PT_INT }, 0 },
    { "cbrt", HDR_MATH, NAT_CBRT, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "ceil",  HDR_MATH, NAT_CEIL,  PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "clearerr", HDR_STDIO, NAT_CLEARERR, PT_VOID, 1, { PT_VOIDP }, 0 },
    { "clearevents", HDR_GINT, NAT_CLEAREVENTS, PT_VOID, 0, { PT_VOID }, 0 },
    { "clock", HDR_TIME, NAT_CLOCK, PT_TIME, 0, { 0 }, 0 },
    { "cos",   HDR_MATH, NAT_COS,   PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "cosh", HDR_MATH, NAT_COSH, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "dclear",  HDR_GINT, NAT_DCLEAR,  PT_VOID, 1, { PT_INT }, 0 },
    { "delay_ms", HDR_GINT, NAT_SLEEP_MS, PT_VOID, 1, { PT_INT }, 0 },
    { "dline",   HDR_GINT, NAT_DLINE,   PT_VOID, 5,
      { PT_INT, PT_INT, PT_INT, PT_INT, PT_INT }, 0 },
    { "dpixel",  HDR_GINT, NAT_DPIXEL,  PT_VOID, 3, { PT_INT, PT_INT, PT_INT }, 0 },
    { "drect",   HDR_GINT, NAT_DRECT,   PT_VOID, 5,
      { PT_INT, PT_INT, PT_INT, PT_INT, PT_INT }, 0 },
    { "dtext",   HDR_GINT, NAT_DTEXT,   PT_VOID, 4,
      { PT_INT, PT_INT, PT_INT, PT_CONSTCHARP }, 0 },
    { "dupdate", HDR_GINT, NAT_DUPDATE, PT_VOID, 0, { PT_VOID }, 0 },
    { "exit",    HDR_STDLIB, NAT_EXIT,    PT_VOID,   1, { PT_INT }, 0 },
    { "exp",   HDR_MATH, NAT_EXP,   PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "exp2", HDR_MATH, NAT_EXP2, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "fabs",  HDR_MATH, NAT_FABS,  PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "fclose", HDR_STDIO, NAT_FCLOSE, PT_INT, 1, { PT_VOIDP }, 0 },
    { "feof", HDR_STDIO, NAT_FEOF, PT_INT, 1, { PT_VOIDP }, 0 },
    { "ferror", HDR_STDIO, NAT_FERROR, PT_INT, 1, { PT_VOIDP }, 0 },
    { "fflush", HDR_STDIO, NAT_FFLUSH, PT_INT, 1, { PT_VOIDP }, 0 },
    { "fgetc", HDR_STDIO, NAT_FGETC, PT_INT, 1, { PT_VOIDP }, 0 },
    { "fgets", HDR_STDIO, NAT_FGETS, PT_CHARP, 3, { PT_CHARP, PT_INT, PT_VOIDP }, 0 },
    { "floor", HDR_MATH, NAT_FLOOR, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "fmax", HDR_MATH, NAT_FMAX, PT_DOUBLE, 2, { PT_DOUBLE, PT_DOUBLE }, 0 },
    { "fmin", HDR_MATH, NAT_FMIN, PT_DOUBLE, 2, { PT_DOUBLE, PT_DOUBLE }, 0 },
    { "fmod",  HDR_MATH, NAT_FMOD,  PT_DOUBLE, 2, { PT_DOUBLE, PT_DOUBLE }, 0 },
    { "fopen", HDR_STDIO, NAT_FOPEN, PT_VOIDP, 2, { PT_CONSTCHARP, PT_CONSTCHARP }, 0 },
    { "fprintf", HDR_STDIO, NAT_FPRINTF, PT_INT, 2, { PT_VOIDP, PT_CONSTCHARP }, 1 },
    { "fputc", HDR_STDIO, NAT_FPUTC, PT_INT, 2, { PT_INT, PT_VOIDP }, 0 },
    { "fputs", HDR_STDIO, NAT_FPUTS, PT_INT, 2, { PT_CONSTCHARP, PT_VOIDP }, 0 },
    { "fread", HDR_STDIO, NAT_FREAD, PT_UINT, 4, { PT_VOIDP, PT_UINT, PT_UINT, PT_VOIDP }, 0 },
    { "free",    HDR_STDLIB, NAT_FREE,    PT_VOID,   1, { PT_VOIDP }, 0 },
    { "fscanf", HDR_STDIO, NAT_FSCANF, PT_INT, 2, { PT_VOIDP, PT_CONSTCHARP }, 1 },
    { "fseek", HDR_STDIO, NAT_FSEEK, PT_INT, 3, { PT_VOIDP, PT_INT, PT_INT }, 0 },
    { "ftell", HDR_STDIO, NAT_FTELL, PT_INT, 1, { PT_VOIDP }, 0 },
    { "fwrite", HDR_STDIO, NAT_FWRITE, PT_UINT, 4, { PT_CONSTVOIDP, PT_UINT, PT_UINT, PT_VOIDP }, 0 },
    { "getchar", HDR_STDIO, NAT_GETCHAR, PT_INT, 0, { 0 }, 0 },
    { "getdatetime", HDR_GINT, NAT_GETDATETIME, PT_INT, 1, { PT_DATETIMEP }, 0 },
    { "getday", HDR_GINT, NAT_GETDAY, PT_INT, 0, { 0 }, 0 },
    { "gethour", HDR_GINT, NAT_GETHOUR, PT_INT, 0, { 0 }, 0 },
    { "getkey",  HDR_GINT, NAT_GETKEY,  PT_INT,  0, { PT_VOID }, 0 },
    { "getminute", HDR_GINT, NAT_GETMINUTE, PT_INT, 0, { 0 }, 0 },
    { "getmonth", HDR_GINT, NAT_GETMONTH, PT_INT, 0, { 0 }, 0 },
    { "getsecond", HDR_GINT, NAT_GETSECOND, PT_INT, 0, { 0 }, 0 },
    { "getweekday", HDR_GINT, NAT_GETWEEKDAY, PT_INT, 0, { 0 }, 0 },
    { "getyear", HDR_GINT, NAT_GETYEAR, PT_INT, 0, { 0 }, 0 },
    { "hypot", HDR_MATH, NAT_HYPOT, PT_DOUBLE, 2, { PT_DOUBLE, PT_DOUBLE }, 0 },
    { "isalnum", HDR_CTYPE, NAT_ISALNUM, PT_INT, 1, { PT_INT }, 0 },
    { "isalpha", HDR_CTYPE, NAT_ISALPHA, PT_INT, 1, { PT_INT }, 0 },
    { "isblank", HDR_CTYPE, NAT_ISBLANK, PT_INT, 1, { PT_INT }, 0 },
    { "iscntrl", HDR_CTYPE, NAT_ISCNTRL, PT_INT, 1, { PT_INT }, 0 },
    { "isdigit", HDR_CTYPE, NAT_ISDIGIT, PT_INT, 1, { PT_INT }, 0 },
    { "isgraph", HDR_CTYPE, NAT_ISGRAPH, PT_INT, 1, { PT_INT }, 0 },
    { "isinf", HDR_MATH, NAT_ISINF, PT_INT, 1, { PT_DOUBLE }, 0 },
    { "islower", HDR_CTYPE, NAT_ISLOWER, PT_INT, 1, { PT_INT }, 0 },
    { "isnan", HDR_MATH, NAT_ISNAN, PT_INT, 1, { PT_DOUBLE }, 0 },
    { "isprint", HDR_CTYPE, NAT_ISPRINT, PT_INT, 1, { PT_INT }, 0 },
    { "ispunct", HDR_CTYPE, NAT_ISPUNCT, PT_INT, 1, { PT_INT }, 0 },
    { "isspace", HDR_CTYPE, NAT_ISSPACE, PT_INT, 1, { PT_INT }, 0 },
    { "isupper", HDR_CTYPE, NAT_ISUPPER, PT_INT, 1, { PT_INT }, 0 },
    { "isxdigit", HDR_CTYPE, NAT_ISXDIGIT, PT_INT, 1, { PT_INT }, 0 },
    { "keydown", HDR_GINT, NAT_KEYDOWN, PT_INT, 1, { PT_INT }, 0 },
    { "keypoll", HDR_GINT, NAT_KEYPOLL, PT_INT,  0, { PT_VOID }, 0 },
    { "keypressed", HDR_GINT, NAT_KEYPRESSED, PT_INT, 1, { PT_INT }, 0 },
    { "keyreleased", HDR_GINT, NAT_KEYRELEASED, PT_INT, 1, { PT_INT }, 0 },
    { "log",   HDR_MATH, NAT_LOG,   PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "log10", HDR_MATH, NAT_LOG10, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "log2", HDR_MATH, NAT_LOG2, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "malloc",  HDR_STDLIB, NAT_MALLOC,  PT_VOIDP,  1, { PT_INT }, 0 },
    { "memchr", HDR_STRING, NAT_MEMCHR, PT_VOIDP, 3, { PT_CONSTVOIDP, PT_INT, PT_UINT }, 0 },
    { "memcmp", HDR_STRING, NAT_MEMCMP, PT_INT, 3, { PT_CONSTVOIDP, PT_CONSTVOIDP, PT_UINT }, 0 },
    { "memcpy",  HDR_STRING, NAT_MEMCPY,  PT_VOIDP,  3, { PT_VOIDP, PT_CONSTVOIDP, PT_INT }, 0 },
    { "memmove", HDR_STRING, NAT_MEMMOVE, PT_VOIDP, 3, { PT_VOIDP, PT_CONSTVOIDP, PT_UINT }, 0 },
    { "memset",  HDR_STRING, NAT_MEMSET,  PT_VOIDP,  3, { PT_VOIDP, PT_INT, PT_INT }, 0 },
    { "millis", HDR_GINT, NAT_MILLIS, PT_UINT, 0, { 0 }, 0 },
    { "pow",   HDR_MATH, NAT_POW,   PT_DOUBLE, 2, { PT_DOUBLE, PT_DOUBLE }, 0 },
    { "printf",  HDR_STDIO,  NAT_PRINTF,  PT_INT,    1, { PT_CONSTCHARP }, 1 },
    { "putchar", HDR_STDIO,  NAT_PUTCHAR, PT_INT,    1, { PT_INT }, 0 },
    { "puts",    HDR_STDIO,  NAT_PUTS,    PT_INT,    1, { PT_CONSTCHARP }, 0 },
    { "rand",    HDR_STDLIB, NAT_RAND,    PT_INT,    0, { PT_VOID }, 0 },
    { "realloc", HDR_STDLIB, NAT_REALLOC, PT_VOIDP, 2, { PT_VOIDP, PT_UINT }, 0 },
    { "rewind", HDR_STDIO, NAT_REWIND, PT_VOID, 1, { PT_VOIDP }, 0 },
    { "rgb",     HDR_GINT, NAT_RGB,     PT_INT,  3, { PT_INT, PT_INT, PT_INT }, 0 },
    { "round", HDR_MATH, NAT_ROUND, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "scanf",   HDR_STDIO,  NAT_SCANF,   PT_INT,    1, { PT_CONSTCHARP }, 1 },
    { "sin",   HDR_MATH, NAT_SIN,   PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "sinh", HDR_MATH, NAT_SINH, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "sleep_ms", HDR_GINT, NAT_SLEEP_MS, PT_VOID, 1, { PT_INT }, 0 },
    { "snprintf", HDR_STDIO, NAT_SNPRINTF, PT_INT, 3, { PT_CHARP, PT_UINT, PT_CONSTCHARP }, 1 },
    { "sprintf", HDR_STDIO, NAT_SPRINTF, PT_INT, 2, { PT_CHARP, PT_CONSTCHARP }, 1 },
    { "sqrt",  HDR_MATH, NAT_SQRT,  PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "srand",   HDR_STDLIB, NAT_SRAND,   PT_VOID,   1, { PT_UINT }, 0 },
    { "sscanf", HDR_STDIO, NAT_SSCANF, PT_INT, 2, { PT_CONSTCHARP, PT_CONSTCHARP }, 1 },
    { "strcat",  HDR_STRING, NAT_STRCAT,  PT_CHARP,  2, { PT_CHARP, PT_CONSTCHARP }, 0 },
    { "strchr", HDR_STRING, NAT_STRCHR, PT_CHARP, 2, { PT_CONSTCHARP, PT_INT }, 0 },
    { "strcmp",  HDR_STRING, NAT_STRCMP,  PT_INT,    2, { PT_CONSTCHARP, PT_CONSTCHARP }, 0 },
    { "strcpy",  HDR_STRING, NAT_STRCPY,  PT_CHARP,  2, { PT_CHARP, PT_CONSTCHARP }, 0 },
    { "strlen",  HDR_STRING, NAT_STRLEN,  PT_UINT,   1, { PT_CONSTCHARP }, 0 },
    { "strncat", HDR_STRING, NAT_STRNCAT, PT_CHARP, 3, { PT_CHARP, PT_CONSTCHARP, PT_UINT }, 0 },
    { "strncmp", HDR_STRING, NAT_STRNCMP, PT_INT,    3, { PT_CONSTCHARP, PT_CONSTCHARP, PT_INT }, 0 },
    { "strncpy", HDR_STRING, NAT_STRNCPY, PT_CHARP, 3, { PT_CHARP, PT_CONSTCHARP, PT_UINT }, 0 },
    { "strrchr", HDR_STRING, NAT_STRRCHR, PT_CHARP, 2, { PT_CONSTCHARP, PT_INT }, 0 },
    { "strstr", HDR_STRING, NAT_STRSTR, PT_CHARP, 2, { PT_CONSTCHARP, PT_CONSTCHARP }, 0 },
    { "strtod", HDR_STDLIB, NAT_STRTOD, PT_DOUBLE, 2, { PT_CONSTCHARP, PT_CHARPP }, 0 },
    { "strtok", HDR_STRING, NAT_STRTOK, PT_CHARP, 2, { PT_CHARP, PT_CONSTCHARP }, 0 },
    { "strtol", HDR_STDLIB, NAT_STRTOL, PT_INT, 3, { PT_CONSTCHARP, PT_CHARPP, PT_INT }, 0 },
    { "strtoul", HDR_STDLIB, NAT_STRTOUL, PT_UINT, 3, { PT_CONSTCHARP, PT_CHARPP, PT_INT }, 0 },
    { "tan",   HDR_MATH, NAT_TAN,   PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "tanh", HDR_MATH, NAT_TANH, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "time", HDR_TIME, NAT_TIME, PT_TIME, 1, { PT_TIMEP }, 0 },
    { "tolower", HDR_CTYPE, NAT_TOLOWER, PT_INT, 1, { PT_INT }, 0 },
    { "toupper", HDR_CTYPE, NAT_TOUPPER, PT_INT, 1, { PT_INT }, 0 },
    { "trunc", HDR_MATH, NAT_TRUNC, PT_DOUBLE, 1, { PT_DOUBLE }, 0 },
    { "vfprintf", HDR_STDIO, NAT_VFPRINTF, PT_INT, 3, { PT_VOIDP, PT_CONSTCHARP, PT_LIST }, 0 },
    { "vfscanf", HDR_STDIO, NAT_VFSCANF, PT_INT, 3, { PT_VOIDP, PT_CONSTCHARP, PT_LIST }, 0 },
    { "vprintf", HDR_STDIO, NAT_VPRINTF, PT_INT, 2, { PT_CONSTCHARP, PT_LIST }, 0 },
    { "vscanf", HDR_STDIO, NAT_VSCANF, PT_INT, 2, { PT_CONSTCHARP, PT_LIST }, 0 },
    { "vsnprintf", HDR_STDIO, NAT_VSNPRINTF, PT_INT, 4, { PT_CHARP, PT_UINT, PT_CONSTCHARP, PT_LIST }, 0 },
    { "vsprintf", HDR_STDIO, NAT_VSPRINTF, PT_INT, 3, { PT_CHARP, PT_CONSTCHARP, PT_LIST }, 0 },
    { "vsscanf", HDR_STDIO, NAT_VSSCANF, PT_INT, 3, { PT_CONSTCHARP, PT_CONSTCHARP, PT_LIST }, 0 }
};

/* <gint.h> constants.  Only the five library headers exist, so the key codes of
   <gint/keycodes.h> and the colors of <gint/display-cg.h> cannot be #included;
   they are registered as ordinary globals holding the very same values. */
typedef struct {
    const char *name;
    int value;
} ConstDef;

static const ConstDef gint_consts[] = {
    { "KEY_F1", 0x91 }, { "KEY_F2", 0x92 }, { "KEY_F3", 0x93 },
    { "KEY_F4", 0x94 }, { "KEY_F5", 0x95 }, { "KEY_F6", 0x96 },

    { "KEY_SHIFT", 0x81 }, { "KEY_OPTN", 0x82 }, { "KEY_VARS", 0x83 },
    { "KEY_MENU", 0x84 },  { "KEY_LEFT", 0x85 }, { "KEY_UP", 0x86 },

    { "KEY_ALPHA", 0x71 }, { "KEY_SQUARE", 0x72 }, { "KEY_POWER", 0x73 },
    { "KEY_EXIT", 0x74 },  { "KEY_DOWN", 0x75 },   { "KEY_RIGHT", 0x76 },

    { "KEY_XOT", 0x61 }, { "KEY_LOG", 0x62 }, { "KEY_LN", 0x63 },
    { "KEY_SIN", 0x64 }, { "KEY_COS", 0x65 }, { "KEY_TAN", 0x66 },

    { "KEY_FRAC", 0x51 }, { "KEY_FD", 0x52 }, { "KEY_LEFTP", 0x53 },
    { "KEY_RIGHTP", 0x54 }, { "KEY_COMMA", 0x55 }, { "KEY_ARROW", 0x56 },

    { "KEY_7", 0x41 }, { "KEY_8", 0x42 }, { "KEY_9", 0x43 }, { "KEY_DEL", 0x44 },

    { "KEY_4", 0x31 }, { "KEY_5", 0x32 }, { "KEY_6", 0x33 },
    { "KEY_MUL", 0x34 }, { "KEY_DIV", 0x35 },

    { "KEY_1", 0x21 }, { "KEY_2", 0x22 }, { "KEY_3", 0x23 },
    { "KEY_ADD", 0x24 }, { "KEY_SUB", 0x25 },

    { "KEY_0", 0x11 }, { "KEY_DOT", 0x12 }, { "KEY_EXP", 0x13 },
    { "KEY_NEG", 0x14 }, { "KEY_EXE", 0x15 },

    { "KEY_ACON", 0x07 },

    { "C_WHITE", 0xffff }, { "C_LIGHT", 0xad55 }, { "C_DARK", 0x528a },
    { "C_BLACK", 0x0000 }, { "C_RED", 0xf800 },   { "C_GREEN", 0x07e0 },
    { "C_BLUE", 0x001f },  { "C_NONE", -1 },      { "C_INVERT", -2 },

    { "DWIDTH", 396 }, { "DHEIGHT", 224 }
};

static void register_consts(Compiler *c, const ConstDef *defs, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        if (find_sym(defs[i].name)) {
            fail(c, "conflicting declaration of a gint constant");
            return;
        }
        if (!declare_sym(c,defs[i].name,SYM_NUMBER,1,TY_INT,defs[i].value,-1))
            return;
    }
}

static int native_index(const char *name)
{
    int lo=0,hi=(int)(sizeof native_table/sizeof *native_table);
    while (lo<hi) {
        int mid=lo+(hi-lo)/2;
        const NativeDef *nd=&native_table[mid];
        int cmp=strcmp(name,nd->name);
        if (!cmp) return included[nd->hdr] ? mid : -1;
        if (cmp<0) hi=mid;
        else lo=mid+1;
    }
    return -1;
}

/* Use a per-call prototype: resolving a nested call must not overwrite
   parameter types of the enclosing one. Pointer types are interned. */
static void native_prototype(Compiler *c,const NativeDef *nd,FuncDef *f)
{
    f->native=nd->id;
    f->ret_type=nat_type(c,nd->ret);
    f->nparams=nd->nparams;
    f->variadic=nd->variadic;
    for (int k=0;k<nd->nparams;k++)
        f->param_type[k]=nat_type(c,nd->params[k]);
}

static int native_address(Compiler *c,int index,int *token)
{
    const NativeDef *nd=&native_table[index];
    *token=(int)MC_FN_BASE+MC_TARGETS+nd->id;
    uint16_t *sig=&c->p->native_signature[nd->id];
    if (!*sig) {
        FuncDef f={0};
        native_prototype(c,nd,&f);
        if (c->err) return TY_INT;
        *sig=function_signature(c,f.ret_type,f.nparams,f.param_type,f.variadic);
    }
    return type_ptr(c,*sig);
}

static int native_expression(Compiler *c,int index,Expr *e)
{
    int line=c->tok.line;
    advance(c);
    if (tok_is_op(c,T_LPAREN)) {
        FuncDef f={0};
        native_prototype(c,&native_table[index],&f);
        return !c->err && parse_call(c,-1,&f,0,e);
    }
    int token;
    e->type=native_address(c,index,&token);
    e->lval=0;
    emit_push(c,token,line);
    return !c->err;
}

/* Handles '#include <header>'.  The header name is read straight from the
   source text because '<' would otherwise be lexed as an operator. */
static void parse_include(Compiler *c)
{
    int line = c->tok.line;
    advance(c); /* '#' */

    if (!is_kw(c, "include")) {
        fail_at(c, line, "only #include is supported");
        return;
    }

    const char *s = c->src;
    int i = c->pos; /* the lexer already sits just past "include" */
    while (s[i] == ' ' || s[i] == '\t')
        i++;

    if (s[i] == '"') {
        fail_at(c, line, "quoted includes must start a line");
        return;
    }
    if (s[i] != '<') {
        fail_at(c, line, "expected '<' after #include");
        return;
    }
    i++;

    char name[32];
    int n = 0;
    while (s[i] && s[i] != '>' && s[i] != '\n') {
        if (n < (int)sizeof(name) - 1)
            name[n++] = s[i];
        i++;
    }
    name[n] = 0;
    if (s[i] != '>') {
        fail_at(c, line, "expected '>' after the header name");
        return;
    }
    i++;

    c->pos = i;
    next_token(c);
    if (c->err)
        return;

    int hdr = -1;
    if (strcmp(name, "stdio.h") == 0) hdr = HDR_STDIO;
    else if (strcmp(name, "stdlib.h") == 0) hdr = HDR_STDLIB;
    else if (strcmp(name, "string.h") == 0) hdr = HDR_STRING;
    else if (strcmp(name, "math.h") == 0) hdr = HDR_MATH;
    else if (!strcmp(name,"ctype.h")) hdr = HDR_CTYPE;
    else if (!strcmp(name,"stdbool.h")) hdr = HDR_BOOL;
    else if (!strcmp(name,"stdint.h")) hdr = HDR_INT;
    else if (!strcmp(name,"stddef.h")) hdr = HDR_DEF;
    else if (!strcmp(name,"limits.h")) hdr = HDR_LIMITS;
    else if (!strcmp(name,"float.h")) hdr = HDR_FLOAT;
    else if (!strcmp(name,"stdarg.h")) hdr = HDR_VA;
    else if (!strcmp(name,"assert.h")) hdr = HDR_ASSERT;
    else if (strcmp(name, "gint.h") == 0) hdr = HDR_GINT;
    else if (!strcmp(name,"time.h")) hdr = HDR_TIME;
    else {
        fail_at(c, line,
                "unknown built-in header; use quotes for local .h files");
        return;
    }

    if (included[hdr])
        return;
    included[hdr] = 1;
    /* Preserve conflict diagnostics even for declarations before #include. */
    for (int i=0;i<nsyms;i++) {
        int n=native_index(syms[i].name);
        if (n>=0 && native_table[n].hdr==hdr) {
            fail_at(c,line,"conflicting declaration of a library function");
            return;
        }
    }
    if ((hdr == HDR_DEF || hdr == HDR_STDLIB || hdr == HDR_STDIO || hdr == HDR_STRING)
        && !find_sym("size_t")) declare_sym(c,"size_t",SYM_ALIAS,1,TY_UINT,0,0);
    if (hdr == HDR_STDIO) declare_sym(c,"FILE",SYM_ALIAS,1,TY_VOID,0,0);
    if (hdr == HDR_TIME) declare_sym(c,"clock_t",SYM_ALIAS,1,TY_I64,0,0);
    if (hdr == HDR_TIME) declare_sym(c,"time_t",SYM_ALIAS,1,TY_I64,0,0);
    if (hdr == HDR_GINT) {
        static const char *const names[]={
            "year","month","day","hour","minute","second","weekday","millisecond"
        };
        if (nstructs>=MAX_STRUCTS || nfields+8>MAX_FIELDS) {
            fail_at(c,line,"no room for datetime_t");
            return;
        }
        int si=nstructs++;
        structs[si]=(StructDef){.name="@datetime",.first_field=nfields,
            .nfields=8,.size=32,.align=4,.complete=1};
        for (int i=0;i<8;i++) {
            FieldDef *f=&fields[nfields++];
            strcpy(f->name,names[i]);
            f->type=TY_INT;
            f->offset=4*i;
        }
        datetime_type=type_struct(c,si);
        declare_sym(c,"datetime_t",SYM_ALIAS,1,datetime_type,0,0);
    }
    if (hdr == HDR_VA) declare_sym(c,"va_list",SYM_ALIAS,1,TY_VA,0,0);
    if (hdr == HDR_BOOL) declare_sym(c,"bool",SYM_ALIAS,1,TY_BOOL,0,0);
    if (hdr == HDR_INT) declare_sym(c,"int8_t",SYM_ALIAS,1,TY_CHAR,0,0);
    if (hdr == HDR_INT) declare_sym(c,"uint8_t",SYM_ALIAS,1,TY_UCHAR,0,0);
    if (hdr == HDR_INT) declare_sym(c,"int16_t",SYM_ALIAS,1,TY_SHORT,0,0);
    if (hdr == HDR_INT) declare_sym(c,"uint16_t",SYM_ALIAS,1,TY_USHORT,0,0);
    if (hdr == HDR_INT) declare_sym(c,"int64_t",SYM_ALIAS,1,TY_I64,0,0);
    if (hdr == HDR_INT) declare_sym(c,"uint64_t",SYM_ALIAS,1,TY_U64,0,0);
    if (hdr == HDR_INT) declare_sym(c,"int32_t",SYM_ALIAS,1,TY_INT,0,0);
    if (hdr == HDR_INT) declare_sym(c,"uint32_t",SYM_ALIAS,1,TY_UINT,0,0);
    if (hdr == HDR_INT) declare_sym(c,"intptr_t",SYM_ALIAS,1,TY_INT,0,0);
    if (hdr == HDR_INT) declare_sym(c,"uintptr_t",SYM_ALIAS,1,TY_UINT,0,0);
    if (hdr == HDR_DEF) declare_sym(c,"ptrdiff_t",SYM_ALIAS,1,TY_INT,0,0);

    if (hdr == HDR_GINT)
        register_consts(c, gint_consts, sizeof(gint_consts) / sizeof(gint_consts[0]));
}

/* ---- Preprocessor (#define) ------------------------------------------ */

/* One level of a function-like expansion: the body is scanned with the
   argument text of the invocation substituted for the parameters. */
typedef struct PPFrame {
    const Macro *m;
    const struct PPFrame *parent;
    const char *arg[MAX_MPARAMS];
    const char *arg_end[MAX_MPARAMS];
} PPFrame;


static int   nmacros;
static char  pp_out[PP_OUT_MAX];
static int   pp_len;
static const char *pp_err;
static int   pp_err_line;
static int   pp_line;

static void pp_fail(int line, const char *msg)
{
    if (!pp_err) {
        pp_err = msg;
        pp_err_line = line;
    }
}

static int pp_put(const char *s, int n)
{
    if (n < 0 || pp_len + n >= PP_OUT_MAX) {
        pp_fail(pp_line, "macro expansion is too long");
        return 0;
    }
    memcpy(pp_out + pp_len, s, (size_t)n);
    pp_len += n;
    return 1;
}

static int pp_find_macro(const char *name)
{
    for (int i = 0; i < nmacros; i++)
        if (strcmp(macros[i].name, name) == 0)
            return i;
    return -1;
}

static int pp_find_param(const PPFrame *f, const char *name)
{
    if (!f || !f->m || f->m->nparams < 0)
        return -1;
    for (int i = 0; i < f->m->nparams; i++)
        if (strcmp(f->m->params[i], name) == 0)
            return i;
    return -1;
}

/* Position just past the string or character literal starting at s. */
static const char *pp_skip_quoted(const char *s, const char *end, char quote)
{
    s++;
    while (s < end && *s != quote) {
        if (*s == '\\' && s + 1 < end)
            s++;
        s++;
    }
    if (s < end)
        s++;
    return s;
}

/* Position just past the comment starting at s. */
static const char *pp_skip_comment(const char *s, const char *end)
{
    if (s[1] == '/') {
        s += 2;
        while (s < end && *s != '\n')
            s++;
        return s;
    }
    s += 2;
    while (s < end) {
        if (s[0] == '*' && s + 1 < end && s[1] == '/')
            return s + 2;
        s++;
    }
    return end;
}

/* Position just past the numeric literal at s, mirroring scan_number(). */
static const char *pp_skip_number(const char *s, const char *end)
{
    if (s[0] == '0' && s + 1 < end && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        while (s < end && is_hex_digit(*s))
            s++;
        while (s < end && (*s == 'u' || *s == 'U' || *s == 'l' || *s == 'L'))
            s++;
        return s;
    }
    while (s < end && is_digit(*s))
        s++;
    if (s < end && *s == '.') {
        s++;
        while (s < end && is_digit(*s))
            s++;
    }
    if (s < end && (*s == 'e' || *s == 'E')) {
        const char *save = s;
        s++;
        if (s < end && (*s == '+' || *s == '-'))
            s++;
        if (s < end && is_digit(*s)) {
            while (s < end && is_digit(*s))
                s++;
        }
        else {
            s = save;
        }
    }
    while (s < end && (*s == 'f' || *s == 'F' || *s == 'l' || *s == 'L' ||
                       *s == 'u' || *s == 'U'))
        s++;
    return s;
}

static void pp_run(const char *s, const char *end, int depth, int top,
                   const PPFrame *frame);
static const char *pp_define(const char *p, const char *end);

/* Keep the expanded line ranges so diagnostics and bytecode still point
   into the editor's main document, even after nested includes. */
#define PP_HEADERS 16
#define PP_NEST 6
typedef struct {
    char path[256];
    int start, after, parent;
} HeaderInfo;
static HeaderInfo headers[PP_HEADERS];
static int header_count, parent_header, nesting;
static McHeaderReader read_header;
static const char *base_dir;
static char include_error[MC_MAX_ERROR];

static int local_line(int line, int parent)
{
    int n = line - (parent < 0 ? 0 : headers[parent].start - 1);
    for (int i = 0; i < header_count; i++) {
        HeaderInfo *h = &headers[i];
        if (h->parent == parent && h->after <= line)
            n -= h->after - h->start;
    }
    return n;
}

static int source_line(int line, char *error)
{
    if (line <= 0) return line;
    for (int i = header_count-1; i >= 0; i--) {
        HeaderInfo *h = &headers[i];
        if (line < h->start || line >= h->after) continue;
        if (error) {
            char reason[MC_MAX_ERROR];
            strcpy(reason, error);
            const char *file = strrchr(h->path, '/');
            snprintf(error, MC_MAX_ERROR, "%.30s:%d: %.48s",
                     file ? file+1 : h->path, local_line(line,i), reason);
        }
        while (h->parent >= 0) h = &headers[h->parent];
        line = h->start;
        break;
    }
    return local_line(line,-1);
}

static int same_header(const char *a, const char *b)
{
    while (*a && *b) {
        char x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x += 'a'-'A';
        if (y >= 'A' && y <= 'Z') y += 'a'-'A';
        if (x != y) return 0;
    }
    return *a == *b;
}

/* Resolve relative to the including file. A leading slash means storage root. */
static int resolve_header(char path[256], const char *s, const char *end)
{
    if (s == end || end[-1] == '/') return 0;
    const char *base = parent_header < 0 ? base_dir : headers[parent_header].path;
    int n = parent_header < 0 ? (int)strlen(base) : (int)(strrchr(base,'/')-base);
    if (s < end && *s == '/') n = 0;
    while (n && base[n-1] == '/') n--;
    if (n >= 256) return 0;
    memcpy(path,base,n);
    while (s < end) {
        const char *part = s;
        while (s < end && *s != '/') {
            if (*s == 92 || *s == ':') return 0;
            s++;
        }
        int len = (int)(s-part);
        if (s < end) s++;
        if (!len || (len == 1 && *part == '.')) continue;
        if (len == 2 && !memcmp(part,"..",2)) {
            if (!n) return 0;
            while (n && path[--n] != '/') {}
            continue;
        }
        if (n + len + 1 >= 256) return 0;
        path[n++] = '/';
        memcpy(path+n,part,len);
        n += len;
    }
    path[n] = 0;
    return n >= 4 && path[n-2] == '.' && (path[n-1]=='h' || path[n-1]=='H');
}

static void include_local(const char *s, const char *end)
{
    static char path[256];
    if (!read_header) { pp_fail(pp_line,"no header reader"); return; }
    if (!resolve_header(path,s,end)) { pp_fail(pp_line,"invalid .h path"); return; }
    /* MiniC imports each normalized header once per compilation. */
    for (int i=0; i<header_count; i++)
        if (same_header(headers[i].path,path)) return;
    if (header_count >= PP_HEADERS || nesting >= PP_NEST) {
        pp_fail(pp_line,"header count or depth limit exceeded");
        return;
    }
    const char *text = NULL;
    const char *reason = read_header(path, &text);
    if (reason || !text) {
        snprintf(include_error,sizeof include_error,"%.24s: %.67s",
                 reason ? reason : "cannot read",strrchr(path,'/')+1);
        pp_fail(pp_line,include_error);
        return;
    }
    int id = header_count++;
    HeaderInfo *h = &headers[id];
    strcpy(h->path,path);
    h->parent = parent_header;
    h->start = pp_line;
    parent_header = id;
    nesting++;
    if (!strncmp(text,"\xef\xbb\xbf",3)) text += 3;
    pp_run(text,text+strlen(text),0,1,NULL);
    if (!pp_err && pp_put("\n",1)) pp_line++;
    h->after = pp_line + !!pp_err;
    nesting--;
    parent_header = h->parent;
}

static const char *source_name;
static const struct { const char *header,*name,*text; } presets[] = {
    {"<stdbool.h>","true","1"},
    {"<stdbool.h>","false","0"},
    {"<stdbool.h>","__bool_true_false_are_defined","1"},
    {"<stdio.h>","SEEK_SET","0"},
    {"<stdio.h>","SEEK_CUR","1"},
    {"<stdio.h>","SEEK_END","2"},
    {"<stdio.h>","EOF","(-1)"},
    {"<stdlib.h>","RAND_MAX","65535"},
    {"<stdlib.h>","EXIT_SUCCESS","0"},
    {"<stdlib.h>","EXIT_FAILURE","1"},
    {"<time.h>","CLOCKS_PER_SEC","1000"},
    {"<limits.h>","CHAR_BIT","8"},
    {"<limits.h>","CHAR_MAX","127"},
    {"<limits.h>","CHAR_MIN","(-128)"},
    {"<limits.h>","SCHAR_MIN","(-128)"},
    {"<limits.h>","SCHAR_MAX","127"},
    {"<limits.h>","UCHAR_MAX","255"},
    {"<limits.h>","SHRT_MIN","(-32768)"},
    {"<limits.h>","SHRT_MAX","32767"},
    {"<limits.h>","USHRT_MAX","65535"},
    {"<limits.h>","INT_MIN","(-2147483647-1)"},
    {"<limits.h>","INT_MAX","2147483647"},
    {"<limits.h>","UINT_MAX","((unsigned)-1)"},
    {"<limits.h>","LONG_MIN","(-2147483647-1)"},
    {"<limits.h>","LONG_MAX","2147483647"},
    {"<limits.h>","ULONG_MAX","((unsigned)-1)"},
    {"<float.h>","FLT_RADIX","2"},
    {"<float.h>","FLT_DIG","6"},
    {"<float.h>","DBL_DIG","15"},
    {"<float.h>","FLT_MIN","1.17549435e-38"},
    {"<float.h>","FLT_MAX","3.40282346e38"},
    {"<float.h>","DBL_MIN","2.2250738585072014e-308"},
    {"<float.h>","DBL_MAX","1.7976931348623157e308"},
    {"<float.h>","FLT_EPSILON","1.1920928955078125e-7"},
    {"<float.h>","DBL_EPSILON","2.220446049250313e-16"},
    {"<math.h>","M_PI","3.141592653589793"},
    {"<math.h>","M_PI_2","1.5707963267948966"},
    {"<math.h>","M_PI_4","0.7853981633974483"},
    {"<math.h>","M_E","2.718281828459045"},
    {"<math.h>","M_SQRT2","1.4142135623730951"},
    {"<stdint.h>","INT8_MIN","(-128)"},
    {"<stdint.h>","INT8_MAX","127"},
    {"<stdint.h>","UINT8_MAX","255"},
    {"<stdint.h>","INT16_MIN","(-32768)"},
    {"<stdint.h>","INT16_MAX","32767"},
    {"<stdint.h>","UINT16_MAX","65535"},
    {"<stdint.h>","INT32_MIN","(-2147483647-1)"},
    {"<stdint.h>","INT32_MAX","2147483647"},
    {"<stdint.h>","UINT32_MAX","((unsigned)-1)"},
    {"<stdint.h>","INT64_MIN","(-9223372036854775807LL-1LL)"},
    {"<stdint.h>","INT64_MAX","9223372036854775807LL"},
    {"<stdint.h>","UINT64_MAX","18446744073709551615ULL"},
    {"<limits.h>","LLONG_MIN","(-9223372036854775807LL-1LL)"},
    {"<limits.h>","LLONG_MAX","9223372036854775807LL"},
    {"<limits.h>","ULLONG_MAX","18446744073709551615ULL"},
    {"<stdint.h>","SIZE_MAX","((unsigned)-1)"},
};
static unsigned char preset_enabled[sizeof presets / sizeof *presets];

static int preset_index(const char *name)
{
    for (unsigned i=0;i<sizeof preset_enabled;i++)
        if (preset_enabled[i]==1 && !strcmp(name,presets[i].name)) return (int)i;
    return -1;
}

static int pp_defined(const char *name)
{
    return pp_find_macro(name)>=0 || preset_index(name)>=0 ||
           !strcmp(name,"__LINE__") || !strcmp(name,"__FILE__");
}

/* Small integer expression evaluator for preprocessing conditions. */
typedef struct { const char *p,*end; } Guard;
static void blanks(Guard *g)
{
    while (g->p<g->end && (*g->p==' ' || *g->p=='\t' || *g->p=='\r')) g->p++;
}
static int match_guard(Guard *g,const char *op)
{
    blanks(g);
    int n=(int)strlen(op);
    if (g->end-g->p<n || memcmp(g->p,op,n)) return 0;
    g->p+=n;
    return 1;
}
static void guard_name(Guard *g,char *out)
{
    blanks(g);
    int n=0;
    while (g->p<g->end && is_ident_char(*g->p) && n<MC_MAX_NAME-1)
        out[n++]=*g->p++;
    if (!n) pp_fail(pp_line,"expected macro name");
    out[n]=0;
}
static int32_t guard_expr(Guard *g,int min,int depth,int eval)
{
    if (depth>16 || pp_err) { pp_fail(pp_line,"conditional too deep"); return 0; }
    int32_t a=0;
    if (match_guard(g,"(")) {
        a=guard_expr(g,1,depth+1,eval);
        if (!match_guard(g,")")) pp_fail(pp_line,"missing ')' in #if");
    } else if (match_guard(g,"!")) a=!guard_expr(g,11,depth+1,eval);
    else if (match_guard(g,"~")) a=~guard_expr(g,11,depth+1,eval);
    else if (match_guard(g,"-")) a=(int32_t)(0u-(uint32_t)guard_expr(g,11,depth+1,eval));
    else if (match_guard(g,"+")) a=guard_expr(g,11,depth+1,eval);
    else if (g->p<g->end && is_digit(*g->p)) {
        char *tail;
        a=(int32_t)strtoul(g->p,&tail,0);
        g->p=tail;
        while (g->p<g->end && strchr("uUlL",*g->p)) g->p++;
    } else {
        char name[MC_MAX_NAME];
        guard_name(g,name);
        if (!strcmp(name,"defined")) {
            int par=match_guard(g,"(");
            guard_name(g,name);
            a=pp_defined(name);
            if (par && !match_guard(g,")")) pp_fail(pp_line,"expected ')'");
        } else if (!strcmp(name,"__LINE__")) a=local_line(pp_line,parent_header);
        else if (eval) {
            int m=pp_find_macro(name), b=preset_index(name);
            const char *body=m>=0 && macros[m].nparams<0 ? macros[m].body :
                             b>=0 ? presets[b].text : NULL;
            if (body) {
                Guard nested={body,body+strlen(body)};
                a=guard_expr(&nested,1,depth+1,eval);
                blanks(&nested);
                if (nested.p!=nested.end) pp_fail(pp_line,"invalid macro in #if");
            }
        }
    }
    static const char *ops[]={"||","&&","==","!=","<=",">=","<<",">>","|","^","&","<",">","+","-","*","/","%"};
    static const int prec[]={1,2,6,6,7,7,8,8,3,4,5,7,7,9,9,10,10,10};
    while (!pp_err) {
        blanks(g);
        if (g->end-g->p>=2 && !memcmp(g->p,"//",2)) { g->p=g->end; break; }
        Guard t=*g;
        int op=0;
        while (op<18 && !match_guard(&t,ops[op])) op++;
        if (op==18 || prec[op]<min) break;
        *g=t;
        int run=eval && !(op==0 && a) && !(op==1 && !a);
        int32_t b=guard_expr(g,prec[op]+1,depth+1,run);
        if (!eval) continue;
        if ((op==16 || op==17) && (!b || (a==INT32_MIN && b==-1))) {
            pp_fail(pp_line,"invalid division in #if"); return 0;
        }
        switch(op) {
        case 0:a=a||b;break; case 1:a=a&&b;break;
        case 2:a=a==b;break; case 3:a=a!=b;break;
        case 4:a=a<=b;break; case 5:a=a>=b;break;
        case 6:a=(int32_t)((uint32_t)a<<(b&31));break; case 7:a>>=(b&31);break;
        case 8:a|=b;break; case 9:a^=b;break; case 10:a&=b;break;
        case 11:a=a<b;break; case 12:a=a>b;break;
        case 13:a=(int32_t)((uint32_t)a+b);break; case 14:a=(int32_t)((uint32_t)a-b);break;
        case 15:a=(int32_t)((uint32_t)a*b);break; case 16:a/=b;break; case 17:a%=b;break;
        }
    }
    return a;
}

/* Copies [s,end) to the output, expanding macros on the way.  Only the top
   level handles directives and writes newlines, so the line numbers of the
   original source stay intact; text produced by a macro never introduces a
   line of its own. */
static void pp_run(const char *s, const char *end, int depth, int top,
                   const PPFrame *frame)
{
    int levels = 0;
    unsigned char active[17] = {1}, seen_else[17] = {0}, taken[17] = {0};
    int bol = 1;   /* nothing but blanks since the last newline */

    while (s < end && !pp_err) {
        char ch = *s;

        if (ch == '\n') {
            if (top) {
                if (!pp_put("\n", 1))
                    return;
                pp_line++;
                bol = 1;
            }
            s++;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r') {
            if (!pp_put(s, 1))
                return;
            s++;
            continue;
        }
        if (top && bol && ch == '#') {
            const char *p = s + 1;
            char word[16];
            int n = 0;
            while (p < end && (*p == ' ' || *p == '\t'))
                p++;
            while (p < end && is_ident_char(*p)) {
                if (n < (int)sizeof(word) - 1)
                    word[n++] = *p;
                p++;
            }
            word[n] = 0;

            const char *e = p;
            while (e < end && *e != '\n') e++;
            while (p < e && (*p == ' ' || *p == '\t')) p++;
            if (!strcmp(word,"if") || !strcmp(word,"elif")) {
                if (!strcmp(word,"if")) {
                    if (levels==16) { pp_fail(pp_line,"conditional too deep"); return; }
                    levels++; seen_else[levels]=taken[levels]=0;
                } else if (!levels || seen_else[levels]) {
                    pp_fail(pp_line,"unexpected #elif"); return;
                }
                Guard g={p,e};
                active[levels]=active[levels-1] && !taken[levels] && guard_expr(&g,1,0,1);
                if (active[levels-1] && !taken[levels] && g.p!=e)
                    pp_fail(pp_line,"invalid #if expression");
                taken[levels]|=active[levels];
                s=e;
            }
            else if (!strcmp(word,"ifndef") || !strcmp(word,"ifdef")) {
                const char *a = p;
                while (p < e && is_ident_char(*p)) p++;
                if (p == a || p-a >= MC_MAX_NAME || levels == 16) {
                    pp_fail(pp_line,"invalid conditional guard"); return;
                }
                char guard[MC_MAX_NAME];
                memcpy(guard,a,p-a);
                guard[p-a] = 0;
                int defined = pp_defined(guard);
                int condition = !strcmp(word,"ifndef") ? !defined : defined;
                active[levels+1] = active[levels] && condition;
                seen_else[++levels] = 0; taken[levels]=active[levels];
                s = e;
            }
            else if (!strcmp(word,"else")) {
                if (!levels || seen_else[levels]) { pp_fail(pp_line,"unexpected #else"); return; }
                seen_else[levels] = 1;
                active[levels] = active[levels-1] && !taken[levels];
                s = e;
            }
            else if (!strcmp(word,"endif")) {
                if (!levels) { pp_fail(pp_line,"unexpected #endif"); return; }
                levels--;
                s = e;
            }
            else if (!active[levels]) s = e;
            else if (!strcmp(word,"undef")) {
                Guard g={p,e}; char name[MC_MAX_NAME];
                guard_name(&g,name);
                int i=pp_find_macro(name), b=preset_index(name);
                if (i>=0) macros[i]=macros[--nmacros];
                if (b>=0) preset_enabled[b]=2;
                s=e;
            }
            else if (!strcmp(word,"error")) {
                snprintf(include_error,sizeof include_error,"%.*s",(int)(e-p),p);
                pp_fail(pp_line,include_error[0]?include_error:"#error"); return;
            }
            else if (!strcmp(word,"pragma") && e-p >= 4 && !memcmp(p,"once",4)
                     && (p+4 == e || !is_ident_char(p[4]))) s = e;
            else if (!strcmp(word,"include")) {
                if (p < e && *p == '"') {
                    const char *a = ++p;
                    while (p < e && *p != '"') p++;
                    if (p == e) { pp_fail(pp_line,"missing closing quote in #include"); return; }
                    include_local(a,p);
                    s = p+1;
                } else {
                    for (unsigned i=0;i<sizeof preset_enabled;i++) {
                        size_t len=strlen(presets[i].header);
                        if (!preset_enabled[i] && (size_t)(e-p)>=len && !memcmp(p,presets[i].header,len))
                            preset_enabled[i]=1;
                    }
                    if (!pp_put(s,(int)(e-s))) return;
                    s = e;
                }
            }
            else if (strcmp(word, "define") == 0) {
                s = pp_define(p, end);
            }
            else {
                pp_fail(pp_line, "unsupported preprocessor directive");
                return;
            }
            bol = 1;
            continue;
        }
        bol = 0;
        if (!active[levels]) {
            while (s < end && *s != '\n') s++;
            continue;
        }

        if (ch == '/' && s + 1 < end && (s[1] == '/' || s[1] == '*')) {
            const char *e = pp_skip_comment(s, end);
            if (top) {
                for (const char *q = s; q < e; q++)
                    if (*q == '\n')
                        pp_line++;
                if (!pp_put(s, (int)(e - s)))
                    return;
            }
            else if (!pp_put(" ", 1)) {
                return;
            }
            s = e;
            continue;
        }
        if (ch == '"' || ch == '\'') {
            const char *e = pp_skip_quoted(s, end, ch);
            if (!pp_put(s, (int)(e - s)))
                return;
            s = e;
            continue;
        }
        if (is_digit(ch) || (ch == '.' && s + 1 < end && is_digit(s[1]))) {
            const char *e = pp_skip_number(s, end);
            if (!pp_put(s, (int)(e - s)))
                return;
            s = e;
            continue;
        }
        if (is_ident_start(ch)) {
            const char *ids = s;
            char name[MC_MAX_NAME];
            int n = 0;
            while (s < end && is_ident_char(*s)) {
                if (n < MC_MAX_NAME - 1)
                    name[n++] = *s;
                s++;
            }
            name[n] = 0;

            int pi = pp_find_param(frame, name);
            if (pi >= 0) {
                if (depth >= PP_DEPTH_MAX) {
                    pp_fail(pp_line, "macro expansion is too deep");
                    return;
                }
                pp_run(frame->arg[pi], frame->arg_end[pi], depth + 1, 0,
                       frame->parent);
                continue;
            }

            if (!strcmp(name,"__LINE__")) {
                char num[16];
                int len=snprintf(num,sizeof num,"%d",local_line(pp_line,parent_header));
                pp_put(num,len); continue;
            }
            if (!strcmp(name,"__FILE__")) {
                const char *path=parent_header<0 ? source_name : headers[parent_header].path;
                pp_put("\"",1);
                while (*path) {
                    if (*path=='"' || *path=='\\') pp_put("\\",1);
                    pp_put(path++,1);
                }
                pp_put("\"",1); continue;
            }
            int mi = pp_find_macro(name);
            if (mi<0) {
                int b=preset_index(name);
                if (b>=0) { pp_put(presets[b].text,(int)strlen(presets[b].text)); continue; }
            }
            if (mi >= 0 && !macros[mi].active) {
                Macro *m = &macros[mi];

                if (m->nparams < 0) {
                    if (depth >= PP_DEPTH_MAX) {
                        pp_fail(pp_line, "macro expansion is too deep");
                        return;
                    }
                    m->active = 1;
                    pp_run(m->body, m->body + m->body_len, depth + 1, 0, frame);
                    m->active = 0;
                    continue;
                }

                /* A function-like macro only expands when '(' follows. */
                const char *t = s;
                int nl = 0;
                while (t < end && (*t == ' ' || *t == '\t' || *t == '\r' ||
                                   *t == '\n')) {
                    if (*t == '\n')
                        nl++;
                    t++;
                }
                if (t >= end || *t != '(') {
                    if (!pp_put(ids, (int)(s - ids)))
                        return;
                    continue;
                }
                t++;

                const char *arg[MAX_MPARAMS];
                const char *arg_end[MAX_MPARAMS];
                int nargs = 0;
                while (t < end && (*t == ' ' || *t == '\t' || *t == '\r' ||
                                   *t == '\n')) {
                    if (*t == '\n')
                        nl++;
                    t++;
                }
                if (t < end && *t == ')') {
                    t++;
                }
                else {
                    for (;;) {
                        const char *as = t;
                        int pdepth = 0;
                        while (t < end) {
                            char c2 = *t;
                            if (c2 == '"' || c2 == '\'') {
                                t = pp_skip_quoted(t, end, c2);
                                continue;
                            }
                            if (c2 == '/' && t + 1 < end &&
                                (t[1] == '/' || t[1] == '*')) {
                                const char *ce = pp_skip_comment(t, end);
                                for (const char *q = t; q < ce; q++)
                                    if (*q == '\n')
                                        nl++;
                                t = ce;
                                continue;
                            }
                            if (c2 == '\n')
                                nl++;
                            if (c2 == '(')
                                pdepth++;
                            else if (c2 == ')') {
                                if (pdepth == 0)
                                    break;
                                pdepth--;
                            }
                            else if (c2 == ',' && pdepth == 0) {
                                break;
                            }
                            t++;
                        }
                        if (nargs >= MAX_MPARAMS) {
                            pp_fail(pp_line, "too many macro arguments");
                            return;
                        }
                        arg[nargs] = as;
                        arg_end[nargs] = t;
                        nargs++;
                        if (t < end && *t == ',') {
                            t++;
                            continue;
                        }
                        break;
                    }
                    if (t >= end || *t != ')') {
                        pp_fail(pp_line, "missing ')' in a macro invocation");
                        return;
                    }
                    t++;
                }

                if (nargs != m->nparams) {
                    pp_fail(pp_line, "wrong number of arguments for a macro");
                    return;
                }
                if (depth >= PP_DEPTH_MAX) {
                    pp_fail(pp_line, "macro expansion is too deep");
                    return;
                }

                PPFrame f;
                f.m = m;
                f.parent = frame;
                for (int i = 0; i < nargs; i++) {
                    f.arg[i] = arg[i];
                    f.arg_end[i] = arg_end[i];
                }
                m->active = 1;
                pp_run(m->body, m->body + m->body_len, depth + 1, 0, &f);
                m->active = 0;

                if (top) {
                    for (int i = 0; i < nl; i++) {
                        if (!pp_put("\n", 1))
                            return;
                        pp_line++;
                    }
                }
                s = t;
                bol = 0;
                continue;
            }

            if (!pp_put(ids, (int)(s - ids)))
                return;
            continue;
        }

        if (!pp_put(s, 1))
            return;
        s++;
    }
    if (levels && !pp_err) pp_fail(pp_line,"missing #endif");
}

/* Parses the rest of a #define line, p pointing just past "define".
   Returns the position at the end of the directive. */
static const char *pp_define(const char *p, const char *end)
{
    char name[MC_MAX_NAME];
    int n = 0;

    while (p < end && (*p == ' ' || *p == '\t'))
        p++;
    if (p >= end || !is_ident_start(*p)) {
        pp_fail(pp_line, "expected a macro name");
        return end;
    }
    const char *ns = p;
    while (p < end && is_ident_char(*p)) {
        if (n < MC_MAX_NAME - 1)
            name[n++] = *p;
        p++;
    }
    name[n] = 0;
    if (p - ns >= MC_MAX_NAME) {
        pp_fail(pp_line, "macro name is too long");
        return end;
    }
    if (pp_find_macro(name) >= 0) {
        pp_fail(pp_line, "macro is already defined");
        return end;
    }
    if (nmacros >= MAX_MACROS) {
        pp_fail(pp_line, "too many macros");
        return end;
    }

    Macro *m = &macros[nmacros];
    memset(m, 0, sizeof(*m));
    strncpy(m->name, name, MC_MAX_NAME - 1);
    m->nparams = -1;

    if (p < end && *p == '(') {
        p++;
        m->nparams = 0;
        while (p < end && (*p == ' ' || *p == '\t'))
            p++;
        if (p < end && *p == ')') {
            p++;
        }
        else {
            for (;;) {
                while (p < end && (*p == ' ' || *p == '\t'))
                    p++;
                if (p + 2 < end && p[0] == '.' && p[1] == '.' && p[2] == '.') {
                    pp_fail(pp_line, "variadic macros are not supported");
                    return end;
                }
                if (p >= end || !is_ident_start(*p)) {
                    pp_fail(pp_line, "expected a macro parameter");
                    return end;
                }
                if (m->nparams >= MAX_MPARAMS) {
                    pp_fail(pp_line, "too many macro parameters");
                    return end;
                }
                int k = 0;
                while (p < end && is_ident_char(*p)) {
                    if (k < MC_MAX_NAME - 1)
                        m->params[m->nparams][k++] = *p;
                    p++;
                }
                m->params[m->nparams][k] = 0;
                m->nparams++;
                while (p < end && (*p == ' ' || *p == '\t'))
                    p++;
                if (p < end && *p == ',') {
                    p++;
                    continue;
                }
                if (p < end && *p == ')') {
                    p++;
                    break;
                }
                pp_fail(pp_line, "expected ',' or ')' in the macro parameters");
                return end;
            }
        }
    }

    /* The body runs to the end of the line; a backslash joins the next one. */
    int blen = 0;
    while (p < end && *p != '\n') {
        char ch = *p;

        if (ch == '\\' && p + 1 < end && p[1] == '\n') {
            p += 2;
            if (!pp_put("\n", 1))
                return end;
            pp_line++;
            continue;
        }
        if (ch == '\\' && p + 2 < end && p[1] == '\r' && p[2] == '\n') {
            p += 3;
            if (!pp_put("\n", 1))
                return end;
            pp_line++;
            continue;
        }
        if (ch == '/' && p + 1 < end && (p[1] == '/' || p[1] == '*')) {
            const char *e = pp_skip_comment(p, end);
            for (const char *q = p; q < e; q++) {
                if (*q == '\n') {
                    if (!pp_put("\n", 1))
                        return end;
                    pp_line++;
                }
            }
            if (blen < MACRO_BODY_MAX - 1)
                m->body[blen++] = ' ';
            p = e;
            continue;
        }
        if (ch == '"' || ch == '\'') {
            const char *e = pp_skip_quoted(p, end, ch);
            int len = (int)(e - p);
            if (blen + len >= MACRO_BODY_MAX) {
                pp_fail(pp_line, "macro body is too long");
                return end;
            }
            memcpy(m->body + blen, p, (size_t)len);
            blen += len;
            p = e;
            continue;
        }
        if (ch == '#') {
            if (p + 1 < end && p[1] == '#') {
                pp_fail(pp_line, "token pasting (##) is not supported");
                return end;
            }
            if (m->nparams >= 0) {
                pp_fail(pp_line, "stringification (#) is not supported");
                return end;
            }
        }
        if (blen >= MACRO_BODY_MAX - 1) {
            pp_fail(pp_line, "macro body is too long");
            return end;
        }
        m->body[blen++] = ch;
        p++;
    }
    m->body[blen] = 0;
    m->body_len = blen;
    nmacros++;
    return p;
}

/* ---- Program --------------------------------------------------------- */

static int parse_program(Compiler *c)
{
    while (!c->err && c->tok.kind != TK_EOF) {
        if (tok_is_op(c, T_HASH)) {
            parse_include(c);
            continue;
        }
        if (accept_op(c, T_SEMI))
            continue;

        int base, storage;
        LexState save = save_lex(c);
        if (!parse_decl_spec(c, &base, &storage)) {
            restore_lex(c, save);
            fail(c, "expected a declaration at file scope");
            return 0;
        }
        if (!parse_decl_list(c, base, 1, storage))
            return 0;
    }
    return !c->err;
}

int mc_compile(McProgram *p, const char *source)
{
    return mc_compile_headers(p,source,"",NULL);
}

int mc_compile_headers(McProgram *p, const char *source, const char *dir, McHeaderReader reader)
{
    return mc_compile_file(p,source,dir,reader,"main.c");
}

int mc_compile_file(McProgram *p,const char *source,const char *dir,McHeaderReader reader,const char *name)
{
    source_name=name ? name : "main.c";
    memset(preset_enabled,0,sizeof preset_enabled);
    parent_header = -1;
    header_count = nesting = 0;
    base_dir = dir ? dir : "";
    read_header = reader;
    memset(p, 0, sizeof(*p));
    p->data_size = 16;

    nmacros = 0;
    pp_len = 0;
    pp_err = NULL;
    pp_line = 1;
    pp_run(source, source + strlen(source), 0, 1, NULL);
    if (pp_err) {
        strncpy(p->error, pp_err, MC_MAX_ERROR - 1);
        p->error[MC_MAX_ERROR - 1] = 0;
        p->error_line = source_line(pp_err_line,p->error);
        return -1;
    }
    pp_out[pp_len] = 0;

    Compiler cc;
    memset(&cc, 0, sizeof(cc));
    cc.p = p;
    cc.src = pp_out;
    cc.pos = 0;
    cc.line = 1;
    cc.cur_func = -1;

    watch_count=watch_full=0;
    memset(statements,0,sizeof statements);
    ntypes = 0;
    nstructs = 0;
    nfields = 0;
    nsyms = 0;
    nfuncs = 0;
    nlabels = 0;
    ngotos = 0;
    nctxs = 0;
    nscopes = 0;
    ncall_patches = 0;
    for (int i = 0; i < HDR_COUNT; i++)
        included[i] = 0;
    types_init();

    next_token(&cc);
    parse_program(&cc);
    for (int i=0; !cc.err && i<nsyms; i++)
        if (syms[i].kind == SYM_VAR && syms[i].func == -3)
            fail(&cc,"undefined extern variable");

    if (!cc.err) {
        for (int i = 0; i < ncall_patches; i++) {
            int pc = call_patches[i].pc;
            FuncDef *f = &funcs[call_patches[i].func];
            if (f->entry < 0) {
                fail_at(&cc, cc.p->code[pc].line, "call to an undefined function");
                break;
            }
            cc.p->code[pc].a = (uint16_t)f->entry;
        }
    }

    for (int i=0;i<nfuncs && !cc.err;i++) {
        McTarget *t=&p->targets[i];
        if (!t->signature) continue;
        if (!funcs[i].defined) {fail(&cc,"address of undefined function");break;}
        t->entry=funcs[i].entry;
    }
    if (!cc.err) {
        Sym *ms = find_sym("main");
        if (!ms || ms->kind != SYM_FUNC || !funcs[ms->func].defined) {
            fail_at(&cc, cc.line, "the program must define main");
        }
        else {
            FuncDef *mf = &funcs[ms->func];
            int ok = types[mf->ret_type].kind != TY_STRUCT;
            for (int i = 0; i < mf->nparams; i++)
                if (types[mf->param_type[i]].kind == TY_STRUCT)
                    ok = 0;
            if (!ok) {
                fail_at(&cc, cc.line, "main must not take or return a struct");
            }
            else {
                int stub = p->ninstr;
                for (int i = 0; i < mf->nparams; i++)
                    emit_push(&cc, 0, 1);
                emit_a(&cc, OP_CALL, mf->entry, 1);
                emit(&cc, OP_POP, 1);
                emit(&cc, OP_HALT, 1);
                p->entry = stub;
            }
        }
    }

    if (cc.err) {
        strncpy(p->error, cc.errmsg, MC_MAX_ERROR - 1);
        p->error[MC_MAX_ERROR - 1] = 0;
        p->error_line = source_line(cc.errline,p->error);
        return -1;
    }
    if (header_count)
        for (int i=0; i<p->ninstr; i++)
            p->code[i].line = (uint16_t)source_line(p->code[i].line,NULL);
    return 0;
}

const char *mc_function(int pc)
{
    const char *name="startup";
    int best=-1;
    for (int i=0;i<nfuncs;i++) {
        FuncDef *f=&funcs[i];
        if (!f->native && f->defined && f->entry>best && f->entry<=pc) {
            best=f->entry; name=syms[f->symbol].name;
        }
    }
    return name;
}

int mc_variable(const McResult *r,int pc,int index,char *out,int cap)
{
    const char *name=NULL;
    int t=0,addr=0;
    for (int i=watch_count-1;i>=0;i--) {
        const Watch *w=&watches[i];
        if (w->first>pc || pc>=w->end || index--!=0) continue;
        name=w->name; t=w->type;
        addr=w->offset+(w->absolute ? 0 : r->fp);
        break;
    }
    if (!name) for (int i=0;i<nsyms;i++) {
        Sym *s=&syms[i];
        if (s->kind!=SYM_VAR || s->func==-2 || index--!=0) continue;
        name=s->name; t=s->type; addr=s->addr; break;
    }
    if (!name) {
        if (!watch_full || index) return 0;
        snprintf(out,cap,"Local watch limit: %d",WATCH_MAX);
        return 1;
    }
    if (!r->pool || addr<0 || addr>(int)r->capacity-types[t].size) return 0;
    const unsigned char *p=r->pool+addr;
    char value[48];
    switch (types[t].kind) {
    case TY_I64: case TY_U64: {
        uint64_t q; memcpy(&q,p,8);
        mc_format64(value,q,types[t].kind==TY_I64 ? 'd':'u');
        break;
    }
    case TY_BOOL: case TY_UCHAR: snprintf(value,sizeof value,"%u",(unsigned)*p); break;
    case TY_CHAR: snprintf(value,sizeof value,"%d",(int)(int8_t)*p); break;
    case TY_SHORT: case TY_USHORT: {
        uint16_t x; memcpy(&x,p,2);
        snprintf(value,sizeof value,"%d",types[t].kind==TY_SHORT ? (int)(int16_t)x : (int)x); break;
    }
    case TY_FLOAT: case TY_DOUBLE: {
        double d;
        if (types[t].kind==TY_FLOAT) { float f; memcpy(&f,p,4); d=f; }
        else memcpy(&d,p,8);
        snprintf(value,sizeof value,"%.7g",d); break;
    }
    case TY_ARRAY: case TY_STRUCT:
        snprintf(value,sizeof value,"%d bytes @%04x",types[t].size,(unsigned)addr); break;
    default: {
        uint32_t x; memcpy(&x,p,4);
        if (types[t].kind==TY_PTR) snprintf(value,sizeof value,"0x%08lx",(unsigned long)x);
        else if (types[t].kind==TY_UINT) snprintf(value,sizeof value,"%lu",(unsigned long)x);
        else snprintf(value,sizeof value,"%ld",(long)(int32_t)x);
    }}
    snprintf(out,cap,"%.18s = %s",name,value);
    return 1;
}
