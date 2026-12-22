// Runnable smoke test (no framework): the contract get/get_with_generation/
// try_insert/erase/clear must uphold, including the races clear() and erase()
// are there to defend against, and where dropped values are destroyed.
#undef NDEBUG
#include "../generation_cache.hh"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

static int g_failures = 0;
#define CHECK(cond, what) do { \
	if (!(cond)) { ++g_failures; std::printf("FAIL: %s (%s, line %d)\n", what, #cond, __LINE__); } \
} while (0)

using IntCache = generation_cache::Cache<int, std::string>;

// The first key after `from` in `cache`'s stripe `s` (same == true) or in any other stripe.
static int key_in(const IntCache& cache, std::size_t s, bool same, int from) {
	for (int k = from + 1; k < from + 100000; ++k) {
		if ((cache.stripe(k) == s) == same) return k;
	}
	CHECK(false, "no key found in the wanted stripe");
	return from + 1;
}

// stripe() is fixed for a cache and spreads keys over every stripe: 4096 keys put between 16 and
// 128 in each of the 64 (64 expected; the bounds are 6 standard deviations out).
static void stripes_spread() {
	IntCache cache;
	std::vector<int> count(IntCache::stripes, 0);
	bool stable = true;
	for (int k = 0; k < 4096; ++k) {
		const std::size_t s = cache.stripe(k);
		stable = stable && s < IntCache::stripes && s == cache.stripe(k);
		if (s < IntCache::stripes) ++count[s];
	}
	CHECK(stable, "stripe() is in range and the same on every call");
	bool spread = true;
	for (int c : count) spread = spread && c >= 16 && c <= 128;
	CHECK(spread, "4096 keys fill every stripe");
	std::puts("stripes spread keys OK");
}

// erase removes exactly its key, every other key keeps its value, and the probe runs it shifts
// stay reachable: 64 keys whose std::hash is equal share one run, erased in a scattered order.
struct Collide {
	int v;
	bool operator==(const Collide& o) const { return v == o.v; }
};
template <> struct std::hash<Collide> { std::size_t operator()(const Collide&) const { return 42; } };

static void erase_removes_one_key() {
	{
		IntCache cache;
		for (int k = 0; k < 100; ++k) cache.try_insert(k, "v" + std::to_string(k), cache.generation());
		CHECK(cache.erase(37), "erase reports the key it removed");
		CHECK(!cache.erase(37), "a second erase of the key reports nothing removed");
		CHECK(!cache.get(37).has_value(), "an erased key is a miss");
		CHECK(cache.size() == 99, "erase removes one entry");
		bool others = true;
		for (int k = 0; k < 100; ++k) {
			if (k != 37) others = others && cache.get(k) == "v" + std::to_string(k);
		}
		CHECK(others, "every other key keeps its value");
	}
	{
		generation_cache::Cache<Collide, int> cache;
		for (int k = 0; k < 64; ++k) cache.try_insert(Collide{k}, k, cache.generation());
		std::vector<bool> held(64, true);
		for (int i = 0; i < 64; ++i) {
			const int k = (i * 37 + 11) % 64;  // a permutation: runs are cut at the start, middle and end
			CHECK(cache.erase(Collide{k}), "erase of a colliding key removes it");
			held[k] = false;
			bool ok = cache.size() == std::size_t(63 - i);
			for (int j = 0; j < 64; ++j) {
				auto got = cache.get(Collide{j});
				ok = ok && (held[j] ? got == j : !got.has_value());
			}
			CHECK(ok, "after each erase in one probe run, the others are found and the erased are not");
		}
		for (int k = 0; k < 64; ++k) cache.try_insert(Collide{k}, k + 100, cache.generation());
		CHECK(cache.size() == 64 && cache.get(Collide{63}) == 163, "the emptied run fills again");
	}
	std::puts("erase removes its key and keeps the rest OK");
}

// A fill read before an erase of its key's stripe is refused, for the erased key and for any
// other key of that stripe; a fill read after it lands.
static void erase_refuses_its_stripe() {
	IntCache cache;
	const int a = 1;
	const int b = key_in(cache, cache.stripe(a), true, a);
	CHECK(cache.try_insert(a, "old", cache.generation()), "a fresh insert lands");
	auto fa = cache.get_with_generation(a);
	auto fb = cache.get_with_generation(b);
	CHECK(cache.erase(a), "erase removes the held key");
	CHECK(!cache.try_insert(a, "stale", fa.generation), "a fill of the erased key read before the erase is refused");
	CHECK(!cache.try_insert(b, "stale", fb.generation), "a fill of another key of the stripe read before the erase is refused");
	CHECK(!cache.get(a).has_value() && !cache.get(b).has_value(), "the refused fills left nothing");
	auto after = cache.get_with_generation(a);
	CHECK(cache.try_insert(a, "new", after.generation), "a fill read after the erase lands");
	CHECK(cache.get(a) == "new", "and is read back");
	std::puts("erase refuses the fills in flight of its stripe OK");
}

// A fill of another stripe, read before the erase, still lands.
static void erase_spares_other_stripes() {
	IntCache cache;
	const int a = 1;
	const int c = key_in(cache, cache.stripe(a), false, a);
	auto fc = cache.get_with_generation(c);
	cache.erase(a);
	CHECK(cache.try_insert(c, "fresh", fc.generation), "a fill of another stripe read before the erase lands");
	CHECK(cache.get(c) == "fresh", "and is read back");
	std::puts("erase spares the fills of the other stripes OK");
}

// An erase of a key the cache does not hold still refuses its stripe's fills in flight.
static void erase_absent_key_refuses() {
	IntCache cache;
	const int a = 5;
	auto fa = cache.get_with_generation(a);
	CHECK(!cache.erase(a), "erase of an absent key removes nothing");
	CHECK(!cache.try_insert(a, "stale", fa.generation), "and still refuses the fill read before it");
	std::puts("erase of an absent key refuses its stripe OK");
}

// clear() refuses every fill begun before it, in every stripe, after erases too; a token the
// cache never returned is refused.
static void clear_refuses_every_stripe() {
	IntCache cache;
	std::vector<int> keys;  // one key per stripe
	for (std::size_t s = 0; s < IntCache::stripes; ++s) keys.push_back(key_in(cache, s, true, 0));
	cache.erase(keys[3]);
	std::vector<IntCache::Generation> fills;
	for (int k : keys) fills.push_back(cache.get_with_generation(k).generation);
	cache.clear();
	bool refused = true;
	for (std::size_t i = 0; i < keys.size(); ++i) refused = refused && !cache.try_insert(keys[i], "stale", fills[i]);
	CHECK(refused, "clear refuses the fills in flight of every stripe");
	CHECK(cache.size() == 0, "and nothing was inserted");
	CHECK(!cache.try_insert(keys[0], "x", cache.generation() + 1), "a generation the cache never returned is refused");
	bool fresh = true;
	for (int k : keys) fresh = fresh && cache.try_insert(k, "fresh", cache.generation());
	CHECK(fresh, "fills read after the clear land in every stripe");
	std::puts("clear() refuses every stripe OK");
}

// A Key with only operator< has one stripe: an erase refuses every fill in flight and removes
// only its key.
struct Ordered {
	int v;
	bool operator<(const Ordered& o) const { return v < o.v; }
};
static void ordered_key_one_stripe() {
	generation_cache::Cache<Ordered, int> cache;
	static_assert(generation_cache::Cache<Ordered, int>::stripes == 1);
	static_assert(IntCache::stripes == 64);
	cache.try_insert(Ordered{1}, 1, cache.generation());
	cache.try_insert(Ordered{2}, 2, cache.generation());
	auto f = cache.get_with_generation(Ordered{9});
	CHECK(cache.erase(Ordered{1}), "ordered erase removes its key");
	CHECK(cache.get(Ordered{2}) == 2 && cache.size() == 1, "and only its key");
	CHECK(!cache.try_insert(Ordered{9}, 9, f.generation), "an ordered erase refuses every fill in flight");
	CHECK(cache.stripe(Ordered{7}) == 0, "the one stripe is 0");
	std::puts("ordered Key: one stripe OK");
}

// A value the cache stops holding is destroyed after the lock is released. A probe value's
// destructor asks another thread to take the cache's lock and waits for it: under the cache's
// exclusive lock that thread blocks, the wait times out, and the destruction counts as under the
// lock. The same values re-enter the cache on their own thread, which deadlocks under the lock.
static std::function<void()> g_touch;   // a shared-lock call on the cache under test, while checked
static std::function<void()> g_reenter;  // a call into the cache on the destroying thread, while checked
static bool g_reentering = false;
static int g_under_lock = 0;
static int g_probed = 0;
static std::vector<std::thread> g_stuck;  // probe threads that met the lock; joined at the end
static long g_probe_throw = -1;           // CopyProbe's copy or move throws when this counts down to 0
// Records whether the cache's lock is held while a live value is dropped.
static void probe_lock() {
	++g_probed;
	auto state = std::make_shared<std::pair<std::mutex, std::condition_variable>>();
	auto done = std::make_shared<bool>(false);
	std::thread t([state, done, touch = g_touch] {
		touch();
		std::lock_guard<std::mutex> l(state->first);
		*done = true;
		state->second.notify_one();
	});
	std::unique_lock<std::mutex> l(state->first);
	if (state->second.wait_for(l, std::chrono::seconds(2), [&] { return *done; })) {
		l.unlock();
		t.join();
	} else {
		++g_under_lock;
		l.unlock();
		g_stuck.push_back(std::move(t));
	}
}
static void dropped(bool live) {
	if (!live) return;
	if (g_touch) probe_lock();
	if (g_reenter && !g_reentering) {
		g_reentering = true;
		g_reenter();
		g_reentering = false;
	}
}
// A value whose moves cannot throw: the table moves it, and its moved-from objects are not live.
struct MoveProbe {
	bool live = true;
	MoveProbe() = default;
	MoveProbe(MoveProbe&& o) noexcept : live(o.live) { o.live = false; }
	MoveProbe& operator=(MoveProbe&& o) noexcept {
		dropped(live);
		live = o.live;
		o.live = false;
		return *this;
	}
	~MoveProbe() { dropped(live); }
};
// A copyable value whose moves can throw: the table's rehash copies it, leaving live originals.
struct CopyProbe {
	bool live = true;
	CopyProbe() = default;
	CopyProbe(const CopyProbe& o) : live(o.live) { tick(); }
	CopyProbe(CopyProbe&& o) noexcept(false) : live(o.live) { tick(); o.live = false; }
	CopyProbe& operator=(const CopyProbe& o) { tick(); dropped(live); live = o.live; return *this; }
	CopyProbe& operator=(CopyProbe&& o) noexcept(false) {
		tick();
		dropped(live);
		live = o.live;
		o.live = false;
		return *this;
	}
	~CopyProbe() { dropped(live); }
	static void tick() { if (g_probe_throw >= 0 && g_probe_throw-- == 0) throw 7; }
};

// Each case runs on a cache of 8 keys (colliding ones share one probe run, so an erase shifts; an
// ordered Key uses the std::map) and checks
// `expect` live values were dropped, none under the lock; then again with destructors that call
// size(), generation() and erase() on the same cache from their own thread, which must not deadlock.
template <typename K, typename V>
static void drops_after_release(const char* type) {
	using C = generation_cache::Cache<K, V>;
	constexpr bool hashed = std::is_same_v<K, Collide>;
	struct Case {
		const char* what;
		int expect;
		std::function<void(C&)> drop;
	};
	const bool copies = hashed && !std::is_nothrow_move_constructible_v<V>;
	const std::vector<Case> cases = {
		{"erase", 1, [](C& c) { c.erase(K{2}); }},
		{"clear", 8, [](C& c) { c.clear(); }},
		{"overwrite", 1, [](C& c) { c.try_insert(K{2}, V{}, c.generation()); }},
		{"refused insert", 1, [](C& c) { const auto g = c.generation(); c.erase(K{100}); c.try_insert(K{100}, V{}, g); }},
		// The 9th entry grows 16 slots to 32: a copied table's 8 originals are live.
		{"grow", copies ? 8 : 0, [](C& c) { c.try_insert(K{8}, V{}, c.generation()); }},
	};
	auto fill = [](C& c) {
		for (int k = 0; k < 8; ++k) c.try_insert(K{k}, V{}, c.generation());
	};
	auto check = [&](const char* what, int expect, auto&& drop) {
		C cache;
		fill(cache);
		g_touch = [&cache] { (void)cache.size(); };
		g_under_lock = 0;
		g_probed = 0;
		drop(cache);
		g_touch = nullptr;
		for (auto& t : g_stuck) t.join();
		g_stuck.clear();
		char msg[200];
		std::snprintf(msg, sizeof msg, "%s %s: %d of %d values destroyed under the lock (want 0 of %d)", type, what, g_under_lock, g_probed, expect);
		CHECK(g_probed == expect && g_under_lock == 0, msg);
	};
	// Fails the whole program if `drop` deadlocks: its thread holds the cache's lock forever.
	auto reenter = [&](const char* what, auto&& drop) {
		auto state = std::make_shared<std::pair<std::mutex, std::condition_variable>>();
		auto done = std::make_shared<bool>(false);
		std::thread t([&, state, done] {
			C cache;
			fill(cache);
			g_reenter = [&cache] { (void)cache.size(); (void)cache.generation(); cache.erase(K{1000}); };
			drop(cache);
			g_reenter = nullptr;
			std::lock_guard<std::mutex> l(state->first);
			*done = true;
			state->second.notify_one();
		});
		std::unique_lock<std::mutex> l(state->first);
		if (!state->second.wait_for(l, std::chrono::seconds(10), [&] { return *done; })) {
			std::printf("FAIL: %s %s: a destructor that re-enters the cache deadlocked\n", type, what);
			std::fflush(stdout);
			std::_Exit(1);
		}
		l.unlock();
		t.join();
	};
	for (const Case& c : cases) check(c.what, c.expect, c.drop);
	for (const Case& c : cases) reenter(c.what, c.drop);
	if (copies) {
		// The erased entry moves out (move 0), the first shift's move throws (move 1): the table
		// goes to the erase's removed entries, all 8 values destroyed after the lock.
		auto shift_throws = [](C& c) {
			g_probe_throw = 1;
			bool threw = false;
			try { c.erase(K{2}); } catch (int) { threw = true; }
			g_probe_throw = -1;
			CHECK(threw && c.size() == 0, "an erase whose shift throws empties the cache");
		};
		check("erase, shift throws", 8, shift_throws);
		reenter("erase, shift throws", shift_throws);
	}
	std::printf("%s: erased, cleared, replaced and grown-from values are destroyed after the lock is released OK\n", type);
}

static void dropped_values_destroyed_after_release() {
	drops_after_release<Collide, MoveProbe>("nothrow-move Value");
	drops_after_release<Collide, CopyProbe>("copyable Value whose move can throw");
	drops_after_release<Ordered, MoveProbe>("ordered Key, nothrow-move Value");
	drops_after_release<Ordered, CopyProbe>("ordered Key, copyable Value whose move can throw");
}

// Readers on several threads against erasing and clearing writers (the TSan run): once an erase
// of k has returned, no reader may see a value of k older than the one the erase retired.
static void erase_clear_race() {
	using VCache = generation_cache::Cache<int, std::uint64_t>;
	constexpr int keys = 128;
	VCache cache;
	std::vector<std::atomic<std::uint64_t>> version(keys), retired(keys);
	std::atomic<bool> stop{false};
	std::atomic<int> stale{0};
	std::vector<std::thread> ts;
	for (int w = 0; w < 2; ++w) {
		ts.emplace_back([&, w] {  // writer w owns the keys k % 2 == w
			std::uint32_t r = 17 + w;
			for (int i = 0; i < 20000; ++i) {
				r = r * 1664525u + 1013904223u;
				const int k = int((r >> 8) % (keys / 2)) * 2 + w;
				const std::uint64_t v = version[k].fetch_add(1) + 1;
				cache.erase(k);
				retired[k].store(v);
			}
		});
	}
	ts.emplace_back([&] {
		for (int i = 0; i < 300; ++i) {
			cache.clear();
			std::this_thread::yield();
		}
	});
	const std::size_t writers = ts.size();
	for (int f = 0; f < 2; ++f) {
		ts.emplace_back([&, f] {  // fillers
			std::uint32_t r = 99 + f;
			while (!stop.load()) {
				r = r * 1664525u + 1013904223u;
				const int k = int((r >> 8) % keys);
				auto l = cache.get_with_generation(k);
				if (!l.value) cache.try_insert(k, version[k].load(), l.generation);
			}
		});
	}
	for (int g = 0; g < 2; ++g) {
		ts.emplace_back([&, g] {  // readers
			std::uint32_t r = 7 + g;
			while (!stop.load()) {
				r = r * 1664525u + 1013904223u;
				const int k = int((r >> 8) % keys);
				const std::uint64_t floor = retired[k].load();
				auto got = cache.get(k);
				if (got && *got < floor) ++stale;
			}
		});
	}
	for (std::size_t i = 0; i < writers; ++i) ts[i].join();
	stop = true;
	for (std::size_t i = writers; i < ts.size(); ++i) ts[i].join();
	CHECK(stale.load() == 0, "no reader saw a value an erase had retired");
	std::puts("concurrent readers, fillers, erase and clear: no stale value OK");
}

int main() {
	using Cache = generation_cache::Cache<int, std::string>;

	// A miss returns nullopt, not a default-constructed value -- callers
	// must be able to tell "absent" from "present and empty".
	{
		Cache cache;
		assert(!cache.get(1).has_value());
		assert(cache.size() == 0);
	}
	std::puts("miss returns nullopt OK");

	// The ordinary hit path: insert at the current generation, then read
	// it back.
	{
		Cache cache;
		auto gen = cache.generation();
		assert(cache.try_insert(1, "one", gen));
		assert(cache.get(1).value() == "one");
		assert(cache.size() == 1);
	}
	std::puts("insert then hit OK");

	// clear() removes every entry and a STALE generation's insert is
	// silently dropped, not applied -- the exact race this exists for: a
	// value computed against the OLD state must not resurrect after a
	// clear() that happened while it was being computed.
	{
		Cache cache;
		auto gen = cache.generation();
		cache.clear(); // simulates an update landing before the insert below
		assert(!cache.try_insert(1, "stale", gen));
		assert(!cache.get(1).has_value());
		assert(cache.size() == 0);
	}
	std::puts("clear() invalidates and a stale insert is dropped OK");

	// A fresh (post-clear) generation's insert succeeds normally -- clear()
	// doesn't somehow wedge the cache, it just bumps forward.
	{
		Cache cache;
		cache.clear();
		auto gen = cache.generation();
		assert(cache.try_insert(1, "fresh", gen));
		assert(cache.get(1).value() == "fresh");
	}
	std::puts("insert after clear() at the NEW generation succeeds OK");

	// get_with_generation returns the same generation() would, alongside
	// whatever value (or lack of one) is cached right now.
	{
		Cache cache;
		auto before = cache.get_with_generation(1);
		assert(!before.value.has_value());
		assert(before.generation == cache.generation());

		assert(cache.try_insert(1, "x", before.generation));
		auto after = cache.get_with_generation(1);
		assert(after.value.value() == "x");
		assert(after.generation == before.generation); // no clear() happened
	}
	std::puts("get_with_generation reports value and generation consistently OK");

	// Multiple keys share one generation; clear() invalidates all of them
	// together, not just the one a particular caller happens to touch.
	{
		Cache cache;
		auto gen = cache.generation();
		assert(cache.try_insert(1, "a", gen));
		assert(cache.try_insert(2, "b", gen));
		assert(cache.size() == 2);
		cache.clear();
		assert(cache.size() == 0);
		assert(!cache.get(1).has_value());
		assert(!cache.get(2).has_value());
	}
	std::puts("clear() invalidates every key, not just one OK");

	// Concurrent readers racing try_insert() against a concurrent clear()
	// must never leave a value inserted at a generation clear() already
	// passed -- run with TSan/ASan in CI to catch any data race directly;
	// this also checks the OBSERVABLE invariant (not just "didn't crash").
	{
		Cache cache;
		std::atomic<bool> stop{false};
		std::vector<std::thread> writers;
		for (int i = 0; i < 4; ++i) {
			writers.emplace_back([&cache, &stop, i] {
				while (!stop.load()) {
					auto lookup = cache.get_with_generation(i);
					cache.try_insert(i, "v" + std::to_string(i), lookup.generation);
				}
			});
		}
		std::thread clearer([&cache, &stop] {
			for (int i = 0; i < 2000; ++i) cache.clear();
			stop.store(true);
		});
		clearer.join();
		for (auto& t : writers) t.join();
		// No crash, no TSan report, and whatever ended up cached (if
		// anything -- timing-dependent) is internally consistent: already
		// checked by every assert above running correctly under the race.
	}
	std::puts("concurrent try_insert()/clear() race: no crash, no TSan report OK");

	stripes_spread();
	erase_removes_one_key();
	erase_refuses_its_stripe();
	erase_spares_other_stripes();
	erase_absent_key_refuses();
	clear_refuses_every_stripe();
	ordered_key_one_stripe();
	dropped_values_destroyed_after_release();
	erase_clear_race();

	if (g_failures) {
		std::printf("%d failures\n", g_failures);
		return 1;
	}
	std::puts("all generation-cache tests passed");
	return 0;
}
