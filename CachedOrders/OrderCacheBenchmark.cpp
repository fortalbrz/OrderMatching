/*
Benchmark of the order cache. Only uses the methods of OrderCacheInterface, so that it can be
compiled against any version of OrderCache.

    runBenchmark [largest number of orders, default 1000000] [threads: 0 skips, default all cores]

Every line is the median of several runs, each one on a new cache.
*/
#include "OrderCache.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Input {
    std::string id, security, side;
    unsigned int qty;
    std::string user, company;
};

std::vector<Input> makeInputs(size_t count, const std::string& prefix, unsigned int seed) {
    std::mt19937 random(seed);
    const size_t securities = std::min<size_t>(std::max<size_t>(count / 1000, 10), 1000);
    std::vector<Input> inputs;
    inputs.reserve(count);
    for (size_t i = 0; i < count; i++)
        inputs.push_back(Input{ prefix + std::to_string(i), "Sec" + std::to_string(random() % securities),
            random() % 2 ? "Buy" : "Sell", (unsigned int)(1 + random() % 50) * 100,
            "User" + std::to_string(random() % 1000), "Company" + std::to_string(random() % 50) });
    return inputs;
}

std::unique_ptr<OrderCache> makeCache() {
    std::unique_ptr<OrderCache> cache(new OrderCache());
    cache->setVerbose(false);
    return cache;
}

void add(OrderCache& cache, const Input& o) {
    cache.addOrder(Order{ o.id, o.security, o.side, o.qty, o.user, o.company });
}

double nanoseconds(const std::function<void()>& work) {
    const auto start = std::chrono::steady_clock::now();
    work();
    return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
}

double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

std::atomic<unsigned long long> sink{ 0 };   // keeps results from being optimized away

void singleThread(size_t count) {
    const int runs = count >= 1000000 ? 3 : 7;
    const std::vector<Input> inputs = makeInputs(count, "Order", 1);
    std::vector<Input> shuffled = inputs;
    std::shuffle(shuffled.begin(), shuffled.end(), std::mt19937(2));
    std::vector<double> adding, querying, listing, cancelling, byUser, bySecurity;

    for (int run = 0; run < runs; run++) {
        auto cache = makeCache();
        adding.push_back(nanoseconds([&] { for (const Input& o : inputs) add(*cache, o); }) / count);
        const size_t queries = 200000;
        querying.push_back(nanoseconds([&] {
            unsigned long long total = 0;
            for (size_t i = 0; i < queries; i++)
                total += cache->getMatchingSizeForSecurity(shuffled[i % count].security);
            sink += total;
        }) / queries);
        listing.push_back(nanoseconds([&] { sink += cache->getAllOrders().size(); }) / count);
        cancelling.push_back(nanoseconds([&] { for (const Input& o : shuffled) cache->cancelOrder(o.id); }) / count);

        cache = makeCache();
        for (const Input& o : inputs)
            add(*cache, o);
        byUser.push_back(nanoseconds([&] {
            for (int u = 0; u < 1000; u++)
                cache->cancelOrdersForUser("User" + std::to_string(u));
        }) / count);

        cache = makeCache();
        for (const Input& o : inputs)
            add(*cache, o);
        bySecurity.push_back(nanoseconds([&] {
            for (int s = 0; s < 1000; s++)
                cache->cancelOrdersForSecIdWithMinimumQty("Sec" + std::to_string(s), 0);
        }) / count);
    }
    std::printf("%9zu %10.0f %10.0f %10.0f %14.0f %14.0f %10.0f\n", count, median(adding), median(querying),
        median(cancelling), median(byUser), median(bySecurity), median(listing));
    std::fflush(stdout);
}

/// Each thread adds its orders and cancels them later, keeping a window of live ones.
/// queriesPerAdd: size queries after each add. Returns million operations per second.
double multiThread(unsigned int threads, int queriesPerAdd) {
    const size_t perThread = 200000, window = 5000;
    std::vector<std::vector<Input>> inputs;
    for (unsigned int t = 0; t < threads; t++)
        inputs.push_back(makeInputs(perThread, "T" + std::to_string(t) + "-", t));
    std::vector<double> rates;
    for (int run = 0; run < 5; run++) {
        auto cache = makeCache();
        std::atomic<unsigned int> ready{ 0 };
        std::atomic<bool> go{ false };
        std::vector<std::thread> workers;
        for (unsigned int t = 0; t < threads; t++)
            workers.emplace_back([&, t] {
                unsigned long long total = 0;
                ready++;
                while (!go)
                    std::this_thread::yield();
                for (size_t i = 0; i < perThread; i++) {
                    add(*cache, inputs[t][i]);
                    if (i >= window)
                        cache->cancelOrder(inputs[t][i - window].id);
                    for (int q = 0; q < queriesPerAdd; q++)
                        total += cache->getMatchingSizeForSecurity(inputs[t][(i + q) % perThread].security);
                }
                sink += total;
            });
        while (ready < threads)
            std::this_thread::yield();
        const double time = nanoseconds([&] {
            go = true;
            for (std::thread& worker : workers)
                worker.join();
        });
        rates.push_back(threads * (perThread * (2.0 + queriesPerAdd) - window) / time * 1000);
    }
    return median(rates);
}

} // namespace


int main(int argc, char** argv) {
    const size_t largest = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1000000;
    const unsigned int threads = argc > 2 ? (unsigned int)std::atoi(argv[2]) : std::max(1u, std::thread::hardware_concurrency());

    std::printf("One thread, nanoseconds per order (per call for add, query and cancel)\n");
    std::printf("%9s %10s %10s %10s %14s %14s %10s\n", "orders", "add", "query", "cancel", "cancel user", "cancel sec.", "list");
    for (size_t count = 1000; count <= largest; count *= 10)
        singleThread(count);

    if (threads > 0) {
        std::printf("\nSeveral threads, million operations per second\n%9s %16s %22s\n", "threads", "add + cancel", "add + cancel + 8 query");
        for (unsigned int t = 1; t <= threads; t *= 2) {
            const double changes = multiThread(t, 0);
            std::printf("%9u %16.2f %22.2f\n", t, changes, multiThread(t, 8));
            std::fflush(stdout);
        }
    }
    return sink == 1 ? 1 : 0;
}
