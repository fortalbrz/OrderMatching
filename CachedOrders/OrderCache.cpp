/*
Implementation for a simple "exchange-like" cached order matcher, as described on Readme.md

May 24th, 2024


Compilation flags:
    #define THROW_EXCEPTIONS                       - enables the validation of methods parameters throwing exceptions (DO NOT USE THIS with the unit tests)
    #define EXTENDED_TESTING                       - runs aditional unit tests
    #define SHOW_EXECUTION_TIMES                   - shows execution times on console
    #define _DEBUG                                 - enables debug messages on console (automatically defined on Visual Studio IDE when selecting "Debug/Release" configuration)
    #define _CRT_SECURE_NO_WARNINGS                - disables some warnings on Visual Studio IDE


This code finds the quantity of lots that can trade between buy and sell orders in call auctions, NOT taking into account
order price (only the volume, i.e., quantity of lots) or any financial related criteria (e.g. the number of transactions,
moneyness, etc). This scenario can be understood as and exchanged that only accepts "market orders" (i.e. at current market
price, no stops or limits, etc). Notice that specifing different criteria, a different algorithmical approach should be used.

A company does not trade with itself. See Readme.md for the algorithm.

Remark: project was keept on 2 files only for sending/testing easyness


Jorge Albuquerque, Ph.D
    - https://www.linkedin.com/in/jorgealbuquerque/
    - book call: https://bit.ly/bookjorge
    - teams: https://bit.ly/chat_jorge_teams
    - whatsapp: https://bit.ly/wa_jorge
    - jorgealbuquerque@gmail.com


Copyright (c) 2024, Jorge Albuquerque (jorgealbuquerque@gmail.com)
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
* Redistributions of source code must retain the above copyright
  notice, this list of conditions and the following disclaimer.
* Redistributions in binary form must reproduce the above copyright
  notice, this list of conditions and the following disclaimer in the
  documentation and/or other materials provided with the distribution.
* Neither the name of Hossein Moein and/or the DataFrame nor the
  names of its contributors may be used to endorse or promote products
  derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL Hossein Moein BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/
#include "OrderCache.h"
#include <algorithm>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <random>
#include <stdexcept>
#include <thread>

#if defined(_M_X64) || defined(_M_IX86)
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#ifdef _DEBUG
#define DEBUG_MESSAGE(text) do { if (_verbose) utils::osyncstream() << text << '\n'; } while (false)
#else
#define DEBUG_MESSAGE(text) do { } while (false)
#endif

#ifdef SHOW_EXECUTION_TIMES
#define SHOW_EXECUTION_TIME(name) const debug::ScopedTimer scopedTimer(name)
#else
#define SHOW_EXECUTION_TIME(name) do { } while (false)
#endif


namespace {

/// <summary>
/// Number of independent locks over the order identifiers (power of 2).
/// </summary>
constexpr size_t STRIPES = 64;

constexpr size_t CACHE_LINE = 64;

/// <summary>
/// Loops over orders ask for the memory of the order this many positions ahead.
/// </summary>
constexpr size_t PREFETCH_DISTANCE = 8;

enum Side : uint32_t { BUY = 0, SELL = 1 };


/*----------------------------------------------------------------
    LOCKING
 ----------------------------------------------------------------*/

inline void cpuRelax() noexcept {
	#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
	_mm_pause();
	#else
	std::this_thread::yield();
	#endif
}

/// <summary>
/// Asks for the cache line in advance: independent cache misses then overlap.
/// </summary>
inline void prefetch(const void* address) noexcept {
	#if defined(__GNUC__) || defined(__clang__)
	__builtin_prefetch(address);
	#elif defined(_M_X64) || defined(_M_IX86)
	_mm_prefetch(static_cast<const char*>(address), _MM_HINT_T0);
	#else
	(void)address;
	#endif
}

/// <summary>
/// Mutex for sections shorter than a trip to the operating system. Taking a free one is a single
/// atomic operation; when it is taken, the thread retries for a short time and then sleeps.
/// </summary>
class SpinMutex {
 public:
	void lock() {
		if (tryLock())
			return;
		for (int attempt = 0; attempt < 100; attempt++) {
			cpuRelax();
			if (m_state.load(std::memory_order_relaxed) == FREE && tryLock())
				return;
		}
		// from here on it is always taken as CONTENDED, so that unlock() wakes the next sleeper
		std::unique_lock<std::mutex> guard(m_sleepers);
		while (m_state.exchange(CONTENDED, std::memory_order_acquire) != FREE)
			m_released.wait(guard);
	}

	void unlock() {
		if (m_state.exchange(FREE, std::memory_order_release) == CONTENDED) {
			// a thread that saw it taken holds m_sleepers until it is waiting: the wake-up is not lost
			std::lock_guard<std::mutex> guard(m_sleepers);
			m_released.notify_one();
		}
	}

 private:
	enum State : int { FREE, TAKEN, CONTENDED };

	bool tryLock() noexcept {
		int expected = FREE;
		return m_state.compare_exchange_strong(expected, TAKEN, std::memory_order_acquire, std::memory_order_relaxed);
	}

