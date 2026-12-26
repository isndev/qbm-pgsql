/**
 * @file system/connection/connect-alloc-failure.cpp
 * @brief Whoever waits for a connection is answered, whatever allocation is refused on its way (Huly QB-1284).
 *
 * A connection is made by coroutines nobody awaits: what one of them let out was logged and lost, and with it the answer
 * of `connect()`, the state of the connection and its reconnection. Each allocation the client makes is refused in turn,
 * one per connection: from the call of `connect()`, of `connect_with_retry()`, of an adoption, and from the loss of a
 * ready session whose policy is armed. Three things hold every time:
 * - the call is answered: `true` with the connection ready, `false` with it down and `on_down` told once, or the refusal
 *   itself, thrown to the caller, with the connection as it was before the call;
 * - a lost session ends ready again or down, told once either way;
 * - the next `connect()` goes through.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <gtest/gtest.h>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_fake_backend.h"
#include "qb_test_global_allocation.h" // qb's tests/shared: the twenty global allocation forms, replaced

namespace connect_alloc_failure_test {

using namespace std::chrono_literals;
using namespace qb::pg::test::fake;
using Octets = std::vector<std::uint8_t>;

thread_local std::size_t refuse_nth = 0; ///< the allocation of this thread refused, counted from 1; 0: none

/// Refuses the allocation number @p nth of this thread until it ends.
class Refusal {
    std::size_t _nth;

public:
    explicit Refusal(std::size_t nth) noexcept
        : _nth(nth) {
        refuse_nth = nth;
    }
    Refusal(Refusal const &)            = delete;
    Refusal &operator=(Refusal const &) = delete;
    ~Refusal() {
        refuse_nth = 0;
    }
    /// Whether that allocation was asked for.
    [[nodiscard]] bool
    met() const noexcept {
        return _nth != 0 && refuse_nth == 0;
    }
};

/// A server that lets everyone in and serves one session after the other, on a thread of its own. Each statement is
/// answered `LISTEN`, and followed by a NOTIFY.
class Backend {
    qb::io::tcp::listener _listener;
    std::atomic<bool>     _stop{false};
    std::atomic<bool>     _drop{false};
    std::thread           _thread;

    void
    serve(qb::io::tcp::socket &client) {
        Octets body;
        if (!read_startup(client, body))
            return;
        Octets     out;
        const auto append = [&out](Octets const &more) {
            out.insert(out.end(), more.begin(), more.end());
        };
        // A message's octets from a literal, its last one the text's terminator.
        const auto text = []<std::size_t N>(char const(&said)[N]) {
            return Octets(said, said + N);
        };
        Octets authenticated, key;
        put_i32(authenticated, 0);
        put_i32(key, 1);
        put_i32(key, 2);
        append(backend_msg('R', authenticated));
        append(backend_msg('K', key));
        append(backend_msg('Z', {'I'}));
        if (!send_all(client, out))
            return;
        while (!_stop && !_drop.exchange(false)) {
            const int ready = qb::io::socket::handle_read_ready(client.native_handle(), 1ms);
            if (ready == 0)
                continue;
            if (ready < 0 || !read_typed(client, 'Q', body))
                return;
            const Octets tag = text("LISTEN");
            const Octets notify =
                text("\0\0\0\1news\0a payload no string holds in place, whatever the library"); // from the backend of process 1
            out.clear();
            append(backend_msg('C', tag));
            append(backend_msg('A', notify));
            append(backend_msg('Z', {'I'}));
            if (!send_all(client, out))
                return;
        }
    }

public:
    Backend() {
        if (_listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done)
            _thread = std::thread([this] {
                while (!_stop) {
                    qb::io::tcp::socket client;
                    if (qb::io::socket::handle_read_ready(_listener.native_handle(), 5ms) > 0
                        && _listener.accept(client) == qb::io::SocketStatus::Done) {
                        serve(client);
                        client.disconnect();
                    }
                }
            });
    }
    ~Backend() {
        _stop = true;
        if (_thread.joinable())
            _thread.join();
        _listener.disconnect();
    }
    Backend(Backend const &)            = delete;
    Backend &operator=(Backend const &) = delete;

    [[nodiscard]] unsigned short
    port() const {
        return _listener.local_endpoint().port();
    }
    [[nodiscard]] std::string
    dsn() const {
        return "tcp://test:test@127.0.0.1:" + std::to_string(port()) + "[test]";
    }
    /// Ends the session being served.
    void
    drop() noexcept {
        _drop = true;
    }
};

[[nodiscard]] bool
pass_until(std::function<bool()> const &done) {
    // Half of an attempt's deadline: a connection that only its deadline ends is one that stopped.
    for (const auto end = std::chrono::steady_clock::now() + 5s; !done();) {
        if (std::chrono::steady_clock::now() >= end)
            return false;
        qb::io::async::run_for(1ms);
    }
    return true;
}

/// What the connection told its user.
struct Told {
    int connected = 0, disconnected = 0, down = 0;
};

template <typename Db>
void
tell(Db &db, Told &told) {
    db.on_connected([&told] { ++told.connected; });
    db.on_disconnected([&told](qb::io::down_reason) { ++told.disconnected; });
    db.on_down([&told](qb::io::down_reason) { ++told.down; });
}

[[nodiscard]] qb::pg::RetryPolicy
three_attempts() {
    return qb::pg::RetryPolicy{}.with_max_attempts(3).with_initial_delay(1ms).with_jitter(false);
}

/// The connection is one that works: ready, or made ready by the next connect(). The server serves one session after the
/// other and waits five seconds for a StartupMessage: a link left open by what was refused holds that connect() up.
template <typename Db>
void
expect_usable(Db &db, Backend &backend, std::size_t nth) {
    const auto began = std::chrono::steady_clock::now();
    if (db.state() != qb::io::connection_state::ready) {
        const bool again = static_cast<bool>(qb::io::async::run_sync(db.connect(backend.dsn())));
        EXPECT_TRUE(again) << "allocation " << nth << " refused: the next connect() did not go through: " << db.error().what();
    }
    const bool served = static_cast<bool>(qb::io::async::run_sync(db.listen("news")));
    EXPECT_TRUE(served) << "allocation " << nth << " refused: the connection serves nothing: " << db.error().what();
    EXPECT_LT(std::chrono::steady_clock::now() - began, 3s) << "allocation " << nth << " refused: an earlier link was left open";
}

using Call = std::function<qb::io::async::task<bool>(qb::pg::tcp::database &, Backend &, qb::io::tcp::socket &)>;

/// Each allocation from the call on refused in turn. Returns how many were met.
std::size_t
sweep(Backend &backend, bool adopts, Call const &call) {
    std::size_t nth = 1;
    for (;; ++nth) {
        if (nth == 3000) {
            ADD_FAILURE() << "the connection never ends asking for memory";
            return nth;
        }
        qb::pg::tcp::database db;
        Told                  told;
        tell(db, told);
        qb::io::tcp::socket given;
        if (adopts && given.connect_v4("127.0.0.1", backend.port()) != 0) {
            ADD_FAILURE() << "the premise: no transport to give";
            return nth;
        }
        enum class answer { none, yes, no, thrown } answered = answer::none;
        qb::io::async::coro_scheduler().spawn([](auto &out, auto &make, auto &on, auto &to, auto &sock) -> qb::io::async::task<void> {
            try {
                auto wait = make(on, to, sock);
                out       = co_await std::move(wait) ? answer::yes : answer::no;
            } catch (std::bad_alloc const &) {
                out = answer::thrown;
            }
        }(answered, call, db, backend, given));
        bool met = false;
        {
            const Refusal refusal(nth);
            EXPECT_TRUE(pass_until([&] { return answered != answer::none; })) << "allocation " << nth << " refused: no answer";
            met = refusal.met();
        }
        const auto state = db.state();
        switch (answered) {
            case answer::yes:
                EXPECT_EQ(state, qb::io::connection_state::ready) << "allocation " << nth << " refused";
                EXPECT_EQ(told.connected, 1) << "allocation " << nth << " refused";
                break;
            case answer::no:
                EXPECT_EQ(state, qb::io::connection_state::down) << "allocation " << nth << " refused: " << db.error().what();
                EXPECT_EQ(told.down, 1) << "allocation " << nth << " refused: " << db.error().what();
                EXPECT_NE(db.down_reason(), qb::io::down_reason::handshake_refused) << "allocation " << nth << " refused";
                break;
            case answer::thrown:
                EXPECT_EQ(state, qb::io::connection_state::idle) << "allocation " << nth << " refused";
                EXPECT_EQ(told.down, 0) << "allocation " << nth << " refused";
                break;
            case answer::none:
                break;
        }
        given.disconnect(); // the caller's still, when the call threw: the server serves one session at a time
        expect_usable(db, backend, nth);
        db.disconnect();
        if (!met) {
            EXPECT_EQ(answered, answer::yes) << "nothing was refused";
            return nth - 1;
        }
        if (testing::Test::HasFailure())
            return nth;
    }
}

/// A ready session listening, lost with a policy armed; each allocation from the loss on refused in turn.
template <typename Db>
std::size_t
lose_sessions(Backend &backend, std::function<void(Db &, bool, std::size_t)> const &after) {
    std::size_t nth = 1;
    for (;; ++nth) {
        if (nth == 3000) {
            ADD_FAILURE() << "the connection never ends asking for memory";
            return nth;
        }
        Db   db;
        Told told;
        tell(db, told);
        db.enable_auto_reconnect(three_attempts());
        if (!qb::io::async::run_sync(db.connect(backend.dsn())) || !qb::io::async::run_sync(db.listen("news"))) {
            ADD_FAILURE() << "the premise: no session to lose: " << db.error().what();
            return nth;
        }
        bool met = false;
        {
            const Refusal refusal(nth);
            backend.drop();
            EXPECT_TRUE(pass_until([&] { return told.disconnected == 1 && (told.connected == 2 || told.down == 1); }))
                << "allocation " << nth << " refused: the lost session was never settled, state " << static_cast<int>(db.state());
            met = refusal.met();
        }
        EXPECT_EQ(db.state(), told.down == 1 ? qb::io::connection_state::down : qb::io::connection_state::ready)
            << "allocation " << nth << " refused";
        EXPECT_NE(db.down_reason(), qb::io::down_reason::handshake_refused) << "allocation " << nth << " refused";
        const bool ready = db.state() == qb::io::connection_state::ready;
        expect_usable(db, backend, nth);
        if (after)
            after(db, ready, nth);
        db.disable_auto_reconnect();
        db.disconnect();
        if (!met) {
            EXPECT_TRUE(ready) << "nothing was refused";
            return nth - 1;
        }
        if (testing::Test::HasFailure())
            return nth;
    }
}

} // namespace connect_alloc_failure_test

bool
qb::test::global_allocation::admit(std::size_t size) noexcept {
    using connect_alloc_failure_test::refuse_nth;
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    // What MSVC's debug library makes for itself in the constructors it declares noexcept: refused, the program ends there.
    if (size <= sizeof(std::_Container_proxy))
        return true;
#endif
    static_cast<void>(size);
    return refuse_nth == 0 || --refuse_nth != 0;
}

using namespace connect_alloc_failure_test;

class PgsqlConnectAllocFailure : public testing::Test {
protected:
    void
    SetUp() override {
        if (!qb::test::global_allocation::replaced)
            GTEST_SKIP() << "the sanitizer's runtime owns the global allocation functions: none can be refused";
    }
};

TEST_F(PgsqlConnectAllocFailure, AConnectionIsAnswered) {
    Backend    backend;
    const auto met = sweep(backend, false, [](auto &db, auto &to, auto &) -> qb::io::async::task<bool> {
        co_return static_cast<bool>(co_await db.connect(to.dsn()));
    });
    EXPECT_GT(met, 10u) << "the premise: the connection asks for memory";
}

TEST_F(PgsqlConnectAllocFailure, ARunOfAttemptsIsAnswered) {
    Backend    backend;
    const auto met = sweep(backend, false, [](auto &db, auto &to, auto &) -> qb::io::async::task<bool> {
        co_return co_await db.connect_with_retry(to.dsn(), three_attempts());
    });
    EXPECT_GT(met, 10u) << "the premise: the run asks for memory";
}

TEST_F(PgsqlConnectAllocFailure, AnAdoptionIsAnswered) {
    Backend    backend;
    const auto met = sweep(backend, true, [](auto &db, auto &to, auto &given) -> qb::io::async::task<bool> {
        co_return static_cast<bool>(co_await db.connect(to.dsn(), std::move(given)));
    });
    EXPECT_GT(met, 10u) << "the premise: the adoption asks for memory";
}

TEST_F(PgsqlConnectAllocFailure, ALostSessionComesBackOrEnds) {
    Backend    backend;
    const auto met = lose_sessions<qb::pg::tcp::database>(backend, {});
    EXPECT_GT(met, 10u) << "the premise: the reconnection asks for memory";
}

/// The stream of a consumer whose session came back says where its hole is, before the notifications of the new session:
/// a marker or a NOTIFY there was no memory to queue is a hole the stream still tells.
TEST_F(PgsqlConnectAllocFailure, ALostSessionsStreamTellsItsHole) {
    using Consumer = qb::pg::tcp::notify_co_consumer;
    Backend    backend;
    const auto met = lose_sessions<Consumer>(backend, [](Consumer &db, bool ready, std::size_t nth) {
        if (!ready)
            return; // the stream ended, and another began
        // The first session's NOTIFY, the hole, the replay's NOTIFY, the one of expect_usable().
        std::uint64_t told = 0, holes = 0;
        while (told < 3) {
            auto next = qb::io::async::run_sync(db.receive());
            ASSERT_TRUE(next) << "allocation " << nth << " refused: the stream ended after " << told;
            if (next->kind == qb::pg::notification_kind::gap) {
                holes += next->gap.reason == qb::io::gap_reason::reconnect;
                told += next->gap.lost;
            } else {
                ++told;
                EXPECT_TRUE(told == 1 || holes == 1) << "allocation " << nth << " refused: a NOTIFY of the new session before the hole";
            }
        }
        EXPECT_EQ(holes, 1u) << "allocation " << nth << " refused";
        EXPECT_EQ(told, 3u) << "allocation " << nth << " refused";
    });
    EXPECT_GT(met, 10u) << "the premise: the reconnection asks for memory";
}

/// A string there is no memory to read is not a string that was refused.
TEST_F(PgsqlConnectAllocFailure, AStringThereIsNoMemoryForIsNotRefused) {
    const std::string dsn = "tcp://a_user_of_twenty_octets:a_password_of_twenty_octets@127.0.0.1:5432[a_database_of_twenty_octets]"
                            "?channel_binding=disable&require_auth=scram-sha-256,md5&ssl_verify=none";
    std::size_t       met = 0;
    for (std::size_t nth = 1;; ++nth) {
        ASSERT_LT(nth, 1000u);
        const Refusal refusal(nth);
        try {
            const auto options = qb::pg::connection_options::parse(dsn);
            const bool was_met = refusal.met();
            refuse_nth         = 0;
            EXPECT_EQ(options.user, "a_user_of_twenty_octets") << "allocation " << nth << " refused";
            EXPECT_EQ(options.password, "a_password_of_twenty_octets") << "allocation " << nth << " refused";
            EXPECT_EQ(options.database, "a_database_of_twenty_octets") << "allocation " << nth << " refused";
            if (!was_met)
                break;
        } catch (std::bad_alloc const &) {
            ++met;
        } catch (std::exception const &other) {
            refuse_nth = 0;
            ADD_FAILURE() << "allocation " << nth << " refused read as: " << other.what();
        }
    }
    EXPECT_GE(met, 3u) << "the premise: each of the three names asks for memory";
}
