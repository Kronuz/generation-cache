# generation-cache API

```cpp
namespace generation_cache {

template <typename Key, typename Value>
class Cache {
public:
    using Generation = std::uint64_t;

    struct Lookup {
        std::optional<Value> value;
        Generation generation;
    };

    static constexpr std::size_t stripes;  // 64 for a hashable Key, 1 otherwise

    Generation generation() const;
    std::optional<Value> get(const Key& key) const;
    Lookup get_with_generation(const Key& key) const;
    bool try_insert(const Key& key, Value value, Generation at_generation);
    bool erase(const Key& key);
    void clear();
    std::size_t size() const;
    std::size_t stripe(const Key& key) const;
};

} // namespace generation_cache
```

- **`generation()`**: the cache's clock, to snapshot it separately from a
  lookup. A snapshot is good for a `try_insert` of any key.
- **`get(key)`**: a plain lookup; `std::nullopt` on a miss.
- **`get_with_generation(key)`**: a lookup plus the clock it was read at, for a
  caller about to recompute on a miss.
- **`try_insert(key, value, at_generation)`**: commits only if, since
  `at_generation` was read, nothing invalidated the key's stripe: no `clear()`
  and no `erase` of any key in the same stripe. Returns whether it committed. A
  refused call never throws and never overwrites an entry.
- **`erase(key)`**: removes `key` and invalidates its stripe, so every fill of
  a key in that stripe read before the erase is refused, whether or not `key`
  was held. Fills of the other stripes still land. Returns whether an entry was
  removed.
- **`clear()`**: drops every entry and invalidates every stripe.
- **`size()`**: the current entry count.
- **`stripe(key)`**: the stripe of `key`, in `[0, stripes)`: keys of one stripe
  share their invalidation. It is fixed for the life of the cache, varies
  between caches, and takes no lock.

## Generations and stripes

One counter, the clock, orders every invalidation. Each stripe keeps the clock
value of its last invalidation, its stamp:

```text
erase(key):       clock += 1; stamp[stripe(key)] = clock; remove key
clear():          clock += 1; stamp[s] = clock for every s; remove all
generation():     clock
try_insert(key, value, g) commits iff  stamp[stripe(key)] <= g <= clock
```

A fill read at `g` before an invalidation of its stripe holds `g < stamp`, so
it is refused; one read after holds `g >= stamp` and lands. `g > clock` is a
value this cache never returned, and is refused. Every caller-visible
generation comes from the clock, so one snapshot serves every key, and a
stripe's generation is its stamp.

A hashable `Key` has 64 stripes, chosen by 6 bits of the table's seeded hash
(bits the table index does not use). An `erase` therefore refuses the fills in
flight of 1/64 of the keys, and a `clear()` all of them. A `Key` with only
`operator<` has one stripe: every `erase` refuses every fill in flight, as a
`clear()` does, and removes only its key. The stamps cost 512 bytes per cache.

## The reader pattern

```cpp
auto lookup = cache.get_with_generation(key);
if (lookup.value) {
    return *lookup.value;  // hit, no recompute
}
auto value = expensive_compute(key);  // reads whatever the current state is
cache.try_insert(key, value, lookup.generation);
return value;
```

The writer calls `cache.clear()` whenever the whole source state changes, or
`cache.erase(key)` when only the state behind `key` changes. If either lands
between `get_with_generation` and `try_insert` (because `expensive_compute` took
a while), the insert is dropped, and the next reader recomputes against the new
state instead of seeing a value computed from the old one. An `erase` refuses
only the fills of its key's stripe, so readers of other keys keep filling.

## Thread safety

All methods are thread-safe. One internal reader-writer lock guards the table
and the generation counter together, so a lookup and a `clear()` can never
interleave inconsistently. `get`, `get_with_generation`, `generation` and `size`
take it shared (`stripe` takes no lock), so readers run in parallel: a reader enters with one atomic add
and leaves with one subtract, so a lookup in a small cache costs about what the
lookup itself costs. `try_insert` and `clear` take it exclusively and wait only
for the readers already inside; a waiting writer holds new readers back, so
readers that overlap continuously cannot starve it, on every platform. `erase`
takes it exclusively too. A `Value` copy constructor, `std::hash` and
`operator==` run under the lock and must not call back into the same cache.

A value the cache stops holding is destroyed after the lock is released: the
entry an `erase` removes, every entry a `clear()` removes, the old value a
`try_insert` overwrites, and the old table a growing `try_insert` replaces
(copies of the entries, for a `Key` or `Value` whose move can throw). Inside the
table entries are moved, never copied, so what is destroyed under the lock is
moved-from. So a `Value` whose destructor is slow, or takes the cache's own lock
(a `std::shared_ptr` whose last reference frees a large record), stalls neither
readers nor writers, whether or not its move can throw. A refused `try_insert`
destroys its `value` after the lock too. The one exception is a `Value` with no
move constructor: its "move" is a copy, and the original is destroyed under the
lock.

## Exception safety

`try_insert` of a new key has the strong exception guarantee: if anything
throws (a `Key` copy, a `Value` move or copy, an allocation, the table's rehash),
the cache is unchanged and still usable. The rehash builds the new table
completely before it replaces the old one, and moves entries only when `Key` and
`Value` are nothrow-move-constructible, copying them otherwise. A move-only type
whose move can throw gets the basic guarantee instead, as with `std::vector`.
Constructing a `Cache` never throws.

An overwrite moves the old value out and the new one in, and an `erase` moves
its entry out and the entries after it in its probe run back over the gap (no
tombstones). With nothrow-move `Key` and `Value` neither can throw. Otherwise, if
a move throws, the cache drops every entry (destroyed after the lock, as
always), so no entry is left half-moved, and the exception propagates: a dropped
entry is a miss, never a wrong value. The stripe is invalidated before anything
is removed, so an `erase` that throws still refuses its stripe's fills in
flight. `clear()` does not throw.

## Storage and hashing

Entries have no exposed order. When `Key` has a `std::hash` and `operator==`,
they live in a small open-addressing table: linear probing, load <= 0.5, the
64-bit hash stored per slot, 4 slots allocated by the first insert, and an
erase that shifts the rest of its probe run back. The hash
is mixed with a seed drawn once per process (from `std::random_device`, mixed
with the clock, the thread id and an address, so an entropy source that fails
costs quality and never an exception) and varied per table, so the index of a
key is not a function of `std::hash` alone. The seed spreads the indexes of keys
whose `std::hash` values differ. Keys with equal `std::hash` values collide in
every cache, and the standard library's string hashes are unseeded, so a caller
that must withstand crafted keys needs its own `std::hash`. A `Key` with only
`operator<` uses `std::map`.
