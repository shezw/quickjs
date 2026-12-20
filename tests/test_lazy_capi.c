/*
 * Standalone C-API verification suite for QuickJS lazy compilation:
 *  - JS_SetLazyCompile / JS_GetLazyCompile runtime toggle
 *  - Differential compile parity (eager vs lazy): ok, error text, exact line:col
 *  - Runtime evaluation parity (closures, classes, #priv, UTF-8, strict, catch)
 *  - Bytecode serialization (JS_WriteObject / JS_ReadObject) of lazy functions
 *  - JS_STRIP_SOURCE & Function.prototype.toString() behavior
 *  - Synthetic cold-compile / first-use / full-use timing report
 *
 * Copyright (c) 2026 shezw
 * MIT License (same as QuickJS)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "quickjs.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

typedef struct {
    int ok;
    char err[256];
    char loc[256];
} CompileResult;

static void extract_loc(const char *stack, char *out, size_t out_sz)
{
    out[0] = '\0';
    if (!stack)
        return;
    const char *p = strstr(stack, "test.js:");
    if (!p)
        return;
    size_t i = 0;
    while (p[i] && p[i] != '\n' && p[i] != ')' && i + 1 < out_sz) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
}

static CompileResult compile_one(const char *src, int lazy, int is_module)
{
    CompileResult r;
    memset(&r, 0, sizeof(r));
    JSRuntime *rt = JS_NewRuntime();
    CHECK(rt != NULL);
    JS_SetLazyCompile(rt, lazy);
    JSContext *ctx = JS_NewContext(rt);
    CHECK(ctx != NULL);

    /* Prefix with a >=160-byte comment so lazy pre-parsing always triggers. */
    static const char pad[] =
        "/* 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef */\n";
    size_t pad_len = sizeof(pad) - 1;
    size_t src_len = strlen(src);
    char *full = malloc(pad_len + src_len + 1);
    CHECK(full != NULL);
    memcpy(full, pad, pad_len);
    memcpy(full + pad_len, src, src_len + 1);

    int flags = JS_EVAL_FLAG_COMPILE_ONLY | (is_module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL);
    JSValue v = JS_Eval(ctx, full, pad_len + src_len, "test.js", flags);
    if (JS_IsException(v)) {
        r.ok = 0;
        JSValue ex = JS_GetException(ctx);
        const char *es = JS_ToCString(ctx, ex);
        if (es) {
            snprintf(r.err, sizeof(r.err), "%s", es);
            JS_FreeCString(ctx, es);
        }
        JSValue st = JS_GetPropertyStr(ctx, ex, "stack");
        if (!JS_IsUndefined(st) && !JS_IsNull(st)) {
            const char *ss = JS_ToCString(ctx, st);
            if (ss) {
                extract_loc(ss, r.loc, sizeof(r.loc));
                JS_FreeCString(ctx, ss);
            }
        }
        JS_FreeValue(ctx, st);
        JS_FreeValue(ctx, ex);
    } else {
        r.ok = 1;
        JS_FreeValue(ctx, v);
    }
    free(full);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return r;
}

