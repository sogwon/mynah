/*
 * Mynah 1.4 — a small, fast bytecode-interpreted language (C implementation)
 * Copyright (c) 2026 Sogwon Choé. MIT License (see the LICENSE file)
 *
 * Build:  cc -O2 -o mynah mynah.c -lm
 * Run:    ./mynah file.myn
 *        ./mynah --version              show the version
 *        ./mynah -d file.myn            show the compiled bytecode
 *        ./mynah --gc-stress file.myn   run the GC on every object creation (for GC testing)
 *        ./mynah --manual-gc file.myn   never run the GC automatically, only when gc() is called
 *
 * Overall flow:
 *   source code → [lexer] → tokens → [compiler (Pratt parser)] → bytecode → [VM]
 *
 * Added in v0.2:
 *   - lists [1, 2, 3], maps {"name": "value"}, indexing a[i]
 *   - for x in list/map/string, break, continue
 *   - compound assignment += -= *= /=, membership test x in y
 *   - mark-sweep garbage collector (strings, lists, maps)
 *   - built-in functions: len type split input args log sleep time date datetime timestamp parse_date rand seed
 *   - list/map methods: push remove sort sort_by_value (lists and maps), shift pop pick shuffle (lists only)
 *     reading a missing list position xs[9] gives nil, like a missing map key
 *     called only in dot form (+ is not used on lists/maps; remove, keys, values were removed)
 *   - fused instructions: n - 1 → SUB_K, if n < 2 → JLT_K, x = ... → SET_*_POP
 *   - to_json / from_json
 *
 * Added in v0.3:
 *   - optional type annotations: let age: int = 29,  fn f(a: [string]) -> {name: string} { }
 *     types: int number string bool any list map fn, [T], {key: T}, ["a", "b"] (one of these), T?
 *     annotated variables, parameters and return values are checked at run time (unannotated: as before)
 *   - AI agents: declared with agent at the top of the file, called with ask and a prompt block
 *       agent claude                            the first declared agent is the default
 *       agent reviewer = codex {model: "..."}
 *       let n = ask(reviewer) -> int  followed by a comment-shaped prompt block (${expr} allowed inside)
 *       let p = async ask() ...       starts the agent without waiting; await(p, ...) or using p waits for it
 *   - free name: explicitly releases a variable (its value is reclaimed at the next GC)
 *   - calls always take parentheses: print(value, ...), ask(), ask(name)
 *   - inside brackets and as map keys, any expression works: m["name"], m[var], xs[i + 1], {"name": value, var: value}
 *     (the m.name notation was removed; so was ${ } in key position)
 *   - ${expr} inside a string inserts the value of the expression there: "sum: ${x}"
 *     (keys in type annotations are written as bare names: {name: string})
 *   - calling a type name like a function converts a value to that type: string(x), number(x), int(x), bool(x), list(x), map(x)
 *     (str, num, join were removed; join(xs, sep) is string(xs, sep))
 *
 * Designed for speed:
 *   - local/global variables are turned into slot numbers at compile time (no name lookup at run time).
 *   - on GCC/Clang, instructions are dispatched with computed goto.
 *   - the compiler fuses common instruction sequences into one.
 */
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS                /* the standard C functions are fine here */
#endif
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

/* ---------- platform ----------
 * Everything that differs between Windows and POSIX (macOS, Linux) is behind these types and the
 * functions in the "platform: processes" section: starting a program, waiting for it, stopping it,
 * reading what it wrote, and sleeping. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wchar.h>
typedef struct { HANDLE h, job; } ProcId;         /* process handle, and the job that holds its whole process tree */
typedef HANDLE FileH;
#define NO_FILE NULL
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
typedef pid_t ProcId;
typedef int FileH;
#define NO_FILE (-1)
#endif

/* computed goto needs GCC or Clang. Define MYNAH_SWITCH_DISPATCH to build the portable switch loop anyway */
#if (defined(__GNUC__) || defined(__clang__)) && !defined(MYNAH_SWITCH_DISPATCH)
#define MYNAH_COMPUTED_GOTO 1
#endif

/* ============================================================
 * 0. Values and objects
 * ============================================================ */
typedef enum { V_NIL, V_BOOL, V_NUM, V_STR, V_LIST, V_MAP, V_FN, V_NATIVE, V_UNDEF, V_TASK } VType;
typedef enum { O_STR, O_LIST, O_MAP, O_TASK } OType;

/* Common header of GC-managed objects. Every object hangs on the objects linked list. */
typedef struct Obj { struct Obj *next; uint8_t type; bool marked; } Obj;

typedef struct Str Str;
typedef struct List List;
typedef struct Map Map;
typedef struct Fn Fn;
typedef struct Task Task;
typedef struct Value Value;
/* Built-in function: on success stores the result in *out and returns true; on failure leaves a message via nerr() and returns false */
typedef bool (*NativeFn)(int argc, Value *args, Value *out);

struct Value {
    VType t;
    union { bool b; double n; Obj *o; Str *s; List *l; Map *m; Fn *f; NativeFn nat; Task *task; } as;
};

struct Str  { Obj obj; int len; uint32_t hash; char chars[]; };
struct List { Obj obj; int count, cap; Value *items; };
typedef struct { Value key, val; } Entry;
/* Map: a hash table that keeps insertion order.
 * entries pile up in insertion order, and index maps hash → entry number.
 * A deleted slot has its key marked V_UNDEF and is cleaned up when the table is rebuilt. */
struct Map  { Obj obj; int count, cap, live, icap; Entry *entries; int32_t *index; };

/* A pending async ask: the agent process runs while the script carries on.
 * Using the value waits for the process and turns the value into the result. */
enum { TASK_RUNNING, TASK_EXITED, TASK_DONE, TASK_FAILED };
struct Task {
    Obj obj;
    uint8_t state;
    bool text_mode;
    int id, agent;              /* serial number shown in the log; index into agents[] */
    ProcId pid;
    FileH outfd, errfd;            /* temp files that collect the process's stdout and stderr */
    int status;                 /* exit code, once the process has exited */
    char *exe;                  /* program name, for error messages */
    char *err;                  /* the error message, if the ask failed */
    Value spec, result;         /* result type; the result once it has arrived */
};

#define NIL_V       ((Value){V_NIL,    {.n = 0}})
#define UNDEF_V     ((Value){V_UNDEF,  {.n = 0}})
#define BOOL_V(x)   ((Value){V_BOOL,   {.b = (x)}})
#define NUM_V(x)    ((Value){V_NUM,    {.n = (x)}})
#define STR_V(x)    ((Value){V_STR,    {.s = (x)}})
#define LIST_V(x)   ((Value){V_LIST,   {.l = (x)}})
#define MAP_V(x)    ((Value){V_MAP,    {.m = (x)}})
#define FN_V(x)     ((Value){V_FN,     {.f = (x)}})
#define NATIVE_V(x) ((Value){V_NATIVE, {.nat = (x)}})
#define TASK_V(x)   ((Value){V_TASK,   {.task = (x)}})
#define IS_OBJ(v)   ((v).t == V_STR || (v).t == V_LIST || (v).t == V_MAP || (v).t == V_TASK)

static void *xrealloc(void *p, size_t n) {
    p = realloc(p, n);
    if (!p && n) { fprintf(stderr, "out of memory\n"); exit(70); }
    return p;
}

