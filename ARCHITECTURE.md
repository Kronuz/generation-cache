# Architecture

The internals of `generation_cache`: one reader-writer lock guarding a table, a clock and one
stamp per stripe.
For usage see `README.md`; for the repo map and invariants see `AGENTS.md`.

## Shape

A single header, nothing else:

```
  generation_cache.hh   the templated Cache<Key, Value> class
```

No compiled translation unit, no external dependency. `generation_cache.hh`
includes only standard headers: `<array>`, `<atomic>`, `<chrono>`, `<cstdint>`,
`<functional>`, `<map>`, `<mutex>`, `<optional>`, `<random>`, `<shared_mutex>`
(for `std::shared_lock`), `<thread>`, `<type_traits>`, `<vector>`, and
`<utility>`.

## The problem this solves

A cache keyed by `Key` producing a `Value` usually has to answer: when is an
entry no longer good? Two common answers are "after N seconds" (TTL) and
"when something more recently used needs the slot" (LRU). Both rank entries
individually.

The motivating case here doesn't fit either model. Picture a server with one
piece of mutable state (a version counter, say) that changes in discrete
steps: an accepted write, a new commit. Many readers derive a `Value` (e.g.
a diff from some `Key`, a base version, to the current state) from that
state. Every `Value` computed before step N is valid until step N+1 arrives,
and then EVERY one of them is wrong at once, regardless of how recently or
often each was used. There is no partial staleness and no useful recency
ordering. An entry is either exactly current or completely wrong.

So the right invalidation unit isn't the entry, it's the whole cache, and the
right trigger isn't time or access pattern, it's "the thing I was computed
from changed." `clear()` is that trigger, and a generation counter is what
lets a result computed from the OLD state recognize, after the fact, that it
arrived too late to be trusted.

## The race `clear()` has to defend against

A naive version of this cache, a plain `std::map` behind a mutex with
`clear()` to invalidate, has a real bug. A reader's full sequence is:

1. Look up `key`; miss.
2. Compute `value` (this can take real time: parsing, merging, serializing).
3. Insert `(key, value)`.

If a writer's `clear()` runs between steps 1 and 3, the reader's step-3
insert lands AFTER the clear and repopulates the cache with a value computed
against the state that just became stale -- silently, with no signal that
anything went wrong. The cache now serves wrong data to every subsequent
reader until the NEXT write happens to clear it out again.

`generation_cache` closes this with one counter:

```cpp
Generation generation() const;            // read under the mutex
bool try_insert(Key, Value, Generation);  // commits only if generation matches now
void clear();                             // bumps the generation
```

A reader captures the generation at step 1 (bundled into `get_with_generation`'s
return value, so there is no separate call and no window between the lookup
and the snapshot). At step 3, `try_insert` compares that captured value
against the CURRENT generation under the same mutex `clear()` uses. If a
`clear()` ran in between, the generation moved, the insert is silently
rejected, and the next reader recomputes against the now-current state
instead. The race becomes a detectable, cheap-to-check condition, without
holding a lock across the whole compute.

## Forgetting one key: erase and the stripes

Some sources change one key at a time: a record is rewritten, a path is deleted. `clear()` would
then refuse every fill in flight on every key for one key's change. `erase(key)` removes one key
and refuses only the fills of keys that share its stripe.

The generation is a clock that every invalidation advances, and each of the 64 stripes keeps the
clock value of its last invalidation, its stamp:

```text
erase(key):  clock += 1; stamp[stripe(key)] = clock; remove key
clear():     clock += 1; stamp[s] = clock for every s; remove all
try_insert(key, value, g) commits iff  stamp[stripe(key)] <= g <= clock
```

A reader still snapshots one number, the clock, so `get_with_generation` reads the same single
word as before and computes no stripe; `try_insert`, already exclusive, computes the key's hash
once (before taking the lock) and checks one stamp. A fill read before an invalidation of its
stripe has `g < stamp` and is refused; a fill read after it has `g >= stamp` and lands, whatever
happened to other stripes. The check runs under the same exclusive lock as the invalidations, so
it is race-free for the same reason the whole-cache case is.

The erase moves its stripe even when the key is absent: a fill in flight for a key the cache
does not hold yet is as stale as one for a key it holds. The stripe is six bits of the table's
seeded hash (bits 1 to 6; the table index uses the top bits), so it varies between caches and a
key set cannot be chosen to land in one stripe without knowing the seed. 64 stripes bound an
erase's collateral refusals to 1/64 of the fills in flight, for 512 bytes of stamps per cache. A
`Key` with only `operator<` has no hash and one stripe, where an erase refuses every fill in
flight.

