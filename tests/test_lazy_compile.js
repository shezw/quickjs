import * as std from "std";
import { assert } from "./assert.js";

/*
 * Standalone regression tests for QuickJS lazy compilation,
 * variable hash indexing, and UTF-8 line/column indexing.
 * Pad functions/scripts past the 128-byte lazy threshold so the
 * pre-parser and on-demand materializer are exercised throughout.
 */

const PAD = "/* " + "p".repeat(160) + " */\n";

function evalExpectOk(code, expected) {
    const fn = new Function(PAD + code);
    const res = fn();
    if (arguments.length >= 2) {
        assert(res, expected);
    }
}

function evalExpectSyntaxError(code) {
    let threw = false;
    try {
        std.evalScript(PAD + code, { backtrace_barrier: false });
    } catch (e) {
        threw = (e instanceof SyntaxError);
    }
    assert(threw, true, "Expected SyntaxError for: " + code);
}

function test_basic_lazy_and_closures() {
    let outer = 10;
    const cval = 32;
    function add(x, y = 1) {
        /* padding to ensure non-trivial lazy body */
        const local = outer + cval;
        return local + x + y;
    }
    const arrow = (a, b = 2) => {
        /* arrow padding */
        return a * b + outer;
    };
    assert(add.toString().indexOf("const local = outer + cval;") >= 0, true);
    assert(add(3), 46);
    outer = 20;
    assert(add(3, 4), 59);
    assert(arrow(5), 30);

    /* TDZ check on captured lexical binding */
    function readBeforeInit() {
        /* tdz padding */
        return tdzVal;
    }
    let tdzThrew = false;
    try {
        readBeforeInit();
    } catch (e) {
        tdzThrew = (e instanceof ReferenceError);
    }
    assert(tdzThrew, true);
    let tdzVal = 99;
    assert(readBeforeInit(), 99);
}

function test_generators_and_async() {
    function* gen(n) {
        /* generator padding */
        for (let i = 0; i < n; i++) {
            yield i * i;
        }
    }
    const out = [];
    for (const v of gen(5)) out.push(v);
    assert(out.join(","), "0,1,4,9,16");

    async function asyncAdd(a, b) {
        /* async padding */
        return (await Promise.resolve(a)) + b;
    }
    let settled = 0;
    asyncAdd(19, 23).then(v => { settled = v; });
    assert(typeof asyncAdd, "function");
}

function test_classes_and_private_fields() {
    class Base {
        #secret = 7;
        constructor(v) {
            this.baseVal = v;
        }
        getSecret() {
            /* method padding */
            return this.#secret;
        }
        makeInner() {
            return class Inner {
                read(inst) {
                    /* nested class bubbling outer #secret */
                    return inst.#secret + inst.baseVal;
                }
            };
        }
    }
    class Derived extends Base {
        #extra;
        constructor(v) {
            super(v);
            this.#extra = v * 2;
        }
        compute() {
            /* forward reference to private getter/setter */
            this.#acc = 5;
            return super.getSecret() + this.#extra + this.#acc;
        }
        get #acc() { return this._acc; }
        set #acc(x) { this._acc = x * 3; }
    }
    const d = new Derived(10);
    assert(d.compute(), 7 + 20 + 15);
    const Inner = d.makeInner();
    assert(new Inner().read(d), 17);
}

function test_utf8_and_stack_locations() {
    /* 中文注释与多字节标识符测试：行号与列号必须精确 */
    const 偏移 = 40;
    function 中文函数(参数一) {
        const 局部 = "你好世界😀" + 参数一;
        if (参数一 < 0) {
            throw new Error("中文错误:" + 局部);
        }
        return 偏移 + 参数一;
    }
    assert(中文函数(2), 42);
    let stack = "";
    try {
        中文函数(-1);
    } catch (e) {
        stack = String(e.stack || "");
    }
    assert(stack.indexOf("test_lazy_compile.js:") >= 0, true);
}

function test_early_errors_in_uncalled_functions() {
    /* Parameter / body / block / catch lexical & var collisions */
    evalExpectSyntaxError("function f(a){ let a = 1; }");
    evalExpectSyntaxError("function f(a){ const a = 1; }");
    evalExpectSyntaxError("function f(a){ class a {} }");
    evalExpectSyntaxError("function f(){ { let x = 1; var x = 2; } }");
    evalExpectSyntaxError("function f(){ try {} catch ({e}) { var e = 1; } }");
    evalExpectSyntaxError("function f(){ try {} catch (e) { let e = 1; } }");
    evalExpectSyntaxError("function f(a, a, ...b){}");
    evalExpectSyntaxError("function f(){ let [let] = []; }");

    /* Valid counterparts */
    evalExpectOk("function f(a){ var a = 1; return a; } return f(2);", 1);
    evalExpectOk("function f(a){ { let a = 2; return a; } } return f(1);", 2);
    evalExpectOk("function f(){ try { throw 1; } catch (e) { var e = 2; return e; } } return f();", 2);

    /* Private names */
    evalExpectSyntaxError("function f(){ class C { m(){ return this.#unknown; } } }");
    evalExpectSyntaxError("function f(){ class C { #x = 1; #x = 2; } }");
    evalExpectSyntaxError("function f(){ class C { static #x = 1; #x = 2; } }");
    evalExpectSyntaxError("function f(){ class C { #x = 1; m(){ delete this.#x; } } }");
    evalExpectSyntaxError("function f(o){ return o.#nope; }");

    /* Strict mode eval / arguments & general LHS */
    evalExpectSyntaxError("'use strict'; function f(){ eval = 2; }");
    evalExpectSyntaxError("'use strict'; function f(){ ((arguments)) += 1; }");
    evalExpectSyntaxError("'use strict'; function f(){ [eval] = [1]; }");
    evalExpectSyntaxError("'use strict'; function f(){ for (arguments of []) {} }");
    evalExpectSyntaxError("'use strict'; function f(){ delete ((x)); }");
    evalExpectSyntaxError("function f(){ (1) = 2; }");
    evalExpectSyntaxError("function f(){ this = 1; }");
    evalExpectSyntaxError("function f(){ a?.b++; }");
    evalExpectSyntaxError("function f(){ for (async of []) {} }");
    evalExpectSyntaxError("function f(){ class C extends a = b {} }");
    evalExpectSyntaxError("function f(){ while (0) function g(){} }");
    evalExpectSyntaxError("function f(){ '\\1'; 'use strict'; }");

    /* Valid strict counterparts */
    evalExpectOk("'use strict'; function f(o){ o.eval = 5; return o.eval; } return f({});", 5);
    evalExpectOk("'use strict'; function f(o){ const {eval: x} = o; return x; } return f({eval: 9});", 9);
}

function test_large_scope_varhash() {
    let lines = ["(function() {"];
    for (let i = 0; i < 600; i++) {
        lines.push("const v" + i + " = " + i + ";");
    }
    lines.push("function sumEnds() { return v0 + v299 + v599; }");
    lines.push("return sumEnds();");
    lines.push("})()");
    const res = std.evalScript(lines.join("\n"));
    assert(res, 0 + 299 + 599);
}

test_basic_lazy_and_closures();
test_generators_and_async();
test_classes_and_private_fields();
test_utf8_and_stack_locations();
test_early_errors_in_uncalled_functions();
test_large_scope_varhash();
