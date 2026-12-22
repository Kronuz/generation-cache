/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#pragma once

// A thread-safe cache whose entries are invalidated by events, not individually by LRU/TTL (see
// lru-cache for that shape instead): clear() drops every entry and erase(key) one, and each
// refuses the fills read before it (all of them, or those of the key's stripe). Built for the case
// where many readers derive a Value from some Key against a shared, mutable source of truth that
// changes as a discrete sequence of events -- a per-request HTTP response cache keyed by "what the
// client already has", invalidated whenever the server accepts a new write, is the motivating case.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <shared_mutex>
#include <thread>
#include <type_traits>
#include <vector>
#include <utility>

// The entropy source for the per-process hash seed: a class with a default constructor and an
// `unsigned operator()()`. A build can name another type, which is how the tests make it throw.
#ifndef GENERATION_CACHE_ENTROPY
#define GENERATION_CACHE_ENTROPY std::random_device
#endif

namespace generation_cache {

namespace detail {
	inline std::uint64_t splitmix64(std::uint64_t x) noexcept {
		x += 0x9E3779B97F4A7C15ULL;
		x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
		x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
		return x ^ (x >> 31);
	}

	// The seed every table of the process starts from, drawn once on first use. It mixes the
	// operating system's entropy with the clock, the thread and an address, so a failing
	// entropy source costs quality, never an exception: constructing a Cache cannot throw.
	inline std::uint64_t process_seed() noexcept {
		static const std::uint64_t seed = []() noexcept {
			std::uint64_t os = 0;
			try {
				GENERATION_CACHE_ENTROPY device;
				os = (std::uint64_t(device()) << 32) ^ device();
			} catch (...) {
			}
			static const char anchor = 0;
			const auto now = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
			const auto tid = static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
			return splitmix64(os ^ splitmix64(now) ^ splitmix64(tid ^ reinterpret_cast<std::uintptr_t>(&anchor)));
		}();
		return seed;
	}

	// A reader-writer lock for short critical sections. A reader enters with one atomic add and
	// leaves with one subtract. A writer takes the mutex, sets the writer flag, which sends new
	// readers to wait on that mutex, and waits for the readers inside to leave. A waiting writer
	// therefore holds new readers back on every platform, and writers cannot be starved.
	class rw_lock {
		static constexpr std::uint32_t writer = 0x80000000u;
		std::atomic<std::uint32_t> state_{0};  // readers inside, plus `writer` while a writer holds or waits
		std::mutex mutex_;                     // held by a writer for its whole critical section
	public:
		void lock_shared() {
			if (!(state_.fetch_add(1, std::memory_order_acquire) & writer)) return;
			state_.fetch_sub(1, std::memory_order_relaxed);
			// A writer has the mutex until it clears the flag, and no writer can set the flag
			// without the mutex, so with the mutex held this add cannot meet the flag.
			std::lock_guard<std::mutex> turn(mutex_);
			state_.fetch_add(1, std::memory_order_acquire);
		}
		void unlock_shared() noexcept { state_.fetch_sub(1, std::memory_order_release); }
		void lock() {
			mutex_.lock();
			state_.fetch_or(writer, std::memory_order_acquire);
			for (unsigned spins = 0; (state_.load(std::memory_order_acquire) & ~writer) != 0; ++spins) {
				if (spins >= 64) std::this_thread::yield();
			}
		}
		void unlock() noexcept {
			state_.fetch_and(~writer, std::memory_order_release);
			mutex_.unlock();
		}
	};

	// A Key is "hashable" when std::hash<Key> is enabled and operator== exists.
	template <typename Key, typename = void>
	struct is_hashable : std::false_type {};
	template <typename Key>
	struct is_hashable<Key, std::void_t<
		decltype(std::declval<const std::hash<Key>&>()(std::declval<const Key&>())),
		decltype(static_cast<bool>(std::declval<const Key&>() == std::declval<const Key&>()))
	>> : std::bool_constant<std::is_default_constructible_v<std::hash<Key>>> {};

	// Builds `to` (empty) from `from`: by move when neither Key nor Value can throw on a move, by
	// copy otherwise (a throwing copy leaves `from` intact), by move for a move-only type.
	template <typename Key, typename Value>
	void relocate(std::optional<std::pair<Key, Value>>& to, std::pair<Key, Value>& from) {
		if constexpr (std::is_nothrow_move_constructible_v<Key> && std::is_nothrow_move_constructible_v<Value>) {
			to.emplace(std::move(from.first), std::move(from.second));
		} else if constexpr (std::is_copy_constructible_v<Key> && std::is_copy_constructible_v<Value>) {
			to.emplace(from.first, from.second);
		} else {
			to.emplace(std::move(from.first), std::move(from.second));
		}
	}

