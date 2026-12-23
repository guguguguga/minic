/*
 * MiniC - a small C compiler and stack VM for the Casio fx-CG50.
 *
 * This module is platform independent (no gint dependencies) so the same
 * sources can be compiled on the host for tests.
 *
 * Model
 *   - Every value on the VM stack is tagged (int / unsigned / float / double /
 *     pointer).  Structs and arrays never live on the stack: they are always
 *     referenced by their address.
 *   - All objects live in one flat byte-addressable memory:
 *       [0, data_size)          static data: globals, string literals, constants
 *       [heap_base, heap_end)  aligned heap growing up
 *       [heap_end, msp-spill)  free space shared by stack and heap
 *       [msp-spill, msp)       temporary values beyond inline capacity
 *       [msp, capacity)     call frames growing down
 *   - Variables are addressed either absolutely (globals) or relative to the
 *     frame pointer (locals and parameters).
 */
#ifndef MINIC_H
#define MINIC_H

#include <stdint.h>

/* ---- Limits ---------------------------------------------------------- */

#define MC_SOURCE_MAX    16384   /* source text bytes                     */
#define MC_MAX_INSTR     8192    /* bytecode instructions                 */
#define MC_DATA_MAX      16384   /* static data: globals + literals       */
#define MC_MEM_SIZE      65536   /* inline fallback; frame offsets stay 16-bit */
#define MC_STACK_SIZE    (MC_MEM_SIZE-16) /* largest possible frame */
#define MC_VAL_STACK     256     /* inline entries, overflow uses pool              */
#define MC_MAX_FRAMES    96      /* call depth                            */
#define MC_OUTPUT_MAX    4096    /* program output, including NUL         */
#define MC_MAX_ARGS      12      /* call arguments                        */
#define MC_MAX_ERROR     96      /* diagnostic text                       */
#define MC_INPUT_MAX     256     /* one line of scanf() input             */

/* ---- Runtime value kinds --------------------------------------------- */

enum { VK_INT = 0, VK_UINT, VK_FLOAT, VK_DOUBLE, VK_PTR, VK_I64, VK_U64 };

/* ---- Memory access kinds (operand of OP_LOAD / OP_STORE) -------------- */

enum { LK_I8 = 0, LK_U8, LK_I32, LK_U32, LK_F32, LK_F64, LK_I16, LK_U16, LK_BOOL, LK_I64, LK_U64 };
enum { CAST_I16 = 8, CAST_U16, CAST_BOOL, CAST_I8, CAST_U8 };

/* ---- Native functions ------------------------------------------------ */

enum {
    NAT_NONE = 0,
    NAT_ASSERT,
    NAT_TOUPPER,
    NAT_TOLOWER,
    NAT_ISXDIGIT,
    NAT_ISUPPER,
    NAT_ISSPACE,
    NAT_ISPUNCT,
    NAT_ISPRINT,
    NAT_ISLOWER,
    NAT_ISGRAPH,
    NAT_ISDIGIT,
    NAT_ISCNTRL,
    NAT_ISBLANK,
    NAT_ISALPHA,
    NAT_ISALNUM,
    NAT_ISINF,
    NAT_ISNAN,
    NAT_FMAX,
    NAT_FMIN,
    NAT_HYPOT,
    NAT_ATAN2,
    NAT_CBRT,
    NAT_TANH,
    NAT_COSH,
    NAT_SINH,
    NAT_TRUNC,
    NAT_ROUND,
    NAT_EXP2,
    NAT_LOG2,
    NAT_LOG10,
    NAT_STRTOK,
    NAT_MEMCHR,
    NAT_MEMMOVE,
    NAT_MEMCMP,
    NAT_STRSTR,
    NAT_STRRCHR,
    NAT_STRCHR,
    NAT_STRNCAT,
    NAT_STRNCPY,
    NAT_REALLOC,
    NAT_ATOF, NAT_STRTOL, NAT_STRTOUL, NAT_STRTOD,
    NAT_GETCHAR,
    NAT_SSCANF,
    NAT_SNPRINTF,
    NAT_SPRINTF,
    /* <stdio.h> */
    NAT_VPRINTF,
    NAT_VFPRINTF,
    NAT_VSPRINTF,
    NAT_VSNPRINTF,
    NAT_VSCANF,
    NAT_VFSCANF,
    NAT_VSSCANF,
    NAT_FOPEN,
    NAT_FCLOSE,
    NAT_FREAD,
    NAT_FWRITE,
    NAT_FSEEK,
    NAT_FTELL,
    NAT_REWIND,
    NAT_FGETS,
    NAT_FPUTS,
    NAT_FGETC,
    NAT_FPUTC,
    NAT_FPRINTF,
    NAT_FSCANF,
    NAT_FEOF,
    NAT_FERROR,
    NAT_CLEARERR,
    NAT_FFLUSH,
    NAT_PRINTF, NAT_PUTCHAR, NAT_PUTS, NAT_SCANF,
    /* <stdlib.h> */
    NAT_MALLOC, NAT_FREE, NAT_CALLOC, NAT_ABS, NAT_ATOI, NAT_EXIT,
    NAT_RAND, NAT_SRAND,
    /* <string.h> */
    NAT_STRLEN, NAT_STRCPY, NAT_STRCAT, NAT_STRCMP, NAT_STRNCMP,
    NAT_MEMSET, NAT_MEMCPY,
    /* <math.h> */
    NAT_SQRT, NAT_POW, NAT_SIN, NAT_COS, NAT_TAN, NAT_FABS,
    NAT_FLOOR, NAT_CEIL, NAT_LOG, NAT_EXP, NAT_ATAN, NAT_ASIN, NAT_ACOS,
    NAT_FMOD,
    /* <gint.h> */
    NAT_GETKEY, NAT_KEYPOLL, NAT_DCLEAR, NAT_DPIXEL, NAT_DLINE, NAT_DRECT,
    NAT_DTEXT, NAT_DUPDATE, NAT_RGB, NAT_SLEEP_MS,
    NAT_KEYDOWN, NAT_KEYPRESSED, NAT_KEYRELEASED, NAT_CLEAREVENTS,
    NAT_GETYEAR, NAT_GETMONTH, NAT_GETDAY, NAT_GETHOUR, NAT_GETMINUTE, NAT_GETSECOND, NAT_GETWEEKDAY, NAT_GETDATETIME, NAT_TIME, NAT_MILLIS, NAT_CLOCK, NAT_COUNT
};

