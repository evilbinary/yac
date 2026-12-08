# Test262 runner

[Test262](https://github.com/tc39/test262) is the official ECMAScript
conformance suite. `run.mjs` runs a selected subset through the yac JS
translator/runtime and reports pass/fail by directory.

## Fetch

The checkout is large; use a sparse, blob-filtered clone under `build/`
(untracked):

```bash
git clone --depth 1 --filter=blob:none --sparse \
  https://github.com/tc39/test262.git build/test262
cd build/test262
git sparse-checkout set harness \
  test/language/expressions/addition \
  test/language/statements/if \
  test/built-ins/String/prototype/slice
```

Add/remove `test/...` directories as needed. The default directory list in
`run.mjs` covers arithmetic/relational/logical operators, core statements and
a first slice of String/Array prototype methods.

## Run

```bash
make js                       # build app/js/js.exe first
node tests/js262/run.mjs --root build/test262 --per-dir 5   # sample every directory
node tests/js262/run.mjs --root build/test262 --limit 100
node tests/js262/run.mjs --root build/test262 --dirs test/language/statements/if
node tests/js262/run.mjs --root build/test262 --filter String/prototype/slice --verbose
```

A test is considered passed when `app/js/js.exe --run` exits 0 and prints no
`THROW` / `error:` / `Test262Error` marker. Unsupported tests are skipped and
counted by reason instead of being reported as failures.

Currently skipped:

- negative/parse-error tests (`negative:`),
- module/async/generator features (`flags`, `features`),
- `eval` and `new Function`,
- tests needing harness includes other than `assert.js`/`sta.js`.

As the runtime grows, remove entries from `skipReason()` so the pass rate
tracks real ECMAScript conformance. These are external conformance runs;
project regressions still live in `tests/pkg/lang_js*.yac`.