static const char *const DIFF_CASES[] = {
    /* Valid parameter/body/block/catch/closure/class/strict/UTF-8 cases */
    "function f(a){ var a = 1; return a; }",
    "function f(a){ function a(){} return a; }",
    "function f(a){ { let a = 1; return a; } }",
    "function f(){ try { throw 1; } catch (e) { var e = 2; return e; } }",
    "function f(){ class C { m(){ return this.#x; } #x = 1; } return C; }",
    "function f(){ class A { #x = 1; m(){ return class B { g(a){ return a.#x; } }; } } return A; }",
    "function f(){ class C { get #x(){ return 1; } set #x(v){} } return C; }",
    "function f(){ class C { static get #x(){ return 1; } static set #x(v){} } return C; }",
    "class Outer { #k = 42; m(){ return function inner(o){ return o.#k; }; } }",
    "'use strict'; function f(o){ o.eval = 1; eval.x = 2; return { eval }; }",
    "'use strict'; function f(o){ const {eval: x} = o; return x; }",
    "function f(){ eval = 2; arguments = 3; }",
    "function f(a = 1, {b = 2} = {}, [c = 3] = []){ return a + b + c; }",
    "function f(){ if (1) function g(){ return 1; } return g(); }",
    "function f(){ const 中文 = 1; return () => 中文 + '😀'; }",
    "function f(){ return /abc\\/def/gi; }",
    "function f(){ async function g(x){ return await x; } function* h(){ yield 1; yield* [2]; } }",
    "function f(){ for (const {a, b: [c]} of xs) { if (a) continue; break; } }",
    "function f(){ class D extends Base { constructor(){ super(); } m(){ return super.x; } } }",
    "function f(){ const o = { get a(){ return 1; }, set a(v){}, *g(){ yield 1; }, async m(){ await 1; } }; }",

    /* Parameter / body / block / catch / for collisions */
    "function f(a){ let a = 1; }",
    "function f(a){ const a = 1; }",
    "function f(a){ class a {} }",
    "function f(a, b){ let b = 1; }",
    "function f({a}){ let a = 1; }",
    "function f([a]){ const a = 1; }",
    "function f(a, a, ...b){}",
    "function f(a, a, [b]){}",
    "function f(a, a = 1){}",
    "function f(a, a){ 'use strict'; }",
    "function f(){ let a = 1; let a = 2; }",
    "function f(){ const a = 1; var a = 2; }",
    "function f(){ { let x = 1; var x = 2; } }",
    "function f(){ { const x = 1; { var x = 2; } } }",
    "function f(){ { class X {} var X = 1; } }",
    "function f(){ try {} catch ({e}) { var e = 1; } }",
    "function f(){ try {} catch (e) { let e = 1; } }",
    "function f(){ try {} catch (e) { const e = 1; } }",
    "function f(){ try {} catch (e) { function e(){} } }",
    "function f(){ for (let i = 0; i < 1; i++) { var i = 2; } }",
    "function f(){ let [let] = []; }",
    "function f(){ const {a: let} = {}; }",
    "function f(){ const x; }",

    /* Private class members */
    "function f(){ class C { m(){ return this.#unknown; } } }",
    "function f(){ class C { m(o){ return o?.#nope; } } }",
    "function f(){ class C { m(){ return #nope in this; } } }",
    "function f(o){ return o.#x; }",
    "function f(){ class C { #x; #x; } }",
    "function f(){ class C { static #x; #x; } }",
    "function f(){ class C { static get #x(){} set #x(v){} } }",
    "function f(){ class C { get #x(){} get #x(){} } }",
    "function f(){ class C { #x = 1; m(){ return super.#x; } } }",
    "function f(){ class C { #x = 1; m(){ delete this.#x; } } }",
    "function f(){ class C { #x = 1; m(){ delete (this.#x); } } }",
    "function f(){ class C { #x = 1; m(o){ delete o?.#x; } } }",
    "function f(){ class C { #constructor = 1; } }",

    /* Strict mode eval / arguments & general LHS / destructuring */
    "'use strict'; function f(){ eval = 2; }",
    "'use strict'; function f(){ arguments += 1; }",
    "'use strict'; function f(){ ((eval)) = 1; }",
    "'use strict'; function f(){ eval++; }",
    "'use strict'; function f(){ --arguments; }",
    "'use strict'; function f(){ [eval] = [1]; }",
    "'use strict'; function f(){ ({eval} = {}); }",
    "'use strict'; function f(){ ({a: arguments} = {}); }",
    "'use strict'; function f(){ [...eval] = []; }",
    "'use strict'; function f(){ ({...arguments} = {}); }",
    "'use strict'; function f(){ for (eval in o) {} }",
    "'use strict'; function f(){ for (arguments of xs) {} }",
    "'use strict'; function f(){ var eval = 1; }",
    "'use strict'; function f(){ function arguments(){} }",
    "'use strict'; function f(eval){}",
    "'use strict'; function f(){ delete x; }",
    "'use strict'; function f(){ delete ((x)); }",
    "'use strict'; function f(){ with (o) {} }",
    "function f(){ (1) = 2; }",
    "function f(){ (a + b) = 2; }",
    "function f(){ (a, b) = 2; }",
    "function f(){ (g()) = 2; }",
    "function f(){ ([a]) = [1]; }",
    "function f(){ this = 1; }",
    "function f(){ a?.b++; }",
    "function f(){ [1] = [2]; }",
    "function f(){ [...a, b] = []; }",
    "function f(){ [...a,] = []; }",
    "function f(){ ({a: 1} = {}); }",
    "function f(){ ({...[a]} = {}); }",
    "function f(){ for (1 in o) {} }",
    "function f(){ for (a + b of o) {} }",
    "function f(){ for (async of o) {} }",

    /* Other early errors: extends, class fields, static init, single-stmt decls, octal, labels, regex, super/yield/await */
    "function f(){ class C extends a = b {} }",
    "function f(){ class C extends a + b {} }",
    "function f(){ while (1) { class C { x = (break); } } }",
    "function f(){ class C { static { await 1; } } }",
    "function f(){ while (0) function g(){} }",
    "function f(){ for (;;) function g(){} }",
    "function f(){ do function g(){} while (0); }",
    "'use strict'; function f(){ if (1) function g(){} }",
    "function f(){ '\\1'; 'use strict'; }",
    "function f(){ 'use strict'; return 010; }",
    "function f(){ break; }",
    "function f(){ continue; }",
    "function f(){ L: break M; }",
    "function f(){ L: L: ; }",
    "function f(){ return super(); }",
    "function f(){ return super.x; }",
    "function f(){ return /[/; }",
    "function f(){ return /a/uv; }",
    "function f(){ return /a/gg; }",
    "function f(){ const 中文 = 1;\n  const 中文 = 2; }",
    "function f(){ 'use strict';\n  // 中文行\n  eval = 1;\n}",
    "function f(){ return new.target; }",
    "async function f(a = await 1){ return a; }",
    "function* f(a = yield 1){ return a; }",
    "function f(){ switch (x) { default: break; default: break; } }",
};