static char *xstrndup(const char *s, int n) {
    char *p = xrealloc(NULL, n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

/* Bytecode chunk and function. Functions are created only at compile time and live to the end (not GC-managed). */
typedef struct {
    uint8_t *code; int *lines; int count, cap;
    Value *consts; int nconsts, cconsts;
} Chunk;

struct Fn { int arity; Chunk chunk; char *name; };

static Fn **all_fns;        /* list that lets the GC treat every function's constants as roots */
static int nfns, cfns;

/* Global variables: names become numbers at compile time; at run time only the gvals array is used */
static char **gnames;
static Value *gvals;
static unsigned char *gfreed;  /* whether a global was released with free (kept to tell error messages apart) */
static Value *gtypes;       /* types of global variables (compile time only; V_UNDEF if none) */
static int nglobals, cglobals;

/* VM stack (declared here because it is a GC root) */
#define FRAMES_MAX 1024
#define FRAME_ROOM 512                 /* headroom in slots that a single call may use */
#define STACK_MAX ((FRAMES_MAX + 2) * FRAME_ROOM)
static Value stack[STACK_MAX];
static Value *vm_sp = stack;           /* stack top as seen by the GC (set before allocating) */

/* ============================================================
 * 1. Memory and the garbage collector (mark-sweep)
 * ============================================================ */
static Obj *objects;
static size_t bytes_alloc, next_gc = 1u << 20;
static bool gc_on, gc_stress;
static bool gc_manual;                  /* --manual-gc: collect only when gc() is called */
static Obj **gray;
static int ngray, cgray;
static Value *tmp_roots;               /* briefly protects objects a built-in is still building */
static int ntmp, ctmp;
static void collect(void);

/* All heap memory goes through this function, which tracks its size. The GC never runs here. */
static void *mem(void *p, size_t old, size_t sz) {
    bytes_alloc = bytes_alloc - old + sz;
    if (sz == 0) { free(p); return NULL; }
    return xrealloc(p, sz);
}

/* The GC can run only when a new object is created.
 * So before calling this function, every value that must stay alive has to be in a root (stack, globals, tmp_roots). */
static Obj *alloc_obj(size_t size, OType t) {
    if (gc_on && !gc_manual && (gc_stress || bytes_alloc > next_gc)) collect();
    Obj *o = mem(NULL, 0, size);
    o->type = t;
    o->marked = false;
    o->next = objects;
    objects = o;
    return o;
}

static void tmp_push(Value v) {
    if (ntmp == ctmp) {
        ctmp = ctmp < 16 ? 16 : ctmp * 2;
        tmp_roots = xrealloc(tmp_roots, ctmp * sizeof(Value));
    }
    tmp_roots[ntmp++] = v;
}
static void tmp_pop(void) { ntmp--; }

static uint32_t hash_bytes(const char *s, int n) {
    uint32_t h = 2166136261u;                      /* FNV-1a */
    for (int i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
    return h;
}

static Str *str_alloc(int len) {
    Str *s = (Str *)alloc_obj(sizeof(Str) + len + 1, O_STR);
    s->len = len;
    s->hash = 0;
    s->chars[len] = '\0';
    return s;
}
static Str *str_seal(Str *s) { s->hash = hash_bytes(s->chars, s->len); return s; }
static Str *str_new(const char *p, int len) {
    Str *s = str_alloc(len);
    memcpy(s->chars, p, len);
    return str_seal(s);
}

static List *list_new(void) {
    List *l = (List *)alloc_obj(sizeof(List), O_LIST);
    l->count = l->cap = 0;
    l->items = NULL;
    return l;
}
static void list_reserve(List *l, int need) {
    if (need <= l->cap) return;
    int nc = l->cap < 8 ? 8 : l->cap * 2;
    while (nc < need) nc *= 2;
    l->items = mem(l->items, sizeof(Value) * l->cap, sizeof(Value) * nc);
    l->cap = nc;
}
static void list_push(List *l, Value v) {
    list_reserve(l, l->count + 1);
    l->items[l->count++] = v;
}

/* Whether two values are equal. Lists and maps are compared by content:
 *   list: same length and every element at the same position is equal
 *   map:  same keys and an equal value for each key (insertion order is ignored)
 * When nesting is endlessly deep, as with a value that contains itself, they are equal only if the same object */
#define EQ_DEPTH_MAX 200
static bool map_get(Map *m, Value k, Value *out);
static bool values_equal_d(Value a, Value b, int depth);
static bool values_equal(Value a, Value b) { return values_equal_d(a, b, 0); }
static bool values_equal_d(Value a, Value b, int depth) {
    if (a.t != b.t) return false;
    switch (a.t) {
    case V_NIL:    return true;
    case V_BOOL:   return a.as.b == b.as.b;
    case V_NUM:    return a.as.n == b.as.n;
    case V_STR:    return a.as.s == b.as.s ||
                          (a.as.s->len == b.as.s->len && a.as.s->hash == b.as.s->hash &&
                           memcmp(a.as.s->chars, b.as.s->chars, a.as.s->len) == 0);
    case V_LIST: {
        List *x = a.as.l, *y = b.as.l;
        if (x == y) return true;
        if (x->count != y->count || depth >= EQ_DEPTH_MAX) return false;
        for (int i = 0; i < x->count; i++)
            if (!values_equal_d(x->items[i], y->items[i], depth + 1)) return false;
        return true;
    }
    case V_MAP: {
        Map *x = a.as.m, *y = b.as.m;
        if (x == y) return true;
        if (x->live != y->live || depth >= EQ_DEPTH_MAX) return false;
        for (int i = 0; i < x->count; i++) {
            Value other;
            if (x->entries[i].key.t == V_UNDEF) continue;
            if (!map_get(y, x->entries[i].key, &other)) return false;
            if (!values_equal_d(x->entries[i].val, other, depth + 1)) return false;
        }
        return true;
    }
    case V_FN:     return a.as.f == b.as.f;
    case V_NATIVE: return a.as.nat == b.as.nat;
    case V_TASK:   return a.as.task == b.as.task;
    default:       return false;
    }
}

/* Values usable as map keys: strings, numbers, booleans */
static bool valid_key(Value k) { return k.t == V_STR || k.t == V_NUM || k.t == V_BOOL; }

/* Text equal to a reserved word (if, let, list, ...) cannot be used as a map key.
 * Checked when building a map, when storing with m[key] = value, and when reading JSON */
static bool is_reserved_word(const char *s, int n);
static bool reserved_key_value(Value k) {
    if (k.t != V_STR) return false;
    Str *s = k.as.s;
    /* Quick filter: reserved words are 2-8 lowercase ASCII letters, and each first letter fixes the possible lengths (bit n = length n) */
    static const uint16_t lens[26] = {
        ['a' - 'a'] = 1 << 3 | 1 << 5,          /* and any ask agent async */
        ['b' - 'a'] = 1 << 4 | 1 << 5,          /* bool break */
        ['c' - 'a'] = 1 << 8,                   /* continue */
        ['e' - 'a'] = 1 << 4,                   /* else */
        ['f' - 'a'] = 1 << 2 | 1 << 3 | 1 << 4 | 1 << 5,   /* fn for free false */
        ['i' - 'a'] = 1 << 2 | 1 << 3,          /* if in int */
        ['l' - 'a'] = 1 << 3 | 1 << 4,          /* let list */
        ['m' - 'a'] = 1 << 3,                   /* map */
        ['n' - 'a'] = 1 << 3 | 1 << 6,          /* nil not number */
        ['o' - 'a'] = 1 << 2,                   /* or */
        ['p' - 'a'] = 1 << 5,                   /* print */
        ['r' - 'a'] = 1 << 6,                   /* return */
        ['s' - 'a'] = 1 << 6,                   /* string */
        ['t' - 'a'] = 1 << 4,                   /* true */
        ['w' - 'a'] = 1 << 5,                   /* while */
    };
    unsigned c = (unsigned char)s->chars[0] - 'a';
    if (s->len > 8 || c >= 26 || !(lens[c] >> s->len & 1)) return false;
    return is_reserved_word(s->chars, s->len);
}
#define RESERVED_KEY_MSG "reserved word '%s' cannot be used as a map key"
/* The check is turned off briefly while reading the outer envelope of agent CLI output (the payload is checked separately once extracted) */
static bool json_allow_reserved;

static uint32_t hash_value(Value k) {
    switch (k.t) {
    case V_STR:  return k.as.s->hash;
    case V_BOOL: return k.as.b ? 1231u : 1237u;
    case V_NUM: {
        double d = k.as.n;
        if (d == 0) d = 0;                         /* treat -0 and 0 as equal */
        uint64_t u;
        memcpy(&u, &d, sizeof u);
        u ^= u >> 33; u *= 0xff51afd7ed558ccdULL; u ^= u >> 33;
        return (uint32_t)u;
    }
    default: return 0;
    }
}

static Map *map_new(void) {
    Map *m = (Map *)alloc_obj(sizeof(Map), O_MAP);
    m->count = m->cap = m->live = m->icap = 0;
    m->entries = NULL;
    m->index = NULL;
    return m;
}

/* Number of the index slot holding the key, or -1 if absent */
static int map_find(Map *m, Value k, uint32_t h) {
    if (m->icap == 0) return -1;
    uint32_t mask = (uint32_t)m->icap - 1;
    for (uint32_t i = h & mask;; i = (i + 1) & mask) {
        int32_t e = m->index[i];
        if (e == -1) return -1;
        if (values_equal(m->entries[e].key, k)) return (int)i;
    }
}

static void map_place(Map *m, int e) {
    uint32_t mask = (uint32_t)m->icap - 1;
    uint32_t i = hash_value(m->entries[e].key) & mask;
    while (m->index[i] != -1) i = (i + 1) & mask;
    m->index[i] = e;
}

/* Clean out deleted slots and rebuild index with a generous size */
static void map_rebuild(Map *m) {
    int j = 0;
    for (int i = 0; i < m->count; i++)
        if (m->entries[i].key.t != V_UNDEF) m->entries[j++] = m->entries[i];
    m->count = j;
    int need = 8;
    while (need < (m->count + 1) * 4) need *= 2;   /* start at a load factor of 1/4 or less */
    m->index = mem(m->index, sizeof(int32_t) * m->icap, sizeof(int32_t) * need);
    m->icap = need;
    memset(m->index, 0xff, sizeof(int32_t) * need); /* all -1 */
    for (int e = 0; e < m->count; e++) map_place(m, e);
}

static void map_set(Map *m, Value k, Value v) {
    uint32_t h = hash_value(k);
    int slot = map_find(m, k, h);
    if (slot >= 0) { m->entries[m->index[slot]].val = v; return; }
    if ((m->count + 1) * 2 > m->icap) map_rebuild(m);
    if (m->count == m->cap) {
        int nc = m->cap < 8 ? 8 : m->cap * 2;
        m->entries = mem(m->entries, sizeof(Entry) * m->cap, sizeof(Entry) * nc);
        m->cap = nc;
    }
    int e = m->count++;
    m->entries[e] = (Entry){k, v};
    m->live++;
    map_place(m, e);
}

static bool map_get(Map *m, Value k, Value *out) {
    int slot = map_find(m, k, hash_value(k));
    if (slot < 0) return false;
    *out = m->entries[m->index[slot]].val;
    return true;
}

static bool map_remove(Map *m, Value k) {
    int slot = map_find(m, k, hash_value(k));
    if (slot < 0) return false;
    Entry *en = &m->entries[m->index[slot]];
    en->key = UNDEF_V;
    en->val = NIL_V;
    m->live--;
    return true;
}

/* ---------- GC ---------- */
static void mark_obj(Obj *o) {
    if (o->marked) return;
    o->marked = true;
    if (o->type == O_STR) return;                 /* a string holds no other values */
    if (ngray == cgray) {
        cgray = cgray < 64 ? 64 : cgray * 2;
        gray = xrealloc(gray, cgray * sizeof(Obj *));
    }
    gray[ngray++] = o;
}
static void mark_value(Value v) { if (IS_OBJ(v)) mark_obj(v.as.o); }

static void task_dispose(Task *t);

static void free_obj(Obj *o) {
    switch (o->type) {
    case O_STR: mem(o, sizeof(Str) + ((Str *)o)->len + 1, 0); break;
    case O_LIST: {
        List *l = (List *)o;
        mem(l->items, sizeof(Value) * l->cap, 0);
        mem(l, sizeof(List), 0);
        break;
    }
    case O_MAP: {
        Map *m = (Map *)o;
        mem(m->entries, sizeof(Entry) * m->cap, 0);
        mem(m->index, sizeof(int32_t) * m->icap, 0);
        mem(m, sizeof(Map), 0);
        break;
    }
    case O_TASK:
        task_dispose((Task *)o);                /* stops the agent if it is still running */
        mem(o, sizeof(Task), 0);
        break;
    }
}

static void collect(void) {
    /* 1) Mark roots: stack, globals, function constants, temporaries of built-ins */
    for (Value *p = stack; p < vm_sp; p++) mark_value(*p);
    for (int i = 0; i < nglobals; i++) mark_value(gvals[i]);
    for (int i = 0; i < nfns; i++)
        for (int k = 0; k < all_fns[i]->chunk.nconsts; k++) mark_value(all_fns[i]->chunk.consts[k]);
    for (int i = 0; i < ntmp; i++) mark_value(tmp_roots[i]);

    /* 2) Follow and mark the values that marked objects point to */
    while (ngray > 0) {
        Obj *o = gray[--ngray];
        if (o->type == O_LIST) {
            List *l = (List *)o;
            for (int i = 0; i < l->count; i++) mark_value(l->items[i]);
        } else if (o->type == O_MAP) {
            Map *m = (Map *)o;
            for (int i = 0; i < m->count; i++) {
                mark_value(m->entries[i].key);
                mark_value(m->entries[i].val);
            }
        } else if (o->type == O_TASK) {
            Task *t = (Task *)o;
            mark_value(t->spec);
            mark_value(t->result);
        }
    }

    /* 3) Free the unmarked objects */
    Obj **pp = &objects;
    while (*pp) {
        Obj *o = *pp;
        if (o->marked) { o->marked = false; pp = &o->next; }
        else { *pp = o->next; free_obj(o); }
    }
    next_gc = bytes_alloc * 2 < (1u << 20) ? (1u << 20) : bytes_alloc * 2;
}

/* ============================================================
 * 2. Converting values to text
 * ============================================================ */
typedef struct { char *p; int len, cap; } Buf;

/* The longest text a Buf or a string can hold. Lengths are ints, so anything near 2 GB would overflow them */
#define TEXT_MAX (1 << 30)

static void buf_add(Buf *b, const char *s, int n) {
    size_t need = (size_t)b->len + (size_t)n + 1;
    if (n < 0 || need > (size_t)TEXT_MAX + 1) {
        fprintf(stderr, "out of memory: text longer than 1 GB\n");
        exit(70);
    }
    if (need > (size_t)b->cap) {
        size_t nc = b->cap < 64 ? 64 : (size_t)b->cap * 2;
        while (nc < need) nc *= 2;
        if (nc > (size_t)TEXT_MAX + 1) nc = (size_t)TEXT_MAX + 1;
        b->p = xrealloc(b->p, nc);
        b->cap = (int)nc;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}
static void buf_str(Buf *b, const char *s) { buf_add(b, s, (int)strlen(s)); }

static void fmt_num(double n, char *buf) {
    if (fabs(n) < 1e15 && n == (double)(long long)n) snprintf(buf, 64, "%lld", (long long)n);
    else snprintf(buf, 64, "%.14g", n);
}

/* quote: strings inside lists/maps are shown with quotes */
static void buf_value(Buf *b, Value v, bool quote, int depth) {
    char tmp[64];
    switch (v.t) {
    case V_NIL:  buf_str(b, "nil"); break;
    case V_BOOL: buf_str(b, v.as.b ? "true" : "false"); break;
    case V_NUM:  fmt_num(v.as.n, tmp); buf_str(b, tmp); break;
    case V_STR:
        if (quote) buf_add(b, "\"", 1);
        buf_add(b, v.as.s->chars, v.as.s->len);
        if (quote) buf_add(b, "\"", 1);
        break;
    case V_LIST:
        if (depth > 8) { buf_str(b, "[...]"); break; }
        buf_add(b, "[", 1);
        for (int i = 0; i < v.as.l->count; i++) {
            if (i) buf_add(b, ", ", 2);
            buf_value(b, v.as.l->items[i], true, depth + 1);
        }
        buf_add(b, "]", 1);
        break;
    case V_MAP: {
        if (depth > 8) { buf_str(b, "{...}"); break; }
        buf_add(b, "{", 1);
        bool first = true;
        for (int i = 0; i < v.as.m->count; i++) {
            Entry *e = &v.as.m->entries[i];
            if (e->key.t == V_UNDEF) continue;
            if (!first) buf_add(b, ", ", 2);
            first = false;
            buf_value(b, e->key, true, depth + 1);
            buf_add(b, ": ", 2);
            buf_value(b, e->val, true, depth + 1);
        }
        buf_add(b, "}", 1);
        break;
    }
    case V_FN:     buf_str(b, "<fn "); buf_str(b, v.as.f->name); buf_str(b, ">"); break;
    case V_NATIVE: buf_str(b, "<native fn>"); break;
    case V_TASK:                                /* the VM waits before a value is used, so this is rarely seen */
        if (v.as.task->state == TASK_DONE) buf_value(b, v.as.task->result, quote, depth);
        else buf_str(b, "<pending>");
        break;
    default:       buf_str(b, "<undefined>"); break;
    }
}

/* ---------- Log file ----------
 * Whatever went to and from the screen during a run is also recorded verbatim in the log file. The date and time appear only on the start and end lines:
 *
 *   # script-file-name
 *   (blank line)
 *   (yyyy-mm-dd hh:mm:ss start)
 *   (blank line)
 *   lines printed by print(), input() prompts and the text entered, error messages — exactly as shown on screen
 *   lines recorded with log(value, ...) — not on screen, only in the log
 *   [ask] agent-name: the prompt sent (up to 100 characters, then an ellipsis)
 *   [answer] agent-name: the result returned
 *   (blank line)
 *   (yyyy-mm-dd hh:mm:ss end)
 *
 * If records from an earlier run exist, one blank line is put before "# script-file-name".
 * The log file is set with --log path; otherwise it is the script name with .myn replaced by .log.
 * The file is opened when the run starts and appended to on every run. If it cannot be opened, this is reported once and logging is turned off */
static char *log_path;
static bool log_path_given;                     /* set with --log, rather than the default next to the script */
static const char *log_script = "";             /* file name of the running script (without the folder) */
static FILE *log_file;
static bool log_off;
static void log_stamp(const char *what) {        /* one "(yyyy-mm-dd hh:mm:ss start)" line */
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(log_file, "(%s %s)\n", stamp, what);
}
static void log_close(void) {                   /* when the program ends (normally or on error), write the end line */
    if (!log_file) return;
    fputc('\n', log_file);
    log_stamp("end");
    fclose(log_file);
    log_file = NULL;
}
/* Opens the log for appending. A new log is readable by its owner only, since it holds prompts and answers.
 * The default log, next to the script, is not opened through a symbolic link: in a folder others can write to,
 * a link planted there would make the run append to a file it points to. A path given with --log is the
 * user's own choice, so a link there is followed (--log /dev/stderr works). */
static FILE *log_fopen(const char *path, bool given) {
#ifdef _WIN32
    (void)given;
    return fopen(path, "a");
#else
    int flags = O_WRONLY | O_APPEND | O_CREAT;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;                         /* agents started later must not inherit it */
#endif
#ifdef O_NOFOLLOW
    if (!given) flags |= O_NOFOLLOW;
#endif
    int fd = open(path, flags, 0600);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "a");
    if (!f) close(fd);
    return f;
#endif
}
static bool log_open(void) {
    if (log_file) return true;
    if (log_off || !log_path) return false;
    log_file = log_fopen(log_path, log_path_given);
    if (!log_file) {
        log_off = true;
#ifdef ELOOP
        if (errno == ELOOP && !log_path_given)
            fprintf(stderr, "cannot open log file '%s'; logging is disabled: it is a symbolic link "
                            "(to log there anyway, give the path with --log)\n", log_path);
        else
#endif
        fprintf(stderr, "cannot open log file '%s'; logging is disabled: %s\n", log_path, strerror(errno));
        return false;
    }
    fseek(log_file, 0, SEEK_END);
    if (ftell(log_file) > 0) fputc('\n', log_file); /* leave a blank line after the earlier run's records */
    fprintf(log_file, "# %s\n\n", log_script);
    log_stamp("start");
    fputc('\n', log_file);
    atexit(log_close);
    return true;
}
/* Writes a piece of text and a newline to the log. If tag is given, "[tag] " is prepended (marks lines not shown on screen).
 * flush: write to the file right away (errors, input, log(), agents). print is buffered for speed */
static void log_line(const char *tag, const char *text, int len, bool flush) {
    if (!log_open()) return;
    if (tag) fprintf(log_file, "[%s] ", tag);
    if (len > 0) fwrite(text, 1, len, log_file);
    fputc('\n', log_file);
    if (flush) fflush(log_file);
}

static void print_value(Value v) {
    if (v.t == V_STR) { fwrite(v.as.s->chars, 1, v.as.s->len, stdout); return; }
    Buf b = {0};
    buf_value(&b, v, false, 0);
    if (b.len) fwrite(b.p, 1, b.len, stdout);
    free(b.p);
}

/* String concatenation (a side that is not a string is converted to text). a and b must be in roots.
 * Returns NULL if the result would be longer than TEXT_MAX. */
static Str *concat(Value a, Value b) {
    if (a.t == V_STR && b.t == V_STR) {
        if ((size_t)a.as.s->len + (size_t)b.as.s->len > (size_t)TEXT_MAX) return NULL;
        Str *s = str_alloc(a.as.s->len + b.as.s->len);
        memcpy(s->chars, a.as.s->chars, a.as.s->len);
        memcpy(s->chars + a.as.s->len, b.as.s->chars, b.as.s->len);
        return str_seal(s);
    }
    Buf buf = {0};
    buf_value(&buf, a, false, 0);
    buf_value(&buf, b, false, 0);
    Str *s = str_new(buf.p ? buf.p : "", buf.len);
    free(buf.p);
    return s;
}

/* ============================================================
 * 2.5 JSON conversion (to_json / from_json / reading agent results)
 * ============================================================ */
static void buf_json_str(Buf *b, const char *s, int n) {
    buf_add(b, "\"", 1);
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':  buf_add(b, "\\\"", 2); break;
        case '\\': buf_add(b, "\\\\", 2); break;
        case '\n': buf_add(b, "\\n", 2); break;
        case '\r': buf_add(b, "\\r", 2); break;
        case '\t': buf_add(b, "\\t", 2); break;
        default:
            if (c < 0x20) {
                char t[8];
                snprintf(t, sizeof t, "\\u%04x", c);
                buf_add(b, t, 6);
            } else {
                buf_add(b, s + i, 1);          /* UTF-8 as is */
            }
        }
    }
    buf_add(b, "\"", 1);
}

/* Mynah value → JSON text. Returns an error message on failure, NULL on success */
static const char *buf_json(Buf *b, Value v, int depth) {
    char tmp[64];
    if (depth > 64) return "the value is nested too deeply or contains itself";
    switch (v.t) {
    case V_NIL:  buf_str(b, "null"); return NULL;
    case V_BOOL: buf_str(b, v.as.b ? "true" : "false"); return NULL;
    case V_NUM:
        if (!isfinite(v.as.n)) { buf_str(b, "null"); return NULL; }
        if (fabs(v.as.n) < 1e15 && v.as.n == (double)(long long)v.as.n)
            snprintf(tmp, sizeof tmp, "%lld", (long long)v.as.n);
        else
            snprintf(tmp, sizeof tmp, "%.17g", v.as.n);
        buf_str(b, tmp);
        return NULL;
    case V_STR: buf_json_str(b, v.as.s->chars, v.as.s->len); return NULL;
    case V_LIST:
        buf_add(b, "[", 1);
        for (int i = 0; i < v.as.l->count; i++) {
            if (i) buf_add(b, ",", 1);
            const char *e = buf_json(b, v.as.l->items[i], depth + 1);
            if (e) return e;
        }
        buf_add(b, "]", 1);
        return NULL;
    case V_MAP: {
        buf_add(b, "{", 1);
        bool first = true;
        for (int i = 0; i < v.as.m->count; i++) {
            Entry *en = &v.as.m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (!first) buf_add(b, ",", 1);
            first = false;
            if (en->key.t == V_STR) {
                buf_json_str(b, en->key.as.s->chars, en->key.as.s->len);
            } else {                            /* number/boolean keys as text */
                Buf k = {0};
                buf_value(&k, en->key, false, 0);
                buf_json_str(b, k.p, k.len);
                free(k.p);
            }
            buf_add(b, ":", 1);
            const char *e = buf_json(b, en->val, depth + 1);
            if (e) return e;
        }
        buf_add(b, "}", 1);
        return NULL;
    }
    default:
        return "functions cannot be converted to JSON";
    }
}

/* JSON text → Mynah value.
 * Lists/maps/keys under construction are kept on tmp_roots to protect them from the GC. */
typedef struct { const char *p, *end; const char *err; } JP;

static void jp_ws(JP *j) {
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}
static int jp_hex4(JP *j) {
    if (j->end - j->p < 4) return -1;
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = j->p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    j->p += 4;
    return v;
}
static void buf_utf8(Buf *b, unsigned cp) {
    char t[4];
    int n;
    if (cp < 0x80) { t[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { t[0] = (char)(0xC0 | (cp >> 6)); t[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) {
        t[0] = (char)(0xE0 | (cp >> 12)); t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[2] = (char)(0x80 | (cp & 0x3F)); n = 3;
    } else {
        t[0] = (char)(0xF0 | (cp >> 18)); t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[3] = (char)(0x80 | (cp & 0x3F)); n = 4;
    }
    buf_add(b, t, n);
}
static Str *jp_string(JP *j) {
    j->p++;                                     /* opening quote */
    Buf b = {0};
    while (j->p < j->end && *j->p != '"') {
        char c = *j->p++;
        if (c != '\\') { buf_add(&b, &c, 1); continue; }
        if (j->p >= j->end) break;
        char e = *j->p++;
        switch (e) {
        case 'n': buf_add(&b, "\n", 1); break;
        case 't': buf_add(&b, "\t", 1); break;
        case 'r': buf_add(&b, "\r", 1); break;
        case 'b': buf_add(&b, "\b", 1); break;
        case 'f': buf_add(&b, "\f", 1); break;
        case '/': case '"': case '\\': buf_add(&b, &e, 1); break;
        case 'u': {
            int cp = jp_hex4(j);
            if (cp < 0) { j->err = "invalid \\u escape"; free(b.p); return NULL; }
            if (cp >= 0xD800 && cp <= 0xDBFF && j->end - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u') {
                j->p += 2;
                int lo = jp_hex4(j);
                if (lo >= 0xDC00 && lo <= 0xDFFF) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            }
            buf_utf8(&b, (unsigned)cp);
            break;
        }
        default:
            j->err = "invalid escape";
            free(b.p);
            return NULL;
        }
    }
    if (j->p >= j->end) { j->err = "unterminated string"; free(b.p); return NULL; }
    j->p++;                                     /* closing quote */
    Str *s = str_new(b.p ? b.p : "", b.len);
    free(b.p);
    return s;
}
static bool jp_lit(JP *j, const char *w) {
    size_t n = strlen(w);
    if ((size_t)(j->end - j->p) < n || memcmp(j->p, w, n) != 0) return false;
    j->p += n;
    return true;
}
static bool jp_value(JP *j, Value *out, int depth) {
    if (depth > 200) { j->err = "JSON is nested too deeply"; return false; }
    jp_ws(j);
    if (j->p >= j->end) { j->err = "JSON ended unexpectedly"; return false; }
    char c = *j->p;
    if (c == '"') {
        Str *s = jp_string(j);
        if (!s) return false;
        *out = STR_V(s);
        return true;
    }
    if (c == '[') {
        j->p++;
        List *l = list_new();
        tmp_push(LIST_V(l));
        jp_ws(j);
        if (j->p < j->end && *j->p == ']') { j->p++; tmp_pop(); *out = LIST_V(l); return true; }
        for (;;) {
            Value v;
            if (!jp_value(j, &v, depth + 1)) { tmp_pop(); return false; }
            list_push(l, v);
            jp_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == ']') { j->p++; break; }
            j->err = "expected ',' or ']' in list";
            tmp_pop();
            return false;
        }
        tmp_pop();
        *out = LIST_V(l);
        return true;
    }
    if (c == '{') {
        j->p++;
        Map *m = map_new();
        tmp_push(MAP_V(m));
        jp_ws(j);
        if (j->p < j->end && *j->p == '}') { j->p++; tmp_pop(); *out = MAP_V(m); return true; }
        for (;;) {
            jp_ws(j);
            if (j->p >= j->end || *j->p != '"') { j->err = "object keys must be strings"; tmp_pop(); return false; }
            Str *k = jp_string(j);
            if (!k) { tmp_pop(); return false; }
            if (!json_allow_reserved && reserved_key_value(STR_V(k))) {
                static char msg[96];
                snprintf(msg, sizeof msg, RESERVED_KEY_MSG, k->chars);
                j->err = msg;
                tmp_pop();
                return false;
            }
            tmp_push(STR_V(k));
            jp_ws(j);
            if (j->p >= j->end || *j->p != ':') { j->err = "expected ':' after key"; tmp_pop(); tmp_pop(); return false; }
            j->p++;
            Value v;
            if (!jp_value(j, &v, depth + 1)) { tmp_pop(); tmp_pop(); return false; }
            map_set(m, STR_V(k), v);
            tmp_pop();
            jp_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == '}') { j->p++; break; }
            j->err = "expected ',' or '}' in object";
            tmp_pop();
            return false;
        }
        tmp_pop();
        *out = MAP_V(m);
        return true;
    }
    if (jp_lit(j, "true"))  { *out = BOOL_V(true); return true; }
    if (jp_lit(j, "false")) { *out = BOOL_V(false); return true; }
    if (jp_lit(j, "null"))  { *out = NIL_V; return true; }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *e;
        double d = strtod(j->p, &e);          /* the input always ends with '\0' */
        if (e == j->p || e > j->end) { j->err = "invalid number"; return false; }
        j->p = e;
        *out = NUM_V(d);
        return true;
    }
    j->err = "unknown JSON value";
    return false;
}
/* Returns true on success. *out is not in a root, so the caller must protect it before creating more objects. */
static bool json_decode(const char *s, int n, Value *out, const char **err) {
    JP j = {s, s + n, NULL};
    if (!jp_value(&j, out, 0)) { *err = j.err; return false; }
    jp_ws(&j);
    if (j.p != j.end) { *err = "unexpected characters after JSON"; return false; }
    return true;
}

/* ============================================================
 * 2.6 Types (shared by variable annotations, run-time checks, and agent result formats)
 *
 * Types are represented as Mynah values:
 *   "int" "number" "string" "bool" "any" "list" "map" "fn"   basic types (strings)
 *   "a|b|c"           choices (a string)
 *   [T]               list of T (a one-element list)
 *   [nil, T]          T or nil  (written T?)
 *   {key: T, ...}     a map with these keys
 * ============================================================ */
static const char *value_type_name(Value v) {
    static const char *names[] = {"nil", "bool", "number", "string", "list", "map", "function", "function", "undefined", "pending"};
    return names[v.t];
}

static bool is_optional_type(Value spec) {
    return spec.t == V_LIST && spec.as.l->count == 2 && spec.as.l->items[0].t == V_NIL;
}

/* Whether it is a basic type name */
static bool is_prim_type(const char *s, int n) {
    static const char *names[] = {"string", "number", "int", "bool", "any", "list", "map", "fn"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if ((int)strlen(names[i]) == n && memcmp(names[i], s, n) == 0) return true;
    return false;
}

static bool prim_matches(Value v, const char *s, int n) {
    switch (n) {
    case 6: return s[0] == 's' ? v.t == V_STR : v.t == V_NUM;             /* string, number */
    case 3:
        if (s[0] == 'i') return v.t == V_NUM && v.as.n >= -9.2e18 && v.as.n <= 9.2e18 &&
                                v.as.n == (double)(int64_t)v.as.n;                /* int */
        if (s[0] == 'a') return true;                                     /* any */
        return v.t == V_MAP;                                              /* map */
    case 4: return s[0] == 'b' ? v.t == V_BOOL : v.t == V_LIST;           /* bool, list */
    case 2: return v.t == V_FN || v.t == V_NATIVE;                        /* fn */
    default: return false;
    }
}

/* Whether a value matches a type */
static bool type_matches(Value v, Value spec) {
    if (spec.t == V_STR) {
        const char *s = spec.as.s->chars;
        int n = spec.as.s->len;
        if (!memchr(s, '|', n)) return prim_matches(v, s, n);
        if (v.t != V_STR) return false;
        const char *p = s, *end = s + n;           /* whether it is one of the choices */
        for (;;) {
            const char *bar = memchr(p, '|', end - p);
            const char *q = bar ? bar : end;
            const char *x = p, *z = q;
            while (x < z && *x == ' ') x++;
            while (z > x && z[-1] == ' ') z--;
            if (z - x == v.as.s->len && memcmp(x, v.as.s->chars, z - x) == 0) return true;
            if (!bar) return false;
            p = bar + 1;
        }
    }
    if (spec.t == V_LIST) {
        if (is_optional_type(spec)) return v.t == V_NIL || type_matches(v, spec.as.l->items[1]);
        if (v.t != V_LIST) return false;
        for (int i = 0; i < v.as.l->count; i++)
            if (!type_matches(v.as.l->items[i], spec.as.l->items[0])) return false;
        return true;
    }
    if (spec.t == V_MAP) {
        if (v.t != V_MAP) return false;
        for (int i = 0; i < spec.as.m->count; i++) {
            Entry *en = &spec.as.m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            Value got = NIL_V;
            map_get(v.as.m, en->key, &got);        /* a missing key is checked as nil (T? keys may be omitted) */
            if (!type_matches(got, en->val)) return false;
        }
        return true;
    }
    return false;
}

/* Basic types become 1-byte tags in instructions at compile time (so the VM does not parse text) */
enum { TT_COMPLEX, TT_STRING, TT_NUMBER, TT_INT, TT_BOOL, TT_ANY, TT_LIST, TT_MAP, TT_FN };
static int type_tag(Value spec) {
    if (spec.t != V_STR) return TT_COMPLEX;
    static const char *names[] = {"string", "number", "int", "bool", "any", "list", "map", "fn"};
    for (int i = 0; i < 8; i++)
        if (strcmp(spec.as.s->chars, names[i]) == 0) return TT_STRING + i;
    return TT_COMPLEX;
}
static inline bool is_int_num(double d) { return d >= -9.2e18 && d <= 9.2e18 && d == (double)(int64_t)d; }
static inline bool fast_type_check(int tag, Value v, Value spec) {
    switch (tag) {
    case TT_STRING: return v.t == V_STR;
    case TT_NUMBER: return v.t == V_NUM;
    case TT_INT:    return v.t == V_NUM && is_int_num(v.as.n);
    case TT_BOOL:   return v.t == V_BOOL;
    case TT_ANY:    return true;
    case TT_LIST:   return v.t == V_LIST;
    case TT_MAP:    return v.t == V_MAP;
    case TT_FN:     return v.t == V_FN || v.t == V_NATIVE;
    default:        return type_matches(v, spec);
    }
}

/* Type as human-readable text: [string], {name: string, age: int?}, ["a", "b"] */
static void type_to_str(Buf *b, Value spec) {
    if (spec.t == V_STR) {
        const char *s = spec.as.s->chars;
        int n = spec.as.s->len;
        if (!memchr(s, '|', n)) { buf_add(b, s, n); return; }
        for (int i = 0, start = 0; i <= n; i++) {
            if (i < n && s[i] != '|') continue;
            buf_add(b, start ? ", " : "[", start ? 2 : 1);
            buf_add(b, "\"", 1);
            buf_add(b, s + start, i - start);
            buf_add(b, "\"", 1);
            start = i + 1;
        }
        buf_add(b, "]", 1);
        return;
    }
    if (spec.t == V_LIST) {
        if (is_optional_type(spec)) { type_to_str(b, spec.as.l->items[1]); buf_add(b, "?", 1); return; }
        buf_add(b, "[", 1);
        if (spec.as.l->count > 0) type_to_str(b, spec.as.l->items[0]);
        buf_add(b, "]", 1);
        return;
    }
    if (spec.t == V_MAP) {
        buf_add(b, "{", 1);
        bool first = true;
        for (int i = 0; i < spec.as.m->count; i++) {
            Entry *en = &spec.as.m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (!first) buf_add(b, ", ", 2);
            first = false;
            buf_value(b, en->key, false, 0);
            buf_add(b, ": ", 2);
            type_to_str(b, en->val);
        }
        buf_add(b, "}", 1);
        return;
    }
    buf_str(b, "?");
}

/* Type → JSON Schema (to tell an agent the result format). Returns an error message on failure */
static const char *type_schema(Buf *b, Value spec, int depth) {
    static char msg[200];
    if (depth > 32) return "the result type is nested too deeply";
    if (spec.t == V_STR) {
        const char *s = spec.as.s->chars;
        int n = spec.as.s->len;
        if (memchr(s, '|', n)) {               /* "a|b|c" → choices */
            buf_str(b, "{\"type\":\"string\",\"enum\":[");
            int start = 0;
            bool first = true;
            for (int i = 0; i <= n; i++) {
                if (i < n && s[i] != '|') continue;
                int x = start, z = i;
                while (x < z && s[x] == ' ') x++;
                while (z > x && s[z - 1] == ' ') z--;
                if (z == x) return "a choice list ([\"a\", \"b\"]) contains an empty item";
                if (!first) buf_add(b, ",", 1);
                first = false;
                buf_json_str(b, s + x, z - x);
                start = i + 1;
            }
            buf_str(b, "]}");
            return NULL;
        }
        if (strcmp(s, "string") == 0)      buf_str(b, "{\"type\":\"string\"}");
        else if (strcmp(s, "number") == 0) buf_str(b, "{\"type\":\"number\"}");
        else if (strcmp(s, "int") == 0)    buf_str(b, "{\"type\":\"integer\"}");
        else if (strcmp(s, "bool") == 0)   buf_str(b, "{\"type\":\"boolean\"}");
        else if (strcmp(s, "list") == 0)   buf_str(b, "{\"type\":\"array\"}");
        else if (strcmp(s, "map") == 0)    buf_str(b, "{\"type\":\"object\"}");
        else if (strcmp(s, "any") == 0 || strcmp(s, "fn") == 0) {
            return "any and fn cannot be used in an agent's result type";
        } else {
            snprintf(msg, sizeof msg, "unknown result type: %.40s (string, number, int, bool, \"a\"|\"b\", [type], {key: type})", s);
            return msg;
        }
        return NULL;
    }
    if (spec.t == V_LIST) {
        if (is_optional_type(spec)) {
            buf_str(b, "{\"anyOf\":[");
            const char *e = type_schema(b, spec.as.l->items[1], depth + 1);
            if (e) return e;
            buf_str(b, ",{\"type\":\"null\"}]}");
            return NULL;
        }
        if (spec.as.l->count != 1) return "a list type must hold exactly one element type, like [string]";
        buf_str(b, "{\"type\":\"array\",\"items\":");
        const char *e = type_schema(b, spec.as.l->items[0], depth + 1);
        if (e) return e;
        buf_add(b, "}", 1);
        return NULL;
    }
    if (spec.t == V_MAP) {
        Map *m = spec.as.m;
        if (m->live == 0) return "a map type needs at least one key";
        buf_str(b, "{\"type\":\"object\",\"properties\":{");
        bool first = true;
        for (int i = 0; i < m->count; i++) {
            Entry *en = &m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (en->key.t != V_STR) return "map type keys must be strings";
            if (!first) buf_add(b, ",", 1);
            first = false;
            buf_json_str(b, en->key.as.s->chars, en->key.as.s->len);
            buf_add(b, ":", 1);
            const char *e = type_schema(b, en->val, depth + 1);
            if (e) return e;
        }
        buf_str(b, "},\"required\":[");
        first = true;
        for (int i = 0; i < m->count; i++) {
            Entry *en = &m->entries[i];
            if (en->key.t == V_UNDEF) continue;
            if (!first) buf_add(b, ",", 1);
            first = false;
            buf_json_str(b, en->key.as.s->chars, en->key.as.s->len);
        }
        buf_str(b, "],\"additionalProperties\":false}");
        return NULL;
    }
    return "a result type must be a basic type (number, etc.), a list ([type]), or a map ({key: type})";
}

/* ============================================================
 * 2.7 AI agent list (filled by the agent declarations at the top of the file)
 *
 * Every agent is invoked by running a command-line program (CLI). API keys are not handled.
 * Kinds:
 *   claude   Claude Code   claude -p --output-format json [--json-schema ...] -- prompt
 *   codex    Codex CLI     codex exec --skip-git-repo-check -- prompt
 *   gemini   Gemini CLI    gemini -p prompt
 *   antigravity  Antigravity CLI  agy -p prompt
 *   cli      any other program (cmd option required):  cmd [args...] prompt  → stdout is the answer
 * ============================================================ */
typedef struct {
    const char *name, *cmd;         /* cmd: default executable */
    const char *pre[3];             /* leading arguments that are always added */
    const char *model_flag;         /* argument that passes the model (without it the model option cannot be used) */
    const char *prompt_flag;        /* argument placed right before the prompt */
    bool claude;                    /* Claude Code-specific handling (JSON output, --json-schema) */
} AgentKind;
static const AgentKind agent_kinds[] = {
    {"claude", "claude", {NULL},                              "--model", "--", true},
    {"codex",  "codex",  {"exec", "--skip-git-repo-check"},   "--model", "--", false},
    {"gemini", "gemini", {NULL},                              "--model", "-p", false},
    {"antigravity", "agy", {NULL},                            "--model", "-p", false},
    {"cli",    NULL,     {NULL},                              NULL,      NULL, false},
};
#define NAGENT_KINDS ((int)(sizeof agent_kinds / sizeof agent_kinds[0]))
#define AGENT_KIND_NAMES "claude, codex, gemini, antigravity, cli"

/* One declared agent. Options are fixed at declaration and do not change at run time. */
typedef struct {
    char *name;
    const AgentKind *kind;
    char *cmd, *model, *system, *dir;           /* common options */
    char **args;                                /* common option: extra command-line arguments */
    int nargs;
    char *permission, *tools;                   /* claude only (tools is comma-joined) */
} Agent;
#define AGENTS_MAX 64
static Agent agents[AGENTS_MAX];                /* number 0 is the default agent */
static int nagents;

/* Built-in function invoked by ask calls (defined below) */
static bool n_agent(int argc, Value *a, Value *out);
static bool n_agent_async(int argc, Value *a, Value *out);
static bool n_string(int argc, Value *a, Value *out);
static bool n_number(int argc, Value *a, Value *out);
static bool n_int(int argc, Value *a, Value *out);
static bool n_bool(int argc, Value *a, Value *out);
static bool n_list(int argc, Value *a, Value *out);
static bool n_map(int argc, Value *a, Value *out);
static bool n_shift(int argc, Value *a, Value *out);
static bool n_pop(int argc, Value *a, Value *out);
static bool n_push(int argc, Value *a, Value *out);
static bool n_remove(int argc, Value *a, Value *out);
static bool n_sort(int argc, Value *a, Value *out);
static bool n_sort_by_value(int argc, Value *a, Value *out);
static bool n_pick(int argc, Value *a, Value *out);
static bool n_shuffle(int argc, Value *a, Value *out);

/* ============================================================
 * 3. Bytecode
 * ============================================================ */
/* Operand formats (for the disassembler) */
enum { F_NONE, F_U8, F_CONST, F_GLOBAL, F_FWD, F_BACK, F_U8FWD, F_U8BACK, F_COUNT, F_KFWD, F_CHECK, F_CHECKL };

#define OPCODES(X)                                                                        \
    X(OP_CONST, F_CONST) X(OP_NIL, F_NONE) X(OP_TRUE, F_NONE) X(OP_FALSE, F_NONE)         \
    X(OP_POP, F_NONE) X(OP_POPN, F_U8) X(OP_DUP2, F_NONE)                                 \
    X(OP_GET_LOCAL, F_U8) X(OP_SET_LOCAL, F_U8) X(OP_SET_LOCAL_POP, F_U8)                 \
    X(OP_GET_GLOBAL, F_GLOBAL) X(OP_SET_GLOBAL, F_GLOBAL) X(OP_SET_GLOBAL_POP, F_GLOBAL)  \
    X(OP_DEF_GLOBAL, F_GLOBAL) X(OP_FREE_GLOBAL, F_GLOBAL)                                                            \
    X(OP_ADD, F_NONE) X(OP_SUB, F_NONE) X(OP_MUL, F_NONE) X(OP_DIV, F_NONE)               \
    X(OP_MOD, F_NONE) X(OP_NEG, F_NONE) X(OP_NOT, F_NONE)                                 \
    X(OP_EQ, F_NONE) X(OP_NE, F_NONE) X(OP_LT, F_NONE) X(OP_LE, F_NONE)                   \
    X(OP_GT, F_NONE) X(OP_GE, F_NONE) X(OP_IN, F_NONE)                                    \
    X(OP_ADD_K, F_CONST) X(OP_SUB_K, F_CONST) X(OP_MUL_K, F_CONST) X(OP_DIV_K, F_CONST)   \
    X(OP_MOD_K, F_CONST) X(OP_LT_K, F_CONST) X(OP_LE_K, F_CONST) X(OP_GT_K, F_CONST)      \
    X(OP_GE_K, F_CONST)                                                                   \
    X(OP_JUMP, F_FWD) X(OP_JUMP_IF_FALSE, F_FWD) X(OP_AND, F_FWD) X(OP_OR, F_FWD)         \
    X(OP_LOOP, F_BACK)                                                                    \
    X(OP_JLT, F_FWD) X(OP_JLE, F_FWD) X(OP_JGT, F_FWD) X(OP_JGE, F_FWD)                   \
    X(OP_JLT_K, F_KFWD) X(OP_JLE_K, F_KFWD) X(OP_JGT_K, F_KFWD) X(OP_JGE_K, F_KFWD)       \
    X(OP_FOR_PREP, F_U8FWD) X(OP_FOR_STEP, F_U8BACK) X(OP_ITER, F_U8FWD)                  \
    X(OP_LIST, F_COUNT) X(OP_MAP, F_COUNT) X(OP_INDEX_GET, F_NONE) X(OP_INDEX_SET, F_NONE) \
    X(OP_CALL, F_U8) X(OP_INVOKE, F_U8) X(OP_RETURN, F_NONE) X(OP_PRINT, F_U8)                                \
    X(OP_CHECK, F_CHECK) X(OP_CHECK_LOCAL, F_CHECKL)

#define X(o, f) o,
typedef enum { OPCODES(X) } Op;
#undef X
#define X(o, f) #o,
static const char *op_names[] = { OPCODES(X) };
#undef X
#define X(o, f) f,
static const uint8_t op_fmt[] = { OPCODES(X) };
#undef X

static void chunk_write(Chunk *c, uint8_t b, int line) {
    if (c->count == c->cap) {
        c->cap = c->cap < 16 ? 16 : c->cap * 2;
        c->code = xrealloc(c->code, c->cap);
        c->lines = xrealloc(c->lines, c->cap * sizeof(int));
    }
    c->code[c->count] = b;
    c->lines[c->count] = line;
    c->count++;
}

static int chunk_const(Chunk *c, Value v) {
    if (c->nconsts == c->cconsts) {
        c->cconsts = c->cconsts < 8 ? 8 : c->cconsts * 2;
        c->consts = xrealloc(c->consts, c->cconsts * sizeof(Value));
    }
    c->consts[c->nconsts] = v;
    return c->nconsts++;
}

static Fn *fn_new(const char *name, int len) {
    Fn *f = xrealloc(NULL, sizeof(Fn));
    memset(f, 0, sizeof(Fn));
    f->name = xstrndup(name, len);
    if (nfns == cfns) {
        cfns = cfns < 16 ? 16 : cfns * 2;
        all_fns = xrealloc(all_fns, cfns * sizeof(Fn *));
    }
    all_fns[nfns++] = f;
    return f;
}

static int global_slot(const char *s, int len) {
    for (int i = 0; i < nglobals; i++)
        if ((int)strlen(gnames[i]) == len && memcmp(gnames[i], s, len) == 0) return i;
    if (nglobals == 0xffff) { fprintf(stderr, "too many global variables\n"); exit(65); }
    if (nglobals == cglobals) {
        cglobals = cglobals < 16 ? 16 : cglobals * 2;
        gnames = xrealloc(gnames, cglobals * sizeof(char *));
        gvals = xrealloc(gvals, cglobals * sizeof(Value));
        gtypes = xrealloc(gtypes, cglobals * sizeof(Value));
        gfreed = xrealloc(gfreed, cglobals);
    }
    gnames[nglobals] = xstrndup(s, len);
    gvals[nglobals] = UNDEF_V;
    gtypes[nglobals] = UNDEF_V;
    gfreed[nglobals] = 0;
    return nglobals++;
}

/* ============================================================
 * 4. Lexer: source string → tokens
 * ============================================================ */
typedef enum {
    T_LPAREN, T_RPAREN, T_LBRACE, T_RBRACE, T_LBRACKET, T_RBRACKET,
    T_COMMA, T_COLON, T_DOT, T_DOTDOT, T_PIPE, T_QUESTION, T_ARROW,
    T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PERCENT,
    T_PLUSEQ, T_MINUSEQ, T_STAREQ, T_SLASHEQ,
    T_EQ, T_EQEQ, T_BANGEQ, T_LT, T_LE, T_GT, T_GE,
    T_IDENT, T_STRING, T_NUMBER,
    T_INTERP,               /* ${  (not used outside strings; for a helpful error) */
    T_TYPE,                 /* type names: int number string bool any list map */
    T_AGENT, T_AND, T_ASK, T_ASYNC, T_BREAK, T_CONTINUE, T_ELSE, T_FALSE, T_FN, T_FOR, T_FREE, T_IF, T_IN, T_LET,
    T_NIL, T_NOT, T_OR, T_PRINT, T_RETURN, T_TRUE, T_WHILE,
    T_ERROR, T_EOF
} TType;

typedef struct { TType type; const char *start; int len; int line; } Token;

static struct { const char *start, *cur; int line; } L;

static void lex_init(const char *src) { L.start = L.cur = src; L.line = 1; }
static bool at_end(void) { return *L.cur == '\0'; }
static char adv(void) { return *L.cur++; }
static char peek(void) { return *L.cur; }
static char peek2(void) { return at_end() ? '\0' : L.cur[1]; }
static bool lmatch(char c) { if (*L.cur != c || at_end()) return false; L.cur++; return true; }

static Token make(TType t) { return (Token){t, L.start, (int)(L.cur - L.start), L.line}; }
static Token err_tok(const char *m) { return (Token){T_ERROR, m, (int)strlen(m), L.line}; }

/* Bytes 0x80 and above also count as letters → non-ASCII (e.g. Korean) variable names work */
static bool is_alpha(char c) { return isalpha((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; }
static bool is_digit(char c) { return c >= '0' && c <= '9'; }

static void skip_ws(void) {
    for (;;) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r') adv();
        else if (c == '\n') { L.line++; adv(); }
        else if (c == '#') { while (peek() != '\n' && !at_end()) adv(); }
        else return;
    }
}

static TType keyword(const char *s, int n) {
    static const struct { const char *k; TType t; } kw[] = {
        {"agent", T_AGENT}, {"and", T_AND}, {"ask", T_ASK}, {"async", T_ASYNC}, {"break", T_BREAK}, {"continue", T_CONTINUE}, {"else", T_ELSE},
        {"false", T_FALSE}, {"fn", T_FN}, {"for", T_FOR}, {"free", T_FREE}, {"if", T_IF}, {"in", T_IN},
        {"let", T_LET}, {"nil", T_NIL}, {"not", T_NOT}, {"or", T_OR}, {"print", T_PRINT},
        {"return", T_RETURN}, {"true", T_TRUE}, {"while", T_WHILE},
    };
    for (size_t i = 0; i < sizeof kw / sizeof kw[0]; i++)
        if ((int)strlen(kw[i].k) == n && memcmp(kw[i].k, s, n) == 0) return kw[i].t;
    /* Type names are reserved words too. They cannot be used as variable or function names */
    static const char *const types[] = {"int", "number", "string", "bool", "any", "list", "map"};
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++)
        if ((int)strlen(types[i]) == n && memcmp(types[i], s, n) == 0) return T_TYPE;
    return T_IDENT;
}

static bool is_reserved_word(const char *s, int n) { return keyword(s, n) != T_IDENT; }

static bool lex_string_body(void);

/* The lexer and the parser are recursive, so nesting (brackets, blocks, types, strings inside ${expr})
 * is limited to keep them within the C stack */
#define NEST_MAX 256
static int lex_nest;                            /* strings inside ${expr} being read */
static bool lex_too_deep;

/* Reads from just after the opening quote to the closing quote.
 * The inside of ${expr} is code, so quotes in there do not close the string: "name: ${m["name"]}" */
static bool lex_string_rest(void) {
    if (lex_nest >= NEST_MAX) { lex_too_deep = true; return false; }
    lex_nest++;
    bool ok = lex_string_body();
    lex_nest--;
    return ok;
}
static bool lex_string_body(void) {
    while (peek() != '"') {
        if (at_end()) return false;
        if (peek() == '\n') L.line++;
        if (peek() == '\\' && peek2() != '\0') { adv(); adv(); continue; }
        if (peek() == '$' && peek2() == '{') {
            adv(); adv();
            for (int depth = 1; depth > 0;) {
                if (at_end()) return false;
                char c = adv();
                if (c == '\n') L.line++;
                else if (c == '{') depth++;
                else if (c == '}') depth--;
                else if (c == '"' && !lex_string_rest()) return false;
            }
            continue;
        }
        adv();
    }
    adv();
    return true;
}

static Token lex(void) {
    skip_ws();
    L.start = L.cur;
    if (at_end()) return make(T_EOF);
    char c = adv();

    if (is_alpha(c)) {
        while (is_alpha(peek()) || is_digit(peek())) adv();
        return make(keyword(L.start, (int)(L.cur - L.start)));
    }
    if (is_digit(c)) {
        while (is_digit(peek())) adv();
        /* the dots in "0..10" are not a decimal point: a fraction only when a digit follows the dot */
        if (peek() == '.' && is_digit(peek2())) {
            adv();
            while (is_digit(peek())) adv();
        }
        return make(T_NUMBER);
    }
    switch (c) {
    case '(': return make(T_LPAREN);
    case ')': return make(T_RPAREN);
    case '{': return make(T_LBRACE);
    case '}': return make(T_RBRACE);
    case '[': return make(T_LBRACKET);
    case ']': return make(T_RBRACKET);
    case ',': return make(T_COMMA);
    case ':': return make(T_COLON);
    case '%': return make(T_PERCENT);
    case '+': return make(lmatch('=') ? T_PLUSEQ : T_PLUS);
    case '-':
        if (lmatch('>')) return make(T_ARROW);
        return make(lmatch('=') ? T_MINUSEQ : T_MINUS);
    case '|': return make(T_PIPE);
    case '?': return make(T_QUESTION);
    case '*': return make(lmatch('=') ? T_STAREQ : T_STAR);
    case '/': return make(lmatch('=') ? T_SLASHEQ : T_SLASH);
    case '.': return make(lmatch('.') ? T_DOTDOT : T_DOT);
    case '=': return make(lmatch('=') ? T_EQEQ : T_EQ);
    case '<': return make(lmatch('=') ? T_LE : T_LT);
    case '>': return make(lmatch('=') ? T_GE : T_GT);
    case '!':
        if (lmatch('=')) return make(T_BANGEQ);
        return err_tok("use 'not' instead of '!'");
    case '$':
        if (lmatch('{')) return make(T_INTERP);
        return err_tok("'$' can only be used in the form ${expr}");
    case '"':
        if (!lex_string_rest())
            return err_tok(lex_too_deep ? "strings are nested too deeply inside ${expr} (up to 256 levels)" : "unterminated string");
        return make(T_STRING);
    }
    return err_tok("unknown character");
}

/* ============================================================
 * 5. Compiler: tokens → bytecode (generated directly in a single pass)
 * ============================================================ */
typedef struct { Token cur, prev; bool had_error, panic; } Parser;
static Parser P;

typedef struct { Token name; int depth; Value type; bool freed; } Local;   /* type: V_UNDEF if none, freed: released with free */

/* Info for one loop: break/continue jumps are collected and their targets filled in later */
typedef struct Loop {
    struct Loop *outer;
    int depth;                          /* scope depth where the loop began */
    int nbreaks, nconts;
    int breaks[128], conts[128];
} Loop;

typedef struct Compiler {
    struct Compiler *enclosing;
    Fn *fn;
    Local locals[256];
    int nlocals, depth;
    int last_op;        /* start position of the last instruction (for instruction fusing) */
    int last_target;    /* most recent jump target: an instruction placed here must not be fused with the previous one */
    Loop *loop;
    Value ret_type;     /* return type (V_UNDEF if none) */
} Compiler;
static Compiler *C;

static bool nest_failed;                        /* after a nesting error, the rest of the file is skipped and not reported */
static void error_at(Token *t, const char *msg) {
    if (P.panic || nest_failed) return;
    P.panic = P.had_error = true;
    char where[160] = "";
    if (t->type == T_EOF) snprintf(where, sizeof where, " at end of file");
    else if (t->type != T_ERROR) snprintf(where, sizeof where, " near '%.*s'", t->len > 100 ? 100 : t->len, t->start);
    char line[1024];
    int n = snprintf(line, sizeof line, "[line %d] Error%s: %s", t->line, where, msg);
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;
    fprintf(stderr, "%s\n", line);
    log_line(NULL, line, n, true);
    if (lex_too_deep) nest_failed = true;      /* the rest of that string would only bring more errors */
}
static void error(const char *m) { error_at(&P.prev, m); }
static void error_cur(const char *m) { error_at(&P.cur, m); }

static int nest_depth;                          /* parser nesting; limited to NEST_MAX */
static bool nest_enter(void) {
    if (nest_depth >= NEST_MAX) {
        error_cur("nested too deeply (up to 256 levels of brackets, blocks, and types)");
        nest_failed = true;
        return false;
    }
    nest_depth++;
    return true;
}
static void nest_leave(void) { nest_depth--; }

static void advance(void) {
    P.prev = P.cur;
    for (;;) {
        P.cur = lex();
        if (P.cur.type != T_ERROR) break;
        error_cur(P.cur.start);
    }
}
static bool check(TType t) { return P.cur.type == t; }
static bool match(TType t) { if (!check(t)) return false; advance(); return true; }
static void consume(TType t, const char *m) { if (check(t)) advance(); else error_cur(m); }
/* ${expr} cannot be used in strings (P.prev) whose value must be known before running, such as type annotations and agent options */
static void no_interp(void) {
    for (int i = 1; i + 2 < P.prev.len; i++) {
        if (P.prev.start[i] == '\\') { i++; continue; }
        if (P.prev.start[i] == '$' && P.prev.start[i + 1] == '{') {
            error("${expr} cannot be used in a string here (write \\$ for a literal dollar sign)");
            return;
        }
    }
}
/* A position that takes a new name. If a type name appears, report that it is a reserved word */
static void consume_name(const char *m) {
    if (check(T_TYPE)) error_cur("type names (int, number, string, bool, any, list, map) are reserved words and cannot be used as names");
    else consume(T_IDENT, m);
}
static char *unescape(Token t, int *len);
/* If a reserved word appears in the key position of a map type annotation ({name: type}), report an error and return true */
static bool bad_key(void) {
    if (!check(T_IDENT) && !check(T_NUMBER) && !check(T_STRING) && !check(T_INTERP) &&
        is_reserved_word(P.cur.start, P.cur.len)) {
        error_cur("reserved words cannot be used as map keys; use a different name");
        return true;
    }
    return false;
}

static Chunk *chunk(void) { return &C->fn->chunk; }
static void emit(uint8_t b) { chunk_write(chunk(), b, P.prev.line); }
static void emit16(int v) { emit((v >> 8) & 0xff); emit(v & 0xff); }
static int rd16(const uint8_t *p) { return (p[0] << 8) | p[1]; }

/* Instruction starts must always be emitted with op() (to remember the last instruction's position) */
static void op(uint8_t o) { C->last_op = chunk()->count; emit(o); }
static void op8(uint8_t o, int a) { op(o); emit((uint8_t)a); }
static void op16(uint8_t o, int a) { op(o); emit16(a); }

static int mark_target(void) { C->last_target = chunk()->count; return C->last_target; }

/* Opcode of the last instruction if it may be fused, otherwise -1 */
static int last_instr(void) {
    if (C->last_op < 0 || C->last_target == chunk()->count) return -1;
    return chunk()->code[C->last_op];
}
static int last_arg16(int at) { return rd16(&chunk()->code[C->last_op + at]); }
static void drop_last(void) { chunk()->count = C->last_op; C->last_op = -1; }

static int make_const(Value v) {
    int i = chunk_const(chunk(), v);
    if (i > 0xffff) { error("too many constants"); return 0; }
    return i;
}
static void emit_const(Value v) { op16(OP_CONST, make_const(v)); }

static int emit_jump(uint8_t o) { op16(o, 0xffff); return chunk()->count - 2; }
static void patch_jump(int at) {
    int d = chunk()->count - at - 2;
    if (d > 0xffff) error("jump distance is too long");
    mark_target();
    chunk()->code[at] = (d >> 8) & 0xff;
    chunk()->code[at + 1] = d & 0xff;
}
static void emit_loop(int start) {
    op(OP_LOOP);
    int d = chunk()->count - start + 2;
    if (d > 0xffff) error("loop body is too long");
    emit16(d);
}

/* Jump if the condition is false. If the condition ends in a comparison, fuse the comparison and the jump. */
static int emit_cond_jump(void) {
    int last = last_instr();
    int k;
    switch (last) {
    case OP_LT: drop_last(); return emit_jump(OP_JLT);
    case OP_LE: drop_last(); return emit_jump(OP_JLE);
    case OP_GT: drop_last(); return emit_jump(OP_JGT);
    case OP_GE: drop_last(); return emit_jump(OP_JGE);
    case OP_LT_K: case OP_LE_K: case OP_GT_K: case OP_GE_K:
        k = last_arg16(1);
        drop_last();
        op16(last == OP_LT_K ? OP_JLT_K : last == OP_LE_K ? OP_JLE_K : last == OP_GT_K ? OP_JGT_K : OP_JGE_K, k);
        emit16(0xffff);
        return chunk()->count - 2;
    default:
        return emit_jump(OP_JUMP_IF_FALSE);
    }
}

static void compiler_init(Compiler *c, const char *name, int len) {
    c->enclosing = C;
    c->fn = fn_new(name, len);
    c->nlocals = 0;
    c->depth = 0;
    c->last_op = -1;
    c->last_target = -1;
    c->loop = NULL;
    c->ret_type = UNDEF_V;
    /* slot 0 is taken by the called function itself (no name → cannot be referenced) */
    c->locals[c->nlocals++] = (Local){{T_IDENT, "", 0, 0}, 0, UNDEF_V, false};
    C = c;
}
static void emit_return_check(void);
static Fn *compiler_end(void) {
    op(OP_NIL);
    emit_return_check();               /* reaching the end without a return yields nil */
    op(OP_RETURN);
    Fn *f = C->fn;
    C = C->enclosing;
    return f;
}

/* Code that pops locals deeper than depth off the stack (the compiler's variable list is left as is) */
static void emit_pops_above(int depth) {
    int n = 0;
    for (int i = C->nlocals - 1; i >= 0 && C->locals[i].depth > depth; i--) n++;
    if (n == 1) op(OP_POP);
    else if (n > 1) op8(OP_POPN, n);
}
static void begin_scope(void) { C->depth++; }
static void end_scope(void) {
    C->depth--;
    emit_pops_above(C->depth);
    while (C->nlocals > 0 && C->locals[C->nlocals - 1].depth > C->depth) C->nlocals--;
}
static void add_local_typed(Token name, Value type) {
    if (C->nlocals == 256) { error("too many local variables in one function"); return; }
    C->locals[C->nlocals++] = (Local){name, C->depth, type, false};
}
static void add_local(Token name) { add_local_typed(name, UNDEF_V); }
static Token synthetic(const char *s) { return (Token){T_IDENT, s, (int)strlen(s), P.prev.line}; }
static int resolve_local(Token *name) {
    for (int i = C->nlocals - 1; i >= 0; i--) {
        Local *l = &C->locals[i];
        if (l->name.len == name->len && memcmp(l->name.start, name->start, name->len) == 0) {
            if (l->freed) error_at(name, "this variable was released with free; declare it again with let to reuse it");
            return i;
        }
    }
    return -1;
}

/* ---------- Type annotations ----------
 * int number string bool any list map fn,  [T],  {key: T},  ["a", "b"] (one of these),  T?   */
static Value parse_type_inner(void);
static Value parse_type(void) {
    if (!nest_enter()) return STR_V(str_new("any", 3));
    Value t = parse_type_inner();
    nest_leave();
    return t;
}
static Value parse_type_inner(void) {
    Value t;
    if (match(T_LBRACKET)) {
        if (check(T_STRING)) {
            /* ["a", "b", ...]: one of these strings (choices). Handled internally as the single string "a|b" */
            Buf b = {0};
            int n = 0;
            do {
                if (check(T_RBRACKET)) break;
                consume(T_STRING, "a choice list can only contain strings");
                if (P.panic) break;
                no_interp();
                if (memchr(P.prev.start + 1, '|', P.prev.len - 2)) error("a choice string cannot contain the '|' character");
                if (n++) buf_add(&b, "|", 1);
                buf_add(&b, P.prev.start + 1, P.prev.len - 2);
            } while (match(T_COMMA));
            consume(T_RBRACKET, "expected ']' at the end of the choice list");
            if (n < 2 && !P.panic) error("a choice list needs at least two items, like [\"a\", \"b\"]");
            t = STR_V(str_new(b.p ? b.p : "", b.len));
            free(b.p);
        } else {
            Value inner = parse_type();
            consume(T_RBRACKET, "expected ']' at the end of the list type");
            List *l = list_new();
            list_push(l, inner);
            t = LIST_V(l);
        }
    } else if (match(T_LBRACE)) {
        Map *m = map_new();
        while (!check(T_RBRACE) && !check(T_EOF)) {
            Str *k;
            if (bad_key()) break;
            if (match(T_IDENT)) k = str_new(P.prev.start, P.prev.len);
            else if (match(T_STRING)) {                      /* "text": a key that cannot be written as a name */
                no_interp();
                int kl;
                char *kb = unescape(P.prev, &kl);
                k = str_new(kb, kl);
                free(kb);
            }
            else if (check(T_INTERP)) { error_cur("${ } cannot be used in a type key; write a name or \"text\""); break; }
            else { error_cur("expected a key name in the map type"); break; }
            if (reserved_key_value(STR_V(k))) { error("reserved words cannot be used as map keys"); break; }
            consume(T_COLON, "expected ':' after the map type key");
            map_set(m, STR_V(k), parse_type());
            if (!match(T_COMMA)) break;
        }
        consume(T_RBRACE, "expected '}' at the end of the map type");
        if (m->live == 0) error("a map type needs at least one key (use map to accept any map)");
        t = MAP_V(m);
    } else if (check(T_STRING)) {
        error_cur("the \"a\"|\"b\" notation is not supported; write choices as a list: [\"a\", \"b\"]");
        advance();
        while (match(T_PIPE)) { if (check(T_STRING)) advance(); }
        return STR_V(str_new("any", 3));
    } else if (match(T_TYPE) || match(T_FN) || match(T_IDENT)) {
        const char *s = P.prev.type == T_FN ? "fn" : P.prev.start;
        int n = P.prev.type == T_FN ? 2 : P.prev.len;
        if (!is_prim_type(s, n))
            error("unknown type (int, number, string, bool, any, list, map, fn, [T], {key: T}, [\"a\", \"b\"], T?)");
        t = STR_V(str_new(s, n));
    } else {
        error_cur("expected a type");
        return STR_V(str_new("any", 3));
    }
    if (match(T_QUESTION)) {                     /* T? → T or nil */
        List *l = list_new();
        list_push(l, NIL_V);
        list_push(l, t);
        t = LIST_V(l);
    }
    return t;
}

/* Type-checks the value on top of the stack. what is the start of the error message ("variable 'age'") */
static void emit_check_top(Value type, const char *what) {
    int k = make_const(type);
    int w = make_const(STR_V(str_new(what, (int)strlen(what))));
    op8(OP_CHECK, type_tag(type));
    emit16(k);
    emit16(w);
}
static void emit_check_local(int slot, Value type, const char *what) {
    int k = make_const(type);
    int w = make_const(STR_V(str_new(what, (int)strlen(what))));
    op8(OP_CHECK_LOCAL, slot);
    emit(type_tag(type));
    emit16(k);
    emit16(w);
}
static void emit_return_check(void) {
    if (C->ret_type.t == V_UNDEF) return;
    char w[200];
    snprintf(w, sizeof w, "the return value of function '%s'", C->fn->name);
    emit_check_top(C->ret_type, w);
}

/* ---------- Expressions: Pratt parser ---------- */
typedef enum {
    PR_NONE, PR_ASSIGN, PR_OR, PR_AND, PR_EQ, PR_CMP,
    PR_TERM, PR_FACTOR, PR_UNARY, PR_CALL, PR_PRIMARY
} Prec;
typedef void (*ParseFn)(bool can_assign);
typedef struct { ParseFn prefix, infix; Prec prec; } Rule;

static Rule *rule(TType t);
static void parse_prec(Prec p);
static void expression(void) { parse_prec(PR_ASSIGN); }
static void declaration(void);

static bool is_compound(TType t) { return t == T_PLUSEQ || t == T_MINUSEQ || t == T_STAREQ || t == T_SLASHEQ; }
static TType compound_base(TType t) {
    return t == T_PLUSEQ ? T_PLUS : t == T_MINUSEQ ? T_MINUS : t == T_STAREQ ? T_STAR : T_SLASH;
}

/* Emits a binary operation. If the right side is just one numeric constant, fuse it (e.g. n - 1 → SUB_K) */
static void emit_binop(TType opk, int rhs_start) {
    Chunk *c = chunk();
    if (C->last_op == rhs_start && c->count == rhs_start + 3 && last_instr() == OP_CONST) {
        int k = last_arg16(1);
        if (c->consts[k].t == V_NUM) {
            int f = -1;
            switch (opk) {
            case T_PLUS:    f = OP_ADD_K; break;
            case T_MINUS:   f = OP_SUB_K; break;
            case T_STAR:    f = OP_MUL_K; break;
            case T_SLASH:   f = OP_DIV_K; break;
            case T_PERCENT: f = OP_MOD_K; break;
            case T_LT:      f = OP_LT_K; break;
            case T_LE:      f = OP_LE_K; break;
            case T_GT:      f = OP_GT_K; break;
            case T_GE:      f = OP_GE_K; break;
            default: break;
            }
            if (f >= 0) { drop_last(); op16((uint8_t)f, k); return; }
        }
    }
    switch (opk) {
    case T_PLUS:    op(OP_ADD); break;
    case T_MINUS:   op(OP_SUB); break;
    case T_STAR:    op(OP_MUL); break;
    case T_SLASH:   op(OP_DIV); break;
    case T_PERCENT: op(OP_MOD); break;
    case T_EQEQ:    op(OP_EQ); break;
    case T_BANGEQ:  op(OP_NE); break;
    case T_LT:      op(OP_LT); break;
    case T_LE:      op(OP_LE); break;
    case T_GT:      op(OP_GT); break;
    case T_GE:      op(OP_GE); break;
    case T_IN:      op(OP_IN); break;
    default: break;
    }
}

static void number(bool ca) {
    (void)ca;
    char buf[64];
    int n = P.prev.len < 63 ? P.prev.len : 63;
    memcpy(buf, P.prev.start, n);
    buf[n] = '\0';
    emit_const(NUM_V(strtod(buf, NULL)));
}

/* Strips the quotes from a string token and decodes escapes such as \n \t \". The caller frees the returned memory */
static char *unescape(Token t, int *len) {
    const char *s = t.start + 1;
    int n = t.len - 2, j = 0;
    char *buf = xrealloc(NULL, n + 1);
    for (int i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) {
            char e = s[++i];
            buf[j++] = e == 'n' ? '\n' : e == 't' ? '\t' : e;
        } else {
            buf[j++] = s[i];
        }
    }
    buf[j] = '\0';
    if (len) *len = j;
    return buf;
}

/* Adds a string piece (before escape processing) as a constant */
static void emit_str_piece(const char *p, int n) {
    int len;
    char *buf = unescape((Token){T_STRING, p - 1, n + 2, 0}, &len);
    emit_const(STR_V(str_new(buf, len)));
    free(buf);
}

/* Strings. When there is a ${expr}, as in "sum: ${x}", the value of the expression is inserted there:
 *   compiled as "text1" + (expr) + "text2" + ...   A literal ${ is written \$ . */
static void string(bool ca) {
    (void)ca;
    Token t = P.prev;
    const char *p = t.start + 1, *end = t.start + t.len - 1, *piece = p;
    bool any = false;
    for (; p < end; p++) {
        if (*p == '\\' && p + 1 < end) { p++; continue; }
        if (*p != '$' || p + 1 >= end || p[1] != '{') continue;

        emit_str_piece(piece, (int)(p - piece));
        if (any) op(OP_ADD);
        any = true;

        /* Compile the expression after ${ in place. Afterwards restore the lexer and tokens */
        Token saved_cur = P.cur;
        const char *saved_lstart = L.start, *saved_lcur = L.cur;
        int saved_line = L.line, line = t.line;
        for (const char *q = p; q < end; q++) if (*q == '\n') line--;   /* t.line is the line where the string ended */
        L.cur = p + 2;
        L.line = line;
        advance();
        if (check(T_RBRACE)) error_cur("expected an expression inside ${ }");
        else expression();
        bool ok = check(T_RBRACE);
        if (!ok) error_cur("${expr} in a string must be closed with '}'");
        const char *after = L.cur;              /* right after the closing '}' */
        L.start = saved_lstart; L.cur = saved_lcur; L.line = saved_line;
        P.cur = saved_cur;
        P.prev = t;
        if (!ok) return;
        op(OP_ADD);
        p = after - 1;
        piece = after;
    }
    if (!any) { emit_str_piece(piece, (int)(end - piece)); return; }
    if (end > piece) { emit_str_piece(piece, (int)(end - piece)); op(OP_ADD); }
}

static void literal(bool ca) {
    (void)ca;
    switch (P.prev.type) {
    case T_TRUE:  op(OP_TRUE); break;
    case T_FALSE: op(OP_FALSE); break;
    default:      op(OP_NIL); break;
    }
}

static void grouping(bool ca) { (void)ca; expression(); consume(T_RPAREN, "expected ')'"); }

static void unary(bool ca) {
    (void)ca;
    TType o = P.prev.type;
    if (o == T_NOT) {
        /* not binds more loosely than comparison: not a == b → not (a == b) */
        parse_prec(PR_EQ);
        op(OP_NOT);
    } else {
        parse_prec(PR_UNARY);
        op(OP_NEG);
    }
}

static void binary(bool ca) {
    (void)ca;
    TType o = P.prev.type;
    int rhs = chunk()->count;
    parse_prec((Prec)(rule(o)->prec + 1));
    emit_binop(o, rhs);
}

/* and / or: skip the right side when the left value alone decides the result */
static void and_(bool ca) { (void)ca; int j = emit_jump(OP_AND); parse_prec(PR_AND); patch_jump(j); }
static void or_(bool ca)  { (void)ca; int j = emit_jump(OP_OR);  parse_prec(PR_OR);  patch_jump(j); }

static void variable(bool can_assign) {
    Token name = P.prev;
    int slot = resolve_local(&name);
    bool local = slot >= 0;
    if (!local) slot = global_slot(name.start, name.len);

    if (can_assign && match(T_EQ)) {
        expression();
    } else if (can_assign && is_compound(P.cur.type)) {
        TType o = compound_base(P.cur.type);
        advance();
        if (local) op8(OP_GET_LOCAL, slot); else op16(OP_GET_GLOBAL, slot);
        int rhs = chunk()->count;
        expression();
        emit_binop(o, rhs);
    } else {
        if (local) op8(OP_GET_LOCAL, slot); else op16(OP_GET_GLOBAL, slot);
        return;
    }
    Value ty = local ? C->locals[slot].type : gtypes[slot];
    if (ty.t != V_UNDEF) {
        char w[200];
        snprintf(w, sizeof w, "variable '%.*s'", name.len, name.start);
        emit_check_top(ty, w);
    }
    if (local) op8(OP_SET_LOCAL, slot); else op16(OP_SET_GLOBAL, slot);
}

static void call(bool ca) {
    (void)ca;
    int argc = 0;
    if (!check(T_RPAREN)) {
        do {
            expression();
            if (++argc > 255) error("too many arguments");
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after the argument list");
    op8(OP_CALL, argc);
}

/* Index get / set / compound assignment. The stack holds [target] [key]. */
static void finish_index(bool can_assign) {
    if (can_assign && match(T_EQ)) {
        expression();
        op(OP_INDEX_SET);
    } else if (can_assign && is_compound(P.cur.type)) {
        TType o = compound_base(P.cur.type);
        advance();
        op(OP_DUP2);
        op(OP_INDEX_GET);
        int rhs = chunk()->count;
        expression();
        emit_binop(o, rhs);
        op(OP_INDEX_SET);
    } else {
        op(OP_INDEX_GET);
    }
}

/* Emits code that reads one key and pushes it. Shared by map construction ({key: value}) and brackets (m[key], xs[0]).
 * A key is any expression: m["name"], m[var], xs[i + 1], {"name": value}, {var: value}.
 * An unquoted name is read as a variable. Returns false if it could not be read */
static bool key_expr(void) {
    if (check(T_INTERP)) {
        error_cur("${ } cannot be used as a key; write the expression directly: m[name], xs[i + 1], {name: value}");
        return false;
    }
    expression();
    return !P.panic;
}

static void index_(bool can_assign) {
    if (!key_expr()) return;
    if (!check(T_RBRACKET)) {
        error_cur("only one expression is allowed inside brackets: m[\"name\"], xs[i]");
        return;
    }
    advance();
    finish_index(can_assign);
}

/* There is no m.name notation. Map values are read and written only as m["name"] or m[keyvar] */
/* List and map methods. Called only in the form target.name(args) */
static const struct { const char *name; NativeFn fn; int min, max; } methods[] = {
    {"shift", n_shift, 0, 0}, {"pop", n_pop, 0, 0}, {"push", n_push, 1, 1},
    {"remove", n_remove, 1, 1}, {"sort", n_sort, 0, 0}, {"sort_by_value", n_sort_by_value, 0, 0},
    {"pick", n_pick, 0, 0}, {"shuffle", n_shuffle, 0, 0},
};
#define NMETHODS ((int)(sizeof methods / sizeof methods[0]))
static int find_method(const char *name, int len) {
    for (int i = 0; i < NMETHODS; i++)
        if ((int)strlen(methods[i].name) == len && memcmp(methods[i].name, name, len) == 0) return i;
    return -1;
}

/* target.method(args...). Only a method call may follow a dot (map values are read with m["name"]) */
static void dot(bool can_assign) {
    (void)can_assign;
    if (!check(T_IDENT) && !check(T_TYPE)) { error_at(&P.cur, "expected a method name after '.': xs.push(value)"); return; }
    advance();
    Token name = P.prev;
    int mi = name.type == T_IDENT ? find_method(name.start, name.len) : -1;
    if (!check(T_LPAREN)) {
        if (mi >= 0) error("methods are called with parentheses: xs.push(value)");
        else error("the m.name notation is not supported; write map values as m[\"name\"]");
        return;
    }
    if (mi < 0) {
        if (name.len == 3 && memcmp(name.start, "set", 3) == 0)
            error("there is no set method; to put a value in a map, write m[key] = value");
        else if (name.len == 3 && memcmp(name.start, "add", 3) == 0)
            error("there is no add method; to merge maps, write m.push(map)");
        else
            error("unknown method; available methods: shift pop push remove sort sort_by_value");
    }
    advance();
    int argc = 0;
    if (!check(T_RPAREN)) {
        do {
            expression();
            if (++argc > 250) error("too many arguments");
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after the argument list");
    if (mi < 0) return;
    if (argc < methods[mi].min || argc > methods[mi].max) {
        char msg[160];
        if (methods[mi].min == methods[mi].max)
            snprintf(msg, sizeof msg, "%s(): expected %d argument(s) but got %d", methods[mi].name, methods[mi].min, argc);
        else
            snprintf(msg, sizeof msg, "%s(): expected %d to %d arguments but got %d", methods[mi].name, methods[mi].min, methods[mi].max, argc);
        error(msg);
        return;
    }
    emit_const(NATIVE_V(methods[mi].fn));
    op8(OP_INVOKE, argc);
}

static void list_lit(bool ca) {
    (void)ca;
    int n = 0;
    while (!check(T_RBRACKET) && !check(T_EOF)) {
        expression();
        n++;
        if (!match(T_COMMA)) break;
    }
    consume(T_RBRACKET, "expected ']' at the end of the list");
    if (n > 0xffff) error("too many list elements");
    op16(OP_LIST, n);
}

/* {"name": value, var: value} — a key is any expression. An unquoted name is read as a variable */
static void map_lit(bool ca) {
    (void)ca;
    int n = 0;
    while (!check(T_RBRACE) && !check(T_EOF)) {
        if (!key_expr()) break;
        consume(T_COLON, "expected ':' after the map key");
        expression();
        n++;
        if (!match(T_COMMA)) break;
    }
    consume(T_RBRACE, "expected '}' at the end of the map");
    if (n > 0xffff) error("too many map entries");
    op16(OP_MAP, n);
}

// ---------- ask: agent calls ----------
//   ask(name) -> type /* prompt */
//   ask() -> type /* ... */                                default (first declared) agent. The parentheses cannot be omitted
//   ask(name) /* ... */                                   string if the type is omitted
// The prompt is written in a comment-shaped block. It is text, not code, may span several lines, and
// its common indentation is stripped. ${expr} inserts the value of the expression there (lists and maps as JSON).
// A literal ${ is written \$ , and a */ that does not close the block is written \*/ .

/* Strips leading/trailing blank lines and common indentation from a prompt. '\0' marks where a ${expr} goes */
static void prompt_dedent(Buf *raw, Buf *out) {
    const char *s = raw->p ? raw->p : "";
    int n = raw->len, i = 0, min = -1;
    bool inline_first = true;                   /* whether the first line starts on the line that opened the block */
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    for (;;) {
        int j = i;
        while (j < n && (s[j] == ' ' || s[j] == '\t' || s[j] == '\r')) j++;
        if (j < n && s[j] == '\n') { i = j + 1; inline_first = false; } else break;
    }
    for (int p = i, first = 1; p < n; first = 0) {
        int j = p;
        while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
        bool blank = j >= n || s[j] == '\n' || s[j] == '\r';
        if (!(first && inline_first) && !blank && (min < 0 || j - p < min)) min = j - p;
        while (j < n && s[j] != '\n') j++;
        p = j + 1;
    }
    if (min < 0) min = 0;
    for (int p = i, first = 1; p < n; first = 0) {
        int j = p, lim = (first && inline_first) ? n : p + min;
        while (j < n && j < lim && (s[j] == ' ' || s[j] == '\t')) j++;
        int e = j;
        while (e < n && s[e] != '\n') e++;
        buf_add(out, s + j, e - j);
        if (e < n) buf_add(out, "\n", 1);
        p = e + 1;
    }
}

/* Reads a prompt block and emits code that pushes its pieces: text, expr, text, expr, ..., text.
 * On entry P.cur is the '/' of the opening marker and the lexer is at the '*' after it. Returns the piece count. */
#define PROMPT_EXPRS_MAX 120
static int prompt_body(void) {
    Token open = P.cur;
    Buf raw = {0}, text = {0};
    int consts[PROMPT_EXPRS_MAX + 1], n = 0;
    bool closed = false;

    L.cur++;                                    /* the '*' of the opening marker */
    while (*L.cur) {
        char c = *L.cur;
        if (c == '\\' && (L.cur[1] == '$' || L.cur[1] == '*')) {
            buf_add(&raw, L.cur + 1, 1);
            L.cur += 2;
            continue;
        }
        if (c == '$' && L.cur[1] == '{') {
            if (n == PROMPT_EXPRS_MAX) { error_at(&open, "too many ${expr} in one prompt"); break; }
            consts[n] = make_const(NIL_V);      /* placeholder for a text piece; filled after indentation is cleaned up */
            op16(OP_CONST, consts[n++]);
            buf_add(&raw, "", 1);
            L.cur += 2;
            advance();
            expression();
            if (!check(T_RBRACE)) { error_cur("${expr} must be closed with '}'"); break; }
            continue;                           /* the lexer is right after the closing '}' */
        }
        if (c == '*' && L.cur[1] == '/') { L.cur += 2; closed = true; break; }
        if (c == '\n') L.line++;
        buf_add(&raw, &c, 1);
        L.cur++;
    }
    if (!closed) error_at(&open, "unterminated prompt block (expected '*/')");
    consts[n] = make_const(NIL_V);
    op16(OP_CONST, consts[n++]);

    prompt_dedent(&raw, &text);
    const char *p = text.p ? text.p : "", *end = p + text.len;
    bool empty = n == 1;
    for (int i = 0; i < n; i++) {               /* cut at '\0' and fill each place */
        const char *z = p;
        while (z < end && *z) z++;
        if (z > p) empty = false;
        chunk()->consts[consts[i]] = STR_V(str_new(p, (int)(z - p)));
        p = z < end ? z + 1 : end;
    }
    if (closed && n == 1 && empty) error_at(&open, "the prompt is empty");
    free(raw.p);
    free(text.p);

    if (closed) {                               /* treat the closing marker as passed and read the next token */
        P.cur = (Token){T_SLASH, L.cur - 2, 2, L.line};
        advance();
    } else if (!*L.cur) {
        P.cur = (Token){T_EOF, L.cur, 0, L.line};
    }
    return 2 * n - 1;                           /* n texts + the n-1 expressions between them */
}

static void ask_call(NativeFn fn) {
    int idx = 0;
    if (!check(T_LPAREN)) {
        error("ask must be written with parentheses:  ask() or ask(name)");
        return;
    }
    advance();
    if (match(T_IDENT)) {
        idx = -1;
        for (int i = 0; i < nagents; i++)
            if ((int)strlen(agents[i].name) == P.prev.len && memcmp(agents[i].name, P.prev.start, P.prev.len) == 0) idx = i;
        if (idx < 0) {
            error("undeclared agent; declare it at the top of the file with 'agent name = kind'");
            idx = 0;
        }
    }
    consume(T_RPAREN, "expected an agent name and ')' after ask( (leave it empty for the default agent)");
    if (nagents == 0) error("no agent is declared; declare one at the top of the file, like 'agent claude'");

    Value ty = NIL_V;
    if (match(T_ARROW)) {
        ty = parse_type();
        Buf sb = {0};                           /* check in advance that an agent can return this type */
        const char *e = type_schema(&sb, ty, 0);
        free(sb.p);
        if (e) error(e);
    }
    if (!check(T_SLASH) || *L.cur != '*' || L.cur != P.cur.start + 1) {
        error_cur("expected a prompt block:  ask(name) -> type /* prompt */");
        return;
    }
    emit_const(NATIVE_V(fn));
    emit_const(NUM_V(idx));
    if (ty.t == V_NIL) op(OP_NIL); else emit_const(ty);
    int nparts = prompt_body();
    op8(OP_CALL, 2 + nparts);
}
static void agent_call(bool ca) { (void)ca; ask_call(n_agent); }

/* async ask(...): starts the agent and carries on. The result is waited for when the value is used, or at await(...) */
static void async_call(bool ca) {
    (void)ca;
    if (!match(T_ASK)) {
        error_cur("async must be followed by an ask call:  async ask(name) -> type /* prompt */");
        return;
    }
    ask_call(n_agent_async);
}

/* print(value, ...): prints the values on one line separated by spaces. The result is nil.
 * Like any other function call, the parentheses are required */
static void print_call(bool ca) {
    (void)ca;
    if (!check(T_LPAREN)) {
        error("print is a function; call it with parentheses: print(value, ...)");
        return;
    }
    advance();
    int n = 0;
    if (!check(T_RPAREN)) {
        do { expression(); n++; } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after print(");
    if (n > 255) error("too many arguments to print");
    op8(OP_PRINT, n);
}

/* A type name in expression position */
/* A type name in expression position: if '(' follows immediately, it is a conversion call. string(x), int(x), ...
 * Only the function value is pushed here; the arguments and the call are handled by the '(' that follows (call) */
static void type_call(bool ca) {
    (void)ca;
    static const struct { const char *name; NativeFn fn; } conv[] = {
        {"string", n_string}, {"number", n_number}, {"int", n_int},
        {"bool", n_bool}, {"list", n_list}, {"map", n_map},
    };
    Token t = P.prev;
    if (!check(T_LPAREN) || P.cur.line != t.line) {
        error("type names are reserved words and cannot be used as variables or values; to convert a value, call it with parentheses, like string(value)");
        return;
    }
    for (size_t i = 0; i < sizeof conv / sizeof conv[0]; i++)
        if ((int)strlen(conv[i].name) == t.len && memcmp(conv[i].name, t.start, t.len) == 0) {
            emit_const(NATIVE_V(conv[i].fn));
            return;
        }
    error("any has no conversion function (only string, number, int, bool, list, map)");
}

/* agent is used only in declarations. In expression position, tell the user to use ask */
static void agent_misuse(bool ca) {
    (void)ca;
    error("agent is only used to declare an agent; to call one, write ask:  ask(name) -> type /* prompt */");
}

static Rule rules[] = {
    [T_LPAREN]   = {grouping, call,   PR_CALL},
    [T_LBRACKET] = {list_lit, index_, PR_CALL},
    [T_DOT]      = {NULL,     dot,    PR_CALL},
    [T_LBRACE]   = {map_lit,  NULL,   PR_NONE},
    [T_MINUS]    = {unary,    binary, PR_TERM},
    [T_PLUS]     = {NULL,     binary, PR_TERM},
    [T_STAR]     = {NULL,     binary, PR_FACTOR},
    [T_SLASH]    = {NULL,     binary, PR_FACTOR},
    [T_PERCENT]  = {NULL,     binary, PR_FACTOR},
    [T_EQEQ]     = {NULL,     binary, PR_EQ},
    [T_BANGEQ]   = {NULL,     binary, PR_EQ},
    [T_LT]       = {NULL,     binary, PR_CMP},
    [T_LE]       = {NULL,     binary, PR_CMP},
    [T_GT]       = {NULL,     binary, PR_CMP},
    [T_GE]       = {NULL,     binary, PR_CMP},
    [T_IN]       = {NULL,     binary, PR_CMP},
    [T_AND]      = {NULL,     and_,   PR_AND},
    [T_OR]       = {NULL,     or_,    PR_OR},
    [T_NOT]      = {unary,    NULL,   PR_NONE},
    [T_IDENT]    = {variable, NULL,   PR_NONE},
    [T_ASK]      = {agent_call, NULL, PR_NONE},
    [T_ASYNC]    = {async_call, NULL, PR_NONE},
    [T_PRINT]    = {print_call, NULL, PR_NONE},
    [T_TYPE]     = {type_call, NULL, PR_NONE},
    [T_AGENT]    = {agent_misuse, NULL, PR_NONE},
    [T_STRING]   = {string,   NULL,   PR_NONE},
    [T_NUMBER]   = {number,   NULL,   PR_NONE},
    [T_TRUE]     = {literal,  NULL,   PR_NONE},
    [T_FALSE]    = {literal,  NULL,   PR_NONE},
    [T_NIL]      = {literal,  NULL,   PR_NONE},
    [T_EOF]      = {NULL,     NULL,   PR_NONE},
};
static Rule *rule(TType t) { return &rules[t]; }

static void parse_prec_inner(Prec p);
static void parse_prec(Prec p) {
    if (!nest_enter()) return;
    parse_prec_inner(p);
    nest_leave();
}
static void parse_prec_inner(Prec p) {
    advance();
    ParseFn prefix = rule(P.prev.type)->prefix;
    if (!prefix) { error("expected an expression"); return; }
    bool can_assign = p <= PR_ASSIGN;
    prefix(can_assign);

    while (p <= rule(P.cur.type)->prec) {
        /* there are no semicolons, so '(' and '[' after a line break are taken as the start of a new statement */
        if ((P.cur.type == T_LPAREN || P.cur.type == T_LBRACKET) && P.cur.line != P.prev.line) break;
        advance();
        rule(P.prev.type)->infix(can_assign);
    }
    if (can_assign && (match(T_EQ) || is_compound(P.cur.type))) error("invalid assignment target");
}

/* ---------- Statements ---------- */
static void block(void) {
    while (!check(T_RBRACE) && !check(T_EOF)) declaration();
    consume(T_RBRACE, "expected '}' at the end of the block");
}
static void body(void) {
    consume(T_LBRACE, "expected '{'");
    begin_scope();
    block();
    end_scope();
}

static void loop_begin(Loop *l) {
    l->outer = C->loop;
    l->depth = C->depth;
    l->nbreaks = l->nconts = 0;
    C->loop = l;
}
static void loop_continue_here(Loop *l) { for (int i = 0; i < l->nconts; i++) patch_jump(l->conts[i]); }
static void loop_end(Loop *l) {
    for (int i = 0; i < l->nbreaks; i++) patch_jump(l->breaks[i]);
    C->loop = l->outer;
}

static void break_stmt(bool is_break) {
    Loop *l = C->loop;
    if (!l) { error(is_break ? "break cannot be used outside a loop" : "continue cannot be used outside a loop"); return; }
    emit_pops_above(l->depth);       /* pop the locals created inside the loop */
    int j = emit_jump(OP_JUMP);
    if (is_break) {
        if (l->nbreaks == 128) { error("too many break statements in one loop"); return; }
        l->breaks[l->nbreaks++] = j;
    } else {
        if (l->nconts == 128) { error("too many continue statements in one loop"); return; }
        l->conts[l->nconts++] = j;
    }
}

static void if_stmt(void) {
    expression();
    int to_else = emit_cond_jump();
    body();
    if (match(T_ELSE)) {
        int to_end = emit_jump(OP_JUMP);
        patch_jump(to_else);
        if (match(T_IF)) if_stmt();
        else body();
        patch_jump(to_end);
    } else {
        patch_jump(to_else);
    }
}

static void while_stmt(void) {
    int start = mark_target();
    expression();
    int exit = emit_cond_jump();
    Loop l;
    loop_begin(&l);
    body();
    loop_continue_here(&l);
    emit_loop(start);
    patch_jump(exit);
    loop_end(&l);
}

/* for i in start..end { }   (end is exclusive)
 * for x in list/map/string { }   (keys for a map, one character at a time for a string) */
static void for_stmt(void) {
    begin_scope();
    consume_name("expected a loop variable name");
    Token var = P.prev;
    consume(T_IN, "expected 'in'");
    expression();
    Loop l;

    if (match(T_DOTDOT)) {
        expression();
        add_local(var);                          /* the slot holding the start value = the loop variable */
        int slot = C->nlocals - 1;
        add_local(synthetic("(end)"));           /* hidden slot holding the end value */
        op8(OP_FOR_PREP, slot);
        int exit = chunk()->count;
        emit16(0xffff);
        int body_start = mark_target();
        loop_begin(&l);
        body();
        loop_continue_here(&l);
        op8(OP_FOR_STEP, slot);
        emit16(chunk()->count - body_start + 2);
        patch_jump(exit);
    } else {
        /* stack: [collection] [position] [loop variable] */
        add_local(synthetic("(seq)"));
        int seq = C->nlocals - 1;
        emit_const(NUM_V(0));
        add_local(synthetic("(i)"));
        op(OP_NIL);
        add_local(var);
        int start = mark_target();
        op8(OP_ITER, seq);
        int exit = chunk()->count;
        emit16(0xffff);
        loop_begin(&l);
        body();
        loop_continue_here(&l);
        emit_loop(start);
        patch_jump(exit);
    }
    loop_end(&l);
    end_scope();
}

static void return_stmt(void) {
    if (check(T_RBRACE) || check(T_EOF) || P.cur.line != P.prev.line) op(OP_NIL);
    else expression();
    emit_return_check();
    op(OP_RETURN);
}


static void expr_stmt(void) {
    expression();
    /* for an assignment statement, fuse the assignment and the pop */
    int last = last_instr();
    if (last == OP_SET_LOCAL) {
        int s = chunk()->code[C->last_op + 1];
        drop_last();
        op8(OP_SET_LOCAL_POP, s);
    } else if (last == OP_SET_GLOBAL) {
        int g = last_arg16(1);
        drop_last();
        op16(OP_SET_GLOBAL_POP, g);
    } else {
        op(OP_POP);
    }
}

/* free name[, name...]
 * Breaks the link between a variable and its value. If nothing else refers to the value, its memory is reclaimed at the next GC.
 *   locals:  can be released only inside the block that declared them; using them afterwards is a compile error
 *   globals: can be released anywhere; using them afterwards is a runtime error */
static void free_stmt(void) {
    do {
        consume(T_IDENT, "expected a variable name after free");
        if (P.panic) return;
        Token name = P.prev;
        int slot = resolve_local(&name);
        if (P.panic) return;
        if (slot >= 0) {
            Local *l = &C->locals[slot];
            if (l->depth != C->depth) {
                error_at(&name, "a local variable can only be freed in the block where it was declared (not from an inner block)");
                return;
            }
            op(OP_NIL);
            op8(OP_SET_LOCAL_POP, slot);
            l->freed = true;
        } else {
            op16(OP_FREE_GLOBAL, global_slot(name.start, name.len));
        }
    } while (match(T_COMMA));
}

static void statement(void) {
    if (match(T_IF))            if_stmt();
    else if (match(T_WHILE))    while_stmt();
    else if (match(T_FOR))      for_stmt();
    else if (match(T_FREE))     free_stmt();
    else if (match(T_RETURN))   return_stmt();
    else if (match(T_BREAK))    break_stmt(true);
    else if (match(T_CONTINUE)) break_stmt(false);
    else if (match(T_LBRACE))   { begin_scope(); block(); end_scope(); }
    else                        expr_stmt();
}

static void let_decl(void) {
    consume_name("expected a variable name");
    Token name = P.prev;
    Value ty = UNDEF_V;
    if (match(T_COLON)) ty = parse_type();
    if (match(T_EQ)) expression(); else op(OP_NIL);
    if (ty.t != V_UNDEF) {
        char w[200];
        snprintf(w, sizeof w, "variable '%.*s'", name.len, name.start);
        emit_check_top(ty, w);
    }
    if (C->depth > 0) {
        add_local_typed(name, ty);        /* the value is already on top of the stack, so that slot is the variable */
    } else {
        int g = global_slot(name.start, name.len);
        gtypes[g] = ty;
        op16(OP_DEF_GLOBAL, g);
    }
}

/* ---------- agent declarations ----------
 *   agent claude                          when the name and the kind are the same
 *   agent reviewer = claude {model: "sonnet", tools: ["Read", "Grep"]}
 *   agent mine = cli {cmd: "my-agent", args: ["--quiet"]}
 * Agents can be declared only at the top of the file (before any other statement); the first one declared becomes the default agent.
 * Option values are written as literals (strings, true/false, lists of strings).
 *   common: cmd, args, model, system, dir      claude only: tools, permission */
static bool agents_open;            /* whether agent declarations are still accepted */

/* A name after 'agent' means a declaration (peeks past P.cur when it is agent).
 * Otherwise it is handed on as an expression, producing the error that says to call with ask */
static bool agent_is_decl(void) {
    const char *p = L.cur;
    while (*p == ' ' || *p == '\t') p++;
    return is_alpha(*p);
}

static void agent_option(Agent *a) {
    Token key = P.prev;
    const char *ks = key.start;
    int kn = key.len;
    if (key.type == T_STRING) { ks++; kn -= 2; }
#define KEY(w) (kn == (int)strlen(w) && memcmp(ks, w, kn) == 0)
    consume(T_COLON, "expected ':' after the option name");
    if (KEY("tools") || KEY("args")) {
        bool tools = KEY("tools");
        Buf b = {0};
        consume(T_LBRACKET, "this option's value must be a list of strings, like [\"a\", \"b\"]");
        while (!check(T_RBRACKET) && !check(T_EOF)) {
            consume(T_STRING, "the list can only contain strings");
            no_interp();
            if (P.panic) break;
            char *t = unescape(P.prev, NULL);
            if (tools) {
                if (b.len) buf_add(&b, ",", 1);
                buf_str(&b, t);
                free(t);
            } else {
                a->args = xrealloc(a->args, (a->nargs + 1) * sizeof(char *));
                a->args[a->nargs++] = t;
            }
            if (!match(T_COMMA)) break;
        }
        consume(T_RBRACKET, "expected ']' at the end of the list");
        if (tools) { free(a->tools); a->tools = b.p; }
        return;
    }
    char **slot = KEY("model") ? &a->model : KEY("system") ? &a->system : KEY("cmd") ? &a->cmd :
                  KEY("dir") ? &a->dir : KEY("permission") ? &a->permission : NULL;
#undef KEY
    if (!slot) {
        error_at(&key, "unknown agent option (cmd, args, model, system, dir / claude only: tools, permission)");
        return;
    }
    consume(T_STRING, "this option's value must be a string");
    if (P.panic) return;
    no_interp();
    free(*slot);
    *slot = unescape(P.prev, NULL);
}

static void agent_decl(void) {
    if (!agents_open) error("agent declarations must come at the top of the file, before any other statement");
    consume_name("expected an agent name");
    Token name = P.prev, kind = P.prev;
    if (match(T_EQ)) {
        consume(T_IDENT, "expected an agent kind after '=' (" AGENT_KIND_NAMES ")");
        kind = P.prev;
    }
    Agent a = {0};
    for (int i = 0; i < NAGENT_KINDS; i++)
        if ((int)strlen(agent_kinds[i].name) == kind.len && memcmp(agent_kinds[i].name, kind.start, kind.len) == 0)
            a.kind = &agent_kinds[i];
    if (!a.kind) {
        error_at(&kind, "unknown agent kind (" AGENT_KIND_NAMES "); to give it a different name, write 'agent name = kind'");
        return;
    }
    for (int i = 0; i < nagents; i++)
        if ((int)strlen(agents[i].name) == name.len && memcmp(agents[i].name, name.start, name.len) == 0)
            error_at(&name, "an agent with this name is already declared");

    if (check(T_LBRACE) && P.cur.line == P.prev.line) {      /* options */
        advance();
        while (!check(T_RBRACE) && !check(T_EOF)) {
            if (check(T_STRING)) { error_cur("option names are written without quotes (e.g. {model: \"...\"})"); break; }
            if (!match(T_IDENT)) { error_cur("expected an option name"); break; }
            agent_option(&a);
            if (P.panic || !match(T_COMMA)) break;
        }
        consume(T_RBRACE, "expected '}' at the end of the agent options");
    }

    if (!a.kind->claude && (a.permission || a.tools))
        error_at(&name, "the tools and permission options can only be used with a claude agent");
    if (!a.kind->cmd && !a.cmd)
        error_at(&name, "a cli agent needs a program to run; set it with {cmd: \"program\"}");
    if (!a.kind->model_flag && a.model)
        error_at(&name, "a cli agent cannot use the model option; pass the model through args (e.g. args: [\"--model\", \"...\"])");
    if (nagents == AGENTS_MAX) { error_at(&name, "too many agents declared"); return; }
    a.name = xstrndup(name.start, name.len);
    agents[nagents++] = a;
}

static void fn_decl(void) {
    if (C->enclosing || C->depth > 0) error("functions can only be declared at the top level of the file");
    consume_name("expected a function name");
    Token name = P.prev;
    int g = global_slot(name.start, name.len);

    Compiler c;
    compiler_init(&c, name.start, name.len);
    begin_scope();
    consume(T_LPAREN, "expected '(' after the function name");
    if (!check(T_RPAREN)) {
        do {
            if (++C->fn->arity > 255) error_cur("too many parameters");
            consume_name("expected a parameter name");
            Token pn = P.prev;
            Value pt = UNDEF_V;
            if (match(T_COLON)) pt = parse_type();
            add_local_typed(pn, pt);
        } while (match(T_COMMA));
    }
    consume(T_RPAREN, "expected ')' after the parameters");
    if (match(T_ARROW)) C->ret_type = parse_type();

    /* annotated parameters are checked on entry to the function */
    for (int i = 1; i <= C->fn->arity && i < C->nlocals; i++) {
        Local *l = &C->locals[i];
        if (l->type.t == V_UNDEF) continue;
        char w[200];
        snprintf(w, sizeof w, "function '%.*s' parameter '%.*s'", name.len, name.start, l->name.len, l->name.start);
        emit_check_local(i, l->type, w);
    }

    consume(T_LBRACE, "a function body must start with '{'");
    block();
    Fn *f = compiler_end();

    emit_const(FN_V(f));
    op16(OP_DEF_GLOBAL, g);
}

static void synchronize(void) {
    P.panic = false;
    while (!check(T_EOF)) {
        switch (P.cur.type) {
        case T_FN: case T_LET: case T_IF: case T_WHILE: case T_FOR: case T_AGENT: case T_ASK: case T_FREE:
        case T_RETURN: case T_PRINT: case T_BREAK: case T_CONTINUE:
            return;
        default:
            advance();
        }
    }
}

static void declaration_inner(void);
static void declaration(void) {
    if (!nest_enter()) {                        /* skip the rest, so that the caller's loop ends */
        while (!check(T_EOF)) advance();
        return;
    }
    declaration_inner();
    nest_leave();
}
static void declaration_inner(void) {
    if (check(T_AGENT) && agent_is_decl()) {
        advance();
        agent_decl();
        if (P.panic) synchronize();
        return;
    }
    agents_open = false;
    if (match(T_FN))       fn_decl();
    else if (match(T_LET)) let_decl();
    else                   statement();
    if (P.panic) synchronize();
}

static Fn *compile(const char *src) {
    lex_init(src);
    C = NULL;
    Compiler c;
    compiler_init(&c, "<script>", (int)strlen("<script>"));
    P.had_error = P.panic = false;
    agents_open = true;
    advance();
    while (!match(T_EOF)) declaration();
    Fn *f = compiler_end();
    return P.had_error ? NULL : f;
}

/* ---------- Disassembler (-d option) ---------- */
static void disassemble(Fn *f) {
    Chunk *c = &f->chunk;
    printf("== %s ==\n", f->name);
    for (int i = 0; i < c->count;) {
        uint8_t o = c->code[i];
        const uint8_t *a = &c->code[i + 1];
        printf("%04d  line %-4d %-17s", i, c->lines[i], op_names[o] + 3);
        switch (op_fmt[o]) {
        case F_NONE:   i += 1; break;
        case F_U8:     printf("%5d", a[0]); i += 2; break;
        case F_COUNT:  printf("%5d", rd16(a)); i += 3; break;
        case F_CONST:  printf("%5d  ", rd16(a)); print_value(c->consts[rd16(a)]); i += 3; break;
        case F_GLOBAL: printf("%5d  %s", rd16(a), gnames[rd16(a)]); i += 3; break;
        case F_FWD:    printf("      → %04d", i + 3 + rd16(a)); i += 3; break;
        case F_BACK:   printf("      → %04d", i + 3 - rd16(a)); i += 3; break;
        case F_U8FWD:  printf("%5d → %04d", a[0], i + 4 + rd16(a + 1)); i += 4; break;
        case F_U8BACK: printf("%5d → %04d", a[0], i + 4 - rd16(a + 1)); i += 4; break;
        case F_KFWD:
            printf("%5d → %04d  ", rd16(a), i + 5 + rd16(a + 2));
            print_value(c->consts[rd16(a)]);
            i += 5;
            break;
        case F_CHECK: case F_CHECKL: {
            int off = op_fmt[o] == F_CHECKL ? 1 : 0;      /* [slot] tag type message */
            if (off) printf("%5d  ", a[0]);
            Buf tb = {0};
            type_to_str(&tb, c->consts[rd16(a + off + 1)]);
            printf("%s", tb.p);
            free(tb.p);
            i += 6 + off;
            break;
        }
        }
        putchar('\n');
    }
    putchar('\n');
    for (int k = 0; k < c->nconsts; k++)
        if (c->consts[k].t == V_FN) disassemble(c->consts[k].as.f);
}

/* ============================================================
 * 6. Virtual machine (VM)
 * ============================================================ */
typedef struct { Fn *fn; uint8_t *ip; Value *slots; } Frame;

static Frame frames[FRAMES_MAX];
static int nframes;
static char nerr_msg[1024];      /* error message left by a built-in function */

static void runtime_error(const char *fmt, ...) {
    Buf b = {0};
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    buf_str(&b, "Runtime error: ");
    buf_str(&b, msg);
    buf_str(&b, "\n");
    /* if the call path is long, show only the innermost 10 and the outermost 3 */
    for (int i = nframes - 1, k = 0; i >= 0; i--, k++) {
        char line[256];
        if (nframes > 13 && k == 10) {
            snprintf(line, sizeof line, "  ... (%d calls omitted)\n", nframes - 13);
            buf_str(&b, line);
        }
        if (nframes > 13 && k >= 10 && i >= 3) continue;
        Frame *f = &frames[i];
        int off = (int)(f->ip - f->fn->chunk.code) - 1;
        if (off < 0) off = 0;
        snprintf(line, sizeof line, "  [line %d] %s\n", f->fn->chunk.lines[off], f->fn->name);
        buf_str(&b, line);
    }
    fflush(stdout);                                 /* so output produced before the error appears first */
    fwrite(b.p, 1, b.len, stderr);
    log_line(NULL, b.p, b.len - 1, true);       /* log_line adds the trailing newline */
    free(b.p);
}

/* Checks a list index. Returns an error message if there is a problem, NULL otherwise. Negatives count from the end. */
static const char *list_index(List *l, Value k, int *out) {
    static char msg[200];
    if (k.t == V_STR) return "list index must be an integer";
    if (k.t != V_NUM || k.as.n != floor(k.as.n)) return "list index must be an integer";
    double d = k.as.n;
    if (d < 0) d += l->count;
    if (d < 0 || d >= l->count) {
        snprintf(msg, sizeof msg, "cannot assign past the end of a list: index %.0f (length %d); to append, use xs.push(value)", k.as.n, l->count);
        return msg;
    }
    *out = (int)d;
    return NULL;
}

static int utf8_len(uint8_t c) {
    return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
}

/* Substring search (-1 if not found) */
static int str_find(const Str *s, const char *needle, int n, int from) {
    if (n == 0) return from;
    for (int i = from; i + n <= s->len; i++)
        if (memcmp(s->chars + i, needle, n) == 0) return i;
    return -1;
}

static void type_error(Value what, Value type, Value got) {
    Buf tb = {0}, vb = {0};
    type_to_str(&tb, type);
    buf_value(&vb, got, true, 0);
    runtime_error("Type error: %s must be %s. Got: %.80s (%s)",
                  what.as.s->chars, tb.p, vb.p ? vb.p : "", value_type_name(got));
    free(tb.p);
    free(vb.p);
}

/* async ask support (defined with the built-in functions below) */
static int tasks_alive, nrunning;
static bool tasks_dirty;
static int force_operands(uint8_t op, const uint8_t *ip, Value *sp, Value *slots);

static bool run(Fn *script) {
    Value *sp = stack;
    Value *G = gvals;
    *sp++ = FN_V(script);
    nframes = 1;
    Frame *fr = &frames[0];
    fr->fn = script;
    fr->ip = script->chunk.code;
    fr->slots = stack;

    uint8_t *ip = fr->ip;
    Value *slots = fr->slots;
    Value *K = script->chunk.consts;

#define READ8()  (*ip++)
#define READ16() (ip += 2, (uint16_t)((ip[-2] << 8) | ip[-1]))
#define PUSH(v)  (*sp++ = (v))
#define POP()    (*--sp)
#define TOP(n)   (sp[-1 - (n)])
#define SYNC()   (vm_sp = sp)            /* before creating an object, set the stack top the GC will see */
#define LOAD()   (ip = fr->ip, slots = fr->slots, K = fr->fn->chunk.consts)
#define ERR(...) do { fr->ip = ip; runtime_error(__VA_ARGS__); return false; } while (0)
#define NEED_NUMS(msg) if (TOP(0).t != V_NUM || TOP(1).t != V_NUM) ERR(msg)
#define ARITH(op) do { NEED_NUMS("arithmetic requires numbers"); \
                       sp[-2].as.n = sp[-2].as.n op sp[-1].as.n; sp--; } while (0)
#define CMP(op)   do { NEED_NUMS("comparison requires numbers"); \
                       sp[-2] = BOOL_V(sp[-2].as.n op sp[-1].as.n); sp--; } while (0)
#define ARITH_K(op) do { double k = K[READ16()].as.n; \
                         if (TOP(0).t != V_NUM) ERR("arithmetic requires numbers"); \
                         sp[-1].as.n = sp[-1].as.n op k; } while (0)
#define CMP_K(op)   do { double k = K[READ16()].as.n; \
                         if (TOP(0).t != V_NUM) ERR("comparison requires numbers"); \
                         sp[-1] = BOOL_V(sp[-1].as.n op k); } while (0)
#define JCMP(op)    do { uint16_t d = READ16(); NEED_NUMS("comparison requires numbers"); \
                         bool r = sp[-2].as.n op sp[-1].as.n; sp -= 2; if (!r) ip += d; } while (0)
#define JCMP_K(op)  do { double k = K[READ16()].as.n; uint16_t d = READ16(); \
                         if (TOP(0).t != V_NUM) ERR("comparison requires numbers"); \
                         bool r = sp[-1].as.n op k; sp--; if (!r) ip += d; } while (0)

#ifdef MYNAH_COMPUTED_GOTO
    /* computed goto: each instruction jumps straight through the dispatch table (good for CPU branch prediction) */
#define X(o, f) &&L_##o,
    static void *dispatch[] = { OPCODES(X) };
#undef X
#define X(o, f) &&L_PENDING,
    static void *dispatch_pending[] = { OPCODES(X) };   /* used while async asks exist: every instruction goes to L_PENDING first */
#undef X
    void **disp = dispatch;
#define CASE(o) L_##o:
#define NEXT()  goto *disp[*ip++]
#define TASKS_STARTED() do { if (tasks_alive) disp = dispatch_pending; } while (0)
    NEXT();
    L_PENDING: {
        uint8_t o = ip[-1];
        if (tasks_alive) {
            fr->ip = ip;
            SYNC();
            /* once every agent has finished and its result has been taken, free the tasks to get back to full speed */
            if (tasks_dirty && nrunning == 0 && !gc_manual) { tasks_dirty = false; collect(); }
        }
        if (tasks_alive == 0) { disp = dispatch; goto *dispatch[o]; }
        int r = force_operands(o, ip, sp, slots);
        if (r == 0) ERR("%s", nerr_msg);
        if (r == 2) { ip += o == OP_CHECK ? 5 : 6; NEXT(); }
        goto *dispatch[o];
    }
#else
#define CASE(o) case o:
#define NEXT()  break
#define TASKS_STARTED() ((void)0)
    for (;;) {
        if (tasks_alive) {
            uint8_t o = *ip;
            fr->ip = ip + 1;
            SYNC();
            if (tasks_dirty && nrunning == 0 && !gc_manual) { tasks_dirty = false; collect(); }
            if (tasks_alive) {
                int r = force_operands(o, ip + 1, sp, slots);
                if (r == 0) { ip++; ERR("%s", nerr_msg); }
                if (r == 2) { ip += o == OP_CHECK ? 6 : 7; continue; }
            }
        }
        switch (*ip++) {
#endif

    CASE(OP_CONST)     PUSH(K[READ16()]); NEXT();
    CASE(OP_NIL)       PUSH(NIL_V); NEXT();
    CASE(OP_TRUE)      PUSH(BOOL_V(true)); NEXT();
    CASE(OP_FALSE)     PUSH(BOOL_V(false)); NEXT();
    CASE(OP_POP)       sp--; NEXT();
    CASE(OP_POPN)      sp -= READ8(); NEXT();
    CASE(OP_DUP2)      sp[0] = sp[-2]; sp[1] = sp[-1]; sp += 2; NEXT();
    CASE(OP_GET_LOCAL) PUSH(slots[READ8()]); NEXT();
    CASE(OP_SET_LOCAL) slots[READ8()] = TOP(0); NEXT();
    CASE(OP_SET_LOCAL_POP) slots[READ8()] = POP(); NEXT();

    CASE(OP_GET_GLOBAL) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) {
            if (!gfreed[g] && find_method(gnames[g], (int)strlen(gnames[g])) >= 0)
                ERR("'%s' is a method; call it as target.%s(...)", gnames[g], gnames[g]);
            ERR(gfreed[g] ? "variable '%s' was released with free" : "undefined variable '%s'", gnames[g]);
        }
        PUSH(G[g]);
        NEXT();
    }
    CASE(OP_SET_GLOBAL) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) ERR(gfreed[g] ? "variable '%s' was released with free (declare it again with let to reuse it)"
                                             : "undefined variable '%s' (declare it with let first)", gnames[g]);
        G[g] = TOP(0);
        NEXT();
    }
    CASE(OP_SET_GLOBAL_POP) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) ERR(gfreed[g] ? "variable '%s' was released with free (declare it again with let to reuse it)"
                                             : "undefined variable '%s' (declare it with let first)", gnames[g]);
        G[g] = POP();
        NEXT();
    }
    CASE(OP_DEF_GLOBAL) { uint16_t g = READ16(); G[g] = POP(); gfreed[g] = 0; NEXT(); }
    CASE(OP_FREE_GLOBAL) {
        uint16_t g = READ16();
        if (G[g].t == V_UNDEF) ERR(gfreed[g] ? "variable '%s' was already released with free" : "undefined variable '%s'", gnames[g]);
        if (G[g].t == V_FN || G[g].t == V_NATIVE) ERR("function '%s' cannot be freed", gnames[g]);
        G[g] = UNDEF_V;
        gfreed[g] = 1;
        NEXT();
    }

    CASE(OP_ADD) {
        Value a = TOP(1), b = TOP(0);
        if (a.t == V_NUM && b.t == V_NUM) { sp[-2].as.n += b.as.n; sp--; }
        else if (a.t == V_STR || b.t == V_STR) {
            SYNC();
            Str *r = concat(a, b);
            if (!r) ERR("the string would be longer than 1 GB");
            sp--;
            sp[-1] = STR_V(r);
        }
        else if (a.t == V_LIST || b.t == V_LIST) ERR("'+' cannot be used on lists; to append, use xs.push(value) or xs.push(list)");
        else if (a.t == V_MAP || b.t == V_MAP) ERR("'+' cannot be used on maps; to set a value use m[key] = value, to merge maps use m.push(map)");
        else ERR("'+' can only be used between numbers, or with a string");
        NEXT();
    }
    CASE(OP_SUB) ARITH(-); NEXT();
    CASE(OP_MUL) ARITH(*); NEXT();
    CASE(OP_DIV) ARITH(/); NEXT();
    CASE(OP_MOD) {
        NEED_NUMS("arithmetic requires numbers");
        sp[-2].as.n = fmod(sp[-2].as.n, sp[-1].as.n);
        sp--;
        NEXT();
    }
    CASE(OP_NEG) {
        if (TOP(0).t != V_NUM) ERR("'-' requires a number");
        sp[-1].as.n = -sp[-1].as.n;
        NEXT();
    }
    CASE(OP_NOT) sp[-1] = BOOL_V(sp[-1].t == V_NIL || (sp[-1].t == V_BOOL && !sp[-1].as.b)); NEXT();
    CASE(OP_EQ) { bool e = values_equal(TOP(1), TOP(0)); sp--; sp[-1] = BOOL_V(e); NEXT(); }
    CASE(OP_NE) { bool e = values_equal(TOP(1), TOP(0)); sp--; sp[-1] = BOOL_V(!e); NEXT(); }
    CASE(OP_LT) CMP(<);  NEXT();
    CASE(OP_LE) CMP(<=); NEXT();
    CASE(OP_GT) CMP(>);  NEXT();
    CASE(OP_GE) CMP(>=); NEXT();
    CASE(OP_IN) {
        Value x = TOP(1), c = TOP(0);
        bool r = false;
        if (c.t == V_LIST) {
            for (int i = 0; i < c.as.l->count && !r; i++) r = values_equal(c.as.l->items[i], x);
        } else if (c.t == V_MAP) {
            r = valid_key(x) && map_find(c.as.m, x, hash_value(x)) >= 0;
        } else if (c.t == V_STR) {
            if (x.t != V_STR) ERR("only a string can be searched for inside a string");
            r = str_find(c.as.s, x.as.s->chars, x.as.s->len, 0) >= 0;
        } else {
            ERR("the right side of 'in' must be a list, map, or string");
        }
        sp--;
        sp[-1] = BOOL_V(r);
        NEXT();
    }

    /* operations fused with a constant (the compiler emits them only for numeric constants) */
    CASE(OP_ADD_K) {
        Value k = K[READ16()];
        if (TOP(0).t == V_NUM) sp[-1].as.n += k.as.n;
        else if (TOP(0).t == V_STR) {
            SYNC();
            Str *r = concat(TOP(0), k);
            if (!r) ERR("the string would be longer than 1 GB");
            sp[-1] = STR_V(r);
        }
        else if (TOP(0).t == V_LIST) ERR("'+' cannot be used on lists; to append, use xs.push(value) or xs.push(list)");
        else if (TOP(0).t == V_MAP) ERR("'+' cannot be used on maps; to set a value use m[key] = value, to merge maps use m.push(map)");
        else ERR("'+' can only be used between numbers, or with a string");
        NEXT();
    }
    CASE(OP_SUB_K) ARITH_K(-); NEXT();
    CASE(OP_MUL_K) ARITH_K(*); NEXT();
    CASE(OP_DIV_K) ARITH_K(/); NEXT();
    CASE(OP_MOD_K) {
        double k = K[READ16()].as.n;
        if (TOP(0).t != V_NUM) ERR("arithmetic requires numbers");
        sp[-1].as.n = fmod(sp[-1].as.n, k);
        NEXT();
    }
    CASE(OP_LT_K) CMP_K(<);  NEXT();
    CASE(OP_LE_K) CMP_K(<=); NEXT();
    CASE(OP_GT_K) CMP_K(>);  NEXT();
    CASE(OP_GE_K) CMP_K(>=); NEXT();

    CASE(OP_JUMP)          { uint16_t d = READ16(); ip += d; NEXT(); }
    CASE(OP_JUMP_IF_FALSE) {
        uint16_t d = READ16();
        Value v = POP();
        if (v.t == V_NIL || (v.t == V_BOOL && !v.as.b)) ip += d;
        NEXT();
    }
    CASE(OP_AND) {
        uint16_t d = READ16();
        if (TOP(0).t == V_NIL || (TOP(0).t == V_BOOL && !TOP(0).as.b)) ip += d; else sp--;
        NEXT();
    }
    CASE(OP_OR) {
        uint16_t d = READ16();
        if (TOP(0).t == V_NIL || (TOP(0).t == V_BOOL && !TOP(0).as.b)) sp--; else ip += d;
        NEXT();
    }
    CASE(OP_LOOP) { uint16_t d = READ16(); ip -= d; NEXT(); }

    /* instructions that fuse a comparison and a jump */
    CASE(OP_JLT) JCMP(<);  NEXT();
    CASE(OP_JLE) JCMP(<=); NEXT();
    CASE(OP_JGT) JCMP(>);  NEXT();
    CASE(OP_JGE) JCMP(>=); NEXT();
    CASE(OP_JLT_K) JCMP_K(<);  NEXT();
    CASE(OP_JLE_K) JCMP_K(<=); NEXT();
    CASE(OP_JGT_K) JCMP_K(>);  NEXT();
    CASE(OP_JGE_K) JCMP_K(>=); NEXT();

    CASE(OP_FOR_PREP) {
        uint8_t s = READ8();
        uint16_t d = READ16();
        Value *v = &slots[s];
        if (v[0].t != V_NUM || v[1].t != V_NUM) ERR("a for range requires numbers");
        if (!(v[0].as.n < v[1].as.n)) ip += d;
        NEXT();
    }
    CASE(OP_FOR_STEP) {
        uint8_t s = READ8();
        uint16_t d = READ16();
        Value *v = &slots[s];
        if (v[0].t != V_NUM) ERR("a non-number value was assigned to the loop variable");
        v[0].as.n += 1;
        if (v[0].as.n < v[1].as.n) ip -= d;
        NEXT();
    }
    /* for x in collection: slots [collection] [position] [loop variable] */
    CASE(OP_ITER) {
        uint8_t s = READ8();
        uint16_t d = READ16();
        Value *v = &slots[s];
        int i = (int)v[1].as.n;
        switch (v[0].t) {
        case V_LIST:
            if (i < v[0].as.l->count) { v[2] = v[0].as.l->items[i]; v[1].as.n = i + 1; }
            else ip += d;
            break;
        case V_MAP: {
            Map *m = v[0].as.m;
            while (i < m->count && m->entries[i].key.t == V_UNDEF) i++;
            if (i < m->count) { v[2] = m->entries[i].key; v[1].as.n = i + 1; }
            else ip += d;
            break;
        }
        case V_STR: {
            Str *str = v[0].as.s;
            if (i < str->len) {
                int n = utf8_len((uint8_t)str->chars[i]);
                if (i + n > str->len) n = str->len - i;
                SYNC();
                Str *ch = str_new(str->chars + i, n);
                v[2] = STR_V(ch);
                v[1].as.n = i + n;
            } else {
                ip += d;
            }
            break;
        }
        default:
            ERR("for ... in only accepts a list, map, string, or range (a..b)");
        }
        NEXT();
    }

    CASE(OP_LIST) {
        int n = READ16();
        SYNC();
        List *l = list_new();
        list_reserve(l, n);
        if (n > 0) memcpy(l->items, sp - n, sizeof(Value) * n);
        l->count = n;
        sp -= n;
        PUSH(LIST_V(l));
        NEXT();
    }
    CASE(OP_MAP) {
        int n = READ16();
        SYNC();
        Map *m = map_new();
        Value *base = sp - 2 * n;
        for (int i = 0; i < n; i++) {
            if (!valid_key(base[2 * i])) ERR("map keys can only be strings, numbers, or booleans");
            if (reserved_key_value(base[2 * i])) ERR(RESERVED_KEY_MSG, base[2 * i].as.s->chars);
            map_set(m, base[2 * i], base[2 * i + 1]);
        }
        sp = base;
        PUSH(MAP_V(m));
        NEXT();
    }
    CASE(OP_INDEX_GET) {
        Value o = TOP(1), k = TOP(0), r = NIL_V;
        if (o.t == V_LIST) {
            int i;
            if (k.t == V_NUM && k.as.n == floor(k.as.n) &&
                (k.as.n >= o.as.l->count || k.as.n < -(double)o.as.l->count)) {
                /* a missing position is nil (like a missing map key). Writing is still an error */
            } else {
                const char *e = list_index(o.as.l, k, &i);
                if (e) ERR("%s", e);
                r = o.as.l->items[i];
            }
        } else if (o.t == V_MAP) {
            if (!valid_key(k)) ERR("map keys can only be strings, numbers, or booleans");
            map_get(o.as.m, k, &r);                 /* a missing key is nil */
        } else if (o.t == V_STR) {
            ERR("strings cannot be indexed (use for ch in text)");
        } else {
            ERR("this value cannot be indexed");
        }
        sp--;
        sp[-1] = r;
        NEXT();
    }
    CASE(OP_INDEX_SET) {
        Value o = TOP(2), k = TOP(1), v = TOP(0);
        if (o.t == V_LIST) {
            int i;
            const char *e = list_index(o.as.l, k, &i);
            if (e) ERR("%s", e);
            o.as.l->items[i] = v;
        } else if (o.t == V_MAP) {
            if (!valid_key(k)) ERR("map keys can only be strings, numbers, or booleans");
            if (reserved_key_value(k)) ERR(RESERVED_KEY_MSG, k.as.s->chars);
            map_set(o.as.m, k, v);
        } else {
            ERR("this value does not support index assignment");
        }
        sp -= 2;
        sp[-1] = v;
        NEXT();
    }

    CASE(OP_CALL) {
        int argc = READ8();
        Value callee = sp[-1 - argc];
        if (callee.t == V_FN) {
            Fn *f = callee.as.f;
            if (argc != f->arity)
                ERR("%s(): expected %d argument(s) but got %d", f->name, f->arity, argc);
            if (nframes == FRAMES_MAX || sp + FRAME_ROOM > stack + STACK_MAX)
                ERR("call depth is too deep (stack overflow)");
            fr->ip = ip;
            fr = &frames[nframes++];
            fr->fn = f;
            fr->ip = f->chunk.code;
            fr->slots = sp - argc - 1;
            LOAD();
        } else if (callee.t == V_NATIVE) {
            Value r = NIL_V;
            SYNC();
            if (!callee.as.nat(argc, sp - argc, &r)) ERR("%s", nerr_msg);
            sp -= argc + 1;
            PUSH(r);
            TASKS_STARTED();
        } else {
            ERR("only functions can be called");
        }
        NEXT();
    }
    /* method call xs.push(v): the stack holds [target] [args...] [built-in function] */
    CASE(OP_INVOKE) {
        int argc = READ8();
        Value callee = POP();
        Value r = NIL_V;
        SYNC();
        if (!callee.as.nat(argc + 1, sp - argc - 1, &r)) ERR("%s", nerr_msg);
        sp -= argc + 1;
        PUSH(r);
        NEXT();
    }
    CASE(OP_RETURN) {
        Value r = POP();
        if (--nframes == 0) return true;
        sp = fr->slots;
        PUSH(r);
        fr = &frames[nframes - 1];
        LOAD();
        NEXT();
    }
    /* type check: [tag] [type constant] [message constant] */
    CASE(OP_CHECK) {
        uint8_t tag = READ8();
        uint16_t k = READ16(), w = READ16();
        if (!fast_type_check(tag, TOP(0), K[k])) { fr->ip = ip; type_error(K[w], K[k], TOP(0)); return false; }
        NEXT();
    }
    CASE(OP_CHECK_LOCAL) {
        uint8_t s = READ8(), tag = READ8();
        uint16_t k = READ16(), w = READ16();
        if (!fast_type_check(tag, slots[s], K[k])) { fr->ip = ip; type_error(K[w], K[k], slots[s]); return false; }
        NEXT();
    }
    CASE(OP_PRINT) {
        int n = READ8();
        Buf line = {0};
        for (int i = n; i > 0; i--) {
            buf_value(&line, sp[-i], false, 0);
            if (i > 1) buf_add(&line, " ", 1);
        }
        if (line.len) fwrite(line.p, 1, line.len, stdout);
        putchar('\n');
        log_line(NULL, line.p, line.len, false);
        free(line.p);
        sp -= n;
        PUSH(NIL_V);                            /* print(...) is an expression, so it leaves nil as its result */
        NEXT();
    }

