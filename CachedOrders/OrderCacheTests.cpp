#include "OrderCache.h"
#include "gtest/gtest.h"
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <stdexcept>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <map>
#include <set>
#include <random>


// Lets a test make an allocation of the current thread fail, and count the blocks in use.
namespace memory {
    static thread_local long failAfter = -1;   // number of allocations until the one that fails, < 0: never
    static std::atomic<long> blocks{ 0 };

    static void* allocate(std::size_t size) {
        if (failAfter >= 0 && failAfter-- == 0)
            throw std::bad_alloc();
        void* block = std::malloc(size > 0 ? size : 1);
        if (!block)
            throw std::bad_alloc();
        blocks++;
        return block;
    }

    // keeps the address of the block right before the aligned part
    static void* allocateAligned(std::size_t size, std::size_t alignment) {
        void* block = allocate(size + alignment + sizeof(void*));
        const std::uintptr_t first = reinterpret_cast<std::uintptr_t>(block) + sizeof(void*);
        void** aligned = reinterpret_cast<void**>((first + alignment - 1) / alignment * alignment);
        aligned[-1] = block;
        return aligned;
    }

    static void release(void* block) noexcept {
        if (block)
            blocks--;
        std::free(block);
    }

    static void releaseAligned(void* aligned) noexcept {
        if (aligned)
            release(static_cast<void**>(aligned)[-1]);
    }

    // false if the standard library is a DLL with its own operator new
    static bool seesLibraryAllocations() {
        const long before = blocks;
        const std::string text(1000, 'x');
        std::ostringstream stream;
        stream << text;
        const std::string copy = stream.str();
        return blocks >= before + 3 && copy == text;
    }
}

// sanitizers come with their own operators: when both cannot be linked together, CMake defines this
#ifndef KEEP_LIBRARY_NEW
void* operator new(std::size_t size) { return memory::allocate(size); }
void* operator new[](std::size_t size) { return memory::allocate(size); }
void operator delete(void* block) noexcept { memory::release(block); }
void operator delete[](void* block) noexcept { memory::release(block); }
void operator delete(void* block, std::size_t) noexcept { memory::release(block); }
void operator delete[](void* block, std::size_t) noexcept { memory::release(block); }
void* operator new(std::size_t size, std::align_val_t alignment) { return memory::allocateAligned(size, std::size_t(alignment)); }
void* operator new[](std::size_t size, std::align_val_t alignment) { return memory::allocateAligned(size, std::size_t(alignment)); }
void operator delete(void* block, std::align_val_t) noexcept { memory::releaseAligned(block); }
void operator delete[](void* block, std::align_val_t) noexcept { memory::releaseAligned(block); }
void operator delete(void* block, std::size_t, std::align_val_t) noexcept { memory::releaseAligned(block); }
void operator delete[](void* block, std::size_t, std::align_val_t) noexcept { memory::releaseAligned(block); }
#endif


// Independent reference for the expected results: maximum flow (augmenting paths) over
// individual orders, with an edge from every buy to every sell of another company.
namespace oracle {

    struct TestOrder {
        std::string id, sec, side;
        unsigned int qty;
        std::string user, company;
        Order make() const { return Order{ id, sec, side, qty, user, company }; }
    };

    static unsigned long long maxFlow(const std::vector<TestOrder>& orders) {
        const size_t n = orders.size(), source = n, sink = n + 1;
        std::vector<std::vector<unsigned long long>> cap(n + 2, std::vector<unsigned long long>(n + 2, 0));
        for (size_t i = 0; i < n; i++) {
            if (orders[i].side == "Sell") {
                cap[i][sink] = orders[i].qty;
                continue;
            }
            cap[source][i] = orders[i].qty;
            for (size_t j = 0; j < n; j++)
                if (orders[j].side == "Sell" && orders[j].company != orders[i].company)
                    cap[i][j] = orders[i].qty;
        }
        unsigned long long total = 0;
        while (true) {
            std::vector<size_t> parent(n + 2, SIZE_MAX), queue{ source };
            parent[source] = source;
            for (size_t head = 0; head < queue.size() && parent[sink] == SIZE_MAX; head++)
                for (size_t v = 0; v < n + 2; v++)
                    if (parent[v] == SIZE_MAX && cap[queue[head]][v] > 0) {
                        parent[v] = queue[head];
                        queue.push_back(v);
                    }
            if (parent[sink] == SIZE_MAX)
                return total;
            unsigned long long flow = ULLONG_MAX;
            for (size_t v = sink; v != source; v = parent[v])
                flow = std::min(flow, cap[parent[v]][v]);
            for (size_t v = sink; v != source; v = parent[v]) {
                cap[parent[v]][v] -= flow;
                cap[v][parent[v]] += flow;
            }
            total += flow;
        }
    }

    static std::vector<TestOrder> bySecurity(const std::vector<TestOrder>& orders, const std::string& sec) {
        std::vector<TestOrder> result;
        for (const TestOrder& o : orders)
            if (o.sec == sec)
                result.push_back(o);
        return result;
    }

    static TestOrder randomOrder(std::mt19937& rnd, const std::string& id, unsigned int companies = 4) {
        return TestOrder{ id, "Sec" + std::to_string(rnd() % 3), rnd() % 2 ? "Buy" : "Sell",
            (unsigned int)(rnd() % 8) * 100, "User" + std::to_string(rnd() % 5), "Company" + std::to_string(rnd() % companies) };
    }
}


class OrderCacheTest : public ::testing::Test {
protected:
    OrderCache cache;
};


// Test U1: Add order to cache
TEST_F(OrderCacheTest, U1_UnitTest_addOrder) {
    cache.addOrder(Order{"OrdId1", "SecId1", "Buy", 1000, "User1", "CompanyA"});
    cache.addOrder(Order{"OrdId2", "SecId2", "Sell", 3000, "User2", "CompanyB"});
    cache.addOrder(Order{"OrdId3", "SecId1", "Sell", 500, "User3", "CompanyA"});
    cache.addOrder(Order{"OrdId4", "SecId2", "Buy", 600, "User4", "CompanyC"});
    cache.addOrder(Order{"OrdId5", "SecId2", "Buy", 100, "User5", "CompanyB"});
    cache.addOrder(Order{"OrdId6", "SecId3", "Buy", 1000, "User6", "CompanyD"});
    cache.addOrder(Order{"OrdId7", "SecId2", "Buy", 2000, "User7", "CompanyE"});
    cache.addOrder(Order{"OrdId8", "SecId2", "Sell", 5000, "User8", "CompanyE"});
    ASSERT_EQ(1,1);    
}

// Test U2: Get all orders from cache
TEST_F(OrderCacheTest, U2_UnitTest_getAllOrders) {
    cache.setVerbose(false);
    cache.addOrder(Order{"OrdId1", "SecId1", "Buy", 1000, "User1", "CompanyA"});
    cache.addOrder(Order{"OrdId2", "SecId2", "Sell", 3000, "User2", "CompanyB"});
    cache.addOrder(Order{"OrdId3", "SecId1", "Sell", 500, "User3", "CompanyA"});
    cache.addOrder(Order{"OrdId4", "SecId2", "Buy", 600, "User4", "CompanyC"});
    cache.addOrder(Order{"OrdId5", "SecId2", "Buy", 100, "User5", "CompanyB"});
    cache.addOrder(Order{"OrdId6", "SecId3", "Buy", 1000, "User6", "CompanyD"});
    cache.addOrder(Order{"OrdId7", "SecId2", "Buy", 2000, "User7", "CompanyE"});
    cache.addOrder(Order{"OrdId8", "SecId2", "Sell", 5000, "User8", "CompanyE"});
    cache.setVerbose(true);
    std::vector<Order> allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 8);
    
}