	std::atomic<int> m_state{ FREE };
	std::mutex m_sleepers;
	std::condition_variable m_released;
};

typedef std::lock_guard<SpinMutex> scoped_lock;


/*----------------------------------------------------------------
    HASHING
 ----------------------------------------------------------------*/

/// <summary>
/// Multiplies to 128 bits and folds the halves.
/// </summary>
inline uint64_t mix(uint64_t a, uint64_t b) noexcept {
	#if defined(__SIZEOF_INT128__)
	__extension__ typedef unsigned __int128 uint128;
	const uint128 r = static_cast<uint128>(a) * b;
	return static_cast<uint64_t>(r) ^ static_cast<uint64_t>(r >> 64);
	#elif defined(_M_X64)
	uint64_t high;
	const uint64_t low = _umul128(a, b, &high);
	return low ^ high;
	#else
	const uint64_t al = static_cast<uint32_t>(a), ah = a >> 32, bl = static_cast<uint32_t>(b), bh = b >> 32;
	const uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
	const uint64_t middle = (ll >> 32) + static_cast<uint32_t>(lh) + static_cast<uint32_t>(hl);
	const uint64_t low = (middle << 32) | static_cast<uint32_t>(ll);
	const uint64_t high = hh + (lh >> 32) + (hl >> 32) + (middle >> 32);
	return low ^ high;
	#endif
}

inline uint64_t read64(const char* p) noexcept { uint64_t v; std::memcpy(&v, p, 8); return v; }
inline uint64_t read32(const char* p) noexcept { uint32_t v; std::memcpy(&v, p, 4); return v; }

/// <summary>
/// Text hash on the wyhash construction. The seed is random, so that whoever picks the
/// identifiers cannot easily make them collide.
/// </summary>
inline uint64_t hashText(const std::string& text, uint64_t seed) noexcept {
	constexpr uint64_t K0 = 0xa0761d6478bd642full, K1 = 0xe7037ed1a0b428dbull;
	const char* p = text.data();
	const size_t size = text.size();
	size_t left = size;
	uint64_t a = 0, b = 0;

	seed ^= K0;
	for (; left > 16; left -= 16, p += 16)
		seed = mix(read64(p) ^ K1, read64(p + 8) ^ seed);

	if (left >= 8) {
		a = read64(p);
		b = read64(p + left - 8);
	}
	else if (left >= 4) {
		a = read32(p);
		b = read32(p + left - 4);
	}
	else if (left > 0) {
		a = (static_cast<uint64_t>(static_cast<unsigned char>(p[0])) << 16)
			| (static_cast<uint64_t>(static_cast<unsigned char>(p[left >> 1])) << 8)
			| static_cast<unsigned char>(p[left - 1]);
	}
	return mix(K1 ^ size, mix(a ^ K1, b ^ seed));
}


/*----------------------------------------------------------------
    ORDER STORAGE
 ----------------------------------------------------------------*/

struct Book;
struct User;

/// <summary>
/// A stored order: one cache line on 64 bits platforms. The address never changes.
/// Its quantity, side and company are in the security's book.
/// </summary>
struct alignas(CACHE_LINE) Record {
	std::string id;
	uint64_t hash = 0;
	Book* book = nullptr;
	User* user = nullptr;
	uint32_t bookPosition = 0;   // on Book::entries, protected by the book's mutex
	uint32_t userPosition = 0;   // on User::orders, protected by the user's mutex
};

/// <summary>
/// Allocates records in blocks and recycles them.
/// </summary>
class RecordPool {
 public:
	Record* take() {
		if (m_free.empty())
			grow();
		Record* record = m_free.back();
		m_free.pop_back();
		return record;
	}

	// never allocates: grow() reserves room for every record
	void give(Record* record) noexcept { m_free.push_back(record); }

 private:
	void grow() {
		const size_t count = std::min<size_t>(std::max<size_t>(m_total, 16), 1024);
		m_free.reserve(m_total + count);
		m_blocks.push_back(std::unique_ptr<Record[]>(new Record[count]));
		for (size_t i = count; i-- > 0; )
			m_free.push_back(&m_blocks.back()[i]);
		m_total += count;
	}

	std::vector<std::unique_ptr<Record[]>> m_blocks;
	std::vector<Record*> m_free;
	size_t m_total = 0;
};

/// <summary>
/// Order identifier => record. Open addressing with linear probing; erasing closes the gap,
/// so the table does not degrade as orders come and go.
/// </summary>
class IdTable {
 public:
	Record* find(const std::string& id, uint64_t hash) const noexcept {
		if (m_slots.empty())
			return nullptr;
		for (size_t i = hash & m_mask; m_slots[i].record; i = (i + 1) & m_mask)
			if (m_slots[i].hash == hash && m_slots[i].record->id == id)
				return m_slots[i].record;
		return nullptr;
	}

	/// <summary>Makes room for one more record, insert() then cannot fail.</summary>
	void reserveOne() {
		if ((m_count + 1) * 3 <= m_slots.size() * 2)
			return;
		std::vector<Slot> old(std::max<size_t>(m_slots.size() * 2, 16));
		old.swap(m_slots);
		m_mask = m_slots.size() - 1;
		for (const Slot& slot : old)
			if (slot.record)
				place(slot);
	}

