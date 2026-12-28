/*
 * Sandboxed Lua 5.4 host for lighting programs (docs/lua-api.md).
 *
 * Sandbox:
 *  - source text only (never bytecode), into a fresh environment with a
 *    whitelist of libraries
 *  - an allocator with a hard cap
 *  - an instruction-count hook enforcing a wall-clock budget per call; once
 *    tripped, the error can't be caught by pcall/xpcall/coroutine.resume
 *  - no pattern matching (its backtracking runs in C, out of the hook's reach)
 */

#include "vm.h"

#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "engine.h"
#include "hal.h"
#include "lamp.h"
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "sun.h"
#include "util.h"

#include "prelude_lua.h"

#ifndef VM_HEAP_CAP
#define VM_HEAP_CAP (128u * 1024u)
#endif
#define BUDGET_START_US 200000u
#define BUDGET_CALL_US 10000u
#define HOOK_COUNT 1000
#define MAX_TIMERS 32
#define MAX_ANIM_FPS 50
#define PRINT_PER_SEC 20
#define FAULT_WINDOW_MS (10 * 60 * 1000)
#define FAULT_LIMIT 5

enum timer_kind { T_EVERY, T_AFTER, T_AT };

struct timer {
    bool active;
    uint8_t kind;
    int id;
    int ref;
    int64_t interval;       /* ms of program time (every) */
    int64_t due;            /* program ms (every/after) or UTC ms (at) */
    bool due_valid;         /* at: computed against a valid clock */
    uint8_t hour, minute;
};

static struct {
    lua_State *L;
    enum vm_status status;
    const char *src;
    size_t src_len;
    char name[32];
    bool builtin;
    char error[160];

    size_t heap_used, heap_cap;
    uint64_t call_start, budget;
    bool killed;

    struct field params[VM_MAX_FIELDS], inputs[VM_MAX_FIELDS];
    unsigned nparams, ninputs;
    bool declared;
    const uint8_t *stored;  /* PARAMS record to apply on program{} */
    size_t stored_len;

    int on_start, on_input, on_param, on_time, on_state;
    struct lamp_state last_state;
    struct timer timers[MAX_TIMERS];
    int next_timer_id;
    int anim_ref;
    uint32_t anim_interval_us;
    uint64_t anim_last_us, anim_start_us;

    uint64_t print_window_us;
    unsigned print_count;

    uint32_t faults, restarts;
    int64_t fault_times[FAULT_LIMIT];
    int64_t retry_at_ms;
    unsigned backoff;
} vm;

/* ---- allocation and the CPU budget ---- */

struct heap {
    size_t used, cap;
};

static void *l_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    struct heap *h = ud;
    if (!ptr) {
        osize = 0;
    }
    if (nsize == 0) {
        free(ptr);
        h->used -= osize;
        return NULL;
    }
    if (nsize > osize && h->used - osize + nsize > h->cap) {
        return NULL;
    }
    void *p = realloc(ptr, nsize);
    if (p) {
        h->used = h->used - osize + nsize;
    }
    return p;
}

static struct heap main_heap;

static void hook(lua_State *L, lua_Debug *ar)
{
    (void)ar;
    if (vm.killed || hal_micros() - vm.call_start > vm.budget) {
        vm.killed = true;
        luaL_error(L, "CPU budget of %d ms exceeded", (int)(vm.budget / 1000));
    }
}

#ifdef VM_ASYNC_BUDGET
/*
 * On the device, Lua runs without a hook, because an active count hook sends
 * every VM instruction through luaG_traceexec. The platform's 1 kHz tick
 * calls vm_budget_tick(), which arms a count-1 hook once the running call
 * passes its deadline. lua_sethook is safe to call asynchronously (lua.c
 * does the same from its SIGINT handler).
 */
static lua_State *volatile watch_L;
static volatile uint32_t watch_deadline;    /* low 32 bits of hal_micros() */

void vm_budget_tick(uint32_t now_us)
{
    lua_State *L = watch_L;
    if (L && (int32_t)(now_us - watch_deadline) >= 0) {
        watch_L = NULL;
        lua_sethook(L, hook, LUA_MASKCOUNT, 1);
    }
}
#endif

/*
 * A Lua error outside any protected call (out of memory while the host
 * pushes arguments, say) calls the panic function, which would abort.
 * Every entry point that touches the state runs under GUARD, and a panic
 * jumps back there and drops the program.
 */
static jmp_buf *panic_jmp;

static int on_panic(lua_State *L)
{
    (void)L;
    if (panic_jmp) {
        longjmp(*panic_jmp, 1);
    }
    return 0;
}

static void panic_recover(void);

/* Run fn with panics caught. */
static void guarded(void (*fn)(void))
{
    jmp_buf jb;
    jmp_buf *prev = panic_jmp;
    panic_jmp = &jb;
    if (setjmp(jb) == 0) {
        fn();
    } else {
        panic_jmp = prev;
        panic_recover();
        return;
    }
    panic_jmp = prev;
}

/* t[k] = value on top of the stack, without metamethods, if global `name` is a table. */
static void set_global_field(lua_State *L, const char *name, const char *k)
{
    lua_rawgeti(L, LUA_REGISTRYINDEX, LUA_RIDX_GLOBALS);
    lua_pushstring(L, name);
    lua_rawget(L, -2);
    if (lua_istable(L, -1)) {
        lua_pushstring(L, k);
        lua_pushvalue(L, -4);
        lua_rawset(L, -3);
    }
    lua_pop(L, 3);
}

/* ---- sandbox replacements ---- */

static int finish_pcall(lua_State *L, int status, lua_KContext extra)
{
    if (vm.killed) {
        return lua_error(L);
    }
    if (status != LUA_OK && status != LUA_YIELD) {
        lua_pushboolean(L, 0);
        lua_pushvalue(L, -2);
        return 2;
    }
    return lua_gettop(L) - (int)extra;
}

static int sb_pcall(lua_State *L)
{
    luaL_checkany(L, 1);
    lua_pushboolean(L, 1);
    lua_insert(L, 1);
    int status = lua_pcallk(L, lua_gettop(L) - 2, LUA_MULTRET, 0, 0, finish_pcall);
    return finish_pcall(L, status, 0);
}

static int sb_xpcall(lua_State *L)
{
    int n = lua_gettop(L);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_pushboolean(L, 1);
    lua_pushvalue(L, 1);
    lua_rotate(L, 3, 2);
    int status = lua_pcallk(L, n - 2, LUA_MULTRET, 2, 2, finish_pcall);
    return finish_pcall(L, status, 2);
}

