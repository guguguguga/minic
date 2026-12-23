/* MiniC virtual machine: tagged value stack over a flat byte memory. */
#include "minic.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <ctype.h>

/* ---- Diagnostics and output ------------------------------------------ */

static void vmerr(McResult *r, int line, const char *msg)
{
    if (r->error[0])
        return;
    r->error_line = line;
    strncpy(r->error, msg, MC_MAX_ERROR - 1);
    r->error[MC_MAX_ERROR - 1] = 0;
}

static void out_puts(McResult *r, const char *s, int n)
{
    if (n <= 0)
        return;
    int room = MC_OUTPUT_MAX - 1 - r->out_len;
    if (room <= 0) {
        r->truncated = 1;
        return;
    }
    if (n > room) {
        n = room;
        r->truncated = 1;
    }
    memcpy(r->output + r->out_len, s, (size_t)n);
    r->out_len += n;
    r->output[r->out_len] = 0;
}

static void out_ch(McResult *r, char ch)
{
    out_puts(r, &ch, 1);
}

/* ---- Values ---------------------------------------------------------- */

static McValue mk_int(int32_t v)
{
    McValue m;
    m.kind = (uint8_t)VK_INT;
    m.v.i = v;
    return m;
}

static McValue mk_uint(uint32_t v)
{
    McValue m;
    m.kind = (uint8_t)VK_UINT;
    m.v.u = v;
    return m;
}

static McValue mk_f32(float v)
{
    McValue m;
    m.kind = (uint8_t)VK_FLOAT;
    m.v.f = v;
    return m;
}

static McValue mk_f64(double v)
{
    McValue m;
    m.kind = (uint8_t)VK_DOUBLE;
    m.v.d = v;
    return m;
}

static McValue mk_ptr(uint32_t v)
{
    McValue m;
    m.kind = (uint8_t)VK_PTR;
    m.v.p = v;
    return m;
}

static McValue wide(int kind,uint64_t bits)
{
    McValue v;
    v.kind=kind;
    v.v.q=bits;
    return v;
}

static uint64_t bits64(const McValue *v)
{
    switch(v->kind) {
    case VK_I64: case VK_U64: return v->v.q;
    case VK_INT: return (uint64_t)v->v.i;
    case VK_PTR: return v->v.p;
    case VK_UINT: return v->v.u;
    default: {
        double d=v->kind==VK_FLOAT?v->v.f:v->v.d;
        if (!(d>=-0x1p63 && d<0x1p64)) return 0;
        return d<0?(uint64_t)(int64_t)d:(uint64_t)d;
    }
    }
}

static double val_to_double(const McValue *v)
{
    switch (v->kind) {
    case VK_I64: return (double)(int64_t)v->v.q;
    case VK_U64: return (double)v->v.q;
    case VK_INT: return (double)v->v.i;
    case VK_UINT: return (double)v->v.u;
    case VK_PTR: return (double)v->v.p;
    case VK_FLOAT: return (double)v->v.f;
    default: return v->v.d;
    }
}

static int32_t val_to_int(const McValue *v)
{
    switch (v->kind) {
    case VK_I64: case VK_U64: return (int32_t)v->v.q;
    case VK_INT: return v->v.i;
    case VK_UINT: return (int32_t)v->v.u;
    case VK_PTR: return (int32_t)v->v.p;
    case VK_FLOAT: return (int32_t)v->v.f;
    default: return (int32_t)v->v.d;
    }
}

static uint32_t val_to_uint(const McValue *v)
{
    switch (v->kind) {
    case VK_I64: case VK_U64: return (uint32_t)v->v.q;
    case VK_INT: return (uint32_t)v->v.i;
    case VK_UINT: return v->v.u;
    case VK_PTR: return v->v.p;
    case VK_FLOAT: return (uint32_t)(int32_t)v->v.f;
    default: return (uint32_t)(int32_t)v->v.d;
    }
}

static int val_is_zero(const McValue *v)
{
    switch (v->kind) {
    case VK_I64: case VK_U64: return !v->v.q;
    case VK_INT: return v->v.i == 0;
    case VK_UINT: return v->v.u == 0;
    case VK_PTR: return v->v.p == 0;
    case VK_FLOAT: return v->v.f == 0.0f;
    default: return v->v.d == 0.0;
    }
}

static int promote_kind(int a, int b)
{
    if (a == VK_DOUBLE || b == VK_DOUBLE)
        return VK_DOUBLE;
    if (a == VK_FLOAT || b == VK_FLOAT)
        return VK_FLOAT;
    if (a == VK_PTR || b == VK_PTR)
        return VK_PTR;
    if (a==VK_U64 || b==VK_U64) return VK_U64;
    if (a==VK_I64 || b==VK_I64) return VK_I64;
    if (a == VK_UINT || b == VK_UINT)
        return VK_UINT;
    return VK_INT;
}

static McValue do_cast(McValue v, int to)
{
    switch (to) {
    case VK_I64: case VK_U64: return wide(to,bits64(&v));
    case CAST_I16: return mk_int((int16_t)val_to_int(&v));
    case CAST_U16: return mk_int((uint16_t)val_to_uint(&v));
    case CAST_BOOL: return mk_int(val_to_double(&v) != 0);
    case CAST_I8: return mk_int((int8_t)val_to_int(&v));
    case CAST_U8: return mk_uint((uint8_t)val_to_uint(&v));
    case VK_INT: return mk_int(val_to_int(&v));
    case VK_UINT: return mk_uint(val_to_uint(&v));
    case VK_PTR: return mk_ptr(val_to_uint(&v));
    case VK_FLOAT: return mk_f32((float)val_to_double(&v));
    default: return mk_f64(val_to_double(&v));
    }
}

static McValue do_binop(McResult *r, int op, McValue a, McValue b, int line)
{
    int k = promote_kind(a.kind, b.kind);
    if (k==VK_I64 || k==VK_U64) {
        uint64_t x=bits64(&a),y=bits64(&b);
        int64_t sx=x,sy=y;
        if ((op==OP_DIV || op==OP_MOD) && (!y || (k==VK_I64 && sx==INT64_MIN && sy==-1))) {
            vmerr(r,line,y?"signed division overflow":"division by zero"); return mk_int(0);
        }
        switch(op) {
        case OP_ADD:return wide(k,x+y);
        case OP_SUB:return wide(k,x-y);
        case OP_MUL:return wide(k,x*y);
        case OP_DIV:return wide(k,k==VK_U64?x/y:(uint64_t)(sx/sy));
        default:return wide(k,k==VK_U64?x%y:(uint64_t)(sx%sy));
        }
    }

    if (k == VK_DOUBLE || k == VK_FLOAT) {
        double x = val_to_double(&a);
        double y = val_to_double(&b);
        double res = 0;
        switch (op) {
        case OP_ADD: res = x + y; break;
        case OP_SUB: res = x - y; break;
        case OP_MUL: res = x * y; break;
        case OP_DIV:
            if (y == 0) {
                vmerr(r, line, "division by zero");
                return mk_int(0);
            }
            res = x / y;
            break;
        default:
            vmerr(r, line, "'%' requires integer operands");
            return mk_int(0);
        }
        return (k == VK_DOUBLE) ? mk_f64(res) : mk_f32((float)res);
    }

    if (k == VK_UINT || k == VK_PTR) {
        uint32_t x = val_to_uint(&a);
        uint32_t y = val_to_uint(&b);
        uint32_t res = 0;
        switch (op) {
        case OP_ADD: res = x + y; break;
        case OP_SUB: res = x - y; break;
        case OP_MUL: res = x * y; break;
        case OP_DIV:
            if (y == 0) {
                vmerr(r, line, "division by zero");
                return mk_int(0);
            }
            res = x / y;
            break;
        case OP_MOD:
            if (y == 0) {
                vmerr(r, line, "division by zero");
                return mk_int(0);
            }
            res = x % y;
            break;
        default:
            vmerr(r, line, "invalid operation");
            return mk_int(0);
        }
        return (k == VK_PTR) ? mk_ptr(res) : mk_uint(res);
    }

    int32_t x = val_to_int(&a);
    int32_t y = val_to_int(&b);
    int32_t res = 0;
    switch (op) {
    case OP_ADD: res = (int32_t)((uint32_t)x + (uint32_t)y); break;
    case OP_SUB: res = (int32_t)((uint32_t)x - (uint32_t)y); break;
    case OP_MUL: res = (int32_t)((uint32_t)x * (uint32_t)y); break;
    case OP_DIV:
        if (y == 0) {
            vmerr(r, line, "division by zero");
            return mk_int(0);
        }
        if (x == INT32_MIN && y == -1)
            res = INT32_MIN;
        else
            res = x / y;
        break;
    case OP_MOD:
        if (y == 0) {
            vmerr(r, line, "division by zero");
            return mk_int(0);
        }
        if (x == INT32_MIN && y == -1)
            res = 0;
        else
            res = x % y;
        break;
    default:
        vmerr(r, line, "invalid operation");
        return mk_int(0);
    }
    return mk_int(res);
}

static McValue do_bitop(int op, McValue a, McValue b)
{
    /* The compiler converts both operands to the result type first, so the
       left operand tells whether the operation is signed or unsigned. */
    int k=(op==OP_SHL || op==OP_SHR)?a.kind:promote_kind(a.kind,b.kind);
    if (k==VK_I64 || k==VK_U64) {
        uint64_t x=bits64(&a),y=bits64(&b);
        switch(op) {
        case OP_AND:return wide(k,x&y);
        case OP_OR:return wide(k,x|y);
        case OP_XOR:return wide(k,x^y);
        case OP_SHL:return wide(k,x<<(y&63));
        default:return wide(k,k==VK_U64?x>>(y&63):(uint64_t)((int64_t)x>>(y&63)));
        }
    }
    int uns = (a.kind == VK_UINT || b.kind == VK_UINT);
    uint32_t x = val_to_uint(&a);
    uint32_t y = val_to_uint(&b);
    uint32_t res = 0;

    switch (op) {
    case OP_AND: res = x & y; break;
    case OP_OR:  res = x | y; break;
    case OP_XOR: res = x ^ y; break;
    case OP_SHL: res = x << (y & 31u); break;
    case OP_SHR:
        res = (a.kind == VK_UINT) ? (x >> (y & 31u))
                                  : (uint32_t)(val_to_int(&a) >> (y & 31u));
        break;
    default: break;
    }
    return uns ? mk_uint(res) : mk_int((int32_t)res);
}

static McValue do_cmp(int op, McValue a, McValue b)
{
    int k = promote_kind(a.kind, b.kind);
    int res = 0;

    if (k == VK_DOUBLE || k == VK_FLOAT) {
        double x = val_to_double(&a);
        double y = val_to_double(&b);
        switch (op) {
        case OP_EQ: res = (x == y); break;
        case OP_NE: res = (x != y); break;
        case OP_LT: res = (x < y); break;
        case OP_LE: res = (x <= y); break;
        case OP_GT: res = (x > y); break;
        default: res = (x >= y); break;
        }
    }
    else if (k==VK_I64 || k==VK_U64) {
        uint64_t sign=k==VK_I64 ? UINT64_C(1)<<63 : 0;
        uint64_t x=bits64(&a)^sign,y=bits64(&b)^sign;
        res=op==OP_EQ?x==y:op==OP_NE?x!=y:op==OP_LT?x<y:
            op==OP_LE?x<=y:op==OP_GT?x>y:x>=y;
    }
    else if (k == VK_UINT || k == VK_PTR) {
        uint32_t x = val_to_uint(&a);
        uint32_t y = val_to_uint(&b);
        switch (op) {
        case OP_EQ: res = (x == y); break;
        case OP_NE: res = (x != y); break;
        case OP_LT: res = (x < y); break;
        case OP_LE: res = (x <= y); break;
        case OP_GT: res = (x > y); break;
        default: res = (x >= y); break;
        }
    }
    else {
        int32_t x = val_to_int(&a);
        int32_t y = val_to_int(&b);
        switch (op) {
        case OP_EQ: res = (x == y); break;
        case OP_NE: res = (x != y); break;
        case OP_LT: res = (x < y); break;
        case OP_LE: res = (x <= y); break;
        case OP_GT: res = (x > y); break;
        default: res = (x >= y); break;
        }
    }
    return mk_int(res);
}

