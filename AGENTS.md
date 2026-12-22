# AGENTS.md

Working notes for agents modifying this repository. For the design read
`ARCHITECTURE.md`; for usage read `README.md`. This file covers the repo layout,
how to build and test, the invariants you must not break, and the traps that are
easy to fall into.

## Repo map

```
generation_cache.hh   The whole library: templated Cache<Key, Value>.
test/test.cc          Runnable smoke test: hit/miss, clear(), stale-insert
                       rejection, erase and its stripe, where dropped values
                       are destroyed (with destructors that re-enter the
                       cache), and threaded try_insert/erase/clear races (run
                       under TSan/ASan in CI).
test/differential.cc   Differential test against a frozen reference cache and
                       a model of erase and the stripes (EraseModel); CTest
                       test `generation_cache_differential`.
test/exception_safety.cc  Injects throwing Key/Value copies and moves and
                       bad_alloc across several rehashes, erases and
                       overwrites; checks a std::map model after every
                       failure; CTest test `generation_cache_exception_safety`.
test/lock.cc           The reader-writer lock: readers share, a writer is
                       exclusive, a waiting writer holds new readers back,
                       nobody starves; CTest test `generation_cache_lock`, the
                       program to run under TSan.
test/first_insert.cc    The table allocates nothing until the first insert, then 4
                       slots, and doubles; CTest test `generation_cache_first_insert`.
test/seed.cc           Constructing a Cache cannot throw when the entropy source
                       does (GENERATION_CACHE_ENTROPY); CTest test
                       `generation_cache_seed`.
bench/bench.cc         Benchmark against a std::map + std::mutex cache and,
                       when abseil is found, absl::flat_hash_map behind a mutex and
                       a shared_mutex, with small-cache rows; it first checks that
                       every comparator returns Cache's results (`check` runs only
                       that; CTest test `generation_cache_bench_check`). Target
                       `generation_cache_bench`, built with
                       GENERATION_CACHE_BUILD_BENCH=ON.
examples/demo.cc       A runnable tour (not a test): a warm cache, a source
                       change, a recompute.
CMakeLists.txt         Header-only INTERFACE target `generation_cache`
                       (+ alias generation_cache::generation_cache); no
                       FetchContent, no external dependency; CTest test
                       `generation_cache`.
LICENSE                MIT, Copyright (c) 2026 Germán Méndez Bravo.
README.md              What it is, install, usage, API, performance, what it isn't.
CHANGELOG.md           Dated changes.
ARCHITECTURE.md        Internal design: the race clear() defends against,
                       the stripes, dropping values after the lock, the
                       reader-writer lock, the container, why no built-in size bound.
docs/API.md            The API's contract: generations and stripes, thread and
                       exception safety.
docs/perf/README.md    Benchmark results and the erase A/B.
```

Header-only. There is no `.cc` to compile; `generation_cache.hh` is both the
declaration and the implementation. The CMake target is an `INTERFACE`
library purely for the include path and the C++ standard requirement.

## Build and run the test

```sh
cmake -B build && cmake --build build && ctest --test-dir build
```

No network is needed. Expected output ends with `all generation-cache tests
passed`, exit 0. The test target is `generation_cache_test`; the registered
CTest name is `generation_cache`. The test and demo are only added when this
repo is the top-level project (`CMAKE_SOURCE_DIR STREQUAL
CMAKE_CURRENT_SOURCE_DIR`), so a consumer vendoring it via `FetchContent`
won't build them.

For the threaded race test, also run under TSan to actually catch a data
race, not just the deterministic assertions:

```sh
cmake -B build-tsan -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build build-tsan && ./build-tsan/generation_cache_test
```

**Docker note:** if the TSan binary crashes with `FATAL: ThreadSanitizer:
unexpected memory mapping ...` inside a container, that's a known
Docker+TSan+ASLR interaction, not a bug here -- confirmed by a bare
`#include <thread>` hello-world segfaulting identically under the same
flags. Work around it with `setarch $(uname -m) -R <binary>` (disables
ASLR) rather than chasing it as a code issue.

## Dependencies

None beyond the standard library (ARCHITECTURE.md lists the headers). C++17
is the floor (`std::optional`, `std::shared_lock`); nothing here needs C++20.
No FetchContent and no third-party library in the library target; the
benchmark alone uses abseil, found with `find_package` and optional.

## Conventions

- **C++17**, not 20 -- this is simple enough it doesn't need concepts,
  `<=>`, or anything newer, and C++17 is a lower bar for a consumer to
  clear. Don't raise it without a real reason.
- Tabs for indentation, double quotes in code, no em dashes in prose.
- MIT-licensed; keep the copyright header (Copyright (c) 2026 Germán Méndez
  Bravo) on source files.