#ifndef MYNAH_COMPUTED_GOTO
        }
    }
#endif
    return true;
}

/* ============================================================
 * 7. Built-in functions
 * ============================================================ */
static bool nerr(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(nerr_msg, sizeof nerr_msg, fmt, ap);
    va_end(ap);
    return false;
}
#define NEED_ARGS(name, n) \
    do { if (argc != (n)) return nerr("%s(): expected %d argument(s) but got %d", name, n, argc); } while (0)

static bool n_clock(int argc, Value *a, Value *out) {
    (void)a;
    NEED_ARGS("clock", 0);
    *out = NUM_V((double)clock() / CLOCKS_PER_SEC);
    return true;
}
static bool n_sqrt(int argc, Value *a, Value *out) {
    NEED_ARGS("sqrt", 1);
    if (a[0].t != V_NUM) return nerr("sqrt(): requires a number");
    *out = NUM_V(sqrt(a[0].as.n));
    return true;
}
static bool n_floor(int argc, Value *a, Value *out) {
    NEED_ARGS("floor", 1);
    if (a[0].t != V_NUM) return nerr("floor(): requires a number");
    *out = NUM_V(floor(a[0].as.n));
    return true;
}
/* time(): the current time as seconds since 1970-01-01 00:00:00 UTC, with fractions.
 * Unlike clock(), it keeps counting while the script waits (sleep, ask) */
