/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file adopted-transport.cpp
 * @brief System: `connect(dsn, raw_io)` runs the handshake on the transport it is given (Huly QB-1096).
 *
 * The overload adopts an already-connected transport (a socket from a pool, one a supervisor handed
 * over) for the first connection of a lifecycle. Fake backends on loopback listeners answer the
 * handshake; the DSN names another address, so a client that dialled the DSN instead of adopting fails,
 * and the backend behind the given transport never reads a StartupMessage. The cases: adoption; a
 * reconnection run, which dials the DSN; a transport that is not open (down, peer); a client already
 * ready (false, the transport closed unused); and, with OpenSSL, a secure database adopting a transport
 * whose PostgreSQL TLS negotiation the caller ran. No daemon.
 *
 * The options travel with the transport (Huly QB-1284): an adoption is judged when it is made and owns what it was
 * given until it is awaited. Made on a connection that is ready or in progress it is refused there -- its transport
 * closed at the call, `false` whenever it is awaited, a disconnect() in between included --; two made on an idle
 * connection each run under their own options; one that is never awaited, or whose lifecycle a consumer's hook
 * refuses, leaves the connection's options as they were. Each backend says which user its StartupMessage named.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>

#include <qbm/pgsql/pgsql.h>

#include "../../shared/pg_fake_backend.h"
#include "../../shared/pg_fake_tls.h"
#include "../../shared/pg_test_main.h"
#ifdef QB_HAS_SSL
#include "ssl_fixtures.h"
#endif

using namespace std::chrono_literals;
using namespace qb::pg::test::fake;

namespace adopted_transport_test {

/// What one fake backend saw on the one connection it accepted.
struct Seen {
    std::atomic<bool> accepted{false};
    std::atomic<bool> got_startup{false};
    std::atomic<bool> handshake_sent{false};
    std::atomic<bool> closed_by_client{false};

    /// The user the StartupMessage named; empty until `got_startup`.
    [[nodiscard]] std::string
    user() const {
        const std::lock_guard<std::mutex> lock{_mutex};
        return _user;
    }
    void
    set_user(std::string name) {
        const std::lock_guard<std::mutex> lock{_mutex};
        _user = std::move(name);
    }

private:
    mutable std::mutex _mutex;
    std::string        _user;
};

/// The value of `user` in a StartupMessage's body: the protocol version, then `name\0value\0` pairs.
std::string
startup_user(std::vector<std::uint8_t> const &body) {
    static constexpr std::string_view key{"user\0", 5};
    const std::string_view            text{reinterpret_cast<char const *>(body.data()), body.size()};
    const auto                        at = text.find(key, 4);
    if (at == std::string_view::npos)
        return {};
    const auto value = text.substr(at + key.size());
    return std::string{value.substr(0, value.find('\0'))};
}

/// AuthenticationOk, BackendKeyData(pid, 77), ReadyForQuery('I').
std::vector<std::vector<std::uint8_t>>
handshake_replies(std::uint32_t pid) {
    std::vector<std::uint8_t> auth_ok;
    put_i32(auth_ok, 0);
    std::vector<std::uint8_t> key;
    put_i32(key, pid);
    put_i32(key, 77);
    return {backend_msg('R', auth_ok), backend_msg('K', key), backend_msg('Z', std::vector<std::uint8_t>{'I'})};
}

/// Hold an open link until the client closes it, the test stops, or (drop_after) the backend drops it.
void
hold(qb::io::tcp::socket &peer, Seen *seen, std::atomic<bool> *stop, std::atomic<bool> *drop_now) {
    while (!stop->load() && !(drop_now && drop_now->load())) {
        const auto r = read_one(peer, 20ms);
        if (r == peer_read_outcome::eof || r == peer_read_outcome::error) {
            seen->closed_by_client = true;
            break;
        }
    }
    peer.disconnect();
}

/// Accept one connection; answer the handshake unless `answer` is false (then only watch how it ends).
void
backend(qb::io::tcp::listener *listener, Seen *seen, std::atomic<bool> *stop, std::uint32_t pid, bool answer,
        std::atomic<bool> *drop_now = nullptr) {
    // Wait in short slices, so a backend that must see no connection ends once the test says stop; a
    // pending connection is looked for before `stop`, so one the client made is never missed.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (qb::io::socket::handle_read_ready(listener->native_handle(), 20ms) <= 0)
        if (stop->load() || std::chrono::steady_clock::now() >= deadline)
            return;
    qb::io::tcp::socket peer;
    if (listener->accept(peer) != qb::io::SocketStatus::Done)
        return;
    seen->accepted = true;
    if (!answer) {
        // A transport the client must close unused: it ends with EOF and no StartupMessage.
        std::uint8_t first = 0;
        while (!stop->load()) {
            if (qb::io::socket::handle_read_ready(peer.native_handle(), 20ms) <= 0)
                continue;
            const int n = peer.read(&first, 1);
            if (n > 0)
                seen->got_startup = true; // bytes arrived: the client wrote on a transport it should have closed
            else
                seen->closed_by_client = true;
            break;
        }
        peer.disconnect();
        return;
    }
    std::vector<std::uint8_t> startup;
    if (!read_startup(peer, startup)) {
        seen->closed_by_client = read_one(peer, 20ms) == peer_read_outcome::eof; // closed before any StartupMessage
        return;
    }
    seen->set_user(startup_user(startup));
    seen->got_startup = true;
    for (auto const &m : handshake_replies(pid))
        if (!send_all(peer, m))
            return;
    seen->handshake_sent = true;
    hold(peer, seen, stop, drop_now);
}

/// Accept one connection, read its StartupMessage and answer nothing: the client's handshake stays in progress until
/// the client closes the link or the test stops.
void
silent_backend(qb::io::tcp::listener *listener, Seen *seen, std::atomic<bool> *stop) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (qb::io::socket::handle_read_ready(listener->native_handle(), 20ms) <= 0)
        if (stop->load() || std::chrono::steady_clock::now() >= deadline)
            return;
    qb::io::tcp::socket peer;
    if (listener->accept(peer) != qb::io::SocketStatus::Done)
        return;
    seen->accepted = true;
    std::vector<std::uint8_t> startup;
    if (!read_startup(peer, startup))
        return;
    seen->set_user(startup_user(startup));
    seen->got_startup = true;
    hold(peer, seen, stop, nullptr);
}