/* ---- Opcodes --------------------------------------------------------- */

enum {
    OP_HALT = 0,
    OP_PUSH,        /* imm                    push integer constant        */
    OP_PUSH_U,      /* imm                    push unsigned constant       */
    OP_PUSH_ADDR,   /* a = address, b = 1 when frame relative             */
    OP_PUSH_STR,    /* a = address of a string literal in static data      */
    OP_PUSH_CONST,  /* a = data address, b = LK_* : push a constant        */
    OP_POP,
    OP_DUP,
    OP_SWAP,
    OP_LOAD,        /* b = LK_* : pop address, push the value              */
    OP_STORE,       /* b = LK_* : pop value, pop address, store, push value */
    OP_POP_LOCAL,   /* a = frame offset, b = LK_* : pop value, store       */
    OP_ARG_COPY,    /* a = frame offset, size = bytes : pop src, copy bytes  */
    OP_ALLOC,       /* imm = frame size in bytes                           */
    OP_ZERO,        /* pop address, zero imm bytes                         */
    OP_COPY,        /* pop src, pop dst, copy imm bytes, push dst          */
    OP_INC,         /* b = LK_* plus 128 for post, imm = delta           */
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_AND, OP_OR, OP_XOR, OP_SHL, OP_SHR,
    OP_NEG,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
    OP_NOT,
    OP_BITNOT,     /* '~' : one's complement                     */
    OP_CAST,        /* b = VK_* target kind                                */
    OP_JMP,         /* a = target                                           */
    OP_JZ,          /* a = target, pops, jumps when zero                   */
    OP_JNZ,         /* a = target, pops, jumps when non zero               */
    OP_ICALL,       /* a: signature, b: tail tag, size: argument slots */
    OP_CALL,        /* a = target pc, b = 0 or 1 + variadic tail count    */
    OP_VA_START, OP_VA_ARG, OP_VA_COPY, OP_VA_END,
    OP_RET,
    OP_NATIVE,      /* a = native id, b = argument count                   */
    OP_NOP
};

typedef struct {
    uint8_t op, b;
    uint16_t line;
    union {
        int32_t imm;
        struct { uint16_t a, size; };
    };
} McInstr;

_Static_assert(sizeof(McInstr)==8 && OP_NOP<256, "bytecode layout");
#define MC_FILES 4
typedef struct {
    int fd, readable, writable, append, eof, error;
    uint32_t handle;
} McFile;
typedef struct McResult McResult;

#define MC_TARGETS 256
#define MC_FN_BASE 0x40000000u
typedef struct {
    uint16_t signature, entry;
} McTarget;

typedef struct {
    McTarget targets[MC_TARGETS]; /* only address-taken functions are registered */
    uint16_t native_signature[NAT_COUNT]; /* zero unless address taken */
    McInstr code[MC_MAX_INSTR];
    int     ninstr;
    uint8_t data[MC_DATA_MAX];    /* initial image of the static data     */
    int     data_size;
    int     entry;                /* pc of the start-up stub             */
    char    error[MC_MAX_ERROR];
    int     error_line;
} McProgram;

typedef struct {
    uint8_t kind;
    union {
        int32_t  i;
        uint32_t u;
        float    f;
        double   d;
        uint64_t q;
        uint32_t p;
    } v;
} McValue;

typedef struct {
    uint32_t fp, pc; /* saved caller frame and return instruction */
    uint32_t tail, count;
    uint32_t serial;
} McFrame;

/* Optional host services used by the <gint.h> natives.  The VM itself stays
   platform independent, so keys, drawing and delays are forwarded to the host;
   a NULL callback turns the matching native into a no-op (keys then report 0). */