/* ---- Memory ---------------------------------------------------------- */

static McValue mem_load(McResult *r, uint32_t addr, int lk, int line)
{
    int sz = (lk == LK_I8 || lk == LK_U8 || lk == LK_BOOL) ? 1 :
             (lk == LK_I16 || lk == LK_U16) ? 2 : ((lk == LK_F64 || lk==LK_I64 || lk==LK_U64) ? 8 : 4);
    if ((uint64_t)addr + (uint64_t)sz > (uint64_t)r->capacity) {
        vmerr(r, line, "memory read out of range");
        return mk_int(0);
    }
    uint8_t *m = r->pool + addr;
    switch (lk) {
    case LK_I64: case LK_U64: {
        uint64_t q; memcpy(&q,m,8);
        return wide(lk==LK_U64?VK_U64:VK_I64,q);
    }
    case LK_BOOL: return mk_int(*m != 0);
    case LK_I16: case LK_U16: {
        uint16_t w;
        memcpy(&w,m,2);
        return mk_int(lk == LK_I16 ? (int16_t)w : (int)w);
    }
    case LK_I8: {
        int8_t v;
        memcpy(&v, m, 1);
        return mk_int(v);
    }
    case LK_U8: {
        uint8_t v;
        memcpy(&v, m, 1);
        return mk_uint(v);
    }
    case LK_I32: {
        int32_t v;
        memcpy(&v, m, 4);
        return mk_int(v);
    }
    case LK_U32: {
        uint32_t v;
        memcpy(&v, m, 4);
        return mk_uint(v);
    }
    case LK_F32: {
        float v;
        memcpy(&v, m, 4);
        return mk_f32(v);
    }
    default: {
        double v;
        memcpy(&v, m, 8);
        return mk_f64(v);
    }
    }
}

static void mem_store(McResult *r, uint32_t addr, int lk, McValue v, int line)
{
    int sz = (lk == LK_I8 || lk == LK_U8 || lk == LK_BOOL) ? 1 :
             (lk == LK_I16 || lk == LK_U16) ? 2 : ((lk == LK_F64 || lk==LK_I64 || lk==LK_U64) ? 8 : 4);
    if ((uint64_t)addr + (uint64_t)sz > (uint64_t)r->capacity) {
        vmerr(r, line, "memory write out of range");
        return;
    }
    uint8_t *m = r->pool + addr;
    switch (lk) {
    case LK_I64: case LK_U64: {
        uint64_t q=bits64(&v); memcpy(m,&q,8); break;
    }
    case LK_BOOL: *m = val_to_double(&v) != 0; break;
    case LK_I16: case LK_U16: {
        uint16_t w = (uint16_t)val_to_uint(&v);
        memcpy(m,&w,2);
        break;
    }
    case LK_I8:
    case LK_U8: {
        uint8_t b = (uint8_t)(val_to_uint(&v) & 0xFFu);
        memcpy(m, &b, 1);
        break;
    }
    case LK_I32:
    case LK_U32: {
        uint32_t w = val_to_uint(&v);
        memcpy(m, &w, 4);
        break;
    }
    case LK_F32: {
        float f = (float)val_to_double(&v);
        memcpy(m, &f, 4);
        break;
    }
    default: {
        double d = val_to_double(&v);
        memcpy(m, &d, 8);
        break;
    }
    }
}

static int mem_strlen(McResult *r, uint32_t addr)
{
    uint32_t i = addr;
    while (i < r->capacity && r->pool[i] != 0)
        i++;
    return (int)(i - addr);
}

static int mem_read_str(McResult *r, uint32_t addr, char *buf, int bufsz)
{
    int n = 0;
    while (n < bufsz - 1 && addr + (uint32_t)n < r->capacity && r->pool[addr + (uint32_t)n] != 0) {
        buf[n] = (char)r->pool[addr + (uint32_t)n];
        n++;
    }
    buf[n] = 0;
    return n;
}

/* ---- Heap ------------------------------------------------------------ */

/* Every block starts with an eight byte header: size (payload bytes) and a
   free flag.  The heap is one contiguous chain, so no end marker is needed. */
/* Blocks are 8-byte aligned. Validate sizes before following any link,
   including the successor of a block that is about to be coalesced. */
typedef struct { uint32_t size, available; } Block;
_Static_assert(sizeof(Block)==8,"heap header size");
static int block_at(const McResult *r,uint32_t pos,Block *b)
{
    if (pos<r->heap_base || pos>=r->heap_end || r->heap_end-pos<16 || (pos&7)) return 0;
    memcpy(b,r->pool+pos,8);
    return b->available<=1 && b->size && !(b->size&7) && b->size<=r->heap_end-pos-8;
}
static void put_block(McResult *r,uint32_t pos,uint32_t size,int available)
{
    Block b={size,(uint32_t)available};
    memcpy(r->pool+pos,&b,8);
}
/* The unallocated tail has no header. Returning the last block immediately
   makes its storage available for recursion, without moving any live object. */
/* Overflow values grow down immediately below the current frame.
   Move only these temporary values when entering/leaving a frame.
   Addresses of locals, variadic arguments and heap blocks remain stable. */
static int spill_size(int sp)
{
    return sp>MC_VAL_STACK ? (sp-MC_VAL_STACK)*(int)sizeof(McValue) : 0;
}

static int pool_gap(const McResult *r)
{
    return r->msp-spill_size(r->sp)-(int)r->heap_end;
}

/* Measure simultaneous occupancy, including static data, heap headers,
   internal holes, frames and spilled evaluation values. */
static void track_pool(McResult *r)
{
    uint32_t used=r->capacity-pool_gap(r);
    if (used>r->pool_peak) r->pool_peak=used;
}

static void move_stack(McResult *r,int next)
{
    int bytes=spill_size(r->sp);
    if (bytes) memmove(r->pool+next-bytes,r->pool+r->msp-bytes,bytes);
    r->msp=next;
    track_pool(r);
    int used=r->capacity-next+bytes;
    if (used>r->stack_peak) r->stack_peak=used;
}

static uint32_t shared_top(const McResult *r)
{
    return (uint32_t)(r->msp-spill_size(r->sp)) & ~7u;
}

int mc_heap_free(const McResult *r)
{
    if (!r->pool) return r->free_end;
    uint32_t gap=shared_top(r)-r->heap_end;
    int free_bytes=gap>=16 ? (int)gap-8 : 0;
    for (uint32_t p=r->heap_base;p<r->heap_end;) {
        Block b;
        if (!block_at(r,p,&b)) return -1;
        if (b.available) free_bytes+=(int)b.size;
        p+=8+b.size;
    }
    return free_bytes;
}

static void use_block(McResult *r,uint32_t p,uint32_t cap,uint32_t n)
{
    if (p+8+cap==r->heap_end) {
        r->heap_end=p+8+n;
        cap=n;
    } else if (cap>=n+16) {
        uint32_t rest=cap-n-8;
        Block adjacent;
        if (block_at(r,p+8+cap,&adjacent) && adjacent.available)
            rest+=8+adjacent.size;
        put_block(r,p+8+n,rest,1);
        cap=n;
    }
    put_block(r,p,cap,0);
    track_pool(r);
    r->heap_used+=cap;
    if (r->heap_used>r->heap_peak) r->heap_peak=r->heap_used;
}

static uint32_t vm_malloc(McResult *r,uint32_t n)
{
    if (n>r->capacity-8) return 0;
    n=n ? (n+7u)&~7u : 8;
    for (uint32_t p=r->heap_base;p<r->heap_end;) {
        Block b;
        if (!block_at(r,p,&b)) return 0;
        if (b.available && b.size>=n) {
            use_block(r,p,b.size,n);
            return p+8;
        }
        p+=8+b.size;
    }
    uint32_t p=r->heap_end;
    if (n+8>shared_top(r)-p) return 0;
    r->heap_end=p+8+n;
    use_block(r,p,n,n);
    return p+8;
}

static uint32_t resize_block(McResult *r,uint32_t addr,uint32_t n,int line)
{
    if (!addr) return n ? vm_malloc(r,n) : 0;
    uint32_t p=r->heap_base,prev=0;
    Block b,other;
    while (block_at(r,p,&b)) {
        if (p+8==addr && !b.available) {
            uint32_t total=b.size, next=addr+b.size;
            if (block_at(r,next,&other) && other.available) total+=8+other.size;
            if (b.size>r->heap_used) { vmerr(r,line,"invalid heap metadata"); return 0; }
            if (!n) {
                r->heap_used-=b.size;
                if (prev && block_at(r,prev,&other) && other.available) {
                    p=prev;
                    total+=8+other.size;
                }
                if (p+8+total==r->heap_end) r->heap_end=p;
                else put_block(r,p,total,1);
                return 0;
            }
            if (n<=total || (next==r->heap_end && n<=shared_top(r)-addr)) {
                r->heap_used-=b.size;
                use_block(r,p,total,(n+7u)&~7u);
                return addr;
            }
            uint32_t dst=vm_malloc(r,n);
            if (dst) {
                memcpy(r->pool+dst,r->pool+addr,b.size);
                resize_block(r,addr,0,line);
            }
            return dst;
        }
        prev=p;
        p+=8+b.size;
    }
    vmerr(r,line,"invalid or already freed heap pointer");
    return 0;
}

/* ---- Value stack ----------------------------------------------------- */

static McValue value_at(const McResult *r,int i)
{
    if (i<MC_VAL_STACK) return r->stack[i];
    McValue v;
    memcpy(&v,r->pool+r->msp-spill_size(i+1),sizeof v);
    return v;
}

static void set_value(McResult *r,int i,McValue v)
{
    if (i<MC_VAL_STACK) r->stack[i]=v;
    else memcpy(r->pool+r->msp-spill_size(i+1),&v,sizeof v);
}

static void push(McResult *r, McValue v)
{
    if (r->sp >= MC_VAL_STACK && pool_gap(r)<(int)sizeof v) {
        vmerr(r, 0, "value stack overflow");
        return;
    }
    set_value(r,r->sp++,v);
    if (r->sp>MC_VAL_STACK) {
        track_pool(r);
        int used=r->capacity-r->msp+spill_size(r->sp);
        if (used>r->stack_peak) r->stack_peak=used;
    }
    if (r->sp>r->values_peak) r->values_peak=r->sp;
}

static McValue pop(McResult *r, int line)
{
    if (r->sp <= 0) {
        vmerr(r, line, "value stack underflow");
        return mk_int(0);
    }
    return value_at(r,--r->sp);
}

/* ---- Number formatting ----------------------------------------------- */

