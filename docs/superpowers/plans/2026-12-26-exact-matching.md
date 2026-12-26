# Exact Matching Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Replace greedy matching with an exact, incrementally maintained matched size and make every operation fast and thread-safe.

**Architecture:** `OrderCache` keeps its public interface and hides its state behind `Impl` in `OrderCache.cpp`: id stripes, lock-free security/user tables, per-security books holding totals.

**Tech Stack:** C++17, STL, CMake + Ninja, GoogleTest; GCC 16.2 and Clang 23.1 from `D:\dev\app\cpp`.

**Spec:** `docs/superpowers/specs/2026-12-26-exact-matching-design.md`

**Execution:** native, approved to run without stopping.

## Global Constraints
- C++17, standard library only in `OrderCache.*`; keep the two-file layout.
- Tests must compile with GoogleTest 1.8.1 (Visual Studio project) and 1.18.
- `OrderCache.h` stays the first include of `OrderCache.cpp` (precompiled header).
- No push, no change to `main`.

## Review Focus
- Re-adding a cancelled order id: accepted as a new, latest order. (Task 2)
- Empty strings and ids longer than 16 characters: behave like any other id. (Task 2)
- Zero-quantity orders: stored and counted, never matched. (Tasks 2, 3)
- Quantities near UINT_MAX: size capped, never wrapped. (Task 2)
- Batch cancel while other threads add/query: no lost orders, no deadlock. (Task 2)

### Task 1: Portable build
**Files:** Modify `CachedOrders/CMakeLists.txt`, `OrderCache.h`, `OrderCache.cpp`; Test `OrderCacheTests.cpp`

**Interfaces:** Produces target `runUnitTests`, options `ORDERCACHE_SANITIZE`, `ORDERCACHE_NATIVE`; `Order` getters returning `const std::string&` on lvalues and a value on rvalues; `Order::lock(bool) -> bool` (try) and `unlock(bool) -> bool` without heap allocation, not shared between copies.

- [ ] Test `V1_StrDoesNotPrint`: `testing::internal::CaptureStdout()` around `Order::str()` is empty.
- [ ] Test `V2_LockIsPerCopy`: locked order, its copy can be locked; shared locks stack; exclusive excludes shared.
- [ ] Build: fails to compile. Fix only the compile errors, rerun: V1, V2 FAIL.
- [ ] Implement; `ctest` with GCC and Clang: all PASS. Commit.

### Task 2: Exact engine
**Files:** Modify `OrderCache.h`, `OrderCache.cpp`; Test `OrderCacheTests.cpp`

**Interfaces:** Produces `struct OrderCache::Impl`; `Order OrderCache::getOrder(const std::string&) const`; `Order operator[](const std::string&) const`; `matched = min(B, S, T - max t)` per book.

- [ ] Tests: `E1_CancelReducesMatch` (100/100, cancel one -> 0), `E2_ExactBeatsGreedy` (Sell B, Sell A, Buy C, Buy A, 100 each -> 200), `E3_Saturates` (2x3e9 each side -> UINT_MAX), `E4_RandomAgainstMaxFlow` (adds, cancels, batch cancels, after every step), `E5_ReAddCancelledId`, `E6_OddIds` (empty, 15..40 characters), `E7_ZeroQuantity`, `E8_GetOrderIsACopy`, `T1_ConcurrentAddCancelQuery`, `T2_BatchCancelIsAtomic`.
- [ ] Run: E1-E4 FAIL on the old engine.
- [ ] Implement `Impl`; all PASS on both compilers and under ASan/UBSan. Commit.

### Task 3: Fills on request
**Files:** Modify `OrderCache.cpp`; Test `OrderCacheTests.cpp`

**Interfaces:** `getAllOrderMatches()`, `getOrderMatchesBySecurity(id)` always available; `Order::filledQty()` from `getAllOrders()`/`getOrder()` agrees with them.

- [ ] Tests: `F1_EarliestFilledFirst`, `F2_FillsBySecurityOnly`, `F3_RandomFillsAreValid` (sum = matched size, no self-trade, per-order sums equal `filledQty`, per-order fill = maxflow(prefix) - maxflow(prefix without it)).
- [ ] Run: FAIL. Implement the spec's allocation and pairing. PASS. Commit.

### Task 4: Benchmark, stripe count, documentation
**Files:** Create `CachedOrders/OrderCacheBenchmark.cpp`; Modify `CMakeLists.txt`, `Readme.md`

- [ ] Benchmark uses only the common interface so it also builds against the original code.
- [ ] Compare stripe counts 1, 16, 64 at 1-8 threads; keep the fastest. Record before/after in `Readme.md`. Commit.