static void test_api_toggle(void)
{
    JSRuntime *rt = JS_NewRuntime();
    CHECK(rt != NULL);
#if defined(CONFIG_LAZY_COMPILE) && !CONFIG_LAZY_COMPILE
    CHECK(JS_GetLazyCompile(rt) == 0);
    JS_SetLazyCompile(rt, 1);
    CHECK(JS_GetLazyCompile(rt) == 0);
#else
    CHECK(JS_GetLazyCompile(rt) == 1);
    JS_SetLazyCompile(rt, 0);
    CHECK(JS_GetLazyCompile(rt) == 0);
    JS_SetLazyCompile(rt, 1);
    CHECK(JS_GetLazyCompile(rt) == 1);
#endif
    JS_FreeRuntime(rt);
}

static void test_diff_compile(void)
{
    size_t n = sizeof(DIFF_CASES) / sizeof(DIFF_CASES[0]);
    int ok_cnt = 0, err_cnt = 0;
    for (size_t i = 0; i < n; i++) {
        CompileResult base = compile_one(DIFF_CASES[i], 0, 0);
        CompileResult lazy = compile_one(DIFF_CASES[i], 1, 0);
        if (base.ok != lazy.ok || strcmp(base.err, lazy.err) != 0 || strcmp(base.loc, lazy.loc) != 0) {
            fprintf(stderr, "DIFF MISMATCH on case %zu: %s\n"
                            "  eager: ok=%d err='%s' loc='%s'\n"
                            "  lazy : ok=%d err='%s' loc='%s'\n",
                    i, DIFF_CASES[i],
                    base.ok, base.err, base.loc,
                    lazy.ok, lazy.err, lazy.loc);
            exit(1);
        }
        if (base.ok) ok_cnt++; else err_cnt++;
    }
    printf("diff_compile: %zu/%zu exact match (%d valid, %d syntax errors, exact err & line:col)\n",
           n, n, ok_cnt, err_cnt);
}