- One `detail::rw_lock` guards the table, the clock and the stripe stamps
  together (see ARCHITECTURE.md's "One lock, shared for reads"). Readers take
  it shared; `try_insert`, `erase` and `clear` take it exclusively. Don't split it into
  per-bucket locks: the generation check's race-freedom depends on one lock.
  `test/lock.cc` is the lock's own test; run it under ThreadSanitizer after any
  change to `rw_lock`, and keep a reader's re-add under the mutex (its
  correctness argument is in the header).
- Constructing a `Cache` does not throw. The hash seed comes from
  `detail::process_seed()`, which swallows a failing entropy source;
  `GENERATION_CACHE_ENTROPY` names the source (`test/seed.cc` makes it throw).

## Load-bearing invariants

- **`try_insert` must check `stamp[stripe(key)] <= g <= clock` under the
  SAME lock that `erase` and `clear()` advance the clock and stamp under.**
  This is the entire reason the class exists; breaking this reintroduces the
  exact race described in ARCHITECTURE.md (a stale compute resurrecting after
  an invalidation). `erase` stamps its key's stripe whether or not the key is
  held; `clear()` stamps every stripe.
- **`get_with_generation` must read the value and the clock under one
  lock acquisition, not two.** Taking the lock twice (once for the table,
  once for the clock) reopens a window for an invalidation to land in
  between, making the returned `(value, generation)` pair internally
  inconsistent.
- **`erase` and `clear()` must both remove AND stamp, atomically with respect
  to any `try_insert`.** Doing one without the other (e.g. a "fast clear" that
  only bumps the clock and lazily drops entries) would need every read path to
  also re-check staleness per entry, which this design deliberately avoids by
  making each invalidation a hard cutover.
- **A stripe is a function of the stored hash alone** (bits 1-6, which the
  table index never uses), so a grow, shift or clear cannot move a key between
  stripes.
- **No live value is destroyed under the lock.** Every mutation hands what it
  stops holding (an erased entry, an overwritten value, the table `grow()`
  leaves, the whole table on `clear()` or a throwing move) to the caller's
  `removed`, declared before the lock; inside the table entries move, never
  copy. `test/test.cc` (`drops_after_release`) checks every site, with
  destructors that re-enter the cache.
- **`grow()` builds the whole new table before it touches the old one.**
  Never mutate `slots_`, `shift_` or `bits_` before every entry is placed,
  and never move entries unless both `Key` and `Value` are nothrow-move
  (copy otherwise). A throw mid-rehash must leave the cache as it was;
  `test/exception_safety.cc` fails if it does not. `erase`'s shift and an
  overwrite move instead, and a throwing move empties the table into
  `removed`: no slot may keep a half-moved entry.
- **Don't add an eviction policy (LRU/TTL/LFU/size cap) to this class.**
  That's a different, already-solved problem --
  [`lru-cache`](https://github.com/Kronuz/lru-cache) -- with a
  fundamentally different invalidation shape (rank individual entries,
  evict the worst-ranked one) than this class's (invalidate everything at
  once, in response to one external event). See this repo's own
  README "What it isn't" section and `lru-cache`'s own policy-callback
  design (its `OnDrop`/`OnGet` callbacks) if a ranked-eviction need shows
  up -- it's very likely the right tool already, not a reason to grow this
  one.

## Traps

- **A `try_insert` with a stale generation is not an error.** It's the
  expected, silent outcome of a benign race (a write landed while a reader
  was computing). Don't make it throw, log, or return an error code wired
  to anything user-visible by default -- a caller that wants to know can
  check the bool return value.
- **This is not a drop-in replacement for `lru-cache`.** If you're tempted
  to use this where you actually want size-bounded or recency-bounded
  eviction, you want `lru-cache` instead; see README's "What it isn't".

## Standalone vs. Detent

This was extracted from [Detent](https://github.com/Kronuz/Detent)'s
`detentd` distributor, where an ad hoc composed-diff cache (keyed by a
poller's last-known version, cleared on every accepted write) had exactly
this shape and this race. The extracted version here is written fresh and
generalized (`Key`/`Value` template parameters instead of
`std::uint64_t`/a Detent-specific patch type); it is not a verbatim copy
the way some other libraries in this collection are extractions of
pre-existing Xapiand code.

## CI

The shared cpp-libraries workflow runs on pushes, pull requests, manual dispatch and nightly. It builds and tests Linux GCC/Clang and ARM64, both macOS architectures and FreeBSD, plus Linux ASan/UBSan and TSan. Keep the threaded stale-insert race in the sanitizer jobs; a local smoke pass alone does not qualify changes to synchronization.