	void insert(Record* record) noexcept {
		place(Slot{ record->hash, record });
		m_count++;
	}

	void erase(const Record* record) noexcept {
		size_t gap = record->hash & m_mask;
		while (m_slots[gap].record != record)
			gap = (gap + 1) & m_mask;
		// moves back the next records that would become unreachable
		for (size_t i = (gap + 1) & m_mask; m_slots[i].record; i = (i + 1) & m_mask) {
			const size_t home = m_slots[i].hash & m_mask;
			if (((i - home) & m_mask) >= ((i - gap) & m_mask)) {
				m_slots[gap] = m_slots[i];
				gap = i;
			}
		}
		m_slots[gap].record = nullptr;
		m_count--;
	}

	size_t size() const noexcept { return m_count; }

 private:
	struct Slot {
		uint64_t hash = 0;
		Record* record = nullptr;
	};

	void place(const Slot& slot) noexcept {
		size_t i = slot.hash & m_mask;
		while (m_slots[i].record)
			i = (i + 1) & m_mask;
		m_slots[i] = slot;
	}

	std::vector<Slot> m_slots;
	size_t m_mask = 0;
	size_t m_count = 0;
};


/*----------------------------------------------------------------
    SECURITIES AND USERS
 ----------------------------------------------------------------*/

/// <summary>
/// Name => item, for items that are created on first use and live as long as the cache.
/// find() takes no lock and never waits: slots are only ever filled, and a table that was
/// replaced by a larger one is kept for the readers that may still be on it.
/// </summary>
template <typename T>
class NameTable {
 public:
	NameTable() { grow(); }

	T* find(const std::string& name, uint64_t hash) const noexcept {
		const Table& table = *m_current.load(std::memory_order_acquire);
		for (size_t i = hash & table.mask; ; i = (i + 1) & table.mask) {
			T* item = table.slots[i].load(std::memory_order_acquire);
			if (!item || (item->hash == hash && item->name == name))
				return item;
		}
	}

	T& findOrCreate(const std::string& name, uint64_t hash) {
		if (T* item = find(name, hash))
			return *item;
		scoped_lock lock(m_mutex);
		if (T* item = find(name, hash))
			return *item;
		if ((m_items.size() + 1) * 2 > m_current.load(std::memory_order_relaxed)->mask)
			grow();
		m_items.push_back(std::unique_ptr<T>(new T(name, hash)));
		place(*m_current.load(std::memory_order_relaxed), m_items.back().get());
		return *m_items.back();
	}

	/// <summary>Every item. The caller must keep findOrCreate() from running.</summary>
	const std::vector<std::unique_ptr<T>>& items() const noexcept { return m_items; }

 private:
	struct Table {
		explicit Table(size_t size) : mask(size - 1), slots(new std::atomic<T*>[size]) {
			for (size_t i = 0; i < size; i++)
				slots[i].store(nullptr, std::memory_order_relaxed);
		}
		const size_t mask;
		const std::unique_ptr<std::atomic<T*>[]> slots;
	};

	static void place(Table& table, T* item) noexcept {
		size_t i = item->hash & table.mask;
		while (table.slots[i].load(std::memory_order_relaxed))
			i = (i + 1) & table.mask;
		table.slots[i].store(item, std::memory_order_release);
	}

	void grow() {
		const size_t size = m_tables.empty() ? 64 : (m_tables.back()->mask + 1) * 2;
		m_tables.push_back(std::unique_ptr<Table>(new Table(size)));
		for (const auto& item : m_items)
			place(*m_tables.back(), item.get());
		m_current.store(m_tables.back().get(), std::memory_order_release);
	}

	std::atomic<Table*> m_current{ nullptr };
	std::vector<std::unique_ptr<Table>> m_tables;
	std::vector<std::unique_ptr<T>> m_items;
	SpinMutex m_mutex;
};

/// <summary>
/// A user and their orders, in no particular order.
/// </summary>
struct alignas(CACHE_LINE) User {
	User(const std::string& userName, uint64_t nameHash) : name(userName), hash(nameHash) { }

	void add(Record* record) {
		scoped_lock lock(mutex);
		orders.push_back(record);
		record->userPosition = static_cast<uint32_t>(orders.size() - 1);
	}

	void remove(const Record* record) noexcept {
		scoped_lock lock(mutex);
		Record* last = orders.back();
		orders[record->userPosition] = last;
		last->userPosition = record->userPosition;
		orders.pop_back();
	}

	const std::string name;
	const uint64_t hash;
	SpinMutex mutex;
	std::vector<Record*> orders;
};

/// <summary>
/// Maximum of a list of values, updated in O(log n) when one of them changes.
/// </summary>
class MaxTree {
 public:
	uint64_t max() const noexcept { return m_nodes[1]; }

	void reserve(size_t count) {
		if (count <= m_leaves)
			return;
		const size_t leaves = m_leaves * 2;
		std::vector<uint64_t> nodes(leaves * 2, 0);
		std::copy(m_nodes.begin() + m_leaves, m_nodes.end(), nodes.begin() + leaves);
		for (size_t i = leaves - 1; i > 0; i--)
			nodes[i] = std::max(nodes[i * 2], nodes[i * 2 + 1]);
		m_nodes.swap(nodes);
		m_leaves = leaves;
	}