static void test_serialization_and_strip(void)
{
    const char *src =
        "/* padding 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef */\n"
        "const base = 100;\n"
        "function calc(x) {\n"
        "  const inner = (y) => base + x + y;\n"
        "  return inner(7);\n"
        "}\n"
        "globalThis.__calc = calc;\n"
        "calc(5);\n";

    /* 1. Compile lazily -> serialize via JS_WriteObject -> read & execute in fresh runtime */
    JSRuntime *rt1 = JS_NewRuntime();
    JSContext *ctx1 = JS_NewContext(rt1);
    JS_SetLazyCompile(rt1, 1);
    JSValue obj = JS_Eval(ctx1, src, strlen(src), "ser.js", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    CHECK(!JS_IsException(obj));
    size_t bc_len = 0;
    uint8_t *bc = JS_WriteObject(ctx1, &bc_len, obj, JS_WRITE_OBJ_BYTECODE);
    CHECK(bc != NULL && bc_len > 0);
    JS_FreeValue(ctx1, obj);

    JSRuntime *rt2 = JS_NewRuntime();
    JSContext *ctx2 = JS_NewContext(rt2);
    JSValue obj2 = JS_ReadObject(ctx2, bc, bc_len, JS_READ_OBJ_BYTECODE);
    CHECK(!JS_IsException(obj2));
    JSValue res = JS_EvalFunction(ctx2, obj2);
    CHECK(!JS_IsException(res));
    int32_t iv = 0;
    CHECK(JS_ToInt32(ctx2, &iv, res) == 0 && iv == 112);
    JS_FreeValue(ctx2, res);
    js_free(ctx1, bc);
    JS_FreeContext(ctx2);
    JS_FreeRuntime(rt2);
    JS_FreeContext(ctx1);
    JS_FreeRuntime(rt1);

    /* 2. JS_STRIP_SOURCE & Function.prototype.toString() */
    for (int strip = 0; strip <= 1; strip++) {
        JSRuntime *rt = JS_NewRuntime();
        JS_SetLazyCompile(rt, 1);
        if (strip)
            JS_SetStripInfo(rt, JS_STRIP_SOURCE);
        JSContext *ctx = JS_NewContext(rt);
        JSValue r = JS_Eval(ctx, src, strlen(src), "strip.js", JS_EVAL_TYPE_GLOBAL);
        CHECK(!JS_IsException(r));
        JS_FreeValue(ctx, r);
        JSValue s = JS_Eval(ctx, "__calc.toString()", 17, "<eval>", JS_EVAL_TYPE_GLOBAL);
        CHECK(!JS_IsException(s));
        const char *cs = JS_ToCString(ctx, s);
        CHECK(cs != NULL);
        if (strip)
            CHECK(strstr(cs, "[native code]") != NULL);
        else
            CHECK(strstr(cs, "const inner = (y) => base + x + y;") != NULL);
        JS_FreeCString(ctx, cs);
        JS_FreeValue(ctx, s);
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
    }
    printf("serialization_and_strip: PASS\n");
}

static void test_utf8_stack_parity(void)
{
    const char *src =
        "/* 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef */\n"
        "// 第一行中文注释 😀\n"
        "const 甲 = 10;\n"
        "function 触发错误(乙) {\n"
        "  const 丙 = '你好世界';\n"
        "  throw new Error(丙 + (甲 + 乙));\n"
        "}\n"
        "try { 触发错误(5); } catch (e) { e.message + '|' + e.stack; }\n";

    char out[2][512];
    for (int lazy = 0; lazy <= 1; lazy++) {
        JSRuntime *rt = JS_NewRuntime();
        JS_SetLazyCompile(rt, lazy);
        JSContext *ctx = JS_NewContext(rt);
        JSValue v = JS_Eval(ctx, src, strlen(src), "utf8.js", JS_EVAL_TYPE_GLOBAL);
        CHECK(!JS_IsException(v));
        const char *s = JS_ToCString(ctx, v);
        CHECK(s != NULL);
        snprintf(out[lazy], sizeof(out[lazy]), "%s", s);
        JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, v);
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
    }
    if (strcmp(out[0], out[1]) != 0) {
        fprintf(stderr, "UTF-8 stack mismatch:\n  eager: %s\n  lazy : %s\n", out[0], out[1]);
        exit(1);
    }
    CHECK(strstr(out[1], "utf8.js:6:9") != NULL || strstr(out[1], "utf8.js:6:") != NULL);
    printf("utf8_stack_parity: PASS (%s)\n", strtok(out[1], "\n"));
}

static void bench_synthetic(void)
{
    /* S2-style large scope with nested closures */
    size_t cap = 512 * 1024;
    char *buf = malloc(cap);
    CHECK(buf != NULL);
    size_t len = 0;
    len += (size_t)snprintf(buf + len, cap - len, "(function() {\n");
    for (int i = 0; i < 4000; i++)
        len += (size_t)snprintf(buf + len, cap - len, "const v%d = %d;\n", i, i);
    for (int i = 0; i < 800; i++)
        len += (size_t)snprintf(buf + len, cap - len, "function f%d(x){ return v%d + v%d + x; }\n", i, i, (i * 3) % 4000);
    len += (size_t)snprintf(buf + len, cap - len, "return [f0, f799];\n})();\n");

    for (int lazy = 0; lazy <= 1; lazy++) {
        JSRuntime *rt = JS_NewRuntime();
        JS_SetLazyCompile(rt, lazy);
        JSContext *ctx = JS_NewContext(rt);
        double t0 = now_ms();
        JSValue fn = JS_Eval(ctx, buf, len, "bench.js", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
        double t1 = now_ms();
        CHECK(!JS_IsException(fn));
        JSValue arr = JS_EvalFunction(ctx, fn);
        double t2 = now_ms();
        CHECK(!JS_IsException(arr));
        JSValue f0 = JS_GetPropertyUint32(ctx, arr, 0);
        JSValue arg = JS_NewInt32(ctx, 1);
        JSValue r = JS_Call(ctx, f0, JS_UNDEFINED, 1, &arg);
        double t3 = now_ms();
        int32_t iv = 0;
        CHECK(!JS_IsException(r) && JS_ToInt32(ctx, &iv, r) == 0 && iv == 1);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, f0);
        JS_FreeValue(ctx, arr);
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
        printf("synthetic_bench[%s]: compile=%.2fms eval=%.2fms first_call=%.2fms\n",
               lazy ? "lazy " : "eager", t1 - t0, t2 - t1, t3 - t2);
    }
    free(buf);
}