// Test U3: Cancel order
TEST_F(OrderCacheTest, U3_UnitTest_cancelOrder) {
    cache.setVerbose(false);
    cache.addOrder(Order{"OrdId1", "SecId1", "Buy", 100, "User1", "Company1"});
    cache.addOrder(Order{"OrdId2", "SecId1", "Sell", 100, "User2", "Company1"});
    cache.setVerbose(true);
    std::vector<Order> allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 2);

    // Cancel order 2
    cache.cancelOrder("OrdId2");
    allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 1);
    ASSERT_EQ(allOrders[0].orderId(), "OrdId1");

    // Cancel order 1
    cache.cancelOrder("OrdId1");
    allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 0);

    // Cancel an order that does not exist
    cache.cancelOrder("OrdId3");
    ASSERT_EQ(allOrders.size(), 0);
}

// Test U4: Cancel orders for user
TEST_F(OrderCacheTest, U4_UnitTest_cancelOrdersForUser) {
    cache.setVerbose(false);
    cache.addOrder(Order{"OrdId1", "SecId1", "Buy", 1000, "User1", "CompanyA"});
    cache.addOrder(Order{"OrdId2", "SecId1", "Buy", 600, "User2", "CompanyB"});
    cache.addOrder(Order{"OrdId3", "SecId2", "Sell", 3000, "User1", "CompanyB"});
    cache.addOrder(Order{"OrdId4", "SecId2", "Sell", 500, "User2", "CompanyA"});
    cache.setVerbose(true);
    std::vector<Order> allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 4);

    // Cancel all orders for User1
    cache.cancelOrdersForUser("User1");
    allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 2); // Two orders left

    // Cancel all orders for User2
    cache.cancelOrdersForUser("User2");
    allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 0); // No orders left

    // Cancel an order for a user ID that does not exist
    cache.cancelOrdersForUser("User3");
    ASSERT_EQ(allOrders.size(), 0); // No orders left
}



// Test U5: Cancel orders for security with minimum quantity
TEST_F(OrderCacheTest, U5_UnitTest_cancelOrdersForSecIdWithMinimumQty) {
    OrderCache cache;
    cache.setVerbose(false);
    cache.addOrder(Order{"1", "SecId1", "Buy", 200, "User1", "Company1"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 200, "User2", "Company1"});
    cache.addOrder(Order{"3", "SecId1", "Buy", 100, "User1", "Company1"});
    cache.setVerbose(true);
    cache.cancelOrdersForSecIdWithMinimumQty("SecId1", 300);
    std::vector<Order> allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 3);
    
    // Cancel all orders with security ID 1 and minimum quantity 200
    cache.cancelOrdersForSecIdWithMinimumQty("SecId1", 200);
    allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 1);
    
    // Cancel all orders with security ID 1 and minimum quantity 100
    cache.cancelOrdersForSecIdWithMinimumQty("SecId1", 100);
    allOrders = cache.getAllOrders();
    ASSERT_EQ(allOrders.size(), 0);        
}


// Test U6: First example from README.txt
TEST_F(OrderCacheTest, U6_UnitTest_getMatchingSizeForSecurityTest_Example1) {
    OrderCache cache;
    cache.setVerbose(false);
    cache.addOrder(Order{"OrdId1", "SecId1", "Buy", 1000, "User1", "CompanyA"});
    cache.addOrder(Order{"OrdId2", "SecId2", "Sell", 3000, "User2", "CompanyB"});
    cache.addOrder(Order{"OrdId3", "SecId1", "Sell", 500, "User3", "CompanyA"});
    cache.addOrder(Order{"OrdId4", "SecId2", "Buy", 600, "User4", "CompanyC"});
    cache.addOrder(Order{"OrdId5", "SecId2", "Buy", 100, "User5", "CompanyB"});
    cache.addOrder(Order{"OrdId6", "SecId3", "Buy", 1000, "User6", "CompanyD"});
    cache.addOrder(Order{"OrdId7", "SecId2", "Buy", 2000, "User7", "CompanyE"});
    cache.addOrder(Order{"OrdId8", "SecId2", "Sell", 5000, "User8", "CompanyE"});
    cache.setVerbose(true);

    unsigned int matchingSize = cache.getMatchingSizeForSecurity("SecId1");
    ASSERT_EQ(matchingSize, 0);

    matchingSize = cache.getMatchingSizeForSecurity("SecId2");
    ASSERT_EQ(matchingSize, 2700);

    matchingSize = cache.getMatchingSizeForSecurity("SecId3");
    ASSERT_EQ(matchingSize, 0);
}


// Test U7: Second example from README.txt
TEST_F(OrderCacheTest, U7_UnitTest_getMatchingSizeForSecurityTest_Example2) {
    OrderCache cache;
    cache.setVerbose(false);
    cache.addOrder(Order{"OrdId1", "SecId1", "Sell", 100, "User10", "Company2"});
    cache.addOrder(Order{"OrdId2", "SecId3", "Sell", 200, "User8", "Company2"});
    cache.addOrder(Order{"OrdId3", "SecId1", "Buy", 300, "User13", "Company2"});
    cache.addOrder(Order{"OrdId4", "SecId2", "Sell", 400, "User12", "Company2"});
    cache.addOrder(Order{"OrdId5", "SecId3", "Sell", 500, "User7", "Company2"});
    cache.addOrder(Order{"OrdId6", "SecId3", "Buy", 600, "User3", "Company1"});
    cache.addOrder(Order{"OrdId7", "SecId1", "Sell", 700, "User10", "Company2"});
    cache.addOrder(Order{"OrdId8", "SecId1", "Sell", 800, "User2", "Company1"});
    cache.addOrder(Order{"OrdId9", "SecId2", "Buy", 900, "User6", "Company2"});
    cache.addOrder(Order{"OrdId10", "SecId2", "Sell", 1000, "User5", "Company1"});
    cache.addOrder(Order{"OrdId11", "SecId1", "Sell", 1100, "User13", "Company2"});
    cache.addOrder(Order{"OrdId12", "SecId2", "Buy", 1200, "User9", "Company2"});
    cache.addOrder(Order{"OrdId13", "SecId1", "Sell", 1300, "User1", "Company1"});
    cache.setVerbose(true);

    unsigned int matchingSize = cache.getMatchingSizeForSecurity("SecId1");
    ASSERT_EQ(matchingSize, 300);

    matchingSize = cache.getMatchingSizeForSecurity("SecId2");
    ASSERT_EQ(matchingSize, 1000);

    matchingSize = cache.getMatchingSizeForSecurity("SecId3");
    ASSERT_EQ(matchingSize, 600);
}