	void set(size_t index, uint64_t value) noexcept {
		size_t i = index + m_leaves;
		m_nodes[i] = value;
		while (i > 1) {
			i /= 2;
			const uint64_t largest = std::max(m_nodes[i * 2], m_nodes[i * 2 + 1]);
			if (m_nodes[i] == largest)
				break;
			m_nodes[i] = largest;
		}
	}

 private:
	size_t m_leaves = 8;
	std::vector<uint64_t> m_nodes = std::vector<uint64_t>(16, 0);   // 1: root, children of i: 2i and 2i + 1
};

/// <summary>
/// The orders of a security and their totals.
///
/// The matched size is the largest quantity that can trade when no company trades with itself.
/// With B and S the lots to buy and to sell, and t(c) the lots of company c on both sides, by
/// the max-flow/min-cut theorem it is:
///
///     min(B, S, B + S - max t(c))
///
/// therefore it is kept up to date from totals, without looking for counterparties.
/// </summary>
struct BookData {

	struct Entry {
		Record* record;
		uint64_t sequence;      // arrival order
		uint32_t qty;
		uint32_t companySide;   // company * 2 + side

		uint32_t side() const noexcept { return companySide & 1; }
		uint32_t company() const noexcept { return companySide >> 1; }
	};

	struct Company {
		const std::string* name;   // lives as long as the cache
		uint64_t lots[2];
	};

	/// <summary>A quantity traded between two entries.</summary>
	struct Match {
		uint32_t buy;
		uint32_t sell;
		uint64_t qty;
	};

	uint64_t matchedSize() const noexcept {
		return std::min({ lots[BUY], lots[SELL], lots[BUY] + lots[SELL] - largestCompany });
	}

	/// <summary>Positions of the entries, from the earliest order to the latest.</summary>
	std::vector<uint32_t> byArrival() const {
		std::vector<uint32_t> positions(entries.size());
		for (size_t i = 0; i < positions.size(); i++)
			positions[i] = static_cast<uint32_t>(i);
		std::sort(positions.begin(), positions.end(),
			[this](uint32_t left, uint32_t right) { return entries[left].sequence < entries[right].sequence; });
		return positions;
	}

	/// <summary>
	/// Distributes the matched size over the orders, on "fills". Each company has a limit per side, that
	/// leaves enough counterparties for everyone else; within the limits, earlier orders are filled first.
	/// </summary>
	void updateFills() {
		if (fillsAreValid)
			return;
		std::vector<uint32_t> result(entries.size(), 0);
		const uint64_t size = matchedSize();
		if (size > 0) {
			std::vector<uint64_t> limits(companies.size() * 2, UINT64_MAX);
			if (lots[BUY] + lots[SELL] - largestCompany < std::min(lots[BUY], lots[SELL])) {
				// a company with more than half of all lots limits the match: everyone else is
				// filled, trading with it or among themselves, and it gets the rest
				size_t largest = 0;
				while (companies[largest].lots[BUY] + companies[largest].lots[SELL] != largestCompany)
					largest++;
				for (const Side side : { BUY, SELL })
					limits[largest * 2 + side] = size - (lots[side] - companies[largest].lots[side]);
			}
			else {
				// the smaller side is filled: on the other one, a company can only
				// trade with what is not its own
				const Side smaller = lots[BUY] <= lots[SELL] ? BUY : SELL;
				for (size_t c = 0; c < companies.size(); c++)
					limits[c * 2 + (smaller ^ 1)] = size - companies[c].lots[smaller];
			}

			uint64_t left[2] = { size, size };
			for (const uint32_t i : byArrival()) {
				const Entry& entry = entries[i];
				uint64_t& limit = limits[entry.companySide];
				const uint64_t qty = std::min({ static_cast<uint64_t>(entry.qty), limit, left[entry.side()] });
				limit -= qty;
				left[entry.side()] -= qty;
				result[i] = static_cast<uint32_t>(qty);
			}
		}
		fills.swap(result);
		fillsAreValid = true;
	}