static bool n_time(int argc, Value *a, Value *out) {
    (void)a;
    NEED_ARGS("time", 0);
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);               /* 100 ns units since 1601-01-01 */
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    *out = NUM_V((double)(t - 116444736000000000ULL) / 1e7);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    *out = NUM_V((double)ts.tv_sec + ts.tv_nsec / 1e9);
#endif
    return true;
}

/* Strings are counted in characters, not bytes ("éü" → 2) */
static bool n_len(int argc, Value *a, Value *out) {
    NEED_ARGS("len", 1);
    switch (a[0].t) {
    case V_STR: {
        int n = 0;
        for (int i = 0; i < a[0].as.s->len; i++)
            if (((uint8_t)a[0].as.s->chars[i] & 0xC0) != 0x80) n++;
        *out = NUM_V(n);
        return true;
    }
    case V_LIST: *out = NUM_V(a[0].as.l->count); return true;
    case V_MAP:  *out = NUM_V(a[0].as.m->live); return true;
    default:     return nerr("len(): only accepts a string, list, or map");
    }
}
/* ---------- List and map methods ----------
 * Lists and maps are modified only through methods, not operators (+, -). Called only in the form target.name(args).
 * The same name does the same thing on lists and maps.
 *   xs.push(value)      append. If the value is a list, its elements are appended
 *                       (to add a list itself as one element, wrap it once more: xs.push([[1, 2]]))
 *   m.push(map)         merges a map (for equal keys the later map's value wins). A single key:value is stored with m[key] = value
 *   xs.remove(value)    removes every element equal to the value.  xs.remove([value, ...]) removes several values
 *   m.remove(key)       deletes a key:value by key.  m.remove([key, ...]) deletes several
 *                       missing values/keys and values that cannot be keys (nil etc.) are simply skipped
 *   xs.sort()           sorts by value.  m.sort() sorts by key
 *   m.sort_by_value()   sorts by value (same as sort() on a list)
 *   xs.shift()          removes from the front (returns the removed value; nil for an empty list). Lists only
 *   xs.pop()            removes from the back (returns the removed value; nil for an empty list). Lists only
 * All except shift and pop return the modified list/map, so calls can be chained: m.push({"a": 1}).remove("b")
 * Argument counts are checked at compile time. a[0] is the target before the dot */