/// A listener on an ephemeral loopback port.
struct Loopback {
    qb::io::tcp::listener listener;
    std::uint16_t         port = 0;

    bool
    open() {
        if (listener.listen_v4(0, "127.0.0.1") != qb::io::SocketStatus::Done)
            return false;
        port = listener.local_endpoint().port();
        return port != 0;
    }
};

std::string
dsn_at(std::uint16_t port) {
    return "tcp://test:test@127.0.0.1:" + std::to_string(port) + "[test]";
}

/// The options of a session of `user` whose DSN names `port`.
qb::pg::connection_options
options_of(std::string const &user, std::uint16_t port) {
    return qb::pg::connection_options::parse("tcp://" + user + ":test@127.0.0.1:" + std::to_string(port) + "[test]");
}

/// A transport connected to `port`, to hand over.
qb::io::tcp::socket
transport_to(std::uint16_t port) {
    qb::io::tcp::socket transport;
    EXPECT_EQ(transport.connect_v4("127.0.0.1", port), 0) << "could not open the transport to hand over";
    return transport;
}

/// What a backend does with the one connection it accepts: it answers the handshake and holds the session; it only
/// watches how the link ends (a transport the client must close unused); it reads the StartupMessage and answers nothing.
enum class Plays { answers, watches, silent };

/// Loopback listeners, the backend of each on its thread, and what each saw; joined at the scope's end.
struct Backends {
    explicit Backends(std::vector<Plays> plays)
        : roles(std::move(plays))
        , ends(roles.size())
        , seen(roles.size()) {}
    Backends(Backends const &)            = delete;
    Backends &operator=(Backends const &) = delete;
    ~Backends() {
        join();
    }

