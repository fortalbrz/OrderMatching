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
#pragma once

/*----------------------------------------------------------------
    Uncomment this if required (see file header for reference)
 ----------------------------------------------------------------*/
// #define EXTENDED_TESTING
// #define SHOW_EXECUTION_TIMES
// #define THROW_EXCEPTIONS
// #define _DEBUG
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <atomic>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>


/*----------------------------------------------------------------
	MULTITHREADING RESOURCES AND UTILITIES
 ----------------------------------------------------------------*/

namespace utils {

    /// <summary>
    /// Thread-safe console stream (C++17 stand-in for C++20's std::osyncstream): text is
    /// buffered and written in one piece on flush() or when the object is destroyed.
    /// </summary>
    /// <seealso cref="std::ostringstream" />
    class osyncstream : public std::ostringstream
    {
    public:

        osyncstream() = default;

        ~osyncstream() override {
            flush();
        }

        /// <summary>
        /// Writes the buffered text to the console and empties the buffer (thread-safe).
        /// </summary>
        void flush() {
            const std::string text = str();
            if (!text.empty()) {
                static std::mutex consoleMutex;
                std::lock_guard<std::mutex> guard(consoleMutex);
                std::cout << text << std::flush;
            }
            clean();
        }

        /// <summary>
        /// Discards the buffered text.
        /// </summary>
        void clean() {
            str(std::string());
            clear();
        }
    };


    /// <summary>
    /// Non-blocking reader/writer lock for a single object, without heap allocation.
    /// The lock belongs to one object: copies always start unlocked.
    /// </summary>
    class ObjectLock
    {
    public:

        ObjectLock() noexcept = default;
        ObjectLock(const ObjectLock&) noexcept { }
        ObjectLock& operator=(const ObjectLock&) noexcept { return *this; }

        bool tryLock() noexcept {
            int expected = 0;
            return m_state.compare_exchange_strong(expected, EXCLUSIVE, std::memory_order_acquire, std::memory_order_relaxed);
        }

        bool tryLockShared() noexcept {
            int readers = m_state.load(std::memory_order_relaxed);
            while (readers >= 0)
                if (m_state.compare_exchange_weak(readers, readers + 1, std::memory_order_acquire, std::memory_order_relaxed))
                    return true;
            return false;
        }

        bool unlock() noexcept {
            int expected = EXCLUSIVE;
            return m_state.compare_exchange_strong(expected, 0, std::memory_order_release, std::memory_order_relaxed);
        }

        bool unlockShared() noexcept {
            int readers = m_state.load(std::memory_order_relaxed);
            while (readers > 0)
                if (m_state.compare_exchange_weak(readers, readers - 1, std::memory_order_release, std::memory_order_relaxed))
                    return true;
            return false;
        }

        bool locked() const noexcept { return m_state.load(std::memory_order_acquire) != 0; }

    private:
        static constexpr int EXCLUSIVE = -1;
        std::atomic<int> m_state{ 0 };   // -1: exclusive, 0: free, n > 0: n readers
    };
}


/*----------------------------------------------------------------
    PROBLEM INTERFACE
 ----------------------------------------------------------------*/


/// <summary>
/// Order Transfer Object
/// </summary>
class Order
{

 public:

  /// <summary>
  /// Initializes a new instance of the <see cref="Order"/> class.
  /// </summary>
  /// <param name="ordId">The order identifier.</param>
  /// <param name="secId">The security identifier.</param>
  /// <param name="side">The side: "Sell", anything else is a buy.</param>
  /// <param name="qty">The quantity of lots.</param>
  /// <param name="user">The user.</param>
  /// <param name="company">The company.</param>
  Order(
      std::string ordId,
      std::string secId,
      std::string side,
      const unsigned int qty,
      std::string user,
      std::string company)
      : m_orderId(std::move(ordId)),
        m_securityId(std::move(secId)),
        m_side(std::move(side)),
        m_user(std::move(user)),
        m_company(std::move(company)),
        m_qty(qty),
        m_workingQty(qty) { }

  // Text getters return a reference on a named order (no copy) and a value on a
  // temporary one, so "cache.getOrder(id).user()" never dangles.

  /// <summary>Gets the order unique identifier.</summary>
  const std::string& orderId() const & { return m_orderId; }
  std::string orderId() && { return std::move(m_orderId); }