static bool n_push(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t == V_MAP) {                          /* map.push(map): merge; the later map wins on equal keys */
        if (a[1].t != V_MAP) return nerr("push(): only a map can be added to a map; to add a single key and value, use m[key] = value");
        Map *dst = a[0].as.m, *src = a[1].as.m;
        if (dst != src)
            for (int i = 0; i < src->count; i++)
                if (src->entries[i].key.t != V_UNDEF) map_set(dst, src->entries[i].key, src->entries[i].val);
        *out = a[0];
        return true;
    }
    if (a[0].t != V_LIST) return nerr("push(): can only be used on a list or map");
    List *dst = a[0].as.l;
    if (a[1].t == V_LIST) {                         /* given a list, its elements are appended */
        List *src = a[1].as.l;
        int n = src->count;                         /* take the count first so that even xs.push(xs) terminates */
        list_reserve(dst, dst->count + n);
        for (int i = 0; i < n; i++) list_push(dst, src->items[i]);
    } else {
        list_push(dst, a[1]);
    }
    *out = a[0];
    return true;
}
static bool n_pop(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t != V_LIST) return nerr("pop(): can only be used on a list");
    if (a[0].as.l->count == 0) { *out = NIL_V; return true; }   /* nil for an empty list */
    *out = a[0].as.l->items[--a[0].as.l->count];
    return true;
}
static bool n_shift(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t != V_LIST) return nerr("shift(): can only be used on a list");
    List *l = a[0].as.l;
    if (l->count == 0) { *out = NIL_V; return true; }           /* nil for an empty list */
    *out = l->items[0];
    memmove(&l->items[0], &l->items[1], sizeof(Value) * (l->count - 1));
    l->count--;
    return true;
}
static bool n_remove(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t == V_LIST) {                         /* list: remove every element equal to the value */
        List *l = a[0].as.l;
        int j = 0;
        if (a[1].t == V_LIST && a[1].as.l == l) { l->count = 0; *out = a[0]; return true; }
        for (int i = 0; i < l->count; i++) {
            bool hit = false;
            if (a[1].t == V_LIST) {                 /* given a list, remove all the values in it */
                List *vs = a[1].as.l;
                for (int k = 0; k < vs->count && !hit; k++) hit = values_equal(l->items[i], vs->items[k]);
            } else {
                hit = values_equal(l->items[i], a[1]);
            }
            if (!hit) l->items[j++] = l->items[i];
        }
        l->count = j;
        *out = a[0];
        return true;
    }
    if (a[0].t != V_MAP) return nerr("remove(): can only be used on a list or map");
    if (a[1].t == V_LIST) {
        List *ks = a[1].as.l;
        for (int i = 0; i < ks->count; i++)             /* non-key values are skipped like missing keys */
            if (valid_key(ks->items[i])) map_remove(a[0].as.m, ks->items[i]);
    } else if (valid_key(a[1])) {                       /* non-key values like nil are skipped too */
        map_remove(a[0].as.m, a[1]);
    }
    *out = a[0];
    return true;
}