// Test U8: Third example from README.txt
TEST_F(OrderCacheTest, U8_UnitTest_getMatchingSizeForSecurityTest_Example3) {
    OrderCache cache;
    cache.setVerbose(false);
    cache.addOrder(Order{"OrdId1", "SecId3", "Sell", 100, "User1", "Company1"});
    cache.addOrder(Order{"OrdId2", "SecId3", "Sell", 200, "User3", "Company2"});
    cache.addOrder(Order{"OrdId3", "SecId1", "Buy", 300, "User2", "Company1"});
    cache.addOrder(Order{"OrdId4", "SecId3", "Sell", 400, "User5", "Company2"});
    cache.addOrder(Order{"OrdId5", "SecId2", "Sell", 500, "User2", "Company1"});
    cache.addOrder(Order{"OrdId6", "SecId2", "Buy", 600, "User3", "Company2"});
    cache.addOrder(Order{"OrdId7", "SecId2", "Sell", 700, "User1", "Company1"});
    cache.addOrder(Order{"OrdId8", "SecId1", "Sell", 800, "User2", "Company1"});
    cache.addOrder(Order{"OrdId9", "SecId1", "Buy", 900, "User5", "Company2"});
    cache.addOrder(Order{"OrdId10", "SecId1", "Sell", 1000, "User1", "Company1"});
    cache.addOrder(Order{"OrdId11", "SecId2", "Sell", 1100, "User6", "Company2"});
    cache.setVerbose(true);

    unsigned int matchingSize = cache.getMatchingSizeForSecurity("SecId1");
    ASSERT_EQ(matchingSize, 900);

    matchingSize = cache.getMatchingSizeForSecurity("SecId2");
    ASSERT_EQ(matchingSize, 600);

    matchingSize = cache.getMatchingSizeForSecurity("SecId3");
    ASSERT_EQ(matchingSize, 0);
}

// Test O1: Matching Orders with Different Quantities
TEST_F(OrderCacheTest, O1_OrderMatchingTest_TestDifferentQuantities) {
    cache.setVerbose(false);
    cache.addOrder(Order{"1", "SecId1", "Buy", 5000, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 2000, "User2", "CompanyB"});
    cache.addOrder(Order{"3", "SecId1", "Sell", 1000, "User3", "CompanyC"});
    cache.setVerbose(true);

    unsigned int matchingSize = cache.getMatchingSizeForSecurity("SecId1");
    ASSERT_EQ(matchingSize, 3000); // 2000 from Order 2 and 1000 from Order 3 should match with Order 1
}

// Test O2: Complex Order Combinations
TEST_F(OrderCacheTest, O2_OrderMatchingTest_TestComplexCombinations) {
    cache.setVerbose(false);
    cache.addOrder(Order{"1", "SecId2", "Buy", 7000, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId2", "Sell", 3000, "User2", "CompanyB"});
    cache.addOrder(Order{"3", "SecId2", "Sell", 4000, "User3", "CompanyC"});
    cache.addOrder(Order{"4", "SecId2", "Buy", 500, "User4", "CompanyD"});
    cache.addOrder(Order{"5", "SecId2", "Sell", 500, "User5", "CompanyE"});
    cache.setVerbose(true);

    unsigned int matchingSize = cache.getMatchingSizeForSecurity("SecId2");
    ASSERT_EQ(matchingSize, 7500); // 7000 from Order 1 and 500 from Order 4 should fully match with Orders 2, 3, and 5
}

// Test O3: Orders from the Same Company Should Not Match
TEST_F(OrderCacheTest, O3_OrderMatchingTest_TestSameCompanyNoMatch) {
    cache.setVerbose(false);
    cache.addOrder(Order{"1", "SecId3", "Buy", 2000, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId3", "Sell", 2000, "User2", "CompanyA"}); // Same company as Order 1
    cache.setVerbose(true);

    unsigned int matchingSize = cache.getMatchingSizeForSecurity("SecId3");
    ASSERT_EQ(matchingSize, 0); // No match should occur since both orders are from the same company
}



// Test C1: Cancelling an Order that Does Not Exist
TEST_F(OrderCacheTest, C1_CancellationTest_CancelNonExistentOrder) {
    cache.cancelOrder("NonExistentOrder");
    // Assuming getAllOrders() returns all current orders, the size should be 0 for an empty cache.
    std::vector<Order> allOrders = cache.getAllOrders();
    ASSERT_TRUE(allOrders.empty());
}

// Test C2: Partial Cancellation Based on Minimum Quantity
TEST_F(OrderCacheTest, C2_CancellationTest_CancelOrdersPartialOnMinQty) {
    cache.setVerbose(false);
    cache.addOrder(Order{"1", "SecId1", "Buy", 200, "User1", "Company1"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 500, "User2", "Company1"});
    cache.addOrder(Order{"3", "SecId1", "Buy", 300, "User3", "Company2"});
    cache.setVerbose(true);

    // Cancel orders for SecId1 with a minimum quantity of 300
    cache.cancelOrdersForSecIdWithMinimumQty("SecId1", 300);

    std::vector<Order> allOrders = cache.getAllOrders();
    // Only the order with quantity 200 should remain
    ASSERT_EQ(allOrders.size(), 1);
    ASSERT_EQ(allOrders[0].orderId(), "1");
}



// Test C3: Cancelling Multiple Orders for the Same User or Security ID
TEST_F(OrderCacheTest, C3_CancellationTest_CancelMultipleOrdersForUser) {
    cache.setVerbose(false);
    cache.addOrder(Order{"1", "SecId1", "Buy", 200, "User1", "Company1"});
    cache.addOrder(Order{"2", "SecId2", "Sell", 300, "User1", "Company1"});
    cache.addOrder(Order{"3", "SecId3", "Buy", 400, "User2", "Company2"});
    cache.setVerbose(true);

    // Cancel all orders for User1
    cache.cancelOrdersForUser("User1");

    std::vector<Order> allOrders = cache.getAllOrders();
    // Only the order for User2 should remain
    ASSERT_EQ(allOrders.size(), 1);
    ASSERT_EQ(allOrders[0].orderId(), "3");
}

// Test M1: Multiple Small Orders Matching a Larger Order
TEST_F(OrderCacheTest, M1_MatchingSizeTest_MultipleSmallOrdersMatchingLargeOrder) {
    cache.setVerbose(false);
    cache.addOrder(Order{"1", "SecId1", "Buy", 10000, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 2000, "User2", "CompanyB"});
    cache.addOrder(Order{"3", "SecId1", "Sell", 1500, "User3", "CompanyC"});
    cache.addOrder(Order{"4", "SecId1", "Sell", 2500, "User4", "CompanyD"});
    cache.addOrder(Order{"5", "SecId1", "Sell", 4000, "User5", "CompanyE"});
    cache.setVerbose(true);

    unsigned int matchingSize = cache.getMatchingSizeForSecurity("SecId1");
    ASSERT_EQ(matchingSize, 10000); // Total of 10000 from orders 2, 3, 4, and 5 should match with order 1
}

// Test M2: Multiple Matching Combinations
TEST_F(OrderCacheTest, M2_MatchingSizeTest_MultipleMatchingCombinations) {
    cache.setVerbose(false);
    cache.addOrder(Order{"1", "SecId2", "Buy", 6000, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId2", "Sell", 2000, "User2", "CompanyB"});
    cache.addOrder(Order{"3", "SecId2", "Sell", 3000, "User3", "CompanyC"});
    cache.addOrder(Order{"4", "SecId2", "Buy", 1000, "User4", "CompanyD"});
    cache.addOrder(Order{"5", "SecId2", "Sell", 1500, "User5", "CompanyE"});
    cache.setVerbose(true);

    unsigned int matchingSize = cache.getMatchingSizeForSecurity("SecId2");
    ASSERT_EQ(matchingSize, 6500); // Total of 6500 (2000 from Order 2, 3000 from Order 3, 1500 from Order 5) should match with Orders 1 and 4
}




// Test V1: Converting an order to text must not write to the console
TEST_F(OrderCacheTest, V1_OrderTest_StrDoesNotPrint) {
    Order order{"1", "SecId1", "Buy", 5, "User1", "CompanyA"};
    ::testing::internal::CaptureStdout();
    std::string text = order.str();
    std::string printed = ::testing::internal::GetCapturedStdout();
    ASSERT_EQ(printed, "");
    ASSERT_EQ(text, "order{id: 1, security: SecId1, side: Buy, qty: 5, working: 5, filled: 0, user: User1, company: CompanyA}");
}

// Test V2: Copies of an order have their own lock, shared locks stack and exclude exclusive ones
TEST_F(OrderCacheTest, V2_OrderTest_LockIsPerCopy) {
    Order order{"1", "SecId1", "Buy", 5, "User1", "CompanyA"};
    ASSERT_FALSE(order.unlock());
    ASSERT_TRUE(order.lock());
    ASSERT_FALSE(order.lock());
    ASSERT_TRUE(order.locked());

    Order copy = order;
    ASSERT_FALSE(copy.locked());
    ASSERT_TRUE(copy.lock());
    ASSERT_TRUE(copy.unlock());

    ASSERT_TRUE(order.locked());
    ASSERT_TRUE(order.unlock());

    ASSERT_TRUE(order.lock(true));
    ASSERT_TRUE(order.lock(true));
    ASSERT_FALSE(order.lock());
    ASSERT_TRUE(order.unlock(true));
    ASSERT_TRUE(order.unlock(true));
    ASSERT_FALSE(order.unlock(true));
    ASSERT_FALSE(order.locked());
}


// Test E1: Cancelled orders no longer count as matched
TEST_F(OrderCacheTest, E1_ExactMatch_CancelReducesMatch) {
    cache.addOrder(Order{"1", "SecId1", "Buy", 100, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 100, "User2", "CompanyB"});
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 100u);
    cache.cancelOrder("1");
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 0u);
    cache.addOrder(Order{"3", "SecId1", "Buy", 40, "User1", "CompanyC"});
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 40u);
}

// Test E2: First-come matching pairs C with B and leaves A facing itself (100), the maximum is 200
TEST_F(OrderCacheTest, E2_ExactMatch_BeatsGreedy) {
    cache.addOrder(Order{"1", "SecId1", "Sell", 100, "User1", "CompanyB"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 100, "User2", "CompanyA"});
    cache.addOrder(Order{"3", "SecId1", "Buy", 100, "User3", "CompanyC"});
    cache.addOrder(Order{"4", "SecId1", "Buy", 100, "User4", "CompanyA"});
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 200u);
}

// Test E3: A total that does not fit the return type is capped, and is exact again when it fits
TEST_F(OrderCacheTest, E3_ExactMatch_LargeTotalsAreCapped) {
    cache.addOrder(Order{"1", "SecId1", "Buy", 3000000000u, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 3000000000u, "User2", "CompanyB"});
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 3000000000u);
    cache.addOrder(Order{"3", "SecId1", "Buy", 3000000000u, "User1", "CompanyA"});
    cache.addOrder(Order{"4", "SecId1", "Sell", 3000000000u, "User2", "CompanyB"});
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), UINT_MAX);
    cache.cancelOrder("1");
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 3000000000u);
}