static int u64_str(char *buf, uint64_t v, int min_digits)
{
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    } while (v);
    while (n < min_digits && n < (int)sizeof(tmp))
        tmp[n++] = '0';
    for (int i = 0; i < n; i++)
        buf[i] = tmp[n - 1 - i];
    buf[n] = 0;
    return n;
}

/* Writes the integral part of v (v >= 0) as decimal digits. */
static int fmt_int_part(char *buf, double v)
{
    if (v < 1.0) {
        buf[0] = '0';
        buf[1] = 0;
        return 1;
    }
    if (v < 1.0e18)
        return u64_str(buf, (uint64_t)v, 1);

    /* Magnitudes too large for a 64-bit conversion: peel off one digit at a
       time with the largest power of ten that still fits. */
    int nd = 0;
    double ip = v;
    while (ip >= 1.0 && nd < 330) {
        double p = 1.0;
        while (p * 10.0 <= ip)
            p *= 10.0;
        int d = 0;
        while (ip >= p && d < 9) {
            ip -= p;
            d++;
        }
        buf[nd++] = (char)('0' + d);
    }
    buf[nd] = 0;
    return nd;
}

/* Formats v without applying field width or flags.  The sign, when present,
   is the first character of the result. */
static int fmt_real(char *buf, int bufsz, double v, char conv, int prec, int upper)
{
    int n = 0;

    if (v != v) {
        strcpy(buf, upper ? "NAN" : "nan");
        return 3;
    }

    int neg = 0;
    if (v < 0) {
        neg = 1;
        v = -v;
    }
    if (v > 1.0e300) {
        if (neg)
            buf[n++] = '-';
        strcpy(buf + n, upper ? "INF" : "inf");
        return n + 3;
    }
    if (prec > 18)
        prec = 18;

    if (conv == 'f' || conv == 'F') {
        double ipf;
        uint64_t frac = 0;
        if (v < 1.0e18) {
            double scale = 1.0;
            for (int i = 0; i < prec; i++)
                scale *= 10.0;
            ipf = (double)(uint64_t)v;
            frac = (uint64_t)((v - ipf) * scale + 0.5);
            if (frac >= (uint64_t)scale) {
                frac = 0;
                ipf += 1.0;
            }
        }
        else {
            ipf = v;
        }
        if (neg)
            buf[n++] = '-';
        n += fmt_int_part(buf + n, ipf);
        if (prec > 0) {
            buf[n++] = '.';
            n += u64_str(buf + n, frac, prec);
        }
        buf[n] = 0;
        return n;
    }

    if (conv == 'e' || conv == 'E') {
        int e10 = 0;
        double m = v;
        if (m > 0) {
            while (m >= 10.0) { m /= 10.0; e10++; }
            while (m < 1.0) { m *= 10.0; e10--; }
        }
        double scale = 1.0;
        for (int i = 0; i < prec; i++)
            scale *= 10.0;
        uint64_t digits = (uint64_t)(m * scale + 0.5);
        if (digits >= (uint64_t)(scale * 10.0)) {
            digits /= 10;
            e10++;
        }
        if (neg)
            buf[n++] = '-';
        buf[n++] = (char)('0' + (int)(digits / (uint64_t)scale));
        if (prec > 0) {
            buf[n++] = '.';
            n += u64_str(buf + n, digits % (uint64_t)scale, prec);
        }
        buf[n++] = upper ? 'E' : 'e';
        buf[n++] = (e10 < 0) ? '-' : '+';
        int ae = (e10 < 0) ? -e10 : e10;
        n += u64_str(buf + n, (uint64_t)ae, 2);
        buf[n] = 0;
        return n;
    }

    /* 'g' and 'G' */
    int e10 = 0;
    {
        double m = v;
        if (m > 0) {
            while (m >= 10.0) { m /= 10.0; e10++; }
            while (m < 1.0) { m *= 10.0; e10--; }
        }
    }
    if (prec < 1)
        prec = 1;
    if (e10 < -4 || e10 >= prec) {
        n = fmt_real(buf, bufsz, neg ? -v : v, upper ? 'E' : 'e', prec - 1, upper);
    }
    else {
        int fprec = prec - 1 - e10;
        if (fprec < 0)
            fprec = 0;
        n = fmt_real(buf, bufsz, neg ? -v : v, 'f', fprec, upper);
        int dot = -1;
        for (int i = 0; i < n; i++) {
            if (buf[i] == '.') {
                dot = i;
                break;
            }
        }
        if (dot >= 0) {
            while (n > dot + 1 && buf[n - 1] == '0')
                n--;
            if (n == dot + 1)
                n = dot;
            buf[n] = 0;
        }
    }
    return n;
}

/* ---- printf ---------------------------------------------------------- */

/* Only VM tokens are exposed to user programs, never host descriptors. */
static McFile *stream(McResult *r,uint32_t handle)
{
    for (int i=0;i<MC_FILES;i++)
        if (handle && r->files[i].handle==handle) return &r->files[i];
    return NULL;
}

static int file_path(char path[256],const char *dir,const char *name,int writing)
{
    if (!dir || !*name || *name=='/' || strlen(name)>254) return 0;
    const char *part=name;
    for (const char *p=name;;p++) {
        unsigned char ch=*p;
        if (!ch || ch=='/') {
            if (p==part || *part=='.' || p[-1]=='.' || p[-1]==' ') return 0;
            if (!ch) break;
            part=p+1;
        } else if (ch<32 || strchr("\\:*?\"<>|",ch)) return 0;
    }
    if (writing) {
        const char *dot=strrchr(part,'.');
        if (dot) {
            char ext[5]={0};
            for (int i=0;i<4 && dot[1+i];i++) ext[i]=(char)tolower((unsigned char)dot[1+i]);
            if (!strcmp(ext,"c") || !strcmp(ext,"h") || !strcmp(ext,"g3a") ||
                !strcmp(ext,"tmp") || !strcmp(ext,"bak")) return 0;
        }
    }
    int n=snprintf(path,256,"%s/%s",dir,name);
    return n>0 && n<256;
}

static uint32_t file_open(McResult *r,const char *name,const char *mode)
{
    if (!name || !mode || !*mode || !strchr("rwa",mode[0])) return 0;
    int plus=0,binary=0;
    for (const char *p=mode+1;*p;p++) {
        if (*p=='+' && !plus) plus=1;
        else if (*p=='b' && !binary) binary=1;
        else return 0;
    }
    int rd=plus || *mode=='r', wr=plus || *mode!='r';
    char path[256];
    if (!file_path(path,r->plat.file_dir,name,wr)) return 0;
    McFile *f=NULL;
    for (int i=0;i<MC_FILES;i++) if (!r->files[i].handle) { f=&r->files[i]; break; }
    if (!f || r->next_handle>=0x7fffffffu) return 0;
    int flags=plus ? O_RDWR : rd ? O_RDONLY : O_WRONLY;
    if (*mode=='w') flags|=O_CREAT|O_TRUNC;
    if (*mode=='a') flags|=O_CREAT;
    int fd=open(path,flags,0666);
    if (fd<0) return 0;
    if (*mode=='a' && !plus && lseek(fd,0,SEEK_END)<0) { close(fd); return 0; }
    *f=(McFile){.fd=fd,.readable=rd,.writable=wr,.append=*mode=='a',.handle=++r->next_handle};
    return f->handle;
}

static int file_close(McFile *f)
{
    if (!f) return -1;
    f->handle=0;
    return close(f->fd)==0 ? 0 : -1;
}

static int file_transfer(McResult *r,McFile *f,void *data,int len,int writing)
{
    if (!f) return 0;
    if (writing ? !f->writable : !f->readable) { f->error=1; return 0; }
    if (writing && f->append && lseek(f->fd,0,SEEK_END)<0) { f->error=1; return 0; }
    int done=0;
    while (done<len) {
        if (r->io_bytes>=128) {
            r->io_bytes=0;
            if (r->plat.cancel && r->plat.cancel(r->plat_ctx))
                r->stopped=r->halted=1;
        }
        if (r->halted) break;
        int n=len-done;
        if (n>1024) n=1024;
        char *p=(char *)data+done;
        int got=writing ? write(f->fd,p,n) : read(f->fd,p,n);
        if (got<=0) {
            if (got<0 || writing) f->error=1;
            else f->eof=1;
            break;
        }
        done+=got;
        r->io_bytes+=(unsigned)got;
    }
    return done;
}

static void flush_print(McResult *r)
{
    if (r->print_used && !r->print_file->error)
        file_transfer(r,r->print_file,r->print_buffer,(int)r->print_used,1);
    r->print_used=0;
}

static void format_byte(McResult *r, char ch)
{
    if (r->print_file) {
        r->print_buffer[r->print_used++]=ch;
        if (r->print_used==sizeof r->print_buffer) flush_print(r);
    } else if (!r->fmt_memory) out_ch(r,ch);
    else if (r->fmt_size && r->fmt_count < r->fmt_size-1)
        r->pool[r->fmt_dst+r->fmt_count] = (uint8_t)ch;
    r->fmt_count++;
}