	/// <summary>
	/// Pairs of orders that make the matched size, sorted by the arrival of the latest order of the pair.
	///
	/// Buys and sells are laid on two circles with one position per matched lot, both grouped by company
	/// in the same order, and each buy trades with the sells at its positions. Filled lots of a company
	/// (both sides) never exceed the circle, so there is a rotation of the sells for which no company
	/// faces itself: the one that puts every company's sells right after, or further from, its buys.
	/// </summary>
	std::vector<Match> matches() {
		updateFills();
		const uint64_t size = matchedSize();
		if (size == 0)
			return std::vector<Match>();

		struct Part {
			uint32_t entry;
			uint64_t qty;
		};
		std::vector<std::vector<Part>> grouped(companies.size() * 2);
		for (const uint32_t i : byArrival())
			if (fills[i] > 0)
				grouped[entries[i].companySide].push_back(Part{ i, fills[i] });

		std::vector<Part> parts[2];
		uint64_t start[2] = { 0, 0 }, rotation = 0;
		for (size_t c = 0; c < companies.size(); c++) {
			const uint64_t sellStart = start[SELL];
			for (const Side side : { BUY, SELL })
				for (const Part& part : grouped[c * 2 + side]) {
					parts[side].push_back(part);
					start[side] += part.qty;
				}
			if (start[BUY] > sellStart)
				rotation = std::max(rotation, start[BUY] - sellStart);
		}

		// the first buy faces this position of the sells
		uint64_t skip = (size - rotation % size) % size;
		size_t sell = 0;
		while (skip >= parts[SELL][sell].qty)
			skip -= parts[SELL][sell++].qty;
		uint64_t available = parts[SELL][sell].qty - skip;

		std::vector<Match> result;
		result.reserve(parts[BUY].size() + parts[SELL].size() + 1);
		for (const Part& buy : parts[BUY])
			for (uint64_t left = buy.qty; left > 0; ) {
				if (available == 0) {
					sell = (sell + 1) % parts[SELL].size();
					available = parts[SELL][sell].qty;
				}
				const uint64_t qty = std::min(left, available);
				result.push_back(Match{ buy.entry, parts[SELL][sell].entry, qty });
				left -= qty;
				available -= qty;
			}

		// a single buy may start and end on the same sell
		if (result.size() > 1 && result.front().buy == result.back().buy && result.front().sell == result.back().sell) {
			result.front().qty += result.back().qty;
			result.pop_back();
		}

		std::sort(result.begin(), result.end(), [this](const Match& left, const Match& right) {
			const auto leftKey = std::minmax(entries[left.buy].sequence, entries[left.sell].sequence);
			const auto rightKey = std::minmax(entries[right.buy].sequence, entries[right.sell].sequence);
			return leftKey.second != rightKey.second ? leftKey.second < rightKey.second : leftKey.first < rightKey.first;
		});
		return result;
	}

	uint64_t lots[2] = { 0, 0 };
	uint64_t largestCompany = 0;   // lots of the company with more lots (both sides)
	std::vector<Entry> entries;
	std::vector<Company> companies;
	std::vector<uint32_t> fills;   // filled lots of each entry, if fillsAreValid
	bool fillsAreValid = false;
};

/// <summary>
/// The book of a security, as kept by the cache.
/// </summary>
struct alignas(CACHE_LINE) Book {

	Book(const std::string& securityId, uint64_t nameHash) : name(securityId), hash(nameHash), companyIndex(16, 0) { }

	uint32_t findOrCreateCompany(std::string& companyName, uint64_t companyHash) {
		size_t mask = companyIndex.size() - 1;
		size_t i = companyHash & mask;
		for (; companyIndex[i]; i = (i + 1) & mask) {
			const uint32_t company = companyIndex[i] - 1;
			if (companyHashes[company] == companyHash && *companyNames[company] == companyName)
				return company;
		}

		const size_t known = companyHashes.size(), count = known + 1;
		companyTotals.reserve(count);
		if (count * 2 > companyIndex.size()) {
			std::vector<uint32_t> index(companyIndex.size() * 2, 0);
			mask = index.size() - 1;
			for (size_t c = 0; c < known; c++) {
				size_t k = companyHashes[c] & mask;
				while (index[k])
					k = (k + 1) & mask;
				index[k] = static_cast<uint32_t>(c + 1);
			}
			companyIndex.swap(index);
			for (i = companyHash & mask; companyIndex[i]; )
				i = (i + 1) & mask;
		}
		// companyHashes goes last: if memory runs out before it, the leftovers are dropped here
		companyNames.resize(known);
		data.companies.resize(known);
		companyNames.push_back(std::unique_ptr<const std::string>(new std::string(std::move(companyName))));
		data.companies.push_back(BookData::Company{ companyNames.back().get(), { 0, 0 } });
		companyHashes.push_back(companyHash);
		companyIndex[i] = static_cast<uint32_t>(count);
		return static_cast<uint32_t>(count - 1);
	}

	void add(Record* record, uint32_t company, uint32_t side, uint32_t qty, uint64_t sequence) {
		data.entries.push_back(BookData::Entry{ record, sequence, qty, company * 2 + side });
		record->bookPosition = static_cast<uint32_t>(data.entries.size() - 1);
		data.companies[company].lots[side] += qty;
		data.lots[side] += qty;
		totalsChanged(company);
	}

	void remove(const Record* record) noexcept {
		const uint32_t position = record->bookPosition;
		const BookData::Entry entry = data.entries[position];
		data.entries[position] = data.entries.back();
		data.entries[position].record->bookPosition = position;
		data.entries.pop_back();
		data.companies[entry.company()].lots[entry.side()] -= entry.qty;
		data.lots[entry.side()] -= entry.qty;
		totalsChanged(entry.company());
	}

	void totalsChanged(uint32_t company) noexcept {
		const BookData::Company& owner = data.companies[company];
		companyTotals.set(company, owner.lots[BUY] + owner.lots[SELL]);
		data.largestCompany = companyTotals.max();
		data.fillsAreValid = false;
	}