static int sb_resume(lua_State *L)
{
    int n = lua_gettop(L);
#ifdef VM_ASYNC_BUDGET
    /*
     * Hooks are per thread: tell the budget tick which thread is running,
     * and don't enter a coroutine once the budget is gone.
     */
    lua_State *co = lua_tothread(L, 1);
    if (vm.killed || hal_micros() - vm.call_start > vm.budget) {
        vm.killed = true;
        return luaL_error(L, "CPU budget of %d ms exceeded", (int)(vm.budget / 1000));
    }
    lua_State *outer = watch_L;
    if (co) {
        lua_sethook(co, NULL, 0, 0);    /* left armed by an earlier call */
        if (outer) {
            watch_L = co;
        }
    }
#endif
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, n, LUA_MULTRET);
#ifdef VM_ASYNC_BUDGET
    if (co && outer) {
        if (watch_L == co) {
            watch_L = outer;
        } else {
            /* The tick fired inside the coroutine: stop this thread too. */
            lua_sethook(L, hook, LUA_MASKCOUNT, 1);
        }
    }
#endif
    if (vm.killed) {
        return luaL_error(L, "CPU budget of %d ms exceeded", (int)(vm.budget / 1000));
    }
    return lua_gettop(L);
}

/*
 * setmetatable without finalizers: a __gc metamethod could run outside any
 * budgeted call (during a GC step from C, or while closing the state). Lua
 * only marks an object for finalization if __gc is present when the metatable
 * is set, so refusing it here is enough.
 */
static int sb_setmetatable(lua_State *L)
{
    if (lua_istable(L, 2) && lua_getfield(L, 2, "__gc") != LUA_TNIL) {
        return luaL_error(L, "__gc metamethods are not allowed");
    }
    lua_settop(L, 2);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, 2, 1);
    return 1;
}

/* string.find with plain matching only. */
static int sb_find(lua_State *L)
{
    size_t ls, lp;
    const char *s = luaL_checklstring(L, 1, &ls);
    const char *p = luaL_checklstring(L, 2, &lp);
    lua_Integer init = luaL_optinteger(L, 3, 1);
    if (init < 0) {
        init = (lua_Integer)ls + init + 1;
    }
    if (init < 1) {
        init = 1;
    }
    if ((size_t)init > ls + 1) {
        luaL_pushfail(L);
        return 1;
    }
    for (size_t i = (size_t)init - 1; i + lp <= ls; i++) {
        if (memcmp(s + i, p, lp) == 0) {
            lua_pushinteger(L, (lua_Integer)i + 1);
            lua_pushinteger(L, (lua_Integer)(i + lp));
            return 2;
        }
    }
    luaL_pushfail(L);
    return 1;
}

static int sb_print(lua_State *L)
{
    uint64_t now = hal_micros();
    if (now - vm.print_window_us > 1000000u) {
        vm.print_window_us = now;
        vm.print_count = 0;
    }
    if (vm.print_count++ >= PRINT_PER_SEC) {
        return 0;
    }
    int n = lua_gettop(L);      /* before luaL_buffinit, which may push a placeholder */
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    for (int i = 1; i <= n; i++) {
        if (i > 1) {
            luaL_addchar(&b, '\t');
        }
        luaL_tolstring(L, i, NULL);
        luaL_addvalue(&b);
    }
    luaL_pushresult(&b);
    log_printf("[%s] %.100s", vm.name, lua_tostring(L, -1));
    return 0;
}

/* ---- values ---- */

static void push_lval(lua_State *L, const struct lval *v)
{
    switch (v->type) {
    case V_FALSE:
        lua_pushboolean(L, 0);
        break;
    case V_TRUE:
        lua_pushboolean(L, 1);
        break;
    case V_INT:
        lua_pushinteger(L, (lua_Integer)v->i);
        break;
    case V_NUM:
        lua_pushnumber(L, (lua_Number)v->n);
        break;
    case V_STR:
        lua_pushstring(L, v->s);
        break;
    default:
        lua_pushnil(L);
        break;
    }
}

static void wr_lval(struct wr *w, const struct lval *v)
{
    switch (v->type) {
    case V_FALSE:
    case V_TRUE:
        wr_v_bool(w, v->type == V_TRUE);
        break;
    case V_INT:
        wr_v_int(w, v->i);
        break;
    case V_NUM:
        wr_v_num(w, v->n);
        break;
    case V_STR:
        wr_v_str(w, v->s);
        break;
    default:
        wr_v_nil(w);
        break;
    }
}

/* Validate a wire value against a field. Returns NULL and fills out, or an error. */
static const char *coerce(const struct field *f, const struct value *in, struct lval *out)
{
    static char err[96];
    memset(out, 0, sizeof(*out));
    switch (f->type) {
    case F_NUMBER:
    case F_INTEGER: {
        double d;
        if (in->type == V_INT) {
            d = (double)in->i;
        } else if (in->type == V_NUM) {
            d = in->n;
        } else {
            return "expected a number";
        }
        if (!isfinite(d)) {
            return "not a finite number";
        }
        if (f->type == F_INTEGER && d != floor(d)) {
            return "expected an integer";
        }
        if (f->type == F_NUMBER) {
            /* Compare as the program will see it. The bounds came from Lua numbers,
             * which are single precision, so a pushed 0.1 (double) is below a min
             * of 0.1 (0.1f widened) unless it's rounded the same way. */
            d = (double)(lua_Number)d;
        }
        if ((f->has_min && d < f->min) || (f->has_max && d > f->max)) {
            snprintf(err, sizeof(err), "out of range [%g, %g]", f->has_min ? f->min : -INFINITY,
                     f->has_max ? f->max : INFINITY);
            return err;
        }
        if (f->type == F_INTEGER) {
            out->type = V_INT;
            out->i = (int64_t)d;
        } else {
            out->type = V_NUM;
            out->n = d;
        }
        return NULL;
    }
    case F_BOOL:
        if (in->type != V_TRUE && in->type != V_FALSE) {
            return "expected true or false";
        }
        out->type = in->type;
        return NULL;
    case F_STRING:
        if (in->type != V_STR) {
            return "expected a string";
        }
        if (in->len > f->maxlen) {
            snprintf(err, sizeof(err), "longer than %u bytes", f->maxlen);
            return err;
        }
        out->type = V_STR;
        memcpy(out->s, in->s, in->len);
        out->s[in->len] = 0;
        return NULL;
    case F_ENUM:
        if (in->type != V_STR) {
            return "expected a string";
        }
        for (unsigned i = 0; i < f->nenum; i++) {
            if (strlen(f->enums[i]) == in->len && memcmp(f->enums[i], in->s, in->len) == 0) {
                out->type = V_STR;
                memcpy(out->s, in->s, in->len);
                out->s[in->len] = 0;
                return NULL;
            }
        }
        return "not one of the allowed values";
    }
    return "bad field";
}

static struct field *find_field(struct field *fs, unsigned n, const char *name)
{
    for (unsigned i = 0; i < n; i++) {
        if (strcmp(fs[i].name, name) == 0) {
            return &fs[i];
        }
    }
    return NULL;
}

/* ---- calling into the program ---- */

static void fault(const char *msg);