// Test E4: Random adds and cancels of every kind agree with the reference after every step
TEST_F(OrderCacheTest, E4_ExactMatch_RandomAgainstMaxFlow) {
    for (unsigned int seed = 0; seed < 200; seed++) {   // up to 40 companies: their indexes have to grow
        std::mt19937 rnd(seed);
        OrderCache book;
        book.setVerbose(false);
        std::vector<oracle::TestOrder> live;
        auto removeIf = [&live](auto condition) { live.erase(std::remove_if(live.begin(), live.end(), condition), live.end()); };

        for (int step = 0; step < 100; step++) {
            const unsigned int action = rnd() % 20;
            if (action < 14) {
                live.push_back(oracle::randomOrder(rnd, "Order" + std::to_string(step), 1 + seed % 40));
                book.addOrder(live.back().make());
            }
            else if (action < 18) {
                const std::string id = "Order" + std::to_string(rnd() % (step + 1));
                removeIf([&](const oracle::TestOrder& o) { return o.id == id; });
                book.cancelOrder(id);
            }
            else if (action == 18) {
                const std::string user = "User" + std::to_string(rnd() % 5);
                removeIf([&](const oracle::TestOrder& o) { return o.user == user; });
                book.cancelOrdersForUser(user);
            }
            else {
                const std::string sec = "Sec" + std::to_string(rnd() % 3);
                const unsigned int minQty = (unsigned int)(rnd() % 8) * 100;
                removeIf([&](const oracle::TestOrder& o) { return o.sec == sec && o.qty >= minQty; });
                book.cancelOrdersForSecIdWithMinimumQty(sec, minQty);
            }

            for (const std::string sec : { "Sec0", "Sec1", "Sec2" })
                ASSERT_EQ(book.getMatchingSizeForSecurity(sec), oracle::maxFlow(oracle::bySecurity(live, sec)))
                    << "seed " << seed << ", step " << step << ", " << sec;

            const std::vector<Order> all = book.getAllOrders();
            ASSERT_EQ(book.size(), live.size());
            ASSERT_EQ(all.size(), live.size());
            for (size_t i = 0; i < all.size(); i++) {   // newest first
                const oracle::TestOrder& expected = live[live.size() - 1 - i];
                ASSERT_EQ(all[i].orderId(), expected.id);
                ASSERT_EQ(all[i].securityId(), expected.sec);
                ASSERT_EQ(all[i].side(), expected.side);
                ASSERT_EQ(all[i].qty(), expected.qty);
                ASSERT_EQ(all[i].user(), expected.user);
                ASSERT_EQ(all[i].company(), expected.company);
            }
        }
    }
}

// Test E5: Duplicated ids are ignored; a cancelled id can be used again
TEST_F(OrderCacheTest, E5_ExactMatch_DuplicatedAndReusedIds) {
    cache.addOrder(Order{"1", "SecId1", "Buy", 100, "User1", "CompanyA"});
    cache.addOrder(Order{"1", "SecId2", "Sell", 700, "User2", "CompanyB"});
    ASSERT_EQ(cache.size(), 1u);
    ASSERT_EQ(cache.getOrder("1").qty(), 100u);

    cache.cancelOrder("1");
    ASSERT_FALSE(cache.exists("1"));
    cache.addOrder(Order{"1", "SecId2", "Sell", 700, "User2", "CompanyB"});
    ASSERT_TRUE(cache.exists("1"));
    ASSERT_EQ(cache.getOrder("1").securityId(), "SecId2");
    cache.cancelOrdersForUser("User1");
    ASSERT_EQ(cache.size(), 1u);
    cache.cancelOrdersForUser("User2");
    ASSERT_EQ(cache.size(), 0u);
}