	// Open-addressing table (linear probing, power-of-two capacity, load <= 0.5). One slot holds
	// the mixed hash (0 = empty), so a probe compares the 64-bit hash before touching the key.
	// erase shifts the rest of its probe run back, so there are no tombstones. Every operation
	// hands what it stops holding to the caller's `removed`, destroyed after the caller's lock.
	template <typename Key, typename Value>
	class hash_entries {
		struct Slot {
			std::uint64_t h = 0;
			std::optional<std::pair<Key, Value>> kv;
		};
	public:
		struct removed {
			std::optional<std::pair<Key, Value>> entry;  // an erased entry
			std::optional<Value> value;                  // an overwritten value
			std::vector<Slot> slots;                     // a whole table: grown from, cleared, or thrown out
		};
		static constexpr std::size_t stripes = 64;
	private:
		std::vector<Slot> slots_;
		std::size_t size_ = 0;
		unsigned shift_ = 64;
		unsigned bits_ = 0;

		// The first insert allocates 2^initial_bits slots, no more: a cache that holds a few
		// entries pays for a few, and a larger one grows by doubling.
		static constexpr unsigned initial_bits = 2;

		// Per-table seed folded into the hash before mixing, so the table index of a key is not
		// a fixed function of std::hash: the process seed varied by the table's address.
		std::uint64_t seed_ = splitmix64(process_seed() ^ reinterpret_cast<std::uintptr_t>(this));

		std::uint64_t mix(const Key& k) const {
			std::uint64_t h = static_cast<std::uint64_t>(std::hash<Key>{}(k)) ^ seed_;
			h *= 0x9E3779B97F4A7C15ULL;
			h ^= h >> 29;
			h *= 0xBF58476D1CE4E5B9ULL;
			return (h ^ (h >> 32)) | 1;  // never 0
		}
		std::size_t home(std::uint64_t h) const { return static_cast<std::size_t>(h >> shift_); }

		// Strong guarantee: the new table is built completely (in a local
		// vector, with the new shift) before it replaces the old one, and the
		// entries are moved only when that cannot throw, otherwise copied, so
		// a throw leaves the old table untouched. The old table goes to `old`.
		void grow(std::vector<Slot>& old) {
			const unsigned bits = bits_ ? bits_ + 1 : initial_bits;
			const unsigned shift = 64 - bits;
			std::vector<Slot> next(std::size_t(1) << bits);
			const std::size_t mask = next.size() - 1;
			for (auto& s : slots_) {
				if (!s.h) continue;
				std::size_t i = static_cast<std::size_t>(s.h >> shift);
				while (next[i].h) i = (i + 1) & mask;
				relocate(next[i].kv, *s.kv);
				next[i].h = s.h;
			}
			slots_.swap(next);
			old.swap(next);
			bits_ = bits;
			shift_ = shift;
		}
		void drop(Slot& s) noexcept { s.kv.reset(); s.h = 0; --size_; }
	public:
		// The key's mixed hash; it reads only the seed, fixed at construction, so it needs no lock.
		std::uint64_t hash(const Key& key) const { return mix(key); }
		// Six bits the table index (the top bits) does not use, above the always-set bit 0.
		static std::size_t stripe(std::uint64_t h) noexcept { return static_cast<std::size_t>(h >> 1) & (stripes - 1); }

		const Value* find(const Key& key) const {
			if (!size_) return nullptr;
			const std::uint64_t h = mix(key);
			const std::size_t mask = slots_.size() - 1;
			for (std::size_t i = home(h);; i = (i + 1) & mask) {
				const Slot& s = slots_[i];
				if (!s.h) return nullptr;
				if (s.h == h && s.kv->first == key) return &s.kv->second;
			}
		}
		// Inserts at the key's hash `h`, or overwrites a held key's value. A new key is strong: the
		// table grows first (its old table goes to `out`) and the entry is built before its slot is
		// published. An overwrite moves the old value to `out` and the new one in; if a Value move
		// throws, the whole table goes to `out`, so no slot keeps a half-moved value.
		void insert_or_assign(const Key& key, std::uint64_t h, Value& value, removed& out) {
			std::size_t i = 0;
			if (!slots_.empty()) {
				const std::size_t mask = slots_.size() - 1;
				for (i = home(h); slots_[i].h; i = (i + 1) & mask) {
					Slot& s = slots_[i];
					if (s.h == h && s.kv->first == key) {
						try {
							out.value.emplace(std::move(s.kv->second));
							s.kv->second = std::move(value);
						} catch (...) {
							clear(out);
							throw;
						}
						return;
					}
				}
			}
			if ((size_ + 1) * 2 > slots_.size()) {
				grow(out.slots);
				const std::size_t mask = slots_.size() - 1;
				for (i = home(h); slots_[i].h; i = (i + 1) & mask) {}
			}
			Slot& s = slots_[i];
			s.kv.emplace(key, std::move(value));
			s.h = h;
			++size_;
		}