	/// <summary>Makes the current matched size visible to getMatchingSizeForSecurity().</summary>
	void publish() noexcept { matched.store(data.matchedSize(), std::memory_order_release); }

	// read without locks
	const std::string name;
	const uint64_t hash;
	std::atomic<uint64_t> matched{ 0 };

	// protected by the mutex and any stripe (or by every stripe, without the mutex)
	alignas(CACHE_LINE) SpinMutex mutex;
	BookData data;
	MaxTree companyTotals;
	std::vector<std::unique_ptr<const std::string>> companyNames;
	std::vector<uint64_t> companyHashes;
	std::vector<uint32_t> companyIndex;   // open addressing: company number + 1, 0 is free
	bool touched = false;                 // batch cancels: waiting for publish()
	Book* nextTouched = nullptr;
};

} // namespace


/// <summary>
/// Order cache state.
///
/// Locking: add and cancel hold the stripe of the order's identifier from start to end and, inside
/// it, the mutex of the user or of the book (one at a time). Whoever holds all stripes is alone and
/// skips those mutexes, which makes batch cancels and listings atomic; therefore, nobody may use a
/// book or a user without holding a stripe. Only the matched size is read without locks.
/// </summary>
struct OrderCache::Impl {

	struct alignas(CACHE_LINE) Stripe {
		SpinMutex mutex;
		IdTable ids;
		RecordPool pool;
		std::atomic<size_t> count{ 0 };
	};

	/// <summary>Holds every stripe (always taken in the same order: no deadlocks).</summary>
	class AllStripesLock {
	 public:
		explicit AllStripesLock(Impl& impl) : m_impl(impl) {
			for (Stripe& stripe : m_impl.stripes)
				stripe.mutex.lock();
		}
		~AllStripesLock() {
			for (Stripe& stripe : m_impl.stripes)
				stripe.mutex.unlock();
		}
		AllStripesLock(const AllStripesLock&) = delete;
		AllStripesLock& operator=(const AllStripesLock&) = delete;
	 private:
		Impl& m_impl;
	};

	Impl() {
		std::random_device random;
		seed = (static_cast<uint64_t>(random()) << 32) ^ random();
	}

	uint64_t hashOf(const std::string& text) const noexcept { return hashText(text, seed); }

	// high bits, because the low ones choose the position on the stripe's table
	Stripe& stripeOf(uint64_t hash) noexcept { return stripes[(hash >> 48) & (STRIPES - 1)]; }

	/// <returns>false if the order identifier is already in use</returns>
	bool add(Order&& order) {
		const uint32_t side = order.side() == "Sell" ? SELL : BUY;
		const uint32_t qty = order.qty();
		std::string id = std::move(order).orderId();
		std::string companyName = std::move(order).company();
		const uint64_t hash = hashOf(id);
		const uint64_t bookHash = hashOf(order.securityId());
		const uint64_t userHash = hashOf(order.user());
		const uint64_t companyHash = hashOf(companyName);

		Stripe& stripe = stripeOf(hash);
		scoped_lock lock(stripe.mutex);
		if (stripe.ids.find(id, hash))
			return false;

		// everything that may run out of memory comes before (or is undone by) the last step that can fail
		stripe.ids.reserveOne();
		Book& book = books.findOrCreate(order.securityId(), bookHash);
		User& user = users.findOrCreate(order.user(), userHash);
		Record* record = stripe.pool.take();
		record->id = std::move(id);
		record->hash = hash;
		record->book = &book;
		record->user = &user;
		try {
			user.add(record);
		}
		catch (...) {
			stripe.pool.give(record);
			throw;
		}
		try {
			scoped_lock bookLock(book.mutex);
			const uint32_t company = book.findOrCreateCompany(companyName, companyHash);
			book.add(record, company, side, qty, sequence.fetch_add(1, std::memory_order_relaxed));
			book.publish();
		}
		catch (...) {
			user.remove(record);
			stripe.pool.give(record);
			throw;
		}
		stripe.ids.insert(record);
		stripe.count.store(stripe.ids.size(), std::memory_order_relaxed);
		return true;
	}

	/// <returns>false if there is no such order</returns>
	bool cancel(const std::string& id) {
		const uint64_t hash = hashOf(id);
		Stripe& stripe = stripeOf(hash);
		scoped_lock lock(stripe.mutex);
		Record* record = stripe.ids.find(id, hash);
		if (!record)
			return false;
		prefetch(&record->book->mutex);
		prefetch(&record->book->data.entries);
		record->user->remove(record);
		{
			scoped_lock bookLock(record->book->mutex);
			record->book->remove(record);
			record->book->publish();
		}
		forget(record);
		return true;
	}

	/// <returns>false if the user never had orders</returns>
	bool cancelUser(const std::string& name) {
		User* user = users.find(name, hashOf(name));
		if (!user)
			return false;
		AllStripesLock lock(*this);
		Book* touched = nullptr;
		for (size_t i = 0; i < user->orders.size(); i++) {
			if (i + PREFETCH_DISTANCE < user->orders.size())
				prefetch(user->orders[i + PREFETCH_DISTANCE]);
			Record* record = user->orders[i];
			Book* book = record->book;
			book->remove(record);
			if (!book->touched) {
				book->touched = true;
				book->nextTouched = touched;
				touched = book;
			}
			forget(record);
		}
		user->orders.clear();
		// one publication per security: queries see all of the cancels or none
		for (; touched; touched = touched->nextTouched) {
			touched->touched = false;
			touched->publish();
		}
		return true;
	}

