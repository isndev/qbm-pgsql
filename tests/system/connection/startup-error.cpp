/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file startup-error.cpp
 * @brief System: the server's error that ENDED a connection attempt is the connection's error, through the link's
 *        loss that follows it and in the error of a run that spends its policy; any other loss reads as the loss
 *        (Huly QB-1283).
 *
 * PostgreSQL raises 53300 (too_many_connections) in two places: "sorry, too many clients already" (max_connections)
 * when the backend takes its process slot, before authentication; a role's or a database's CONNECTION LIMIT, and the
 * slots reserved for superusers, once the role is authenticated -- after AuthenticationOk. A FATAL after
 * AuthenticationOk ends an attempt whose session was live, and until 3.4 the loss of the link the server closed after
 * it replaced the connection's error: a connect() refused for a role's connection limit read `peer: database
 * disconnected`. A fake backend on a loopback listener plays the server, one scripted connection after another, and
 * each case says what it runs. No daemon.
 *  - AuthenticationOk then the FATAL 53300 (nothing listened, no hook: nothing in flight): error() is the 53300.
 *  - the FATAL 57P03 alone, before authentication (the session never live: the control); the FATAL 28P01 alone (a
 *    refusal: down with handshake_refused).
 *  - a hook whose first query the server fails with an ERROR (42P01) and which goes on; its second query in flight
 *    when the backend closes the link: the hook's error ended nothing, error() is the loss, `database disconnected`.
 *    The same hook whose query the server answers with a FATAL (57P01), then closes: the FATAL ended the handshake --
 *    the backend exits after it --, error() keeps it.
 *  - connect_with_retry, two attempts each answered AuthenticationOk then the FATAL 53300: the run's error is
 *    `reconnection attempts exhausted` followed by the last attempt's 53300; two attempts the backend closes before
 *    answering the StartupMessage: the bare words (that attempt left no error of its own); an attempt failed by the
 *    53300, then one whose hook's query the link's loss failed: the loss, never the first attempt's FATAL.
 *  - a database that listened, its ready link lost, a run of two attempts whose LISTEN replay the backend fails with an
 *    ERROR (25006): each attempt's error is the replay's, kept through the link's loss the client then causes, and the
 *    run's error carries it; a run of one attempt whose replay the backend answers with a FATAL and closes after it:
 *    the FATAL, whichever of the close and the handshake comes first.
 *  - a ready link, a query the server failed (42P01), then a query in flight when the backend closes: error() is the
 *    loss, `database disconnected`, and the query in flight failed with it.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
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
#include "../../shared/pg_pump.hpp"

using namespace std::chrono_literals;
using namespace qb::pg::test::fake;

namespace startup_error_test {

/// An ErrorResponse: severity, its non-localized form, the SQLSTATE and the message.
std::vector<std::uint8_t>
error_response(std::string const &severity, std::string const &code, std::string const &message) {
    std::vector<std::uint8_t> body;

    auto field = [&body](char type, std::string const &value) {
        body.push_back(static_cast<std::uint8_t>(type));
        body.insert(body.end(), value.begin(), value.end());
        body.push_back(0);
    };
    field('S', severity);
    field('V', severity);
    field('C', code);
    field('M', message);
    body.push_back(0);
    return backend_msg('E', body);
}

std::vector<std::uint8_t>
fatal(std::string const &code, std::string const &message) {
    return error_response("FATAL", code, message);
}

std::vector<std::uint8_t>
authentication_ok() {
    std::vector<std::uint8_t> ok;
    put_i32(ok, 0);
    return backend_msg('R', ok);
}

std::vector<std::uint8_t>
ready_for_query() {
    return backend_msg('Z', {'I'});
}

std::vector<std::uint8_t>
command_complete(std::string const &tag) {
    std::vector<std::uint8_t> body(tag.begin(), tag.end());
    body.push_back(0);
    return backend_msg('C', body);
}

/// One step of a scripted connection, after the StartupMessage was read: send a message, read one simple query, or
/// read until the client closes the link. The backend closes the link after the last step.
struct Step {
    enum class Kind { send, query, until_closed } kind;
    std::vector<std::uint8_t> bytes{};
};

Step
say(std::vector<std::uint8_t> message) {
    return Step{Step::Kind::send, std::move(message)};
}

Step
read_query() {
    return Step{Step::Kind::query, {}};
}

Step
read_until_closed() {
    return Step{Step::Kind::until_closed, {}};
}

using Script = std::vector<Step>;

const Script kTooManyForRole = {say(authentication_ok()), say(fatal("53300", "too many connections for role \"test\""))};

/// A loopback listener and the thread that plays the server: one connection per script, in order.
class Backend {
public:
    explicit Backend(std::vector<Script> scripts)
        : _scripts(std::move(scripts)) {
        _listening = _listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done;
        if (!_listening)
            return;
        _dsn    = "tcp://test:test@127.0.0.1:" + std::to_string(_listener.local_endpoint().port()) + "[test]";
        _thread = std::thread([this] { serve(); }); // the listener is the thread's from here until join()
    }
    Backend(Backend const &)            = delete;
    Backend &operator=(Backend const &) = delete;
    ~Backend() {
        join();
    }