    /// Opens every listener and starts its backend; backend `i` hands out the pid `1000 + i`.
    [[nodiscard]] bool
    open() {
        for (auto &end : ends)
            if (!end.open())
                return false;
        for (std::size_t i = 0; i < ends.size(); ++i) {
            if (roles[i] == Plays::silent)
                threads.emplace_back(silent_backend, &ends[i].listener, &seen[i], &stop);
            else
                threads.emplace_back(backend, &ends[i].listener, &seen[i], &stop, static_cast<std::uint32_t>(1000 + i),
                                     roles[i] == Plays::answers, nullptr);
        }
        return true;
    }
    void
    join() {
        stop = true;
        for (auto &thread : threads)
            if (thread.joinable())
                thread.join();
        for (auto &end : ends)
            end.listener.disconnect();
    }

    std::vector<Plays>       roles;
    std::vector<Loopback>    ends;
    std::vector<Seen>        seen;
    std::atomic<bool>        stop{false};
    std::vector<std::thread> threads;
};

/// connect() under `options`, awaited in a coroutine of its own: `*answer` once it answered.
qb::io::async::task<void>
connect_in_a_coroutine(qb::pg::tcp::database &db, qb::pg::connection_options options, std::shared_ptr<std::optional<bool>> answer) {
    const bool up = co_await db.connect(std::move(options));
    *answer       = up;
}

/// A notify consumer whose lifecycle hook refuses, while `refuses`: a connect form's lifecycle does not begin.
struct RefusingConsumer : qb::pg::detail::notify_consumer<qb::io::transport::tcp, RefusingConsumer> {
    explicit RefusingConsumer(std::string const &dsn)
        : qb::pg::detail::notify_consumer<qb::io::transport::tcp, RefusingConsumer>(dsn) {}

    void
    deliver_pg_notify(qb::pg::notification &&) {}
    void
    on_pg_notify_lifecycle_start() {
        if (refuses)
            throw std::runtime_error("the consumer refuses the lifecycle");
    }

    bool refuses = true;
};

template <typename Predicate>
bool
pump_until(Predicate predicate, std::chrono::milliseconds limit = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) {
        qb::io::async::run(EVRUN_NOWAIT);
        std::this_thread::sleep_for(1ms);
    }
    return predicate();
}

} // namespace adopted_transport_test

// The first connection runs on the given transport; the DSN (port 1, nothing listens) is not dialled.
TEST(PgsqlAdoptedTransport, TheHandshakeRunsOnTheSuppliedTransport) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Loopback          backend_a;
    Seen              seen;
    std::atomic<bool> stop{false};
    ASSERT_TRUE(backend_a.open());
    std::thread server(backend, &backend_a.listener, &seen, &stop, 4242u, true, nullptr);

    qb::io::tcp::socket supplied;
    ASSERT_EQ(supplied.connect_v4("127.0.0.1", backend_a.port), 0) << "could not open the transport to hand over";
    qb::pg::tcp::database db;
    const bool            connected = static_cast<bool>(qb::io::async::run_sync(db.connect(dsn_at(1), std::move(supplied))));
    const int             pid       = db.backend_pid();
    db.disconnect();
    stop = true;
    server.join();
    backend_a.listener.disconnect();

    EXPECT_TRUE(seen.accepted.load()) << "the supplied transport never reached the backend";
    EXPECT_TRUE(seen.got_startup.load()) << "the StartupMessage was not sent on the supplied transport";
    EXPECT_TRUE(connected) << "connect(dsn, raw_io) opened its own socket instead of using the one it was given";
    EXPECT_EQ(pid, 4242) << "the session is not the one the supplied transport carries";
}

// Only the first connection adopts: when the adopted link drops, the reconnection run dials the DSN.
TEST(PgsqlAdoptedTransport, AReconnectionRunDialsTheDsn) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Loopback          adopted_end, dsn_end;
    Seen              seen_adopted, seen_dsn;
    std::atomic<bool> stop{false}, drop_adopted{false};
    ASSERT_TRUE(adopted_end.open());
    ASSERT_TRUE(dsn_end.open());
    std::thread server_a(backend, &adopted_end.listener, &seen_adopted, &stop, 1111u, true, &drop_adopted);
    std::thread server_b(backend, &dsn_end.listener, &seen_dsn, &stop, 2222u, true, nullptr);

    qb::io::tcp::socket supplied;
    ASSERT_EQ(supplied.connect_v4("127.0.0.1", adopted_end.port), 0);
    qb::pg::tcp::database db;
    int                   connected = 0;
    db.on_connected([&] { ++connected; });
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_initial_delay(20ms).with_jitter(false));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(dsn_at(dsn_end.port), std::move(supplied))));
    EXPECT_EQ(db.backend_pid(), 1111);
    drop_adopted           = true; // the adopted link's backend goes away
    const bool reconnected = pump_until([&] { return connected == 2; });
    const int  pid         = db.backend_pid();
    db.disconnect();
    stop = true;
    server_a.join();
    server_b.join();
    adopted_end.listener.disconnect();
    dsn_end.listener.disconnect();

    EXPECT_TRUE(reconnected) << "the run never reconnected";
    EXPECT_TRUE(seen_dsn.got_startup.load()) << "the reconnection did not dial the DSN";
    EXPECT_EQ(pid, 2222) << "the reconnected session is not the DSN's backend";
}