	/// <returns>false if the security never had orders</returns>
	bool cancelSecurity(const std::string& name, uint32_t minQty) {
		Book* book = books.find(name, hashOf(name));
		if (!book)
			return false;
		AllStripesLock lock(*this);
		const std::vector<BookData::Entry>& entries = book->data.entries;
		for (size_t i = 0; i < entries.size(); ) {
			// the last entry replaces the removed one
			if (entries.size() > PREFETCH_DISTANCE)
				prefetch(entries[entries.size() - PREFETCH_DISTANCE].record);
			if (entries[i].qty < minQty) {
				i++;
				continue;
			}
			Record* record = entries[i].record;
			record->user->remove(record);
			book->remove(record);   // brings another entry to this position
			forget(record);
		}
		book->publish();
		return true;
	}

	/// <summary>Releases a record that was already removed from its user and book. Requires its stripe.</summary>
	void forget(Record* record) noexcept {
		Stripe& stripe = stripeOf(record->hash);
		stripe.ids.erase(record);
		stripe.pool.give(record);
		stripe.count.store(stripe.ids.size(), std::memory_order_relaxed);
	}

	/// <summary>
	/// Copy of a book, to be used after the locks are released: the names of securities, users and
	/// companies never change nor move, only the order identifiers have to be copied.
	/// </summary>
	struct Snapshot {
		struct Detail {
			std::string id;
			const User* user;
		};

		/// <summary>Requires every stripe, or one of them and the mutex of the book.</summary>
		explicit Snapshot(const Book& source) : book(&source), data(source.data) {
			const size_t count = data.entries.size();
			details.reserve(count);
			for (size_t i = 0; i < count; i++) {
				if (i + PREFETCH_DISTANCE < count)
					prefetch(data.entries[i + PREFETCH_DISTANCE].record);
				const Record* record = data.entries[i].record;
				details.push_back(Detail{ record->id, record->user });
			}
		}

		void appendMatches(std::vector<OrderFill>& result) {
			for (const BookData::Match& match : data.matches())
				result.emplace_back(details[match.buy].id, details[match.sell].id, static_cast<unsigned int>(match.qty));
		}

		const Book* book;
		BookData data;
		std::vector<Detail> details;
	};

	std::vector<Snapshot> snapshotAll() {
		std::vector<Snapshot> snapshots;
		AllStripesLock lock(*this);
		snapshots.reserve(books.items().size());
		for (const auto& book : books.items())
			if (!book->data.entries.empty())
				snapshots.emplace_back(*book);
		return snapshots;
	}

	/// <summary>Appends an order. Requires BookData::updateFills().</summary>
	static void appendOrder(std::vector<Order>& orders, const Book& book, const BookData& data, size_t position,
		std::string id, const User& user) {
		const BookData::Entry& entry = data.entries[position];
		orders.emplace_back(std::move(id), book.name, entry.side() == SELL ? "Sell" : "Buy", entry.qty,
			user.name, *data.companies[entry.company()].name);
		orders.back().fillLots(data.fills[position]);
	}

	uint64_t seed;
	NameTable<Book> books;
	NameTable<User> users;
	Stripe stripes[STRIPES];
	alignas(CACHE_LINE) std::atomic<uint64_t> sequence{ 0 };
};


/********************************************************************************************************************************

															PUBLIC MEMBERS

********************************************************************************************************************************/

OrderCache::OrderCache() : _impl(new Impl()) { }

OrderCache::~OrderCache() = default;


void OrderCache::addOrder(Order order) {

	SHOW_EXECUTION_TIME("adding order execution time: ");
	DEBUG_MESSAGE("adding " << order.str());

	if (!_impl->add(std::move(order))) {
		DEBUG_MESSAGE("WARNING: duplicated order id, order ignored");
		#ifdef THROW_EXCEPTIONS
		throw std::invalid_argument("error adding order: duplicated order id");
		#endif
	}
}


void OrderCache::cancelOrder(const std::string& orderId) {

	SHOW_EXECUTION_TIME("cancel order execution time: ");
	DEBUG_MESSAGE("cancelling order '" << orderId << "'");

	if (!_impl->cancel(orderId)) {
		DEBUG_MESSAGE("WARNING: order id not found: '" << orderId << "'");
		#ifdef THROW_EXCEPTIONS
		throw std::invalid_argument("error cancelling order: order id not found");
		#endif
	}
}


void OrderCache::cancelOrdersForUser(const std::string& user) {

	SHOW_EXECUTION_TIME("cancel all orders from user execution time: ");
	DEBUG_MESSAGE("cancelling all orders by user '" << user << "'");

	if (!_impl->cancelUser(user)) {
		DEBUG_MESSAGE("no orders for user '" << user << "'");
		#ifdef THROW_EXCEPTIONS
		throw std::range_error("error cancelling order for user: user not found!");
		#endif
	}
}