// Test E6: Identifiers of every length work, including empty and very long ones
TEST_F(OrderCacheTest, E6_ExactMatch_IdentifiersOfAnyLength) {
    std::vector<std::string> ids;
    for (size_t length = 0; length <= 70; length++) {
        ids.push_back(std::string(length, 'x'));
        for (size_t i = 0; i < length; i++) {   // same length, one different character on each position
            ids.push_back(std::string(length, 'x'));
            ids.back()[i] = 'y';
        }
    }
    for (const std::string& id : ids)
        cache.addOrder(Order{id, "Sec" + id, "Buy", 10, "User" + id, "Company"});
    ASSERT_EQ(cache.size(), ids.size());
    cache.addOrder(Order{"counterparty", "Sec", "Sell", 10, "", ""});
    ASSERT_EQ(cache.getMatchingSizeForSecurity("Sec"), 10u);
    for (size_t i = 0; i < ids.size(); i++) {
        ASSERT_TRUE(cache.exists(ids[i]));
        if (i % 2)
            cache.cancelOrder(ids[i]);
        else
            cache.cancelOrdersForUser("User" + ids[i]);
        ASSERT_FALSE(cache.exists(ids[i]));
    }
    ASSERT_EQ(cache.size(), 1u);
    cache.cancelOrdersForUser("");
    ASSERT_EQ(cache.size(), 0u);
}

// Test E7: Orders without lots are stored, never matched, and cancelled like any other
TEST_F(OrderCacheTest, E7_ExactMatch_ZeroQuantity) {
    cache.addOrder(Order{"1", "SecId1", "Buy", 0, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 10, "User2", "CompanyB"});
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 0u);
    ASSERT_EQ(cache.size(), 2u);
    cache.cancelOrdersForSecIdWithMinimumQty("SecId1", 1);
    ASSERT_TRUE(cache.exists("1"));
    ASSERT_FALSE(cache.exists("2"));
    cache.cancelOrdersForSecIdWithMinimumQty("SecId1", 0);
    ASSERT_EQ(cache.size(), 0u);
}

// Test E8: getOrder() returns a copy that outlives the order; unknown ids are reported
TEST_F(OrderCacheTest, E8_ExactMatch_GetOrderIsACopy) {
    cache.addOrder(Order{"1", "SecId1", "Buy", 100, "User1", "CompanyA"});
    const Order& order = cache.getOrder("1");
    cache.cancelOrder("1");
    cache.addOrder(Order{"2", "SecId2", "Sell", 5, "User2", "CompanyB"});
    ASSERT_EQ(order.orderId(), "1");
    ASSERT_EQ(order.qty(), 100u);
    ASSERT_THROW(cache.getOrder("1"), std::exception);
}

// Test E9: When memory runs out at any point of an add, the cache is as before and still works
TEST_F(OrderCacheTest, E9_ExactMatch_OutOfMemory) {
    #if defined(KEEP_LIBRARY_NEW)
    return;   // allocations cannot be made to fail
    #elif defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    return;   // moving a std::string allocates on Visual Studio debug builds, and is not allowed to fail
    #endif
    const long before = memory::blocks;
    {
        OrderCache book;
        book.setVerbose(false);
        book.addOrder(Order{"sell", "SecId1", "Sell", 1000000, "User0", "Company0"});
        unsigned int matched = 0, failures = 0;
        // names that do not repeat and are too long to be stored inside a std::string
        for (int i = 0; i < 400; i++) {
            const std::string suffix = " with a long identifier " + std::to_string(i);
            for (long allowed = 0; ; allowed++) {
                Order order{"Order" + suffix, "SecId1", "Buy", 10, "User" + suffix, "Company" + suffix};
                Order other{"Other" + suffix, "Sec" + suffix, "Buy", 10, "User" + suffix, "Company" + suffix};
                memory::failAfter = allowed;
                bool added = false;
                try {
                    if (!book.exists("Order" + suffix))
                        book.addOrder(std::move(order));
                    book.addOrder(std::move(other));
                    added = true;
                }
                catch (const std::bad_alloc&) {
                    failures++;
                }
                memory::failAfter = -1;
                matched = 10 * (i + (book.exists("Order" + suffix) ? 1 : 0));
                ASSERT_EQ(book.getMatchingSizeForSecurity("SecId1"), matched);
                ASSERT_EQ(book.size(), 1u + 2 * i + book.exists("Order" + suffix) + book.exists("Other" + suffix));
                if (added)
                    break;
            }
        }
        ASSERT_GT(failures, 400u);
        ASSERT_EQ(book.getAllOrders().size(), 801u);
        for (int i = 0; i < 400; i++)
            book.cancelOrdersForUser("User with a long identifier " + std::to_string(i));
        ASSERT_EQ(book.size(), 1u);
        ASSERT_EQ(book.getMatchingSizeForSecurity("SecId1"), 0u);
    }
    if (memory::seesLibraryAllocations())
        ASSERT_EQ(memory::blocks, before);
}


// Test E10: Memory of cancelled orders is used again
TEST_F(OrderCacheTest, E10_ExactMatch_MemoryIsReused) {
    cache.setVerbose(false);
    auto churn = [this](int count) {
        for (int i = 0; i < count; i++) {
            const std::string id = "An order identifier that needs its own memory " + std::to_string(i % 1000);
            cache.addOrder(Order{id, "SecId1", i % 2 ? "Buy" : "Sell", 10, "User1", "CompanyA"});
            if (i % 3 == 0)
                cache.cancelOrder(id);
            else if (i % 3 == 1)
                cache.cancelOrdersForUser("User1");
            else
                cache.cancelOrdersForSecIdWithMinimumQty("SecId1", 0);
        }
        ASSERT_EQ(cache.size(), 0u);
    };
    churn(100000);
    const long before = memory::blocks;
    churn(100000);
    ASSERT_LE(memory::blocks, before + 10);
}

// Test E11: Lots that were filled before the order arrives do not match again
TEST_F(OrderCacheTest, E11_ExactMatch_PartiallyFilledOrders) {
    Order partial{"1", "SecId1", "Buy", 100, "User1", "CompanyA"};
    partial.fillLots(40);
    Order complete{"2", "SecId1", "Buy", 50, "User1", "CompanyA"};
    complete.fillLots(50);
    cache.addOrder(partial);
    cache.addOrder(complete);
    ASSERT_EQ(cache.getOrder("1").filledQty(), 40u);
    cache.addOrder(Order{"3", "SecId1", "Sell", 1000, "User2", "CompanyB"});
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 60u);
    ASSERT_EQ(cache.getOrder("1").qty(), 100u);
    ASSERT_EQ(cache.getOrder("1").workingQty(), 0u);
    ASSERT_EQ(cache.getOrder("3").workingQty(), 940u);
    for (const Order& order : cache.getAllOrders())
        ASSERT_EQ(order.workingQty(), order.orderId() == "3" ? 940u : 0u);
    // the minimum quantity is compared with the whole order
    cache.cancelOrdersForSecIdWithMinimumQty("SecId1", 100);
    ASSERT_EQ(cache.size(), 1u);
    ASSERT_TRUE(cache.exists("2"));
}