// A transport that is not open fails the attempt at once: down, for a peer reason, the DSN not dialled.
TEST(PgsqlAdoptedTransport, AClosedTransportGoesDownForAPeerReason) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Loopback          dsn_end;
    Seen              seen_dsn;
    std::atomic<bool> stop{false};
    ASSERT_TRUE(dsn_end.open());
    std::thread server(backend, &dsn_end.listener, &seen_dsn, &stop, 3333u, true, nullptr);

    qb::pg::tcp::database db;
    qb::io::tcp::socket   never_opened;
    const bool            connected = static_cast<bool>(qb::io::async::run_sync(db.connect(dsn_at(dsn_end.port), std::move(never_opened))));
    const auto            state     = db.state();
    const auto            reason    = db.down_reason();
    stop                            = true;
    server.join();
    dsn_end.listener.disconnect();

    EXPECT_FALSE(connected);
    EXPECT_EQ(state, qb::io::connection_state::down);
    EXPECT_EQ(reason, qb::io::down_reason::peer);
    EXPECT_FALSE(seen_dsn.accepted.load()) << "a failed adoption dialled the DSN instead";
}

// On a ready client the call adopts nothing: it resolves false and closes the moved-in transport unused.
TEST(PgsqlAdoptedTransport, AReadyClientClosesTheSuppliedTransportUnused) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Loopback          live_end, spare_end;
    Seen              seen_live, seen_spare;
    std::atomic<bool> stop{false};
    ASSERT_TRUE(live_end.open());
    ASSERT_TRUE(spare_end.open());
    std::thread server_live(backend, &live_end.listener, &seen_live, &stop, 5555u, true, nullptr);
    std::thread server_spare(backend, &spare_end.listener, &seen_spare, &stop, 6666u, false, nullptr);

    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(dsn_at(live_end.port))));
    qb::io::tcp::socket spare;
    ASSERT_EQ(spare.connect_v4("127.0.0.1", spare_end.port), 0);
    const bool adopted = static_cast<bool>(qb::io::async::run_sync(db.connect(dsn_at(live_end.port), std::move(spare))));
    const bool closed  = pump_until([&] { return seen_spare.closed_by_client.load(); });
    const bool ready   = db.is_connected();
    const int  pid     = db.backend_pid();
    db.disconnect();
    stop = true;
    server_live.join();
    server_spare.join();
    live_end.listener.disconnect();
    spare_end.listener.disconnect();

    EXPECT_FALSE(adopted) << "a ready client reported the transport adopted";
    EXPECT_TRUE(closed) << "the transport was not closed";
    EXPECT_FALSE(seen_spare.got_startup.load()) << "the client wrote on a transport it did not adopt";
    EXPECT_TRUE(ready) << "the live connection was disturbed";
    EXPECT_EQ(pid, 5555);
}