/* Calls the function on top of the stack (below its nargs args) with the budget. */
static bool call(int nargs, uint64_t budget)
{
    lua_State *L = vm.L;
    vm.call_start = hal_micros();
    vm.budget = budget;
    vm.killed = false;
#ifdef VM_ASYNC_BUDGET
    lua_sethook(L, NULL, 0, 0);
    watch_deadline = (uint32_t)(vm.call_start + budget);
    watch_L = L;
#endif
    int st = lua_pcall(L, nargs, 0, 0);
    /*
     * Outside a call the budget has already run out: any Lua code that runs
     * anyway (it shouldn't) is stopped by the hook.
     */
    vm.killed = true;
#ifdef VM_ASYNC_BUDGET
    watch_L = NULL;
    lua_sethook(L, hook, LUA_MASKCOUNT, 1);
#endif
    if (st != LUA_OK) {
        const char *m = lua_tostring(L, -1);
        char msg[160];
        snprintf(msg, sizeof(msg), "%s", m ? m : (st == LUA_ERRMEM ? "out of memory" : "error"));
        lua_pop(L, 1);
        fault(msg);
        return false;
    }
    return true;
}

static bool call_ref(int ref, int nargs)
{
    if (ref == LUA_NOREF || vm.status != VM_RUNNING) {
        lua_pop(vm.L, nargs);
        return true;
    }
    lua_rawgeti(vm.L, LUA_REGISTRYINDEX, ref);
    lua_insert(vm.L, -(nargs + 1));
    return call(nargs, BUDGET_CALL_US);
}

/* ---- Lua API: declaration ---- */