  /// <summary>Gets the security unique identifier.</summary>
  const std::string& securityId() const & { return m_securityId; }
  std::string securityId() && { return std::move(m_securityId); }

  /// <summary>Gets order side ("Buy"/"Sell").</summary>
  const std::string& side() const & { return m_side; }
  std::string side() && { return std::move(m_side); }

  /// <summary>Gets the user identifier.</summary>
  const std::string& user() const & { return m_user; }
  std::string user() && { return std::move(m_user); }

  /// <summary>Gets the company identifier.</summary>
  const std::string& company() const & { return m_company; }
  std::string company() && { return std::move(m_company); }

  /// <summary>Gets the order quantity of lots.</summary>
  unsigned int qty() const { return m_qty; }

  //----------------------------------------------------------------

  /// <summary>Gets the number of working (not filled) lots.</summary>
  unsigned int workingQty() const { return m_workingQty; }

  /// <summary>Gets the number of filled lots.</summary>
  unsigned int filledQty() const { return m_qty - m_workingQty; }

  /// <summary>
  /// Fills the specified quantity of lots (at most the working quantity).
  /// </summary>
  void fillLots(const unsigned int& qty) {
      m_workingQty = m_workingQty > qty ? m_workingQty - qty : 0;
  }

  /// <summary>
  /// Returns the specified quantity of lots to working (at most the filled quantity).
  /// </summary>
  void unfillLots(const unsigned int& qty) {
      m_workingQty = filledQty() > qty ? m_workingQty + qty : m_qty;
  }

  /// <summary>Returns true if the order has no working lots, otherwise false.</summary>
  bool isFilled() const { return m_workingQty == 0; }

  /// <summary>Resets the order fills.</summary>
  void resetFills() { m_workingQty = m_qty; }

  // ** convenience accessor **
  unsigned int operator+=(unsigned int qty) { unfillLots(qty); return m_workingQty; }

  // ** convenience accessor **
  unsigned int operator-=(unsigned int qty) { fillLots(qty); return m_workingQty; }

  /// <summary>
  /// Tries to lock this order instance, without waiting. Copies of an order have their own lock.
  /// </summary>
  /// <param name="shared">true for shared read access, false for exclusive access.</param>
  /// <returns>true if the lock was taken</returns>
  bool lock(const bool shared = false) { return shared ? m_lock.tryLockShared() : m_lock.tryLock(); }

  /// <summary>
  /// Unlocks this order instance.
  /// </summary>
  /// <param name="shared">the same value used on lock().</param>
  /// <returns>false if the order was not locked in that mode</returns>
  bool unlock(const bool shared = false) { return shared ? m_lock.unlockShared() : m_lock.unlock(); }

  bool locked() const { return m_lock.locked(); }

  /// <summary>
  /// Returns order as string.
  /// </summary>
  std::string str() const {
      std::ostringstream os;
      os << "order{id: " << m_orderId << ", security: " << m_securityId << ", side: " << m_side
          << ", qty: " << qty() << ", working: " << workingQty() << ", filled: " << filledQty()
          << ", user: " << m_user << ", company: " << m_company << "}";
      return os.str();
  }

  // ** convenience operator (cast to string) **
  operator std::string() const { return str(); }

  /// <summary>
  /// Formatted data operator (printing)
  /// </summary>
  friend std::ostream& operator<<(std::ostream& os, const Order& order) { return os << order.str(); }

 private:
  std::string m_orderId;     // unique order id
  std::string m_securityId;  // security identifier
  std::string m_side;        // side of the order, eg Buy or Sell
  std::string m_user;        // user name who owns this order
  std::string m_company;     // company for user
  unsigned int m_qty;        // qty for this order
  unsigned int m_workingQty; // qty not filled yet
  utils::ObjectLock m_lock;
};


/// <summary>
/// Order Cache interface
/// </summary>
class OrderCacheInterface
{

 public:

     virtual ~OrderCacheInterface() = default;

     /// <summary>
     /// Adds the order.
     /// </summary>
     /// <param name="order">The order.</param>
     virtual void addOrder(Order order) = 0;

