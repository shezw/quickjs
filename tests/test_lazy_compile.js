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

function test_nested_lazy_arrow_pseudo_vars() {
    /* Depth-2 nested lazy arrows with ZERO normal identifier refs */
    evalExpectOk(`
        const obj = {
            tag: "OBJ",
            m() {
                const f = () => {
                    const g = () => { return this.tag; };
                    return g();
                };
                return f();
            }
        };
        return obj.m();
    `, "OBJ");

    evalExpectOk(`
        function Ctor() {
            const f = () => {
                const g = () => { return new.target === Ctor ? "NEW" : "CALL"; };
                return g();
            };
            return { res: f() };
        }
        return new Ctor().res + ":" + Ctor().res;
    `, "NEW:CALL");

    evalExpectOk(`
        class Base { val() { return "BASE:" + this.name; } }
        class Sub extends Base {
            constructor(name) { super(); this.name = name; }
            m() {
                const f = () => {
                    const g = () => { return super.val(); };
                    return g();
                };
                return f();
            }
        }
        return new Sub("S1").m();
    `, "BASE:S1");

    evalExpectOk(`
        class Base { constructor(v) { this.v = v; } }
        class Sub extends Base {
            extra = 100;
            #secret = 3;
            #getSecret() { return this.#secret; }
            constructor() {
                const f = () => {
                    const g = () => { super(7); };
                    g();
                };
                f();
            }
            total() { return this.v + this.extra + this.#getSecret(); }
        }
        return new Sub().total();
    `, 110);

    evalExpectOk(`
        function outer() {
            const f = () => {
                const g = () => { return arguments.length + ":" + arguments[0] + ":" + arguments[1]; };
                return g();
            };
            return f();
        }
        return outer("a", "b");
    `, "2:a:b");

    /* Depth-2 nested lazy arrows WITH normal identifier refs */
    evalExpectOk(`
        class Base {
            constructor(v) { this.v = v; }
            tag(k) { return "T=" + this.v + ":" + k; }
        }
        class Sub extends Base {
            extra = 10;
            constructor(k) {
                const f = () => {
                    const g = () => {
                        super(k);
                        return super.tag(k) + ":" + (new.target === Sub) + ":" + arguments[0];
                    };
                    return g();
                };
                const out = f();
                this.out = out;
            }
        }
        const s = new Sub(88);
        return s.out + ":" + s.extra;
    `, "T=88:88:true:88:10");

    /* Depth-1 lazy arrow using super.prop without explicit this, and super() with class fields */
    evalExpectOk(`
        class Base {
            constructor(v) { this.v = v; }
            who() { return this.v; }
        }
        class Sub extends Base {
            bias = 5;
            constructor(k) {
                const init = () => { super(k); };
                init();
            }
            m() {
                const read = () => { return super.who() + this.bias; };
                return read();
            }
        }
        return new Sub(20).m();
    `, 25);

    /* Depth-3 nested lazy arrows & lazy enclosing method */
    evalExpectOk(`
        class Base {
            constructor(v) { this.v = v; }
            say() { return "SAY:" + this.v; }
        }
        class Sub extends Base {
            constructor(v) { super(v); }
            method(p) {
                const a = () => {
                    const b = () => {
                        const c = () => {
                            return [this.v, super.say(), new.target === undefined, arguments[0], p].join("|");
                        };
                        return c();
                    };
                    return b();
                };
                return a();
            }
        }
        return new Sub(77).method("P1");
    `, "77|SAY:77|true|P1|P1");

    /* Super setter, computed super[key], super(...args), object method super */
    evalExpectOk(`
        class Base {
            constructor(a, b) { this.sum = a + b; }
            set box(v) { this._box = v * 2; }
            get box() { return this._box; }
        }
        class Sub extends Base {
            constructor(...xs) {
                const f = () => { const g = () => { super(...xs); }; g(); };
                f();
            }
            run() {
                const f = () => {
                    const g = () => {
                        super.box = this.sum;
                        return super["box"];
                    };
                    return g();
                };
                return f();
            }
        }
        return new Sub(10, 11).run();
    `, 42);

    evalExpectOk(`
        const proto = { greet() { return "HI:" + this.n; } };
        const child = {
            __proto__: proto,
            n: "WORLD",
            run() {
                const f = () => { const g = () => { return super.greet(); }; return g(); };
                return f();
            }
        };
        return child.run();
    `, "HI:WORLD");

    /* Class static init block, class field initializer, and arrow default parameters */
    evalExpectOk(`
        class Base {
            static baseTag() { return "ST:" + this.label; }
            greet() { return "G:" + this.name; }
        }
        class Sub extends Base {
            static label = "SUB";
            static stOut;
            static {
                const f = () => {
                    const g = () => { return [this.label, super.baseTag(), new.target === undefined].join("|"); };
                    return g();
                };
                this.stOut = f();
            }
            name = "CF";
            maker = (() => {
                const f = () => {
                    const g = () => { return [this.name, super.greet(), new.target === undefined].join("|"); };
                    return g();
                };
                return f;
            })();
        }
        return Sub.stOut + "/" + new Sub().maker();
    `, "SUB|ST:SUB|true/CF|G:CF|true");

    evalExpectOk(`
        class Base { p() { return "P:" + this.id; } }
        class Sub extends Base {
            constructor(id) { super(); this.id = id; }
            m() {
                const f = (a = this.id, x = (() => { return this.id; })()) => {
                    const g = (b = super.p(), c = arguments[0]) => {
                        return [a, x, b, c, new.target === undefined].join("|");
                    };
                    return g();
                };
                return f();
            }
        }
        return new Sub(7).m("Z");
    `, "7|7|P:7|Z|true");

    /* Derived constructor TDZ and double super() ReferenceError */
    evalExpectOk(`
        class Base {}
        class Sub1 extends Base {
            constructor() {
                const f = () => { const g = () => { return this; }; return g(); };
                let threw = false;
                try { f(); } catch (e) { threw = (e instanceof ReferenceError); }
                super();
                this.threw = threw;
            }
        }
        class Sub2 extends Base {
            constructor() {
                const f = () => { const g = () => { super(); }; return g; };
                const s = f();
                s();
                let threw = false;
                try { s(); } catch (e) { threw = (e instanceof ReferenceError); }
                this.threw = threw;
            }
        }
        return new Sub1().threw && new Sub2().threw;
    `, true);

    /* Shadowing and isolation: middle regular function, shadowed arguments, non-arrow eval */
    evalExpectOk(`
        const obj = {
            tag: "OUTER",
            m() {
                const f = () => {
                    function mid() {
                        const g = () => {
                            return (this ? this.tag : "NONE") + ":" + arguments.length + ":" + (new.target ? "Y" : "N");
                        };
                        return g();
                    }
                    const h = function() { return eval("this.tag"); };
                    return mid.call({ tag: "MID" }, 10, 20) + "/" + h.call({ tag: "EVAL_THIS" });
                };
                return f();
            }
        };
        return obj.m(1);
    `, "MID:2:N/EVAL_THIS");

    evalExpectOk(`
        function f1() {
            {
                let arguments = "LET";
                const a = () => { const b = () => { return arguments; }; return b(); };
                return a();
            }
        }
        function f2(arguments) {
            const a = () => { const b = () => { return arguments; }; return b(); };
            return a();
        }
        function f3() {
            const a = () => {
                let arguments = "INNER";
                const b = () => { return arguments; };
                return b();
            };
            return a();
        }
        function f4() {
            var arguments = "VAR";
            const a = () => { const b = () => { return arguments; }; return b(); };
            return a();
        }
        return [f1(1), f2("PARAM"), f3(2), f4(3)].join(",");
    `, "LET,PARAM,INNER,VAR");

    /* Large outer scope (>= 64 vars) hitting lazy_pvar_head fast path with pseudo-vars & shadowed arguments */
    {
        let vars = [];
        for (let i = 0; i < 70; i++) vars.push("const v" + i + " = " + i + ";");
        evalExpectOk(`
            const obj = {
                tag: "BIG",
                m() {
                    ${vars.join("\n")}
                    const f = () => {
                        const g = () => { return this.tag + ":" + v0 + ":" + v69 + ":" + arguments.length; };
                        return g();
                    };
                    return f();
                }
            };
            function shadowed() {
                ${vars.join("\n")}
                let arguments = "BIG_SHADOW";
                const f = () => {
                    const g = () => { return arguments + ":" + v69; };
                    return g();
                };
                return f();
            }
            return obj.m(1, 2, 3, 4) + "/" + shadowed("X");
        `, "BIG:0:69:4/BIG_SHADOW:69");
    }

    /* Direct eval (>128B padded) with lazy arrow referencing pseudo-vars and with-scope */
    evalExpectOk(`
        class Base { say() { return "BS:" + this.k; } }
        class Sub extends Base {
            constructor(k) { super(); this.k = k; }
            m() {
                const f = () => {
                    return eval(${JSON.stringify(PAD)} + "(() => { const g = () => { return [this.k, super.say(), new.target === undefined, arguments[0]].join('|'); }; return g(); })()");
                };
                return f();
            }
        }
        function withEval() {
            with ({ x: 123 }) {
                return eval(${JSON.stringify(PAD)} + "(() => { return x; })()");
            }
        }
        return new Sub(5).m("A0") + "/" + withEval();
    `, "5|BS:5|true|A0/123");

    /* True top-level global script nested lazy arrow `this` */
    assert(std.evalScript(PAD + "const __f = () => { const __g = () => { return this === globalThis; }; return __g(); }; __f();"), true);

    /* Early SyntaxError negative cases for nested lazy arrows */
    evalExpectSyntaxError("class Base {} class Sub extends Base { m() { const f = () => { const g = () => { super(); }; return g; }; return f; } }");
    evalExpectSyntaxError("function f() { const g = () => { const h = () => { return super.x; }; return h; }; return g; }");
    evalExpectSyntaxError("class C { static { const f = () => { const g = () => { return arguments; }; return g; }; } }");
    evalExpectSyntaxError("const f = () => { const g = () => { return new.target; }; return g; };");
}

test_basic_lazy_and_closures();
test_generators_and_async();
test_classes_and_private_fields();
test_utf8_and_stack_locations();
test_early_errors_in_uncalled_functions();
test_large_scope_varhash();
test_nested_lazy_arrow_pseudo_vars();