    [[nodiscard]] std::string const &
    dsn() const noexcept {
        return _dsn;
    }
    [[nodiscard]] bool
    listening() const noexcept {
        return _listening;
    }
    /// Waits for the thread; then: how many connections read their StartupMessage, and whether every step ran.
    void
    join() {
        if (_thread.joinable())
            _thread.join();
        if (std::exchange(_listening, false))
            _listener.disconnect();
    }
    [[nodiscard]] int
    startups() const noexcept {
        return _startups.load();
    }
    [[nodiscard]] bool
    scripted() const noexcept {
        return _scripted.load();
    }

private:
    void
    serve() {
        for (auto const &script : _scripts) {
            if (qb::io::socket::handle_read_ready(_listener.native_handle(), 5s) <= 0) {
                _scripted = false;
                return;
            }
            qb::io::tcp::socket peer;
            if (_listener.accept(peer) != qb::io::SocketStatus::Done) {
                _scripted = false;
                return;
            }
            std::vector<std::uint8_t> startup;
            if (!read_startup(peer, startup)) {
                _scripted = false;
                return;
            }
            ++_startups;
            for (auto const &step : script) {
                bool done = true;
                switch (step.kind) {
                    case Step::Kind::send:
                        done = send_all(peer, step.bytes);
                        break;
                    case Step::Kind::query: {
                        std::vector<std::uint8_t> sql;
                        done = read_typed(peer, 'Q', sql);
                        break;
                    }
                    case Step::Kind::until_closed: {
                        auto outcome = read_one(peer, 5s);
                        while (outcome == peer_read_outcome::data)
                            outcome = read_one(peer, 5s);
                        done = outcome == peer_read_outcome::eof;
                        break;
                    }
                }
                if (!done) {
                    _scripted = false;
                    break;
                }
            }
            peer.disconnect();
        }
    }