static void native_printf(McResult *r, McValue *args, int argc, int line)
{
    if (argc < 1) {
        vmerr(r, line, "printf requires a format string");
        return;
    }
    char fmt[512];
    mem_read_str(r, val_to_uint(&args[0]), fmt, sizeof(fmt));

    int argi = 1;
    for (int i = 0; fmt[i]; i++) {
        if (fmt[i] != '%') {
            format_byte(r, fmt[i]);
            continue;
        }
        i++;

        int left = 0, plus = 0, space = 0, zero = 0;
        while (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' ||
               fmt[i] == '#' || fmt[i] == '0') {
            switch (fmt[i]) {
            case '-': left = 1; break;
            case '+': plus = 1; break;
            case ' ': space = 1; break;
            case '0': zero = 1; break;
            default: break;
            }
            i++;
        }
        int width = 0;
        while (fmt[i] >= '0' && fmt[i] <= '9') {
            if (width > 409) { vmerr(r,line,"format width too large"); return ; }
            width = width * 10 + (fmt[i] - '0');
            i++;
        }
        int prec = -1;
        if (fmt[i] == '.') {
            i++;
            prec = 0;
            while (fmt[i] >= '0' && fmt[i] <= '9') {
                if (prec > 409) { vmerr(r,line,"precision too large"); return; }
                prec = prec * 10 + (fmt[i] - '0');
                i++;
            }
        }
        int shorts = 0, longs=0;
        while (fmt[i] == 'l' || fmt[i] == 'h' || fmt[i] == 'z' ||
               fmt[i] == 'j' || fmt[i] == 't') {
            if (fmt[i] == 'h') shorts++;
            if (fmt[i] == 'l') longs++;
            i++;
        }

        char conv = fmt[i];
        if (!conv)
            break;
        if (conv == '%') {
            format_byte(r, '%');
            continue;
        }

        char num[512];
        int nlen = 0;
        int isnum = 1;

        switch (conv) {
        case 'd':
        case 'i': {
            if (argi >= argc) { vmerr(r, line, "too few arguments for printf"); return; }
            if (longs==2) {
                nlen=mc_format64(num,bits64(&args[argi++]),conv); break;
            }
            int v = (int)val_to_int(&args[argi++]);
            if (shorts) v = shorts == 1 ? (int16_t)v : (int8_t)v;
            nlen = snprintf(num, sizeof(num), "%d", v);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            if (argi >= argc) { vmerr(r, line, "too few arguments for printf"); return; }
            if (longs==2) {
                nlen=mc_format64(num,bits64(&args[argi++]),conv); break;
            }
            unsigned v = (unsigned)val_to_uint(&args[argi++]);
            if (shorts) v = shorts == 1 ? (uint16_t)v : (uint8_t)v;
            const char *sp = (conv == 'u') ? "%u" :
                             (conv == 'x') ? "%x" :
                             (conv == 'X') ? "%X" : "%o";
            nlen = snprintf(num, sizeof(num), sp, v);
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G': {
            if (argi >= argc) { vmerr(r, line, "too few arguments for printf"); return; }
            double v = val_to_double(&args[argi++]);
            int p = (prec < 0) ? 6 : prec;
            int up = (conv == 'E' || conv == 'G' || conv == 'F');
            nlen = fmt_real(num, sizeof(num), v, conv, p, up);
            break;
        }
        case 'c': {
            if (argi >= argc) { vmerr(r, line, "too few arguments for printf"); return; }
            num[0] = (char)val_to_int(&args[argi++]);
            num[1] = 0;
            nlen = 1;
            isnum = 0;
            break;
        }
        case 's': {
            if (argi >= argc) { vmerr(r, line, "too few arguments for printf"); return; }
            char sbuf[512];
            mem_read_str(r, val_to_uint(&args[argi++]), sbuf, sizeof(sbuf));
            int limit = (prec >= 0 && prec < (int)sizeof(num) - 1)
                            ? prec : (int)sizeof(num) - 1;
            int k = 0;
            while (k < limit && sbuf[k]) {
                num[k] = sbuf[k];
                k++;
            }
            num[k] = 0;
            nlen = k;
            isnum = 0;
            break;
        }
        case 'p': {
            if (argi >= argc) { vmerr(r, line, "too few arguments for printf"); return; }
            if (longs==2) {
                nlen=mc_format64(num,bits64(&args[argi++]),conv); break;
            }
            unsigned v = (unsigned)val_to_uint(&args[argi++]);
            nlen = snprintf(num, sizeof(num), "0x%08X", v);
            isnum = 0;
            break;
        }
        default:
            format_byte(r, '%');
            format_byte(r, conv);
            continue;
        }

        int isneg = 0;
        if (isnum && num[0] == '-') {
            isneg = 1;
            memmove(num, num + 1, strlen(num + 1) + 1);
            nlen--;
        }

        char sgn = 0;
        if (isnum) {
            if (isneg) sgn = '-';
            else if (plus) sgn = '+';
            else if (space) sgn = ' ';
        }

        int total = nlen + (sgn ? 1 : 0);
        int pad = (width > total) ? (width - total) : 0;

        if (!left && !zero)
            for (int k = 0; k < pad; k++)
                format_byte(r, ' ');
        if (sgn)
            format_byte(r, sgn);
        if (!left && zero)
            for (int k = 0; k < pad; k++)
                format_byte(r, '0');
        for (int k = 0; k < nlen; k++)
            format_byte(r, num[k]);
        if (left)
            for (int k = 0; k < pad; k++)
                format_byte(r, ' ');
    }
}

/* ---- scanf ----------------------------------------------------------- */

/* Input arrives one line at a time through r->read_line and is buffered in
   r->in_line, where every line is terminated by a newline so the conversions
   below see an ordinary character stream. */

static int scan_getc(McResult *r)
{
    if (r->scan_file) {
        if (r->scan_file->eof || r->scan_file->error || r->halted) return -1;
        if (r->in_pos>=r->in_len) {
            r->in_pos=0;
            r->in_len=file_transfer(r,r->scan_file,r->in_line,sizeof r->in_line,0);
            if (!r->in_len) return -1;
            /* EOF is reported only when the buffered bytes are consumed. */
            r->scan_file->eof=0;
        }
        return (unsigned char)r->in_line[r->in_pos++];
    }
    if (r->in_pos >= r->in_len) {
        if (r->in_eof || !r->read_line)
            return -1;
        int n = r->read_line(r->in_line, MC_INPUT_MAX - 2, r->input_ctx);
        if (n < 0) {
            r->in_eof = 1;
            r->in_len = r->in_pos = 0;
            return -1;
        }
        if (n > MC_INPUT_MAX - 2)
            n = MC_INPUT_MAX - 2;
        while (n > 0 && (r->in_line[n - 1] == '\n' || r->in_line[n - 1] == '\r'))
            n--;
        r->in_line[n] = '\n';
        r->in_line[n + 1] = 0;
        r->in_len = n + 1;
        r->in_pos = 0;
    }
    return (unsigned char)r->in_line[r->in_pos++];
}

static void scan_ungetc(McResult *r, int c)
{
    if (c >= 0 && r->in_pos > 0)
        r->in_pos--;
}

static int scan_is_space(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == '\v' || c == '\f';
}

static int scan_peek(McResult *r)
{
    int c = scan_getc(r);
    scan_ungetc(r, c);
    return c;
}

/* Skips whitespace; returns the next character without consuming it, or -1
   at end of input. */
static int scan_skip_ws(McResult *r)
{
    for (;;) {
        int c = scan_getc(r);
        if (c < 0)
            return -1;
        if (!scan_is_space(c)) {
            scan_ungetc(r, c);
            return c;
        }
    }
}

/* Reads up to `max` non-whitespace characters.  The terminating whitespace
   is left in the stream. */
static int scan_token(McResult *r, char *buf, int bufsz, int max)
{
    int n = 0;
    while (n < max && n < bufsz - 1) {
        int c = scan_peek(r);
        if (c < 0 || scan_is_space(c))
            break;
        buf[n++] = (char)scan_getc(r);
    }
    buf[n] = 0;
    return n;
}

/* Returns the characters that were read but not consumed by a conversion. */
static void scan_push_back(McResult *r, const char *tail)
{
    if (r->scan_file && *tail) {
        int n=(int)strlen(tail);
        r->scan_file->eof=0;
        if (n<=r->in_pos) r->in_pos-=n;
        else {
            int back=n+r->in_len-r->in_pos;
            if (lseek(r->scan_file->fd,-back,SEEK_CUR)<0) r->scan_file->error=1;
            r->in_pos=r->in_len=0;
        }
        return;
    }
    const char *p = tail + strlen(tail);
    while (p != tail && r->in_pos > 0) {
        p--;
        r->in_pos--;
    }
}

static McValue native_scanf(McResult *r, McValue *args, int argc, int line)
{
    if (argc < 1) {
        vmerr(r, line, "scanf requires a format string");
        return mk_int(0);
    }
    char fmt[512];
    mem_read_str(r, val_to_uint(&args[0]), fmt, sizeof(fmt));

    int argi = 1;
    int assigned = 0;
    int stop = 0;      /* matching failure: stop and report what was assigned */
    int eof_hit = 0;   /* input failure */

    for (int i = 0; fmt[i] && !stop && !eof_hit; i++) {
        char f = fmt[i];

        if (scan_is_space((unsigned char)f)) {
            scan_skip_ws(r);
            continue;
        }

        if (f != '%') {
            int c = scan_getc(r);
            if (c != (unsigned char)f) {
                scan_ungetc(r, c);
                stop = 1;
            }
            continue;
        }

        i++;
        int suppress = 0;
        if (fmt[i] == '*') {
            suppress = 1;
            i++;
        }
        int width = 0;
        while (fmt[i] >= '0' && fmt[i] <= '9') {
            if (width > 409) { vmerr(r,line,"format width too large"); return mk_int(0); }
            width = width * 10 + (fmt[i] - '0');
            i++;
        }
        int is_long = 0, shorts = 0;
        while (fmt[i] == 'l' || fmt[i] == 'h' || fmt[i] == 'z' ||
               fmt[i] == 'j' || fmt[i] == 't') {
            if (fmt[i] == 'h') shorts++;
            if (fmt[i] == 'l')
                is_long++;
            i++;
        }
        char conv = fmt[i];
        if (!conv)
            break;

        if (conv == '%') {
            int c = scan_getc(r);
            if (c != '%') {
                scan_ungetc(r, c);
                stop = 1;
            }
            continue;
        }

        int is_num = (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' ||
                      conv == 'X' || conv == 'o');
        int is_real = (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
                       conv == 'g' || conv == 'G' || conv == 'a' || conv == 'A');
        if (!is_num && !is_real && conv != 's' && conv != 'c') {
            vmerr(r, line, "unsupported scanf conversion");
            return mk_int(assigned);
        }

        uint32_t addr = 0;
        if (!suppress) {
            if (argi >= argc) {
                vmerr(r, line, "too few arguments for scanf");
                return mk_int(assigned);
            }
            addr = val_to_uint(&args[argi++]);
        }

        char tok[MC_INPUT_MAX];
        int max = (width > 0 && width < (int)sizeof(tok) - 1)
                      ? width : (int)sizeof(tok) - 1;

        if (conv == 'c') {
            int want = (width > 0 && width < (int)sizeof(tok)) ? width : 1;
            int n = 0;
            while (n < want) {
                int c = scan_getc(r);
                if (c < 0)
                    break;
                tok[n++] = (char)c;
            }
            if (n == 0) {
                eof_hit = 1;
                break;
            }
            if (!suppress) {
                for (int k = 0; k < n; k++)
                    mem_store(r, addr + (uint32_t)k, LK_U8,
                              mk_uint((unsigned char)tok[k]), line);
                assigned++;
            }
            continue;
        }

        if (scan_skip_ws(r) < 0) {
            eof_hit = 1;
            break;
        }
        int n = scan_token(r, tok, sizeof(tok), max);
        if (n == 0) {
            stop = 1;
            break;
        }

        if (conv == 's') {
            if (!suppress) {
                for (int k = 0; k <= n; k++)
                    mem_store(r, addr + (uint32_t)k, LK_U8,
                              mk_uint((unsigned char)tok[k]), line);
                assigned++;
            }
            continue;
        }

        char *end;
        if (is_real) {
            double v = strtod(tok, &end);
            if (end == tok) {
                scan_push_back(r, tok);
                stop = 1;
                break;
            }
            scan_push_back(r, end);
            if (!suppress) {
                if (is_long)
                    mem_store(r, addr, LK_F64, mk_f64(v), line);
                else
                    mem_store(r, addr, LK_F32, mk_f32((float)v), line);
                assigned++;
            }
        }
        else {
            int base = (conv == 'o') ? 8 : (conv == 'x' || conv == 'X') ? 16
                       : (conv == 'i') ? 0 : 10;
            int uns = (conv == 'u' || conv == 'o' || conv == 'x' || conv == 'X');
            uint64_t v;
            if (is_long==2) {
                char *p=tok;
                int neg=*p=='-';
                if (neg || *p=='+') p++;
                if ((!base || base==16) && p[0]=='0' && (p[1]=='x'||p[1]=='X')) {
                    base=16; p+=2;
                }
                if (!base) base=*p=='0'?8:10;
                v=0;
                for (end=p;*end;end++) {
                    int d=*end>='0'&&*end<='9'?*end-'0':
                        *end>='a'&&*end<='f'?*end-'a'+10:
                        *end>='A'&&*end<='F'?*end-'A'+10:16;
                    if (d>=base) break;
                    v=v*base+d;
                }
                if (end==p) end=tok;
                if (neg) v=0-v;
            } else v=uns?strtoul(tok,&end,base):(uint64_t)strtol(tok,&end,base);
            if (end == tok) {
                scan_push_back(r, tok);
                stop = 1;
                break;
            }
            scan_push_back(r, end);
            if (!suppress) {
                if (is_long==2)
                    mem_store(r,addr,uns?LK_U64:LK_I64,wide(uns?VK_U64:VK_I64,v),line);
                else if (uns)
                    mem_store(r, addr, shorts > 1 ? LK_U8 : shorts ? LK_U16 : LK_U32, mk_uint((uint32_t)v), line);
                else
                    mem_store(r, addr, shorts > 1 ? LK_I8 : shorts ? LK_I16 : LK_I32, mk_int((int32_t)v), line);
                assigned++;
            }
        }
    }

    return mk_int((eof_hit && assigned == 0) ? -1 : assigned);
}