static bool valid_name(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n >= VM_NAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

static void lua_to_lval(lua_State *L, int idx, const struct field *f, struct lval *out, const char *what)
{
    struct value v = {0};
    switch (lua_type(L, idx)) {
    case LUA_TBOOLEAN:
        v.type = lua_toboolean(L, idx) ? V_TRUE : V_FALSE;
        break;
    case LUA_TNUMBER:
        if (lua_isinteger(L, idx)) {
            v.type = V_INT;
            v.i = lua_tointeger(L, idx);
        } else {
            v.type = V_NUM;
            v.n = lua_tonumber(L, idx);
        }
        break;
    case LUA_TSTRING: {
        size_t len;
        v.type = V_STR;
        v.s = lua_tolstring(L, idx, &len);
        v.len = (uint16_t)(len > 0xFFFF ? 0xFFFF : len);
        break;
    }
    default:
        luaL_error(L, "%s '%s': bad default", what, f->name);
    }
    const char *e = coerce(f, &v, out);
    if (e) {
        luaL_error(L, "%s '%s': default %s", what, f->name, e);
    }
}

static void parse_field(lua_State *L, int idx, struct field *f, const char *what)
{
    idx = lua_absindex(L, idx);
    const char *type;
    if (lua_type(L, idx) == LUA_TSTRING) {
        type = lua_tostring(L, idx);
    } else {
        luaL_checktype(L, idx, LUA_TTABLE);
        lua_rawgeti(L, idx, 1);
        type = lua_tostring(L, -1);
        lua_pop(L, 1);
        if (!type) {
            luaL_error(L, "%s '%s': first entry must be the type", what, f->name);
        }
    }
    static const char *const types[] = {"number", "integer", "bool", "string", "enum"};
    f->type = 0xFF;
    for (unsigned i = 0; i < 5; i++) {
        if (strcmp(type, types[i]) == 0) {
            f->type = (uint8_t)i;
        }
    }
    if (f->type == 0xFF) {
        luaL_error(L, "%s '%s': unknown type '%s'", what, f->name, type);
    }
    f->maxlen = VM_STR_MAX;
    if (lua_type(L, idx) != LUA_TTABLE) {
        return;
    }
    if (lua_getfield(L, idx, "min") == LUA_TNUMBER) {
        f->has_min = true;
        f->min = lua_tonumber(L, -1);
    }
    lua_pop(L, 1);
    if (lua_getfield(L, idx, "max") == LUA_TNUMBER) {
        f->has_max = true;
        f->max = lua_tonumber(L, -1);
    }
    lua_pop(L, 1);
    if (lua_getfield(L, idx, "maxlen") == LUA_TNUMBER) {
        lua_Integer m = lua_tointeger(L, -1);
        f->maxlen = (uint8_t)(m < 1 ? 1 : m > VM_STR_MAX ? VM_STR_MAX : m);
    }
    lua_pop(L, 1);
    if (f->type == F_ENUM) {
        if (lua_getfield(L, idx, "values") != LUA_TTABLE) {
            luaL_error(L, "%s '%s': enum needs values = {...}", what, f->name);
        }
        for (int i = 1; i <= VM_ENUM_MAX; i++) {
            if (lua_rawgeti(L, -1, i) != LUA_TSTRING) {
                lua_pop(L, 1);
                break;
            }
            const char *s = lua_tostring(L, -1);
            if (!valid_name(s)) {
                luaL_error(L, "%s '%s': bad enum value", what, f->name);
            }
            strcpy(f->enums[f->nenum++], s);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        if (f->nenum == 0) {
            luaL_error(L, "%s '%s': enum needs values", what, f->name);
        }
    }
    if (lua_getfield(L, idx, "default") != LUA_TNIL) {
        lua_to_lval(L, -1, f, &f->def, what);
        f->has_def = true;
    }
    lua_pop(L, 1);
}

static int cmp_field(const void *a, const void *b)
{
    return strcmp(((const struct field *)a)->name, ((const struct field *)b)->name);
}

static unsigned parse_fields(lua_State *L, int spec, const char *key, struct field *fs, const char *what)
{
    unsigned n = 0;
    if (lua_getfield(L, spec, key) == LUA_TNIL) {
        lua_pop(L, 1);
        return 0;
    }
    luaL_checktype(L, -1, LUA_TTABLE);
    int t = lua_gettop(L);
    lua_pushnil(L);
    while (lua_next(L, t)) {
        const char *name = lua_type(L, -2) == LUA_TSTRING ? lua_tostring(L, -2) : NULL;
        if (!name || !valid_name(name)) {
            luaL_error(L, "%s names must be identifiers", what);
        }
        if (n >= VM_MAX_FIELDS) {
            luaL_error(L, "at most %d %s", VM_MAX_FIELDS, key);
        }
        struct field *f = &fs[n++];
        memset(f, 0, sizeof(*f));
        strcpy(f->name, name);
        parse_field(L, -1, f, what);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    qsort(fs, n, sizeof(*fs), cmp_field);
    return n;
}

/* Apply stored values from a PARAMS record: str8 program name, then a map. */
static void apply_stored(void)
{
    for (unsigned i = 0; i < vm.nparams; i++) {
        vm.params[i].cur = vm.params[i].def;
    }
    for (unsigned i = 0; i < vm.ninputs; i++) {
        vm.inputs[i].cur = vm.inputs[i].def;
    }
    if (!vm.stored) {
        return;
    }
    struct rd r;
    rd_init(&r, vm.stored, vm.stored_len);
    char prog[32];
    if (!rd_str8(&r, prog, sizeof(prog)) || strcmp(prog, vm.name) != 0) {
        return;
    }
    unsigned count = rd_u8(&r);
    for (unsigned i = 0; i < count && !r.err; i++) {
        char name[VM_NAME_MAX];
        struct value v = {0};
        if (!rd_str8(&r, name, sizeof(name)) || !rd_value(&r, &v)) {
            break;
        }
        struct field *f = find_field(vm.params, vm.nparams, name);
        struct lval lv;
        if (f && !coerce(f, &v, &lv)) {
            f->cur = lv;
        }
    }
}

static void sync_table(lua_State *L, const char *global, struct field *fs, unsigned n)
{
    lua_getglobal(L, global);
    for (unsigned i = 0; i < n; i++) {
        push_lval(L, &fs[i].cur);
        lua_setfield(L, -2, fs[i].name);
    }
    lua_pop(L, 1);
}

static int l_program(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    if (vm.declared) {
        return luaL_error(L, "program{} may only be called once");
    }
    if (lua_getfield(L, 1, "name") == LUA_TSTRING) {
        const char *n = lua_tostring(L, -1);
        if (!vm.builtin && n[0]) {
            snprintf(vm.name, sizeof(vm.name), "%s", n);
        }
    }
    lua_pop(L, 1);
    vm.nparams = parse_fields(L, 1, "params", vm.params, "param");
    vm.ninputs = parse_fields(L, 1, "inputs", vm.inputs, "input");
    vm.declared = true;
    apply_stored();
    sync_table(L, "params", vm.params, vm.nparams);
    sync_table(L, "inputs", vm.inputs, vm.ninputs);
    return 0;
}

/* ---- Lua API: events and timers ---- */

static int set_ref(lua_State *L, int *ref, int idx)
{
    luaL_unref(L, LUA_REGISTRYINDEX, *ref);
    lua_pushvalue(L, idx);
    *ref = luaL_ref(L, LUA_REGISTRYINDEX);
    return 0;
}

static int l_on(lua_State *L)
{
    const char *ev = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (strcmp(ev, "start") == 0) {
        return set_ref(L, &vm.on_start, 2);
    } else if (strcmp(ev, "input") == 0) {
        return set_ref(L, &vm.on_input, 2);
    } else if (strcmp(ev, "param") == 0) {
        return set_ref(L, &vm.on_param, 2);
    } else if (strcmp(ev, "time") == 0) {
        return set_ref(L, &vm.on_time, 2);
    } else if (strcmp(ev, "state") == 0) {
        return set_ref(L, &vm.on_state, 2);
    }
    return luaL_error(L, "unknown event '%s' (start, input, param, time, state)", ev);
}

static void push_device_state(lua_State *L, struct lamp_state state)
{
    lua_createtable(L, 0, 7);
    lua_pushstring(L, lamp_phase_name(state));
    lua_setfield(L, -2, "phase");
    lua_pushstring(L, lamp_wifi_state_name(state.wifi));
    lua_setfield(L, -2, "wifi");
    lua_pushboolean(L, state.provisioned);
    lua_setfield(L, -2, "provisioned");
    lua_pushboolean(L, state.provisioning);
    lua_setfield(L, -2, "provisioning");
    lua_pushboolean(L, state.wifi_configured);
    lua_setfield(L, -2, "wifi_configured");
    lua_pushboolean(L, state.time_valid);
    lua_setfield(L, -2, "time_valid");
    lua_pushboolean(L, state.preview);
    lua_setfield(L, -2, "preview");
}

static int l_device_state(lua_State *L)
{
    push_device_state(L, lamp_get_state());
    return 1;
}

static struct timer *new_timer(lua_State *L, int fn_idx)
{
    luaL_checktype(L, fn_idx, LUA_TFUNCTION);
    for (unsigned i = 0; i < MAX_TIMERS; i++) {
        struct timer *t = &vm.timers[i];
        if (!t->active) {
            memset(t, 0, sizeof(*t));
            t->active = true;
            t->id = ++vm.next_timer_id;
            lua_pushvalue(L, fn_idx);
            t->ref = luaL_ref(L, LUA_REGISTRYINDEX);
            return t;
        }
    }
    luaL_error(L, "at most %d timers", MAX_TIMERS);
    return NULL;
}

static int64_t seconds_arg(lua_State *L, int idx, double min)
{
    double s = luaL_checknumber(L, idx);
    if (!(s >= min) || s > 365.0 * 86400.0) {
        luaL_error(L, "bad interval %f", s);
    }
    return (int64_t)(s * 1000.0);
}

static int l_every(lua_State *L)
{
    int64_t ms = seconds_arg(L, 1, 0.02);
    struct timer *t = new_timer(L, 2);
    t->kind = T_EVERY;
    t->interval = ms;
    t->due = ptime_ms() + ms;
    lua_pushinteger(L, t->id);
    return 1;
}

static int l_after(lua_State *L)
{
    int64_t ms = seconds_arg(L, 1, 0);
    struct timer *t = new_timer(L, 2);
    t->kind = T_AFTER;
    t->due = ptime_ms() + ms;
    lua_pushinteger(L, t->id);
    return 1;
}

/* Next UTC ms at local hour:minute after now_utc. */
static int64_t next_local(int64_t now_utc, int hour, int minute)
{
    time_t now = (time_t)(now_utc / 1000);
    struct tm tm;
    localtime_r(&now, &tm);
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    for (int i = 0; i < 3 && (int64_t)t * 1000 <= now_utc; i++) {
        localtime_r(&now, &tm);
        tm.tm_mday += i + 1;
        tm.tm_hour = hour;
        tm.tm_min = minute;
        tm.tm_sec = 0;
        tm.tm_isdst = -1;
        t = mktime(&tm);
    }
    return (int64_t)t * 1000;
}

static void schedule_at(struct timer *t)
{
    t->due_valid = ptime_utc_valid();
    if (t->due_valid) {
        t->due = next_local(ptime_utc_ms(), t->hour, t->minute);
    }
}

static int l_at(lua_State *L)
{
    const char *s = luaL_checkstring(L, 1);
    int h, m;
    char extra;
    if (sscanf(s, "%d:%d%c", &h, &m, &extra) != 2 || h < 0 || h > 23 || m < 0 || m > 59) {
        return luaL_error(L, "at() wants \"HH:MM\"");
    }
    struct timer *t = new_timer(L, 2);
    t->kind = T_AT;
    t->hour = (uint8_t)h;
    t->minute = (uint8_t)m;
    schedule_at(t);
    lua_pushinteger(L, t->id);
    return 1;
}

static void free_timer(lua_State *L, struct timer *t)
{
    luaL_unref(L, LUA_REGISTRYINDEX, t->ref);
    t->active = false;
}

static int l_cancel(lua_State *L)
{
    lua_Integer id = luaL_checkinteger(L, 1);
    for (unsigned i = 0; i < MAX_TIMERS; i++) {
        if (vm.timers[i].active && vm.timers[i].id == id) {
            free_timer(L, &vm.timers[i]);
        }
    }
    return 0;
}

static int l_animate(lua_State *L)
{
    double fps = luaL_checknumber(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (!(fps > 0)) {
        return luaL_error(L, "fps must be positive");
    }
    if (fps > MAX_ANIM_FPS) {
        fps = MAX_ANIM_FPS;
    }
    set_ref(L, &vm.anim_ref, 2);
    vm.anim_interval_us = (uint32_t)(1e6 / fps);
    vm.anim_start_us = vm.anim_last_us = hal_micros();
    return 0;
}

static int l_stop_animation(lua_State *L)
{
    luaL_unref(L, LUA_REGISTRYINDEX, vm.anim_ref);
    vm.anim_ref = LUA_NOREF;
    return 0;
}

/* ---- Lua API: light ---- */

static void check_color(lua_State *L, int idx, float c[CHANNELS])
{
    luaL_checktype(L, idx, LUA_TTABLE);
    for (int i = 0; i < CHANNELS; i++) {
        lua_rawgeti(L, idx, i + 1);
        c[i] = (float)luaL_optnumber(L, -1, 0);
        lua_pop(L, 1);
    }
}

/* Calls fn(zone_index) for a zone id, a zone table or an array of either. */
static void each_zone(lua_State *L, int idx, void (*fn)(unsigned, void *), void *ctx)
{
    idx = lua_absindex(L, idx);
    if (lua_isinteger(L, idx)) {
        lua_Integer id = lua_tointeger(L, idx);
        if (id < 1 || id > ZONE_COUNT) {
            luaL_error(L, "zone id %d out of range", (int)id);
        }
        fn((unsigned)(id - 1), ctx);
        return;
    }
    luaL_checktype(L, idx, LUA_TTABLE);
    if (lua_getfield(L, idx, "id") == LUA_TNUMBER) {
        lua_Integer id = lua_tointeger(L, -1);
        lua_pop(L, 1);
        if (id < 1 || id > ZONE_COUNT) {
            luaL_error(L, "zone id %d out of range", (int)id);
        }
        fn((unsigned)(id - 1), ctx);
        return;
    }
    lua_pop(L, 1);
    lua_Integer n = (lua_Integer)lua_rawlen(L, idx);
    for (lua_Integer i = 1; i <= n && i <= ZONE_COUNT * 4; i++) {
        lua_rawgeti(L, idx, i);
        each_zone(L, -1, fn, ctx);
        lua_pop(L, 1);
    }
}

struct fade_ctx {
    float c[CHANNELS];
    int64_t dur;
};

static void do_fade(unsigned z, void *p)
{
    struct fade_ctx *f = p;
    engine_fade(z, f->c, f->dur);
}

static int l_fade(lua_State *L)
{
    struct fade_ctx f;
    check_color(L, 2, f.c);
    f.dur = seconds_arg(L, 3, 0);
    each_zone(L, 1, do_fade, &f);
    return 0;
}

static int l_set(lua_State *L)
{
    struct fade_ctx f;
    check_color(L, 2, f.c);
    f.dur = 0;
    each_zone(L, 1, do_fade, &f);
    return 0;
}

static int l_get(lua_State *L)
{
    unsigned zone = ZONE_COUNT;
    if (lua_isinteger(L, 1)) {
        zone = (unsigned)(lua_tointeger(L, 1) - 1);
    } else if (lua_istable(L, 1) && lua_getfield(L, 1, "id") == LUA_TNUMBER) {
        zone = (unsigned)(lua_tointeger(L, -1) - 1);
    }
    if (zone >= ZONE_COUNT) {
        return luaL_error(L, "get() wants a zone");
    }
    float c[CHANNELS];
    engine_get(zone, c);
    lua_createtable(L, CHANNELS, 0);
    for (int i = 0; i < CHANNELS; i++) {
        lua_pushnumber(L, c[i]);
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

static int l_level(lua_State *L)
{
    float level = (float)luaL_checknumber(L, 1);
    int64_t dur = lua_isnoneornil(L, 2) ? 0 : seconds_arg(L, 2, 0);
    engine_level(level, dur);
    return 0;
}

/* ---- Lua API: time, sun, location ---- */

static int l_time_utc(lua_State *L)
{
    if (!ptime_utc_valid()) {
        lua_pushnil(L);
    } else {
        lua_pushinteger(L, ptime_utc_ms());
    }
    return 1;
}

static int l_time_valid(lua_State *L)
{
    lua_pushboolean(L, ptime_utc_valid());
    return 1;
}

static int l_time_uptime(lua_State *L)
{
    lua_pushinteger(L, ptime_ms());
    return 1;
}

static int l_time_localtime(lua_State *L)
{
    int64_t ms;
    if (lua_isnoneornil(L, 1)) {
        if (!ptime_utc_valid()) {
            lua_pushnil(L);
            return 1;
        }
        ms = ptime_utc_ms();
    } else {
        ms = luaL_checkinteger(L, 1);
    }
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    lua_createtable(L, 0, 9);
    struct {
        const char *k;
        int v;
    } f[] = {{"year", tm.tm_year + 1900}, {"month", tm.tm_mon + 1}, {"day", tm.tm_mday},
             {"hour", tm.tm_hour},        {"min", tm.tm_min},       {"sec", tm.tm_sec},
             {"wday", tm.tm_wday + 1},    {"yday", tm.tm_yday + 1}};
    for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
        lua_pushinteger(L, f[i].v);
        lua_setfield(L, -2, f[i].k);
    }
    lua_pushboolean(L, tm.tm_isdst > 0);
    lua_setfield(L, -2, "dst");
    return 1;
}

static int field_int(lua_State *L, const char *k, int def)
{
    int v = def;
    if (lua_getfield(L, 1, k) == LUA_TNUMBER) {
        v = (int)lua_tointeger(L, -1);
    }
    lua_pop(L, 1);
    return v;
}

static int l_time_mktime(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    struct tm tm = {0};
    tm.tm_year = field_int(L, "year", 1970) - 1900;
    tm.tm_mon = field_int(L, "month", 1) - 1;
    tm.tm_mday = field_int(L, "day", 1);
    tm.tm_hour = field_int(L, "hour", 12);
    tm.tm_min = field_int(L, "min", 0);
    tm.tm_sec = field_int(L, "sec", 0);
    tm.tm_isdst = -1;
    lua_pushinteger(L, (lua_Integer)mktime(&tm) * 1000);
    return 1;
}

static int l_sun_position(lua_State *L)
{
    double lat = luaL_checknumber(L, 1), lon = luaL_checknumber(L, 2);
    int64_t t = luaL_checkinteger(L, 3);
    double el, az;
    sun_position(lat, lon, t, &el, &az);
    lua_pushnumber(L, (lua_Number)el);
    lua_pushnumber(L, (lua_Number)az);
    return 2;
}

static int l_sun_noon(lua_State *L)
{
    double lat = luaL_checknumber(L, 1), lon = luaL_checknumber(L, 2);
    int64_t t = luaL_checkinteger(L, 3);
    lua_pushinteger(L, sun_noon(lat, lon, t));
    return 1;
}

static int l_sun_times(lua_State *L)
{
    double lat = luaL_checknumber(L, 1), lon = luaL_checknumber(L, 2);
    int64_t t = luaL_checkinteger(L, 3);
    static const struct {
        const char *k;
        double el;
        bool rising;
    } ev[] = {
        {"astronomical_dawn", SUN_ASTRONOMICAL, true}, {"nautical_dawn", SUN_NAUTICAL, true},
        {"dawn", SUN_CIVIL, true},                     {"sunrise", SUN_RISE_SET, true},
        {"sunset", SUN_RISE_SET, false},               {"dusk", SUN_CIVIL, false},
        {"nautical_dusk", SUN_NAUTICAL, false},        {"astronomical_dusk", SUN_ASTRONOMICAL, false},
    };
    lua_createtable(L, 0, 9);
    for (unsigned i = 0; i < sizeof(ev) / sizeof(ev[0]); i++) {
        int64_t out;
        if (sun_crossing(lat, lon, t, ev[i].el, ev[i].rising, &out)) {
            lua_pushinteger(L, out);
            lua_setfield(L, -2, ev[i].k);
        }
    }
    lua_pushinteger(L, sun_noon(lat, lon, t));
    lua_setfield(L, -2, "noon");
    return 1;
}

static int l_sun_crossing(lua_State *L)
{
    double lat = luaL_checknumber(L, 1), lon = luaL_checknumber(L, 2);
    int64_t t = luaL_checkinteger(L, 3);
    double el = luaL_checknumber(L, 4);
    bool rising = lua_toboolean(L, 5);
    int64_t out;
    if (sun_crossing(lat, lon, t, el, rising, &out)) {
        lua_pushinteger(L, out);
    } else {
        lua_pushnil(L);
    }
    return 1;
}

/* Provided by the lamp core. */
bool lamp_location(double *lat, double *lon);

static int l_location(lua_State *L)
{
    double lat, lon;
    if (!lamp_location(&lat, &lon)) {
        return 0;
    }
    lua_pushnumber(L, (lua_Number)lat);
    lua_pushnumber(L, (lua_Number)lon);
    return 2;
}

/* ---- state setup ---- */

static void push_zones(lua_State *L)
{
    lua_createtable(L, 0, 5);           /* zones */
    lua_createtable(L, ZONE_COUNT, 0);  /* zones.all */
    static const char *const chains[] = {"front", "outer", "back"};
    int group[3];
    for (int c = 0; c < 3; c++) {
        lua_newtable(L);
        group[c] = lua_gettop(L);
    }
    int all = lua_gettop(L) - 3;
    unsigned counts[3] = {0, 0, 0};
    for (unsigned z = 0; z < ZONE_COUNT; z++) {
        const struct zone_info *zi = &zones[z];
        lua_createtable(L, 0, 7);
        lua_pushinteger(L, z + 1);
        lua_setfield(L, -2, "id");
        lua_pushstring(L, chains[zi->chain]);
        lua_setfield(L, -2, "chain");
        lua_pushinteger(L, zi->index + 1);
        lua_setfield(L, -2, "index");
        lua_pushnumber(L, zi->angle);
        lua_setfield(L, -2, "angle");
        lua_pushnumber(L, zi->radius);
        lua_setfield(L, -2, "radius");
        lua_pushnumber(L, zi->x);
        lua_setfield(L, -2, "x");
        lua_pushnumber(L, zi->y);
        lua_setfield(L, -2, "y");
        lua_pushvalue(L, -1);
        lua_rawseti(L, group[zi->chain], (lua_Integer)++counts[zi->chain]);
        lua_rawseti(L, all, (lua_Integer)z + 1);
    }
    for (int c = 2; c >= 0; c--) {
        lua_setfield(L, all - 1, chains[c]);
    }
    lua_setfield(L, -2, "all");
    lua_pushinteger(L, ZONE_COUNT);
    lua_setfield(L, -2, "count");
}

static void set_funcs(lua_State *L, const char *table, const luaL_Reg *fns)
{
    if (table) {
        lua_newtable(L);
        luaL_setfuncs(L, fns, 0);
        lua_setglobal(L, table);
    } else {
        lua_pushglobaltable(L);
        luaL_setfuncs(L, fns, 0);
        lua_pop(L, 1);
    }
}

static void open_sandbox(lua_State *L)
{
    static const luaL_Reg libs[] = {
        {LUA_GNAME, luaopen_base},          {LUA_TABLIBNAME, luaopen_table},
        {LUA_STRLIBNAME, luaopen_string},   {LUA_MATHLIBNAME, luaopen_math},
        {LUA_UTF8LIBNAME, luaopen_utf8},    {LUA_COLIBNAME, luaopen_coroutine},
    };
    for (unsigned i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
        luaL_requiref(L, libs[i].name, libs[i].func, 1);
        lua_pop(L, 1);
    }

    /* Remove whatever reaches outside the sandbox or loads code. */
    static const char *const banned[] = {"dofile", "loadfile", "load", "require", "collectgarbage", NULL};
    for (int i = 0; banned[i]; i++) {
        lua_pushnil(L);
        lua_setglobal(L, banned[i]);
    }
    lua_getglobal(L, "string");
    static const char *const strban[] = {"dump", "match", "gmatch", "gsub", NULL};
    for (int i = 0; strban[i]; i++) {
        lua_pushnil(L);
        lua_setfield(L, -2, strban[i]);
    }
    lua_pushcfunction(L, sb_find);
    lua_setfield(L, -2, "find");
    lua_pop(L, 1);

    lua_getglobal(L, "setmetatable");
    lua_pushcclosure(L, sb_setmetatable, 1);
    lua_setglobal(L, "setmetatable");

    lua_getglobal(L, "coroutine");
    lua_getfield(L, -1, "resume");
    lua_pushcclosure(L, sb_resume, 1);
    lua_setfield(L, -2, "resume");
    lua_pop(L, 1);

    static const luaL_Reg base[] = {
        {"pcall", sb_pcall},
        {"xpcall", sb_xpcall},
        {"print", sb_print},
        {"program", l_program},
        {"on", l_on},
        {"every", l_every},
        {"after", l_after},
        {"at", l_at},
        {"cancel", l_cancel},
        {"animate", l_animate},
        {"stop_animation", l_stop_animation},
        {"fade", l_fade},
        {"set", l_set},
        {"get", l_get},
        {"level", l_level},
        {"location", l_location},
        {NULL, NULL},
    };
    set_funcs(L, NULL, base);
    static const luaL_Reg time_fns[] = {
        {"utc", l_time_utc},           {"valid", l_time_valid}, {"uptime", l_time_uptime},
        {"localtime", l_time_localtime}, {"mktime", l_time_mktime}, {NULL, NULL},
    };
    set_funcs(L, "time", time_fns);
    static const luaL_Reg device_fns[] = {{"state", l_device_state}, {NULL, NULL}};
    set_funcs(L, "device", device_fns);
    static const luaL_Reg sun_fns[] = {
        {"position", l_sun_position}, {"times", l_sun_times}, {"crossing", l_sun_crossing},
        {"noon", l_sun_noon}, {NULL, NULL},
    };
    set_funcs(L, "sun", sun_fns);
    push_zones(L);
    lua_setglobal(L, "zones");
    lua_newtable(L);
    lua_setglobal(L, "params");
    lua_newtable(L);
    lua_setglobal(L, "inputs");
}

static void close_state(void)
{
    if (vm.L) {
        vm.killed = true;
#ifdef VM_ASYNC_BUDGET
        watch_L = NULL;
#endif
        lua_close(vm.L);
        vm.L = NULL;
    }
    vm.on_start = vm.on_input = vm.on_param = vm.on_time = vm.on_state = LUA_NOREF;
    vm.anim_ref = LUA_NOREF;
    memset(vm.timers, 0, sizeof(vm.timers));
}

static lua_State *new_state(struct heap *h, size_t cap)
{
    h->used = 0;
    h->cap = cap;
    lua_State *L = lua_newstate(l_alloc, h);
    if (L) {
        lua_setwarnf(L, NULL, NULL);
        lua_atpanic(L, on_panic);
#ifdef VM_ASYNC_BUDGET
        lua_sethook(L, hook, LUA_MASKCOUNT, 1);     /* stopped until call() */
#else
        lua_sethook(L, hook, LUA_MASKCOUNT, HOOK_COUNT);
#endif
    }
    return L;
}

bool vm_check(const char *src, size_t len, char *err, size_t errcap)
{
    struct heap h;
    lua_State *L = new_state(&h, VM_HEAP_CAP);
    if (!L) {
        snprintf(err, errcap, "out of memory");
        return false;
    }
    bool ok = luaL_loadbufferx(L, src, len, "=program", "t") == LUA_OK;
    if (!ok) {
        snprintf(err, errcap, "%s", lua_tostring(L, -1));
    }
    lua_close(L);
    return ok;
}

static void fault(const char *msg)
{
    snprintf(vm.error, sizeof(vm.error), "%s", msg);
    log_printf("[%s] error: %s", vm.name, msg);
    vm.status = VM_FAULTED;
    vm.faults++;
    int64_t now = ptime_ms();
    memmove(&vm.fault_times[1], &vm.fault_times[0], sizeof(vm.fault_times) - sizeof(vm.fault_times[0]));
    vm.fault_times[0] = now;
    if (vm.backoff < 6) {
        vm.backoff++;
    }
    vm.retry_at_ms = (int64_t)(hal_micros() / 1000) + (1000LL << (vm.backoff - 1));
}

static void panic_recover(void)
{
    /* The state may be inconsistent: drop it without running anything else in it. */
    lua_State *L = vm.L;
    vm.L = NULL;
#ifdef VM_ASYNC_BUDGET
    watch_L = NULL;
#endif
    fault("internal error outside a protected call (out of memory?)");
    if (L) {
        lua_close(L);
    }
}

static void run_program_body(void)
{
    close_state();
    vm.status = VM_FAULTED;
    vm.declared = false;
    vm.nparams = vm.ninputs = 0;
    vm.anim_ref = LUA_NOREF;
    vm.L = new_state(&main_heap, VM_HEAP_CAP);
    if (!vm.L) {
        fault("out of memory");
        return;
    }
    lua_State *L = vm.L;
    vm.status = VM_RUNNING;
    vm.restarts++;
    engine_level(1, 0);

    vm.call_start = hal_micros();
    vm.budget = BUDGET_START_US;
    vm.killed = false;
    open_sandbox(L);
    if (luaL_loadbufferx(L, (const char *)prelude_lua, sizeof(prelude_lua), "=prelude", "t") != LUA_OK) {
        fault(lua_tostring(L, -1));
        return;
    }
    if (!call(0, BUDGET_START_US)) {
        return;
    }
    if (luaL_loadbufferx(L, vm.src, vm.src_len, vm.builtin ? "=builtin" : "=program", "t") != LUA_OK) {
        fault(lua_tostring(L, -1));
        return;
    }
    if (!call(0, BUDGET_START_US)) {
        return;
    }
    if (!vm.declared) {
        apply_stored();
    }
    log_printf("[%s] started", vm.name);
    vm.last_state = lamp_get_state();
    if (vm.on_start != LUA_NOREF) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, vm.on_start);
        call(0, BUDGET_START_US);
    }
}

static void run_program(void)
{
    guarded(run_program_body);
}

void vm_start(const char *src, size_t len, const char *name, bool builtin,
              const uint8_t *params, size_t params_len)
{
    vm.src = src;
    vm.src_len = len;
    snprintf(vm.name, sizeof(vm.name), "%s", name);
    vm.builtin = builtin;
    vm.stored = params;
    vm.stored_len = params_len;
    vm.backoff = 0;
    memset(vm.fault_times, 0, sizeof(vm.fault_times));
    run_program();
}

/* Keep the current param values across a restart of the same program. */
static void snapshot_params(void)
{
    static uint8_t buf[4096];
    if (vm.declared) {
        size_t n = vm_params_encode(buf, sizeof(buf));
        if (n) {
            vm.stored = buf;
            vm.stored_len = n;
        }
    }
}

void vm_restart(void)
{
    if (vm.src) {
        snapshot_params();
        vm.backoff = 0;
        run_program();
    }
}

void vm_stop(void)
{
    close_state();
    vm.status = VM_STOPPED;
}

static void tick_body(void)
{
    if (vm.status == VM_FAULTED) {
        /*
         * Free a faulted program's memory now rather than at its restart,
         * so a memory hog can't starve the check of the next upload. The
         * lights hold their last targets meanwhile.
         */
        if (vm.L) {
            close_state();
        }
        if (!vm.src) {
            return;
        }
        /* Too many faults recently: let the core fall back. */
        int64_t now = ptime_ms();
        if (!vm.builtin && vm.fault_times[FAULT_LIMIT - 1] &&
            now - vm.fault_times[FAULT_LIMIT - 1] < FAULT_WINDOW_MS) {
            log_printf("[%s] %d faults in %d minutes, falling back", vm.name, FAULT_LIMIT,
                       FAULT_WINDOW_MS / 60000);
            lamp_program_failed();
            return;
        }
        if ((int64_t)(hal_micros() / 1000) < vm.retry_at_ms) {
            return;
        }
        log_printf("[%s] restarting", vm.name);
        snapshot_params();
        run_program();
        return;
    }
    if (vm.status != VM_RUNNING) {
        return;
    }
    lua_State *L = vm.L;

    if (vm.on_state != LUA_NOREF) {
        struct lamp_state state = lamp_get_state();
        struct lamp_state old = vm.last_state;
        if (state.wifi != old.wifi || state.provisioned != old.provisioned ||
            state.provisioning != old.provisioning || state.wifi_configured != old.wifi_configured ||
            state.time_valid != old.time_valid || state.preview != old.preview) {
            vm.last_state = state;
            push_device_state(L, state);
            call_ref(vm.on_state, 1);
        }
    }

    /* Coalesced mailbox deliveries: latest value, once per tick. */
    for (unsigned i = 0; i < vm.ninputs && vm.status == VM_RUNNING; i++) {
        struct field *f = &vm.inputs[i];
        if (!f->dirty) {
            continue;
        }
        f->dirty = false;
        push_lval(L, &f->cur);
        set_global_field(L, "inputs", f->name);
        lua_pushstring(L, f->name);
        push_lval(L, &f->cur);
        call_ref(vm.on_input, 2);
    }

    int64_t now = ptime_ms();
    for (unsigned i = 0; i < MAX_TIMERS && vm.status == VM_RUNNING; i++) {
        struct timer *t = &vm.timers[i];
        if (!t->active) {
            continue;
        }
        bool due;
        if (t->kind == T_AT) {
            if (!t->due_valid) {
                schedule_at(t);
            }
            due = t->due_valid && ptime_utc_ms() >= t->due;
        } else {
            due = now >= t->due;
        }
        if (!due) {
            continue;
        }
        int ref = t->ref;
        int id = t->id;
        if (t->kind == T_EVERY) {
            t->due += t->interval;
            if (t->due <= now) {
                t->due = now + t->interval;
            }
        } else if (t->kind == T_AT) {
            schedule_at(t);
            if (t->due <= ptime_utc_ms()) {
                t->due = ptime_utc_ms() + 60000;
            }
        } else {
            t->active = false;      /* unref after the call */
        }
        lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
        if (t->kind == T_AFTER) {
            luaL_unref(L, LUA_REGISTRYINDEX, ref);
        }
        if (t->kind == T_AT || t->kind == T_EVERY) {
            lua_pushinteger(L, ptime_utc_valid() ? ptime_utc_ms() : 0);
            call(1, BUDGET_CALL_US);
        } else {
            call(0, BUDGET_CALL_US);
        }
        (void)id;
    }

    if (vm.status == VM_RUNNING && vm.anim_ref != LUA_NOREF) {
        uint64_t us = hal_micros();
        if (us - vm.anim_last_us >= vm.anim_interval_us) {
            float dt = (float)(us - vm.anim_last_us) / 1e6f;
            vm.anim_last_us = us;
            float t = (float)((us - vm.anim_start_us) % 86400000000ULL) / 1e6f;
            lua_rawgeti(L, LUA_REGISTRYINDEX, vm.anim_ref);
            lua_pushnumber(L, t);
            lua_pushnumber(L, dt);
            call(2, BUDGET_CALL_US);
        }
    }
    if (vm.status == VM_RUNNING) {
        vm.backoff = 0;
    }
}

void vm_tick(void)
{
    guarded(tick_body);
}

const char *vm_push(const char *name, const struct value *v)
{
    if (vm.status != VM_RUNNING) {
        return "program not running";
    }
    struct field *f = find_field(vm.inputs, vm.ninputs, name);
    if (!f) {
        return "no such input";
    }
    struct lval lv;
    const char *e = coerce(f, v, &lv);
    if (e) {
        return e;
    }
    f->cur = lv;
    f->dirty = true;
    return NULL;
}

static struct field *param_changed;

static void param_body(void)
{
    struct field *f = param_changed;
    push_lval(vm.L, &f->cur);
    set_global_field(vm.L, "params", f->name);
    lua_pushstring(vm.L, f->name);
    push_lval(vm.L, &f->cur);
    call_ref(vm.on_param, 2);
}

const char *vm_param_set(const char *name, const struct value *v)
{
    struct field *f = find_field(vm.params, vm.nparams, name);
    if (!f) {
        return "no such param";
    }
    struct lval lv;
    const char *e = coerce(f, v, &lv);
    if (e) {
        return e;
    }
    f->cur = lv;
    lamp_params_changed();
    if (vm.status == VM_RUNNING) {
        param_changed = f;
        guarded(param_body);
    }
    return NULL;
}

size_t vm_params_encode(uint8_t *out, size_t cap)
{
    struct wr w;
    wr_init(&w, out, cap);
    wr_str8(&w, vm.name);
    vm_write_params(&w);
    return w.err ? 0 : w.pos;
}

static void spec_string(const struct field *f, char *out, size_t cap)
{
    static const char *const types[] = {"number", "integer", "bool", "string", "enum"};
    size_t n = (size_t)snprintf(out, cap, "%s", types[f->type]);
    if (f->has_min && n < cap) {
        n += (size_t)snprintf(out + n, cap - n, " min=%g", f->min);
    }
    if (f->has_max && n < cap) {
        n += (size_t)snprintf(out + n, cap - n, " max=%g", f->max);
    }
    if (f->type == F_STRING && n < cap) {
        n += (size_t)snprintf(out + n, cap - n, " maxlen=%u", f->maxlen);
    }
    for (unsigned i = 0; i < f->nenum && n < cap; i++) {
        n += (size_t)snprintf(out + n, cap - n, "%s%s", i ? "|" : " values=", f->enums[i]);
    }
    if (f->has_def && n < cap) {
        const struct lval *d = &f->def;
        switch (d->type) {
        case V_TRUE:
        case V_FALSE:
            snprintf(out + n, cap - n, " default=%s", d->type == V_TRUE ? "true" : "false");
            break;
        case V_INT:
            snprintf(out + n, cap - n, " default=%lld", (long long)d->i);
            break;
        case V_NUM:
            snprintf(out + n, cap - n, " default=%g", d->n);
            break;
        case V_STR:
            snprintf(out + n, cap - n, " default=%s", d->s);
            break;
        }
    }
}

static void write_specs(struct wr *w, const struct field *fs, unsigned n)
{
    wr_u8(w, (uint8_t)n);
    for (unsigned i = 0; i < n; i++) {
        char spec[200];
        spec_string(&fs[i], spec, sizeof(spec));
        wr_str8(w, fs[i].name);
        wr_v_str(w, spec);
    }
}

void vm_write_schema(struct wr *w)
{
    write_specs(w, vm.params, vm.nparams);
    write_specs(w, vm.inputs, vm.ninputs);
}

static void write_values(struct wr *w, const struct field *fs, unsigned n)
{
    wr_u8(w, (uint8_t)n);
    for (unsigned i = 0; i < n; i++) {
        wr_str8(w, fs[i].name);
        wr_lval(w, &fs[i].cur);
    }
}

void vm_write_params(struct wr *w)
{
    write_values(w, vm.params, vm.nparams);
}

void vm_write_inputs(struct wr *w)
{
    write_values(w, vm.inputs, vm.ninputs);
}

static void time_body(void)
{
    call_ref(vm.on_time, 0);
}

void vm_time_changed(void)
{
    for (unsigned i = 0; i < MAX_TIMERS; i++) {
        if (vm.timers[i].active && vm.timers[i].kind == T_AT) {
            schedule_at(&vm.timers[i]);
        }
    }
    if (vm.status == VM_RUNNING) {
        guarded(time_body);
    }
}

const char *vm_name(void)
{
    return vm.name;
}

bool vm_builtin(void)
{
    return vm.builtin;
}

enum vm_status vm_status(void)
{
    return vm.status;
}

const char *vm_error(void)
{
    return vm.error;
}

size_t vm_mem_used(void)
{
    return main_heap.used;
}

uint32_t vm_fault_count(void)
{
    return vm.faults;
}

uint32_t vm_restart_count(void)
{
    return vm.restarts;
}