/* Sort order: booleans (false, true) < numbers (ascending) < strings (character order) < other values.
 * Other values (nil, lists, maps, functions) gather at the very end in their original order */
static int sort_rank(Value v) { return v.t == V_BOOL ? 0 : v.t == V_NUM ? 1 : v.t == V_STR ? 2 : 3; }
static int sort_cmp(Value x, Value y) {
    int rx = sort_rank(x), ry = sort_rank(y);
    if (rx != ry) return rx < ry ? -1 : 1;
    if (x.t == V_BOOL) return (int)x.as.b - (int)y.as.b;
    if (x.t == V_NUM) return x.as.n < y.as.n ? -1 : x.as.n > y.as.n ? 1 : 0;
    if (x.t != V_STR) return 0;                     /* nil, lists, maps, functions: not ordered among themselves */
    int n = x.as.s->len < y.as.s->len ? x.as.s->len : y.as.s->len;
    int c = memcmp(x.as.s->chars, y.as.s->chars, n);
    return c ? c : x.as.s->len - y.as.s->len;
}
/* Merge sort: equal values keep their original order */
static void sort_entries(Entry *es, Entry *tmp, int n, bool by_val) {
    if (n < 2) return;
    int h = n / 2;
    sort_entries(es, tmp, h, by_val);
    sort_entries(es + h, tmp, n - h, by_val);
    int i = 0, j = h, k = 0;
    while (i < h && j < n) {
        int c = by_val ? sort_cmp(es[i].val, es[j].val) : sort_cmp(es[i].key, es[j].key);
        tmp[k++] = c <= 0 ? es[i++] : es[j++];
    }
    while (i < h) tmp[k++] = es[i++];
    while (j < n) tmp[k++] = es[j++];
    memcpy(es, tmp, sizeof(Entry) * n);
}
/* Sorts a list or map in place and returns it */
static bool sort_map(const char *fname, Value v, bool by_val, Value *out) {
    *out = v;
    if (v.t == V_LIST) {                            /* lists are always sorted by value */
        List *l = v.as.l;
        if (l->count < 2) return true;
        Entry *es = malloc(sizeof(Entry) * l->count * 2);
        if (!es) return nerr("%s(): out of memory", fname);
        for (int i = 0; i < l->count; i++) es[i] = (Entry){l->items[i], NIL_V};
        sort_entries(es, es + l->count, l->count, false);
        for (int i = 0; i < l->count; i++) l->items[i] = es[i].key;
        free(es);
        return true;
    }
    if (v.t != V_MAP) return nerr("%s(): can only be used on a list or map", fname);
    Map *m = v.as.m;
    if (m->live < 2) return true;
    Entry *es = malloc(sizeof(Entry) * m->live * 2);
    if (!es) return nerr("%s(): out of memory", fname);
    int n = 0;
    for (int i = 0; i < m->count; i++)
        if (m->entries[i].key.t != V_UNDEF) es[n++] = m->entries[i];
    sort_entries(es, es + n, n, by_val);
    memcpy(m->entries, es, sizeof(Entry) * n);      /* refill from the front with no deleted slots, and */
    m->count = n;
    free(es);
    map_rebuild(m);                                 /* the slot numbers changed, so rebuild index */
    return true;
}
static bool n_sort(int argc, Value *a, Value *out) { (void)argc; return sort_map("sort", a[0], false, out); }
static bool n_sort_by_value(int argc, Value *a, Value *out) { (void)argc; return sort_map("sort_by_value", a[0], true, out); }

static bool n_type(int argc, Value *a, Value *out) {
    NEED_ARGS("type", 1);
    const char *n = value_type_name(a[0]);
    *out = STR_V(str_new(n, (int)strlen(n)));
    return true;
}
/* ---------- Type conversion functions ----------
 * Calling a type name like a function converts a value to that type. An error if the kind of value cannot be converted.
 *   string(value)           value to text           string(29) → "29"
 *   string(list, sep)       elements joined by sep  string(["a", "b"], ", ") → "a, b"
 *   number(value)           to a number. nil for a string that cannot be read as a number
 *   int(value)              to an integer (the fraction is dropped). nil for a string that cannot be read
 *   bool(value)             false for nil and false, true for everything else
 *   list(value)             a list is copied, a string gives its characters, a map gives its keys
 *   map(value)              a map is copied, a list of [[key, value], ...] becomes a map */
static bool n_string(int argc, Value *a, Value *out) {
    if (argc != 1 && argc != 2) return nerr("string(): must be called as string(value) or string(list, separator)");
    Buf b = {0};
    if (argc == 2) {
        if (a[0].t != V_LIST || a[1].t != V_STR) return nerr("string(): with two arguments, it must be called as string(list, separator)");
        for (int i = 0; i < a[0].as.l->count; i++) {
            if (i) buf_add(&b, a[1].as.s->chars, a[1].as.s->len);
            buf_value(&b, a[0].as.l->items[i], false, 0);
        }
    } else {
        if (a[0].t == V_STR) { *out = a[0]; return true; }
        buf_value(&b, a[0], false, 0);
    }
    *out = STR_V(str_new(b.p ? b.p : "", b.len));
    free(b.p);
    return true;
}

/* Shared part of number() and int(). Returns false (error) for a kind that cannot be converted; *out = nil for an unreadable string */
static bool to_number(const char *fname, Value v, Value *out) {
    *out = NIL_V;
    switch (v.t) {
    case V_NUM:  *out = v; return true;
    case V_BOOL: *out = NUM_V(v.as.b ? 1 : 0); return true;
    case V_NIL:  return true;
    case V_STR: {
        const char *s = v.as.s->chars;
        char *end;
        while (isspace((unsigned char)*s)) s++;
        const char *d0 = (*s == '-' || *s == '+') ? s + 1 : s;
        if (!(isdigit((unsigned char)*d0) || (*d0 == '.' && isdigit((unsigned char)d0[1]))))
            return true;                        /* things like inf and nan are not treated as numbers */
        if (d0[0] == '0' && (d0[1] == 'x' || d0[1] == 'X')) return true;
        double d = strtod(s, &end);
        while (isspace((unsigned char)*end)) end++;
        if (*end == '\0' && d - d == 0) *out = NUM_V(d);
        return true;
    }
    default:
        return nerr("%s(): cannot convert a %s value to a number", fname, value_type_name(v));
    }
}
static bool n_number(int argc, Value *a, Value *out) {
    NEED_ARGS("number", 1);
    return to_number("number", a[0], out);
}
static bool n_int(int argc, Value *a, Value *out) {
    NEED_ARGS("int", 1);
    if (!to_number("int", a[0], out)) return false;
    if (out->t == V_NUM) out->as.n = trunc(out->as.n);
    return true;
}
static bool n_bool(int argc, Value *a, Value *out) {
    NEED_ARGS("bool", 1);
    *out = BOOL_V(!(a[0].t == V_NIL || (a[0].t == V_BOOL && !a[0].as.b)));
    return true;
}
static bool n_list(int argc, Value *a, Value *out) {
    NEED_ARGS("list", 1);
    if (a[0].t != V_LIST && a[0].t != V_MAP && a[0].t != V_STR)
        return nerr("list(): cannot convert a %s value to a list (only a list, string, or map)", value_type_name(a[0]));
    List *l = list_new();                       /* a[0] is on the stack, so it is safe from the GC */
    if (a[0].t == V_LIST) {
        List *src = a[0].as.l;
        list_reserve(l, src->count);
        for (int i = 0; i < src->count; i++) list_push(l, src->items[i]);
    } else if (a[0].t == V_MAP) {
        Map *m = a[0].as.m;
        list_reserve(l, m->live);
        for (int i = 0; i < m->count; i++)
            if (m->entries[i].key.t != V_UNDEF) list_push(l, m->entries[i].key);
    } else {
        Str *s = a[0].as.s;
        tmp_push(LIST_V(l));                    /* protect the list while character strings are created */
        for (int i = 0; i < s->len;) {
            int n = utf8_len((uint8_t)s->chars[i]);
            if (i + n > s->len) n = s->len - i;
            Str *piece = str_new(s->chars + i, n);
            list_push(l, STR_V(piece));
            i += n;
        }
        tmp_pop();
    }
    *out = LIST_V(l);
    return true;
}
static bool n_map(int argc, Value *a, Value *out) {
    NEED_ARGS("map", 1);
    if (a[0].t != V_MAP && a[0].t != V_LIST)
        return nerr("map(): cannot convert a %s value to a map (only a map or a [[key, value], ...] list)", value_type_name(a[0]));
    Map *m = map_new();
    if (a[0].t == V_MAP) {
        Map *src = a[0].as.m;
        for (int i = 0; i < src->count; i++)
            if (src->entries[i].key.t != V_UNDEF) map_set(m, src->entries[i].key, src->entries[i].val);
    } else {
        List *src = a[0].as.l;
        for (int i = 0; i < src->count; i++) {
            Value pair = src->items[i];
            if (pair.t != V_LIST || pair.as.l->count != 2)
                return nerr("map(): list elements must be [key, value] pairs (the element at position %d is not)", i);
            Value k = pair.as.l->items[0];
            if (!valid_key(k)) return nerr("map(): map keys can only be strings, numbers, or booleans");
            if (reserved_key_value(k)) return nerr("map(): " RESERVED_KEY_MSG, k.as.s->chars);
            map_set(m, k, pair.as.l->items[1]);
        }
    }
    *out = MAP_V(m);
    return true;
}

/* split(string, separator). If the separator is "", splits into single characters */

static bool n_split(int argc, Value *a, Value *out) {
    NEED_ARGS("split", 2);
    if (a[0].t != V_STR || a[1].t != V_STR) return nerr("split(): must be called as split(text, separator)");
    Str *s = a[0].as.s, *sep = a[1].as.s;
    List *l = list_new();
    tmp_push(LIST_V(l));               /* protect the list from the GC while piece strings are created */
    if (sep->len == 0) {
        for (int i = 0; i < s->len;) {
            int n = utf8_len((uint8_t)s->chars[i]);
            if (i + n > s->len) n = s->len - i;
            Str *piece = str_new(s->chars + i, n);
            list_push(l, STR_V(piece));
            i += n;
        }
    } else {
        int from = 0;
        for (;;) {
            int at = str_find(s, sep->chars, sep->len, from);
            int end = at < 0 ? s->len : at;
            Str *piece = str_new(s->chars + from, end - from);
            list_push(l, STR_V(piece));
            if (at < 0) break;
            from = at + sep->len;
        }
    }
    tmp_pop();
    *out = LIST_V(l);
    return true;
}
/* input() or input(prompt): reads one line, without its line break. nil at end of input:
 * an empty line is "", and a last line without a line break is still returned as a string */
static bool n_input(int argc, Value *a, Value *out) {
    if (argc > 1) return nerr("input(): takes 0 or 1 argument");
    if (argc == 1) { print_value(a[0]); fflush(stdout); }
    Buf b = {0};
    bool got = false;                               /* whether anything was read, a line break included */
    int c;
    while ((c = getchar()) != EOF) {
        got = true;
        if (c == '\n') break;
        if (b.len >= TEXT_MAX - 1) { free(b.p); return nerr("input(): the line is longer than 1 GB"); }
        char ch = (char)c;
        buf_add(&b, &ch, 1);
    }
    if (b.len && b.p[b.len - 1] == '\r') b.len--;
    if (got || argc == 1) {                         /* log: as on screen, the entered text right after the prompt */
        Buf l = {0};
        if (argc == 1) buf_value(&l, a[0], false, 0);
        buf_add(&l, b.p ? b.p : "", b.len);
        log_line(NULL, l.p, l.len, true);
        free(l.p);
    }
    *out = got ? STR_V(str_new(b.p ? b.p : "", b.len)) : NIL_V;
    free(b.p);
    return true;
}

/* args(): returns the arguments given after the script name at launch as a list of strings.
 *   ./mynah script.myn a b 3   →   args() == ["a", "b", "3"] */
static int script_argc;
static char **script_argv;
static bool n_args(int argc, Value *a, Value *out) {
    (void)a;
    NEED_ARGS("args", 0);
    List *l = list_new();
    tmp_push(LIST_V(l));                            /* protect the list while strings are created */
    for (int i = 0; i < script_argc; i++) {
        Str *s = str_new(script_argv[i], (int)strlen(script_argv[i]));
        list_push(l, STR_V(s));
    }
    tmp_pop();
    *out = LIST_V(l);
    return true;
}

/* log(value, ...): records one line "value value ..." in the log file. Not shown on screen */
static bool n_log(int argc, Value *a, Value *out) {
    if (!log_open()) return nerr("log(): cannot open log file '%s'", log_path ? log_path : "");
    Buf b = {0};
    for (int i = 0; i < argc; i++) {
        if (i) buf_add(&b, " ", 1);
        buf_value(&b, a[i], false, 0);
    }
    log_line(NULL, b.p, b.len, true);
    free(b.p);
    *out = NIL_V;
    return true;
}

static void sleep_seconds(double seconds);

/* sleep(seconds): pauses for that long. Fractions work too: sleep(0.5) */
static bool n_sleep(int argc, Value *a, Value *out) {
    NEED_ARGS("sleep", 1);
    if (a[0].t != V_NUM || !(a[0].as.n >= 0) || a[0].as.n > 1e9) return nerr("sleep(): requires a number of seconds, 0 or greater");
    fflush(stdout);                                 /* flush the output so far before pausing */
    sleep_seconds(a[0].as.n);
    *out = NIL_V;
    return true;
}

/* gc(): runs a garbage collection right now and returns the number of bytes freed.
 * The arguments and all live values are on the stack (SYNC before the call), so collecting here is safe. */
static bool n_gc(int argc, Value *a, Value *out) {
    (void)a;
    NEED_ARGS("gc", 0);
    size_t before = bytes_alloc;
    collect();
    *out = NUM_V((double)(before - bytes_alloc));
    return true;
}

static bool n_to_json(int argc, Value *a, Value *out) {
    NEED_ARGS("to_json", 1);
    Buf b = {0};
    const char *e = buf_json(&b, a[0], 0);
    if (e) { free(b.p); return nerr("to_json(): %s", e); }
    *out = STR_V(str_new(b.p, b.len));
    free(b.p);
    return true;
}
static bool n_from_json(int argc, Value *a, Value *out) {
    NEED_ARGS("from_json", 1);
    if (a[0].t != V_STR) return nerr("from_json(): requires a string");
    const char *e;
    if (!json_decode(a[0].as.s->chars, a[0].as.s->len, out, &e)) return nerr("from_json(): %s", e);
    return true;
}

/* ---------- AI agent calls ----------
 * An ask call compiles to a call of n_agent(agent number, type, prompt pieces...).
 * With no type or string, the answer is returned as a string as is; otherwise the type is converted to JSON Schema,
 * passed to the agent, and the returned value is checked against the type once more.
 * Every agent runs as a command-line program. No shell is involved, so any characters in the prompt are safe. */

/* Map lookup by string key without creating an object */
static bool map_get_cstr(Map *m, const char *key, Value *out) {
    int n = (int)strlen(key);
    for (int i = 0; i < m->count; i++) {
        Value k = m->entries[i].key;
        if (k.t == V_STR && k.as.s->len == n && memcmp(k.as.s->chars, key, n) == 0) {
            *out = m->entries[i].val;
            return true;
        }
    }
    return false;
}

typedef struct { char **v; int n, cap; } Args;
static void args_add(Args *a, const char *s) {
    if (a->n + 2 > a->cap) {
        a->cap = a->cap < 16 ? 16 : a->cap * 2;
        a->v = xrealloc(a->v, a->cap * sizeof(char *));
    }
    a->v[a->n++] = (char *)s;
    a->v[a->n] = NULL;
}

/* ---------- platform: processes ----------
 * A started program. Its stdout and stderr go to temp files rather than pipes,
 * so it never blocks on a full pipe while the script is busy with something else.
 *
 *   spawn_start(argv, dir, &p)   start a program without a shell; an error message on failure
 *   proc_wait(pid)               wait for it to end; its exit code
 *   proc_wait_any(pids, n, &c)   wait for any one of several; the index of the one that ended
 *   proc_stop(pid)               stop it; its exit code
 *   spawn_collect(&p, out, err)  read what a finished program wrote (at most AGENT_OUTPUT_MAX bytes of each),
 *                                and close its files; false if its output was longer
 */
typedef struct { ProcId pid; FileH outfd, errfd; } Proc;
#define AGENT_OUTPUT_MAX (64 << 20)             /* 64 MB */

#ifndef _WIN32

static void sleep_seconds(double seconds) {
    struct timespec ts;
    ts.tv_sec = (time_t)seconds;
    ts.tv_nsec = (long)((seconds - (double)ts.tv_sec) * 1e9);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

/* a path with a folder part that does not start at the root: ./x, dir/x */
static bool path_is_relative(const char *path) { return strchr(path, '/') && path[0] != '/'; }
static char *path_absolute(const char *path) { return realpath(path, NULL); }

/* Reads the file to its end, at most limit bytes. Returns false if there was more */
static bool read_all(FileH fd, Buf *b, int limit) {
    char tmp[8192];
    for (;;) {
        ssize_t r = read(fd, tmp, sizeof tmp);
        if (r > 0) {
            if (r > limit - b->len) { buf_add(b, tmp, limit - b->len); return false; }
            buf_add(b, tmp, (int)r);
        }
        else if (r < 0 && errno == EINTR) continue;
        else break;
    }
    return true;
}

static void fd_close(FileH fd) { close(fd); }

static FileH temp_fd(void) {
    char path[] = "/tmp/mynah-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return NO_FILE;
    unlink(path);
    fcntl(fd, F_SETFD, FD_CLOEXEC);             /* other programs started later must not inherit it */
    return fd;
}

static const char *spawn_start(char **argv, const char *dir, Proc *p) {
    FileH outfd = temp_fd(), errfd = temp_fd();
    if (outfd == NO_FILE || errfd == NO_FILE) {
        if (outfd != NO_FILE) close(outfd);
        if (errfd != NO_FILE) close(errfd);
        return "cannot create a temporary file";
    }
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        close(outfd);
        close(errfd);
        return "cannot create a process";
    }
    if (pid == 0) {                             /* child */
        int fd0 = open("/dev/null", O_RDONLY);
        if (fd0 >= 0) dup2(fd0, 0);
        dup2(outfd, 1);
        dup2(errfd, 2);
        if (dir && chdir(dir) != 0) {
            fprintf(stderr, "cannot change to the working directory: %s\n", dir);
            _exit(126);
        }
        execvp(argv[0], argv);
        fprintf(stderr, "cannot run: %s (%s)\n", argv[0], strerror(errno));
        _exit(127);
    }
    p->pid = pid;
    p->outfd = outfd;
    p->errfd = errfd;
    return NULL;
}

static int exit_code(int st) {
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}

static int proc_wait(ProcId pid) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return exit_code(st);
}

static int proc_wait_any(const ProcId *pids, int n, int *code) {
    for (;;) {
        int st = 0;
        pid_t pid = waitpid(-1, &st, 0);
        if (pid < 0) { if (errno == EINTR) continue; return -1; }
        for (int i = 0; i < n; i++)
            if (pids[i] == pid) { *code = exit_code(st); return i; }
    }
}

/* asks it to end, and forces it after two seconds */
static int proc_stop(ProcId pid) {
    int st = 0;
    pid_t r = 0;
    kill(pid, SIGTERM);
    for (int i = 0; i < 100 && (r = waitpid(pid, &st, WNOHANG)) == 0; i++) usleep(20000);
    if (r == 0) {
        kill(pid, SIGKILL);
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
    return exit_code(st);
}

/* Called once when the interpreter starts, with the script's arguments. Nothing to do here */
static void platform_start(int argc, char **argv) { (void)argc; (void)argv; }

static bool spawn_collect(Proc *p, Buf *out, Buf *errb) {
    lseek(p->outfd, 0, SEEK_SET);
    bool whole = read_all(p->outfd, out, AGENT_OUTPUT_MAX);
    close(p->outfd);
    lseek(p->errfd, 0, SEEK_SET);
    read_all(p->errfd, errb, AGENT_OUTPUT_MAX);
    close(p->errfd);
    p->outfd = p->errfd = NO_FILE;
    return whole;
}

#else  /* ---------- Windows ---------- */

static void sleep_seconds(double seconds) {
    while (seconds > 1000000.0) { Sleep(1000000000u); seconds -= 1000000.0; }
    Sleep((DWORD)(seconds * 1000.0 + 0.5));
}

static bool path_is_relative(const char *path) {
    if (!strchr(path, '/') && !strchr(path, '\\')) return false;
    if (path[0] == '/' || path[0] == '\\') return false;
    return !(isalpha((unsigned char)path[0]) && path[1] == ':');
}
static char *path_absolute(const char *path) { return _fullpath(NULL, path, 0); }

/* UTF-8 <-> UTF-16. The results are malloc'ed */
static wchar_t *widen(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = xrealloc(NULL, (size_t)(n > 0 ? n : 1) * sizeof(wchar_t));
    if (n <= 0 || !MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n)) w[0] = 0;
    return w;
}
static char *narrow(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = xrealloc(NULL, (size_t)(n > 0 ? n : 1));
    if (n <= 0 || !WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL)) s[0] = 0;
    return s;
}

/* Reads the file to its end, at most limit bytes. Returns false if there was more */
static bool read_all(FileH fd, Buf *b, int limit) {
    char tmp[8192];
    DWORD r = 0;
    while (ReadFile(fd, tmp, sizeof tmp, &r, NULL) && r > 0) {
        if ((int)r > limit - b->len) { buf_add(b, tmp, limit - b->len); return false; }
        buf_add(b, tmp, (int)r);
    }
    return true;
}

static void fd_close(FileH fd) { CloseHandle(fd); }