		// Moves the key's entry into `out` and shifts the rest of its probe run back over the gap:
		// an entry moves into the gap unless its home lies cyclically in (gap, its slot]. Entries
		// move, never copy, so no live original is left to destroy under the caller's lock. If a
		// Key or Value move throws, the whole table goes to `out` and the exception propagates.
		bool erase(const Key& key, std::uint64_t h, removed& out) {
			if (!size_) return false;
			const std::size_t mask = slots_.size() - 1;
			std::size_t gap = home(h);
			for (;; gap = (gap + 1) & mask) {
				const Slot& s = slots_[gap];
				if (!s.h) return false;
				if (s.h == h && s.kv->first == key) break;
			}
			try {
				out.entry.emplace(std::move(*slots_[gap].kv));
				drop(slots_[gap]);
				for (std::size_t j = (gap + 1) & mask; slots_[j].h; j = (j + 1) & mask) {
					if (((j - home(slots_[j].h)) & mask) < ((j - gap) & mask)) continue;  // home in (gap, j]
					slots_[gap].kv.emplace(std::move(*slots_[j].kv));
					slots_[gap].h = slots_[j].h;
					slots_[j].kv.reset();
					slots_[j].h = 0;
					gap = j;
				}
			} catch (...) {
				clear(out);
				throw;
			}
			return true;
		}

		// Hands the whole table to `out` and returns to the empty state, allocating nothing.
		void clear(removed& out) noexcept {
			out.slots.swap(slots_);
			size_ = 0;
			shift_ = 64;
			bits_ = 0;
		}
		std::size_t size() const { return size_; }
		std::size_t capacity() const { return slots_.size(); }
	};

	// std::map adapter exposing the same operations, with one stripe (it has no hash).
	template <typename Key, typename Value>
	class ordered_entries {
		std::map<Key, Value> m_;
	public:
		struct removed {
			typename std::map<Key, Value>::node_type entry;  // an erased entry
			std::optional<Value> value;                      // an overwritten value
			std::map<Key, Value> all;                        // every entry: cleared, or thrown out
		};
		static constexpr std::size_t stripes = 1;
		std::uint64_t hash(const Key&) const noexcept { return 0; }
		static std::size_t stripe(std::uint64_t) noexcept { return 0; }

		const Value* find(const Key& key) const {
			auto it = m_.find(key);
			return it == m_.end() ? nullptr : &it->second;
		}
		// try_emplace builds a node from the value only for a new key, so a throw leaves the map
		// unchanged; m_[key] = ... would first insert a default-constructed Value and keep it if
		// the assignment threw. An overwrite moves the old value out as hash_entries does.
		void insert_or_assign(const Key& key, std::uint64_t, Value& value, removed& out) {
			auto [it, inserted] = m_.try_emplace(key, std::move(value));
			if (inserted) return;
			try {
				out.value.emplace(std::move(it->second));
				it->second = std::move(value);
			} catch (...) {
				clear(out);
				throw;
			}
		}
		bool erase(const Key& key, std::uint64_t, removed& out) {
			out.entry = m_.extract(key);
			return !out.entry.empty();
		}
		void clear(removed& out) noexcept { out.all.swap(m_); }
		std::size_t size() const { return m_.size(); }
	};

	// A hash table when Key has std::hash and ==; otherwise a std::map, so a
	// Key with only operator< still compiles.
	template <typename Key, typename Value, bool = is_hashable<Key>::value>
	struct entries_for { using type = hash_entries<Key, Value>; };
	template <typename Key, typename Value>
	struct entries_for<Key, Value, false> { using type = ordered_entries<Key, Value>; };
}

template <typename Key, typename Value>
class Cache {
	using entries_type = typename detail::entries_for<Key, Value>::type;
public:
	using Generation = std::uint64_t;