    std::vector<Script>   _scripts;
    qb::io::tcp::listener _listener;
    bool                  _listening = false;
    std::string           _dsn;
    std::atomic<int>      _startups{0};
    std::atomic<bool>     _scripted{true};
    std::thread           _thread;
};

/// What the connection held once it ended.
struct Outcome {
    int                 startups  = 0;
    bool                scripted  = false;
    bool                connected = false;
    std::string         code;
    std::string         what;
    bool                from_server = false;
    qb::io::down_reason reason      = qb::io::down_reason::user;
};

Outcome
outcome_of(Backend &backend, qb::pg::tcp::database const &db, bool connected) {
    backend.join();
    Outcome out;
    out.startups    = backend.startups();
    out.scripted    = backend.scripted();
    out.connected   = connected;
    out.code        = db.error().code;
    out.what        = db.error().what();
    out.from_server = db.error().server_fields() != nullptr;
    out.reason      = db.down_reason();
    return out;
}

/// One connect() against a backend that reads the StartupMessage, runs `script`, then closes the link.
Outcome
connect_through(Script const &script) {
    Backend backend({script});
    if (!backend.listening())
        return {};
    qb::pg::tcp::database db;
    const bool            connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    return outcome_of(backend, db, connected);
}

/// The policy of a run: `attempts` (two by default), 10 ms apart, each attempt's error() read when it failed (before each
/// wait).
qb::pg::RetryPolicy
two_attempts(qb::pg::tcp::database const &db, std::vector<std::string> &read_between, int attempts = 2) {
    return qb::pg::RetryPolicy{}.with_max_attempts(attempts).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(5s).with_on_retry(
        [&db, &read_between](int, qb::duration) {
            read_between.push_back(db.error().what() + (db.error().server_fields() ? " (SQLSTATE " + db.error().code + ")" : std::string{}));
        });
}

/// connect_with_retry of two attempts, one connection of the backend each.
Outcome
run_through(std::vector<Script> scripts, std::vector<std::string> &read_between, qb::pg::tcp::database::handshake_hook hook = {}) {
    Backend backend(std::move(scripts));
    if (!backend.listening())
        return {};
    qb::pg::tcp::database db;
    if (hook)
        db.set_handshake(std::move(hook));
    const bool connected = qb::io::async::run_sync(db.connect_with_retry(backend.dsn(), two_attempts(db, read_between)));
    return outcome_of(backend, db, connected);
}

/// A hook whose query is in flight when the backend closes the link: its reply failed, then it goes on.
qb::io::async::task<bool>
one_query(qb::pg::handshake_session &hs) {
    (void) co_await hs.execute("SELECT 2");
    co_return true;
}

/// A hook whose first query the server fails (42P01), which goes on, and whose second query is in flight when the
/// backend closes the link. `first` and `second`: what each query's Reply said.
qb::io::async::task<bool>
tolerant_hook(qb::pg::handshake_session &hs, std::string *first, std::string *second) {
    auto a  = co_await hs.execute("SELECT * FROM missing_table");
    *first  = a.ok() ? std::string{"ok"} : std::string{a.error().code};
    auto b  = co_await hs.execute("SELECT 2");
    *second = b.ok() ? std::string{"ok"} : std::string{b.error().what()};
    co_return true;
}

} // namespace startup_error_test

using namespace startup_error_test;

// The defect: the FATAL after AuthenticationOk -- the session live -- was replaced by the link's loss.
TEST(PgsqlStartupError, AFatalAfterAuthenticationOkIsTheConnectionsError) {
    const auto o = connect_through(kTooManyForRole);
    ASSERT_EQ(o.startups, 1) << "the fake backend read no StartupMessage: the handshake was not tested";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "53300") << "error() is not the server's: " << o.what;
    EXPECT_NE(o.what.find("too many connections for role \"test\""), std::string::npos) << o.what;
    EXPECT_TRUE(o.from_server) << "error() carries no server fields: " << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::peer) << "53300 is one more attempt, never a refusal";
}

// The control: a FATAL before authentication never met the live session's loss.
TEST(PgsqlStartupError, AFatalBeforeAuthenticationIsTheConnectionsError) {
    const auto o = connect_through({say(fatal("57P03", "the database system is starting up"))});
    ASSERT_EQ(o.startups, 1) << "the fake backend read no StartupMessage: the handshake was not tested";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "57P03") << o.what;
    EXPECT_NE(o.what.find("the database system is starting up"), std::string::npos) << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// A refusal stays a refusal: class 28 ends the connection down with handshake_refused, the server's error kept.
TEST(PgsqlStartupError, ARefusalIsDownRefusedWithTheServersError) {
    const auto o = connect_through({say(fatal("28P01", "password authentication failed for user \"test\""))});
    ASSERT_EQ(o.startups, 1) << "the fake backend read no StartupMessage: the handshake was not tested";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "28P01") << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::handshake_refused);
}