// Made while a connect() is in progress and awaited after a disconnect(): the adoption was refused when it was made --
// its transport closed there, false whenever it is awaited, nothing of the connection changed. Until 3.4 the awaiter
// kept the transport and, awaited once the connection was down, adopted it under the options of the call that had
// been in progress (Huly QB-1284).
TEST(PgsqlAdoptedTransport, AnAdoptionMadeWhileAConnectIsInProgressIsRefusedThere) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Backends play{{Plays::silent, Plays::answers}}; // 0: the connect in progress; 1: behind the transport handed over
    ASSERT_TRUE(play.open());
    qb::pg::tcp::database db;
    auto                  first = std::make_shared<std::optional<bool>>();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, options_of("first", play.ends[0].port), first));
    ASSERT_TRUE(pump_until([&] { return play.seen[0].got_startup.load(); })) << "the first connect never reached its backend";
    ASSERT_EQ(db.state(), qb::io::connection_state::handshaking);
    auto       adoption           = db.connect(options_of("second", 1), transport_to(play.ends[1].port));
    const bool closed_at_the_call = pump_until([&] { return play.seen[1].closed_by_client.load(); }, 2000ms);
    const auto state_after        = db.state();
    db.disconnect();
    const bool adopted     = static_cast<bool>(qb::io::async::run_sync(std::move(adoption)));
    const auto state       = db.state();
    const auto reason      = db.down_reason();
    const bool first_ended = pump_until([&] { return first->has_value(); });
    play.join();

    EXPECT_TRUE(closed_at_the_call) << "the transport of an adoption refused at its call was kept open";
    EXPECT_EQ(state_after, qb::io::connection_state::handshaking) << "the refused adoption disturbed the connect in progress";
    EXPECT_FALSE(adopted) << "an adoption made while a connect was in progress was adopted after the disconnect()";
    EXPECT_FALSE(play.seen[1].got_startup.load()) << "a StartupMessage left on the refused transport, naming " << play.seen[1].user();
    EXPECT_EQ(state, qb::io::connection_state::down);
    EXPECT_EQ(reason, qb::io::down_reason::user) << "the refused adoption ended as an attempt of its own";
    EXPECT_TRUE(first_ended && !first->value_or(true)) << "the connect the disconnect() ended did not answer false";
}

// The same on a ready connection: refused when it is made, whatever the connection is when it is awaited.
TEST(PgsqlAdoptedTransport, AnAdoptionMadeOnAReadyConnectionIsRefusedThere) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Backends play{{Plays::answers, Plays::answers}};
    ASSERT_TRUE(play.open());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(options_of("first", play.ends[0].port)))) << db.error().what();
    auto       adoption           = db.connect(options_of("second", 1), transport_to(play.ends[1].port));
    const bool closed_at_the_call = pump_until([&] { return play.seen[1].closed_by_client.load(); }, 2000ms);
    const bool still_ready        = db.is_connected();
    db.disconnect();
    const bool adopted = static_cast<bool>(qb::io::async::run_sync(std::move(adoption)));
    const auto state   = db.state();
    play.join();

    EXPECT_TRUE(closed_at_the_call) << "the transport of an adoption refused at its call was kept open";
    EXPECT_TRUE(still_ready) << "the refused adoption disturbed the session";
    EXPECT_FALSE(adopted) << "an adoption made on a ready connection was adopted after its disconnect()";
    EXPECT_FALSE(play.seen[1].got_startup.load()) << "a StartupMessage left on the refused transport, naming " << play.seen[1].user();
    EXPECT_EQ(state, qb::io::connection_state::down);
}

// Two adoptions made on an idle connection and awaited later: each runs under the options it was given. The second
// call wrote its options over the first's, and the first transport was adopted under them: the StartupMessage it
// carried named the other session's user. The second, awaited once the first made the session, adopts nothing, and
// leaves its options behind with its transport (Huly QB-1284).
TEST(PgsqlAdoptedTransport, TwoAdoptionsMadeOnAnIdleConnectionEachRunUnderTheirOwnOptions) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Backends play{{Plays::answers, Plays::answers}};
    ASSERT_TRUE(play.open());
    qb::pg::tcp::database db;
    auto                  first  = db.connect(options_of("alice", 1), transport_to(play.ends[0].port));
    auto                  second = db.connect(options_of("bob", 1), transport_to(play.ends[1].port));
    const bool            up     = static_cast<bool>(qb::io::async::run_sync(std::move(first)));
    const int             pid    = db.backend_pid();
    const bool            other  = static_cast<bool>(qb::io::async::run_sync(std::move(second)));
    const bool            closed = pump_until([&] { return play.seen[1].closed_by_client.load(); }, 2000ms);
    const bool            same   = static_cast<bool>(qb::io::async::run_sync(db.connect(options_of("alice", 1))));
    const bool            others = static_cast<bool>(qb::io::async::run_sync(db.connect(options_of("bob", 1))));
    db.disconnect();
    play.join();

    EXPECT_TRUE(up) << db.error().what();
    EXPECT_EQ(pid, 1000) << "the session is not the one the first transport carries";
    EXPECT_EQ(play.seen[0].user(), "alice") << "the first transport was adopted under the options of another call";
    EXPECT_FALSE(other) << "the second adoption was answered by the session the first one made";
    EXPECT_TRUE(closed) << "the transport of the second adoption was not closed";
    EXPECT_FALSE(play.seen[1].got_startup.load()) << "the client wrote on a transport it did not adopt";
    EXPECT_TRUE(same) << "the session's options are not those its adoption was given";
    EXPECT_FALSE(others) << "the options of the adoption that began nothing became the connection's";
}