## Dropping values after the lock

A value the cache stops holding may be expensive to destroy: the last reference to a large
record, or a destructor that takes the cache's own lock. So no live value is destroyed under the
lock. `try_insert`, `erase` and `clear()` each declare a `removed` (the table's type of what it
drops) before the lock and hand it what they stop holding: `erase` the removed entry, an
overwrite the old value, `grow()` the old table (copies of the entries when `Key` or `Value`
can throw on a move), and `clear()` or a throwing move the whole table. Inside the table entries
move, never copy, so what is destroyed under the lock is moved-from. `removed` and a refused
`value` are destroyed after the lock is released, so the exclusive hold covers only moves. A
`Value` with no move constructor is the exception: its move is a copy.

## One lock, shared for reads

The table, the clock and the stamps are guarded by one reader-writer lock
(`detail::rw_lock`). Readers (`get`, `get_with_generation`, `generation`,
`size`) take it shared; `try_insert`, `erase` and `clear` take it exclusively,
and `try_insert` checks the stamps under that exclusive lock, so the check stays
race-free against `erase` and `clear()`, the property the whole design depends on. A
reader's table probe is short, so a single lock is enough; there is no
finer-grained locking.

The lock is one atomic word and one `std::mutex`. A reader adds 1 to the word
and, if the writer flag is not set, is in; it leaves by subtracting 1. A writer
takes the mutex, sets the flag with an atomic or, and waits (spinning, then
yielding) until the readers inside have left; it clears the flag and releases
the mutex when it is done. A reader that finds the flag set takes its add back,
waits for the mutex, and adds again while holding it, which cannot meet the flag:
no writer sets it without the mutex. So a waiting writer holds new readers back,
a stream of readers cannot starve a writer, and a writer waits only for the
readers already inside. `std::shared_mutex` makes two mutex round trips per
shared lock on libc++, and leaves its fairness to the platform (glibc prefers
readers); on a short critical section the lock's own cost shows, so this one
spends one atomic operation to enter and one to leave.

## Container choice

No iteration order is exposed, so the container is free. A hashable `Key`
(`std::hash` plus `==`) uses `detail::hash_entries`: linear probing, load <= 0.5,
the first insert allocating 4 slots and each growth doubling,
the mixed 64-bit hash kept in each slot so most probes never touch the key, and
an erase that shifts the rest of its probe run back over the gap (an entry moves
unless its home lies cyclically between the gap and its slot), so there are no
tombstones and `find` is the same loop with or without erases. Entries shift
by move; if a move throws (a type whose move can), the whole table goes to the
caller's `removed`, so no entry is left half-moved, and the exception
propagates. An overwrite does the same on a throw. Any
other `Key` uses `detail::ordered_entries`, a thin `std::map` adapter. The
table mixes a seed into `std::hash` before probing: one value drawn per process
on first use (`detail::process_seed`: `std::random_device`, the clock, the
thread id and an address, mixed; a failing entropy source costs quality, not an
exception, so constructing a `Cache` never throws), varied by the table's
address. The seed moves the table index of keys with different `std::hash`
values. It cannot separate keys whose `std::hash` values are equal, so it
does not defend against a hash function whose collisions can be computed.
`insert_or_assign`
looks for the key first, so an overwrite never grows the table, and constructs a
new entry before it publishes the slot's hash and bumps the size, so a throwing
`Key` copy leaves the table unchanged. `grow()` builds the next table
in a local vector (new shift included) and swaps it in only after every entry is
placed, so a throw while allocating or moving leaves the old table untouched. It
moves entries when `Key` and `Value` are both nothrow-move-constructible and
copies them otherwise (the decision is per pair, never per member, so a failed
copy never follows a moved-from key); a move-only type whose move can throw has
no safe choice and gets the basic guarantee, as `std::vector` does.
`ordered_entries` uses `std::map::try_emplace`, which builds a new node from
the value before linking it, and only for a new key.

## Why no built-in size bound

A size cap requires an eviction policy, and this cache deliberately has none
of its own: it isn't recency-based (LRU) or age-based (TTL) by design, and a
count-based cap ("drop the Nth-to-last inserted") would need to rank entries
some other way, reintroducing the complexity this cache exists to avoid.

In the motivating case, the bound comes from upstream: the Detent
distributor this was extracted from only ever composes diffs from a bounded
sliding window of retained history (`max_diff_history` entries), so at most
that many distinct `Key`s are ever reachable at once. The cache is
implicitly bounded by its caller's own domain, without needing to track or
enforce a bound itself. A caller without such a natural bound needs its own
cap, layered on top (e.g. clearing early if `size()` crosses a threshold).