// Review 60 m1: a server error the hook went on after ended nothing -- the link's loss later in that handshake is the
// connection's error, never the tolerated 42P01.
TEST(PgsqlStartupError, AnErrorTheHookWentOnAfterIsNotTheConnectionsError) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(error_response("ERROR", "42P01", "relation \"missing_table\" does not exist")), say(ready_for_query()), read_query()}});
    ASSERT_TRUE(backend.listening());
    std::string           first, second;
    qb::pg::tcp::database db;
    db.set_handshake([&first, &second](qb::pg::handshake_session &hs) { return tolerant_hook(hs, &first, &second); });
    const bool connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    const auto o         = outcome_of(backend, db, connected);
    ASSERT_EQ(o.startups, 1);
    ASSERT_TRUE(o.scripted) << "the backend did not read the hook's two queries";
    EXPECT_EQ(first, "42P01") << "the hook's first query was not failed by the server";
    EXPECT_EQ(second, "database disconnected") << "the query in flight did not fail with the loss";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.what, "database disconnected") << "error() is not the link's loss";
    EXPECT_FALSE(o.from_server) << "error() carries the tolerated error's fields: " << o.what << " (" << o.code << ")";
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// A FATAL that answers a query of the handshake ends it -- the backend exits after it --: error() keeps it through the
// loss of the link the server closes after it (tree60's proxy kept it; the member must as well).
TEST(PgsqlStartupError, AFatalAnsweringTheHooksQueryIsTheConnectionsError) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(fatal("57P01", "terminating connection due to administrator command"))}});
    ASSERT_TRUE(backend.listening());
    std::string           first, second;
    qb::pg::tcp::database db;
    db.set_handshake([&first, &second](qb::pg::handshake_session &hs) { return tolerant_hook(hs, &first, &second); });
    const bool connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    const auto o         = outcome_of(backend, db, connected);
    ASSERT_EQ(o.startups, 1);
    ASSERT_TRUE(o.scripted) << "the backend did not read the hook's query";
    EXPECT_EQ(first, "57P01") << "the hook's query was not failed by the server's FATAL";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "57P01") << "error() is not the server's FATAL: " << o.what;
    EXPECT_TRUE(o.from_server);
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// The pilot's decision 1: a run that spends its policy keeps its words and its class, and says why the last attempt
// failed -- here the 53300 of a role at its connection limit, which each attempt read.
TEST(PgsqlStartupError, ASpentRunCarriesTheLastAttemptsServerError) {
    std::vector<std::string> between;
    const auto               o = run_through({kTooManyForRole, kTooManyForRole}, between);
    ASSERT_EQ(o.startups, 2) << "the run did not make its two attempts";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.reason, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: too many connections for role \"test\" (SQLSTATE 53300)");
    EXPECT_EQ(o.code, "") << "the run's error is the client's (a connection_error), not the server's";
    EXPECT_FALSE(o.from_server);
    EXPECT_EQ(between, (std::vector<std::string>{"too many connections for role \"test\" (SQLSTATE 53300)"}));
}

// The same, attempts that left no error of their own (the backend closed the link before answering the StartupMessage,
// the session never live): the words alone.
TEST(PgsqlStartupError, ASpentRunWhoseLastAttemptLeftNoErrorSaysItsWordsAlone) {
    std::vector<std::string> between;
    const auto               o = run_through({{}, {}}, between);
    ASSERT_EQ(o.startups, 2);
    EXPECT_EQ(o.reason, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(o.what, "reconnection attempts exhausted");
    EXPECT_FALSE(o.from_server);
}

// Each attempt's error is its own: the first attempt's FATAL does not stay the error of a second attempt whose link was
// lost under the hook (install_link_ clears what the first one set).
TEST(PgsqlStartupError, AnAttemptsErrorIsNotTheEarlierAttemptsFatal) {
    std::vector<std::string> between;
    const auto               o = run_through({kTooManyForRole, {say(authentication_ok()), say(ready_for_query()), read_query()}}, between,
                                             [](qb::pg::handshake_session &hs) { return one_query(hs); });
    ASSERT_EQ(o.startups, 2);
    ASSERT_TRUE(o.scripted) << "the second attempt's hook sent no query";
    EXPECT_EQ(between, (std::vector<std::string>{"too many connections for role \"test\" (SQLSTATE 53300)"}));
    EXPECT_EQ(o.reason, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: database disconnected");
}

// The pilot's decision 2: the LISTEN replay the server fails ends the attempt with ITS error, kept through the link's
// loss the client causes then (finish_attempt_), and carried by the error of the run that spends its policy.
TEST(PgsqlStartupError, AFailedListenReplayIsTheAttemptsError) {
    const Script failed_replay = {say(authentication_ok()),
                                  say(ready_for_query()),
                                  read_query(),
                                  say(error_response("ERROR", "25006", "cannot execute LISTEN during recovery")),
                                  say(ready_for_query()),
                                  read_until_closed()};
    Backend      backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(command_complete("LISTEN")), say(ready_for_query())},
         failed_replay,
         failed_replay});
    ASSERT_TRUE(backend.listening());
    std::vector<std::string>         between;
    std::vector<qb::io::down_reason> downs;
    qb::pg::tcp::database            db;
    db.enable_auto_reconnect(two_attempts(db, between));
    db.on_down([&downs](qb::io::down_reason r) { downs.push_back(r); });
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    ASSERT_TRUE(db.listen(std::string("startup_error_channel"), qb::pg::discard_query, qb::pg::discard_error).await())
        << "the first session's LISTEN failed: " << db.error().what();
    EXPECT_TRUE(qb::pg::test::pump_until([&downs] { return !downs.empty(); }, 15s)) << "the run never ended";
    const auto o = outcome_of(backend, db, false);
    ASSERT_EQ(o.startups, 3) << "the run did not make its two attempts";
    ASSERT_TRUE(o.scripted) << "the backend's script did not run whole: a replay was not sent, or the client did not close";
    EXPECT_EQ(between, (std::vector<std::string>{"cannot execute LISTEN during recovery (SQLSTATE 25006)"}))
        << "the first attempt's error is not the replay's";
    EXPECT_EQ(downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::retries_exhausted}));
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: cannot execute LISTEN during recovery (SQLSTATE 25006)");
}