static void eval_to_string(const char *src, int lazy, int is_module, char *out, size_t out_sz)
{
    JSRuntime *rt = JS_NewRuntime();
    CHECK(rt != NULL);
    JS_SetLazyCompile(rt, lazy);
    JSContext *ctx = JS_NewContext(rt);
    CHECK(ctx != NULL);

    static const char pad[] =
        "/* 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef */\n";
    size_t pad_len = sizeof(pad) - 1;
    size_t src_len = strlen(src);
    char *full = malloc(pad_len + src_len + 1);
    CHECK(full != NULL);
    memcpy(full, pad, pad_len);
    memcpy(full + pad_len, src, src_len + 1);

    int flags = is_module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL;
    JSValue v = JS_Eval(ctx, full, pad_len + src_len, "arrow.js", flags);
    if (is_module && !JS_IsException(v)) {
        /* Resolve module promise if any, then read globalThis.__out */
        JS_FreeValue(ctx, v);
        JSContext *ctx1;
        while (JS_ExecutePendingJob(rt, &ctx1) > 0) {}
        JSValue g = JS_GetGlobalObject(ctx);
        v = JS_GetPropertyStr(ctx, g, "__out");
        JS_FreeValue(ctx, g);
    }
    if (JS_IsException(v)) {
        JSValue ex = JS_GetException(ctx);
        const char *es = JS_ToCString(ctx, ex);
        snprintf(out, out_sz, "ERR:%s", es ? es : "<null>");
        if (es) JS_FreeCString(ctx, es);
        JS_FreeValue(ctx, ex);
    } else {
        const char *s = JS_ToCString(ctx, v);
        snprintf(out, out_sz, "OK:%s", s ? s : "<null>");
        if (s) JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, v);
    }
    free(full);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
}