     /// <summary>
     /// Removes the order with this unique order id
     /// </summary>
     /// <param name="orderId">The order identifier.</param>
     virtual void cancelOrder(const std::string& orderId) = 0;

     /// <summary>
     /// Removes all orders for this user
     /// </summary>
     /// <param name="user">The user.</param>
     virtual void cancelOrdersForUser(const std::string& user) = 0;

     /// <summary>
     /// Removes all orders in the cache for this security with qty >= minQty
     /// </summary>
     /// <param name="securityId">The security identifier.</param>
     /// <param name="minQty">The minimum qty.</param>
     virtual void cancelOrdersForSecIdWithMinimumQty(const std::string& securityId, unsigned int minQty) = 0;

     /// <summary>
     /// Returns the total qty that can match for the security id
     /// </summary>
     /// <param name="securityId">The security identifier.</param>
     virtual unsigned int getMatchingSizeForSecurity(const std::string& securityId) = 0;

     /// <summary>
     /// Returns all orders in cache in a vector
     /// </summary>
     virtual std::vector<Order> getAllOrders() const = 0;

};


/// <summary>
/// Order fill information: a quantity of lots traded between a buy and a sell order.
///
/// Remark: returned by OrderCache::getAllOrderMatches()/getOrderMatchesBySecurity()
/// </summary>
class OrderFill {

 public:
    OrderFill(std::string buyOrderId, std::string sellOrderId, const unsigned int qty) :
        m_buyOrderId(std::move(buyOrderId)),
        m_sellOrderId(std::move(sellOrderId)),
        m_qty(qty) { }

    /// <summary>The buy order identifier</summary>
    const std::string& buyOrderId() const & { return m_buyOrderId; }
    std::string buyOrderId() && { return std::move(m_buyOrderId); }

    /// <summary>The sell order identifier</summary>
    const std::string& sellOrderId() const & { return m_sellOrderId; }
    std::string sellOrderId() && { return std::move(m_sellOrderId); }

    /// <summary>The filled quantity of lots</summary>
    unsigned int qty() const { return m_qty; }

    /// <summary>
    /// Returns order fill as string.
    /// </summary>
    std::string str() const {
        std::ostringstream os;
        os << "order fill {buy: " << m_buyOrderId << ", sell: " << m_sellOrderId << ", qty: " << qty() << "}";
        return os.str();
    }

    // ** convenience operator (cast to string) **
    operator std::string() const { return str(); }

    /// <summary>
    /// Formatted data operator (printing)
    /// </summary>
    friend std::ostream& operator<<(std::ostream& os, const OrderFill& fill) { return os << fill.str(); }

 private:
    std::string m_buyOrderId;
    std::string m_sellOrderId;
    unsigned int m_qty;
};


/// <summary>
/// Order Cache. All methods are thread-safe.
///
/// Orders are matched for the largest possible quantity per security, given that a company does not
/// trade with itself. The matched size always reflects the orders that are in the cache.
///
/// Below, n is the number of orders in the cache and k the number of orders of a security.
/// </summary>
/// <seealso cref="OrderCacheInterface" />
class OrderCache : public OrderCacheInterface
{

  public:
    OrderCache();
    ~OrderCache() override;
    OrderCache(const OrderCache&) = delete;
    OrderCache& operator=(const OrderCache&) = delete;

    /// <summary>
    /// Adds the order into current order cache. A duplicated order id is ignored.
    /// Remark: O(log c), c = companies trading the security
    /// </summary>
    /// <param name="order">The order.</param>
    void addOrder(Order order) override;

    /// <summary>
    /// Cancels the order by specified Id.
    /// Remark: O(log c), c = companies trading the security
    /// </summary>
    /// <param name="orderId">The order identifier.</param>
    void cancelOrder(const std::string& orderId) override;

    /// <summary>
    /// Cancels the orders for the specified user, in a single step for other threads.
    /// Remark: proportional to the number of orders of the user
    /// </summary>
    /// <param name="user">The user.</param>
    void cancelOrdersForUser(const std::string& user) override;

    /// <summary>
    /// Cancels the orders for sec identifier with minimum quantity of lots, in a single step for other threads.
    /// Remark: O(k)
    /// </summary>
    /// <param name="securityId">The security identifier.</param>
    /// <param name="minQty">The minimum size to cancel the order.</param>
    void cancelOrdersForSecIdWithMinimumQty(const std::string& securityId, unsigned int minQty) override;