/* a temp file that deletes itself when its last handle is closed */
static FileH temp_fd(void) {
    wchar_t dir[MAX_PATH + 1], name[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, dir);
    if (n == 0 || n > MAX_PATH) return NO_FILE;
    if (!GetTempFileNameW(dir, L"myn", 0, name)) return NO_FILE;
    HANDLE h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE) { DeleteFileW(name); return NO_FILE; }
    return h;
}

/* a copy of a handle that a child process inherits */
static HANDLE inheritable(HANDLE h) {
    HANDLE copy = NULL, me = GetCurrentProcess();
    if (!DuplicateHandle(me, h, me, &copy, 0, TRUE, DUPLICATE_SAME_ACCESS)) return NULL;
    return copy;
}

/* One argument, quoted the way a program started with CreateProcess takes its command line apart */
static void win_quote(Buf *b, const char *arg) {
    if (*arg && !strpbrk(arg, " \t\n\v\"")) { buf_str(b, arg); return; }
    buf_add(b, "\"", 1);
    for (const char *c = arg;; c++) {
        int slashes = 0;
        while (*c == '\\') { c++; slashes++; }
        if (!*c) {                              /* backslashes before the closing quote are doubled */
            for (int i = 0; i < slashes * 2; i++) buf_add(b, "\\", 1);
            break;
        }
        if (*c == '"') {
            for (int i = 0; i < slashes * 2 + 1; i++) buf_add(b, "\\", 1);
        } else {
            for (int i = 0; i < slashes; i++) buf_add(b, "\\", 1);
        }
        buf_add(b, c, 1);
    }
    buf_add(b, "\"", 1);
}

/* One argument for a batch file run through cmd.exe: quoted so that cmd.exe does not treat any character
 * in it as a command. A line break cannot be passed this way; returns false for one. */
static bool bat_quote(Buf *b, const char *arg) {
    int slashes = 0;
    if (strpbrk(arg, "\r\n")) return false;
    buf_add(b, "\"", 1);
    for (const char *c = arg; *c; c++) {
        if (*c == '\\') {
            slashes++;
        } else {
            if (*c == '"') {
                for (int i = 0; i < slashes; i++) buf_add(b, "\\", 1);   /* 2n backslashes before a quote */
                buf_add(b, "\"", 1);                                       /* and the quote itself doubled */
            } else if (*c == '%') {
                buf_str(b, "%%cd:~,");          /* an empty expansion, so that %NAME% is not replaced by cmd.exe */
            }
            slashes = 0;
        }
        buf_add(b, c, 1);
    }
    for (int i = 0; i < slashes; i++) buf_add(b, "\\", 1);
    buf_add(b, "\"", 1);
    return true;
}

static bool ends_with_i(const char *s, const char *end) {
    size_t n = strlen(s), m = strlen(end);
    return n >= m && _stricmp(s + n - m, end) == 0;
}

static bool file_exists(const char *path) {
    wchar_t *w = widen(path);
    DWORD attrs = GetFileAttributesW(w);
    free(w);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

/* Finds a program: as given, then with .exe, .com, .cmd, .bat added. A bare name is looked up along PATH
 * only (not in the current folder); a name with a folder part is that file. The result is malloc'ed. */
static char *find_program(const char *name) {
    static const char *exts[] = { "", ".exe", ".com", ".cmd", ".bat" };
    static wchar_t path_var[32767], found[32768];
    const char *base = name;
    bool has_dir = false;
    for (const char *c = name; *c; c++)
        if (*c == '/' || *c == '\\' || *c == ':') { base = c + 1; has_dir = true; }
    if (!*base) return NULL;
    if (!has_dir) {
        DWORD n = GetEnvironmentVariableW(L"PATH", path_var, 32767);
        if (n == 0 || n >= 32767) return NULL;
    }
    char *result = NULL;
    for (int i = strchr(base, '.') ? 0 : 1; i < 5 && !result; i++) {
        Buf file = {0};
        buf_str(&file, name);
        buf_str(&file, exts[i]);
        if (has_dir) {
            if (file_exists(file.p)) result = _fullpath(NULL, file.p, 0);
        } else {
            wchar_t *w = widen(file.p);
            DWORD n = SearchPathW(path_var, w, NULL, 32768, found, NULL);
            if (n > 0 && n < 32768) {
                char *full = narrow(found);
                if (file_exists(full)) result = full; else free(full);
            }
            free(w);
        }
        free(file.p);
    }
    return result;
}

/* Tools installed with npm are started by a small batch file ("shim") whose last line runs
 *     "%_prog%"  "%dp0%\node_modules\...\cli.js" %*
 * Running that through cmd.exe would lose line breaks in a prompt, so the program behind the shim is found
 * and started directly. Returns the target (malloc'ed) or NULL if the file does not look like a shim. */
static char *shim_target(const char *bat) {
    static const char *marks[] = { "\"%dp0%\\", "\"%~dp0\\", "\"%~dp0" };
    char *text = NULL, *target = NULL;
    wchar_t *w = widen(bat);
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    Buf b = {0};
    bool whole = read_all(h, &b, 65536);
    CloseHandle(h);
    if (!b.p || !whole) { free(b.p); return NULL; }
    text = b.p;
    for (int m = 0; m < 3 && !target; m++) {
        size_t mark_len = strlen(marks[m]);
        for (char *at = strstr(text, marks[m]); at; at = strstr(at + 1, marks[m])) {
            char *start = at + mark_len, *end = strchr(start, '"');
            if (!end || end == start || end - start > 1000) continue;
            char rel[1001];
            memcpy(rel, start, (size_t)(end - start));
            rel[end - start] = '\0';
            if (strpbrk(rel, "%\r\n")) continue;
            if (!ends_with_i(rel, ".js") && !ends_with_i(rel, ".mjs") && !ends_with_i(rel, ".cjs") && !ends_with_i(rel, ".exe")) continue;
            if (ends_with_i(rel, "node.exe")) continue;
            Buf path = {0};                     /* the folder of the batch file + the relative path */
            const char *slash = bat, *c;
            for (c = bat; *c; c++) if (*c == '/' || *c == '\\') slash = c + 1;
            buf_add(&path, bat, (int)(slash - bat));
            buf_str(&path, rel);
            if (file_exists(path.p)) { free(target); target = path.p; }   /* the last one in the file wins */
            else free(path.p);
        }
    }
    free(text);
    return target;
}

/* A script that starts with a "#!" line, as on macOS and Linux (#!/usr/bin/env python3), is run with the
 * program that line names. Returns that program (malloc'ed), or NULL if the file has no such line. */
static char *shebang_program(const char *file) {
    char line[256], *name, *end, *found;
    DWORD n = 0;
    wchar_t *w = widen(file);
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!ReadFile(h, line, sizeof line - 1, &n, NULL)) n = 0;
    CloseHandle(h);
    line[n] = '\0';
    if (line[0] != '#' || line[1] != '!') return NULL;
    line[strcspn(line, "\r\n")] = '\0';
    for (name = line + 2;;) {                   /* the first word, or the first after "env" that is not an option */
        name += strspn(name, " \t");
        end = name + strcspn(name, " \t");
        char *base = name;
        for (char *c = name; c < end; c++) if (*c == '/' || *c == '\\') base = c + 1;
        bool last = *end == '\0';
        *end = '\0';
        if (*base == '\0') return NULL;
        if ((strcmp(base, "env") == 0 || base[0] == '-') && !last) { name = end + 1; continue; }
        name = base;
        break;
    }
    found = find_program(name);
    if (!found && strcmp(name, "python3") == 0) found = find_program("python");
    return found;
}

static char spawn_error[600];

static const char *spawn_start(char **argv, const char *dir, Proc *p) {
    const char *error = NULL;
    char *program = find_program(argv[0]), *target = NULL, *node = NULL, *interpreter = NULL;
    Buf line = {0};
    HANDLE out = NO_FILE, err = NO_FILE, in = INVALID_HANDLE_VALUE, child_out = NULL, child_err = NULL, job = NULL;
    wchar_t *wline = NULL, *wdir = NULL, *wapp = NULL;
    wchar_t cmd_exe[MAX_PATH + 16];
    bool started = false;
    PROCESS_INFORMATION pi;
    STARTUPINFOW si;
    SECURITY_ATTRIBUTES inherit = { sizeof inherit, NULL, TRUE };

    if (!program) {
        snprintf(spawn_error, sizeof spawn_error, "cannot run: %.400s (program not found)", argv[0]);
        return spawn_error;
    }

    /* the command line */
    bool batch = ends_with_i(program, ".cmd") || ends_with_i(program, ".bat");
    if (batch && (target = shim_target(program)) != NULL) {
        batch = false;
        if (ends_with_i(target, ".exe")) {
            win_quote(&line, target);
        } else {                                /* a script: run it with the node.exe next to the shim, or the one on PATH */
            Buf beside = {0};
            const char *slash = program, *c;
            for (c = program; *c; c++) if (*c == '/' || *c == '\\') slash = c + 1;
            buf_add(&beside, program, (int)(slash - program));
            buf_str(&beside, "node.exe");
            if (file_exists(beside.p)) node = beside.p;
            else { free(beside.p); node = find_program("node"); }
            if (!node) {
                snprintf(spawn_error, sizeof spawn_error, "cannot run: %.400s (node was not found)", argv[0]);
                error = spawn_error;
                goto done;
            }
            win_quote(&line, node);
            buf_add(&line, " ", 1);
            win_quote(&line, target);
        }
        for (int i = 1; argv[i]; i++) { buf_add(&line, " ", 1); win_quote(&line, argv[i]); }
    } else if (batch) {                         /* any other batch file has to go through cmd.exe */
        UINT n = GetSystemDirectoryW(cmd_exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) { error = "cannot find cmd.exe"; goto done; }
        wcscat(cmd_exe, L"\\cmd.exe");
        wapp = cmd_exe;
        buf_str(&line, "cmd.exe /d /e:ON /v:OFF /c \"");
        bool ok = bat_quote(&line, program);
        for (int i = 1; ok && argv[i]; i++) { buf_add(&line, " ", 1); ok = bat_quote(&line, argv[i]); }
        buf_add(&line, "\"", 1);
        if (!ok) {
            snprintf(spawn_error, sizeof spawn_error,
                     "cannot run: %.300s is a batch file, and text with line breaks cannot be passed to a batch file; "
                     "set the agent's cmd option to the program itself (an .exe)", argv[0]);
            error = spawn_error;
            goto done;
        }
    } else {
        if (!ends_with_i(program, ".exe") && !ends_with_i(program, ".com") && (interpreter = shebang_program(program)) != NULL) {
            if (ends_with_i(interpreter, ".cmd") || ends_with_i(interpreter, ".bat")) {
                snprintf(spawn_error, sizeof spawn_error, "cannot run: %.200s (its first line names %.200s, which is a batch file)", argv[0], interpreter);
                error = spawn_error;
                goto done;
            }
            win_quote(&line, interpreter);
            buf_add(&line, " ", 1);
        }
        win_quote(&line, program);
        for (int i = 1; argv[i]; i++) { buf_add(&line, " ", 1); win_quote(&line, argv[i]); }
    }
    if (line.len > 32000) {
        snprintf(spawn_error, sizeof spawn_error, "cannot run: %.400s (the command line is longer than Windows allows, 32,767 characters)", argv[0]);
        error = spawn_error;
        goto done;
    }

    /* files for its output, and nothing as its input */
    out = temp_fd();
    err = temp_fd();
    if (out == NO_FILE || err == NO_FILE) { error = "cannot create a temporary file"; goto done; }
    child_out = inheritable(out);
    child_err = inheritable(err);
    in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);
    if (!child_out || !child_err || in == INVALID_HANDLE_VALUE) { error = "cannot create a temporary file"; goto done; }

    wline = widen(line.p);
    if (dir) wdir = widen(dir);
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in;
    si.hStdOutput = child_out;
    si.hStdError = child_err;
    fflush(stdout);
    fflush(stderr);
    /* started suspended so that it can be put into a job before it starts anything itself */
    if (!CreateProcessW(wapp, wline, NULL, NULL, TRUE, CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT, NULL, wdir, &si, &pi)) {
        DWORD code = GetLastError();
        if (dir && code == ERROR_DIRECTORY) snprintf(spawn_error, sizeof spawn_error, "cannot change to the working directory: %.400s", dir);
        else if (code == ERROR_BAD_EXE_FORMAT)
            snprintf(spawn_error, sizeof spawn_error, "cannot run: %.300s is not a Windows program; for a script, set the cmd option "
                     "to the program that runs it and put the script in the args option", argv[0]);
        else snprintf(spawn_error, sizeof spawn_error, "cannot run: %.400s (Windows error %lu)", argv[0], (unsigned long)code);
        error = spawn_error;
        goto done;
    }
    started = true;
    job = CreateJobObjectW(NULL, NULL);
    if (job && !AssignProcessToJobObject(job, pi.hProcess)) { CloseHandle(job); job = NULL; }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p->pid.h = pi.hProcess;
    p->pid.job = job;
    p->outfd = out;
    p->errfd = err;

done:
    if (!started) {
        if (out != NO_FILE) CloseHandle(out);
        if (err != NO_FILE) CloseHandle(err);
    }
    if (child_out) CloseHandle(child_out);
    if (child_err) CloseHandle(child_err);
    if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
    free(wline);
    free(wdir);
    free(line.p);
    free(program);
    free(target);
    free(node);
    free(interpreter);
    return error;
}

/* the exit code of a process that has ended; closes its handles */
static int proc_finish(ProcId pid) {
    DWORD code = 1;
    GetExitCodeProcess(pid.h, &code);
    CloseHandle(pid.h);
    if (pid.job) CloseHandle(pid.job);
    return (int)code;
}

static int proc_wait(ProcId pid) {
    WaitForSingleObject(pid.h, INFINITE);
    return proc_finish(pid);
}

static int proc_wait_any(const ProcId *pids, int n, int *code) {
    HANDLE handles[MAXIMUM_WAIT_OBJECTS];
    if (n <= 0 || n > MAXIMUM_WAIT_OBJECTS) return -1;
    for (int i = 0; i < n; i++) handles[i] = pids[i].h;
    DWORD r = WaitForMultipleObjects((DWORD)n, handles, FALSE, INFINITE);
    if (r >= WAIT_OBJECT_0 + (DWORD)n) return -1;
    *code = proc_finish(pids[r - WAIT_OBJECT_0]);
    return (int)(r - WAIT_OBJECT_0);
}

/* ends it together with every program it started */
static int proc_stop(ProcId pid) {
    if (WaitForSingleObject(pid.h, 0) != WAIT_OBJECT_0) {
        if (!pid.job || !TerminateJobObject(pid.job, 1)) TerminateProcess(pid.h, 1);
        WaitForSingleObject(pid.h, 5000);
    }
    return proc_finish(pid);
}

/* Called once when the interpreter starts. The console is switched to UTF-8, which is what Mynah prints
 * (the code page it had is put back on exit). Script arguments arrive in the system code page and are
 * converted to UTF-8, the encoding of every Mynah string. The script path itself is left alone: the C
 * library opens files by their code-page name. */
static UINT console_cp;
static void console_restore(void) { if (console_cp) SetConsoleOutputCP(console_cp); }

static void platform_start(int argc, char **argv) {
    console_cp = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    atexit(console_restore);
    for (int i = 0; i < argc; i++) {
        int n = MultiByteToWideChar(CP_ACP, 0, argv[i], -1, NULL, 0);
        if (n <= 0) continue;
        wchar_t *w = xrealloc(NULL, (size_t)n * sizeof(wchar_t));
        if (MultiByteToWideChar(CP_ACP, 0, argv[i], -1, w, n)) argv[i] = narrow(w);
        free(w);
    }
}

static bool spawn_collect(Proc *p, Buf *out, Buf *errb) {
    SetFilePointer(p->outfd, 0, NULL, FILE_BEGIN);
    bool whole = read_all(p->outfd, out, AGENT_OUTPUT_MAX);
    CloseHandle(p->outfd);
    SetFilePointer(p->errfd, 0, NULL, FILE_BEGIN);
    read_all(p->errfd, errb, AGENT_OUTPUT_MAX);
    CloseHandle(p->errfd);
    p->outfd = p->errfd = NO_FILE;
    return whole;
}

#endif

/* Checks the result of a typed call. v is {"value": result} or the result itself */
/* If a map key equal to a reserved word exists anywhere inside the value, returns that key */
static const char *find_reserved_key(Value v, int depth) {
    if (depth > 200) return NULL;
    if (v.t == V_LIST) {
        for (int i = 0; i < v.as.l->count; i++) {
            const char *r = find_reserved_key(v.as.l->items[i], depth + 1);
            if (r) return r;
        }
    } else if (v.t == V_MAP) {
        Map *m = v.as.m;
        for (int i = 0; i < m->count; i++) {
            if (m->entries[i].key.t == V_UNDEF) continue;
            if (reserved_key_value(m->entries[i].key)) return m->entries[i].key.as.s->chars;
            const char *r = find_reserved_key(m->entries[i].val, depth + 1);
            if (r) return r;
        }
    }
    return NULL;
}

static bool agent_typed_inner(Value v, Value spec, Value *out);
static bool agent_typed(Value v, Value spec, Value *out) {
    if (!agent_typed_inner(v, spec, out)) return false;
    const char *r = find_reserved_key(*out, 0);
    if (r) return nerr("the agent's answer contains the map key '%s', which is a reserved word; reserved words cannot be used as map keys", r);
    return true;
}
static bool agent_typed_inner(Value v, Value spec, Value *out) {
    Value inner;
    if (v.t == V_MAP && map_get_cstr(v.as.m, "value", &inner)) {
        if (type_matches(inner, spec)) { *out = inner; return true; }
        if (!type_matches(v, spec)) v = inner;      /* the error message shows the payload */
    }
    if (type_matches(v, spec)) { *out = v; return true; }
    Buf jb = {0};
    buf_json(&jb, v, 0);
    nerr("the result does not match the specified type: %.400s", jb.p ? jb.p : "");
    free(jb.p);
    return false;
}

/* Leading part of the command line: executable, fixed arguments per kind, the args option, the model */
static void agent_args(const Agent *ag, Args *args, char **exe_abs) {
    const char *exe = ag->cmd ? ag->cmd : ag->kind->cmd;
    /* relative paths (./x, dir/x) are made absolute before changing the working folder */
    if (path_is_relative(exe)) {
        *exe_abs = path_absolute(exe);
        if (*exe_abs) exe = *exe_abs;
    }
    args_add(args, exe);
    for (int i = 0; i < 3 && ag->kind->pre[i]; i++) args_add(args, ag->kind->pre[i]);
}
static void agent_args_end(const Agent *ag, Args *args, const char *prompt) {
    for (int i = 0; i < ag->nargs; i++) args_add(args, ag->args[i]);
    if (ag->model) { args_add(args, ag->kind->model_flag); args_add(args, ag->model); }
    if (ag->kind->prompt_flag) args_add(args, ag->kind->prompt_flag);
    args_add(args, prompt);
}

static void trim_end(Buf *b) {
    while (b->len && strchr(" \t\r\n", b->p[b->len - 1])) b->p[--b->len] = '\0';
}

/* Builds the command line of an agent call and starts the program. *exe receives a copy of the program name.
 * Claude Code takes the type with --json-schema. The other CLIs have no such option, so the type is announced
 * as JSON Schema at the end of the prompt, and the system option is prepended to the prompt. */
static const char *agent_start(const Agent *ag, Buf *prompt, bool text_mode, const char *schema, Proc *p, char **exe) {
    Buf full = {0};
    Args args = {0};
    char *exe_abs = NULL;

    agent_args(ag, &args, &exe_abs);
    if (ag->kind->claude) {
        args_add(&args, "-p");
        args_add(&args, "--output-format");
        args_add(&args, "json");
        args_add(&args, "--no-session-persistence");
        if (!text_mode) { args_add(&args, "--json-schema"); args_add(&args, schema); }
        if (ag->tools && *ag->tools) { args_add(&args, "--allowedTools"); args_add(&args, ag->tools); }
        if (ag->system)     { args_add(&args, "--append-system-prompt"); args_add(&args, ag->system); }
        if (ag->permission) { args_add(&args, "--permission-mode"); args_add(&args, ag->permission); }
        agent_args_end(ag, &args, prompt->p);
    } else {
        if (ag->system) { buf_str(&full, ag->system); buf_str(&full, "\n\n"); }
        buf_add(&full, prompt->p, prompt->len);
        if (!text_mode) {
            buf_str(&full, "\n\nAnswer with only a single JSON object that conforms to the JSON Schema below. "
                           "Do not add explanations or code fences.\nJSON Schema: ");
            buf_str(&full, schema);
        }
        agent_args_end(ag, &args, full.p);
    }

    const char *e = spawn_start(args.v, ag->dir, p);
    *exe = xstrndup(args.v[0], (int)strlen(args.v[0]));
    free(full.p);
    free(args.v);
    free(exe_abs);
    return e;
}

/* ----- Claude Code: the result comes back as JSON ----- */
static bool agent_finish_claude(const char *exe, Buf *so, Buf *se, int status, Value spec, bool text_mode, Value *out) {
    bool ok = false;
    Value res;
    const char *je;
    json_allow_reserved = true;
    bool decoded = so->len > 0 && json_decode(so->p, so->len, &res, &je);
    json_allow_reserved = false;
    if (!decoded) {
        trim_end(se);
        trim_end(so);
        if (status == 127 || status == 126)
            return nerr("%.300s — check that Claude Code is installed and that the cmd option is correct", se->len ? se->p : exe);
        return nerr("Claude Code produced unrecognized output (exit code %d): %.300s",
                    status, se->len ? se->p : (so->p ? so->p : ""));
    }
    if (res.t != V_MAP) return nerr("Claude Code's output format is not what was expected");
    tmp_push(res);                              /* protect it, since objects may be created below */

    Value is_err = NIL_V, result = NIL_V, structured;
    map_get_cstr(res.as.m, "is_error", &is_err);
    map_get_cstr(res.as.m, "result", &result);
    if ((is_err.t == V_BOOL && is_err.as.b) || status != 0) {
        nerr("Claude Code error: %.600s",
             result.t == V_STR ? result.as.s->chars : (se->len ? se->p : "unknown error"));
    } else if (text_mode) {
        if (result.t != V_STR) nerr("the answer is empty");
        else { *out = result; ok = true; }
    } else if (!map_get_cstr(res.as.m, "structured_output", &structured) || structured.t != V_MAP) {
        nerr("the agent did not answer in the specified format. Answer received: %.400s",
             result.t == V_STR ? result.as.s->chars : "(none)");
    } else {
        ok = agent_typed(structured, spec, out);
    }
    tmp_pop();
    return ok;
}

/* Extracts JSON from text written by an agent: try reading it as is; failing that, strip code-block markers and surrounding prose */
static bool agent_parse_json(const char *s, int n, Value *out) {
    const char *e;
    bool ok = true;
    json_allow_reserved = true;                 /* agent_typed reports reserved-word keys in suitable wording */
    if (!json_decode(s, n, out, &e)) {
        int a = 0, z = n;
        while (a < z && s[a] != '{' && s[a] != '[') a++;
        while (z > a && s[z - 1] != '}' && s[z - 1] != ']') z--;
        ok = z > a && json_decode(s + a, z - a, out, &e);
    }
    json_allow_reserved = false;
    return ok;
}

/* ----- Other CLIs (codex, gemini, antigravity, cli): stdout is the answer, and JSON is extracted from the returned text ----- */
static bool agent_finish_cli(const char *exe, Buf *so, Buf *se, int status, Value spec, bool text_mode, Value *out) {
    trim_end(se);
    trim_end(so);
    if (status == 127 || status == 126)
        return nerr("%.300s — check that the program is installed and that the cmd option is correct", se->len ? se->p : exe);
    if (status != 0)
        return nerr("%.100s failed (exit code %d): %.500s", exe, status, se->len ? se->p : (so->p ? so->p : ""));
    if (so->len == 0)
        return nerr("the answer is empty%s%.500s", se->len ? ": " : "", se->len ? se->p : "");
    if (text_mode) {
        *out = STR_V(str_new(so->p, so->len));
        return true;
    }
    Value v;
    if (!agent_parse_json(so->p, so->len, &v))
        return nerr("the agent did not answer in the specified format (JSON). Answer received: %.400s", so->p);
    return agent_typed(v, spec, out);
}

/* Reads the output of an agent that has exited and turns it into the result value */
static bool agent_finish(const Agent *ag, const char *exe, Proc *p, int status, Value spec, bool text_mode, Value *out) {
    Buf so = {0}, se = {0};
    if (!spawn_collect(p, &so, &se)) {
        free(so.p);
        free(se.p);
        return nerr("%.100s wrote more than 64 MB of output", exe);
    }
    bool ok = ag->kind->claude ? agent_finish_claude(exe, &so, &se, status, spec, text_mode, out)
                               : agent_finish_cli(exe, &so, &se, status, spec, text_mode, out);
    free(so.p);
    free(se.p);
    return ok;
}

static bool ask_text_mode(Value spec) {
    return spec.t == V_NIL || (spec.t == V_STR && strcmp(spec.as.s->chars, "string") == 0);
}

/* First half of an ask, shared by ask and async ask: builds the prompt, records it in the log, and starts the agent.
 * a is (agent number, type, prompt pieces...). tag is the log tag of the prompt line */
static bool ask_begin(int argc, Value *a, const char *tag, Proc *p, char **exe) {
    const Agent *ag = &agents[(int)a[0].as.n];
    Value spec = a[1];
    bool text_mode = ask_text_mode(spec);
    bool ok = false;
    Buf prompt = {0}, schema = {0};

    /* Join the prompt pieces: strings as is, lists and maps as JSON, the rest as print would */
    for (int i = 2; i < argc; i++) {
        Value v = a[i];
        if (v.t == V_STR) buf_add(&prompt, v.as.s->chars, v.as.s->len);
        else if (v.t == V_LIST || v.t == V_MAP) {
            const char *e = buf_json(&prompt, v, 0);
            if (e) { nerr("this value cannot be inserted into ${expr} in a prompt: %s", e); goto done; }
        } else buf_value(&prompt, v, false, 0);
    }
    if (prompt.len == 0) { nerr("the prompt is empty"); goto done; }
    if ((int)strlen(prompt.p) != prompt.len) { nerr("a prompt cannot contain a NUL character"); goto done; }

    /* the result type is wrapped in a {"value": type} object (the top level must be an object) */
    if (!text_mode) {
        buf_str(&schema, "{\"type\":\"object\",\"properties\":{\"value\":");
        const char *e = type_schema(&schema, spec, 0);
        if (e) { nerr("%s", e); goto done; }
        buf_str(&schema, "},\"required\":[\"value\"],\"additionalProperties\":false}");
    }

    if (prompt.len > 100000) { nerr("the prompt is too long (up to 100,000 bytes)"); goto done; }
    {                                           /* log: prompt up to 100 chars, then an ellipsis; newlines → spaces */
        Buf l = {0};
        int chars = 0, i = 0;
        buf_str(&l, ag->name);
        buf_str(&l, ": ");
        while (i < prompt.len && chars < 100) {
            int n = utf8_len((uint8_t)prompt.p[i]);
            if (i + n > prompt.len) n = prompt.len - i;
            if (prompt.p[i] == '\n' || prompt.p[i] == '\r') buf_add(&l, " ", 1);
            else buf_add(&l, prompt.p + i, n);
            i += n;
            chars++;
        }
        if (i < prompt.len) buf_str(&l, "…");
        log_line(tag, l.p, l.len, true);
        free(l.p);
    }
    {
        const char *e = agent_start(ag, &prompt, text_mode, schema.p, p, exe);
        if (e) nerr("%s", e); else ok = true;
    }
done:
    free(prompt.p);
    free(schema.p);
    return ok;
}

/* log: the result returned (errors are recorded as [error]) */
static void ask_log_answer(const Agent *ag, const char *tag, Value v) {
    Buf l = {0};
    buf_str(&l, ag->name);
    buf_str(&l, ": ");
    buf_value(&l, v, false, 0);
    log_line(tag, l.p, l.len, true);
    free(l.p);
}