	// A lookup result: the value (if present) and the generation it was
	// read at. A caller that recomputes on a miss carries `generation`
	// forward to try_insert() so the insert can detect a clear() or an
	// erase() of its stripe that happened while it was computing.
	struct Lookup {
		std::optional<Value> value;
		Generation generation = 0;
	};

	// An erase() refuses the fills in flight of its key's stripe only: 64 stripes for a hashable
	// Key, 1 for a Key with only operator<.
	static constexpr std::size_t stripes = entries_type::stripes;

	Cache() = default;
	Cache(const Cache&) = delete;
	Cache& operator=(const Cache&) = delete;

	// The cache's clock, which every erase() and clear() advances: a snapshot
	// taken separately from a lookup (e.g. before deciding a key isn't even
	// worth looking up), good for a try_insert() of any key.
	[[nodiscard]] Generation generation() const {
		std::shared_lock<detail::rw_lock> lock(mutex_);
		return clock_;
	}

	// A plain lookup, no generation returned -- use this when the caller
	// has nothing to insert on a miss (a read-only consumer).
	[[nodiscard]] std::optional<Value> get(const Key& key) const {
		std::shared_lock<detail::rw_lock> lock(mutex_);
		const Value* v = entries_.find(key);
		if (!v) return std::nullopt;
		return *v;
	}

	// Lookup plus the generation it was read at -- see Lookup's comment.
	// Use this when a miss means "I'm about to compute this myself and
	// will want to try_insert() the result".
	[[nodiscard]] Lookup get_with_generation(const Key& key) const {
		std::shared_lock<detail::rw_lock> lock(mutex_);
		Lookup result;
		result.generation = clock_;
		if (const Value* v = entries_.find(key)) result.value = *v;
		return result;
	}

	// Commits (key, value) only if, since `at_generation` was read from this
	// cache, nothing invalidated the key's stripe: no clear() and no erase()
	// of a key in the same stripe. Returns true if committed, false if
	// silently discarded as stale. Safe to call with a stale generation:
	// never throws, never corrupts an already-current entry with an outdated
	// one. A value it overwrites, the table it grows from, and a refused
	// `value` are destroyed after the lock is released.
	bool try_insert(const Key& key, Value value, Generation at_generation) {
		const std::uint64_t h = entries_.hash(key);
		typename entries_type::removed removed;  // outlives the lock
		std::unique_lock<detail::rw_lock> lock(mutex_);
		if (at_generation > clock_ || stamps_[entries_type::stripe(h)] > at_generation) return false;
		entries_.insert_or_assign(key, h, value, removed);
		return true;
	}

	// Removes `key` and invalidates its stripe: every try_insert() of a key in
	// that stripe carrying a generation read before this call is refused,
	// whether or not `key` was held, while the other stripes' fills still
	// land. Returns whether an entry was removed; it is destroyed after the
	// lock is released.
	bool erase(const Key& key) {
		const std::uint64_t h = entries_.hash(key);
		typename entries_type::removed removed;  // outlives the lock
		std::unique_lock<detail::rw_lock> lock(mutex_);
		stamps_[entries_type::stripe(h)] = ++clock_;
		return entries_.erase(key, h, removed);
	}

	// Invalidates every entry at once and advances every stripe, so any
	// try_insert() still carrying an OLDER generation (its compute started
	// before this clear(), finished after) silently no-ops instead of
	// resurrecting a value that's no longer valid against whatever changed.
	// The entries are destroyed after the lock is released.
	void clear() {
		typename entries_type::removed removed;  // outlives the lock
		std::unique_lock<detail::rw_lock> lock(mutex_);
		entries_.clear(removed);
		stamps_.fill(++clock_);
	}

	[[nodiscard]] std::size_t size() const {
		std::shared_lock<detail::rw_lock> lock(mutex_);
		return entries_.size();
	}

	// The stripe of `key`, in [0, stripes): keys of one stripe share their
	// invalidation. Fixed for the life of the cache, different between
	// caches; it takes no lock.
	[[nodiscard]] std::size_t stripe(const Key& key) const { return entries_type::stripe(entries_.hash(key)); }

private:
	// Readers share the lock; try_insert, erase and clear are exclusive, and a waiting writer holds
	// new readers back; see the README.
	mutable detail::rw_lock mutex_;
	entries_type entries_;
	Generation clock_ = 0;                       // advanced by every erase() and clear()
	std::array<Generation, stripes> stamps_{};  // the clock at each stripe's last invalidation
};

} // namespace generation_cache