// Test E12: Whoever picks the identifiers cannot make all of them collide with a known prefix
TEST_F(OrderCacheTest, E12_ExactMatch_CraftedIdentifiers) {
    cache.setVerbose(false);
    auto measure = [this](const std::string& prefix) {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 20000; i++)
            cache.addOrder(Order{prefix + std::to_string(10000000 + i), "SecId1", "Buy", 1, "User1", "CompanyA"});
        const auto time = std::chrono::steady_clock::now() - start;
        cache.cancelOrdersForUser("User1");
        return time;
    };
    measure("warm up ");
    const auto normal = measure("a normal prefix ");
    for (const unsigned long long constant : { 0xa0761d6478bd642full, 0xe7037ed1a0b428dbull }) {
        std::string prefix;
        for (int byte = 0; byte < 8; byte++)
            prefix += static_cast<char>(constant >> (8 * byte));
        ASSERT_LT(measure(prefix).count(), normal.count() * 30);
    }
}

// Test E13: Text read from an order does not depend on the order staying where it was
TEST_F(OrderCacheTest, E13_OrderTest_TextIsIndependent) {
    Order order{"1", "SecId1", "Buy", 100, "User1", "CompanyA"};
    const std::string& id = order.orderId();
    cache.addOrder(std::move(order));
    cache.cancelOrder(id);
    ASSERT_EQ(cache.size(), 0u);
}

// Test E14: The side is accepted in any case; an order with an unknown side is not added
TEST_F(OrderCacheTest, E14_ExactMatch_SideText) {
    int id = 0;
    for (const std::string side : { "Buy", "buy", "BUY", "bUy" })
        cache.addOrder(Order{std::to_string(id++), "SecId1", side, 10, "User1", "CompanyA"});
    for (const std::string side : { "Sell", "sell", "SELL", "sElL" })
        cache.addOrder(Order{std::to_string(id++), "SecId1", side, 10, "User2", "CompanyB"});
    ASSERT_EQ(cache.size(), 8u);
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 40u);
    ASSERT_EQ(cache.getOrder("1").side(), "Buy");
    ASSERT_EQ(cache.getOrder("5").side(), "Sell");

    for (const std::string side : { "", "S", "Sel", "Sells", "Buyy", " Buy", "Short", "Bu\x19" })
        cache.addOrder(Order{"unknown", "SecId1", side, 10, "User1", "CompanyA"});
    ASSERT_FALSE(cache.exists("unknown"));
    ASSERT_EQ(cache.size(), 8u);
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 40u);
}

// Test T1: Threads adding, cancelling, querying and listing at the same time
TEST_F(OrderCacheTest, T1_Threads_ConcurrentAddCancelQuery) {
    cache.setVerbose(false);
    const unsigned int threadCount = 6, perThread = 6000;
    std::vector<std::vector<oracle::TestOrder>> kept(threadCount);
    std::atomic<bool> stop{ false };
    std::atomic<int> wrong{ 0 };
    std::vector<std::thread> writers, readers;
    for (int k = 0; k < 10; k++)
        cache.addOrder(Order{"fixed" + std::to_string(k), "Sec1", k % 2 ? "Buy" : "Sell", 70, "fixed", "Company1"});

    for (unsigned int t = 0; t < threadCount; t++)
        writers.emplace_back([&, t] {
            std::mt19937 rnd(t);
            std::vector<oracle::TestOrder>& mine = kept[t];
            for (unsigned int i = 0; i < perThread; i++) {
                mine.push_back(oracle::randomOrder(rnd, std::to_string(t) + "-" + std::to_string(i)));
                cache.addOrder(mine.back().make());
                if (rnd() % 2) {
                    const size_t victim = rnd() % mine.size();
                    cache.cancelOrder(mine[victim].id);
                    mine.erase(mine.begin() + victim);
                }
                if (i % 500 == 0) {   // batch cancels, on orders of this thread only
                    const std::string own = "own" + std::to_string(t);
                    for (int k = 0; k < 20; k++)
                        cache.addOrder(Order{own + std::to_string(k), k % 2 ? own : "Sec0", "Buy", 100, own, "Company0"});
                    cache.cancelOrdersForSecIdWithMinimumQty(own, 100);
                    cache.cancelOrdersForUser(own);
                }
            }
        });
    for (int r = 0; r < 2; r++)
        readers.emplace_back([&, r] {
            while (!stop) {
                cache.getMatchingSizeForSecurity("Sec" + std::to_string(r));
                cache.exists("0-1");
                if (r == 0) {
                    cache.getAllOrders();
                    for (int k = 0; k < 200; k++) {
                        const Order order = cache.getOrder("fixed" + std::to_string(k % 10));
                        wrong += order.user() != "fixed" || order.qty() != 70 || order.filledQty() > 70 || order.company() != "Company1";
                    }
                }
                else {
                    cache.getAllOrderMatches();
                    for (const OrderFill& fill : cache.getOrderMatchesBySecurity("Sec1"))
                        wrong += fill.qty() == 0 || fill.buyOrderId() == fill.sellOrderId();
                }
            }
        });
    for (std::thread& w : writers)
        w.join();
    stop = true;
    for (std::thread& r : readers)
        r.join();

    ASSERT_EQ(wrong, 0);
    cache.cancelOrdersForUser("fixed");

    // the same orders added by a single thread must give the same totals
    OrderCache expected;
    expected.setVerbose(false);
    std::set<std::string> ids;
    for (const auto& orders : kept)
        for (const oracle::TestOrder& o : orders) {
            expected.addOrder(o.make());
            ids.insert(o.id);
        }
    std::set<std::string> found;
    for (const Order& o : cache.getAllOrders())
        found.insert(o.orderId());
    ASSERT_EQ(found, ids);
    ASSERT_EQ(cache.size(), ids.size());
    for (const std::string sec : { "Sec0", "Sec1", "Sec2" })
        ASSERT_EQ(cache.getMatchingSizeForSecurity(sec), expected.getMatchingSizeForSecurity(sec));
    for (int u = 0; u < 5; u++)
        cache.cancelOrdersForUser("User" + std::to_string(u));
    ASSERT_EQ(cache.size(), 0u);
}