/* ---- Native functions ------------------------------------------------ */

static double argd(McResult *r, McValue *args, int argc, int i, int line)
{
    if (i >= argc) {
        vmerr(r, line, "too few arguments");
        return 0.0;
    }
    return val_to_double(&args[i]);
}

static int vm_span(McResult *r, uint32_t p, uint32_t n, int line)
{
    if (!n || (p && p < r->capacity && n <= r->capacity-p)) return 1;
    vmerr(r,line,"invalid memory range");
    return 0;
}

static char *vm_string(McResult *r, uint32_t p, int line)
{
    if (p && p < r->capacity && memchr(r->pool+p,0,r->capacity-p))
        return (char *)r->pool+p;
    vmerr(r,line,"invalid string");
    return NULL;
}

/* A va_list is a frame generation plus a four-bit cursor. The descriptor
   and count live outside guest memory. A returned frame cannot be reused. */
_Static_assert(MC_MAX_ARGS<16 && MC_MAX_INSTR<65536,
               "frame and variadic cursor layout");
static McFrame *va_owner(McResult *r,uint32_t token,int line)
{
    uint32_t id=token>>4;
    if (id) for (int i=r->nframes-1;i>=0;i--) {
        McFrame *f=&r->frames[i];
        if (f->serial==id && (token&15)<=f->count) return f;
    }
    vmerr(r,line,"inactive or expired va_list");
    return NULL;
}

static void va_step(McResult *r,McInstr in)
{
    McValue value=mk_int(0);
    if (in.op==OP_VA_COPY) value=pop(r,in.line);
    McValue dst=pop(r,in.line);
    uint32_t addr=val_to_uint(&dst);
    if (r->error[0] || !vm_span(r,addr,4,in.line)) return;
    uint32_t token=0;
    if (in.op==OP_VA_START) {
        if (!r->nframes || !r->frames[r->nframes-1].serial) {
            vmerr(r,in.line,"va_start without a variadic frame"); return;
        }
        token=r->frames[r->nframes-1].serial<<4;
    } else {
        if (in.op==OP_VA_COPY) token=val_to_uint(&value);
        else memcpy(&token,r->pool+addr,4);
        McFrame *f=va_owner(r,token,in.line);
        if (!f) return;
        if (in.op==OP_VA_ARG) {
            unsigned i=token&15;
            if (i>=f->count) { vmerr(r,in.line,"va_arg past last argument"); return; }
            memcpy(&value,r->pool+f->tail+i*sizeof value,sizeof value);
            if (value.kind!=in.b) {
                int compatible=(in.b==VK_UINT && value.kind==VK_INT && value.v.i>=0)
                    || (in.b==VK_INT && value.kind==VK_UINT && value.v.u<=INT32_MAX);
                if (!compatible) { vmerr(r,in.line,"va_arg type mismatch"); return; }
                value=do_cast(value,in.b);
            }
            token++;
        } else if (in.op==OP_VA_END) token=0;
    }
    memcpy(r->pool+addr,&token,4);
    push(r,in.op==OP_VA_ARG ? value : mk_int(0));
}

static int forwarded_native(int id)
{
    switch (id) {
    case NAT_VPRINTF: return NAT_PRINTF;
    case NAT_VFPRINTF: return NAT_FPRINTF;
    case NAT_VSPRINTF: return NAT_SPRINTF;
    case NAT_VSNPRINTF: return NAT_SNPRINTF;
    case NAT_VSCANF: return NAT_SCANF;
    case NAT_VFSCANF: return NAT_FSCANF;
    case NAT_VSSCANF: return NAT_SSCANF;
    default: return 0;
    }
}

/* Days relative to 1970-01-01, using the local Gregorian calendar. */
static int rtc_snapshot(McResult *r, int32_t v[8], int *days)
{
    static const int start[]={0,31,59,90,120,151,181,212,243,273,304,334,365};
    if (!r->plat.read_rtc || r->plat.read_rtc(v,r->plat_ctx)!=0) return 0;
    int y=v[0], m=v[1];
    if (y<1 || y>9999 || m<1 || m>12 || v[2]<1 ||
        (unsigned)v[3]>=24 || (unsigned)v[4]>=60 || (unsigned)v[5]>=60 ||
        (unsigned)v[7]>=1000) return 0;
    int leap=y%4==0 && (y%100!=0 || y%400==0);
    if (v[2]>start[m]-start[m-1]+(m==2 && leap)) return 0;
    y--;
    *days=365*y+y/4-y/100+y/400-719162+start[m-1]+(m>2 && leap)+v[2]-1;
    v[6]=((*days+4)%7+7)%7;
    return 1;
}

