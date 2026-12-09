# Test262 runner

[Test262](https://github.com/tc39/test262) is the official ECMAScript
conformance suite. `run.mjs` runs a selected subset through the yac JS
translator/runtime and reports pass/fail by directory.

## Fetch

`make test-js262` fetches the checkout on first use. It is a sparse,
blob-filtered clone under `build/test262` containing `harness` plus the
directories in `tests/js262/dirs.mjs`. `DIRS=...` directories are fetched
automatically too:

```bash
make test-js262 LIMIT=100
make test-js262 DIRS=test/language/statements/if
```

To prefetch explicitly, or add a directory later:

```bash
node tests/js262/fetch.mjs --root build/test262
node tests/js262/fetch.mjs --dirs test/language/expressions/bitwise-and
```

The fetch script is idempotent; it only widens an existing checkout and skips
directories renamed or removed upstream.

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