// Test T2: Nobody sees a batch cancel half done
TEST_F(OrderCacheTest, T2_Threads_BatchCancelIsAtomic) {
    cache.setVerbose(false);
    const unsigned int count = 200;
    cache.addOrder(Order{"sell", "SecId1", "Sell", 1000000, "User2", "CompanyB"});
    for (int round = 0; round < 60; round++) {
        for (unsigned int i = 0; i < count; i++)
            cache.addOrder(Order{std::to_string(i), "SecId1", "Buy", 10, "User1", "CompanyA"});
        std::atomic<int> ready{ 0 }, partial{ 0 };
        std::atomic<bool> stop{ false };
        std::thread lister([&] {
            ready++;
            do {
                const size_t n = cache.getAllOrders().size();
                partial += n > 1 && n != count + 1;
            } while (!stop);
        });
        std::thread querier([&] {
            ready++;
            do {
                const unsigned int size = cache.getMatchingSizeForSecurity("SecId1");
                partial += size != 0 && size != count * 10;
            } while (!stop);
        });
        while (ready < 2)
            std::this_thread::yield();
        if (round % 2)
            cache.cancelOrdersForUser("User1");
        else {
            cache.cancelOrdersForSecIdWithMinimumQty("SecId1", 0);
            cache.addOrder(Order{"sell", "SecId1", "Sell", 1000000, "User2", "CompanyB"});
        }
        stop = true;
        lister.join();
        querier.join();
        ASSERT_EQ(partial, 0) << "round " << round;
        ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 0u);
    }
}


// Test T3: The pairs of a security are consistent while batch cancels run
TEST_F(OrderCacheTest, T3_Threads_PairsDuringBatchCancel) {
    cache.setVerbose(false);
    const unsigned int count = 2000;
    cache.addOrder(Order{"sell", "SecId1", "Sell", 1000000, "User2", "CompanyB"});
    std::atomic<int> partial{ 0 };
    for (int round = 0; round < 100; round++) {
        for (unsigned int i = 0; i < count; i++)
            cache.addOrder(Order{std::to_string(i), "SecId1", "Buy", 10, "User1", "CompanyA"});
        std::atomic<bool> stop{ false }, ready{ false };
        std::thread reader([&] {
            do {
                const size_t pairs = cache.getOrderMatchesBySecurity("SecId1").size();
                partial += pairs != 0 && pairs != count;
                ready = true;
            } while (!stop);
        });
        while (!ready)
            std::this_thread::yield();
        cache.cancelOrdersForUser("User1");
        stop = true;
        reader.join();
    }
    ASSERT_EQ(partial, 0);
}


// Test T4: Threads that use a new security and a new user at the same time get the same ones
TEST_F(OrderCacheTest, T4_Threads_ConcurrentFirstUse) {
    for (int round = 0; round < 300; round++) {
        OrderCache book;
        book.setVerbose(false);
        std::atomic<int> ready{ 0 };
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; t++)
            threads.emplace_back([&, t] {
                ready++;
                while (ready < 4)
                    ;
                book.addOrder(Order{std::to_string(t), "SecId1", t % 2 ? "Buy" : "Sell", 10, "User1", t % 2 ? "CompanyA" : "CompanyB"});
            });
        for (std::thread& t : threads)
            t.join();
        ASSERT_EQ(book.getMatchingSizeForSecurity("SecId1"), 20u);
        book.cancelOrdersForUser("User1");
        ASSERT_EQ(book.size(), 0u);
    }
}


// Test F1: Earlier orders are filled first, unless that reduces the matched size
TEST_F(OrderCacheTest, F1_Fills_EarliestFirst) {
    cache.addOrder(Order{"1", "SecId1", "Sell", 100, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 100, "User1", "CompanyB"});
    cache.addOrder(Order{"3", "SecId1", "Sell", 100, "User1", "CompanyA"});
    cache.addOrder(Order{"4", "SecId1", "Buy", 150, "User2", "CompanyC"});
    ASSERT_EQ(cache.getOrder("1").filledQty(), 100u);
    ASSERT_EQ(cache.getOrder("2").filledQty(), 50u);
    ASSERT_EQ(cache.getOrder("3").filledQty(), 0u);
    ASSERT_EQ(cache.getOrder("4").workingQty(), 0u);

    cache.cancelOrder("1");   // the next ones take its place
    ASSERT_EQ(cache.getOrder("2").filledQty(), 100u);
    ASSERT_EQ(cache.getOrder("3").filledQty(), 50u);

    // buys: C 150, A 50. A can only take B's 100 lots, so C must take A's 100
    cache.addOrder(Order{"5", "SecId1", "Buy", 50, "User2", "CompanyA"});
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId1"), 200u);
    const std::vector<Order> all = cache.getAllOrders();
    ASSERT_EQ(all.size(), 4u);
    for (const Order& order : all)
        ASSERT_TRUE(order.isFilled()) << order.str();
}

// Test F2: Matched pairs of a security do not include the other ones
TEST_F(OrderCacheTest, F2_Fills_BySecurity) {
    cache.addOrder(Order{"1", "SecId1", "Buy", 10, "User1", "CompanyA"});
    cache.addOrder(Order{"2", "SecId1", "Sell", 30, "User2", "CompanyB"});
    cache.addOrder(Order{"3", "SecId2", "Sell", 20, "User1", "CompanyA"});
    cache.addOrder(Order{"4", "SecId2", "Buy", 5, "User2", "CompanyB"});
    cache.addOrder(Order{"5", "SecId3", "Buy", 5, "User2", "CompanyB"});
    ASSERT_EQ(cache.getAllOrderMatches().size(), 2u);
    ASSERT_TRUE(cache.getOrderMatchesBySecurity("SecId3").empty());
    ASSERT_TRUE(cache.getOrderMatchesBySecurity("Unknown").empty());
    const std::vector<OrderFill> fills = cache.getOrderMatchesBySecurity("SecId2");
    ASSERT_EQ(fills.size(), 1u);
    ASSERT_EQ(fills[0].buyOrderId(), "4");
    ASSERT_EQ(fills[0].sellOrderId(), "3");
    ASSERT_EQ(fills[0].qty(), 5u);
}

// Test F3: On random books, pairs are valid trades that add up to the matched size and to the filled
// quantities, and each order gets what it adds to the best match of the earlier orders on its side
TEST_F(OrderCacheTest, F3_Fills_RandomAreValid) {
    for (unsigned int seed = 0; seed < 1500; seed++) {
        std::mt19937 rnd(seed);
        OrderCache book;
        book.setVerbose(false);
        std::vector<oracle::TestOrder> live;
        const unsigned int count = seed % 10 == 0 ? 40 : 1 + rnd() % 14;
        for (unsigned int i = 0; i < count; i++) {
            live.push_back(oracle::randomOrder(rnd, std::to_string(i), seed % 10 == 0 ? 30 : 4));
            live.back().sec = "Sec0";
            live.back().qty = rnd() % 12;
            if (seed % 3 == 0 && rnd() % 2)
                live.back().company = "Company0";   // a company large enough to limit the match
            book.addOrder(live.back().make());
        }
        if (count > 2) {   // orders are not stored in arrival order after a cancel
            const size_t victim = rnd() % live.size();
            book.cancelOrder(live[victim].id);
            live.erase(live.begin() + victim);
        }

        std::map<std::string, oracle::TestOrder> byId;
        for (const oracle::TestOrder& o : live)
            byId.emplace(o.id, o);
        std::map<std::string, unsigned long long> filled;
        std::set<std::pair<std::string, std::string>> pairs;
        unsigned long long total = 0;
        const std::vector<OrderFill> fills = book.getOrderMatchesBySecurity("Sec0");
        for (const OrderFill& fill : fills) {
            const oracle::TestOrder& buy = byId.at(fill.buyOrderId());
            const oracle::TestOrder& sell = byId.at(fill.sellOrderId());
            ASSERT_EQ(buy.side, "Buy");
            ASSERT_EQ(sell.side, "Sell");
            ASSERT_NE(buy.company, sell.company) << "seed " << seed;
            ASSERT_GT(fill.qty(), 0u);
            ASSERT_TRUE(pairs.insert({ buy.id, sell.id }).second) << "pair reported twice, seed " << seed;
            filled[buy.id] += fill.qty();
            filled[sell.id] += fill.qty();
            total += fill.qty();
        }
        ASSERT_EQ(total, oracle::maxFlow(live)) << "seed " << seed;
        ASSERT_LE(fills.size(), live.size() + 1);

        for (const std::string side : { "Buy", "Sell" }) {
            std::vector<oracle::TestOrder> earlier;
            for (const oracle::TestOrder& o : live)
                if (o.side != side)
                    earlier.push_back(o);
            unsigned long long before = 0;
            for (const oracle::TestOrder& o : live) {
                if (o.side != side)
                    continue;
                earlier.push_back(o);
                const unsigned long long after = oracle::maxFlow(earlier);
                for (int read = 0; read < 3; read++)   // the way it is found changes with the number of reads
                    ASSERT_EQ(book.getOrder(o.id).filledQty(), after - before) << "seed " << seed << ", order " << o.id;
                ASSERT_EQ(filled[o.id], after - before) << "seed " << seed << ", order " << o.id;
                before = after;
            }
        }
    }
}