    /// <summary>
    /// Gets the matching size for security: UINT_MAX if it is that large or larger.
    /// Remark: O(1), takes no locks
    /// </summary>
    /// <param name="securityId">The security identifier.</param>
    unsigned int getMatchingSizeForSecurity(const std::string& securityId) override;

    /// <summary>
    /// Gets a copy of all orders in current cache instance, newest first.
    /// Remark: O(n log n)
    /// </summary>
    std::vector<Order> getAllOrders() const override;

    //----------------------------------------------------------------

    /// <summary>
    /// Checks the order existence by the specified order identifier.
    /// </summary>
    /// <param name="orderId">The order identifier.</param>
    bool exists(const std::string& orderId) const;

    /// <summary>
    /// Gets the number of orders in current cache instance. While other threads add and cancel
    /// orders the value is approximate.
    /// </summary>
    size_t size() const;

    /// <summary>
    /// Gets a copy of the order with the specified order id. Throws std::out_of_range if there is none.
    /// Remark: O(1), or O(k log k) if the orders of its security changed since fills were last requested
    /// </summary>
    /// <param name="orderId">The order identifier.</param>
    Order getOrder(const std::string& orderId) const;

    /// <summary>
    /// ** Convenience accessor ** for getOrder()
    /// </summary>
    /// <param name="orderId">The order identifier.</param>
    Order operator[] (const std::string& orderId) const;

    /// <summary>
    /// Gets the matched pairs of orders of all securities. Earlier orders are filled first, as long as
    /// that does not reduce the matched size.
    /// </summary>
    std::vector<OrderFill> getAllOrderMatches() const;

    /// <summary>
    /// Gets the matched pairs of orders of a security.
    /// </summary>
    /// <param name="securityId">The security identifier.</param>
    std::vector<OrderFill> getOrderMatchesBySecurity(const std::string& securityId) const;

    /// <summary>
    /// Kept for source compatibility: the value has no effect, no operation starts threads.
    /// </summary>
    bool multiThread() const { return _multiThread; }
    void setMultiThread(const bool& value) { _multiThread = value; }

    /// <summary>
    /// Enables console messages on debug builds (_DEBUG).
    /// </summary>
    bool verbose() const { return _verbose; }
    void setVerbose(const bool& value) { _verbose = value; }

private:
    struct Impl;
    const std::unique_ptr<Impl> _impl;
    std::atomic<bool> _multiThread{ true };
    std::atomic<bool> _verbose{ true };
};


namespace debug {

    /// <summary>
    /// timer_start alias ("TestUtils::tic()"/"TestUtils::toc()")
    /// </summary>
    typedef std::chrono::steady_clock::time_point timer_start;

    /// <summary>
    /// Performance debug utilities
    /// </summary>
    class TestUtils {
    public:

        /// <summary>
        /// Start time
        /// </summary>
        static timer_start tic() {
            return std::chrono::steady_clock::now();
        }

        /// <summary>
        /// Evaluates elapsed time (microseconds) from start time. With a message, also writes it to the
        /// console if _DEBUG or SHOW_EXECUTION_TIMES is defined.
        /// </summary>
        /// <param name="start">The start time.</param>
        /// <param name="msg">The optional console message.</param>
        static long long toc(const timer_start& start, const std::string& msg = "") {
            const long long elapsedTime =
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
            #if defined(_DEBUG) || defined(SHOW_EXECUTION_TIMES)
            if (!msg.empty())
                utils::osyncstream() << msg << " [" << elapsedTime << "us]\n";
            #else
            (void)msg;
            #endif
            return elapsedTime;
        }
    };

    /// <summary>
    /// Writes the time until the end of the scope to the console (see TestUtils::toc()).
    /// </summary>
    class ScopedTimer {
    public:
        explicit ScopedTimer(const char* msg) : m_msg(msg), m_start(TestUtils::tic()) { }
        ~ScopedTimer() { TestUtils::toc(m_start, m_msg); }
        ScopedTimer(const ScopedTimer&) = delete;
        ScopedTimer& operator=(const ScopedTimer&) = delete;
    private:
        const char* m_msg;
        const timer_start m_start;
    };
}