/* prefix which agent the error came from */
static void ask_error_prefix(const Agent *ag) {
    char msg[sizeof nerr_msg];
    snprintf(msg, sizeof msg, "%s", nerr_msg);
    snprintf(nerr_msg, sizeof nerr_msg, "ask(%.100s): %.900s", ag->name, msg);
}

static bool n_agent(int argc, Value *a, Value *out) {
    const Agent *ag = &agents[(int)a[0].as.n];
    Proc p;
    char *exe = NULL;
    bool ok = ask_begin(argc, a, "ask", &p, &exe);
    if (ok) {
        ok = agent_finish(ag, exe, &p, proc_wait(p.pid), a[1], ask_text_mode(a[1]), out);
        if (ok) ask_log_answer(ag, "answer", *out);
    }
    if (!ok) ask_error_prefix(ag);
    free(exe);
    return ok;
}

/* ---------- async ask ----------
 * async ask(...) starts the agent and returns a pending value (a Task) right away, so several agents can run
 * at the same time. Only the agent processes run concurrently; the script itself still runs one line at a time.
 * A pending value can be stored in a variable, put in a list or map, and passed to a function without waiting.
 * Anything that needs the actual value (arithmetic, comparison, print, built-in functions, ...) first waits for
 * the agent and continues with the result. await(a, b, list) waits for several at once.
 * A pending value that nothing refers to any more has its agent stopped when the GC frees it. */
#define TASKS_MAX 8                             /* agents running at once; a further async ask waits for one to finish */
static Task *running[TASKS_MAX];
static int nrunning;
static int tasks_alive;                         /* Task objects not yet freed. While nonzero the VM checks operands */
static bool tasks_dirty;                        /* a pending value in a variable or collection was replaced by its result */
static int task_serial;

static void task_exited(Task *t, int code) {
    t->status = code;
    t->state = TASK_EXITED;
    for (int i = 0; i < nrunning; i++)
        if (running[i] == t) { running[i] = running[--nrunning]; break; }
}

/* Blocks until one of the running agents exits. Returns false if there is nothing to wait for */
static bool task_reap_any(void) {
    ProcId pids[TASKS_MAX];
    int code = 0;
    for (int i = 0; i < nrunning; i++) pids[i] = running[i]->pid;
    int which = proc_wait_any(pids, nrunning, &code);
    if (which < 0) return false;
    task_exited(running[which], code);
    return true;
}

/* Waits for an async ask and makes its result available. On failure leaves the message via nerr() */
static bool task_wait(Task *t) {
    if (t->state == TASK_DONE) return true;
    if (t->state == TASK_FAILED) return nerr("%s", t->err);
    if (t->state == TASK_RUNNING) task_exited(t, proc_wait(t->pid));
    const Agent *ag = &agents[t->agent];
    Proc p = {t->pid, t->outfd, t->errfd};
    Value out = NIL_V;
    tmp_push(TASK_V(t));                        /* keep the task alive while its result is being built */
    bool ok = agent_finish(ag, t->exe, &p, t->status, t->spec, t->text_mode, &out);
    t->outfd = t->errfd = NO_FILE;
    if (ok) {
        char tag[32];
        t->result = out;
        t->state = TASK_DONE;
        snprintf(tag, sizeof tag, "answer #%d", t->id);
        ask_log_answer(ag, tag, out);
    } else {
        ask_error_prefix(ag);
        t->err = xstrndup(nerr_msg, (int)strlen(nerr_msg));
        t->state = TASK_FAILED;
    }
    tmp_pop();
    return ok;
}

/* Stops the agent of a task nobody will wait for: asks it to end, and forces it after two seconds */
static void task_stop(Task *t) {
    if (t->state == TASK_RUNNING) task_exited(t, proc_stop(t->pid));
    if (t->outfd != NO_FILE) fd_close(t->outfd);
    if (t->errfd != NO_FILE) fd_close(t->errfd);
    t->outfd = t->errfd = NO_FILE;
}

/* Called by the GC when a Task is freed */
static void task_dispose(Task *t) {
    task_stop(t);
    free(t->exe);
    free(t->err);
    tasks_alive--;
}

/* At the end of the program: stops the agents that are still running. Returns how many there were */
static int tasks_stop_all(void) {
    int n = 0;
    for (Obj *o = objects; o; o = o->next)
        if (o->type == O_TASK && ((Task *)o)->state == TASK_RUNNING) { task_stop((Task *)o); n++; }
    return n;
}

static bool n_agent_async(int argc, Value *a, Value *out) {
    const Agent *ag = &agents[(int)a[0].as.n];
    while (nrunning >= TASKS_MAX && task_reap_any()) {}
    if (nrunning >= TASKS_MAX) return nerr("async ask(%s): too many agents are running", ag->name);

    Proc p;
    char *exe = NULL;
    char tag[32];
    snprintf(tag, sizeof tag, "ask #%d", task_serial + 1);
    if (!ask_begin(argc, a, tag, &p, &exe)) {
        ask_error_prefix(ag);
        free(exe);
        return false;
    }
    Task *t = (Task *)alloc_obj(sizeof(Task), O_TASK);
    t->state = TASK_RUNNING;
    t->text_mode = ask_text_mode(a[1]);
    t->id = ++task_serial;
    t->agent = (int)a[0].as.n;
    t->pid = p.pid;
    t->outfd = p.outfd;
    t->errfd = p.errfd;
    t->status = 0;
    t->exe = exe;
    t->err = NULL;
    t->spec = a[1];
    t->result = NIL_V;
    running[nrunning++] = t;
    tasks_alive++;
    *out = TASK_V(t);
    return true;
}

/* await(value, ...): waits for every async ask among the values, including those inside lists and maps.
 * The VM waits for pending arguments before it calls any built-in function, so nothing is left to do here */
static bool n_await(int argc, Value *a, Value *out) {
    (void)argc;
    (void)a;
    *out = NIL_V;
    return true;
}

/* If *v is a pending async ask, waits for it and replaces it with the result */
static bool force(Value *v) {
    if (v->t != V_TASK) return true;
    Task *t = v->as.task;
    if (!task_wait(t)) return false;
    *v = t->result;
    return true;
}

/* The same, also for pending values inside lists and maps (to any depth). Each one found is replaced in place.
 * First collects the slots, using the GC mark bit to visit shared or self-containing collections only once;
 * the marks are cleared before any waiting starts, because waiting creates objects and may run the GC. */
static Value **pend_slots;
static Obj **pend_seen;
static int npend, cpend, nseen, cseen;
static void find_pending(Value *v, int depth) {
    if (v->t == V_TASK) {
        if (npend == cpend) { cpend = cpend < 16 ? 16 : cpend * 2; pend_slots = xrealloc(pend_slots, cpend * sizeof(Value *)); }
        pend_slots[npend++] = v;
        return;
    }
    if ((v->t != V_LIST && v->t != V_MAP) || v->as.o->marked || depth > 200) return;
    v->as.o->marked = true;
    if (nseen == cseen) { cseen = cseen < 16 ? 16 : cseen * 2; pend_seen = xrealloc(pend_seen, cseen * sizeof(Obj *)); }
    pend_seen[nseen++] = v->as.o;
    if (v->t == V_LIST) {
        for (int i = 0; i < v->as.l->count; i++) find_pending(&v->as.l->items[i], depth + 1);
    } else {
        Map *m = v->as.m;
        for (int i = 0; i < m->count; i++)
            if (m->entries[i].key.t != V_UNDEF) find_pending(&m->entries[i].val, depth + 1);
    }
}
static bool force_deep(Value *v) {
    if (v->t != V_TASK && v->t != V_LIST && v->t != V_MAP) return true;
    npend = nseen = 0;
    find_pending(v, 0);
    for (int i = 0; i < nseen; i++) pend_seen[i]->marked = false;
    int n = npend;                              /* npend may be reused by a nested call; the slots stay valid */
    for (int i = 0; i < n; i++) {
        if (pend_slots[i] != v) tasks_dirty = true;
        if (!force(pend_slots[i])) return false;
    }
    return true;
}

/* While any async ask exists, the VM passes every instruction through here before running it.
 * Operands that the instruction needs as actual values are waited for; instructions that only move a value
 * (variables, list and map literals, arguments of user functions, return) leave it pending.
 * ip points just past the opcode. Returns 0 on error, 1 to run the instruction, 2 to skip it. */
static int force_operands(uint8_t op, const uint8_t *ip, Value *sp, Value *slots) {
#define F(v)  do { if (!force(v)) return 0; } while (0)
#define FileH(v) do { if (!force_deep(v)) return 0; } while (0)
    switch (op) {
    case OP_GET_LOCAL: case OP_GET_GLOBAL: {    /* a variable whose ask has finished becomes the plain result */
        Value *v = op == OP_GET_LOCAL ? &slots[ip[0]] : &gvals[(ip[0] << 8) | ip[1]];
        if (v->t == V_TASK && v->as.task->state == TASK_DONE) { *v = v->as.task->result; tasks_dirty = true; }
        break;
    }
    case OP_ADD: case OP_EQ: case OP_NE: case OP_IN:
        FileH(sp - 2); FileH(sp - 1);
        break;
    case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
    case OP_LT: case OP_LE: case OP_GT: case OP_GE:
    case OP_JLT: case OP_JLE: case OP_JGT: case OP_JGE:
    case OP_INDEX_GET:
        F(sp - 2); F(sp - 1);
        break;
    case OP_NEG: case OP_NOT:
    case OP_ADD_K: case OP_SUB_K: case OP_MUL_K: case OP_DIV_K: case OP_MOD_K:
    case OP_LT_K: case OP_LE_K: case OP_GT_K: case OP_GE_K:
    case OP_JLT_K: case OP_JLE_K: case OP_JGT_K: case OP_JGE_K:
    case OP_JUMP_IF_FALSE: case OP_AND: case OP_OR:
        F(sp - 1);
        break;
    case OP_FOR_PREP:
        F(&slots[ip[0]]); F(&slots[ip[0] + 1]);
        break;
    case OP_ITER:
        F(&slots[ip[0]]);
        break;
    case OP_MAP: {                              /* keys are needed as values; the values of the map may stay pending */
        int n = (ip[0] << 8) | ip[1];
        for (int i = 0; i < n; i++) F(sp - 2 * n + 2 * i);
        break;
    }
    case OP_INDEX_SET:                          /* [target] [key] [value]: the value may stay pending */
        F(sp - 3); F(sp - 2);
        break;
    case OP_CALL: {
        int argc = ip[0];
        Value *callee = sp - 1 - argc;
        F(callee);
        if (callee->t == V_NATIVE)
            for (int i = 1; i <= argc; i++) {
                if (callee->as.nat == n_len) F(callee + i); else FileH(callee + i);
            }
        break;
    }
    case OP_INVOKE: {                           /* [target] [args...] [built-in function] */
        int argc = ip[0];
        NativeFn f = sp[-1].as.nat;
        Value *target = sp - 2 - argc;
        if (f == n_push || f == n_shift || f == n_pop) F(target);   /* elements move in and out without waiting */
        else for (int i = 0; i <= argc; i++) FileH(target + i);
        break;
    }
    case OP_PRINT:
        for (int i = ip[0]; i > 0; i--) FileH(sp - i);
        break;
    case OP_CHECK: case OP_CHECK_LOCAL: {       /* a pending value passes the annotation; its own -> type is checked on arrival */
        Value *v = op == OP_CHECK ? sp - 1 : &slots[ip[0]];
        if (v->t == V_TASK && v->as.task->state != TASK_DONE) return 2;
        FileH(v);
        break;
    }
    default:
        break;
    }
    return 1;
#undef F
#undef FileH
}

/* A time in seconds (time(), timestamp(), parse_date()) as local time. Before 1970 is an error:
 * the Windows C library cannot convert it */
static bool local_tm(const char *fname, Value v, struct tm *out) {
    if (v.t != V_NUM) return nerr("%s(): the time must be a number (seconds since 1970, as from time())", fname);
    double t = v.as.n;
    if (!(t >= 0 && t < 32503680000.0)) return nerr("%s(): the time must be between 1970 and 3000", fname);
    time_t tt = (time_t)t;
    struct tm *tm = localtime(&tt);
    if (!tm) return nerr("%s(): could not convert the time to local time", fname);
    *out = *tm;
    return true;
}

/* date(), date(format), date(format, t): a local date and time as a string, now or at time t.
 *   date()                  →  "2026-12-21 14:05:09"
 *   date("%Y/%m/%d")        →  "2026/12/21"      (strftime conversions; %Z is not allowed: on Windows it is not UTF-8)
 *   date("%m/%d", time() + 86400)   →  tomorrow */
static bool n_date(int argc, Value *a, Value *out) {
    if (argc > 2) return nerr("date(): takes 0 to 2 arguments: date(), date(format), date(format, time)");
    const char *fmt = "%Y-%m-%d %H:%M:%S";
    if (argc >= 1) {
        if (a[0].t != V_STR) return nerr("date(): the format must be a string");
        Str *s = a[0].as.s;
        if ((int)strlen(s->chars) != s->len) return nerr("date(): the format cannot contain a NUL character");
        for (int i = 0; i < s->len; i++) {     /* unknown conversions crash the C library on Windows: check first */
            if (s->chars[i] != '%') continue;
            char c = ++i < s->len ? s->chars[i] : '\0';
            if (!c || !strchr("aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYz%", c))
                return nerr("date(): unknown conversion '%%%c' in the format", c ? c : ' ');
        }
        fmt = s->chars;
    }
    struct tm tm;
    if (!local_tm("date", argc == 2 ? a[1] : NUM_V((double)time(NULL)), &tm)) return false;
    if (!*fmt) { *out = STR_V(str_new("", 0)); return true; }
    for (size_t cap = 256; cap <= (1u << 20); cap *= 4) {
        char *buf = malloc(cap);
        if (!buf) return nerr("date(): out of memory");
        size_t n = strftime(buf, cap, fmt, &tm);
        if (n) { *out = STR_V(str_new(buf, (int)n)); free(buf); return true; }
        free(buf);
    }
    *out = STR_V(str_new("", 0));               /* conversions that print nothing, like "%p" in some locales */
    return true;
}

/* The keys of a datetime() map, in order, and their defaults in timestamp() (-1: required) */
static const struct { const char *key; int def; } dt_keys[] = {
    {"year", -1}, {"month", 1}, {"day", 1}, {"hour", 0}, {"minute", 0}, {"second", 0},
};

/* datetime() or datetime(t): local time split into a map.
 *   {"year": 2026, "month": 12, "day": 22, "hour": 14, "minute": 5, "second": 9, "weekday": 2, "yearday": 356}
 *   weekday is ISO: 1 Monday ... 7 Sunday. yearday: 1 for January 1st */
static bool n_datetime(int argc, Value *a, Value *out) {
    if (argc > 1) return nerr("datetime(): takes 0 or 1 argument");
    struct tm tm;
    if (!local_tm("datetime", argc == 1 ? a[0] : NUM_V((double)time(NULL)), &tm)) return false;
    int vals[] = {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                  tm.tm_wday == 0 ? 7 : tm.tm_wday, tm.tm_yday + 1};
    const char *keys[] = {"year", "month", "day", "hour", "minute", "second", "weekday", "yearday"};
    Map *m = map_new();
    tmp_push(MAP_V(m));                         /* protect the map while key strings are created */
    for (int i = 0; i < 8; i++) map_set(m, STR_V(str_new(keys[i], (int)strlen(keys[i]))), NUM_V(vals[i]));
    tmp_pop();
    *out = MAP_V(m);
    return true;
}

/* Local date and time → seconds since 1970, or -1 if it cannot be converted */
static double local_seconds(const int v[6]) {
    struct tm tm = {0};
    tm.tm_year = v[0] - 1900; tm.tm_mon = v[1] - 1; tm.tm_mday = v[2];
    tm.tm_hour = v[3]; tm.tm_min = v[4]; tm.tm_sec = v[5];
    tm.tm_isdst = -1;                           /* let the C library decide daylight saving time */
    time_t t = mktime(&tm);
    return t == (time_t)-1 ? -1 : (double)t;
}

/* timestamp(map): the reverse of datetime(). year is required; month and day default to 1, the rest to 0.
 * Values out of range carry over, as in mktime: {"year": 2026, "month": 13} is January 2027.
 * weekday and yearday are ignored, so datetime() maps can be passed back as they are */
static bool n_timestamp(int argc, Value *a, Value *out) {
    NEED_ARGS("timestamp", 1);
    if (a[0].t != V_MAP) return nerr("timestamp(): requires a map like {\"year\": 2026, \"month\": 12, \"day\": 22}");
    Map *m = a[0].as.m;
    for (int i = 0; i < m->count; i++) {        /* unknown keys are an error, to catch typos like "minutes" */
        Value k = m->entries[i].key;
        if (k.t == V_UNDEF) continue;
        bool known = k.t == V_STR && (strcmp(k.as.s->chars, "weekday") == 0 || strcmp(k.as.s->chars, "yearday") == 0);
        for (int j = 0; j < 6 && !known; j++) known = k.t == V_STR && strcmp(k.as.s->chars, dt_keys[j].key) == 0;
        if (!known) {
            Buf b = {0};
            buf_value(&b, k, true, 0);
            nerr("timestamp(): unknown key %.*s (year, month, day, hour, minute, second)", b.len < 80 ? b.len : 80, b.p ? b.p : "");
            free(b.p);
            return false;
        }
    }
    int v[6];
    for (int j = 0; j < 6; j++) {
        Value x;
        if (!map_get_cstr(m, dt_keys[j].key, &x)) {
            if (dt_keys[j].def < 0) return nerr("timestamp(): the map needs a year");
            v[j] = dt_keys[j].def;
            continue;
        }
        if (x.t != V_NUM || !is_int_num(x.as.n) || fabs(x.as.n) > 1e8)
            return nerr("timestamp(): %s must be an integer", dt_keys[j].key);
        v[j] = (int)x.as.n;
    }
    double t = local_seconds(v);
    if (!(t >= 0 && t < 32503680000.0)) return nerr("timestamp(): the date must be between 1970 and 3000");
    *out = NUM_V(t);
    return true;
}

/* parse_date(text): reads "2026-12-22", "2026-12-22 14:05", or "2026-12-22 14:05:09" ('T' instead of the space too)
 * as local time and returns seconds since 1970. nil if the text is not in one of those forms,
 * names a day that does not exist (February 30th), or falls outside 1970 to 3000 */
static bool parse_digits(const char **p, int n, int *out) {
    int v = 0;
    for (int i = 0; i < n; i++, (*p)++) {
        if (**p < '0' || **p > '9') return false;
        v = v * 10 + (**p - '0');
    }
    *out = v;
    return true;
}
static bool n_parse_date(int argc, Value *a, Value *out) {
    NEED_ARGS("parse_date", 1);
    if (a[0].t != V_STR) return nerr("parse_date(): requires a string like \"2026-12-22\"");
    const char *p = a[0].as.s->chars, *end = p + a[0].as.s->len;
    int v[6] = {0};
    *out = NIL_V;
    if (!parse_digits(&p, 4, &v[0]) || *p++ != '-' || !parse_digits(&p, 2, &v[1]) || *p++ != '-' ||
        !parse_digits(&p, 2, &v[2])) return true;
    if (p < end) {
        if ((*p != ' ' && *p != 'T') || (p++, !parse_digits(&p, 2, &v[3])) || *p++ != ':' || !parse_digits(&p, 2, &v[4]))
            return true;
        if (p < end && (*p++ != ':' || !parse_digits(&p, 2, &v[5]))) return true;
    }
    if (p != end) return true;
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (v[1] < 1 || v[1] > 12 || v[3] > 23 || v[4] > 59 || v[5] > 59) return true;
    bool leap = (v[0] % 4 == 0 && v[0] % 100 != 0) || v[0] % 400 == 0;
    if (v[2] < 1 || v[2] > mdays[v[1] - 1] + (v[1] == 2 && leap)) return true;
    double t = local_seconds(v);
    if (t >= 0 && t < 32503680000.0) *out = NUM_V(t);
    return true;
}

/* ---------- random numbers ----------
 * xoshiro256** (seeded through splitmix64), the same sequence for the same seed on every platform.
 * Not for passwords or keys. Without seed(), the seed comes from the time and the process id at the first use */
static uint64_t rng[4];
static bool rng_ready;

static uint64_t splitmix64(uint64_t *x) {
    uint64_t z = (*x += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
static void rng_seed(uint64_t seed) {
    for (int i = 0; i < 4; i++) rng[i] = splitmix64(&seed);
    rng_ready = true;
}
static uint64_t rotl64(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
static uint64_t rng_next(void) {
    if (!rng_ready) {
        Value t;
        n_time(0, NULL, &t);
#ifdef _WIN32
        uint64_t pid = GetCurrentProcessId();
#else
        uint64_t pid = (uint64_t)getpid();
#endif
        uint64_t bits;
        memcpy(&bits, &t.as.n, sizeof bits);
        rng_seed(bits ^ (pid << 32) ^ (uint64_t)clock());
    }
    uint64_t result = rotl64(rng[1] * 5, 7) * 9, t = rng[1] << 17;
    rng[2] ^= rng[0]; rng[3] ^= rng[1]; rng[1] ^= rng[2]; rng[0] ^= rng[3];
    rng[2] ^= t;
    rng[3] = rotl64(rng[3], 45);
    return result;
}
/* A uniform integer from 0 to span - 1 (span > 0), without the bias of a plain % */
static uint64_t rng_below(uint64_t span) {
    uint64_t limit = (0 - span) % span;         /* 2^64 mod span: drop the uneven part at the bottom */
    for (;;) {
        uint64_t r = rng_next();
        if (r >= limit) return r % span;
    }
}

#define RAND_INT_MAX 9007199254740992.0         /* 2^53: every integer up to here is exact in a number */

/* rand(): a number from 0 up to (not including) 1.  rand(a, b): an integer from a to b, both included */
static bool n_rand(int argc, Value *a, Value *out) {
    if (argc == 0) {
        *out = NUM_V((double)(rng_next() >> 11) * (1.0 / 9007199254740992.0));
        return true;
    }
    if (argc == 1) return nerr("rand(): use rand() for a number from 0 to 1, rand(a, b) for an integer from a to b, xs.pick() for an element");
    if (argc != 2) return nerr("rand(): takes 0 or 2 arguments");
    for (int i = 0; i < 2; i++)
        if (a[i].t != V_NUM || !is_int_num(a[i].as.n) || fabs(a[i].as.n) > RAND_INT_MAX)
            return nerr("rand(a, b): a and b must be integers between -2^53 and 2^53");
    int64_t lo = (int64_t)a[0].as.n, hi = (int64_t)a[1].as.n;
    if (lo > hi) return nerr("rand(a, b): a must not be larger than b");
    *out = NUM_V((double)(lo + (int64_t)rng_below((uint64_t)(hi - lo) + 1)));
    return true;
}

/* seed(n): fixes the random sequence, so a run can be repeated. n is an integer */
static bool n_seed(int argc, Value *a, Value *out) {
    NEED_ARGS("seed", 1);
    if (a[0].t != V_NUM || !is_int_num(a[0].as.n) || fabs(a[0].as.n) > RAND_INT_MAX)
        return nerr("seed(): requires an integer between -2^53 and 2^53");
    rng_seed((uint64_t)(int64_t)a[0].as.n);
    *out = NIL_V;
    return true;
}

/* xs.pick(): a random element (nil for an empty list). The list does not change */
static bool n_pick(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t != V_LIST) return nerr("pick(): can only be used on a list");
    List *l = a[0].as.l;
    *out = l->count ? l->items[rng_below((uint64_t)l->count)] : NIL_V;
    return true;
}
/* xs.shuffle(): shuffles the list in place (Fisher–Yates) and returns it */
static bool n_shuffle(int argc, Value *a, Value *out) {
    (void)argc;
    if (a[0].t != V_LIST) return nerr("shuffle(): can only be used on a list");
    List *l = a[0].as.l;
    for (int i = l->count - 1; i > 0; i--) {
        int j = (int)rng_below((uint64_t)i + 1);
        Value t = l->items[i]; l->items[i] = l->items[j]; l->items[j] = t;
    }
    *out = a[0];
    return true;
}

static void define_native(const char *name, NativeFn f) {
    int g = global_slot(name, (int)strlen(name));   /* the arrays may grow, so get the number first */
    gvals[g] = NATIVE_V(f);
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open file: %s\n", path); exit(74); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *buf = xrealloc(NULL, n + 1);
    size_t r = fread(buf, 1, n, f);
    buf[r] = '\0';
    fclose(f);
    return buf;
}

#define MYNAH_VERSION "1.4"

int main(int argc, char **argv) {
    bool dump = false, show_version = false;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0) dump = true;
        else if (strcmp(argv[i], "--version") == 0) show_version = true;
        else if (strcmp(argv[i], "--gc-stress") == 0) gc_stress = true;
        else if (strcmp(argv[i], "--manual-gc") == 0) gc_manual = true;
        else if (strcmp(argv[i], "--log") == 0) {
            if (i + 1 >= argc) { fprintf(stderr, "expected a log file path after --log\n"); return 64; }
            log_path = argv[++i];
            log_path_given = true;
        }
        else if (strcmp(argv[i], "--") == 0) {     /* the end of the options: the next argument is the script, even if it starts with '-' */
            if (i + 1 < argc) {
                path = argv[i + 1];
                script_argc = argc - i - 2;
                script_argv = argv + i + 2;
            }
            break;
        }
        else {                                      /* everything after the script name is a script argument: args() */
            path = argv[i];
            script_argc = argc - i - 1;
            script_argv = argv + i + 1;
            break;
        }
    }
    if (show_version) { printf("Mynah " MYNAH_VERSION "\n"); return 0; }
    if (!path) { fprintf(stderr, "usage: mynah [--version] [-d] [--gc-stress] [--manual-gc] [--log logfile] [--] file.myn [args...]\n"); return 64; }
    platform_start(script_argc, script_argv);
    log_script = path;                              /* the file name without its folder */
    for (const char *c = path; *c; c++) if (*c == '/' || *c == '\\') log_script = c + 1;
    if (!log_path) {                                /* default log file: the script name with .myn replaced by .log */
        size_t n = strlen(path);
        if (n > 4 && strcmp(path + n - 4, ".myn") == 0) n -= 4;
        log_path = malloc(n + 5);
        if (!log_path) return 70;
        memcpy(log_path, path, n);
        strcpy(log_path + n, ".log");
    }

    static const struct { const char *name; NativeFn fn; } natives[] = {
        {"clock", n_clock}, {"time", n_time}, {"date", n_date}, {"datetime", n_datetime},
        {"timestamp", n_timestamp}, {"parse_date", n_parse_date}, {"rand", n_rand}, {"seed", n_seed}, {"sqrt", n_sqrt}, {"floor", n_floor}, {"len", n_len},
        
        {"type", n_type},
        {"split", n_split}, {"input", n_input}, {"args", n_args}, {"log", n_log}, {"sleep", n_sleep},
        {"to_json", n_to_json}, {"from_json", n_from_json}, {"gc", n_gc}, {"await", n_await},
    };
    for (size_t i = 0; i < sizeof natives / sizeof natives[0]; i++) define_native(natives[i].name, natives[i].fn);

    char *src = read_file(path);
    log_open();                         /* the start line carries the time the run began, even if nothing is printed */
    Fn *script = compile(src);          /* the GC is off during compilation */
    if (!script) return 65;
    if (dump) { disassemble(script); return 0; }

    gc_on = true;
    bool ok = run(script);
    fflush(stdout);
    int stopped = tasks_stop_all();             /* async asks nobody waited for */
    if (stopped > 0) {
        char msg[64];
        int n = snprintf(msg, sizeof msg, "stopped %d unfinished ask%s", stopped, stopped == 1 ? "" : "s");
        log_line("async", msg, n, true);
    }
    return ok ? 0 : 70;
}