static void test_nested_lazy_arrow_parity(void)
{
    static const struct {
        const char *name;
        int is_module;
        const char *src;
        const char *expected;
    } cases[] = {
        {
            "zero_ref_this", 0,
            "({ tag: 'OBJ', m() { const f = () => { const g = () => { return this.tag; }; return g(); }; return f(); } }).m()",
            "OK:OBJ"
        },
        {
            "zero_ref_new_target", 0,
            "(function(){ function C(){ const f = () => { const g = () => { return new.target === C ? 'N' : 'C'; }; return g(); }; return { r: f() }; } return new C().r + C().r; })()",
            "OK:NC"
        },
        {
            "zero_ref_super_prop", 0,
            "(function(){ class B { val(){ return 'B:' + this.x; } } class S extends B { constructor(x){ super(); this.x = x; } m(){ const f = () => { const g = () => { return super.val(); }; return g(); }; return f(); } } return new S(9).m(); })()",
            "OK:B:9"
        },
        {
            "zero_ref_super_call_fields", 0,
            "(function(){ class B { constructor(v){ this.v = v; } } class S extends B { extra = 100; constructor(){ const f = () => { const g = () => { super(7); }; g(); }; f(); } } const s = new S(); return s.v + s.extra; })()",
            "OK:107"
        },
        {
            "zero_ref_arguments", 0,
            "(function outer(){ const f = () => { const g = () => { return arguments.length + ':' + arguments[0]; }; return g(); }; return f(); })('hi', 'there')",
            "OK:2:hi"
        },
        {
            "with_ref_all_pseudo", 0,
            "(function(){ class B { constructor(v){ this.v = v; } tag(k){ return this.v + ':' + k; } } class S extends B { constructor(k){ const f = () => { const g = () => { super(k); return super.tag(k) + ':' + (new.target === S) + ':' + arguments[0]; }; return g(); }; const r = f(); this.r = r; } } return new S(8).r; })()",
            "OK:8:8:true:8"
        },
        {
            "shadowed_arguments_let_and_param", 0,
            "(function(){ function f1(){ { let arguments = 'L'; const a = () => { const b = () => { return arguments; }; return b(); }; return a(); } } function f2(arguments){ const a = () => { const b = () => { return arguments; }; return b(); }; return a(); } return f1(1) + ':' + f2('P'); })()",
            "OK:L:P"
        },
        {
            "derived_ctor_tdz_error", 0,
            "(function(){ class B {} class S extends B { constructor(){ const f = () => { const g = () => { return this; }; return g(); }; f(); super(); } } new S(); })()",
            "ERR:ReferenceError: this is not initialized"
        },
        {
            "global_top_level_this", 0,
            "const __f = () => { const __g = () => { return this === globalThis; }; return __g(); }; __f();",
            "OK:true"
        },
        {
            "module_top_level_this", 1,
            "const f = () => { const g = () => { return typeof this; }; return g(); }; globalThis.__out = f();",
            "OK:undefined"
        },
    };

    size_t n = sizeof(cases) / sizeof(cases[0]);
    for (size_t i = 0; i < n; i++) {
        char eager_out[256], lazy_out[256];
        eval_to_string(cases[i].src, 0, cases[i].is_module, eager_out, sizeof(eager_out));
        eval_to_string(cases[i].src, 1, cases[i].is_module, lazy_out, sizeof(lazy_out));
        if (strcmp(eager_out, lazy_out) != 0 || strcmp(lazy_out, cases[i].expected) != 0) {
            fprintf(stderr, "ARROW PARITY MISMATCH on %s:\n  expected: %s\n  eager   : %s\n  lazy    : %s\n",
                    cases[i].name, cases[i].expected, eager_out, lazy_out);
            exit(1);
        }
    }

    /* Bytecode serialization of unmaterialized nested lazy arrow capturing pseudo-vars */
    const char *ser_src =
        "/* 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef */\n"
        "class B { tag() { return 'B:' + this.v; } }\n"
        "class S extends B {\n"
        "  constructor(v) { const f = () => { const g = () => { super(); this.v = v; return super.tag() + ':' + (new.target === S) + ':' + arguments[0]; }; return g(); }; const o = f(); this.out = o; }\n"
        "}\n"
        "new S(42).out;\n";
    JSRuntime *rt1 = JS_NewRuntime();
    JSContext *ctx1 = JS_NewContext(rt1);
    JS_SetLazyCompile(rt1, 1);
    JSValue obj = JS_Eval(ctx1, ser_src, strlen(ser_src), "ser_arrow.js", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    CHECK(!JS_IsException(obj));
    size_t bc_len = 0;
    uint8_t *bc = JS_WriteObject(ctx1, &bc_len, obj, JS_WRITE_OBJ_BYTECODE);
    CHECK(bc != NULL && bc_len > 0);
    JS_FreeValue(ctx1, obj);

    JSRuntime *rt2 = JS_NewRuntime();
    JSContext *ctx2 = JS_NewContext(rt2);
    JSValue obj2 = JS_ReadObject(ctx2, bc, bc_len, JS_READ_OBJ_BYTECODE);
    CHECK(!JS_IsException(obj2));
    JSValue res = JS_EvalFunction(ctx2, obj2);
    CHECK(!JS_IsException(res));
    const char *rs = JS_ToCString(ctx2, res);
    CHECK(rs != NULL && strcmp(rs, "B:42:true:42") == 0);
    JS_FreeCString(ctx2, rs);
    JS_FreeValue(ctx2, res);
    js_free(ctx1, bc);
    JS_FreeContext(ctx2);
    JS_FreeRuntime(rt2);
    JS_FreeContext(ctx1);
    JS_FreeRuntime(rt1);

    printf("nested_lazy_arrow_parity: %zu/%zu exact eager/lazy match + bytecode serialization PASS\n", n, n);
}

int main(void)
{
    test_api_toggle();
    test_diff_compile();
    test_serialization_and_strip();
    test_utf8_stack_parity();
    test_nested_lazy_arrow_parity();
    bench_synthetic();
    printf("ALL STANDALONE QUICKJS LAZY TESTS PASSED\n");
    return 0;
}