typedef struct {
    int  (*getkey)(void *ctx);                    /* block until a key press */
    int  (*keypoll)(void *ctx);                   /* pending key or 0        */
    void (*clear)(int color, void *ctx);
    void (*pixel)(int x, int y, int color, void *ctx);
    void (*line)(int x1, int y1, int x2, int y2, int color, void *ctx);
    void (*rect)(int x1, int y1, int x2, int y2, int color, void *ctx);
    void (*text)(int x, int y, int color, const char *str, void *ctx);
    void (*update)(void *ctx);
    uint32_t (*elapsed_ms)(int exclude_pause, void *ctx);
    int (*read_rtc)(int32_t fields[8], void *ctx);
    void (*delay_ms)(int ms, void *ctx);
    int (*key_state)(int key, int mode, void *ctx); /* 0 held, 1 press, 2 release */
    void (*clear_keys)(void *ctx);
    int (*cancel)(void *ctx);
    const char *file_dir; /* NULL disables VM filesystem access */
    int (*debug)(const McProgram *, const McResult *, int pc, void *ctx);
} McPlatform;

struct McResult {
    char     output[MC_OUTPUT_MAX];
    int      out_len;
    int      truncated;
    int      error_line;
    char     error[MC_MAX_ERROR];
    uint64_t steps;
    uint64_t calls, native_calls;
    uint32_t heap_base, heap_end;
    uint32_t heap_used, heap_peak;  /* allocated payload capacity, after alignment */
    int stack_peak, frames_peak, values_peak;
    int exit_code, has_exit_code;
    int      stopped;
    int      halted;              /* set by exit()                        */

    /* Runtime state.  Kept here rather than on the C stack because the
       calculator gives an add-in a comparatively small stack. */
    uint8_t  mem[MC_MEM_SIZE]; /* editor scratch / fallback pool */
    uint8_t *pool;             /* live during execution */
    uint32_t capacity, pool_peak;
    int free_end;
    McValue  stack[MC_VAL_STACK];
    McFrame  frames[MC_MAX_FRAMES];
    int      sp;                  /* value stack pointer                  */
    int      fp;                  /* frame pointer (byte address)         */
    int      msp;                 /* memory stack pointer                 */
    int      nframes;
    uint32_t rng;

    /* Optional host input.  scanf() pulls one line at a time through
       read_line(), which stores at most `size` bytes in `buf` (no NUL is
       required) and returns the number of bytes stored, or -1 at end of
       input.  Consecutive scanf() calls share one continuous stream. */
    int (*read_line)(char *buf, int size, void *ctx);
    void    *input_ctx;
    char     in_line[MC_INPUT_MAX];
    int      in_pos;
    int      in_len;
    int      in_eof;
    uint32_t token_next;
    uint32_t fmt_dst, fmt_size, fmt_count;
    int fmt_memory;

    /* Host keys and drawing for <gint.h>, installed like read_line. */
    McPlatform plat;
    void      *plat_ctx;
    McFile files[MC_FILES];
    uint32_t next_handle, next_va;
    McFile *scan_file, *print_file;
    unsigned print_used, io_bytes;
    char print_buffer[128];
};

/* Debug metadata describes the most recent successful compilation. */
int mc_statement(int pc);
const char *mc_function(int pc);
int mc_variable(const McResult *, int pc, int index, char *out, int cap);
/* Decimal, octal or hexadecimal, including INT64_MIN. Buffer >= 24 bytes. */
static inline int mc_format64(char *out,uint64_t x,char fmt)
{
    unsigned base=fmt=='o'?8:(fmt=='x'||fmt=='X')?16:10;
    const char *digits=fmt=='X'?"0123456789ABCDEF":"0123456789abcdef";
    int n=0;
    if ((fmt=='d'||fmt=='i') && (int64_t)x<0) { out[n++]='-'; x=0-x; }
    int start=n;
    do { out[n++]=digits[x%base]; x/=base; } while (x);
    for (int i=start,j=n-1;i<j;i++,j--) {
        char t=out[i]; out[i]=out[j]; out[j]=t;
    }
    out[n]=0;
    return n;
}

int mc_heap_free(const McResult *);


/* Compile `source` into bytecode stored in `p`. Returns 0 on success and a
   negative value on error (details in p->error / p->error_line). */
/* Reader returns NULL on success. Text stays valid until compilation ends. */
typedef const char *(*McHeaderReader)(const char *path, const char **text);
int mc_compile_file(McProgram *,const char *,const char *,McHeaderReader,const char *);
int mc_compile_headers(McProgram *p, const char *source, const char *dir, McHeaderReader reader);
int mc_compile(McProgram *p, const char *source);

/* No execution limit. pool_kib: 0 for Auto or maximum KiB (64..256). Install plat.cancel to interrupt.
   Returns 0 on completion or cancellation (r->stopped), -1 on runtime error
   (details in r->error / r->error_line). Output is collected in r->output. */
int mc_run(const McProgram *p, McResult *r, int pool_kib);

#endif