static void do_native(McResult *r, int id, McValue *args, int argc, int line)
{
    McValue res = mk_int(0);

    uint32_t x=argc && args[0].kind != VK_DOUBLE && args[0].kind != VK_FLOAT ? val_to_uint(args) : 0;
    uint32_t y=argc>1 && args[1].kind != VK_DOUBLE && args[1].kind != VK_FLOAT ? val_to_uint(args+1) : 0;
    uint32_t z=argc>2 && args[2].kind != VK_DOUBLE && args[2].kind != VK_FLOAT ? val_to_uint(args+2) : 0;
    switch (id) {
    case NAT_FOPEN: {
        char *name=vm_string(r,x,line), *mode=vm_string(r,y,line);
        res=mk_ptr(file_open(r,name,mode));
        break;
    }
    case NAT_FCLOSE: res=mk_int(file_close(stream(r,x))); break;
    case NAT_FREAD: case NAT_FWRITE: {
        McFile *f=stream(r,val_to_uint(args+3));
        res=mk_uint(0);
        if (!f || !y || !z) break;
        if (z>r->capacity/y || !vm_span(r,x,y*z,line)) { f->error=1; break; }
        res=mk_uint((uint32_t)file_transfer(r,f,r->pool+x,(int)(y*z),id==NAT_FWRITE)/y);
        break;
    }
    case NAT_FGETS: {
        McFile *f=stream(r,z);
        res=mk_ptr(0);
        if (!f || (int32_t)y<=0 || !vm_span(r,x,y,line)) break;
        uint32_t n=0;
        while (n+1<y && file_transfer(r,f,r->pool+x+n,1,0))
            if (r->pool[x+n++]=='\n') break;
        if (n || y==1) { r->pool[x+n]=0; res=mk_ptr(x); }
        break;
    }
    case NAT_FPUTS: {
        McFile *f=stream(r,y);
        char *s=vm_string(r,x,line);
        int n=s ? (int)strlen(s) : 0;
        res=mk_int(f && s && file_transfer(r,f,s,n,1)==n && !f->error ? 0 : -1);
        break;
    }
    case NAT_FGETC: case NAT_FPUTC: {
        int wr=id==NAT_FPUTC;
        unsigned char ch=(unsigned char)x;
        res=mk_int(file_transfer(r,stream(r,wr ? y : x),&ch,1,wr) ? ch : -1);
        break;
    }
    case NAT_FTELL: case NAT_FSEEK: case NAT_REWIND: {
        McFile *f=stream(r,x);
        res=mk_int(-1);
        if (!f || (id==NAT_FSEEK && z>2)) break;
        int origin=id==NAT_FTELL ? SEEK_CUR : id==NAT_REWIND ? SEEK_SET :
                   z==2 ? SEEK_END : z==1 ? SEEK_CUR : SEEK_SET;
        long pos=lseek(f->fd,id==NAT_FSEEK ? (int32_t)y : 0,origin);
        if (pos<0) { f->error=1; break; }
        if (id!=NAT_FTELL) f->eof=0;
        if (id==NAT_REWIND) f->error=0;
        res=mk_int(id==NAT_FTELL ? (int32_t)pos : 0);
        break;
    }
    case NAT_FERROR: case NAT_FEOF: case NAT_CLEARERR: case NAT_FFLUSH: {
        McFile *f=stream(r,x);
        if (!f) { res=mk_int(id==NAT_FFLUSH && !x ? 0 : -1); break; }
        if (id==NAT_CLEARERR) f->error=f->eof=0;
        /* Unbuffered outside each call. No promise of physical media sync. */
        res=mk_int(id==NAT_FFLUSH ? (f->error ? -1 : 0) : id==NAT_FEOF ? f->eof : f->error);
        break;
    }
    case NAT_FPRINTF: case NAT_FSCANF: {
        McFile *f=stream(r,x);
        res=mk_int(-1);
        if (!f) break;
        if (id==NAT_FSCANF) {
            /* Borrow the console buffer only for the duration of this call. */
            char saved[MC_INPUT_MAX];
            int pos=r->in_pos,count=r->in_len;
            memcpy(saved,r->in_line,sizeof saved);
            r->in_pos=r->in_len=0;
            r->scan_file=f;
            res=native_scanf(r,args+1,argc-1,line);
            r->scan_file=NULL;
            if (r->in_len>r->in_pos &&
                lseek(f->fd,r->in_pos-r->in_len,SEEK_CUR)<0) f->error=1;
            memcpy(r->in_line,saved,sizeof saved);
            r->in_pos=pos; r->in_len=count;
        } else {
            r->print_file=f;
            r->fmt_count=r->print_used=0;
            native_printf(r,args+1,argc-1,line);
            flush_print(r);
            r->print_file=NULL;
            if (!f->error) res=mk_int((int32_t)r->fmt_count);
        }
        break;
    }
    case NAT_ASSERT:
        if (!val_to_int(args)) vmerr(r,line,"assertion failed");
        break;
    case NAT_GETCHAR: res = mk_int(scan_getc(r)); break;
    case NAT_SSCANF: {
        char *s = vm_string(r,x,line);
        if (!s) break;
        size_t len = strlen(s);
        if (len >= MC_INPUT_MAX) { vmerr(r,line,"sscanf input too long"); break; }
        char save[MC_INPUT_MAX];
        memcpy(save,r->in_line,sizeof save);
        int pos=r->in_pos, count=r->in_len, eof=r->in_eof;
        memcpy(r->in_line,s,len+1);
        r->in_pos=0; r->in_len=(int)len; r->in_eof=1;
        res=native_scanf(r,args+1,argc-1,line);
        memcpy(r->in_line,save,sizeof save);
        r->in_pos=pos; r->in_len=count; r->in_eof=eof;
        break;
    }
    case NAT_SPRINTF: case NAT_SNPRINTF: case NAT_PRINTF: {
        int k = id == NAT_PRINTF ? 0 : id == NAT_SPRINTF ? 1 : 2;
        uint32_t size = k == 2 ? y : k == 1 && x < r->capacity ? r->capacity-x : 0;
        if (k && (!vm_span(r,x,size,line) || (k == 1 && !size))) {
            vmerr(r,line,"invalid destination"); break;
        }
        r->fmt_count=0; r->fmt_dst=x; r->fmt_size=size; r->fmt_memory=k!=0;
        native_printf(r,args+k,argc-k,line);
        if (size) r->pool[x+(r->fmt_count<size ? r->fmt_count : size-1)] = 0;
        res=mk_int((int)r->fmt_count);
        break;
    }
    case NAT_STRTOL: case NAT_STRTOUL: case NAT_STRTOD: {
        char *s=vm_string(r,x,line), *end=NULL;
        if (!s || (y && !vm_span(r,y,4,line))) break;
        if (id==NAT_STRTOD) res=mk_f64(strtod(s,&end));
        else if (z==1 || z>36) { vmerr(r,line,"invalid conversion base"); break; }
        else if (id==NAT_STRTOL) {
            long n=strtol(s,&end,(int)z);
            res=mk_int(n<INT32_MIN ? INT32_MIN : n>INT32_MAX ? INT32_MAX : (int32_t)n);
        } else {
            char *digits=s;
            while (isspace((unsigned char)*digits)) digits++;
            int neg=*digits=='-';
            if (neg) digits++;
            unsigned long n=strtoul(digits,&end,(int)z);
            if (end==digits || (neg && (*digits=='+' || *digits=='-' ||
                isspace((unsigned char)*digits)))) { end=s; n=0; }
            res=mk_uint(n>UINT32_MAX ? UINT32_MAX : neg ? 0u-(uint32_t)n : (uint32_t)n);
        }
        if (y) mem_store(r,y,LK_U32,mk_uint(x+(uint32_t)(end-s)),line);
        break;
    }
    case NAT_ATOF: {
        char *s=vm_string(r,x,line);
        if (s) res=mk_f64(strtod(s,NULL));
        break;
    }
    case NAT_REALLOC:
        res=mk_ptr(resize_block(r,x,y,line));
        break;
    case NAT_MEMMOVE: case NAT_MEMCMP: case NAT_MEMCHR:
        if (!z) { res=id==NAT_MEMCMP ? mk_int(0) : mk_ptr(id==NAT_MEMMOVE ? x : 0); break; }
        if (!vm_span(r,x,z,line)) break;
        if (id==NAT_MEMCHR) {
            uint8_t *p=memchr(r->pool+x,(int)y,z);
            res=mk_ptr(p ? (uint32_t)(p-r->pool) : 0);
        } else if (vm_span(r,y,z,line)) {
            if (id==NAT_MEMCMP) res=mk_int(memcmp(r->pool+x,r->pool+y,z));
            else { memmove(r->pool+x,r->pool+y,z); res=mk_ptr(x); }
        }
        break;
    case NAT_STRNCPY: case NAT_STRNCAT: {
        res=mk_ptr(x);
        if (!z || !vm_span(r,y,1,line)) break;
        uint32_t n=0;
        while (n<z && n<r->capacity-y && r->pool[y+n]) n++;
        if (n<z && n==r->capacity-y) { vmerr(r,line,"invalid source"); break; }
        if (id==NAT_STRNCPY) {
            if (!vm_span(r,x,z,line)) break;
            memmove(r->pool+x,r->pool+y,n);
            memset(r->pool+x+n,0,z-n);
        } else {
            char *s=vm_string(r,x,line);
            if (!s) break;
            uint32_t d=x+(uint32_t)strlen(s);
            if (!vm_span(r,d,n+1,line)) break;
            memmove(r->pool+d,r->pool+y,n);
            r->pool[d+n]=0;
        }
        break;
    }
    case NAT_STRCHR: case NAT_STRRCHR: case NAT_STRSTR: case NAT_STRTOK: {
        uint32_t start = id==NAT_STRTOK && !x ? r->token_next : x;
        res=mk_ptr(0);
        if (!start && id==NAT_STRTOK) break;
        char *s=vm_string(r,start,line), *p=NULL;
        if (!s) break;
        if (id==NAT_STRCHR) p=strchr(s,(int)y);
        else if (id==NAT_STRRCHR) p=strrchr(s,(int)y);
        else {
            char *delim=vm_string(r,y,line);
            if (!delim) break;
            if (id==NAT_STRSTR) p=strstr(s,delim);
            else {
                r->token_next=0;
                s+=strspn(s,delim);
                if (*s) {
                    p=s; s+=strcspn(s,delim);
                    if (*s) { *s=0; r->token_next=(uint32_t)(s-(char *)r->pool)+1; }
                }
            }
        }
        res=mk_ptr(p ? (uint32_t)(p-(char *)r->pool) : 0);
        break;
    }
    case NAT_ISALNUM: res=mk_int(isalnum(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISALPHA: res=mk_int(isalpha(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISBLANK: res=mk_int(isblank(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISCNTRL: res=mk_int(iscntrl(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISDIGIT: res=mk_int(isdigit(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISGRAPH: res=mk_int(isgraph(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISLOWER: res=mk_int(islower(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISPRINT: res=mk_int(isprint(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISPUNCT: res=mk_int(ispunct(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISSPACE: res=mk_int(isspace(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISUPPER: res=mk_int(isupper(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_ISXDIGIT: res=mk_int(isxdigit(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_TOLOWER: res=mk_int(tolower(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_TOUPPER: res=mk_int(toupper(x==UINT32_MAX ? EOF : (int)(uint8_t)x)); break;
    case NAT_LOG10: res=mk_f64(log10(val_to_double(args))); break;
    case NAT_LOG2: res=mk_f64(log2(val_to_double(args))); break;
    case NAT_EXP2: res=mk_f64(exp2(val_to_double(args))); break;
    case NAT_ROUND: res=mk_f64(round(val_to_double(args))); break;
    case NAT_TRUNC: res=mk_f64(trunc(val_to_double(args))); break;
    case NAT_SINH: res=mk_f64(sinh(val_to_double(args))); break;
    case NAT_COSH: res=mk_f64(cosh(val_to_double(args))); break;
    case NAT_TANH: res=mk_f64(tanh(val_to_double(args))); break;
    case NAT_CBRT: res=mk_f64(cbrt(val_to_double(args))); break;
    case NAT_ATAN2: res=mk_f64(atan2(val_to_double(args),val_to_double(args+1))); break;
    case NAT_HYPOT: res=mk_f64(hypot(val_to_double(args),val_to_double(args+1))); break;
    case NAT_FMIN: res=mk_f64(fmin(val_to_double(args),val_to_double(args+1))); break;
    case NAT_FMAX: res=mk_f64(fmax(val_to_double(args),val_to_double(args+1))); break;
    case NAT_ISNAN: res=mk_int(isnan(val_to_double(args))); break;
    case NAT_ISINF: res=mk_int(isinf(val_to_double(args))); break;

    case NAT_SCANF:
        res = native_scanf(r, args, argc, line);
        break;

    case NAT_PUTCHAR: {
        if (argc < 1) { vmerr(r, line, "putchar requires an argument"); break; }
        char ch = (char)val_to_int(&args[0]);
        out_ch(r, ch);
        res = mk_int((int)(unsigned char)ch);
        break;
    }
    case NAT_PUTS: {
        if (argc < 1) { vmerr(r, line, "puts requires an argument"); break; }
        char sbuf[512];
        int n = mem_read_str(r, val_to_uint(&args[0]), sbuf, sizeof(sbuf));
        out_puts(r, sbuf, n);
        out_ch(r, '\n');
        res = mk_int(n + 1);
        break;
    }

    case NAT_MALLOC: {
        if (argc < 1) { vmerr(r, line, "malloc requires an argument"); break; }
        res = mk_ptr(vm_malloc(r, val_to_uint(&args[0])));
        break;
    }
    case NAT_FREE:
        if (argc < 1) { vmerr(r, line, "free requires an argument"); break; }
        resize_block(r,x,0,line);
        break;
    case NAT_CALLOC: {
        if (argc < 2) { vmerr(r, line, "calloc requires two arguments"); break; }
        uint32_t n = val_to_uint(&args[0]);
        uint32_t sz = val_to_uint(&args[1]);
        uint32_t total = n * sz;
        if (n != 0 && total / n != sz) {
            vmerr(r, line, "calloc size overflow");
            break;
        }
        uint32_t p = vm_malloc(r, total);
        if (p && total)
            memset(r->pool + p, 0, total);
        res = mk_ptr(p);
        break;
    }
    case NAT_ABS: {
        if (argc < 1) { vmerr(r, line, "abs requires an argument"); break; }
        int32_t v = val_to_int(&args[0]);
        res = mk_int(v < 0 ? (int32_t)(0u - (uint32_t)v) : v);
        break;
    }
    case NAT_ATOI: {
        if (argc < 1) { vmerr(r, line, "atoi requires an argument"); break; }
        char sbuf[64];
        mem_read_str(r, val_to_uint(&args[0]), sbuf, sizeof(sbuf));
        res = mk_int((int32_t)strtol(sbuf, NULL, 10));
        break;
    }
    case NAT_EXIT:
        if (argc < 1) { vmerr(r, line, "exit requires an argument"); break; }
        r->exit_code=val_to_int(args);
        r->has_exit_code=1;
        r->halted = 1;
        break;
    case NAT_RAND:
        r->rng = r->rng * 1103515245u + 12345u;
        res = mk_int((int32_t)((r->rng >> 16) & 0x7FFFFFFFu));
        break;
    case NAT_SRAND:
        if (argc < 1) { vmerr(r, line, "srand requires an argument"); break; }
        r->rng = val_to_uint(&args[0]);
        break;

    case NAT_STRLEN:
        if (argc < 1) { vmerr(r, line, "strlen requires an argument"); break; }
        res = mk_uint((uint32_t)mem_strlen(r, val_to_uint(&args[0])));
        break;
    case NAT_STRCPY: {
        if (argc < 2) { vmerr(r, line, "strcpy requires two arguments"); break; }
        uint32_t d = val_to_uint(&args[0]);
        uint32_t s = val_to_uint(&args[1]);
        uint32_t i = 0;
        while (s + i < r->capacity && d + i < r->capacity) {
            uint8_t b = r->pool[s + i];
            r->pool[d + i] = b;
            if (b == 0)
                break;
            i++;
        }
        res = mk_ptr(d);
        break;
    }
    case NAT_STRCAT: {
        if (argc < 2) { vmerr(r, line, "strcat requires two arguments"); break; }
        uint32_t d = val_to_uint(&args[0]);
        uint32_t s = val_to_uint(&args[1]);
        uint32_t di = (uint32_t)mem_strlen(r, d);
        uint32_t i = 0;
        while (s + i < r->capacity && d + di + i < r->capacity) {
            uint8_t b = r->pool[s + i];
            r->pool[d + di + i] = b;
            if (b == 0)
                break;
            i++;
        }
        res = mk_ptr(d);
        break;
    }
    case NAT_STRCMP: {
        if (argc < 2) { vmerr(r, line, "strcmp requires two arguments"); break; }
        uint32_t a = val_to_uint(&args[0]);
        uint32_t b = val_to_uint(&args[1]);
        int out = 0;
        for (;;) {
            if (a >= r->capacity || b >= r->capacity) {
                vmerr(r, line, "string out of range");
                break;
            }
            unsigned char ca = r->pool[a];
            unsigned char cb = r->pool[b];
            if (ca != cb) {
                out = (ca < cb) ? -1 : 1;
                break;
            }
            if (ca == 0)
                break;
            a++;
            b++;
        }
        res = mk_int(out);
        break;
    }
    case NAT_STRNCMP: {
        if (argc < 3) { vmerr(r, line, "strncmp requires three arguments"); break; }
        uint32_t a = val_to_uint(&args[0]);
        uint32_t b = val_to_uint(&args[1]);
        uint32_t n = val_to_uint(&args[2]);
        int out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (a + i >= r->capacity || b + i >= r->capacity) {
                vmerr(r, line, "string out of range");
                break;
            }
            unsigned char ca = r->pool[a + i];
            unsigned char cb = r->pool[b + i];
            if (ca != cb) {
                out = (ca < cb) ? -1 : 1;
                break;
            }
            if (ca == 0)
                break;
        }
        res = mk_int(out);
        break;
    }
    case NAT_MEMSET: {
        if (argc < 3) { vmerr(r, line, "memset requires three arguments"); break; }
        uint32_t d = val_to_uint(&args[0]);
        uint32_t v = val_to_uint(&args[1]);
        uint32_t n = val_to_uint(&args[2]);
        if ((uint64_t)d + (uint64_t)n > (uint64_t)r->capacity) {
            vmerr(r, line, "memset out of range");
            break;
        }
        memset(r->pool + d, (int)(v & 0xFFu), (size_t)n);
        res = mk_ptr(d);
        break;
    }
    case NAT_MEMCPY: {
        if (argc < 3) { vmerr(r, line, "memcpy requires three arguments"); break; }
        uint32_t d = val_to_uint(&args[0]);
        uint32_t s = val_to_uint(&args[1]);
        uint32_t n = val_to_uint(&args[2]);
        if ((uint64_t)d + (uint64_t)n > (uint64_t)r->capacity ||
            (uint64_t)s + (uint64_t)n > (uint64_t)r->capacity) {
            vmerr(r, line, "memcpy out of range");
            break;
        }
        memmove(r->pool + d, r->pool + s, (size_t)n);
        res = mk_ptr(d);
        break;
    }

    case NAT_SQRT:  res = mk_f64(sqrt(argd(r, args, argc, 0, line))); break;
    case NAT_POW:   res = mk_f64(pow(argd(r, args, argc, 0, line), argd(r, args, argc, 1, line))); break;
    case NAT_SIN:   res = mk_f64(sin(argd(r, args, argc, 0, line))); break;
    case NAT_COS:   res = mk_f64(cos(argd(r, args, argc, 0, line))); break;
    case NAT_TAN:   res = mk_f64(tan(argd(r, args, argc, 0, line))); break;
    case NAT_FABS:  res = mk_f64(fabs(argd(r, args, argc, 0, line))); break;
    case NAT_FLOOR: res = mk_f64(floor(argd(r, args, argc, 0, line))); break;
    case NAT_CEIL:  res = mk_f64(ceil(argd(r, args, argc, 0, line))); break;
    case NAT_LOG:   res = mk_f64(log(argd(r, args, argc, 0, line))); break;
    case NAT_EXP:   res = mk_f64(exp(argd(r, args, argc, 0, line))); break;
    case NAT_ATAN:  res = mk_f64(atan(argd(r, args, argc, 0, line))); break;
    case NAT_ASIN:  res = mk_f64(asin(argd(r, args, argc, 0, line))); break;
    case NAT_ACOS:  res = mk_f64(acos(argd(r, args, argc, 0, line))); break;
    case NAT_FMOD:  res = mk_f64(fmod(argd(r, args, argc, 0, line), argd(r, args, argc, 1, line))); break;

    /* <gint.h>: keys and drawing are forwarded to the host. */
    case NAT_MILLIS:
        if (!r->plat.elapsed_ms) {
            res=mk_uint(0);
            vmerr(r,line,"millis: timer unavailable");
        } else res=mk_uint(r->plat.elapsed_ms(0,r->plat_ctx));
        break;
    case NAT_CLOCK:
        res=wide(VK_I64,r->plat.elapsed_ms ?
            (uint64_t)r->plat.elapsed_ms(1,r->plat_ctx) : (uint64_t)-1);
        break;
    case NAT_GETYEAR: case NAT_GETMONTH: case NAT_GETDAY:
    case NAT_GETHOUR: case NAT_GETMINUTE: case NAT_GETSECOND:
    case NAT_GETWEEKDAY: case NAT_GETDATETIME: case NAT_TIME: {
        int32_t v[8]={0};
        int days;
        int ok=rtc_snapshot(r,v,&days);
        if (id==NAT_TIME) {
            int64_t t=ok ? (int64_t)days*86400+v[3]*3600+v[4]*60+v[5] : -1;
            res=wide(VK_I64,(uint64_t)t);
            if (x) mem_store(r,x,LK_I64,res,line);
        } else if (id==NAT_GETDATETIME) {
            if (ok && x && vm_span(r,x,sizeof v,line)) memcpy(r->pool+x,v,sizeof v);
            else res=mk_int(-1);
        } else res=mk_int(ok ? v[id-NAT_GETYEAR] : -1);
        break;
    }
    case NAT_GETKEY:
        res = mk_int(r->plat.getkey ? r->plat.getkey(r->plat_ctx) : 0);
        break;
    case NAT_KEYDOWN:
    case NAT_KEYPRESSED:
    case NAT_KEYRELEASED:
        if (argc < 1) { vmerr(r, line, "missing key"); break; }
        res = mk_int(r->plat.key_state ? r->plat.key_state(val_to_int(args),
            id - NAT_KEYDOWN, r->plat_ctx) : 0);
        break;
    case NAT_CLEAREVENTS:
        if (r->plat.clear_keys) r->plat.clear_keys(r->plat_ctx);
        break;
    case NAT_KEYPOLL:
        res = mk_int(r->plat.keypoll ? r->plat.keypoll(r->plat_ctx) : 0);
        break;
    case NAT_DCLEAR:
        if (argc < 1) { vmerr(r, line, "dclear requires an argument"); break; }
        if (r->plat.clear)
            r->plat.clear(val_to_int(&args[0]), r->plat_ctx);
        break;
    case NAT_DPIXEL:
        if (argc < 3) { vmerr(r, line, "dpixel requires three arguments"); break; }
        if (r->plat.pixel)
            r->plat.pixel(val_to_int(&args[0]), val_to_int(&args[1]),
                          val_to_int(&args[2]), r->plat_ctx);
        break;
    case NAT_DLINE:
        if (argc < 5) { vmerr(r, line, "dline requires five arguments"); break; }
        if (r->plat.line)
            r->plat.line(val_to_int(&args[0]), val_to_int(&args[1]),
                         val_to_int(&args[2]), val_to_int(&args[3]),
                         val_to_int(&args[4]), r->plat_ctx);
        break;
    case NAT_DRECT:
        if (argc < 5) { vmerr(r, line, "drect requires five arguments"); break; }
        if (r->plat.rect)
            r->plat.rect(val_to_int(&args[0]), val_to_int(&args[1]),
                         val_to_int(&args[2]), val_to_int(&args[3]),
                         val_to_int(&args[4]), r->plat_ctx);
        break;
    case NAT_DTEXT: {
        if (argc < 4) { vmerr(r, line, "dtext requires four arguments"); break; }
        char sbuf[256];
        mem_read_str(r, val_to_uint(&args[3]), sbuf, sizeof(sbuf));
        if (r->plat.text)
            r->plat.text(val_to_int(&args[0]), val_to_int(&args[1]),
                         val_to_int(&args[2]), sbuf, r->plat_ctx);
        break;
    }
    case NAT_DUPDATE:
        if (r->plat.update)
            r->plat.update(r->plat_ctx);
        break;
    case NAT_RGB: {
        if (argc < 3) { vmerr(r, line, "rgb requires three arguments"); break; }
        /* Same packing as gint's C_RGB(): 5 bits of red, 6 of green, 5 of blue. */
        int cr = val_to_int(&args[0]) & 31;
        int cg = val_to_int(&args[1]) & 63;
        int cb = val_to_int(&args[2]) & 31;
        res = mk_int((cr << 11) | (cg << 5) | cb);
        break;
    }
    case NAT_SLEEP_MS:
        if (argc < 1) { vmerr(r, line, "sleep_ms requires an argument"); break; }
        if (r->plat.delay_ms)
            r->plat.delay_ms(val_to_int(&args[0]), r->plat_ctx);
        break;

    default:
        vmerr(r, line, "unknown library function");
        break;
    }

    if (!r->error[0])
        push(r, res);
}

/* ---- Interpreter ----------------------------------------------------- */

/* One contiguous address space per run. Never move guest pointers mid-run. */
static void acquire_pool(McResult *r,int limit)
{
    static const int sizes[]={256,192,128,96};
    for (unsigned i=0;i<sizeof sizes/sizeof *sizes;i++) {
        if (limit && sizes[i]>limit) continue;
        uint32_t bytes=sizes[i]*1024u;
        r->pool=calloc(1,bytes);
        if (r->pool) { r->capacity=bytes; return; }
    }
    r->pool=r->mem;
    r->capacity=sizeof r->mem;
}

int mc_run(const McProgram *p, McResult *r, int pool_kib)
{
    /* The host may have installed an input callback before the call. */
    int (*read_line)(char *, int, void *) = r->read_line;
    void *input_ctx = r->input_ctx;
    McPlatform plat = r->plat;
    void *plat_ctx = r->plat_ctx;

    memset(r, 0, sizeof(*r));

    r->read_line = read_line;
    r->input_ctx = input_ctx;
    r->plat = plat;
    r->plat_ctx = plat_ctx;

    if (p->ninstr <= 0 || p->entry < 0 || p->entry >= p->ninstr) {
        vmerr(r, 0, "the program is not runnable");
        return -1;
    }
    if (p->data_size < 0 || p->data_size > MC_DATA_MAX) {
        vmerr(r, 0, "static data does not fit in memory");
        return -1;
    }

    acquire_pool(r,pool_kib);
    r->next_handle=r->capacity;
    memcpy(r->pool, p->data, (size_t)p->data_size);
    r->heap_end=r->heap_base=((uint32_t)p->data_size+7u)&~7u;
    r->rng = 1;
    r->fp = r->capacity;
    r->msp = r->capacity;
    r->nframes = 0;
    r->sp = 0;

    track_pool(r);
    int pc = p->entry;
    while (!r->error[0] && !r->halted) {
        if (!(r->steps & 127u) && r->plat.cancel && r->plat.cancel(r->plat_ctx)) {
            r->stopped = r->halted = 1;
            break;
        }
        if (pc < 0 || pc >= p->ninstr) {
            vmerr(r, 0, "instruction pointer out of range");
            break;
        }

        if (r->plat.debug && r->nframes && r->plat.debug(p,r,pc,r->plat_ctx)) {
            r->stopped=r->halted=1;
            break;
        }
        McInstr in = p->code[pc];
        r->steps++;

        /* Resolve the VM token, check its signature, then dispatch through
           the same frame/native paths as direct calls. */
        if (in.op==OP_ICALL) {
            int slots=in.size, at=r->sp-slots-1;
            if (at<0 || slots>MC_MAX_ARGS+1) {vmerr(r,in.line,"bad indirect call");break;}
            McValue fn=value_at(r,at);
            uint32_t token=val_to_uint(&fn);
            uint32_t index=token-MC_FN_BASE;
            if (!token) {vmerr(r,in.line,"null function pointer");break;}
            uint32_t native=index-MC_TARGETS;
            uint16_t sig=index<MC_TARGETS ? p->targets[index].signature :
                (native>0 && native<NAT_COUNT ? p->native_signature[native] : 0);
            if (!sig || sig!=in.a) {
                vmerr(r,in.line,"invalid function pointer or signature"); break;
            }
            for (int j=0;j<slots;j++) set_value(r,at+j,value_at(r,at+j+1));
            r->sp--;
            if (index>=MC_TARGETS) {
                in.op=OP_NATIVE; in.a=(uint16_t)native; in.b=(uint8_t)slots;
            } else {
                in.op=OP_CALL; in.a=p->targets[index].entry;
            }
        }

        switch (in.op) {
        case OP_HALT:
            r->halted = 1;
            break;

        case OP_PUSH:
            push(r, mk_int(in.imm));
            pc++;
            break;
        case OP_PUSH_U:
            push(r, mk_uint((uint32_t)in.imm));
            pc++;
            break;
        case OP_PUSH_ADDR:
            push(r, mk_ptr(in.b ? (uint32_t)(r->fp + (int)in.a) : (uint32_t)in.a));
            pc++;
            break;
        case OP_PUSH_STR:
            push(r, mk_ptr((uint32_t)in.a));
            pc++;
            break;
        case OP_PUSH_CONST:
            push(r, mem_load(r, (uint32_t)in.a, (int)in.b, in.line));
            pc++;
            break;

        case OP_POP:
            (void)pop(r, in.line);
            pc++;
            break;
        case OP_DUP: {
            if (r->sp <= 0) {
                vmerr(r, in.line, "value stack underflow");
                break;
            }
            McValue v = value_at(r,r->sp-1);
            push(r, v);
            pc++;
            break;
        }
        case OP_SWAP: {
            if (r->sp < 2) {
                vmerr(r, in.line, "value stack underflow");
                break;
            }
            McValue t=value_at(r,r->sp-1);
            set_value(r,r->sp-1,value_at(r,r->sp-2));
            set_value(r,r->sp-2,t);
            pc++;
            break;
        }

        case OP_LOAD: {
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            push(r, mem_load(r, val_to_uint(&a), (int)in.b, in.line));
            pc++;
            break;
        }
        case OP_STORE: {
            McValue v = pop(r, in.line);
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            mem_store(r, val_to_uint(&a), (int)in.b, v, in.line);
            if (r->error[0]) break;
            push(r, v);
            pc++;
            break;
        }
        case OP_POP_LOCAL: {
            McValue v = pop(r, in.line);
            if (r->error[0]) break;
            mem_store(r, (uint32_t)(r->fp + (int)in.a), (int)in.b, v, in.line);
            pc++;
            break;
        }
        case OP_ARG_COPY: {
            McValue s = pop(r, in.line);
            if (r->error[0]) break;
            uint32_t src = val_to_uint(&s);
            uint32_t dst = (uint32_t)(r->fp + (int)in.a);
            if ((uint64_t)src + (uint64_t)in.size > (uint64_t)r->capacity ||
                (uint64_t)dst + (uint64_t)in.size > (uint64_t)r->capacity) {
                vmerr(r, in.line, "argument copy out of range");
                break;
            }
            memmove(r->pool + dst, r->pool + src, (size_t)in.size);
            pc++;
            break;
        }
        case OP_ALLOC:
            if (in.imm<0 || in.imm>pool_gap(r)) {
                vmerr(r, in.line, "call stack overflow");
                break;
            }
            move_stack(r,r->msp-in.imm);
            r->fp=r->msp;
            pc++;
            break;
        case OP_ZERO: {
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            uint32_t addr = val_to_uint(&a);
            if ((uint64_t)addr + (uint64_t)in.imm > (uint64_t)r->capacity) {
                vmerr(r, in.line, "memory clear out of range");
                break;
            }
            memset(r->pool + addr, 0, (size_t)in.imm);
            pc++;
            break;
        }
        case OP_COPY: {
            McValue s = pop(r, in.line);
            McValue d = pop(r, in.line);
            if (r->error[0]) break;
            uint32_t src = val_to_uint(&s);
            uint32_t dst = val_to_uint(&d);
            if ((uint64_t)src + (uint64_t)in.imm > (uint64_t)r->capacity ||
                (uint64_t)dst + (uint64_t)in.imm > (uint64_t)r->capacity) {
                vmerr(r, in.line, "memory copy out of range");
                break;
            }
            memmove(r->pool + dst, r->pool + src, (size_t)in.imm);
            push(r, mk_ptr(dst));
            pc++;
            break;
        }
        case OP_INC: {
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            uint32_t addr = val_to_uint(&a);
            McValue old = mem_load(r, addr, (in.b & 127), in.line);
            if (r->error[0]) break;
            McValue nv = do_binop(r, OP_ADD, old, mk_int(in.imm), in.line);
            if (r->error[0]) break;
            mem_store(r, addr, (in.b & 127), nv, in.line);
            if (r->error[0]) break;
            push(r, (in.b & 128) ? old : mem_load(r,addr,(in.b & 127),in.line));
            pc++;
            break;
        }

        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
        case OP_DIV:
        case OP_MOD: {
            McValue b = pop(r, in.line);
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            push(r, do_binop(r, (int)in.op, a, b, in.line));
            pc++;
            break;
        }
        case OP_AND:
        case OP_OR:
        case OP_XOR:
        case OP_SHL:
        case OP_SHR: {
            McValue b = pop(r, in.line);
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            push(r, do_bitop((int)in.op, a, b));
            pc++;
            break;
        }
        case OP_NEG: {
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            switch (a.kind) {
            case VK_DOUBLE: push(r, mk_f64(-a.v.d)); break;
            case VK_FLOAT:  push(r, mk_f32(-a.v.f)); break;
            case VK_I64: case VK_U64: push(r,wide(a.kind,0-a.v.q)); break;
            case VK_UINT:   push(r, mk_uint(0u - a.v.u)); break;
            case VK_PTR:    push(r, mk_ptr(0u - a.v.p)); break;
            default:        push(r, mk_int((int32_t)(0u - (uint32_t)a.v.i))); break;
            }
            pc++;
            break;
        }
        case OP_EQ:
        case OP_NE:
        case OP_LT:
        case OP_LE:
        case OP_GT:
        case OP_GE: {
            McValue b = pop(r, in.line);
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            push(r, do_cmp((int)in.op, a, b));
            pc++;
            break;
        }
        case OP_NOT: {
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            push(r, mk_int(val_is_zero(&a) ? 1 : 0));
            pc++;
            break;
        }
        case OP_BITNOT: {
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            if (a.kind==VK_I64 || a.kind==VK_U64)
                push(r,wide(a.kind,~a.v.q));
            else if (a.kind == VK_UINT)
                push(r, mk_uint(~a.v.u));
            else
                push(r, mk_int((int32_t)~(uint32_t)val_to_int(&a)));
            pc++;
            break;
        }
        case OP_CAST: {
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            push(r, do_cast(a, (int)in.b));
            pc++;
            break;
        }

        case OP_JMP:
            pc = (int)in.a;
            break;
        case OP_JZ: {
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            pc = val_is_zero(&a) ? (int)in.a : pc + 1;
            break;
        }
        case OP_JNZ: {
            McValue a = pop(r, in.line);
            if (r->error[0]) break;
            pc = val_is_zero(&a) ? pc + 1 : (int)in.a;
            break;
        }

        case OP_VA_START: case OP_VA_COPY: case OP_VA_END: case OP_VA_ARG:
            va_step(r,in);
            pc++;
            break;
        case OP_CALL: {
            if (r->nframes >= MC_MAX_FRAMES) {
                vmerr(r,in.line,"call depth limit exceeded"); break;
            }
            int n=in.b ? in.b-1 : 0;
            int bytes=n*(int)sizeof(McValue);
            if (n>r->sp || n>=MC_MAX_ARGS || bytes>r->msp-spill_size(r->sp-n)-(int)r->heap_end) {
                vmerr(r,in.line,"variadic stack overflow"); break;
            }
            McFrame *f=&r->frames[r->nframes++];
            r->calls++;
            if (r->nframes>r->frames_peak) r->frames_peak=r->nframes;
            f->fp=(uint32_t)r->fp;
            f->pc=(uint16_t)(pc+1);
            f->serial=0;
            if (in.b) {
                do {
                    if (r->next_va==0x0fffffff) r->next_va=0;
                    f->serial=++r->next_va;
                    for (int j=0;j<r->nframes-1;j++)
                        if (r->frames[j].serial==f->serial) { f->serial=0; break; }
                } while (!f->serial);
            }
            f->count=(uint16_t)n;
            if (n) {
                McValue tail[MC_MAX_ARGS];
                for (int j=n-1;j>=0;j--) tail[j]=pop(r,in.line);
                move_stack(r,r->msp-bytes);
                memcpy(r->pool+r->msp,tail,bytes);
            }
            f->tail=(uint32_t)r->msp;
            r->fp=r->msp;
            pc=(int)in.a;
            break;
        }
        case OP_RET:
            if (r->nframes <= 0) {
                vmerr(r, in.line, "return outside of a function");
                break;
            }
            if (r->nframes==1 && r->sp>0) {
                McValue result=value_at(r,r->sp-1);
                const McValue *ret=&result;
                if (ret->kind==VK_INT || ret->kind==VK_UINT) {
                    r->exit_code=val_to_int(ret);
                    r->has_exit_code=1;
                }
            }
            r->nframes--;
            move_stack(r,(int)(r->frames[r->nframes].tail+r->frames[r->nframes].count*sizeof(McValue)));
            r->fp = (int)r->frames[r->nframes].fp;
            pc = (int)r->frames[r->nframes].pc;
            break;

        case OP_NATIVE: {
            int argc = (int)in.b;
            if (argc < 0 || argc > MC_MAX_ARGS || argc > r->sp) {
                vmerr(r, in.line, "invalid native call");
                break;
            }
            /* A forwarded call can have three named arguments before the tail. */
            McValue args[MC_MAX_ARGS+3];
            for (int i=0;i<argc;i++) args[i]=value_at(r,r->sp-argc+i);
            r->sp-=argc;
            int id=in.a, target=forwarded_native(id);
            if (target) {
                if (!argc) { vmerr(r,in.line,"missing va_list"); break; }
                uint32_t token=val_to_uint(&args[--argc]);
                McFrame *owner=va_owner(r,token,in.line);
                if (!owner) break;
                int index=(int)(token&15), count=owner->count-index;
                if (argc+count>MC_MAX_ARGS+3) { vmerr(r,in.line,"too many arguments"); break; }
                memcpy(args+argc,r->pool+owner->tail+index*sizeof(McValue),count*sizeof(McValue));
                argc+=count;
                id=target;
            }
            r->native_calls++;
            do_native(r,id,args,argc,in.line);
            if (r->plat.cancel && r->plat.cancel(r->plat_ctx))
                r->stopped = r->halted = 1;
            pc++;
            break;
        }

        case OP_NOP:
            pc++;
            break;

        default:
            vmerr(r, in.line, "invalid instruction");
            break;
        }
    }

    for (int i=0;i<MC_FILES;i++)
        if (r->files[i].handle && file_close(&r->files[i])<0)
            vmerr(r,0,"file close failed");
    r->free_end=mc_heap_free(r);
    if (r->pool!=r->mem) free(r->pool);
    r->pool=NULL;
    return r->error[0] ? -1 : 0;
}