void OrderCache::cancelOrdersForSecIdWithMinimumQty(const std::string& securityId, unsigned int minQty) {

	SHOW_EXECUTION_TIME("cancel all orders from security execution time: ");
	DEBUG_MESSAGE("cancelling all orders by security '" << securityId << "' [min: " << minQty << "]");

	if (!_impl->cancelSecurity(securityId, minQty)) {
		DEBUG_MESSAGE("no orders for security '" << securityId << "'");
		#ifdef THROW_EXCEPTIONS
		throw std::range_error("error cancelling order for security: security id not found");
		#endif
	}
}


unsigned int OrderCache::getMatchingSizeForSecurity(const std::string& securityId) {

	SHOW_EXECUTION_TIME("finding order matches security execution time: ");

	const Book* book = _impl->books.find(securityId, _impl->hashOf(securityId));
	if (!book) {
		DEBUG_MESSAGE("no orders for security '" << securityId << "'");
		#ifdef THROW_EXCEPTIONS
		throw std::range_error("error matching orders for security: security id not found");
		#else
		return 0;
		#endif
	}

	const uint64_t matched = book->matched.load(std::memory_order_acquire);
	DEBUG_MESSAGE("matched quantity for security '" << securityId << "': " << matched << " lots");
	return static_cast<unsigned int>(std::min<uint64_t>(matched, UINT_MAX));
}


std::vector<Order> OrderCache::getAllOrders() const {

	SHOW_EXECUTION_TIME("get all orders execution time: ");

	std::vector<Impl::Snapshot> snapshots = _impl->snapshotAll();

	struct Position {
		uint64_t sequence;
		Impl::Snapshot* snapshot;
		size_t index;
	};
	size_t count = 0;
	for (const Impl::Snapshot& snapshot : snapshots)
		count += snapshot.details.size();
	std::vector<Position> positions;
	positions.reserve(count);
	for (Impl::Snapshot& snapshot : snapshots) {
		snapshot.data.updateFills();
		for (size_t i = 0; i < snapshot.details.size(); i++)
			positions.push_back(Position{ snapshot.data.entries[i].sequence, &snapshot, i });
	}
	std::sort(positions.begin(), positions.end(),
		[](const Position& left, const Position& right) { return left.sequence > right.sequence; });

	std::vector<Order> orders;
	orders.reserve(count);
	for (size_t i = 0; i < count; i++) {
		if (i + PREFETCH_DISTANCE < count) {
			const Position& next = positions[i + PREFETCH_DISTANCE];
			prefetch(&next.snapshot->details[next.index]);
			prefetch(&next.snapshot->data.entries[next.index]);
		}
		Impl::Snapshot& snapshot = *positions[i].snapshot;
		Impl::Snapshot::Detail& detail = snapshot.details[positions[i].index];
		Impl::appendOrder(orders, *snapshot.book, snapshot.data, positions[i].index, std::move(detail.id), *detail.user);
	}
	return orders;
}


Order OrderCache::operator[] (const std::string& orderId) const {

	return getOrder(orderId);
}


Order OrderCache::getOrder(const std::string& orderId) const {

	SHOW_EXECUTION_TIME("get order by id execution time: ");

	const uint64_t hash = _impl->hashOf(orderId);
	Impl::Stripe& stripe = _impl->stripeOf(hash);
	scoped_lock lock(stripe.mutex);
	const Record* record = stripe.ids.find(orderId, hash);
	if (!record)
		throw std::out_of_range("order not found");

	Book& book = *record->book;
	scoped_lock bookLock(book.mutex);
	book.data.updateFills();
	std::vector<Order> result;
	Impl::appendOrder(result, book, book.data, record->bookPosition, record->id, *record->user);
	return std::move(result.back());
}


std::vector<OrderFill> OrderCache::getAllOrderMatches() const {

	std::vector<OrderFill> matches;
	for (Impl::Snapshot& snapshot : _impl->snapshotAll())
		snapshot.appendMatches(matches);
	return matches;
}


std::vector<OrderFill> OrderCache::getOrderMatchesBySecurity(const std::string& securityId) const {

	std::vector<OrderFill> matches;
	const uint64_t hash = _impl->hashOf(securityId);
	if (Book* book = _impl->books.find(securityId, hash)) {
		std::unique_lock<SpinMutex> stripeLock(_impl->stripeOf(hash).mutex);   // any stripe keeps batch cancels away
		std::unique_lock<SpinMutex> bookLock(book->mutex);
		Impl::Snapshot snapshot(*book);
		bookLock.unlock();
		stripeLock.unlock();
		snapshot.appendMatches(matches);
	}
	return matches;
}


bool OrderCache::exists(const std::string& orderId) const {

	const uint64_t hash = _impl->hashOf(orderId);
	Impl::Stripe& stripe = _impl->stripeOf(hash);
	scoped_lock lock(stripe.mutex);
	return stripe.ids.find(orderId, hash) != nullptr;
}


size_t OrderCache::size() const {

	size_t total = 0;
	for (const Impl::Stripe& stripe : _impl->stripes)
		total += stripe.count.load(std::memory_order_relaxed);
	return total;
}