// An adoption awaited again: its transport served its one session, and there is nothing left to adopt. It began an
// attempt on the transport it had already given away, and the connection went down with its error (Huly QB-1342).
TEST(PgsqlAdoptedTransport, AnAdoptionAwaitedAgainAnswersFalseAndLeavesTheConnectionAsItIs) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Backends play{{Plays::answers}};
    ASSERT_TRUE(play.open());
    qb::pg::tcp::database db;
    auto                  adoption = db.connect(options_of("alice", 1), transport_to(play.ends[0].port));
    const auto            again    = [&adoption] {
        return qb::io::async::run_sync([](qb::pg::tcp::database::connect_awaiter &a) -> qb::io::async::task<bool> {
            co_return co_await a;
        }(adoption));
    };
    const bool up    = again();
    const bool ready = again();
    const bool same  = db.is_connected();
    db.disconnect();
    const std::string said   = db.error().what();
    const bool        down   = again();
    const auto        reason = db.down_reason();
    const std::string after  = db.error().what();
    play.join();

    EXPECT_TRUE(up) << said;
    EXPECT_FALSE(ready) << "a transport that was given away was adopted again";
    EXPECT_TRUE(same) << "the second await disturbed the session";
    EXPECT_FALSE(down);
    EXPECT_EQ(reason, qb::io::down_reason::user) << "the third await ended as an attempt of its own";
    EXPECT_EQ(after, said) << "the third await wrote the connection's error";
}

// An adoption that is made and never awaited closes its transport and leaves the connection's options as they were:
// they were written at the call, and the next connect() dialled the address of an adoption that never ran.
TEST(PgsqlAdoptedTransport, AnAdoptionThatIsNeverAwaitedLeavesTheConnectionsOptions) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Backends play{{Plays::answers, Plays::watches}}; // 0: the connection's own DSN; 1: behind the transport handed over
    ASSERT_TRUE(play.open());
    qb::pg::tcp::database db{"tcp://owner:test@127.0.0.1:" + std::to_string(play.ends[0].port) + "[test]"};
    {
        auto dropped = db.connect(options_of("stranger", 1), transport_to(play.ends[1].port));
    }
    const bool closed = pump_until([&] { return play.seen[1].closed_by_client.load(); }, 2000ms);
    const bool up     = static_cast<bool>(qb::io::async::run_sync(db.connect()));
    db.disconnect();
    play.join();

    EXPECT_TRUE(closed) << "the transport of an adoption that was never awaited was not closed";
    EXPECT_TRUE(up) << "connect() did not dial the connection's own options: " << db.error().what();
    EXPECT_EQ(play.seen[0].user(), "owner") << "connect() ran under the options of an adoption that never began";
}

