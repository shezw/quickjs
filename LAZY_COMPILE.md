# QuickJS Compile-Time Optimization (`perf/desktop-compile`)

This fork of [bellard/quickjs](https://github.com/bellard/quickjs) (aligned with the `2026-06-04` release, upstream commit `3d5e064e9dd67c70f7962836505a7fa067bf0a4e`) adds optional, standalone compile-time optimizations for large JavaScript bundles while preserving standard ECMAScript semantics, early error reporting, exact source locations, and upstream compatibility.

## Summary of Changes

1. **Per-function variable hash index (`VarHash`)**: Accelerates `find_var`, `find_var_in_scope`, `find_var_in_child_scope`, `find_lexical_decl`, and scoped variable resolution in large scopes (`var_count >= 32`), eliminating quadratic $O(V^2 + R \cdot V)$ linear scans.
2. **UTF-8-aware line/column offset index (`LineIdx`)**: Builds a lazy newline offset table on demand and uses $O(\log L)$ binary search plus incremental same-line UTF-8 column counting.
3. **Fast parenthesized lookahead (`qjs_fast_skip_parens_token`)**: Caches lightweight token lookahead across nested parenthesized/arrow expressions.
4. **Fail-closed lazy pre-parser & on-demand materializer (`quickjs-lazy.h`)**:
   - During script/module compilation (`input_len >= 128`, excluding direct `eval`), eligible function bodies are validated by a zero-allocation recursive-descent pre-parser for syntax, lexical/var/parameter/catch scope collisions, class private names (`#name`), strict-mode `eval`/`arguments` assignment and LHS rules, and outer capture analysis.
   - Any invalid or ambiguous syntax fails closed and immediately falls back to QuickJS's native parser (`js_parse_function_decl2`) so exact `SyntaxError` messages and `line:col` positions are preserved at compile time.
   - Bytecode generation is deferred until first call (`JS_CallInternal` / `async_func_init`) or serialization (`JS_WriteFunctionTag`). `Function.prototype.toString()` slices the shared ref-counted `JSLazySource` (respecting `JS_STRIP_SOURCE`).

## Build & Runtime Configuration

- **Compile-time switch**: `CONFIG_LAZY_COMPILE` defaults to `1`.
  - Pass `-DCONFIG_LAZY_COMPILE=0` (or `make CONFIG_NO_LAZY_COMPILE=y`) to compile out all lazy/varhash/line-index code and structs for minimal-footprint / MCU targets.
- **C API (`quickjs.h`)**:
  - `void JS_SetLazyCompile(JSRuntime *rt, JS_BOOL enabled);`
  - `JS_BOOL JS_GetLazyCompile(JSRuntime *rt);`
  - When compiled with `CONFIG_LAZY_COMPILE=0`, `JS_SetLazyCompile` is a no-op and `JS_GetLazyCompile` returns `0`.
- **CLI (`qjs`)**:
  - Enabled by default; pass `--no-lazy` to disable lazy pre-parsing at runtime.

## Tradeoffs

- **Cold compile vs. first-use / 100% execution**: Deferring function body codegen accelerates cold compilation and partial-use startup, and lowers peak compile-time heap. If 100% of flat functions in a bundle are invoked, total cumulative compile time includes both pre-parsing and first-call materialization (a small net overhead on flat scripts, while large-scope closure bundles still gain substantially from `VarHash`).
- **Source retention**: While unmaterialized lazy functions remain reachable, their shared ref-counted `JSLazySource` buffer stays alive until the last lazy function from that script is materialized or garbage-collected.

## Building & Testing

```sh
# Standard build and upstream + lazy regression tests
make -j4
make test
make test-lazy

# Minimal footprint / lazy compiled out
make clean && make -j4 CONFIG_NO_LAZY_COMPILE=y test test-lazy

# Sanitizer verification
make clean && make -j4 CONFIG_ASAN=y CONFIG_UBSAN=y test test-lazy
```
