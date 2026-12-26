# Implementation for a simple "exchange-like" order matcher.

![logo](docs/img/logo_animated.gif)

May 24th, 2024

[Jorge Albuquerque, Ph.D](https://www.linkedin.com/in/jorgealbuquerque/)


This code finds matching buy and sell orders in "exchange-like" call auctions.


## The Order Matching Problem

Matching orders is the process by which a securities exchange pairs one or more unsolicited buy orders to one or more sell orders to make trades. 

If one investor wants to buy a quantity of stock and another wants to sell the same quantity at the same price, their orders match, and a transaction is effected. The work of pairing these orders is the process of order matching whereby exchanges identify buy orders, or bids, with corresponding sell orders, or asks, to execute them.


       --------------                  ----------------
      | Buy Order    |                | Sell Order     |
      | qty: 10 lots | <------------> | qty: 10 lots   |  
       --------------      MATCH       ----------------
       working: 10       (10 lots)      working: 10
       filled: 0             |          filled: 0 
                             |
                             |
       working: 0    <--------------->  working: 0 
       filled: 10                       filled: 10 
     (to party book)                  (to party book)


The orders can be "partially filled" as well:


       --------------                  ----------------
      | Buy Order    |                | Sell Order     |
      | qty: 10 lots | <------------> | qty: 20 lots   |  
       --------------      MATCH       ----------------
       working: 10       (10 lots)      working: 20
       filled: 0             |          filled: 0 
                             |
                             |
       working: 0    <--------------->  working: 10 
       filled: 10                       filled: 10 
     (to party book)                (10 lots to party book)
                                    (10 lots keeps working)




Quick, accurate order matching is a critical component of an exchange. Investors, particularly active investors and day traders, will look for ways to minimize inefficiencies in trading from every possible source. A slow order-matching system may cause buyers or sellers to execute trades at less-than-ideal prices, eating into investors’ profits. If some order-matching protocols tend to favor buyers, and others favor sellers, these methods become exploitable.

This is one of the areas where high-frequency trading (HFT) was able to improve efficiency. Exchanges aim to prioritize trades in a way that benefits buyers and sellers equally so as to maximize order volume—the lifeblood of the exchange ([investopedia](https://www.investopedia.com/terms/m/matchingorders.asp)).


## The Code

**Remark**: this is a C++17 exercise that only uses the standard library.

The solution DOES NOT take into account order prices (i.e., assuming ALL orders as MARKET orders). The code ONLY uses the VOLUME (i.e., order quantity of lots) as matching criteria, and one restriction: **a company does not trade with itself**. Specifying different criteria, a different algorithmic approach should be used!

### Algorithm

`getMatchingSizeForSecurity()` returns the largest quantity that can trade for a security, given the orders that are in the cache at that moment. Finding it is a maximum flow problem which, with this single restriction, has a closed form (max-flow/min-cut theorem):

    matched = min(B, S, B + S - max t(c))

where `B` and `S` are the total lots to buy and to sell, and `t(c)` is the total lots of company `c`, on both sides. Therefore there is no search for counterparties: adding or cancelling an order updates the totals, and the result is ready to be read.

The previous version used the "unsorted greedy" pair matching (Algorithm 1, page 31) of [Jonsou, V. and Steen, A. (2023)](https://www.diva-portal.org/smash/get/diva2:1765801/FULLTEXT01.pdf). First-come pairs may leave a company facing only itself, and so match less than possible. Example, with 100 lots each: `Sell B`, `Sell A`, `Buy C`, `Buy A` matched 100 (C with B); the maximum is 200 (C with A, A with B).

**Which orders are filled**: `getAllOrders()` and `getOrder()` report the working and filled quantities, and `getAllOrderMatches()` / `getOrderMatchesBySecurity()` report the pairs. Earlier orders are filled first, as long as that does not reduce the matched size. They always describe the orders in the cache: cancelling an order gives its counterparties back to the others.

### Complexity

| Method | Time |
|---|---|
| `addOrder()`, `cancelOrder()` | O(log c), c = companies trading the security |
| `getMatchingSizeForSecurity()` | O(1), takes no locks |
| `cancelOrdersForUser()` | proportional to the orders of the user |
| `cancelOrdersForSecIdWithMinimumQty()` | proportional to the orders of the security |
| `getAllOrders()`, `getAllOrderMatches()` | O(n log n) |
| `getOrder()` | up to O(k) after a change on the security, k = its orders; then O(1) if many orders are read |

### Data structures and threads

All methods are thread-safe.

 - Order ids are in open addressing hash tables, split in 64 independent parts ("stripes") with a lock each, so threads seldom wait for each other.
 - Securities and users are in hash tables that are read without locks. Their names, and the ones of companies, are kept until the cache is destroyed.
 - Each order takes one cache line, in blocks that are reused.
 - Batch cancels hold every stripe: other threads see all of their cancels or none (for size queries, that holds for each security). Listings copy a snapshot in the same way and are built after releasing the locks.

### Notes

 - The matched size is limited to the largest `unsigned int` (it does not overflow).
 - Orders with a duplicated id are ignored, and so are orders with a side that is not "Buy" or "Sell" (in any case: "sell" and "SELL" are accepted, and listed as "Sell").
 - If an order is partially filled when it is added, only its working quantity matches. To add orders that were read from a cache to another one, call `resetFills()` on them first.
 - `getOrder()` and `operator[]` return a copy of the order.
 - `setMultiThread()` is deprecated: it is kept for source compatibility and has no effect. `setVerbose()` controls the console messages of debug builds (`_DEBUG`).


## Performance

Measured with GCC 16.2 (`-O3`) on Windows 11, Intel Core i7-8565U (4 cores, 8 threads). Medians, in nanoseconds: per call for add, query and cancel, and per order for the others. "Before" is the first version of this code.

| Orders | | Add | Query | Cancel | Cancel by user | Cancel by security | List all |
|---:|---|---:|---:|---:|---:|---:|---:|
| 1,000 | before | 1,795 | 447 | 1,316 | 3,241 | 1,215 | 153 |
| | now | 1,036 | 27 | 155 | 640 | 111 | 336 |
| 10,000 | before | 2,755 | 439 | 4,509 | 4,739 | 3,881 | 147 |
| | now | 512 | 26 | 188 | 182 | 87 | 238 |
| 100,000 | before | 5,284 | 429 | 11,067 | 10,317 | 4,778 | 141 |
| | now | 544 | 36 | 392 | 172 | 138 | 317 |
| 1,000,000 | now | 931 | 59 | 659 | 283 | 186 | 471 |

Listing is slower than before because it now works out the filled quantities; in exchange, the cache is only locked while a compact copy is made.

Several threads on the same cache, in million operations per second:

| Threads | Add + cancel, before | now | Add + cancel + 8 queries, before | now |
|---:|---:|---:|---:|---:|
| 1 | 0.44 | 2.56 | 1.63 | 10.66 |
| 2 | 0.14 | 3.18 | 0.53 | 14.33 |
| 4 | 0.10 | 4.81 | 0.36 | 21.76 |
| 8 | 0.04 | 6.25 | 0.21 | 27.96 |

The orders are spread over 200 securities. Adds and cancels on the same security wait for each other, so a single busy security gains little from more threads (queries are not affected).

Remark: on this table, "before" uses `std::mutex` in place of `std::shared_timed_mutex`, which does not work reliably under contention on this GCC build.

Reproduce with `runBenchmark`. The numbers depend on the machine and vary between runs. The 29.19M ops/s on the logo are from an earlier measurement of the last column (8 threads, add + cancel + 8 queries).


## Compilation

### CMake

    cmake -S CachedOrders -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build --config Release
    ctest --test-dir build -C Release --output-on-failure

Requires CMake 3.20. GoogleTest is downloaded if it is not installed. Add `-G Ninja` to use Ninja. Options:

 - `-DORDERCACHE_NATIVE=ON`: optimizes for the CPU of this machine
 - `-DORDERCACHE_SANITIZE=address,undefined`: enables sanitizers (GCC/Clang)
 - `-DBUILD_TESTING=OFF`: does not build the tests

Tested with GCC 16.2 and Clang 23.1 on Windows.

### Visual Studio 2022 IDE

Opens the file "CachedOrders.sln"


## Compilation flags

    #define THROW_EXCEPTIONS                       - enables the validation of methods parameters throwing exceptions (DO NOT USE THIS with the unit tests)
    #define EXTENDED_TESTING                       - runs aditional unit tests (more tests) :) (enabled by CMake)
    #define SHOW_EXECUTION_TIMES                   - shows execution times on console
    #define _DEBUG                                 - enables debug messages on console (automatically defined on Visual Studio IDE when selecting "Debug/Release" configuration)
    #define _CRT_SECURE_NO_WARNINGS                - disables some warnings on Visual Studio IDE



## Author

- **[Jorge Albuquerque](mailto:quantamentalguy@gmail.com)**, Ph.D. [[LinkedIn](https://www.linkedin.com/in/jorgealbuquerque)] [[X](https://x.com/quantamentalguy)]
- GitHub: [fortalbrz/OrderMatching](https://github.com/fortalbrz/OrderMatching)


## License


Copyright (c) 2024, [Jorge Albuquerque](https://www.linkedin.com/in/jorgealbuquerque/) 

All rights reserved.

Redistribution and use in source and binary forms, with or without modification, are permitted provided that the following conditions are met:
- Redistributions of source code must retain the above copyright notice, this list of conditions and the following disclaimer.
- Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the following disclaimer in the documentation and/or other materials provided with the distribution.
- Neither the name of Hossein Moein and/or the DataFrame nor the names of its contributors may be used to endorse or promote products derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL Hossein Moein BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