#ifdef EXTENDED_TESTING

// Extended Test 1:  multithread std::cout (C++17 implementation)
TEST_F(OrderCacheTest, X1_ExtensionsTest_MultithreadCout) {
       
    //
	// multithread std::cout (C++17 implementation) (debug purposes)
    // 
    #ifdef _DEBUG
    //
    // use cases:
    //
    utils::osyncstream() << "TEST 1\n"; //no interence between threads  

    utils::osyncstream{} << "TEST 2\n"; //no interence between threads

    utils::osyncstream out; //no interence between threads until the object is disposed   
    out << "TEST " << 3 << "\n";
    out << "TEST " << 4 << "\n";

    ASSERT_EQ("TEST 3\nTEST 4\n", out.str());

    #else
    ASSERT_EQ(1, 1);
    #endif
}

// Extended Test 2:  extended members / multithread 
TEST_F(OrderCacheTest, X2_ExtensionsTest_OrderMembers) {

    // basic methods: fill/unfill orders
    auto order = Order{ "Ord1", "SecId1", "Buy", 10, "User1", "CompanyA" };
    ASSERT_EQ(order.workingQty(), 10);
    ASSERT_EQ(order.filledQty(), 0);
    ASSERT_EQ(order.isFilled(), false);

    order.fillLots(6);
    ASSERT_EQ(order.workingQty(), 4);
    ASSERT_EQ(order.filledQty(), 6);
    ASSERT_EQ(order.isFilled(), false);
    
    order.fillLots(4);
    ASSERT_EQ(order.workingQty(), 0);
    ASSERT_EQ(order.filledQty(), 10);
    ASSERT_EQ(order.isFilled(), true);

    order.unfillLots(6);
    ASSERT_EQ(order.workingQty(), 6);
    ASSERT_EQ(order.filledQty(), 4);
    ASSERT_EQ(order.isFilled(), false);

    order.resetFills();
    ASSERT_EQ(order.workingQty(), 10);
    ASSERT_EQ(order.filledQty(), 0);
    ASSERT_EQ(order.isFilled(), false);

    //
    // checks for the order lock
    //
    int counter = 10;
    std::vector<std::thread> threads;
    for (int i = 0; i < 10; i++) {
        threads.push_back(std::thread([&counter]([[maybe_unused]] int threadId, Order* order) {
			while (!order->lock())
                std::this_thread::yield();
            
            counter--;
            order->fillLots(1);

            #ifdef _DEBUG
            utils::osyncstream() << "thread: " << threadId << ", working orders: " << order->workingQty() << ", sequential: " << counter << "\n";
            #endif
            
            EXPECT_EQ(order->workingQty(), (unsigned int)counter) << "order locks failed";

            order->unlock();
        }, i, &order));
    }

    // waits for all threads to finish
    std::for_each(threads.begin(), threads.end(), [](std::thread& t){
        if (t.joinable())
            t.join();
    });

    #ifdef _DEBUG
    utils::osyncstream() << "working orders [final]: " << order.workingQty() << "\n";
    #endif
    ASSERT_EQ(order.isFilled(), true);
}

// Extended Test 3:  indexed access
TEST_F(OrderCacheTest, X3_ExtensionsTest_IndexedAccess) {
    unsigned int size = 100;

    cache.setVerbose(false);    
    for (unsigned int i = 0; i < size; i++) {
        auto order = Order{ std::to_string(i), "SecId1", "Buy", i, "User1", "CompanyA" };
        cache.addOrder(order);
    }
    cache.setVerbose(true);

    auto start = debug::TestUtils::tic();

    Order order = cache["59"];
	
    debug::TestUtils::toc(start, "random access time: ");
    
    ASSERT_EQ(order.qty(), 59);
    ASSERT_EQ(order.user(), "User1");
}

// Extended Test 4:  user with orders on many securities, with thousands of other orders around
TEST_F(OrderCacheTest, X4_ExtensionsTest_CancelManyOrders) {
    cache.setVerbose(false);
    const unsigned int count = 20000;
    for (unsigned int i = 0; i < count; i++)
        cache.addOrder(Order{ std::to_string(i), "SecId" + std::to_string(i % 500), i % 3 ? "Buy" : "Sell", 1 + i % 50,
            "User" + std::to_string(i % 4), "Company" + std::to_string(i % 77) });
    cache.cancelOrdersForUser("User1");
    ASSERT_EQ(cache.size(), count - count / 4);
    for (const Order& order : cache.getAllOrders())
        ASSERT_NE(order.user(), "User1");
    for (unsigned int i = 0; i < 500; i++)
        cache.cancelOrdersForSecIdWithMinimumQty("SecId" + std::to_string(i), 26);
    for (const Order& order : cache.getAllOrders())
        ASSERT_LT(order.qty(), 26u);
    for (unsigned int i = 0; i < count; i++)
        cache.cancelOrder(std::to_string(i));
    ASSERT_EQ(cache.size(), 0u);
    ASSERT_EQ(cache.getMatchingSizeForSecurity("SecId7"), 0u);
}

// Extended Test 11: matched pairs
TEST_F(OrderCacheTest, X11_ExtendedTest_GetAllOrderMatches) {

    cache.addOrder(Order{ "1", "SecId1", "Buy", 10000, "User1", "CompanyA" });
    cache.addOrder(Order{ "2", "SecId1", "Sell", 2000, "User2", "CompanyB" });
    cache.addOrder(Order{ "3", "SecId1", "Sell", 1500, "User3", "CompanyC" });
    cache.addOrder(Order{ "4", "SecId1", "Sell", 2500, "User4", "CompanyD" });
    cache.addOrder(Order{ "5", "SecId1", "Sell", 4000, "User5", "CompanyE" });
    
    auto orders = cache.getAllOrderMatches();    
    ASSERT_EQ(orders.size(), 4);
}

#endif // EXTENDED_TESTING



int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

