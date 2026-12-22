// The table's first allocation is small: an empty cache holds nothing, the first insert allocates
// 4 slots, and growth doubles from there, so a cache that holds a few entries pays for a few.
#undef NDEBUG
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <string>

#include "generation_cache.hh"

template <typename Table, typename MakeKey>
static void check(const char* name, MakeKey make) {
	Table t;
	auto put = [&](int n) { auto k = make(n), v = make(n); typename Table::removed dropped; t.insert_or_assign(k, t.hash(k), v, dropped); };
	auto key = make;
	assert(t.capacity() == 0 && t.size() == 0);  // nothing is allocated before the first insert
	put(1);
	assert(t.capacity() <= 4);  // the first insert allocates 4 slots at most
	for (int n = 2; n <= 5000; ++n) {
		put(n);
		const std::size_t c = t.capacity();
		assert((c & (c - 1)) == 0);          // a power of two
		assert(t.size() * 2 <= c);           // load at most 0.5
		assert(c <= std::max<std::size_t>(4, 4 * t.size()));  // and never more than doubled too early
	}
	for (int n = 1; n <= 5000; ++n) assert(t.find(key(n)) && *t.find(key(n)) == key(n));
	typename Table::removed dropped;
	t.clear(dropped);
	assert(t.capacity() == 0 && t.size() == 0);  // clear returns to the empty state
	put(7);
	assert(t.capacity() <= 4);
	std::printf("first insert OK: %s\n", name);
}

int main() {
	using generation_cache::detail::hash_entries;
	check<hash_entries<int, int>>("int", [](int n) { return n; });
	check<hash_entries<std::string, std::string>>("string", [](int n) { return "key-number-" + std::to_string(n) + "-long-enough-to-heap"; });
	std::puts("all first-insert tests passed");
	return 0;
}