// An adoption whose lifecycle does not begin -- the notify consumer's hook throws -- changes nothing either: the
// exception reaches the coroutine that awaited it, the transport is closed, the connection is idle as it was and its
// options are its own -- with the keepalive enable_keepalive() asked for, which options that carry one replace only
// once they are installed.
TEST(PgsqlAdoptedTransport, AnAdoptionWhoseLifecycleDoesNotBeginLeavesTheConnectionsOptions) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    Backends play{{Plays::answers, Plays::watches}};
    ASSERT_TRUE(play.open());
    RefusingConsumer db{"tcp://owner:test@127.0.0.1:" + std::to_string(play.ends[0].port) + "[test]"};
    db.enable_keepalive(10, 20, 4);
    auto stranger               = options_of("stranger", 1);
    stranger.keepalive_interval = 7; // installed, it takes the place of what enable_keepalive() asked for
    bool threw                  = false;
    try {
        (void) qb::io::async::run_sync(db.connect(std::move(stranger), transport_to(play.ends[1].port)));
    } catch (std::runtime_error const &) {
        threw = true;
    }
    const bool closed = pump_until([&] { return play.seen[1].closed_by_client.load(); }, 2000ms);
    const auto state  = db.state();
    db.refuses        = false;
    const bool up     = static_cast<bool>(qb::io::async::run_sync(db.connect()));
    int        probes = 0;
    const bool read   = up && qb::io::socket::get_optval(db.transport().native_handle(), SOL_SOCKET, SO_KEEPALIVE, probes) == 0;
    db.disconnect();
    play.join();

    EXPECT_TRUE(threw) << "what the consumer's hook threw did not reach the coroutine that awaited the adoption";
    EXPECT_TRUE(closed) << "the transport of an adoption that did not begin was not closed";
    EXPECT_EQ(state, qb::io::connection_state::idle) << "a lifecycle that did not begin left the connection changed";
    EXPECT_TRUE(up) << "connect() did not dial the connection's own options: " << db.error().what();
    EXPECT_EQ(play.seen[0].user(), "owner") << "connect() ran under the options of an adoption that did not begin";
    EXPECT_TRUE(read && probes != 0) << "the keepalive enable_keepalive() asked for was lost to options that were never installed";
}

#ifdef QB_HAS_SSL
// A secure database adopts a transport whose PostgreSQL TLS negotiation the caller ran -- the SSLRequest,
// the server's 'S', the TLS handshake -- and writes its StartupMessage on it at once, encrypted.
TEST(PgsqlAdoptedTransport, ASecureDatabaseAdoptsATlsNegotiatedTransport) {
    using namespace adopted_transport_test;
    qb::io::async::init();
    if (!qb::io::test::ssl_files_available())
        GTEST_SKIP() << "qb's test TLS certificate is not available";
    auto server_tls = qb::io::ssl::Context::server(qb::io::test::ssl_resource_path("cert.pem"), qb::io::test::ssl_resource_path("key.pem"));
    ASSERT_TRUE(server_tls.ok());
    Loopback          tls_end;
    std::atomic<bool> got_startup{false}, stop{false};
    ASSERT_TRUE(tls_end.open());
    std::thread server([&] {
        qb::io::tcp::ssl::socket session;
        if (!accept_postgres_tls(tls_end.listener, server_tls, session))
            return;
        std::uint8_t length[4];
        if (!tls_recv_exact(session, length, sizeof length) || get_i32(length) < 8u || get_i32(length) > 65536u)
            return;
        std::vector<std::uint8_t> startup(get_i32(length) - 4u);
        if (!tls_recv_exact(session, startup.data(), startup.size()))
            return;
        got_startup = true;
        for (auto const &m : handshake_replies(7777u))
            if (!tls_send_all(session, m))
                return;
        while (!stop.load())
            std::this_thread::sleep_for(5ms);
    });

    qb::io::tcp::socket plain;
    ASSERT_EQ(plain.connect_v4("127.0.0.1", tls_end.port), 0);
    auto client_tls = qb::io::ssl::Context::client();
    client_tls.verify(qb::io::ssl::VerifyMode::none);
    qb::io::tcp::ssl::socket negotiated;
    ASSERT_TRUE(negotiate_postgres_tls(plain, client_tls, negotiated)) << "the test could not run the TLS negotiation it hands over";

    qb::pg::tcp::ssl::database db;
    const bool                 connected = static_cast<bool>(qb::io::async::run_sync(db.connect(dsn_at(1), std::move(negotiated))));
    const int                  pid       = db.backend_pid();
    db.disconnect();
    stop = true;
    server.join();
    tls_end.listener.disconnect();

    EXPECT_TRUE(got_startup.load()) << "the StartupMessage did not arrive over the negotiated TLS session";
    EXPECT_TRUE(connected);
    EXPECT_EQ(pid, 7777);
}
#endif

int
main(int argc, char **argv) {
    qb::io::async::init();
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}
