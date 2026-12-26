# Exact, constant-time order matching - design

**Approved:** 2026-12-26 (option A). **Why:** maximum performance and stability; fix the code issues.

## Problems in the original
- Does not build with GCC/Clang; CMake never compiles `OrderCache.cpp`; match-on-query mode does not build.
- Matched size is not reduced by cancels; greedy matching can miss volume; 32-bit overflow.
- `addOrder` copies the counterparty list, `cancelOrder` scans it: both O(n) per call.
- `getOrder()` returns a reference that outlives the lock; `exists()`/`size()` read without a lock.
- `Order::str()` also prints to the console (stream destructor flushes).

## Approaches
- **A (picked): true maximum from running totals.** O(log companies) update, O(1) read.
- B: first-come greedy, re-matched after cancels. Slower, can miss volume.

## Matching
For one security: B, S = total buy / sell lots, t(c) = lots (both sides) of company c, T = B + S.
A company cannot trade with itself, so by max-flow/min-cut

    matched = min(B, S, T - max_c t(c))

max_c t(c) is the root of a max tree over companies. Result is capped at UINT_MAX on return.

**Fills** (working quantities, matched pairs) are derived on request and cached until the book changes:
1. If company d limits the match (T - t(d) < min(B, S)): everyone else is fully filled, d gets M - (B - B_d)
   on buys and M - (S - S_d) on sells. Otherwise the smaller side is fully filled and company c gets at
   most M - (its lots on the smaller side) on the larger side. Within those caps: earliest order first.
2. Pairing: lay buys and sells on a circle of length M, grouped by company in the same order, sells shifted
   by max_c(P[c+1] - Q[c]) (P, Q = prefix sums). No company then faces itself; at most (orders + 1) fills.

## Storage and threads
- Securities and users: append-only hash tables readable without a lock. The matched size is an atomic in the
  security's book, so `getMatchingSizeForSecurity` never blocks.
- Order ids: open-addressing tables split in stripes, each with its lock; no tombstones.
- add/cancel hold their id's stripe, then briefly the user's or the book's lock (never both).
- Batch cancels and `getAllOrders` hold every stripe: atomic with respect to add/cancel.
  A concurrent size query sees each security's batch as one step.
- Stripe count is chosen by benchmark (1 = single lock).

## API
C++17, standard library only. `getOrder()`/`operator[]` return a copy. `USE_CACHED_MATCHING_AT_ADD_ORDER` and
`EXTENDED_INTERFACE` go away. Everything else keeps its signature or stays source compatible.

## Testing
Random books against a max-flow oracle, literal cases, thread stress, ASan/UBSan, before/after benchmark.
Not covered: MSVC build, ThreadSanitizer (neither available here).