// The same replay answered by a FATAL, the backend closing the link after it: the loss comes before the handshake reads
// the replay's outcome, and the attempt's error is still the FATAL; the run of one attempt carries it.
TEST(PgsqlStartupError, AFatalListenReplayIsTheAttemptsErrorThroughTheServersClose) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(command_complete("LISTEN")), say(ready_for_query())},
         {say(authentication_ok()), say(ready_for_query()), read_query(),
          say(fatal("57P01", "terminating connection due to administrator command"))}});
    ASSERT_TRUE(backend.listening());
    std::vector<std::string>         between;
    std::vector<qb::io::down_reason> downs;
    qb::pg::tcp::database            db;
    db.enable_auto_reconnect(two_attempts(db, between, 1));
    db.on_down([&downs](qb::io::down_reason r) { downs.push_back(r); });
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    ASSERT_TRUE(db.listen(std::string("startup_error_channel"), qb::pg::discard_query, qb::pg::discard_error).await())
        << "the first session's LISTEN failed: " << db.error().what();
    EXPECT_TRUE(qb::pg::test::pump_until([&downs] { return !downs.empty(); }, 15s)) << "the run never ended";
    const auto o = outcome_of(backend, db, false);
    ASSERT_EQ(o.startups, 2) << "the run did not make its attempt";
    ASSERT_TRUE(o.scripted) << "the backend's script did not run whole: the replay was not sent";
    EXPECT_EQ(downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::retries_exhausted}));
    const std::string fatal_replay = "terminating connection due to administrator command (SQLSTATE 57P01)";
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: " + fatal_replay);
}

// A ready link's loss is the connection's error, whatever error the server sent on it before: the query in flight
// fails with the loss, and error() reads it.
TEST(PgsqlStartupError, AReadyLinksLossIsTheConnectionsError) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(error_response("ERROR", "42P01", "relation \"missing_table\" does not exist")), say(ready_for_query()), read_query()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    // Callbacks, never await(): await() hands the error to its status and resets error() (Transaction::await).
    std::string first_code;
    db.execute("SELECT * FROM missing_table", qb::pg::discard_query, [&first_code](qb::pg::error::db_error const &e) { first_code = e.code; });
    ASSERT_TRUE(qb::pg::test::pump_until([&first_code] { return !first_code.empty(); }, 10s)) << "the first query never failed";
    EXPECT_EQ(first_code, "42P01");
    ASSERT_EQ(std::string{db.error().code}, "42P01") << "the ready link's error() does not hold the server's error before the loss";
    bool        failed = false;
    std::string in_flight;
    db.execute("SELECT 2", qb::pg::discard_query, [&failed, &in_flight](qb::pg::error::db_error const &e) {
        failed    = true;
        in_flight = e.what();
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&failed] { return failed; }, 10s)) << "the query in flight never failed";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(o.scripted) << "the backend did not read the two queries";
    EXPECT_EQ(in_flight, "database disconnected");
    EXPECT_EQ(o.what, "database disconnected") << "error() is not the ready link's loss";
    EXPECT_FALSE(o.from_server) << "error() kept the earlier server error: " << o.code;
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

int
main(int argc, char **argv) {
    qb::io::async::init();
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
