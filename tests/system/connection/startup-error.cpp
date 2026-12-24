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
 * @brief System: the server's error that ENDED a session -- an attempt's or a ready one's -- is the connection's error,
 *        through the link's loss that follows it and in the error of a run that spends its policy; any other loss reads
 *        as the loss; an attempt always ends with an error of its own (Huly QB-1283).
 *
 * PostgreSQL raises 53300 (too_many_connections) in two phases: "sorry, too many clients already" (max_connections)
 * when the backend takes its process slot, before authentication; once the role is authenticated -- after
 * AuthenticationOk -- a role's CONNECTION LIMIT, the slots reserved for superusers and those reserved for roles with
 * pg_use_reserved_connections (two checks of InitPostgres), and a database's CONNECTION LIMIT. A FATAL after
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
 *  - a hook whose ONLY query the server answers FATAL (57P01) and which returns true whatever the reply says: the
 *    attempt is over (connect() false, on_connected never fires, error() the FATAL), whether the backend closes the
 *    link after the FATAL or holds it (the client closes it then); the same hook returning the reply's ok() (false):
 *    one more attempt with the FATAL, never the hook's refusal; a run of two such attempts carries the FATAL.
 *  - connect_with_retry, two attempts each answered AuthenticationOk then the FATAL 53300: the run's error is
 *    `reconnection attempts exhausted` followed by the last attempt's 53300; two attempts the backend closes before
 *    answering the StartupMessage: the loss, `database disconnected`; an attempt failed by the 53300, then one whose
 *    hook's query the link's loss failed: the loss, never the first attempt's FATAL; a policy of zero attempts, after
 *    an attempt failed by the 53300: the words alone, never that older error.
 *  - an attempt's end names its cause: the backend closing before any answer (`database disconnected`, peer), bytes
 *    the protocol refuses before AuthenticationOk (the same words, protocol), an authentication request the client
 *    does not implement (GSSAPI, a SASL mechanism other than SCRAM-SHA-256: a refusal naming it, never retried), a
 *    SCRAM exchange whose server nonce does not extend the client's (what the client threw, protocol).
 *  - a database that listened, its ready link lost, a run of two attempts whose LISTEN replay the backend fails with an
 *    ERROR (25006): each attempt's error is the replay's, kept through the link's loss the client then causes, and the
 *    run's error carries it; a replay answered by a FATAL, the backend closing after it: the FATAL, read after the
 *    replay; a replay the backend answers, then a FATAL in the same read: the attempt is over, the FATAL its error.
 *  - a ready link, a query the server failed (42P01), then a query in flight when the backend closes: error() is the
 *    loss, `database disconnected`, and the query in flight failed with it. A ready session the server ends with a
 *    FATAL -- 57P05 sent unprompted, or 57P01 answering the query in flight -- then closes: error() keeps the FATAL in
 *    on_disconnected and once down, the query it answered failed with it. A peer that sends a FATAL and goes on (a
 *    ReadyForQuery after it: not PostgreSQL): that FATAL ended nothing, its later loss reads as the loss.
 *  - the startup's ReadyForQuery and a FATAL in one read, no hook, nothing listened -- the backend closing
 *    the link after it or holding it --: the attempt is over (connect() false, on_connected never fires, the FATAL its
 *    error), no hook runs over it, and a run of two such attempts carries it; a ready session's FATAL (57P05), then a
 *    root await() before the loss: the FATAL kept in on_disconnected, once down and in the await()'s status, the awaited
 *    query failed by the drain; a ready link lost under a completion callback that runs the loop (the client's own
 *    refusal of an unknown statement): on_disconnected reads the loss; SCRAM-SHA-256-PLUS offered alone on this cleartext
 *    link: a refusal naming why; a build without OpenSSL names the SASL list it refuses; an authentication request on a
 *    ready session and under the hook: the link ends, `protocol`; a policy of zero attempts armed, a ready link lost:
 *    the run's error says why the session ended; disconnect() before AuthenticationOk: "database disconnected by
 *    client". The backend waits for a case's first connection as long as the client's own deadline.
 *  - disconnect() leaves error() reading "database disconnected by client" from a completion callback as
 *    outside one -- the error callback of a query the server failed (42P01), of the client's own refusal, a success
 *    callback after an earlier query failed --, unless the server's FATAL had already ended the session: a ready
 *    session's 57P05 read, then disconnect() outside any callback, and disconnect() from the error callback of the query
 *    a 57P01 answered, keep the FATAL (down_reason `user`); on a connection already down (a ready link the peer
 *    closed), disconnect() ends no session: error() keeps the loss.
 *  - no link is installed and no session started while a completion callback of the
 *    connection runs, whoever called it -- a connect() awaited under the client's own refusal callback after its
 *    disconnect() (false at the attempt's deadline, no StartupMessage sent; begun and not awaited, it completes once
 *    the callback returned), an adoption, the attempt of a run whose link was lost under the callback, a connect()
 *    under the error callback and under a drained callback of a disconnect() made outside any callback, under a
 *    drained callback of the refusal's disconnect(); an attempt let go by one callback's return waits for the next
 *    callback it finds on the stack; the wait is bounded for a callback of the read dispatch too, and the link that
 *    callback ended keeps the cause it was dropped with through an attempt that fails before its teardown; where the
 *    rule stops: the callback of a query refused at once, under which a connect() goes through. The
 *    queue does not advance under a completion callback (a ReadyForQuery no query asked for, read under the refusal's
 *    callback and under a then() run from its call), and the answer of the query in flight, read under a drained
 *    callback of disconnect(), finds no command.
 *  - the error a callback was handed is a value of its own -- the client's refusal and the fluent
 *    `.error()` handed error() itself, which the callback's disconnect() rewrote under it.
 *  - SCRAM-SHA-256-PLUS offered on a TLS link that gives no end-point hash -- a server certificate
 *    whose signature digest cannot be computed, made here; the premise asserted: a peer certificate, an empty hash --
 *    is a refusal, with SCRAM-SHA-256 beside it or alone, on a transport the test negotiated and on the client's own
 *    default link, and behind an Ed25519 certificate -- a signature with no digest of its own, for which no end-point
 *    hash is defined: the cause an operator meets with nobody in the way; the rows around it: "p=tls-server-end-point"
 *    on a link that gives the hash, "y" where the server offers no -PLUS, "n" on a cleartext link.
 *  - "by client" is the last word of a disconnect() once its drain is over -- a
 *    drained failure callback that submits again (from an error callback of the read dispatch, outside any callback),
 *    a fluent `.then()` that disconnects then throws --, and the server's FATAL read under a callback stays through
 *    that drain; a disconnect() while a secure database's transport is being made reads "by client" -- on a first
 *    connect() and on one that follows a failed connect(), whose error it does not keep --, between two attempts of a
 *    run it keeps the last attempt's error (an attempt the server failed, an attempt that never had a link); a
 *    disconnect() from a fluent `.then()` / `.error()` callback and from the handshake hook follows the rule, and from
 *    the hook after a FATAL answered its query it keeps the FATAL.
 *  - the run's back-off: what supersedes a run that waits between two attempts lets that wait go -- a
 *    disconnect() (connect_with_retry() answers at the caller's next pass; a reconnection run leaves no coroutine
 *    parked), the connection's destruction --, and a run whose awaiting coroutine is destroyed while it waits leaves
 *    the connection by itself.
 *  - a disconnect() names its cause before it fails anything -- a link the peer closes under
 *    one of its failure callbacks is the client's end, a connect() begun under one comes up when the disconnect() is
 *    over --; a lost link has the last word after its own drain (the server's FATAL, the loss), except where a
 *    connect() began or a reconnection run wrote error(); a connect() superseded while its transport is being made
 *    answers at the next pass (the backend of those cases holds its end); prepare_reconnect() does nothing under a
 *    completion callback nor while a link is installed; a refusal callback that throws leaves the queue going; a
 *    wait that expires inside a reconnection run, an adoption begun under a callback, and the deadline's last look
 *    for an attempt and for an adoption.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <clocale>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef QB_HAS_SSL
#include <cstring>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

#include <gtest/gtest.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>

#include <qbm/pgsql/pgsql.h>

#include <gtest/gtest-spi.h>
#include "../../shared/pg_fake_backend.h"
#include "../../shared/pg_fake_tls.h"
#include "../../shared/pg_integration_fixture.hpp"
#include "../../shared/pg_pump.hpp"
#include "../../shared/pg_test_main.h"
#include "qb_test_global_allocation.h" // qb's tests/shared: the twenty global allocation forms, replaced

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

/// An authentication request: its code, then what follows it.
std::vector<std::uint8_t>
authentication(std::uint32_t code, std::vector<std::uint8_t> const &rest = {}) {
    std::vector<std::uint8_t> body;
    put_i32(body, code);
    body.insert(body.end(), rest.begin(), rest.end());
    return backend_msg('R', body);
}

std::vector<std::uint8_t>
authentication_ok() {
    return authentication(0);
}

/// AuthenticationSASL (10): the mechanisms the server offers, each NUL-terminated, then an empty one.
std::vector<std::uint8_t>
authentication_sasl(std::vector<std::string> const &mechanisms) {
    std::vector<std::uint8_t> rest;
    for (auto const &m : mechanisms) {
        rest.insert(rest.end(), m.begin(), m.end());
        rest.push_back(0);
    }
    rest.push_back(0);
    return authentication(10, rest);
}

/// AuthenticationSASLContinue (11) carrying `data`.
std::vector<std::uint8_t>
authentication_sasl_continue(std::string const &data) {
    std::vector<std::uint8_t> rest(data.begin(), data.end());
    rest.push_back(0);
    return authentication(11, rest);
}

std::vector<std::uint8_t>
ready_for_query() {
    return backend_msg('Z', {'I'});
}

/// A NotificationResponse on `channel`: the backend's pid, the channel, an empty payload.
std::vector<std::uint8_t>
notification(std::string const &channel) {
    std::vector<std::uint8_t> body;
    put_i32(body, 1);
    body.insert(body.end(), channel.begin(), channel.end());
    body.push_back(0);
    body.push_back(0);
    return backend_msg('A', body);
}

/// A NoticeResponse: an ErrorResponse's fields under the notice's type.
std::vector<std::uint8_t>
notice_response(std::string const &message) {
    auto bytes  = error_response("NOTICE", "00000", message);
    bytes.at(0) = static_cast<std::uint8_t>('N');
    return bytes;
}

std::vector<std::uint8_t>
command_complete(std::string const &tag) {
    std::vector<std::uint8_t> body(tag.begin(), tag.end());
    body.push_back(0);
    return backend_msg('C', body);
}

/// Several messages in one send: the client reads them in one read, one dispatch.
std::vector<std::uint8_t>
together(std::initializer_list<std::vector<std::uint8_t>> parts) {
    std::vector<std::uint8_t> out;
    for (auto const &p : parts)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

/// One step of a scripted connection, after the StartupMessage was read: send a message, read one message of a type
/// (a simple query by default), read until the client closes the link, or wait until the case releases the backend
/// (`Backend::release()`). The backend closes the link after the last step. `may_not_start`, a script's first step,
/// is no step of the session: it says the client may close this connection before any StartupMessage.
struct Step {
    enum class Kind { send, query, until_closed, until_released, may_not_start } kind;
    std::vector<std::uint8_t> bytes{};
    char                      tag = 'Q';
};

Step
say(std::vector<std::uint8_t> message) {
    return Step{Step::Kind::send, std::move(message)};
}

Step
read_query() {
    return Step{Step::Kind::query, {}, 'Q'};
}

/// One message of type `tag` from the client (a SASLInitialResponse is a 'p').
Step
read_message(char tag) {
    return Step{Step::Kind::query, {}, tag};
}

Step
read_until_closed() {
    return Step{Step::Kind::until_closed, {}};
}

/// Hold the link until the case calls `Backend::release()` (5 s at most), then go on.
Step
until_released() {
    return Step{Step::Kind::until_released, {}};
}

using Script = std::vector<Step>;

/// `session`, on a connection the client may close before any StartupMessage -- an attempt that was not allowed to
/// install its link: the backend then counts it (`Backend::unstarted()`) and goes on to the next script.
Script
may_not_start(Script session) {
    session.insert(session.begin(), Step{Step::Kind::may_not_start, {}});
    return session;
}

const Script      kTooManyForRole = {say(authentication_ok()), say(fatal("53300", "too many connections for role \"test\""))};
const std::string kAdminText      = "terminating connection due to administrator command";
const std::string kAdminError     = kAdminText + " (SQLSTATE 57P01)";

/// A ready session the backend holds until the client closes it; and one that answers a query first.
const Script kHeldSession      = {say(authentication_ok()), say(ready_for_query()), read_until_closed()};
const Script kAnsweringSession = {
    say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})),
    read_until_closed()
};

/// What an attempt reads when its link could not be installed within its deadline (qbm-pgsql's words).
const std::string kCallbackHeld = "connection timeout: a completion callback of this connection had not returned at the attempt's deadline";
const std::string kTeardownHeld = "connection timeout: the last link's teardown was not over at the attempt's deadline";

/// The deadline the cases that wait one out give their attempts (`connect_timeout`).
constexpr auto kShortDeadline = 300ms;
/// The deadline of the two "last look" cases: far above any stall of the loop they run before the thread sleeps past it.
constexpr auto kLastLookDeadline = 2s;

/// How long the backend waits for the client's FIRST connection: as long as the longest deadline a case gives its client
/// (a plain connect()'s 10 s), so a client thread that starts late never ends the play before it began.
constexpr auto kFirstAcceptWait = 10s;

/// The factor a case's waits are scaled by, by the sanitizer built into this binary: not its slowdown, a floor with its
/// margin. Measured on AFailedCommitThatEndedItsBlockEndsNoOtherUnitsBlock, four rows, on an arm64 macOS machine up to a
/// load average of 38: Release 0.24-0.55 s, AddressSanitizer 3.7-9.1 s, ThreadSanitizer 8.0-12.6 s -- the slowest row
/// 0.14 s, 2.3 s and 3.2 s: the sanitizers run such a case about 16 and 23 times slower. With these factors a wait's
/// bound (`kAnswerWait`: 5 s, 40 s, 50 s) is 35, 17 and 15 times that slowest row. gcc and MSVC say which sanitizer is
/// built in with `__SANITIZE_*__`, clang with `__has_feature`.
#if defined(__SANITIZE_THREAD__)
constexpr int kSanitizerSlowdown = 10;
#elif defined(__SANITIZE_ADDRESS__)
constexpr int kSanitizerSlowdown = 8;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
constexpr int kSanitizerSlowdown = 10;
#elif __has_feature(address_sanitizer)
constexpr int kSanitizerSlowdown = 8;
#else
constexpr int kSanitizerSlowdown = 1;
#endif
#else
constexpr int kSanitizerSlowdown = 1;
#endif
/// How long a case waits for the responder's answer and for the units it spawned to be told theirs: the suite's 5 s
/// (`pump_until`'s own), times that factor -- a bound, never a duration: the wait ends as soon as they are told. The
/// binary's ctest TIMEOUT leaves room for such waits (tests/CMakeLists.txt).
constexpr auto kAnswerWait = 5s * kSanitizerSlowdown;

/// A loopback listener and the thread that plays the server: one connection per script, in order. The first connection
/// is waited for `kFirstAcceptWait`; a later one that does not come within `later_accept_wait` ends the play
/// (`scripted()` false) -- a case that expects no second connection bounds that wait short.
class Backend {
public:
    explicit Backend(std::vector<Script> scripts, qb::duration later_accept_wait = 5s)
        : _scripts(std::move(scripts))
        , _accept_wait(later_accept_wait) {
        _listening = _listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done;
        if (!_listening)
            return;
        _port   = _listener.local_endpoint().port();
        _dsn    = "tcp://test:test@127.0.0.1:" + std::to_string(_port) + "[test]";
        _thread = std::thread([this] {
            serve();
            _ended = true;
        }); // the listener is the thread's from here until join()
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
    [[nodiscard]] std::uint16_t
    port() const noexcept {
        return _port;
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
    /// How many connections the client closed before any StartupMessage (`may_not_start()` scripts).
    [[nodiscard]] int
    unstarted() const noexcept {
        return _unstarted.load();
    }
    /// How many messages the `read_query()` / `read_message()` steps read: what the client had sent by now.
    [[nodiscard]] int
    queries() const noexcept {
        return _queries.load();
    }
    /// The body of the last message those steps read; read it after join().
    [[nodiscard]] std::string const &
    last_message() const noexcept {
        return _last;
    }
    /// Ends an `until_released()` step.
    void
    release() noexcept {
        _released = true;
    }
    /// The play is over: every script ran or one stopped (a client's close the backend waits for needs the client's
    /// loop to pass -- pump until this holds before join()).
    [[nodiscard]] bool
    ended() const noexcept {
        return _ended.load();
    }

private:
    void
    serve() {
        bool first = true;
        for (auto const &script : _scripts) {
            const qb::duration wait = std::exchange(first, false) ? qb::duration{kFirstAcceptWait} : _accept_wait;
            if (qb::io::socket::handle_read_ready(_listener.native_handle(), wait) <= 0) {
                _scripted = false;
                return;
            }
            qb::io::tcp::socket peer;
            if (_listener.accept(peer) != qb::io::SocketStatus::Done) {
                _scripted = false;
                return;
            }
            std::vector<std::uint8_t> startup;
            const bool                optional = !script.empty() && script.front().kind == Step::Kind::may_not_start;
            if (optional && qb::io::socket::handle_read_ready(peer.native_handle(), 5s) <= 0) {
                _scripted = false; // neither closed nor started
                return;
            }
            if (!read_startup(peer, startup)) {
                if (!optional) {
                    _scripted = false;
                    return;
                }
                ++_unstarted; // the client closed it: no session was begun on this connection
                peer.disconnect();
                continue;
            }
            ++_startups;
            for (auto const &step : script) {
                bool done = true;
                switch (step.kind) {
                    case Step::Kind::send:
                        done = send_all(peer, step.bytes);
                        break;
                    case Step::Kind::query: {
                        std::vector<std::uint8_t> body;
                        done = read_typed(peer, step.tag, body);
                        if (done) {
                            _last.assign(body.begin(), body.end());
                            ++_queries;
                        }
                        break;
                    }
                    case Step::Kind::until_closed: {
                        auto outcome = read_one(peer, 5s);
                        while (outcome == peer_read_outcome::data)
                            outcome = read_one(peer, 5s);
                        done = outcome == peer_read_outcome::eof;
                        break;
                    }
                    case Step::Kind::until_released: {
                        const auto until = std::chrono::steady_clock::now() + 5s;
                        while (!_released.load() && std::chrono::steady_clock::now() < until)
                            std::this_thread::sleep_for(1ms);
                        done = _released.load();
                        break;
                    }
                    case Step::Kind::may_not_start:
                        break; // it started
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
    qb::duration          _accept_wait;
    qb::io::tcp::listener _listener;
    bool                  _listening = false;
    std::uint16_t         _port      = 0;
    std::string           _dsn;
    std::atomic<int>      _startups{0};
    std::atomic<int>      _unstarted{0};
    std::atomic<int>      _queries{0};
    std::atomic<bool>     _scripted{true};
    std::atomic<bool>     _released{false};
    std::atomic<bool>     _ended{false};
    std::string           _last;
    std::thread           _thread;
};

/// What the connection held once it ended.
struct Outcome {
    int                 startups  = 0;
    bool                scripted  = false;
    bool                connected = false;
    std::string         code;
    std::string         what;
    bool                from_server  = false;
    qb::io::down_reason reason       = qb::io::down_reason::user;
    int                 on_connected = 0;
};

Outcome
outcome_of(Backend &backend, qb::pg::tcp::database const &db, bool connected, int on_connected = 0) {
    backend.join();
    Outcome out;
    out.startups     = backend.startups();
    out.scripted     = backend.scripted();
    out.connected    = connected;
    out.code         = db.error().code;
    out.what         = db.error().what();
    out.from_server  = db.error().server_fields() != nullptr;
    out.reason       = db.down_reason();
    out.on_connected = on_connected;
    return out;
}

/// One connect() against a backend that reads the StartupMessage, runs `script`, then closes the link; `hook` the
/// handshake's, if any; on_connected counted.
Outcome
connect_through(Script const &script, qb::pg::tcp::database::handshake_hook hook = {}) {
    Backend backend({script});
    if (!backend.listening())
        return {};
    qb::pg::tcp::database db;
    int                   connected_events = 0;
    db.on_connected([&connected_events] { ++connected_events; });
    if (hook)
        db.set_handshake(std::move(hook));
    const bool connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    return outcome_of(backend, db, connected, connected_events);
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

/// connect_with_retry of two attempts, one connection of the backend each; `later_accept_wait` bounds the backend's wait
/// for every connection after the first.
Outcome
run_through(std::vector<Script> scripts, std::vector<std::string> &read_between, qb::pg::tcp::database::handshake_hook hook = {},
            qb::duration later_accept_wait = 5s) {
    Backend backend(std::move(scripts), later_accept_wait);
    if (!backend.listening())
        return {};
    qb::pg::tcp::database db;
    int                   connected_events = 0;
    db.on_connected([&connected_events] { ++connected_events; });
    if (hook)
        db.set_handshake(std::move(hook));
    const bool connected = qb::io::async::run_sync(db.connect_with_retry(backend.dsn(), two_attempts(db, read_between)));
    return outcome_of(backend, db, connected, connected_events);
}

/// A hook whose only query is answered by the server -- or failed by the link's loss --, and which returns true
/// whatever the reply says (best-effort session setup: `(void) co_await hs.execute("SET ..."); co_return true;`).
qb::io::async::task<bool>
one_query(qb::pg::handshake_session &hs) {
    (void) co_await hs.execute("SELECT 2");
    co_return true;
}

/// The same, returning what the reply says: its ok().
qb::io::async::task<bool>
one_query_judged(qb::pg::handshake_session &hs) {
    auto r = co_await hs.execute("SELECT 2");
    co_return r.ok();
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

/// A hook that counts its runs and accepts the session.
qb::io::async::task<bool>
counted_hook(qb::pg::handshake_session &, int *runs) {
    ++*runs;
    co_return true;
}

/// connect() in a coroutine: whether it answered, and what.
qb::io::async::task<void>
connect_in_a_coroutine(qb::pg::tcp::database &db, std::string dsn, bool *answered, bool *ok) {
    *ok       = co_await db.connect(dsn);
    *answered = true;
}

/// What a connect awaited in a coroutine said. Shared with the coroutine: one that answers after its case has left --
/// a case that failed -- writes into nothing that is gone.
struct Said {
    bool answered = false;
    bool ok       = false;
};

/// connect(dsn) in a coroutine. A template -- a plain and a secure database --, so it awaits into a local: g++ 14 does
/// not type an awaited expression used inside another one there.
template <typename Database>
qb::io::async::task<void>
connect_in_a_coroutine(Database &db, std::string dsn, std::shared_ptr<Said> said) {
    const bool ok  = co_await db.connect(dsn);
    said->ok       = ok;
    said->answered = true;
}

/// connect_with_retry() in a coroutine.
qb::io::async::task<void>
run_in_a_coroutine(qb::pg::tcp::database &db, std::string dsn, qb::pg::RetryPolicy policy, std::shared_ptr<Said> said) {
    said->ok       = co_await db.connect_with_retry(dsn, std::move(policy));
    said->answered = true;
}

/// What a hook that waits did: it began; it went on after its wait; its frame was destroyed.
struct HookTrace {
    bool began     = false;
    bool resumed   = false;
    bool destroyed = false;
};

/// Says so when the frame that holds it is destroyed.
struct FrameEnd {
    std::shared_ptr<HookTrace> trace;
    ~FrameEnd() {
        trace->destroyed = true;
    }
};

/// A hook that waits on a timer -- not on its own session -- then accepts.
qb::io::async::task<bool>
sleeping_hook(std::shared_ptr<HookTrace> trace, qb::duration nap) {
    const FrameEnd end{trace};
    trace->began = true;
    co_await qb::io::async::sleep(nap);
    trace->resumed = true;
    co_return true;
}

enum class HookWaits { timer, own_query, another_connection };

/// A hook that waits on a timer, on a query of its own session, or on the connect() of another connection.
qb::io::async::task<bool>
waiting_hook(std::shared_ptr<HookTrace> trace, HookWaits on, qb::pg::handshake_session *hs, qb::pg::tcp::database *elsewhere, std::string dsn) {
    const FrameEnd end{trace};
    trace->began = true;
    if (on == HookWaits::timer) {
        co_await qb::io::async::sleep(3s);
    } else if (on == HookWaits::own_query) {
        (void) co_await hs->execute("SELECT 0");
    } else {
        const bool up = co_await elsewhere->connect(dsn);
        (void) up;
    }
    trace->resumed = true;
    co_return true;
}

/// A hook whose one query the case leaves unanswered: `reply` is what that query was failed with (or "ok"), then it accepts.
qb::io::async::task<bool>
replying_hook(std::shared_ptr<HookTrace> trace, qb::pg::handshake_session &hs, std::string *reply) {
    const FrameEnd end{trace};
    trace->began   = true;
    auto r         = co_await hs.execute("SELECT 0");
    *reply         = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    trace->resumed = true;
    co_return true;
}

/// A wait the case ends by hand, as qb-core ends an `ask`: whoever holds the handle resumes the frame INLINE.
struct Parked {
    std::coroutine_handle<> frame{};

    [[nodiscard]] bool
    await_ready() const noexcept {
        return false;
    }
    void
    await_suspend(std::coroutine_handle<> h) noexcept {
        frame = h;
    }
    void
    await_resume() const noexcept {}
};

/// What the pumping hook and its case share, kept OUTSIDE the hook's frame: on the red side that frame is destroyed
/// under its own body, and nothing it holds -- its parameters included -- may be read after its pumps.
struct PumpingShared {
    HookTrace             *trace       = nullptr;
    Parked                *parked      = nullptr;
    qb::pg::tcp::database *db          = nullptr;
    bool                   alive_after = false;
};
PumpingShared pumping_shared;

/// A hook that waits as on an actor's answer, then ends its own attempt and runs the loop from its body -- the
/// handshake it belongs to is resumed there, under it --, lets a millisecond pass and runs the loop again, then waits
/// elsewhere. After its pumps it reads `pumping_shared` alone; a frame destroyed under it suspends where it is, the
/// suspension's own bookkeeping written into the pool's block as any continuation of a destroyed body would.
qb::io::async::task<bool>
pumping_hook(std::shared_ptr<HookTrace> trace) {
    const FrameEnd end{std::move(trace)};
    pumping_shared.trace->began = true;
    co_await *pumping_shared.parked;
    pumping_shared.db->disconnect();
    qb::io::async::run(EVRUN_NOWAIT);
    std::this_thread::sleep_for(5ms);
    qb::io::async::run(EVRUN_NOWAIT);
    pumping_shared.alive_after = !pumping_shared.trace->destroyed;
    if (!pumping_shared.alive_after)
        co_await std::suspend_always{};
    pumping_shared.trace->resumed = true;
    co_await qb::io::async::sleep(3s);
    co_return true;
}

/// Counts the frames of one hook alive at once (`alive`), and the most seen (`most`); waits 20 ms, then 3 s.
struct HookCount {
    int *alive;
    ~HookCount() {
        --*alive;
    }
};
qb::io::async::task<bool>
counting_hook(int *alive, int *most) {
    ++*alive;
    *most = std::max(*most, *alive);
    const HookCount count{alive};
    co_await qb::io::async::sleep(20ms);
    co_await qb::io::async::sleep(3s);
    co_return true;
}

/// A hook that disconnects the connection once its query was answered (`reply`: what the answer said), then accepts.
qb::io::async::task<bool>
disconnecting_hook(qb::pg::handshake_session &hs, qb::pg::tcp::database *db, std::string *reply) {
    auto r = co_await hs.execute("SELECT 0");
    *reply = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    db->disconnect();
    co_return true;
}

/// connect() in a coroutine, with the options the connection holds: its `connect_timeout` stays the one it was given.
qb::io::async::task<void>
connect_again_in_a_coroutine(qb::pg::tcp::database &db, std::shared_ptr<Said> said) {
    said->ok       = co_await db.connect();
    said->answered = true;
}

/// An awaiter made elsewhere -- an adoption, connect(dsn, transport), made while the connection still held its options
/// -- awaited in a coroutine. A template, so it awaits into a local (see connect_in_a_coroutine()).
template <typename Awaiter>
qb::io::async::task<void>
await_in_a_coroutine(Awaiter awaiter, std::shared_ptr<Said> said) {
    const auto answer = co_await std::move(awaiter);
    said->ok          = static_cast<bool>(answer);
    said->answered    = true;
}

/// The backend's options with `connect_timeout` set: the deadline of every attempt of a connect() that names none.
qb::pg::connection_options
with_deadline(Backend const &backend, qb::duration deadline) {
    auto options            = qb::pg::connection_options::parse(backend.dsn());
    options.connect_timeout = deadline;
    return options;
}

/// One "SELECT 0" on the connection: 1 answered, -1 failed (`why` its error), 0 neither within 10 s.
int
answer_of(qb::pg::tcp::database &db, std::string *why = nullptr) {
    auto outcome = std::make_shared<int>(0);
    auto error   = std::make_shared<std::string>();
    db.execute(
        "SELECT 0", [outcome](qb::pg::transaction &, qb::pg::results) { *outcome = 1; },
        [outcome, error](qb::pg::error::db_error const &e) {
            *outcome = -1;
            *error   = e.what();
        });
    (void) qb::pg::test::pump_until([&outcome] { return *outcome != 0; }, 10s);
    if (why)
        *why = *error;
    return *outcome;
}

/// A port nobody listens on -- one that was free a moment ago --, 0 when none could be had; and its DSN.
std::uint16_t
a_port_nobody_listens_on() {
    qb::io::tcp::listener gone;
    if (gone.listen_v4(0, "127.0.0.1") != qb::io::SocketStatus::Done)
        return 0;
    const std::uint16_t port = gone.local_endpoint().port();
    gone.disconnect();
    return port;
}

std::string
dsn_of(std::uint16_t port) {
    return "tcp://test:test@127.0.0.1:" + std::to_string(port) + "[test]";
}

/// The frames the thread's scheduler holds once what an earlier case left queued has run -- a connection destroyed at a
/// case's end queues the frames it lets go, and that case runs no pass after it --: a baseline to compare with.
std::size_t
quiet_frames() {
    qb::io::async::run(EVRUN_NOWAIT);
    return qb::io::async::coro_scheduler().active_count();
}

/// Whether a coroutine of this thread is parked in a connection's wait for a link it may install (`link_free_awaiter`).
/// The thread's suspensions must be recorded: see ThreadSuspensions.
bool
a_frame_waits_for_a_link() {
    for (auto const &parked : qb::io::async::coro_scheduler().dump())
        if (parked.kind != nullptr && std::string_view{parked.kind} == "pgsql link wait")
            return true;
    return false;
}

/// Records the thread's suspensions for the length of a case (`on`: the record could be made), then leaves the
/// thread's tracking as it found it.
struct ThreadSuspensions {
    bool was = false;
    bool on  = false;
    ThreadSuspensions()
        : was(qb::io::async::CoroutineScheduler::suspension_tracking())
        , on(qb::io::async::coro_scheduler().set_suspension_tracking(true)) {}
    ThreadSuspensions(ThreadSuspensions const &)            = delete;
    ThreadSuspensions &operator=(ThreadSuspensions const &) = delete;
    ~ThreadSuspensions() {
        (void) qb::io::async::coro_scheduler().set_suspension_tracking(was);
    }
};

/// What on_disconnected and on_down read in error(), and the reasons each got.
struct Watched {
    std::string                      at_disconnected;
    std::string                      code_at_disconnected;
    bool                             fields_at_disconnected = false;
    std::vector<qb::io::down_reason> disconnects;
    std::string                      at_down;
    std::vector<qb::io::down_reason> downs;

    void
    watch(qb::pg::tcp::database &db) {
        db.on_disconnected([this, &db](qb::io::down_reason r) {
            at_disconnected        = db.error().what();
            code_at_disconnected   = db.error().code;
            fields_at_disconnected = db.error().server_fields() != nullptr;
            disconnects.push_back(r);
        });
        db.on_down([this, &db](qb::io::down_reason r) {
            at_down = db.error().what();
            downs.push_back(r);
        });
    }
};

#ifdef QB_HAS_SSL
/// A self-signed certificate and its key, made once: the server's on the TLS links of this suite. RSA signed with
/// SHA-256, or Ed25519 -- a signature that has no digest of its own.
struct TestIdentity {
    enum class Signed { rsa_sha256, ed25519 };

    X509     *certificate = nullptr;
    EVP_PKEY *key         = nullptr;

    explicit TestIdentity(Signed how = Signed::rsa_sha256) {
        key             = how == Signed::ed25519 ? EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519") : EVP_RSA_gen(2048);
        certificate     = X509_new();
        X509_NAME *name = X509_NAME_new();
        const bool made =
            key && certificate && name && ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1) == 1
            && X509_gmtime_adj(X509_getm_notBefore(certificate), -3600) != nullptr
            && X509_gmtime_adj(X509_getm_notAfter(certificate), 3600) != nullptr && X509_set_pubkey(certificate, key) == 1
            && X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("localhost"), -1, -1, 0) == 1
            && X509_set_subject_name(certificate, name) == 1 && X509_set_issuer_name(certificate, name) == 1
            && X509_sign(certificate, key, how == Signed::ed25519 ? nullptr : EVP_sha256()) > 0;
        X509_NAME_free(name);
        if (!made) {
            X509_free(certificate);
            certificate = nullptr;
        }
    }
    TestIdentity(TestIdentity const &)            = delete;
    TestIdentity &operator=(TestIdentity const &) = delete;
    ~TestIdentity() {
        X509_free(certificate);
        EVP_PKEY_free(key);
    }
};

/// Whether the server's certificate lets qb-io compute the TLS end-point hash.
enum class EndPointHash { computable, not_computable, no_digest };

/// A server TLS context presenting the suite's certificate. `no_digest`: the suite's Ed25519 certificate, as a
/// PostgreSQL server may be given one -- its signature has no digest of its own, so RFC 5929 defines no end-point hash
/// for it and qb-io's tls_server_end_point() is empty. `not_computable`: the RSA certificate with its two
/// signatureAlgorithm OIDs -- the certificate's and its TBS's, sha256WithRSAEncryption (1.2.840.113549.1.1.11) --
/// rewritten in the DER to md2WithRSAEncryption (1.2.840.113549.1.1.2). It still parses and its signature no longer
/// verifies; the digest its signature names is one OpenSSL has no method for, so qb-io's tls_server_end_point() is
/// empty WITH a peer certificate -- what anyone who answers the TLS handshake can present to a client that does not
/// verify the certificate, the client's default. No cipher-suite family is needed: an OpenSSL server presents it at
/// its default security level and an unverifying client completes the handshake over it (measured: OpenSSL 4.1.0, TLS
/// 1.3). Falsy when this OpenSSL does not take it.
qb::io::ssl::Context
server_tls(EndPointHash hash) {
    static const TestIdentity rsa;
    static const TestIdentity ed25519{TestIdentity::Signed::ed25519};
    const TestIdentity       &identity = hash == EndPointHash::no_digest ? ed25519 : rsa;
    if (identity.certificate == nullptr)
        return {};
    X509 *presented = nullptr;
    if (hash != EndPointHash::not_computable) {
        presented = X509_dup(identity.certificate);
    } else {
        static const unsigned char sha256_with_rsa[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b};
        unsigned char             *der               = nullptr;
        const int                  size              = i2d_X509(identity.certificate, &der);
        int                        rewritten         = 0;
        for (int i = 0; size > 0 && i + static_cast<int>(sizeof sha256_with_rsa) <= size; ++i) {
            if (std::memcmp(der + i, sha256_with_rsa, sizeof sha256_with_rsa) == 0) {
                der[i + static_cast<int>(sizeof sha256_with_rsa) - 1] = 0x02; // ...1.1.2: md2WithRSAEncryption
                ++rewritten;
            }
        }
        const unsigned char *from = der;
        if (rewritten == 2)
            presented = d2i_X509(nullptr, &from, size);
        OPENSSL_free(der);
    }
    SSL_CTX   *ctx   = presented ? SSL_CTX_new(TLS_server_method()) : nullptr;
    const bool taken = ctx && SSL_CTX_use_certificate(ctx, presented) == 1 && SSL_CTX_use_PrivateKey(ctx, identity.key) == 1;
    X509_free(presented);
    if (!taken) {
        SSL_CTX_free(ctx);
        return {};
    }
    return qb::io::ssl::Context::adopt(ctx);
}

/// Read until the peer closes the TLS link (true) or 5 s pass (false).
bool
tls_read_until_closed(qb::io::tcp::ssl::socket &session) {
    const auto   deadline = std::chrono::steady_clock::now() + 5s;
    std::uint8_t sink[256];
    for (;;) {
        const int n = session.read(sink, sizeof sink);
        if (n < 0)
            return true;
        if (n == 0 && !wait_tls_io(session, deadline))
            return false;
    }
}

/// A backend on one TLS link, its certificate `tls`'s: it negotiates PostgreSQL's TLS, reads the StartupMessage, offers
/// `mechanisms` (AuthenticationSASL), then reads the client's SASLInitialResponse -- its mechanism and its first
/// message kept -- and closes the link; or, when the client sends none, sees it close the link. What TLS said of a
/// handshake that did not complete is kept: its side's reason, the client's alert among them.
class TlsSaslBackend {
public:
    TlsSaslBackend(std::vector<std::string> mechanisms, qb::io::ssl::Context tls)
        : _mechanisms(std::move(mechanisms))
        , _tls(std::move(tls)) {
        _listening = _tls.ok() && _listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done;
        if (!_listening)
            return;
        _port   = _listener.local_endpoint().port();
        _thread = std::thread([this] {
            qb::io::tcp::ssl::socket session;
            serve(session);
            session.disconnect(); // the backend closes the link after the last step
            _ended = true;
        });
    }
    TlsSaslBackend(TlsSaslBackend const &)            = delete;
    TlsSaslBackend &operator=(TlsSaslBackend const &) = delete;
    ~TlsSaslBackend() {
        join();
    }

    [[nodiscard]] bool
    listening() const noexcept {
        return _listening;
    }
    [[nodiscard]] std::uint16_t
    port() const noexcept {
        return _port;
    }
    /// The link is over (pump the client's loop until it holds: its close goes out from there).
    [[nodiscard]] bool
    ended() const noexcept {
        return _ended.load();
    }
    /// Waits for the thread; what it saw is read after.
    void
    join() {
        if (_thread.joinable())
            _thread.join();
        if (std::exchange(_listening, false))
            _listener.disconnect();
    }
    [[nodiscard]] bool
    answered() const noexcept {
        return _answered;
    }
    [[nodiscard]] bool
    closed_by_client() const noexcept {
        return _closed_by_client;
    }
    [[nodiscard]] std::string const &
    mechanism() const noexcept {
        return _mechanism;
    }
    [[nodiscard]] std::string const &
    first_message() const noexcept {
        return _first_message;
    }
    [[nodiscard]] bool
    handshake_completed() const noexcept {
        return _handshake_completed;
    }
    /// OpenSSL's reason (SSL_R_...) for the handshake that did not complete, and its words.
    [[nodiscard]] int
    tls_reason() const noexcept {
        return _tls_reason;
    }
    [[nodiscard]] std::string const &
    tls_words() const noexcept {
        return _tls_words;
    }

private:
    void
    serve(qb::io::tcp::ssl::socket &session) {
        _handshake_completed = accept_postgres_tls(_listener, _tls, session);
        if (!_handshake_completed) {
            _tls_reason = ERR_GET_REASON(static_cast<unsigned long>(static_cast<unsigned int>(session.tls_failure().value())));
            _tls_words  = session.tls_failure_message();
            return;
        }
        std::uint8_t length[4];
        if (!tls_recv_exact(session, length, sizeof length) || get_i32(length) < 8u || get_i32(length) > 65536u)
            return;
        std::vector<std::uint8_t> startup(get_i32(length) - 4u);
        if (!tls_recv_exact(session, startup.data(), startup.size()) || !tls_send_all(session, authentication_sasl(_mechanisms)))
            return;
        std::uint8_t tag = 0;
        if (!tls_recv_exact(session, &tag, 1)) {
            _closed_by_client = tls_read_until_closed(session);
            return;
        }
        std::uint8_t size[4];
        if (tag != 'p' || !tls_recv_exact(session, size, sizeof size) || get_i32(size) < 4u || get_i32(size) > 65536u)
            return;
        std::vector<std::uint8_t> body(get_i32(size) - 4u);
        if (!tls_recv_exact(session, body.data(), body.size()))
            return;
        // SASLInitialResponse: the mechanism, NUL-terminated; the first message's length (int32); the first message.
        const auto nul = std::find(body.begin(), body.end(), std::uint8_t{0});
        if (nul == body.end() || body.end() - nul < 5)
            return;
        _mechanism.assign(body.begin(), nul);
        _first_message.assign(nul + 5, body.end());
        _answered = true;
    }

    std::vector<std::string> _mechanisms;
    qb::io::ssl::Context     _tls;
    qb::io::tcp::listener    _listener;
    bool                     _handshake_completed = false;
    int                      _tls_reason          = 0;
    std::string              _tls_words;
    bool                     _listening        = false;
    std::uint16_t            _port             = 0;
    bool                     _answered         = false;
    bool                     _closed_by_client = false;
    std::string              _mechanism;
    std::string              _first_message;
    std::atomic<bool>        _ended{false};
    std::thread              _thread;
};

/// What connect() over such a link gave: whether the test's TLS negotiation ran, what the link gives the client -- a
/// peer certificate, an end-point hash (the cases' premises) --, whether the connection became ready.
struct TlsConnect {
    bool negotiated       = false;
    bool peer_certificate = false;
    bool end_point_hash   = false;
    bool connected        = false;
    bool backend_ended    = false;
};

/// connect() of a secure database through a transport whose TLS negotiation the test ran against `backend`, with the
/// TLS context the database makes from its default options: the client's, verification off.
TlsConnect
connect_over_tls(TlsSaslBackend &backend, qb::pg::tcp::ssl::database &db) {
    TlsConnect          out;
    auto                client_tls = qb::io::ssl::Context::client();
    qb::io::tcp::socket plain;
    client_tls.verify(qb::io::ssl::VerifyMode::none);
    if (!client_tls.ok() || plain.connect_v4("127.0.0.1", backend.port()) != 0)
        return out;
    qb::io::tcp::ssl::socket negotiated;
    if (!negotiate_postgres_tls(plain, client_tls, negotiated))
        return out;
    out.negotiated        = true;
    out.peer_certificate  = SSL_get0_peer_certificate(negotiated.ssl_handle()) != nullptr;
    out.end_point_hash    = !negotiated.tls_server_end_point().empty();
    const std::string dsn = "tcp://test:test@127.0.0.1:" + std::to_string(backend.port()) + "[test]";
    out.connected         = static_cast<bool>(qb::io::async::run_sync(db.connect(dsn, std::move(negotiated))));
    out.backend_ended     = qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s);
    return out;
}

/// The refusal of SCRAM-SHA-256-PLUS offered on a TLS link that gives no end-point hash (qbm-pgsql's words).
const std::string kNoEndPointHash =
    "the server offers SCRAM-SHA-256-PLUS, which needs the TLS end-point hash, and this link gives none: no server "
    "certificate, a certificate whose signature has no digest of its own (Ed25519 is the common case), or one whose digest "
    "cannot be computed";
#endif // QB_HAS_SSL

/// A notify consumer whose `on_pg_notify_down` awaits a statement on its own connection, refused there.
struct AwaitingConsumer : qb::pg::detail::notify_consumer<qb::io::transport::tcp, AwaitingConsumer> {
    std::string refused;
    void
    deliver_pg_notify(qb::pg::notification &&) {}
    void
    on_pg_notify_down() {
        auto st = this->execute("SELECT 9", qb::pg::discard_query, qb::pg::discard_error).await();
        refused = st.error().what();
    }
};

/// After a drain ended a session, the next session: what a top-level fluent `.then()` / `.error()` of a query that
/// SUCCEEDS there does. `how`: 0 a reconnection run, no hook; 1 the same, `on_connected` queues a statement; 2 the same,
/// `on_connected` awaits it; 3 no policy, `connect()` again.
struct ThenAfterADrain {
    bool then_ran  = false;
    bool error_ran = false;
    bool reached   = false;
};
ThenAfterADrain
then_after_a_drain(int how) {
    const bool hook = how == 1 || how == 2;
    Script     first{say(authentication_ok()), say(ready_for_query())};
    Script     second{say(authentication_ok()), say(ready_for_query())};
    if (hook) {
        first.push_back(read_query());
        first.push_back(say(together({command_complete("SELECT 0"), ready_for_query()})));
        second.push_back(read_query());
        second.push_back(say(together({command_complete("SELECT 0"), ready_for_query()})));
    }
    first.push_back(read_query()); // SELECT 1: the link goes under it, the drain fails it
    second.push_back(read_query());
    second.push_back(say(together({command_complete("SELECT 0"), ready_for_query()})));
    second.push_back(read_until_closed());
    Backend               backend({first, second});
    qb::pg::tcp::database db;
    int                   connected = 0;
    ThenAfterADrain       out;
    db.on_connected([&] {
        ++connected;
        if (how == 1)
            db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error);
        else if (how == 2)
            (void) db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error).await();
    });
    if (how != 3)
        db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_initial_delay(10ms).with_jitter(false));
    if (!qb::io::async::run_sync(db.connect(backend.dsn())))
        return out;
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    if (how == 3) {
        if (!qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 10s))
            return out;
        if (!qb::io::async::run_sync(db.connect(backend.dsn())))
            return out;
    } else if (!qb::pg::test::pump_until([&] { return connected == 2 && db.state() == qb::io::connection_state::ready; }, 10s)) {
        return out;
    }
    qb::pg::test::pump_for(20ms); // what the hook queued is answered
    out.reached = true;
    db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error)
        .then([&out](qb::pg::transaction &) { out.then_ran = true; })
        .error([&out](qb::pg::error::db_error const &) { out.error_ran = true; });
    (void) qb::pg::test::pump_until([&out] { return out.then_ran || out.error_ran; }, 5s);
    db.disconnect();
    (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s);
    backend.join();
    return out;
}

/// A handshake hook that submits on the connection itself -- refused while it handshakes -- and accepts the session.
qb::io::async::task<bool>
refused_push_hook(qb::pg::tcp::database *db, std::string *refused) {
    db->execute("SELECT 9", qb::pg::discard_query, [refused](qb::pg::error::db_error const &e) { *refused = e.what(); });
    co_return true;
}

/// A handshake hook whose query the server fails with an ERROR; it accepts the session all the same.
qb::io::async::task<bool>
failing_query_hook(qb::pg::handshake_session &hs) {
    auto r = co_await hs.execute("SELECT bad");
    (void) r;
    co_return true;
}

#ifndef _WIN32
/// A Unix-domain listener that plays the server, as `Backend` does on loopback TCP: one connection per script.
/// The socket lives in the temporary directory, its name ending in `suffix`, and is removed with the backend.
class UdsBackend {
public:
    explicit UdsBackend(std::vector<Script> scripts, std::string const &suffix = ".sock")
        : _scripts(std::move(scripts)) {
        static std::atomic<int> sequence{0};
        _path = std::filesystem::temp_directory_path()
                / ("qbpg-uds-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 100000000) + "-"
                   + std::to_string(sequence++) + suffix);
        std::error_code ignored;
        std::filesystem::remove(_path, ignored);
        _listening = _listener.listen_un(_path) == 0;
        if (_listening)
            _thread = std::thread([this] {
                serve();
                _ended = true;
            });
    }
    ~UdsBackend() {
        join();
    }
    void
    join() {
        if (_thread.joinable())
            _thread.join();
        if (std::exchange(_listening, false))
            _listener.disconnect();
        std::error_code ignored;
        std::filesystem::remove(_path, ignored);
    }
    [[nodiscard]] bool
    listening() const noexcept {
        return _listening;
    }
    [[nodiscard]] std::string
    dsn(std::string const &scheme = "unix") const {
        return scheme + "://test:test@" + _path.string() + "[test]";
    }
    [[nodiscard]] int
    startups() const noexcept {
        return _startups.load();
    }
    [[nodiscard]] bool
    ended() const noexcept {
        return _ended.load();
    }

private:
    void
    serve() {
        for (auto const &script : _scripts) {
            if (qb::io::socket::handle_read_ready(_listener.native_handle(), 10s) <= 0)
                return;
            qb::io::tcp::socket peer;
            if (_listener.accept(peer) != qb::io::SocketStatus::Done)
                return;
            std::vector<std::uint8_t> startup;
            if (!qb::pg::test::fake::read_startup(peer, startup))
                return;
            ++_startups;
            for (auto const &step : script) {
                bool done = true;
                switch (step.kind) {
                    case Step::Kind::send:
                        done = qb::pg::test::fake::send_all(peer, step.bytes);
                        break;
                    case Step::Kind::query: {
                        std::vector<std::uint8_t> body;
                        done = qb::pg::test::fake::read_typed(peer, step.tag, body);
                        break;
                    }
                    case Step::Kind::until_closed: {
                        auto outcome = qb::pg::test::fake::read_one(peer, 5s);
                        while (outcome == qb::pg::test::fake::peer_read_outcome::data)
                            outcome = qb::pg::test::fake::read_one(peer, 5s);
                        break;
                    }
                    default:
                        break;
                }
                if (!done)
                    break;
            }
            peer.disconnect();
        }
    }

    std::filesystem::path _path;
    std::vector<Script>   _scripts;
    qb::io::tcp::listener _listener;
    bool                  _listening = false;
    std::atomic<int>      _startups{0};
    std::atomic<bool>     _ended{false};
    std::thread           _thread;
};
#endif // !_WIN32

/// What one top-level await() of a statement the link's loss fails reports, and what it leaves.
struct AwaitSeen {
    bool                     status_ok = true;
    std::string              status_what;
    std::string              error_after;
    qb::io::connection_state state_after        = qb::io::connection_state::idle;
    bool                     failed_by_callback = false;
    std::string              handed;
};

AwaitSeen
await_one_statement_through_the_loss(qb::pg::tcp::database &db) {
    AwaitSeen seen;
    auto      st     = db.execute("SELECT 1", qb::pg::discard_query, [&seen](qb::pg::error::db_error const &e) {
                    seen.failed_by_callback = true;
                    seen.handed             = e.what();
                         }).await();
    seen.status_ok   = static_cast<bool>(st);
    seen.status_what = st.error().what();
    seen.error_after = db.error().what();
    seen.state_after = db.state();
    return seen;
}

/// A handshake hook that flushes the connection with an empty await() and records what it reported.
qb::io::async::task<bool>
flushing_hook(qb::pg::tcp::database *db, std::vector<bool> *reported) {
    reported->push_back(static_cast<bool>(db->await()));
    co_return true;
}

/// A coroutine of the same program: a statement through the coroutine API, then -- if `flush` -- a flush through the
/// fluent await(), resumed by the drain in the loss's turn.
struct Inner {
    bool        pushed = false, resumed = false, reply_ok = true, inner_ok = true;
    std::string inner_what;
};

qb::io::async::task<void>
coroutine_then_flush(qb::pg::tcp::database &db, std::shared_ptr<Inner> in, bool flush) {
    in->pushed   = true;
    auto reply   = co_await db.execute("SELECT 2");
    in->resumed  = true;
    in->reply_ok = reply.ok();
    if (flush) {
        auto flushed   = db.await(); // nothing queued
        in->inner_ok   = static_cast<bool>(flushed);
        in->inner_what = flushed.error().what();
    }
}

/// A coroutine of the same program on a live session: a statement through the coroutine API, then a statement of its own
/// awaited through the fluent await() -- which pumps while the outer await()'s statement fails.
qb::io::async::task<void>
coroutine_then_await(qb::pg::tcp::database &db, std::shared_ptr<Inner> in) {
    in->pushed   = true;
    auto reply   = co_await db.execute("SELECT 2");
    in->resumed  = true;
    in->reply_ok = reply.ok();
    auto own     = db.execute("SELECT 3", qb::pg::discard_query, qb::pg::discard_error).await();
    in->inner_ok = static_cast<bool>(own);
}

/// An await() made from main -- outside every callback -- while the handshake hook's statement is queued;
/// on_connected, or on_down ending the connect() (the backend closes the link under that statement), then runs inside
/// its pump. `destroy`: that hook destroys the connection, as the texts allow.
enum class DestroyIn { on_connected, on_down };
struct DestroySeen {
    bool        ok          = true;
    bool        owner_alive = true;
    std::string what;
    int         connected = 0, downs = 0;
};

DestroySeen
await_while_a_hook_destroys(DestroyIn where, bool destroy) {
    DestroySeen seen;
    Script      script{say(authentication_ok()), say(ready_for_query()), read_query(), until_released()};
    if (where == DestroyIn::on_connected) {
        script.push_back(say(together({command_complete("SELECT 1"), ready_for_query()})));
        script.push_back(read_until_closed());
    }
    Backend backend({script});
    EXPECT_TRUE(backend.listening());
    auto  owner = std::make_unique<qb::pg::tcp::database>();
    auto *db    = owner.get();
    db->set_handshake([](qb::pg::handshake_session &hs) { return one_query(hs); });
    db->on_connected([&owner, &seen, where, destroy] {
        ++seen.connected;
        if (destroy && where == DestroyIn::on_connected)
            owner.reset();
    });
    db->on_down([&owner, &seen, where, destroy](qb::io::down_reason) {
        ++seen.downs;
        if (destroy && where == DestroyIn::on_down)
            owner.reset();
    });
    auto said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(*db, backend.dsn(), said));
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 5s)) << "the hook's statement never left";
    backend.release();
    auto st          = db->await(); // the hook's statement is queued on the connection: it pumps
    seen.ok          = static_cast<bool>(st);
    seen.what        = st.error().what();
    seen.owner_alive = owner != nullptr;
    if (owner) {
        owner->disconnect();
        owner.reset();
    }
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 5s)) << "the connect() never answered";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
    backend.join();
    return seen;
}

/// A block's await() made from main, outside the block's callbacks: the block's node is popped and
/// destroyed by its own completion inside that await()'s pump. `fail`: the block's second statement fails (42703).
struct BlockSeen {
    bool        ok = false;
    std::string what, code, end_query;
    int         queries = 0;
};

BlockSeen
await_a_block_outside_its_callbacks(bool through_block, bool fail) {
    BlockSeen seen;
    auto      ok_rfq = [](char const *tag) {
        return say(together({command_complete(tag), ready_for_query()}));
    };
    auto const second =
        fail ? say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})) : ok_rfq("SELECT 1");
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), ok_rfq("BEGIN"), read_query(), ok_rfq("SELECT 1"), read_query(),
          second, read_query(), ok_rfq(fail ? "ROLLBACK" : "COMMIT"), read_until_closed()}});
    EXPECT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    EXPECT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    qb::pg::detail::Transaction *block = nullptr;
    db.begin([&block](qb::pg::detail::Transaction &tr) {
        block = &tr;
        tr.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&block] { return block != nullptr; }, 5s)) << "the block's callback never ran";
    if (block == nullptr)
        return seen;
    block->execute(fail ? "SELECT bad" : "SELECT 2", qb::pg::discard_query, qb::pg::discard_error);
    auto st   = through_block ? block->await() : db.await(); // from main, outside every callback of the connection
    seen.ok   = static_cast<bool>(st);
    seen.what = st.error().what();
    seen.code = st.error().code;
    (void) db.await(); // the COMMIT or the ROLLBACK
    seen.queries = backend.queries();
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
    backend.join();
    seen.end_query = backend.last_message().c_str(); // the last query read: the COMMIT or the ROLLBACK
    return seen;
}

/// A responder: plays the server for one connection, answering each simple query by a rule on its text,
/// recording every text it read (COMMIT, ROLLBACK, SAVEPOINT, RELEASE read in upper case), and can hold an answer until
/// the case calls release() (5 s at most).
struct Answer {
    enum class Kind { ok, error, close } kind = Kind::ok;
    std::string tag                           = "SELECT 0";
    std::string code                          = {};
    std::string text                          = {};
    bool        hold                          = false;
};

Answer
answer_ok(std::string tag = "SELECT 1") {
    return Answer{Answer::Kind::ok, std::move(tag), {}, {}, false};
}

Answer
answer_error(std::string code, std::string text) {
    return Answer{Answer::Kind::error, {}, std::move(code), std::move(text), false};
}

/// "bad1" -> 42703 on column bad1, "bad2" -> 42P01 on relation bad2, "bad" -> 42703, BEGIN / COMMIT / ROLLBACK -> their
/// tags, anything else -> SELECT 1.
Answer
answer_by_text(std::string const &text) {
    if (text.find("bad1") != std::string::npos)
        return answer_error("42703", "column \"bad1\" does not exist");
    if (text.find("bad2") != std::string::npos)
        return answer_error("42P01", "relation \"bad2\" does not exist");
    if (text.find("bad") != std::string::npos)
        return answer_error("42703", "column \"bad\" does not exist");
    if (text.rfind("BEGIN", 0) == 0)
        return answer_ok("BEGIN");
    if (text == "COMMIT" || text == "ROLLBACK")
        return answer_ok(text);
    return answer_ok();
}

class Responder {
public:
    using Rule = std::function<Answer(std::string const &text, int index)>;

    explicit Responder(Rule rule)
        : _rule(std::move(rule)) {
        _listening = _listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done;
        if (!_listening)
            return;
        _dsn    = "tcp://test:test@127.0.0.1:" + std::to_string(_listener.local_endpoint().port()) + "[test]";
        _thread = std::thread([this] {
            serve();
            _ended = true;
        });
    }
    ~Responder() {
        join();
    }
    void
    join() {
        _released = true;
        if (_thread.joinable())
            _thread.join();
        if (std::exchange(_listening, false))
            _listener.disconnect();
    }
    [[nodiscard]] std::string const &
    dsn() const noexcept {
        return _dsn;
    }
    [[nodiscard]] bool
    listening() const noexcept {
        return _listening;
    }
    [[nodiscard]] int
    queries() const noexcept {
        return _queries.load();
    }
    [[nodiscard]] bool
    ended() const noexcept {
        return _ended.load();
    }
    void
    release() noexcept {
        _released = true;
    }
    /// Every query text read, joined by " | ".
    [[nodiscard]] std::string
    read() const {
        std::lock_guard<std::mutex> lock(_mutex);
        std::string                 out;
        for (auto const &t : _texts)
            out += (out.empty() ? "" : " | ") + t;
        return out;
    }

private:
    void
    serve() {
        using namespace qb::pg::test::fake;
        if (qb::io::socket::handle_read_ready(_listener.native_handle(), 10s) <= 0)
            return;
        qb::io::tcp::socket peer;
        if (_listener.accept(peer) != qb::io::SocketStatus::Done)
            return;
        std::vector<std::uint8_t> startup;
        if (!read_startup(peer, startup) || !send_all(peer, together({authentication_ok(), ready_for_query()})))
            return;
        bool in_txn = false;
        for (int index = 0;; ++index) {
            std::uint8_t hdr[5];
            if (!recv_exact(peer, hdr, 5, 10s))
                break;
            const std::uint32_t len = get_i32(hdr + 1);
            if (len < 4 || len > 65536)
                break;
            std::vector<std::uint8_t> body(len - 4, 0);
            if (!body.empty() && !recv_exact(peer, body.data(), body.size(), 10s))
                break;
            if (static_cast<char>(hdr[0]) == 'X')
                break;
            if (static_cast<char>(hdr[0]) != 'Q') {
                --index;
                continue;
            }
            std::string text(body.begin(), body.end());
            while (!text.empty() && (text.back() == '\0' || text.back() == ' '))
                text.pop_back();
            for (auto const *word : {"commit", "rollback", "release", "savepoint"})
                if (text.rfind(word, 0) == 0)
                    for (auto &ch : text)
                        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            {
                std::lock_guard<std::mutex> lock(_mutex);
                _texts.push_back(text);
            }
            ++_queries;
            const Answer a = _rule(text, index);
            if (a.hold) {
                const auto until = std::chrono::steady_clock::now() + 5s;
                while (!_released.load() && std::chrono::steady_clock::now() < until)
                    std::this_thread::sleep_for(1ms);
            }
            if (a.kind == Answer::Kind::close)
                break;
            if (text.rfind("BEGIN", 0) == 0)
                in_txn = true;
            const bool ends = text == "COMMIT" || text == "ROLLBACK";
            if (ends)
                in_txn = false;
            const bool sent = a.kind == Answer::Kind::ok
                                  ? send_all(peer, together({command_complete(a.tag), ready_for_query_in(in_txn ? 'T' : 'I')}))
                                  : send_all(peer, together({error_response("ERROR", a.code, a.text), ready_for_query_in(in_txn ? 'E' : 'I')}));
            if (!sent)
                break;
        }
        peer.disconnect();
    }

    static std::vector<std::uint8_t>
    ready_for_query_in(char status) {
        return qb::pg::test::fake::backend_msg('Z', {static_cast<std::uint8_t>(status)});
    }

    Rule                     _rule;
    qb::io::tcp::listener    _listener;
    bool                     _listening = false;
    std::string              _dsn;
    std::atomic<int>         _queries{0};
    std::atomic<bool>        _released{false}, _ended{false};
    mutable std::mutex       _mutex;
    std::vector<std::string> _texts;
    std::thread              _thread;
};

std::string
shown(qb::pg::detail::Transaction::status &st) {
    return std::string(static_cast<bool>(st) ? "ok" : "FAILED") + " code='" + st.error().code + "' '" + st.error().what() + "'";
}

/// A block that FAILED -- its begin callback threw after queuing two statements, or one of its
/// statements fails, or a `.then()` chained in it throws --, awaited from main outside its callbacks (`await_it`) or
/// not. What the backend read, the block's status, what the block's error callback heard.
enum class BlockFails { begin_callback_throws, a_statement_fails, a_then_throws };
struct FailedBlockSeen {
    std::string read, status = "-", heard;
};

FailedBlockSeen
a_failed_block(BlockFails how, bool await_it) {
    FailedBlockSeen seen;
    // The block's second query is held until main has made its decision: its first statement -- or, the begin callback
    // having thrown, its ROLLBACK (the statements it queued are not sent; its End keeps it alive until that is answered)
    // -- (a statement's failure and a `.then()`'s throw happen inside the await()'s window).
    Responder backend([](std::string const &text, int index) {
        Answer a = answer_by_text(text);
        a.hold   = index == 1;
        return a;
    });
    EXPECT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    EXPECT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    qb::pg::detail::Transaction *block = nullptr;
    db.begin(
        [&block, how](qb::pg::detail::Transaction &tr) {
            block = &tr;
            if (how == BlockFails::a_then_throws)
                tr.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error).then([](qb::pg::detail::Transaction &) {
                    throw std::runtime_error("the then refused the row");
                });
            tr.execute(how == BlockFails::a_statement_fails ? "INSERT INTO t VALUES (bad)" : "INSERT INTO t VALUES (1)", qb::pg::discard_query,
                       qb::pg::discard_error);
            tr.execute("INSERT INTO t VALUES (2)", qb::pg::discard_query, qb::pg::discard_error);
            if (how == BlockFails::begin_callback_throws)
                throw std::runtime_error("validation failed: abort this block");
        },
        [&seen](qb::pg::error::db_error const &e) { seen.heard += std::string(seen.heard.empty() ? "" : " / ") + e.what(); });
    EXPECT_TRUE(qb::pg::test::pump_until([&] { return block != nullptr && backend.queries() == 2; }, 5s))
        << "the block's callback never ran, or its first statement never left";
    backend.release();
    if (await_it) {
        auto st     = block->await(); // from main, outside every callback of the connection
        seen.status = shown(st);
    }
    (void) qb::pg::test::pump_until(
        [&backend] { return backend.read().find("COMMIT") != std::string::npos || backend.read().find("ROLLBACK") != std::string::npos; }, 5s);
    (void) db.await();
    seen.read = backend.read();
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
    backend.join();
    return seen;
}

/// TxResponder: answers each simple query -- and each prepared statement executed (Parse / Describe / Bind /
/// Execute / Sync) -- as PostgreSQL's transaction state does -- BEGIN opens a block, a failure in it fails the block,
/// every later statement there answers 25P02 until COMMIT (answered ROLLBACK) or ROLLBACK; savepoints and ROLLBACK TO /
/// RELEASE are kept -- and records every text it ran (upper case). A case asks,
/// per query: hold the answer until release(), close the link, split the ERROR from its ReadyForQuery (the ReadyForQuery
/// after release()), or answer COMMIT with the tag ROLLBACK whatever the state.
struct Wish {
    bool        hold                 = false;
    bool        close                = false;
    bool        split                = false;
    bool        commit_says_rollback = false;
    std::string force_error_code     = {};                   ///< the first statement answers an ERROR with this code, whatever the state says
    std::string force_error_text     = "forced by the case"; ///< that ERROR's text
    /// That ERROR ends the block (a COMMIT that ran and failed: Z:I).
    bool error_ends_block = false;
    /// A FETCH answered with one row (a column `g`, the value 1), as a cursor's batch.
    bool one_row = false;
    /// A later statement of the string (its second) answers an ERROR with this code -- a cancel landing between two
    /// statements of one simple query.
    std::string later_error_code = {};
    /// Released, the backend answers a FATAL (57P01, as pg_terminate_backend()) and ends the link.
    bool fatal = false;
};

class TxResponder {
public:
    using Rule = std::function<Wish(std::string const &text, int index)>;

    explicit TxResponder(Rule rule = {})
        : _rule(std::move(rule)) {
        _listening = _listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done;
        if (!_listening)
            return;
        _dsn    = "tcp://test:test@127.0.0.1:" + std::to_string(_listener.local_endpoint().port()) + "[test]";
        _thread = std::thread([this] {
            serve();
            _ended = true;
        });
    }
    ~TxResponder() {
        join();
    }
    void
    join() {
        _releases = 1000;
        if (_thread.joinable())
            _thread.join();
        if (std::exchange(_listening, false))
            _listener.disconnect();
    }
    [[nodiscard]] std::string const &
    dsn() const noexcept {
        return _dsn;
    }
    [[nodiscard]] bool
    listening() const noexcept {
        return _listening;
    }
    [[nodiscard]] int
    queries() const noexcept {
        return _queries.load();
    }
    [[nodiscard]] bool
    ended() const noexcept {
        return _ended.load();
    }
    void
    release() noexcept {
        ++_releases;
    }
    [[nodiscard]] std::string
    read() const {
        std::lock_guard<std::mutex> lock(_mutex);
        std::string                 out;
        for (auto const &t : _texts)
            out += (out.empty() ? "" : " | ") + t;
        return out;
    }
    /// Whether a statement read so far contains `needle`: read()'s question without building its string, for a fact a
    /// coroutine polls once per yield (up to 65536 times in one turn of the loop).
    [[nodiscard]] bool
    saw(std::string_view needle) const {
        std::lock_guard<std::mutex> lock(_mutex);
        return std::any_of(_texts.begin(), _texts.end(), [needle](std::string const &t) { return t.find(needle) != std::string::npos; });
    }

private:
    void
    wait_release() {
        const int  want  = ++_holds;
        const auto until = std::chrono::steady_clock::now() + 8s;
        while (_releases.load() < want && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(1ms);
    }
    /// A statement without its leading and trailing blanks and its leading comments: what its keywords are read from.
    static std::string
    core_of(std::string statement) {
        auto blank = [](char ch) {
            return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
        };
        for (;;) {
            while (!statement.empty() && blank(statement.front()))
                statement.erase(0, 1);
            if (statement.rfind("--", 0) == 0) {
                const auto eol = statement.find('\n');
                statement.erase(0, eol == std::string::npos ? statement.size() : eol + 1);
            } else if (statement.rfind("/*", 0) == 0) {
                const auto end = statement.find("*/");
                statement.erase(0, end == std::string::npos ? statement.size() : end + 2);
            } else {
                break;
            }
        }
        while (!statement.empty() && blank(statement.back()))
            statement.pop_back();
        return statement;
    }
    static std::string
    name_of(std::string const &text) {
        auto e = text.find_last_not_of(" ;");
        if (e == std::string::npos)
            return {};
        auto b = text.find_last_of(' ', e);
        return text.substr(b + 1, e - b);
    }
    void
    serve() {
        using namespace qb::pg::test::fake;
        if (qb::io::socket::handle_read_ready(_listener.native_handle(), 10s) <= 0)
            return;
        qb::io::tcp::socket peer;
        if (_listener.accept(peer) != qb::io::SocketStatus::Done)
            return;
        std::vector<std::uint8_t> startup;
        if (!read_startup(peer, startup) || !send_all(peer, together({authentication_ok(), ready_for_query()})))
            return;
        int                                index  = 0;
        bool                               in_txn = false, failed = false;
        std::vector<std::string>           savepoints;
        std::set<std::string>              cursors;              // a cursor lives in its block: a COMMIT or a ROLLBACK closes it
        std::map<std::string, std::string> statements;           // the prepared statements, by name
        std::string                        bound;                // the statement the last Bind named
        std::vector<std::uint8_t>          pending;              // the extended protocol's answers, sent at Sync
        bool                               skip_to_sync = false; // an error in the extended protocol: ignored until Sync
        auto                               cstring      = [](std::vector<std::uint8_t> const &b, std::size_t &at) {
            std::string out;
            while (at < b.size() && b[at] != 0)
                out += static_cast<char>(b[at++]);
            ++at;
            return out;
        };
        auto add = [&pending](std::vector<std::uint8_t> const &m) {
            pending.insert(pending.end(), m.begin(), m.end());
        };
        for (;;) {
            std::uint8_t hdr[5];
            if (!recv_exact(peer, hdr, 5, 10s))
                break;
            const std::uint32_t len = get_i32(hdr + 1);
            if (len < 4 || len > 65536)
                break;
            std::vector<std::uint8_t> body(len - 4, 0);
            if (!body.empty() && !recv_exact(peer, body.data(), body.size(), 10s))
                break;
            const char type = static_cast<char>(hdr[0]);
            if (type == 'X')
                break;
            std::size_t at = 0;
            if (type == 'P') {
                const std::string name = cstring(body, at);
                statements[name]       = cstring(body, at);
                if (!skip_to_sync)
                    add(backend_msg('1', {}));
                continue;
            }
            if (type == 'D') {
                if (!skip_to_sync)
                    add(together({backend_msg('t', {0, 0}), backend_msg('n', {})}));
                continue;
            }
            if (type == 'B') {
                (void) cstring(body, at); // the portal
                bound = statements[cstring(body, at)];
                if (!skip_to_sync)
                    add(backend_msg('2', {}));
                continue;
            }
            if (type == 'C') {
                if (!skip_to_sync)
                    add(backend_msg('3', {}));
                continue;
            }
            if (type == 'S') {
                add(ready_for_query_in(!in_txn ? 'I' : failed ? 'E' : 'T'));
                const bool sent = send_all(peer, pending);
                pending.clear();
                skip_to_sync = false;
                if (!sent)
                    break;
                continue;
            }
            if ((type != 'Q' && type != 'E') || (type == 'E' && skip_to_sync))
                continue;
            std::string text = type == 'Q' ? std::string(body.begin(), body.end()) : bound;
            while (!text.empty() && (text.back() == '\0' || text.back() == ' '))
                text.pop_back();
            for (auto &ch : text)
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            {
                std::lock_guard<std::mutex> lock(_mutex);
                _texts.push_back(text);
            }
            ++_queries;
            const Wish w = _rule ? _rule(text, index) : Wish{};
            ++index;
            if (w.hold)
                wait_release();
            if (w.fatal) {
                (void) send_all(peer, fatal("57P01", "terminating connection due to administrator command"));
                break;
            }
            if (w.close)
                break;
            // One answer per statement of the string -- a simple query may hold several --, stopping at the first ERROR, as
            // PostgreSQL does; a statement's keywords are read past its leading blanks and comments.
            std::vector<std::uint8_t> answers;
            std::string               code, message;
            std::size_t               from            = 0;
            bool                      first_statement = true;
            for (;;) {
                const std::size_t to        = std::min(text.find(';', from), text.size());
                const std::string statement = core_of(text.substr(from, to - from));
                from                        = to + 1;
                if (!statement.empty()) {
                    std::string tag    = "SELECT 1";
                    auto        starts = [&statement](char const *prefix) {
                        return statement.rfind(prefix, 0) == 0;
                    };
                    if (first_statement && !w.force_error_code.empty()) {
                        code    = w.force_error_code;
                        message = w.force_error_text;
                    } else if (!first_statement && !w.later_error_code.empty()) {
                        code    = w.later_error_code;
                        message = "canceling statement due to user request";
                    } else if (starts("BEGIN") || starts("START TRANSACTION")) {
                        in_txn = true;
                        failed = false;
                        savepoints.clear();
                        tag = starts("BEGIN") ? "BEGIN" : "START TRANSACTION";
                    } else if (statement == "COMMIT AND CHAIN" || statement == "ROLLBACK AND CHAIN") { // the block ends, another begins
                        tag    = failed || statement[0] == 'R' ? "ROLLBACK" : "COMMIT";
                        failed = false;
                        savepoints.clear();
                        cursors.clear();
                    } else if (statement == "COMMIT" || statement == "END" || statement == "ROLLBACK" || statement == "ABORT"
                               || starts("PREPARE TRANSACTION")) {
                        const bool rolls_back = statement == "ROLLBACK" || statement == "ABORT";
                        tag                   = rolls_back || failed || w.commit_says_rollback ? "ROLLBACK"
                                                : starts("PREPARE TRANSACTION")                ? "PREPARE TRANSACTION"
                                                                                               : "COMMIT";
                        in_txn = failed = false;
                        savepoints.clear();
                        cursors.clear();
                    } else if (starts("ROLLBACK TO")) {
                        auto it = std::find(savepoints.begin(), savepoints.end(), name_of(statement));
                        if (it == savepoints.end()) {
                            code    = "3B001";
                            message = "savepoint does not exist";
                        } else {
                            savepoints.erase(it + 1, savepoints.end());
                            failed = false;
                            tag    = "ROLLBACK";
                            cursors.clear(); // the cases declare their cursors after the savepoint
                        }
                    } else if (failed) {
                        code    = "25P02";
                        message = "current transaction is aborted, commands ignored until end of transaction block";
                    } else if (starts("RELEASE")) {
                        auto it = std::find(savepoints.begin(), savepoints.end(), name_of(statement));
                        if (it == savepoints.end()) {
                            code    = "3B001";
                            message = "savepoint does not exist";
                        } else {
                            savepoints.erase(it, savepoints.end());
                            tag = "RELEASE";
                        }
                    } else if (starts("SAVEPOINT")) {
                        if (statement.find("BAD") != std::string::npos) {
                            code    = "42601";
                            message = "syntax error at or near a bad savepoint";
                        } else {
                            savepoints.push_back(name_of(statement));
                            tag = "SAVEPOINT";
                        }
                    } else if (statement.find("BAD") != std::string::npos) {
                        code    = "42703";
                        message = statement.find("BAD_COL2") != std::string::npos ? "column \"bad_col2\" does not exist"
                                                                                  : "column \"bad_col\" does not exist";
                    } else if (starts("INSERT")) {
                        tag = "INSERT 0 1";
                    } else if (starts("DECLARE ")) {
                        const std::string name = statement.substr(8, statement.find(' ', 8) - 8);
                        if (!in_txn) {
                            code    = "25P01";
                            message = "DECLARE CURSOR can only be used in transaction blocks";
                        } else {
                            cursors.insert(name);
                            tag = "DECLARE CURSOR";
                        }
                    } else if (statement == "CLOSE ALL") {
                        cursors.clear();
                        tag = "CLOSE CURSOR ALL";
                    } else if ((starts("FETCH ") || starts("CLOSE ")) && !cursors.count(statement.substr(statement.rfind(' ') + 1))) {
                        code    = "34000";
                        message = "cursor \"" + statement.substr(statement.rfind(' ') + 1) + "\" does not exist";
                    } else if (starts("CLOSE ")) {
                        cursors.erase(statement.substr(statement.rfind(' ') + 1));
                        tag = "CLOSE CURSOR";
                    } else if (w.one_row && starts("FETCH")) {
                        auto put_i16 = [](std::vector<std::uint8_t> &b, std::uint16_t v) {
                            b.push_back(static_cast<std::uint8_t>(v >> 8));
                            b.push_back(static_cast<std::uint8_t>(v & 0xff));
                        };
                        std::vector<std::uint8_t> description, row;
                        put_i16(description, 1);
                        description.push_back('g');
                        description.push_back(0);
                        put_i32(description, 0);
                        put_i16(description, 0);
                        put_i32(description, 23); // int4
                        put_i16(description, 4);
                        put_i32(description, 0xFFFFFFFFu);
                        put_i16(description, 0);
                        put_i16(row, 1);
                        put_i32(row, 1);
                        row.push_back('1');
                        const auto d = backend_msg('T', description), r = backend_msg('D', row);
                        answers.insert(answers.end(), d.begin(), d.end());
                        answers.insert(answers.end(), r.begin(), r.end());
                        tag = "FETCH 1";
                    }
                    if (!code.empty() && in_txn)
                        failed = true;
                    if (!code.empty() && w.error_ends_block) {
                        in_txn = failed = false;
                        cursors.clear();
                    }
                    const auto answer = code.empty() ? command_complete(tag) : error_response("ERROR", code, message);
                    answers.insert(answers.end(), answer.begin(), answer.end());
                    first_statement = false;
                }
                if (!code.empty() || to >= text.size())
                    break;
            }
            if (type == 'E') {
                add(answers);
                skip_to_sync = !code.empty();
                continue;
            }
            const char z    = !in_txn ? 'I' : failed ? 'E' : 'T';
            bool       sent = true;
            if (w.split) {
                sent = send_all(peer, answers);
                wait_release();
                sent = sent && send_all(peer, ready_for_query_in(z));
            } else {
                const auto ready = ready_for_query_in(z);
                answers.insert(answers.end(), ready.begin(), ready.end());
                sent = send_all(peer, answers);
            }
            if (!sent)
                break;
        }
        peer.disconnect();
    }
    static std::vector<std::uint8_t>
    ready_for_query_in(char status) {
        return qb::pg::test::fake::backend_msg('Z', {static_cast<std::uint8_t>(status)});
    }

    Rule                     _rule;
    qb::io::tcp::listener    _listener;
    bool                     _listening = false;
    std::string              _dsn;
    std::atomic<int>         _queries{0}, _releases{0}, _holds{0};
    std::atomic<bool>        _ended{false};
    mutable std::mutex       _mutex;
    std::vector<std::string> _texts;
    std::thread              _thread;
};

/// One step back to the scheduler, resumed again in the same turn of the loop after every coroutine ready before it --
/// what the cases count as a "turn" --, with an empty token: `cancellation_token{}` allocates a state per call, and a
/// coroutine that polls with yields is resumed up to 65536 times in one turn of the loop -- a heap allocation each, which
/// a Debug build's heap makes the most of a case's time.
inline qb::io::async::yield_awaiter
yield_step() {
    return qb::io::async::yield_or_cancel(qb::io::async::cancellation_token{qb::io::async::null_token});
}

/// The statements the responder reads: "BAD" fails (42703), the others succeed.
inline std::string
insert(int n) {
    return "INSERT INTO t VALUES (" + std::to_string(n) + ")";
}
inline constexpr char const *kBad = "INSERT INTO t (bad_col) VALUES (99)";

/// A connection on a TxResponder, ended at the scope's end.
struct TxSession {
    TxResponder           backend;
    qb::pg::tcp::database db;
    explicit TxSession(TxResponder::Rule rule = {})
        : backend(std::move(rule)) {
        EXPECT_TRUE(backend.listening());
        EXPECT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    }
    ~TxSession() {
        db.disconnect();
        (void) qb::pg::test::pump_until([this] { return backend.ended(); }, 5s);
        backend.join();
    }
};

/// A block whose begin callback throws `what`, run until its ROLLBACK was answered and its error callback told: nothing
/// is queued on the connection after it, and no await() was open meanwhile.
inline void
a_throw_failed_block_drained(TxSession &s, std::string const &what) {
    bool rolled_back = false;
    s.db.begin([what](qb::pg::detail::Transaction &) { throw std::runtime_error(what); },
               [&rolled_back](qb::pg::error::db_error const &e) {
                   if (std::string_view{e.what()} == "rollback processed due to a query failure")
                       rolled_back = true;
               });
    EXPECT_TRUE(qb::pg::test::pump_until([&rolled_back] { return rolled_back; }, 5s)) << "the block's ROLLBACK was never answered";
}

/// What a coroutine awaiting a statement of a block saw.
struct AwaitedOnTheBlock {
    bool        pushed = false, resumed = false, ok = true, tried_again = false, resumed_again = false;
    std::string what, again;
};

/// Awaits a statement of `block`; told it was not sent, tries once more on the same block (a retry), whose reference
/// is valid while the block's ROLLBACK is in flight.
qb::io::async::task<void>
await_a_statement_of(qb::pg::detail::Transaction &block, std::shared_ptr<AwaitedOnTheBlock> a) {
    a->pushed  = true;
    auto reply = co_await block.execute("INSERT INTO t VALUES (5)");
    a->resumed = true;
    a->ok      = reply.ok();
    a->what    = reply.ok() ? std::string{} : std::string{reply.error().what()};
    if (a->ok)
        co_return;
    a->tried_again   = true;
    auto again       = co_await block.execute("INSERT INTO t VALUES (6)");
    a->resumed_again = true;
    a->again         = again.ok() ? std::string{"ok"} : std::string{again.error().what()};
}

#ifdef QB_HAS_SSL
/// What a server asks for, in AuthBackend.
enum class Ask { sasl_plus_and_plain, sasl_plain, sasl_plus, cleartext, md5, trust, sasl_oauth, sasl_then_ok };

/// A backend on one link -- TLS with the given certificate, or cleartext -- that asks for ONE authentication method and
/// records what the client answers: its SASL mechanism and gs2 header, its password message; or that the client
/// answers nothing (it closes); or that it never connected. `trust`: AuthenticationOk and ReadyForQuery, then it waits for
/// the client's close (channel_binding / require_auth).
class AuthBackend {
public:
    AuthBackend(Ask ask, std::optional<qb::io::ssl::Context> tls)
        : _ask(ask)
        , _tls(std::move(tls)) {
        _listening = (!_tls || _tls->ok()) && _listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done;
        if (!_listening)
            return;
        _port   = _listener.local_endpoint().port();
        _thread = std::thread([this] {
            serve();
            _ended = true;
        });
    }
    AuthBackend(AuthBackend const &)            = delete;
    AuthBackend &operator=(AuthBackend const &) = delete;
    ~AuthBackend() {
        join();
    }
    void
    join() {
        if (_thread.joinable())
            _thread.join();
        if (std::exchange(_listening, false))
            _listener.disconnect();
    }
    [[nodiscard]] bool
    listening() const noexcept {
        return _listening;
    }
    [[nodiscard]] std::uint16_t
    port() const noexcept {
        return _port;
    }
    [[nodiscard]] bool
    ended() const noexcept {
        return _ended.load();
    }
    std::atomic<bool> connected{false}, answered{false};
    std::string       mechanism, gs2, password; ///< what the client answered (read after join())

private:
    template <typename Recv, typename Send>
    void
    exchange(Recv recv, Send send) {
        using namespace qb::pg::test::fake;
        std::uint8_t length[4];
        if (!recv(length, sizeof length) || get_i32(length) < 8u || get_i32(length) > 65536u)
            return;
        std::vector<std::uint8_t> startup(get_i32(length) - 4u);
        if (!recv(startup.data(), startup.size()))
            return;
        std::vector<std::uint8_t> request;
        switch (_ask) {
            case Ask::sasl_plus_and_plain:
                request = authentication_sasl({"SCRAM-SHA-256-PLUS", "SCRAM-SHA-256"});
                break;
            case Ask::sasl_plain:
                request = authentication_sasl({"SCRAM-SHA-256"});
                break;
            case Ask::sasl_plus:
                request = authentication_sasl({"SCRAM-SHA-256-PLUS"});
                break;
            case Ask::cleartext:
                request = backend_msg('R', {0, 0, 0, 3});
                break;
            case Ask::md5:
                request = backend_msg('R', {0, 0, 0, 5, 's', 'a', 'l', 't'});
                break;
            case Ask::trust:
                request = together({authentication_ok(), ready_for_query()});
                break;
            case Ask::sasl_oauth:
                request = authentication_sasl({"OAUTHBEARER"});
                break;
            case Ask::sasl_then_ok: // SCRAM-SHA-256, then AuthenticationOk at the client's first message: no final message
                request = authentication_sasl({"SCRAM-SHA-256"});
                break;
        }
        if (!send(request))
            return;
        std::uint8_t tag = 0;
        if (!recv(&tag, 1) || tag != 'p')
            return; // the client closed (a refusal) or, after trust, ended the session
        std::uint8_t size[4];
        if (!recv(size, sizeof size) || get_i32(size) < 4u || get_i32(size) > 65536u)
            return;
        std::vector<std::uint8_t> body(get_i32(size) - 4u);
        if (!recv(body.data(), body.size()))
            return;
        answered       = true;
        const auto nul = std::find(body.begin(), body.end(), std::uint8_t{0});
        if (_ask == Ask::cleartext || _ask == Ask::md5) {
            password.assign(body.begin(), nul);
            return;
        }
        // SASLInitialResponse: the mechanism, NUL-terminated; the first message's length; the first message.
        mechanism.assign(body.begin(), nul);
        if (body.end() - nul >= 5) {
            const std::string first(nul + 5, body.end());
            gs2 = first.substr(0, first.find(",n=") + 1);
        }
        if (_ask == Ask::sasl_then_ok)
            (void) send(together({authentication_ok(), ready_for_query()}));
    }
    void
    serve() {
        using namespace qb::pg::test::fake;
        if (_tls) {
            qb::io::tcp::ssl::socket session;
            if (!accept_postgres_tls(_listener, *_tls, session))
                return;
            connected = true;
            exchange([&session](std::uint8_t *at, std::size_t n) { return tls_recv_exact(session, at, n); },
                     [&session](std::vector<std::uint8_t> const &m) { return tls_send_all(session, m); });
            if (!answered || _ask == Ask::sasl_then_ok) // an answer read: it closes at once; else it waits for the client
                (void) tls_read_until_closed(session);
            session.disconnect();
            return;
        }
        if (qb::io::socket::handle_read_ready(_listener.native_handle(), 2s) <= 0)
            return; // never connected: the client refused before it sent anything
        qb::io::tcp::socket peer;
        if (_listener.accept(peer) != qb::io::SocketStatus::Done)
            return;
        connected = true;
        exchange([&peer](std::uint8_t *at, std::size_t n) { return recv_exact(peer, at, n, 5s); },
                 [&peer](std::vector<std::uint8_t> const &m) { return send_all(peer, m); });
        std::uint8_t sink = 0;
        while ((!answered || _ask == Ask::sasl_then_ok) && recv_exact(peer, &sink, 1, 5s)) {
        }
        peer.disconnect();
    }

    Ask                                 _ask;
    std::optional<qb::io::ssl::Context> _tls;
    qb::io::tcp::listener               _listener;
    bool                                _listening = false;
    std::uint16_t                       _port      = 0;
    std::atomic<bool>                   _ended{false};
    std::thread                         _thread;
};

/// The link a cell runs on.
enum class Link { tls_with_hash, tls_without_hash, cleartext };

/// What connect() with `channel_binding` and `require_auth` gave against an AuthBackend that asks `ask` on `link`.
struct AuthCell {
    bool                listening = false, connected = false, backend_connected = false, answered = false;
    qb::io::down_reason down{};
    std::string         error, mechanism, gs2, password;
};

/// channel_binding for a cell: by its name, as libpq spells it, or a value cast into the enumeration.
struct Cb {
    qb::pg::channel_binding_mode mode;
    Cb(qb::pg::channel_binding_mode m) // NOLINT(google-explicit-constructor)
        : mode(m) {}
    Cb(std::string const &name) // NOLINT(google-explicit-constructor)
        : mode(name == "disable"   ? qb::pg::channel_binding_mode::disable
               : name == "require" ? qb::pg::channel_binding_mode::require
                                   : qb::pg::channel_binding_mode::prefer) {}
    Cb(char const *name) // NOLINT(google-explicit-constructor)
        : Cb(std::string{name}) {}
};

AuthCell
auth_cell(Link link, Ask ask, Cb channel_binding, std::string const &require_auth) {
    AuthCell                            out;
    std::optional<qb::io::ssl::Context> tls;
    if (link != Link::cleartext)
        tls = server_tls(link == Link::tls_with_hash ? EndPointHash::computable : EndPointHash::no_digest);
    AuthBackend backend(ask, std::move(tls));
    out.listening = backend.listening();
    if (!out.listening)
        return out;
    auto options            = qb::pg::connection_options::parse("tcp://test:secret-pw@127.0.0.1:" + std::to_string(backend.port()) + "[test]");
    options.channel_binding = channel_binding.mode;
    options.require_auth    = require_auth;
    auto run                = [&](auto &db) {
        out.connected = static_cast<bool>(qb::io::async::run_sync(db.connect(options)));
        out.error     = db.error().what();
        out.down      = db.down_reason();
        db.disconnect();
        (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s);
    };
    if (link == Link::cleartext) {
        qb::pg::tcp::database db;
        run(db);
    } else {
        qb::pg::tcp::ssl::database db;
        run(db);
    }
    backend.join();
    out.backend_connected = backend.connected;
    out.answered          = backend.answered;
    out.mechanism         = backend.mechanism;
    out.gs2               = backend.gs2;
    out.password          = backend.password;
    return out;
}
#endif // QB_HAS_SSL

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

namespace startup_error_test {
/// What the suite's rule on a failed connect does in a fixture's SetUp: gtest's results, intercepted into `results`.
void
rule_on(qb::pg::tcp::database &db, std::string const &dsn, ::testing::TestPartResultArray &results) {
    ::testing::ScopedFakeTestPartResultReporter reporter(::testing::ScopedFakeTestPartResultReporter::INTERCEPT_ONLY_CURRENT_THREAD, &results);
    [&db, &dsn] {
        QB_PG_DAEMON_UNREACHABLE(db, dsn);
    }();
}
} // namespace startup_error_test

// The suite's one rule on a connect that failed (tests/shared/pg_integration_fixture.hpp): a connect the network refused
// is a skip -- the daemon is not there --; every other is a failure: one the server answered with an error, one where
// the client refused a sound server, one that fails once a connection of the process reached that address (Huly
// QB-1283).
TEST(PgsqlStartupError, TheSuitesRuleSkipsOnlyAConnectTheNetworkRefused) {
    std::string refused;
    {
        qb::io::tcp::listener closed;
        ASSERT_EQ(closed.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        refused = "tcp://test:test@127.0.0.1:" + std::to_string(closed.local_endpoint().port()) + "[test]";
    } // closed with its scope: nothing listens there now, the network refuses a connect
    {
        SCOPED_TRACE("the network refused the connect");
        qb::pg::tcp::database db;
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(refused)));
        EXPECT_TRUE(qb::pg::test::pg_network_refused(refused));
        ::testing::TestPartResultArray results;
        rule_on(db, refused, results);
        ASSERT_EQ(results.size(), 1);
        EXPECT_TRUE(results.GetTestPartResult(0).skipped()) << results.GetTestPartResult(0).message();
        EXPECT_NE(std::string{results.GetTestPartResult(0).message()}.find(qb::pg::test::kDaemonUnreachableSentinel), std::string::npos);
    }
    {
        SCOPED_TRACE("the server answered with an error");
        Backend backend({{say(fatal("28P01", "password authentication failed for user \"test\""))}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(backend.dsn())));
        EXPECT_FALSE(qb::pg::test::pg_network_refused(backend.dsn())) << "a server listens there";
        ::testing::TestPartResultArray results;
        rule_on(db, backend.dsn(), results);
        ASSERT_EQ(results.size(), 1);
        EXPECT_TRUE(results.GetTestPartResult(0).fatally_failed()) << results.GetTestPartResult(0).message();
        EXPECT_NE(std::string{results.GetTestPartResult(0).message()}.find("28P01"), std::string::npos)
            << results.GetTestPartResult(0).message();
        db.disconnect();
        (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, kAnswerWait);
        backend.join();
    }
    {
        SCOPED_TRACE("a sound server the client refuses: its own verdict, never an absent daemon");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        const std::string     dsn = backend.dsn() + "?require_auth=md5";
        qb::pg::tcp::database db;
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(dsn)));
        EXPECT_FALSE(qb::pg::test::pg_network_refused(dsn)) << "a server listens there";
        ::testing::TestPartResultArray results;
        rule_on(db, dsn, results);
        ASSERT_EQ(results.size(), 1);
        EXPECT_TRUE(results.GetTestPartResult(0).fatally_failed()) << results.GetTestPartResult(0).message();
        db.disconnect();
        (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, kAnswerWait);
        backend.join();
    }
    {
        SCOPED_TRACE("refused once a connection of the process reached that address");
        qb::pg::test::pg_note_reached(refused);
        qb::pg::tcp::database db;
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(refused)));
        ::testing::TestPartResultArray results;
        rule_on(db, refused, results);
        ASSERT_EQ(results.size(), 1);
        EXPECT_TRUE(results.GetTestPartResult(0).fatally_failed()) << results.GetTestPartResult(0).message();
        qb::pg::test::pg_reached_dsns().erase(refused);
    }
}

// A server error the hook went on after ended nothing -- the link's loss later in that handshake is the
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
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText))}});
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

// A hook whose LAST query the server answers FATAL, and which returns true whatever the reply says: the
// loop delivers the hook's resumption before it reads the server's close, so the hook's verdict came first and the
// session the server had ended became ready (connect() true, on_connected fired). The FATAL ends the attempt whatever
// the hook says: connect() false, the FATAL error()'s.
TEST(PgsqlStartupError, AFatalAnsweringTheHooksLastQueryEndsTheAttempt) {
    const auto o = connect_through({say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText))},
                                   [](qb::pg::handshake_session &hs) { return one_query(hs); });
    ASSERT_EQ(o.startups, 1);
    ASSERT_TRUE(o.scripted) << "the backend did not read the hook's query";
    EXPECT_FALSE(o.connected) << "a session the server ended with a FATAL became ready";
    EXPECT_EQ(o.on_connected, 0) << "on_connected fired for a session the server had ended";
    EXPECT_EQ(o.code, "57P01") << o.what;
    EXPECT_TRUE(o.from_server) << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// The same, the backend HOLDING the link after the FATAL (its close never comes): the order no longer decides -- the
// attempt is over, and the client closes the link itself.
TEST(PgsqlStartupError, AFatalAnsweringTheHooksLastQueryEndsTheAttemptOnAHeldLink) {
    const auto o =
        connect_through({say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText)), read_until_closed()},
                        [](qb::pg::handshake_session &hs) { return one_query(hs); });
    ASSERT_EQ(o.startups, 1);
    EXPECT_TRUE(o.scripted) << "the client did not close the link the server had ended";
    EXPECT_FALSE(o.connected) << "a session the server ended with a FATAL became ready";
    EXPECT_EQ(o.on_connected, 0);
    EXPECT_EQ(o.code, "57P01") << o.what;
    EXPECT_TRUE(o.from_server) << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// The same FATAL, a hook that returns its reply's ok() (false): the hook's verdict on a session the server ended decides
// nothing -- one more attempt with the FATAL, never a refusal "the handshake hook refused the connection".
TEST(PgsqlStartupError, AFatalBeforeTheHooksRefusalIsOneMoreAttempt) {
    const auto o = connect_through({say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText))},
                                   [](qb::pg::handshake_session &hs) { return one_query_judged(hs); });
    ASSERT_EQ(o.startups, 1);
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.reason, qb::io::down_reason::peer) << "the FATAL read as the hook's refusal: " << o.what;
    EXPECT_EQ(o.code, "57P01") << o.what;
}

// A run of two such attempts: spent, carrying the FATAL.
TEST(PgsqlStartupError, ARunOfAttemptsEndedByTheHooksFatalCarriesIt) {
    const Script             ended = {say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText))};
    std::vector<std::string> between;
    const auto               o = run_through({ended, ended}, between, [](qb::pg::handshake_session &hs) { return one_query(hs); });
    ASSERT_EQ(o.startups, 2) << "the run did not make its two attempts";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.on_connected, 0);
    EXPECT_EQ(o.reason, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(between, (std::vector<std::string>{kAdminError}));
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: " + kAdminError);
}

// A run that spends its policy keeps its words and its class, and says why the last attempt
// failed -- here the 53300 of a role at its connection limit, which each attempt read.
TEST(PgsqlStartupError, ASpentRunCarriesTheLastAttemptsServerError) {
    std::vector<std::string> between;
    const auto               o = run_through({kTooManyForRole, kTooManyForRole}, between);
    ASSERT_EQ(o.startups, 2) << "the run did not make its two attempts";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.reason, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: too many connections for role \"test\" (SQLSTATE 53300)");
    EXPECT_EQ(o.code, "") << "the run's error is the client's, never the server's: no SQLSTATE of its own";
    EXPECT_FALSE(o.from_server);
    EXPECT_EQ(between, (std::vector<std::string>{"too many connections for role \"test\" (SQLSTATE 53300)"}));
}

// Attempts the backend closed before answering the StartupMessage (the session never live) end with the
// loss's words -- every attempt names its cause; the run's error carries it.
TEST(PgsqlStartupError, ASpentRunWhoseAttemptsTheBackendClosedCarriesTheLoss) {
    std::vector<std::string> between;
    const auto               o = run_through({{}, {}}, between);
    ASSERT_EQ(o.startups, 2);
    EXPECT_EQ(o.reason, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(between, (std::vector<std::string>{"database disconnected"}));
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: database disconnected");
    EXPECT_FALSE(o.from_server);
}

// A policy of zero attempts makes none -- its error is the words alone, never an older lifecycle's error
// named as its "last attempt".
TEST(PgsqlStartupError, ARunOfZeroAttemptsSaysItsWordsAlone) {
    Backend backend({kTooManyForRole});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    EXPECT_FALSE(qb::io::async::run_sync(db.connect(backend.dsn())));
    ASSERT_EQ(std::string{db.error().code}, "53300") << "the first lifecycle's error is not the 53300: " << db.error().what();
    std::vector<std::string> between;
    const bool               connected = qb::io::async::run_sync(db.connect_with_retry(backend.dsn(), two_attempts(db, between, 0)));
    const auto               o         = outcome_of(backend, db, connected);
    ASSERT_EQ(o.startups, 1) << "a policy of zero attempts made one";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.reason, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(o.what, "reconnection attempts exhausted") << "a run that made no attempt named an older error";
    EXPECT_TRUE(between.empty());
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

// The backend closes the link before any answer (a proxy with no backend, a service that is not
// PostgreSQL): connect() is false with the loss's words, never the reset text.
TEST(PgsqlStartupError, ALinkLostBeforeAnyAnswerReadsAsTheLoss) {
    const auto o = connect_through({});
    ASSERT_EQ(o.startups, 1);
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.what, "database disconnected");
    EXPECT_FALSE(o.from_server);
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// Bytes the protocol refuses before AuthenticationOk (a message length below 4): the same words, the
// loss's reason protocol.
TEST(PgsqlStartupError, BytesTheProtocolRefusesBeforeAuthenticationReadAsTheLoss) {
    const auto o = connect_through({say({'R', 0, 0, 0, 2}), read_until_closed()});
    ASSERT_EQ(o.startups, 1);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.what, "database disconnected");
    EXPECT_EQ(o.reason, qb::io::down_reason::protocol);
}

// An authentication request the client does not implement (AuthenticationGSS, code 7) can never
// succeed: a refusal naming it, after ONE startup -- a run of two never tries again (the second connection, which must
// not come, is waited for 1 s; the first as long as the client's own deadline).
TEST(PgsqlStartupError, AnAuthenticationTheClientDoesNotImplementIsARefusal) {
    const Script             gss = {say(authentication(7)), read_until_closed()};
    std::vector<std::string> between;
    const auto               o = run_through({gss, gss}, between, {}, 1s);
    EXPECT_EQ(o.startups, 1) << "the run tried again a method it cannot perform";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.reason, qb::io::down_reason::handshake_refused);
    EXPECT_EQ(o.what, "the server asks for GSSAPI authentication (code 7), which this client does not implement");
    EXPECT_TRUE(between.empty());
}

// The same for a SASL mechanism other than SCRAM-SHA-256 (the client used to answer SCRAM-SHA-256 anyway) -- in a build
// with OpenSSL and in one without it alike (a build without it once named SCRAM-SHA-256 for this list).
TEST(PgsqlStartupError, ASaslMechanismTheClientDoesNotImplementIsARefusal) {
    const auto o = connect_through({say(authentication_sasl({"OAUTHBEARER"})), read_until_closed()});
    ASSERT_EQ(o.startups, 1);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.reason, qb::io::down_reason::handshake_refused);
    EXPECT_EQ(o.what, "the server asks for SASL mechanism OAUTHBEARER authentication (code 10), which this client does not implement");
}

#ifndef QB_HAS_SSL
// A build without OpenSSL refuses SCRAM, naming the mechanisms the server offered as the build with it does.
TEST(PgsqlStartupError, AScramListIsNamedByABuildWithoutOpenSsl) {
    const auto o = connect_through({say(authentication_sasl({"SCRAM-SHA-256-PLUS", "SCRAM-SHA-256"})), read_until_closed()});
    ASSERT_EQ(o.startups, 1);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.reason, qb::io::down_reason::handshake_refused);
    EXPECT_EQ(o.what, "the server requested SASL mechanism SCRAM-SHA-256-PLUS, SCRAM-SHA-256 authentication, which this build cannot "
                      "perform (qb built without OpenSSL)");
}
#endif // !QB_HAS_SSL

#ifdef QB_HAS_SSL
// SCRAM-SHA-256-PLUS offered ALONE on a link that gives no channel binding (this cleartext one) can never
// succeed: a refusal naming why, never an answer naming SCRAM-SHA-256, which the server did not offer -- with
// libpq's words for any -PLUS offer on a link that is not TLS.
TEST(PgsqlStartupError, ScramPlusAloneWithNoChannelBindingIsARefusal) {
    const auto o = connect_through({say(authentication_sasl({"SCRAM-SHA-256-PLUS"})), read_until_closed()});
    ASSERT_EQ(o.startups, 1);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.reason, qb::io::down_reason::handshake_refused);
    EXPECT_EQ(o.what, "the server offers SCRAM-SHA-256-PLUS on a connection that is not TLS: refused, whatever else it offers (a proxy may "
                      "have stripped the encryption)");
}

// A throw of the authentication's answer -- a SCRAM server nonce that does not extend the client's --
// is named in error(), never the reset text.
TEST(PgsqlStartupError, WhatTheAuthenticationsAnswerThrewIsTheAttemptsError) {
    const auto o = connect_through(
        {say(authentication_sasl({"SCRAM-SHA-256"})), read_message('p'),
         say(authentication_sasl_continue("r=not-the-client-nonce,s=c2FsdA==,i=4096")), read_until_closed()});
    ASSERT_EQ(o.startups, 1);
    EXPECT_TRUE(o.scripted) << "the client did not answer the SASL request, or did not close the link";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.what, "the client could not answer the server's authentication: SCRAM: server nonce does not extend the client nonce");
    EXPECT_EQ(o.reason, qb::io::down_reason::protocol);
}
#endif // QB_HAS_SSL

// The LISTEN replay the server fails ends the attempt with ITS error, kept through the link's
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

// The replay answered by a FATAL, the backend closing after it. The loop resumes the handshake from the replay's
// answer before it reads the server's close (one read per dispatch, the wake queued): the read after the replay finds
// the FATAL that ended the session (_server_failed, set where the FATAL was read) and ends the attempt with it -- were the
// close read first, the same line would end it, the link gone. The run of one attempt carries the FATAL.
TEST(PgsqlStartupError, AFatalAnsweringTheListenReplayIsTheAttemptsError) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(command_complete("LISTEN")), say(ready_for_query())},
         {say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText))}});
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
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: " + kAdminError);
}

// After the replay: the replay answered (CommandComplete, ReadyForQuery), then a FATAL in the same read,
// the backend holding the link -- the handshake resumes from the replay's answer with the session already ended: the
// attempt is over (the client closes the link), never ready; the run of one attempt carries the FATAL.
TEST(PgsqlStartupError, AFatalAfterTheReplaysAnswerEndsTheAttempt) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(command_complete("LISTEN")), say(ready_for_query())},
         {say(authentication_ok()), say(ready_for_query()), read_query(),
          say(together({command_complete("LISTEN"), ready_for_query(), fatal("57P01", kAdminText)})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    std::vector<std::string>         between;
    std::vector<qb::io::down_reason> downs;
    int                              connected_events = 0;
    qb::pg::tcp::database            db;
    db.enable_auto_reconnect(two_attempts(db, between, 1));
    db.on_down([&downs](qb::io::down_reason r) { downs.push_back(r); });
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    ASSERT_TRUE(db.listen(std::string("startup_error_channel"), qb::pg::discard_query, qb::pg::discard_error).await())
        << "the first session's LISTEN failed: " << db.error().what();
    db.on_connected([&connected_events] { ++connected_events; });
    EXPECT_TRUE(qb::pg::test::pump_until([&downs] { return !downs.empty(); }, 15s)) << "the run never ended";
    const auto o = outcome_of(backend, db, false);
    ASSERT_EQ(o.startups, 2) << "the run did not make its attempt";
    EXPECT_TRUE(o.scripted) << "the client did not close the link the server had ended";
    EXPECT_EQ(connected_events, 0) << "the session the server had ended became ready";
    EXPECT_EQ(downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::retries_exhausted}));
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: " + kAdminError);
}

// A ready link's loss is the connection's error, whatever ERROR the session went on after: the query in flight fails
// with the loss, and error() reads it.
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

// A READY session the server ends with a FATAL -- 57P05, idle_session_timeout,
// sent unprompted, no query in flight -- then closes: error() keeps the FATAL with its fields in on_disconnected and
// once down (no policy), never `database disconnected`.
TEST(PgsqlStartupError, AFatalThatEndsAReadySessionIsTheConnectionsError) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})),
          say(fatal("57P05", "terminating connection due to idle-session timeout"))}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool answered = false;
    db.execute("SELECT 0", [&answered](qb::pg::transaction &, qb::pg::results) { answered = true; }, qb::pg::discard_error);
    EXPECT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s)) << "the connection never went down";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(o.scripted) << "the backend did not read the query";
    EXPECT_TRUE(answered) << "the query before the FATAL was not answered";
    EXPECT_EQ(seen.code_at_disconnected, "57P05") << "on_disconnected read " << seen.at_disconnected;
    EXPECT_TRUE(seen.fields_at_disconnected);
    EXPECT_EQ(o.code, "57P05") << "error() once down: " << o.what;
    EXPECT_TRUE(o.from_server);
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer}));
}

// The same, the FATAL (57P01) answering the query in flight: the query fails with it (as before), and error() keeps it
// through the loss.
TEST(PgsqlStartupError, AFatalAnsweringAReadySessionsQueryIsTheConnectionsError) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText))}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string in_flight;
    db.execute("SELECT 2", qb::pg::discard_query, [&in_flight](qb::pg::error::db_error const &e) { in_flight = e.code; });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s)) << "the connection never went down";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(o.scripted);
    EXPECT_EQ(in_flight, "57P01") << "the query in flight did not fail with the server's FATAL";
    EXPECT_EQ(seen.code_at_disconnected, "57P01") << "on_disconnected read " << seen.at_disconnected;
    EXPECT_EQ(o.code, "57P01") << "error() once down: " << o.what;
    EXPECT_TRUE(o.from_server);
}

// A peer that sends a FATAL and goes on -- a ReadyForQuery after it, a query answered (not PostgreSQL, whose backend
// exits) -- before its close: that FATAL ended nothing, and the loss is the loss (error() never the stale FATAL).
TEST(PgsqlStartupError, AFatalThePeerWentOnAfterEndsNothing) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText)), say(ready_for_query()), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()}))}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string first;
    bool        second = false;
    db.execute("SELECT 2", qb::pg::discard_query, [&first](qb::pg::error::db_error const &e) { first = e.code; });
    db.execute("SELECT 0", [&second](qb::pg::transaction &, qb::pg::results) { second = true; }, qb::pg::discard_error);
    EXPECT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s)) << "the connection never went down";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(o.scripted) << "the backend did not read the two queries";
    EXPECT_EQ(first, "57P01");
    EXPECT_TRUE(second) << "the query after the peer's ReadyForQuery was not answered";
    EXPECT_EQ(seen.at_disconnected, "database disconnected");
    EXPECT_EQ(o.what, "database disconnected") << "error() kept a FATAL the session went on after";
    EXPECT_FALSE(o.from_server);
}

// The startup's ReadyForQuery and a FATAL in ONE read -- a server stopped (57P01) as the session came up --,
// no hook, nothing listened. The handshake resumes from the ReadyForQuery with the FATAL already read: it became ready
// over a session the server had ended (connect() true, on_connected fired). The attempt is over: connect() false, the
// FATAL its error. The backend closes the link after the FATAL, as PostgreSQL does.
TEST(PgsqlStartupError, AReadyForQueryAndAFatalInOneReadEndTheAttempt) {
    const auto o = connect_through({say(authentication_ok()), say(together({ready_for_query(), fatal("57P01", kAdminText)}))});
    ASSERT_EQ(o.startups, 1);
    EXPECT_FALSE(o.connected) << "a session the server ended with a FATAL became ready";
    EXPECT_EQ(o.on_connected, 0) << "on_connected fired for a session the server had ended";
    EXPECT_EQ(o.code, "57P01") << o.what;
    EXPECT_TRUE(o.from_server) << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// The same bytes, the backend HOLDING the link after the FATAL: whatever the loop reads next, the attempt is over and
// the client closes the link itself.
TEST(PgsqlStartupError, AReadyForQueryAndAFatalInOneReadEndTheAttemptOnAHeldLink) {
    const auto o =
        connect_through({say(authentication_ok()), say(together({ready_for_query(), fatal("57P01", kAdminText)})), read_until_closed()});
    ASSERT_EQ(o.startups, 1);
    EXPECT_TRUE(o.scripted) << "the client did not close the link the server had ended";
    EXPECT_FALSE(o.connected) << "a session the server ended with a FATAL became ready";
    EXPECT_EQ(o.on_connected, 0) << "on_connected fired for a session the server had ended";
    EXPECT_EQ(o.code, "57P01") << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// A hook is never run over that session: the attempt ends before it (the hook would query a server that is gone).
TEST(PgsqlStartupError, NoHookRunsOverASessionTheStartupsFatalEnded) {
    int        hooked = 0;
    const auto o =
        connect_through({say(authentication_ok()), say(together({ready_for_query(), fatal("57P01", kAdminText)})), read_until_closed()},
                        [&hooked](qb::pg::handshake_session &hs) { return counted_hook(hs, &hooked); });
    ASSERT_EQ(o.startups, 1);
    EXPECT_EQ(hooked, 0) << "the hook ran over a session the server had ended";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.on_connected, 0);
    EXPECT_EQ(o.code, "57P01") << o.what;
}

// In a run, each such attempt is one more attempt, and the spent run carries the FATAL.
TEST(PgsqlStartupError, ARunOfAttemptsEndedByTheStartupsFatalCarriesIt) {
    const Script ended = {say(authentication_ok()), say(together({ready_for_query(), fatal("57P01", kAdminText)})), read_until_closed()};
    std::vector<std::string> between;
    const auto               o = run_through({ended, ended}, between);
    ASSERT_EQ(o.startups, 2) << "the run did not make its two attempts";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.on_connected, 0);
    EXPECT_EQ(o.reason, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(between, (std::vector<std::string>{kAdminError}));
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: " + kAdminError);
}

// A ready session the server ended with a FATAL (57P05, unprompted), then a root await() before the link's
// loss -- await() resets error() on entry. The FATAL was kept in error() alone, which await() reset: the loss read the
// placeholder `unknown error` in on_disconnected, once down and in the await()'s status. The FATAL is kept apart: the
// loss leaves it in error() whatever reset it. The awaited query, sent on the ended session, fails with the drain's
// `database disconnected`; the await()'s status holds error() as the loss left it -- the FATAL.
TEST(PgsqlStartupError, AReadySessionsFatalSurvivesAnAwaitBeforeTheLoss) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})),
          say(fatal("57P05", "terminating connection due to idle-session timeout")), read_query()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&db] { return std::string{db.error().code} == "57P05"; }, 10s))
        << "the FATAL never reached error(): " << db.error().what();
    std::string in_query;
    auto st = db.execute("SELECT 1", qb::pg::discard_query, [&in_query](qb::pg::error::db_error const &e) { in_query = e.what(); }).await();
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(o.scripted) << "the backend did not read the two queries";
    EXPECT_EQ(in_query, "database disconnected") << "the awaited query did not fail with the drain";
    EXPECT_FALSE(static_cast<bool>(st));
    EXPECT_EQ(std::string{st.error().code}, "57P05") << "the await()'s status: " << st.error().what();
    EXPECT_EQ(seen.code_at_disconnected, "57P05") << "on_disconnected read " << seen.at_disconnected;
    EXPECT_NE(seen.at_down.find("idle-session timeout"), std::string::npos) << "on_down read " << seen.at_down;
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer}));
    EXPECT_EQ(o.code, "57P05") << "error() once down read " << o.what; // the session ended under the await(): its word stays
}

// The branch a callback holds: a ready link lost while a completion callback runs -- the client's own
// refusal of a statement it does not know, called back from execute() itself, whose callback runs the loop -- defers
// the drain until the callback returns; error() read the refusal it held, never the loss. The loss is the connection's
// error there as everywhere: on_disconnected reads it.
TEST(PgsqlStartupError, AReadyLinksLossUnderACallbackIsTheConnectionsError) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), until_released()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string refused;
    bool        lost_under_the_callback = false;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
        refused = e.what();
        backend.release(); // the backend closes the link now
        lost_under_the_callback = qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s);
    });
    const auto o = outcome_of(backend, db, false);
    ASSERT_FALSE(refused.empty()) << "the client did not refuse the unknown statement from execute()";
    ASSERT_TRUE(lost_under_the_callback) << "the link's loss was not read under the callback";
    EXPECT_TRUE(o.scripted);
    EXPECT_EQ(seen.at_disconnected, "database disconnected") << "on_disconnected read the refusal the callback held";
    EXPECT_EQ(o.what, "database disconnected");
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer}));
}

// An authentication request once the startup is settled -- on a ready session -- is a protocol violation:
// the link ends (`protocol`), never a refusal written over a session that goes on (the client answered nothing, and the
// session went on until the backend gave up).
TEST(PgsqlStartupError, AnAuthenticationRequestOnAReadySessionEndsTheLink) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), say(authentication(7)), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string in_flight;
    db.execute("SELECT 2", qb::pg::discard_query, [&in_flight](qb::pg::error::db_error const &e) { in_flight = e.what(); });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s)) << "the connection never went down";
    const auto o = outcome_of(backend, db, false);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::protocol}));
    EXPECT_EQ(in_flight, "database disconnected");
    EXPECT_EQ(o.what, "database disconnected") << "error() is not the link's loss";
}

// The same under the hook (the startup settled, the session not ready yet): the attempt ends with the link, `protocol`.
TEST(PgsqlStartupError, AnAuthenticationRequestUnderTheHookEndsTheAttempt) {
    const auto o =
        connect_through({say(authentication_ok()), say(ready_for_query()), read_query(), say(authentication(7)), read_until_closed()},
                        [](qb::pg::handshake_session &hs) { return one_query(hs); });
    ASSERT_EQ(o.startups, 1);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.on_connected, 0);
    EXPECT_EQ(o.reason, qb::io::down_reason::protocol) << o.what;
    EXPECT_EQ(o.what, "database disconnected");
}

// A policy of zero attempts ARMED, a ready link lost -- the run makes none, and its error says why the
// session ended, never the words alone (which read as if nothing had happened), never "the last attempt".
TEST(PgsqlStartupError, AnArmedRunOfZeroAttemptsKeepsWhyTheSessionEnded) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}});
    ASSERT_TRUE(backend.listening());
    std::vector<std::string> between;
    qb::pg::tcp::database    db;
    Watched                  seen;
    seen.watch(db);
    db.enable_auto_reconnect(two_attempts(db, between, 0));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error);
    EXPECT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s)) << "the connection never went down";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(o.scripted);
    EXPECT_EQ(o.startups, 1) << "a policy of zero attempts made one";
    EXPECT_EQ(seen.at_disconnected, "database disconnected");
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::retries_exhausted}));
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the policy allows none; the session ended with: database disconnected");
    EXPECT_TRUE(between.empty());
}

// disconnect() during a handshake before AuthenticationOk ends it as after it: error() reads
// "database disconnected by client", never the words of a loss the peer caused.
TEST(PgsqlStartupError, ADisconnectBeforeAuthenticationIsTheClients) {
    Backend backend({{read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    bool                  answered = false, ok = true;
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), &answered, &ok));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.startups() == 1; }, 10s)) << "the StartupMessage never came";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&answered] { return answered; }, 10s)) << "connect() never answered";
    const auto o = outcome_of(backend, db, ok);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.what, "database disconnected by client");
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// A ready session the server ended with a FATAL (57P05, unprompted), read before
// the server's close, then disconnect() outside any callback -- the server ended the session first: error() keeps the
// FATAL, in on_disconnected and once down; the down reason is the client's, `user`.
TEST(PgsqlStartupError, ADisconnectAfterAReadySessionsFatalKeepsTheFatal) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})),
          say(fatal("57P05", "terminating connection due to idle-session timeout")), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&db] { return std::string{db.error().code} == "57P05"; }, 10s))
        << "the FATAL never reached error(): " << db.error().what();
    ASSERT_TRUE(seen.disconnects.empty()) << "the link was lost before disconnect(): the case tests nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_EQ(o.code, "57P05") << "error() after disconnect(): " << o.what;
    EXPECT_TRUE(o.from_server);
    EXPECT_EQ(seen.code_at_disconnected, "57P05") << "on_disconnected read " << seen.at_disconnected;
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// From a callback: disconnect() in the error callback of the query a FATAL (57P01) answered -- the
// FATAL ended the session before the callback ran: error() keeps it, on_disconnected too; the down reason is `user`.
TEST(PgsqlStartupError, ADisconnectFromTheCallbackOfAQueryAFatalAnsweredKeepsTheFatal) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText)), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string in_callback, after_disconnect;
    db.execute("SELECT 2", qb::pg::discard_query, [&in_callback, &after_disconnect, &db](qb::pg::error::db_error const &e) {
        in_callback = e.code;
        db.disconnect();
        after_disconnect = db.error().code; // under the callback, before the teardown: the FATAL already
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen, &backend] { return !seen.downs.empty() && backend.ended(); }, 10s))
        << "the connection never went down, or the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_EQ(in_callback, "57P01") << "the query was not failed by the server's FATAL";
    EXPECT_EQ(after_disconnect, "57P01") << "error() under the callback, after its disconnect()";
    EXPECT_EQ(o.code, "57P01") << "error() after the callback's disconnect(): " << o.what;
    EXPECT_EQ(seen.code_at_disconnected, "57P01") << "on_disconnected read " << seen.at_disconnected;
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// disconnect() in the error callback of a query the server failed (42P01, the session going on --
// a ReadyForQuery after it): the session's end is the client's, never that query's error. Before this rule error() kept
// the 42P01: the callback's disconnect() deferred its drain and wrote nothing, and the link's loss kept it as its own.
TEST(PgsqlStartupError, ADisconnectFromTheErrorCallbackOfAFailedQueryIsTheClients) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(together({error_response("ERROR", "42P01", "relation \"missing_table\" does not exist"), ready_for_query()})),
          read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string in_callback, after_disconnect;
    db.execute("SELECT * FROM missing_table", qb::pg::discard_query, [&in_callback, &after_disconnect, &db](qb::pg::error::db_error const &e) {
        in_callback = e.code;
        db.disconnect();
        after_disconnect = db.error().what(); // under the callback, before the teardown
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen, &backend] { return !seen.downs.empty() && backend.ended(); }, 10s))
        << "the connection never went down, or the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_EQ(in_callback, "42P01");
    EXPECT_EQ(after_disconnect, "database disconnected by client") << "error() under the callback, after its disconnect()";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() after the callback's disconnect() (" << o.code << ")";
    EXPECT_FALSE(o.from_server);
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "on_disconnected";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// The same from the error callback of the client's own refusal (an unknown prepared statement, called back from
// execute() itself): the teardown runs inside that callback, on_disconnected with it -- both read the client's end.
TEST(PgsqlStartupError, ADisconnectFromTheErrorCallbackOfTheClientsRefusalIsTheClients) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string refused;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&refused, &db](qb::pg::error::db_error const &e) {
        refused = e.what();
        db.disconnect();
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen, &backend] { return !seen.downs.empty() && backend.ended(); }, 10s))
        << "the connection never went down, or the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_FALSE(refused.empty()) << "the client did not refuse the unknown statement from execute()";
    EXPECT_NE(refused, "database disconnected by client") << "the callback was handed the client's end, not its refusal";
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() after the callback's disconnect()";
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "on_disconnected";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// From a SUCCESS callback, after an earlier query of the session failed (42P01): error() held that earlier error, which
// a success never resets; the session's end is the client's.
TEST(PgsqlStartupError, ADisconnectFromASuccessCallbackAfterAFailedQueryIsTheClients) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(together({error_response("ERROR", "42P01", "relation \"missing_table\" does not exist"), ready_for_query()})), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string first, held_before;
    bool        answered = false;
    db.execute("SELECT * FROM missing_table", qb::pg::discard_query, [&first](qb::pg::error::db_error const &e) { first = e.code; });
    db.execute(
        "SELECT 0",
        [&answered, &held_before, &db](qb::pg::transaction &, qb::pg::results) {
            answered    = true;
            held_before = db.error().code; // what error() held when the success callback ran
            db.disconnect();
        },
        qb::pg::discard_error);
    EXPECT_TRUE(qb::pg::test::pump_until([&seen, &backend] { return !seen.downs.empty() && backend.ended(); }, 10s))
        << "the connection never went down, or the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    EXPECT_TRUE(o.scripted) << "the backend did not read the two queries, or the client did not close the link";
    EXPECT_EQ(first, "42P01");
    EXPECT_TRUE(answered);
    EXPECT_EQ(held_before, "42P01") << "error() did not hold the earlier query's error when the success callback ran";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() after the success callback's disconnect() (" << o.code << ")";
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "on_disconnected";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// The rule's scope: disconnect() on a connection already `down` -- a ready link the peer closed, no policy -- ends no
// session: error() keeps the loss it holds, the down reason stays the loss's, and nothing is said again.
TEST(PgsqlStartupError, ADisconnectWithNoSessionToEndKeepsTheError) {
    Backend backend({{say(authentication_ok()), say(ready_for_query())}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    ASSERT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s)) << "the connection never went down";
    ASSERT_EQ(std::string{db.error().what()}, "database disconnected") << "the loss is not error()'s before disconnect()";
    db.disconnect();
    const auto o = outcome_of(backend, db, false);
    EXPECT_TRUE(o.scripted);
    EXPECT_EQ(o.what, "database disconnected") << "disconnect() with no session to end rewrote error()";
    EXPECT_EQ(o.reason, qb::io::down_reason::peer) << "disconnect() on a down connection changed its reason";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer}));
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer}));
}

// Under AddressSanitizer (the last release has it too): the client's refusal of
// an unknown statement is called back from execute() itself, outside the read dispatch, so its disconnect() completes
// the teardown inside the call and nothing was owed any more: a connect() awaited under that callback installed its
// link at once, and the new session's first ReadyForQuery popped the Transaction that owns the callback -- its closure
// freed under it. No link is installed while a completion callback of this connection runs: the attempt waits for its
// return, its own deadline at most, so the callback's connect() answers false at that deadline, no StartupMessage
// having left; once the callback has returned, a connect() goes through.
TEST(PgsqlStartupError, AConnectAwaitedUnderTheRefusalsCallbackAfterItsDisconnectInstallsNoLink) {
    Backend backend({kHeldSession, may_not_start(kHeldSession), kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(with_deadline(backend, kShortDeadline))));
    int          marker = 0, startups_under = 0;
    bool         called = false, up = true;
    std::string  under;
    qb::duration waited{};
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query,
               [&, guard = std::make_shared<int>(7)](qb::pg::error::db_error const &) {
                   called = true;
                   db.disconnect();
                   const auto before = std::chrono::steady_clock::now();
                   up                = static_cast<bool>(qb::io::async::run_sync(db.connect()));
                   waited            = std::chrono::duration_cast<qb::duration>(std::chrono::steady_clock::now() - before);
                   under             = db.error().what();
                   startups_under    = backend.startups();
                   marker            = *guard; // the closure's own capture, read once connect() answered under it
               });
    ASSERT_TRUE(called) << "the client did not refuse the unknown statement from execute()";
    EXPECT_FALSE(up) << "a link was installed under the callback";
    EXPECT_EQ(marker, 7);
    EXPECT_EQ(startups_under, 1) << "a StartupMessage left under the callback";
    EXPECT_GE(waited, kShortDeadline / 2) << "connect() answered long before the attempt's deadline";
    EXPECT_LT(waited, 5s) << "connect() answered long after the attempt's deadline";
    EXPECT_EQ(under, kCallbackHeld);
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::peer) << "the attempt the callback awaited is the last thing that ended";
    EXPECT_EQ(std::string{db.error().what()}, kCallbackHeld) << "error() once the callback returned and its disconnect() drained";
    // The callback has returned: nothing holds a link any more.
    ASSERT_TRUE(qb::io::async::run_sync(db.connect())) << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the session connected after the callback answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.unstarted(), 1) << "the connection made under the callback was not closed unstarted";
    EXPECT_EQ(backend.startups(), 2);
}

// The same callback, its connect() begun and the loop run for a while, not awaited to its end: nothing comes up under
// the callback, and the attempt goes on once it has returned -- that return resumes it -- on a session that answers:
// the drain of the old session, run at the callback's return, failed none of its work and left it accepting queries.
TEST(PgsqlStartupError, AConnectBegunUnderTheRefusalsCallbackAfterItsDisconnectCompletesOnceItReturned) {
    Backend backend({kHeldSession, kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto said           = std::make_shared<Said>();
    bool answered_under = true;
    int  startups_under = 0;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.disconnect();
        qb::io::async::coro_scheduler().spawn(connect_again_in_a_coroutine(db, said));
        (void) qb::pg::test::pump_until([&said] { return said->answered; }, kShortDeadline); // the loop turns under the callback
        answered_under = said->answered;
        startups_under = backend.startups();
    });
    EXPECT_FALSE(answered_under) << "connect() answered under the callback: " << said->ok;
    EXPECT_EQ(startups_under, 1) << "a StartupMessage left under the callback";
    // Half the attempt's deadline: an attempt that nothing let go when the callback returned would answer only then.
    ASSERT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 5s)) << "the callback's return did not let the attempt go";
    EXPECT_TRUE(said->ok) << db.error().what();
    EXPECT_EQ(db.state(), qb::io::connection_state::ready);
    EXPECT_EQ(answer_of(db), 1) << "the session that came up after the callback answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.startups(), 2);
}

// An adoption waits as an attempt does: `connect(dsn, raw_io)` awaited under that callback hands its transport to no
// session, and answers false at the connection's `connect_timeout`, the transport closed unstarted.
TEST(PgsqlStartupError, AnAdoptionAwaitedUnderTheRefusalsCallbackAfterItsDisconnectInstallsNoLink) {
    Backend backend({kHeldSession, may_not_start(kHeldSession)});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(with_deadline(backend, kShortDeadline))));
    bool        called = false, opened = false, up = true;
    int         startups_under = 0;
    std::string under;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        called = true;
        qb::io::tcp::socket fresh;
        opened = fresh.connect_v4("127.0.0.1", backend.port()) == 0;
        // Made while the connection is ready: it keeps its options -- the short deadline -- and adopts once awaited.
        auto adoption = db.connect(backend.dsn(), std::move(fresh));
        db.disconnect();
        up             = static_cast<bool>(qb::io::async::run_sync(std::move(adoption)));
        under          = db.error().what();
        startups_under = backend.startups();
    });
    ASSERT_TRUE(called) << "the client did not refuse the unknown statement from execute()";
    ASSERT_TRUE(opened) << "no transport to the backend: the case tests nothing";
    EXPECT_FALSE(up) << "the adopted transport became a link under the callback";
    EXPECT_EQ(startups_under, 1) << "a StartupMessage left under the callback";
    EXPECT_EQ(under, kCallbackHeld);
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the transport close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.unstarted(), 1) << "the adopted transport was not closed unstarted";
}

// The first of the two other shapes traced to the same gate, run: no disconnect() at all -- that callback
// runs the loop, the link is lost under it and a policy is armed: the run's first attempt installed its link under the
// callback (the same use-after-free). It waits for the callback's return as a connect()'s attempt does.
TEST(PgsqlStartupError, ARunsAttemptWaitsForTheCallbackItsLinkWasLostUnder) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), until_released()}, kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    int connected = 0;
    db.on_connected([&connected] { ++connected; });
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(3).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(5s));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool lost_under      = false;
    int  connected_under = 0, startups_under = 0;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        backend.release(); // the backend closes the link now: lost under this callback, the run starts under it
        lost_under = qb::pg::test::pump_until([&seen] { return !seen.disconnects.empty(); }, 10s);
        (void) qb::pg::test::pump_until([&connected] { return connected == 2; }, kShortDeadline);
        connected_under = connected;
        startups_under  = backend.startups();
    });
    ASSERT_TRUE(lost_under) << "the link's loss was not read under the callback: the case tests nothing";
    EXPECT_EQ(connected_under, 1) << "the run's attempt became ready under the callback";
    EXPECT_EQ(startups_under, 1) << "a StartupMessage left under the callback";
    ASSERT_TRUE(qb::pg::test::pump_until([&connected] { return connected == 2; }, 10s)) << "the run never reconnected: " << db.error().what();
    EXPECT_EQ(db.state(), qb::io::connection_state::ready);
    EXPECT_EQ(answer_of(db), 1) << "the session the run brought up answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.startups(), 2);
}

// The second: disconnect() outside any callback, a query in flight. It fails that query before it drops the link, so
// the query's error callback ran with the old link still installed: a connect() awaited there installed a link over it
// (the same use-after-free), and the link disconnect() then dropped was the new one -- `ready` left with no link. The
// connect() names a second backend: the first one is still held by the link disconnect() has not dropped yet.
TEST(PgsqlStartupError, AConnectAwaitedUnderTheErrorCallbackOfADisconnectInstallsNoLink) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    Backend next({may_not_start(kHeldSession), kAnsweringSession});
    ASSERT_TRUE(backend.listening() && next.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string failed_with, under;
    bool        up             = true;
    int         startups_under = -1;
    db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
        failed_with    = e.what();
        up             = static_cast<bool>(qb::io::async::run_sync(db.connect(with_deadline(next, kShortDeadline))));
        under          = db.error().what();
        startups_under = next.startups();
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the query never reached the backend";
    db.disconnect();
    EXPECT_EQ(failed_with, "database disconnected by client") << "the query in flight was not failed by disconnect()";
    EXPECT_FALSE(up) << "a link was installed under the callback, over the link disconnect() was ending";
    EXPECT_EQ(startups_under, 0) << "a StartupMessage left under the callback";
    EXPECT_EQ(under, kCallbackHeld);
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect())) << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the session connected after disconnect() answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend, &next] { return backend.ended() && next.ended(); }, 10s))
        << "a backend never saw the client's close";
    backend.join();
    next.join();
    EXPECT_TRUE(backend.scripted() && next.scripted());
    EXPECT_EQ(next.unstarted(), 1) << "the connection made under the callback was not closed unstarted";
    EXPECT_EQ(next.startups(), 1);
}

// The failure callback of a query QUEUED behind the one in flight runs from disconnect()'s drain, the old link still
// installed too: a connect() awaited there waits as well.
TEST(PgsqlStartupError, AConnectAwaitedUnderADrainedCallbackOfADisconnectInstallsNoLink) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    Backend next({may_not_start(kHeldSession), kAnsweringSession});
    ASSERT_TRUE(backend.listening() && next.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string drained_with, under;
    bool        up = true;
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
        drained_with = e.what();
        up           = static_cast<bool>(qb::io::async::run_sync(db.connect(with_deadline(next, kShortDeadline))));
        under        = db.error().what();
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the first query never reached the backend";
    db.disconnect();
    EXPECT_EQ(drained_with, "database disconnected by client") << "the queued query was not drained by disconnect()";
    EXPECT_FALSE(up) << "a link was installed under the drained callback, over the link disconnect() was ending";
    EXPECT_EQ(under, kCallbackHeld);
    EXPECT_EQ(db.state(), qb::io::connection_state::down) << "the connection reads ready with no link";
    ASSERT_TRUE(qb::io::async::run_sync(db.connect())) << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the session connected after disconnect() answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend, &next] { return backend.ended() && next.ended(); }, 10s))
        << "a backend never saw the client's close";
    backend.join();
    next.join();
    EXPECT_TRUE(backend.scripted() && next.scripted());
    EXPECT_EQ(next.unstarted(), 1) << "the connection made under the callback was not closed unstarted";
}

// An attempt let go by one callback's return looks again when it runs: here the error callback of the query in flight
// begins a connect() and returns, and the failure callback of the query queued behind it -- the drain, the old link
// still installed -- runs the loop. The attempt runs there, finds a callback on the stack again, and waits on; it goes
// on once disconnect() is over.
TEST(PgsqlStartupError, AnAttemptLetGoByOneCallbackWaitsForTheNext) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    Backend next({kAnsweringSession});
    ASSERT_TRUE(backend.listening() && next.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto said                 = std::make_shared<Said>();
    bool answered_under_first = true, answered_under_second = true;
    int  startups_under_second = -1;
    db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, next.dsn(), said));
        (void) qb::pg::test::pump_until([&said] { return said->answered; }, kShortDeadline);
        answered_under_first = said->answered;
    });
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        (void) qb::pg::test::pump_until([&said] { return said->answered; }, kShortDeadline);
        answered_under_second = said->answered;
        startups_under_second = next.startups();
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the first query never reached the backend";
    db.disconnect();
    EXPECT_FALSE(answered_under_first) << "connect() answered under the error callback of the query in flight: " << said->ok;
    EXPECT_FALSE(answered_under_second) << "connect() answered under the drained callback: " << said->ok;
    EXPECT_EQ(startups_under_second, 0) << "a StartupMessage left under the drained callback";
    // Half the attempt's deadline: an attempt that the teardown's end did not let go would answer only then.
    ASSERT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 5s)) << "the end of disconnect() did not let the attempt go";
    EXPECT_TRUE(said->ok) << db.error().what();
    EXPECT_EQ(db.state(), qb::io::connection_state::ready);
    EXPECT_EQ(answer_of(db), 1) << "the session that came up after disconnect() answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend, &next] { return backend.ended() && next.ended(); }, 10s))
        << "a backend never saw the client's close";
    backend.join();
    next.join();
    EXPECT_TRUE(backend.scripted() && next.scripted());
    EXPECT_EQ(next.startups(), 1);
}

// And from the drain a callback's disconnect() defers to that callback's return: the failure callback of a query the
// refusal's callback queued before it disconnected. The lines after that drain reset the session's state -- a session
// brought up under the drain was the one they reset.
TEST(PgsqlStartupError, AConnectAwaitedUnderADrainedCallbackOfTheRefusalsDisconnectInstallsNoLink) {
    Backend backend({kHeldSession, may_not_start(kHeldSession), kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(with_deadline(backend, kShortDeadline))));
    std::string drained_with, under;
    bool        up = true;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
            drained_with = e.what();
            up           = static_cast<bool>(qb::io::async::run_sync(db.connect()));
            under        = db.error().what();
        });
        db.disconnect();
    });
    EXPECT_EQ(drained_with, "database disconnected by client") << "the queued query was not drained at the callback's return";
    EXPECT_FALSE(up) << "a link was installed under the drained callback";
    EXPECT_EQ(under, kCallbackHeld);
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect())) << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the session connected after the drain answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.unstarted(), 1) << "the connection made under the drained callback was not closed unstarted";
}

// Where the rule stops: the failure callback of a query REFUSED AT ONCE, on a connection that is not ready, runs from
// the call that submitted it, with nothing of the connection on the stack -- no dispatch, no teardown, no queued owner
// (the refused command is the caller's). A connect() awaited there goes through, as it always did: the handler that
// reconnects where its query was refused.
TEST(PgsqlStartupError, AConnectAwaitedUnderTheCallbackOfARefusedPushGoesThrough) {
    Backend backend({kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    std::string           refused;
    bool                  up = false;
    db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
        refused = e.what();
        up      = static_cast<bool>(qb::io::async::run_sync(db.connect(backend.dsn())));
    });
    EXPECT_EQ(refused, "connection is not established; query rejected (the handle is disconnected)");
    EXPECT_TRUE(up) << "connect() awaited under the callback of a refused push: " << db.error().what();
    EXPECT_EQ(db.state(), qb::io::connection_state::ready);
    EXPECT_EQ(answer_of(db), 1) << "the session connected under that callback answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// The wait is bounded, whatever holds the link: a query callback of the read dispatch that disconnects, then waits for
// its own connect(), held the teardown that attempt waited for -- for ever. connect() answers false at the attempt's
// deadline, under the callback; the teardown runs when the callback returns, and a connect() then goes through.
TEST(PgsqlStartupError, AConnectAwaitedUnderAQueryCallbackOfTheReadDispatchAnswersFalseAtItsDeadline) {
    Backend backend({kAnsweringSession, may_not_start(kHeldSession), kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(with_deadline(backend, kShortDeadline))));
    auto        said   = std::make_shared<Said>();
    bool        called = false, answered_under = false;
    std::string under;
    db.execute(
        "SELECT 0",
        [&](qb::pg::transaction &, qb::pg::results) {
            called = true;
            db.disconnect();
            qb::io::async::coro_scheduler().spawn(connect_again_in_a_coroutine(db, said));
            // Ten times the deadline, never run_sync(): without the bound this case would hang instead of failing.
            answered_under = qb::pg::test::pump_until([&said] { return said->answered; }, 10 * kShortDeadline);
            under          = db.error().what();
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&called] { return called; }, 10s)) << "the query was never answered";
    EXPECT_TRUE(answered_under) << "connect() did not answer under the callback within ten times its deadline";
    ASSERT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "connect() never answered";
    EXPECT_FALSE(said->ok) << "connect() came up although it was awaited under the callback of the link it replaces";
    EXPECT_EQ(under, kTeardownHeld);
    // The old link was ended by the client, whatever the attempt that failed before its teardown ran.
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user})) << "on_disconnected of the old link";
    // The callback has returned and the old link's teardown has run: the connection is down as the attempt held under
    // the callback left it -- its deadline, a failure of the attempt --, and a connect() goes through.
    ASSERT_EQ(db.state(), qb::io::connection_state::down) << "the connection is not down once the callback returned";
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::peer) << "what the attempt held under the callback ended with";
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer})) << "on_down";
    ASSERT_TRUE(qb::io::async::run_sync(db.connect())) << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the session connected after the callback answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// What waited for a link's teardown is let go where that teardown ends. A query callback of the read dispatch
// disconnects -- the teardown is owed to the dispatch's return --, begins a connect() and runs the loop a moment: the
// attempt waits. When the callback returns the teardown is still owed; the attempt goes on when it is over, not at its
// deadline (10 s here).
TEST(PgsqlStartupError, AConnectBegunUnderAQueryCallbackOfTheReadDispatchCompletesOnceItsTeardownIsOver) {
    Backend backend({kAnsweringSession, kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto said   = std::make_shared<Said>();
    bool called = false, answered_under = true;
    db.execute(
        "SELECT 0",
        [&](qb::pg::transaction &, qb::pg::results) {
            called = true;
            db.disconnect();
            qb::io::async::coro_scheduler().spawn(connect_again_in_a_coroutine(db, said));
            qb::pg::test::pump_for(50ms); // the transport is made: the attempt waits for the teardown of the old link
            answered_under = said->answered;
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&called] { return called; }, 10s)) << "the query was never answered";
    EXPECT_FALSE(answered_under) << "connect() answered under the callback";
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 2s))
        << "the attempt was not let go when the old link's teardown ended: it waits for its deadline";
    EXPECT_TRUE(said->ok) << "the connect() begun under the callback did not come up: " << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the session connected after the callback answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// The cause of a link's end is the one it was dropped with, whatever fails before its teardown runs. A query callback
// of the read dispatch disconnects -- the teardown runs after it returns --, then begins a connect() to a port nobody
// listens on and runs the loop: that attempt fails under the callback and named its own cause where the teardown reads
// the link's. The client's end read as the peer's: on_disconnected(peer), and, a policy being armed, a reconnection
// run started after a disconnect().
TEST(PgsqlStartupError, ADisconnectKeepsItsCauseThroughAnAttemptThatFailsBeforeItsTeardown) {
    Backend backend({kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    std::uint16_t dead_port = 0;
    {
        qb::io::tcp::listener gone; // a port that was free a moment ago: nobody listens on it
        ASSERT_EQ(gone.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        dead_port = gone.local_endpoint().port();
        gone.disconnect();
    }
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(2).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(1s));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto said   = std::make_shared<Said>();
    bool called = false, answered_under = false;
    db.execute(
        "SELECT 0",
        [&](qb::pg::transaction &, qb::pg::results) {
            called = true;
            db.disconnect();
            qb::io::async::coro_scheduler().spawn(
                connect_in_a_coroutine(db, "tcp://test:test@127.0.0.1:" + std::to_string(dead_port) + "[test]", said));
            answered_under = qb::pg::test::pump_until([&said] { return said->answered; }, 10s);
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&called] { return called; }, 10s)) << "the query was never answered";
    ASSERT_TRUE(answered_under) << "the connect() to a dead port did not fail under the callback: the case tests nothing";
    EXPECT_FALSE(said->ok);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    qb::pg::test::pump_for(100ms); // a run, if one started, makes its attempts 10 ms apart
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}))
        << "on_disconnected of the link the client ended";
    // Down once, by the attempt that failed; a run that started after the disconnect() ends it a second time, spent.
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer})) << "a reconnection run started after a disconnect()";
    EXPECT_FALSE(db.is_reconnecting());
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// A second barrier, for what the wait cannot hold: the queue does not advance under a completion callback. The
// refusal's callback, called outside the read dispatch, runs the loop, and the peer sends a ReadyForQuery no query
// asked for (not PostgreSQL): the queue advanced -- it popped the Transaction that owns the callback, with no new link
// at all, and sent the query queued behind it under the callback. Nothing leaves before the callback returns; then
// the frame that called it goes on with the queue.
TEST(PgsqlStartupError, AReadyForQueryReadUnderTheRefusalsCallbackAdvancesNoQueue) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), until_released(), say(ready_for_query()), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    int  marker = 0, queries_under = -1, answered = 0, failed = 0;
    bool read_under = false, answered_under = true;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query,
               [&, guard = std::make_shared<int>(7)](qb::pg::error::db_error const &) {
                   db.execute(
                       "SELECT 0", [&answered](qb::pg::transaction &, qb::pg::results) { ++answered; },
                       [&failed](qb::pg::error::db_error const &) { ++failed; });
                   const auto before = db.stats().bytes_received;
                   backend.release(); // the ReadyForQuery leaves now
                   read_under = qb::pg::test::pump_until([&db, before] { return db.stats().bytes_received > before; }, 10s);
                   (void) qb::pg::test::pump_until([&backend] { return backend.queries() != 0; }, kShortDeadline);
                   queries_under  = backend.queries();
                   answered_under = answered + failed != 0;
                   marker         = *guard; // the closure's own capture, read once the ReadyForQuery was dispatched under it
               });
    ASSERT_TRUE(read_under) << "the ReadyForQuery was not read under the callback: the case tests nothing";
    EXPECT_EQ(marker, 7);
    EXPECT_EQ(queries_under, 0) << "the queued query left under the callback";
    EXPECT_FALSE(answered_under) << "the queued query completed under the callback of the one before it";
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return answered + failed != 0; }, 10s)) << "the queue did not go on after the callback";
    EXPECT_EQ(answered, 1);
    EXPECT_EQ(failed, 0);
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// The same under a fluent callback run from its own call -- then() on an idle ready connection --: the queue popped
// the query queued behind it, unsent and uncalled (and the front of an empty queue when there was none).
TEST(PgsqlStartupError, AReadyForQueryReadUnderAThenCallbackRunFromItsCallAdvancesNoQueue) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), until_released(), say(ready_for_query()), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    int  marker = 0, answered = 0, failed = 0;
    bool read_under = false, answered_under = true;
    db.then([&, guard = std::make_shared<int>(7)](qb::pg::transaction &) {
        db.execute(
            "SELECT 0", [&answered](qb::pg::transaction &, qb::pg::results) { ++answered; },
            [&failed](qb::pg::error::db_error const &) { ++failed; });
        const auto before = db.stats().bytes_received;
        backend.release(); // the ReadyForQuery leaves now
        read_under     = qb::pg::test::pump_until([&db, before] { return db.stats().bytes_received > before; }, 10s);
        answered_under = answered + failed != 0;
        marker         = *guard;
    });
    ASSERT_TRUE(read_under) << "the ReadyForQuery was not read under the callback: the case tests nothing";
    EXPECT_EQ(marker, 7);
    EXPECT_FALSE(answered_under);
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return answered + failed != 0; }, 10s)) << "the query queued under the callback was dropped";
    EXPECT_EQ(answered, 1);
    EXPECT_EQ(failed, 0);
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// disconnect() outside any callback fails the query in flight, then drains what is queued behind it, the link still
// open: the answer the server had sent to the first query, read while a drained callback runs the loop, was handed to
// that query's Transaction -- destroyed by then, the current command being reset only after the drain. It is reset
// before it: the answer of a query the client has failed finds no command.
TEST(PgsqlStartupError, TheAnswerOfTheQueryInFlightReadUnderADrainedCallbackOfADisconnectFindsNoCommand) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), until_released(),
          say(together({command_complete("SELECT 1"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    int  first = 0, second = 0;
    bool read_under = false;
    db.execute("SELECT 1", qb::pg::discard_query, [&first](qb::pg::error::db_error const &) { ++first; });
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        ++second;
        const auto before = db.stats().bytes_received;
        backend.release(); // the answer to the first query leaves now
        read_under = qb::pg::test::pump_until([&db, before] { return db.stats().bytes_received > before; }, 10s);
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the first query never reached the backend";
    db.disconnect();
    EXPECT_EQ(first, 1);
    EXPECT_EQ(second, 1);
    ASSERT_TRUE(read_under) << "the answer was not read under the drained callback: the case tests nothing";
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// The error the client's own refusal hands its callback was the
// connection's error() itself -- a reference to it --, which a disconnect() made by that callback rewrote at the
// time: the callback's own argument read "database disconnected by client" after it, and a what() pointer taken before
// it pointed at storage the assignment had released. The callback is handed a value that is not error().
TEST(PgsqlStartupError, TheRefusalsCallbackKeepsTheErrorItWasHandedThroughItsDisconnect) {
    Backend backend({kHeldSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string before, after, held_after;
    bool        is_the_connections_error = true;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
        is_the_connections_error = &e == &db.error();
        before                   = e.what();
        const char *held         = e.what(); // into the error the callback was handed
        db.disconnect();
        after      = e.what();
        held_after = held; // released storage on the code as it was (AddressSanitizer)
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen, &backend] { return !seen.downs.empty() && backend.ended(); }, 10s))
        << "the connection never went down, or the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_FALSE(before.empty()) << "the client did not refuse the unknown statement from execute()";
    EXPECT_NE(before, "database disconnected by client");
    EXPECT_FALSE(is_the_connections_error) << "the callback was handed the connection's error() itself";
    EXPECT_EQ(after, before) << "the callback's own argument changed under it";
    EXPECT_EQ(held_after, before) << "what() of the callback's argument, taken before its disconnect()";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() after the callback's disconnect()";
}

// The same for the fluent `.error()` of the connection -- the documented handler of a failed chain, called with the
// root's error(): the 42P01 the server sent read no SQLSTATE and no server fields after the callback's disconnect().
// And a disconnect() made from a fluent `.error()` callback follows the rule -- error() and
// on_disconnected read the client's end.
TEST(PgsqlStartupError, TheFluentErrorCallbackKeepsTheErrorItWasHandedThroughItsDisconnect) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(together({error_response("ERROR", "42P01", "relation \"missing_table\" does not exist"), ready_for_query()})),
          read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string code_before, code_after, what_before, held_after;
    bool        called = false, is_the_connections_error = true, fields_before = false, fields_after = false;
    db.execute("SELECT * FROM missing_table", qb::pg::discard_query, qb::pg::discard_error).error([&](qb::pg::error::db_error const &e) {
        called                   = true;
        is_the_connections_error = &e == &db.error();
        code_before              = e.code;
        what_before              = e.what();
        fields_before            = e.server_fields() != nullptr;
        const char *held         = e.what();
        db.disconnect();
        code_after   = e.code;
        fields_after = e.server_fields() != nullptr;
        held_after   = held; // released storage on the code as it was (AddressSanitizer)
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen, &backend] { return !seen.downs.empty() && backend.ended(); }, 10s))
        << "the connection never went down, or the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(called) << "the fluent error callback never ran";
    EXPECT_EQ(code_before, "42P01");
    EXPECT_TRUE(fields_before);
    EXPECT_FALSE(is_the_connections_error) << "the callback was handed the connection's error() itself";
    EXPECT_EQ(code_after, "42P01") << "the callback's own argument changed under it";
    EXPECT_TRUE(fields_after) << "the callback's own argument lost the server's fields";
    EXPECT_EQ(held_after, what_before) << "what() of the callback's argument, taken before its disconnect()";
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() after the fluent callback's disconnect() (" << o.code << ")";
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "on_disconnected";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// "By client" was not the last word of a disconnect() whose drain
// runs a failure callback that submits again -- the refused push wrote the connection's error after the client's end:
// error() and on_disconnected read "connection is not established; query rejected (the handle is disconnected)". Once
// disconnect()'s teardown and its drains are over, error() reads the client's end. Here the first query's error
// callback disconnects (the read dispatch: the drain runs at its return, the teardown after it).
TEST(PgsqlStartupError, ADrainedCallbackThatSubmitsAgainDoesNotTakeTheClientsEndFromError) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(together({error_response("ERROR", "42P01", "relation \"missing_table\" does not exist"), ready_for_query()})),
          read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    int         drained = 0;
    std::string refused;
    db.execute("SELECT * FROM missing_table", qb::pg::discard_query, [&db](qb::pg::error::db_error const &) { db.disconnect(); });
    db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        ++drained;
        db.execute("SELECT 2", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen, &backend] { return !seen.downs.empty() && backend.ended(); }, 10s))
        << "the connection never went down, or the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_EQ(drained, 1) << "the queued query was not drained once";
    ASSERT_FALSE(refused.empty()) << "the drained callback's query was not refused: the case tests nothing";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() after the drain";
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "on_disconnected";
    EXPECT_EQ(seen.at_down, "database disconnected by client") << "on_down";
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// The same outside any callback: disconnect() fails the query in flight, whose error callback submits again, then
// drops the link -- on_disconnected, called from that drop, read the refused push.
TEST(PgsqlStartupError, ADisconnectWhoseErrorCallbackSubmitsAgainIsTheClients) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string failed_with, refused;
    db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
        failed_with = e.what();
        db.execute("SELECT 2", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &again) { refused = again.what(); });
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the query never reached the backend";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    EXPECT_EQ(failed_with, "database disconnected by client");
    ASSERT_FALSE(refused.empty()) << "the error callback's query was not refused: the case tests nothing";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() after disconnect()";
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "on_disconnected";
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
}

// And a fluent `.then()` callback that disconnects, then throws: what it threw was written up to the connection after
// the client's end. (A disconnect() made from a fluent `.then()` callback.)
TEST(PgsqlStartupError, ADisconnectFromAThenCallbackThatThrowsIsTheClients) {
    Backend backend({kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool called = false;
    db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error).then([&](qb::pg::transaction &) {
        called = true;
        db.disconnect();
        throw std::runtime_error("thrown after the disconnect");
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen, &backend] { return !seen.downs.empty() && backend.ended(); }, 10s))
        << "the connection never went down, or the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(called) << "the fluent callback never ran";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() after the fluent callback's disconnect() and its throw";
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "on_disconnected";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// A disconnect() made from a fluent `.then()` callback that returns: the rule holds -- the client's end
// in error() under the callback, in on_disconnected and once down.
TEST(PgsqlStartupError, ADisconnectFromAThenCallbackIsTheClients) {
    Backend backend({kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        called = false;
    std::string after_disconnect;
    db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error).then([&](qb::pg::transaction &) {
        called = true;
        db.disconnect();
        after_disconnect = db.error().what(); // under the callback, before the teardown
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen, &backend] { return !seen.downs.empty() && backend.ended(); }, 10s))
        << "the connection never went down, or the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(called) << "the fluent callback never ran";
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_EQ(after_disconnect, "database disconnected by client") << "error() under the fluent callback, after its disconnect()";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() after the fluent callback's disconnect()";
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "on_disconnected";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// The rule's exception holds through a drain as well: the server's FATAL (57P05, unprompted) is read under the
// client's own refusal callback, which runs the loop, then disconnects; the query it had queued is drained at its
// return and its failure callback submits again. The teardown ran inside the callback's disconnect() -- it restored
// the FATAL there --, so the refused push of the drain was the last write: error() read it, not the FATAL.
TEST(PgsqlStartupError, ADrainedCallbackThatSubmitsAgainDoesNotTakeTheServersFatalFromError) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), until_released(),
          say(fatal("57P05", "terminating connection due to idle-session timeout")), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        read_under = false, lost_before = true;
    std::string refused;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
            db.execute("SELECT 2", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
        });
        backend.release(); // the FATAL leaves now; the backend holds the link
        read_under  = qb::pg::test::pump_until([&db] { return std::string{db.error().code} == "57P05"; }, 10s);
        lost_before = !seen.disconnects.empty();
        db.disconnect();
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(read_under) << "the FATAL was not read under the callback: the case tests nothing";
    ASSERT_FALSE(lost_before) << "the link was lost before disconnect(): the case tests nothing";
    ASSERT_FALSE(refused.empty()) << "the drained callback's query was not refused: the case tests nothing";
    EXPECT_EQ(o.code, "57P05") << "error() after the drain: " << o.what;
    EXPECT_TRUE(o.from_server);
    EXPECT_EQ(seen.code_at_disconnected, "57P05") << "on_disconnected read " << seen.at_disconnected;
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// "A run between two attempts" -- no session, no link, the last attempt's error in
// error() -- keeps that error through disconnect(), as before: the client ended no session there.
TEST(PgsqlStartupError, ADisconnectBetweenTwoAttemptsKeepsTheLastAttemptsError) {
    Backend backend({kTooManyForRole}, 100ms);
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    std::vector<std::string> between;
    auto                     said = std::make_shared<Said>();
    // The run's wait between its attempts: disconnect() falls inside it and lets it go -- the run answers at the next pass.
    auto policy = two_attempts(db, between).with_initial_delay(500ms);
    qb::io::async::coro_scheduler().spawn(run_in_a_coroutine(db, backend.dsn(), std::move(policy), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&between] { return between.size() == 1; }, 10s)) << "the first attempt never failed";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the run is not between two attempts";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "the run never answered";
    const auto o = outcome_of(backend, db, said->ok);
    EXPECT_EQ(o.startups, 1);
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "53300") << "error() after disconnect() between two attempts: " << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
}

// The same for attempts that never had a link: the first attempt of a run fails on its transport -- nobody listens
// there --, which is an error of that run, and a disconnect() in the wait before the second attempt keeps it. (What
// tells it from a connect() that has no error of its own YET is that an attempt of it has ended.)
TEST(PgsqlStartupError, ADisconnectBetweenTwoAttemptsThatHadNoLinkKeepsTheLastAttemptsError) {
    const auto dead_port = a_port_nobody_listens_on();
    ASSERT_NE(dead_port, 0);
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    std::vector<std::string> between;
    auto                     said   = std::make_shared<Said>();
    auto                     policy = two_attempts(db, between).with_initial_delay(500ms);
    qb::io::async::coro_scheduler().spawn(run_in_a_coroutine(db, dsn_of(dead_port), std::move(policy), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&between] { return between.size() == 1; }, 10s)) << "the first attempt never failed";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the run is not between two attempts";
    ASSERT_EQ(between.front(), "connection / TLS handshake failed") << "the first attempt did not fail on its transport";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "the run never answered";
    EXPECT_FALSE(said->ok);
    EXPECT_EQ(std::string{db.error().what()}, "connection / TLS handshake failed") << "error() after disconnect() between two attempts";
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
}

// And once an attempt has installed its link, error() is that attempt's own, on a first connect() as on any: a hook
// whose query the server answers with a FATAL, and which then disconnects -- the session the server's error ended
// keeps that error through the client's disconnect().
TEST(PgsqlStartupError, ADisconnectFromTheHookAfterAFatalAnsweredItsQueryKeepsTheFatal) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText)), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    std::string reply;
    db.set_handshake([&db, &reply](qb::pg::handshake_session &hs) { return disconnecting_hook(hs, &db, &reply); });
    const bool connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    const auto o = outcome_of(backend, db, connected);
    ASSERT_EQ(reply, kAdminText) << "the hook's query was not failed by the server's FATAL: the case tests nothing";
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "57P01") << "error() is not the server's FATAL: " << o.what;
    EXPECT_TRUE(o.from_server);
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
}

// The wait of a run between two attempts ends when the run is superseded. disconnect() left the connection down(user)
// at once and the run asleep: the coroutine that awaits connect_with_retry() was resumed when the back-off was over --
// 10 s here, the policy's `max_delay` at worst. The run answers false at the caller's next loop pass.
TEST(PgsqlStartupError, ADisconnectBetweenTwoAttemptsLetsTheRunAnswerAtTheNextPass) {
    const auto dead_port = a_port_nobody_listens_on();
    ASSERT_NE(dead_port, 0);
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    std::vector<std::string> between;
    auto                     said   = std::make_shared<Said>();
    const auto               frames = quiet_frames();
    auto                     policy = two_attempts(db, between).with_initial_delay(10s);
    qb::io::async::coro_scheduler().spawn(run_in_a_coroutine(db, dsn_of(dead_port), std::move(policy), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&between] { return between.size() == 1; }, 10s)) << "the first attempt never failed";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the run is not between two attempts";
    ASSERT_GT(qb::io::async::coro_scheduler().active_count(), frames) << "no coroutine of the run waits: the case tests nothing";
    db.disconnect();
    EXPECT_FALSE(said->answered) << "the run answered under disconnect(), which runs no loop pass";
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_TRUE(said->answered) << "the run did not answer at the caller's next loop pass: it waits for its back-off, 10 s";
    EXPECT_FALSE(said->ok);
    EXPECT_EQ(qb::io::async::coro_scheduler().active_count(), frames) << "a coroutine of the run is still parked";
    EXPECT_EQ(std::string{db.error().what()}, "connection / TLS handshake failed") << "the last attempt's error";
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
}

// A run between two attempts says so in the scheduler's dump. Its wait is qb-io's sleep, whose awaiter records its own
// kind when it suspends the frame: the back-off's awaiter writes the module's label AFTER it, over that record. Written
// first, the label was replaced two statements later, and a dump read "sleep", as any sleep of the program reads.
TEST(PgsqlStartupError, ADumpSaysARunBetweenTwoAttemptsWaitsOnItsBackOff) {
    const auto dead_port = a_port_nobody_listens_on();
    ASSERT_NE(dead_port, 0);
    (void) quiet_frames();
    const ThreadSuspensions recorded;
    ASSERT_TRUE(recorded.on) << "the thread's suspensions cannot be recorded: the case tests nothing";
    std::set<void const *> before; // what the thread's earlier cases left listed
    for (auto const &parked : qb::io::async::coro_scheduler().dump())
        before.insert(parked.frame);
    std::vector<std::string> between;
    auto                     said = std::make_shared<Said>();
    qb::pg::tcp::database    db;
    qb::io::async::coro_scheduler().spawn(run_in_a_coroutine(db, dsn_of(dead_port), two_attempts(db, between).with_initial_delay(10s), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&between] { return between.size() == 1; }, 10s)) << "the first attempt never failed";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the run is not between two attempts";
    std::vector<std::string> waits; // what each coroutine of the run that awaits no other coroutine waits on
    for (auto const &parked : qb::io::async::coro_scheduler().dump())
        if (parked.waits_on == nullptr && before.count(parked.frame) == 0)
            waits.emplace_back(parked.kind != nullptr ? parked.kind : "(nothing recorded)");
    EXPECT_EQ(waits, (std::vector<std::string>{"pgsql back-off"})) << "what a dump reads of a run parked between two attempts";
    db.disconnect();
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_TRUE(said->answered) << "the run did not answer at the caller's next loop pass";
}

// The same for a reconnection run, whose coroutine nobody awaits. What was true already: `is_reconnecting()` is false
// at once, and no attempt is made once the back-off is over -- the run saw that it was superseded when it woke. What
// was not: its coroutine stayed parked on the back-off until then.
TEST(PgsqlStartupError, ADisconnectBetweenTwoAttemptsOfAReconnectionRunLeavesNoRunBehind) {
    Backend backend({{say(authentication_ok()), say(ready_for_query())}, kTooManyForRole}, 5s);
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    std::vector<std::string> between;
    db.enable_auto_reconnect(two_attempts(db, between, 3).with_initial_delay(1s));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    const auto frames = quiet_frames();
    // The backend closes the ready link; the run's first attempt is failed by the server; the run waits.
    ASSERT_TRUE(qb::pg::test::pump_until([&between] { return between.size() == 1; }, 10s)) << "the run's first attempt never failed";
    ASSERT_TRUE(db.is_reconnecting()) << "no reconnection run is in progress: the case tests nothing";
    ASSERT_GT(qb::io::async::coro_scheduler().active_count(), frames) << "no coroutine of the run waits: the case tests nothing";
    db.disconnect();
    EXPECT_FALSE(db.is_reconnecting());
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_EQ(qb::io::async::coro_scheduler().active_count(), frames) << "the run's coroutine is still parked on its back-off";
    qb::pg::test::pump_for(1300ms); // past the end of the back-off, 1 s: no attempt is made then
    const auto o = outcome_of(backend, db, false);
    EXPECT_EQ(o.startups, 2) << "an attempt was made after the disconnect()";
    EXPECT_EQ(between.size(), 1u);
    EXPECT_EQ(o.code, "53300") << "error() after disconnect() between two attempts: " << o.what;
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer}));
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_FALSE(db.is_reconnecting());
}

// A connection destroyed while its run waits between two attempts lets the run go as well: the coroutine that awaits
// connect_with_retry() is answered false at the next pass, where it stayed parked for the rest of the back-off -- 10 s
// here -- with nothing left to wait for. (Under AddressSanitizer: the frames end after the connection, touching nothing
// of it.)
TEST(PgsqlStartupError, AConnectionDestroyedBetweenTwoAttemptsLetsItsRunGo) {
    const auto dead_port = a_port_nobody_listens_on();
    ASSERT_NE(dead_port, 0);
    auto                     db = std::make_unique<qb::pg::tcp::database>();
    std::vector<std::string> between;
    auto                     said   = std::make_shared<Said>();
    const auto               frames = quiet_frames();
    auto                     policy = two_attempts(*db, between).with_initial_delay(10s);
    qb::io::async::coro_scheduler().spawn(run_in_a_coroutine(*db, dsn_of(dead_port), std::move(policy), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&between] { return between.size() == 1; }, 10s)) << "the first attempt never failed";
    ASSERT_GT(qb::io::async::coro_scheduler().active_count(), frames) << "no coroutine of the run waits: the case tests nothing";
    db.reset();
    EXPECT_FALSE(said->answered) << "the run answered under the destructor";
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_TRUE(said->answered) << "the run did not answer at the next loop pass: it waits for its back-off, 10 s";
    EXPECT_FALSE(said->ok);
    EXPECT_EQ(qb::io::async::coro_scheduler().active_count(), frames) << "a coroutine of the run is still parked";
}

// And a run whose awaiting coroutine is destroyed while it waits leaves the connection by itself: the connection keeps
// nothing of a frame that is gone, and a disconnect() after it resumes nothing.
TEST(PgsqlStartupError, ARunDestroyedBetweenTwoAttemptsLeavesTheConnectionByItself) {
    const auto dead_port = a_port_nobody_listens_on();
    ASSERT_NE(dead_port, 0);
    qb::pg::tcp::database    db;
    std::vector<std::string> between;
    auto                     said      = std::make_shared<Said>();
    auto                    &scheduler = qb::io::async::coro_scheduler();
    const auto               frames    = quiet_frames();
    auto                     policy    = two_attempts(db, between).with_initial_delay(10s);
    const auto               run       = scheduler.spawn_tracked(run_in_a_coroutine(db, dsn_of(dead_port), std::move(policy), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&between] { return between.size() == 1; }, 10s)) << "the first attempt never failed";
    ASSERT_GT(scheduler.active_count(), frames) << "no coroutine of the run waits: the case tests nothing";
    scheduler.cancel_spawned(run); // the coroutine that awaited the run, and the run's frames with it
    EXPECT_EQ(scheduler.active_count(), frames) << "a coroutine of the run outlived the one that awaited it";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting);
    db.disconnect();
    qb::pg::test::pump_for(20ms);
    EXPECT_FALSE(said->answered) << "a destroyed coroutine was resumed";
    EXPECT_EQ(scheduler.active_count(), frames);
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
}

// A disconnect() names its cause before anything of the user runs. Made outside a callback with a query in flight, it
// fails that query -- the error callback runs with the link still open -- and dropped the link after, naming the cause
// there: a link the peer closed under that callback was read as the PEER's. on_disconnected(peer), and, a policy
// being armed, a reconnection run after a disconnect(); `down_reason()` `peer` without one.
TEST(PgsqlStartupError, ALinkLostUnderAFailureCallbackOfADisconnectIsTheClients) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), until_released()}}, 300ms);
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(1s));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        lost_under = false;
    std::string queued;
    db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.execute("SELECT 3", qb::pg::discard_query, qb::pg::discard_error); // refused: the handle is down
        backend.release(); // the backend closes the link now: the loss falls under this callback
        lost_under = qb::pg::test::pump_until([&seen] { return !seen.disconnects.empty(); }, 10s);
    });
    db.execute("SELECT 2", qb::pg::discard_query, [&queued](qb::pg::error::db_error const &e) { queued = e.what(); });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the query never left";
    db.disconnect();
    ASSERT_TRUE(lost_under) << "the link was not lost under the failure callback: the case tests nothing";
    qb::pg::test::pump_for(100ms); // a run, if one started, makes its attempt 10 ms later
    // What a client's end left queued is told "by client", and the hooks of that window read the client's end --
    // whatever was lost under the callback, and whatever that callback's own refused push wrote.
    EXPECT_EQ(queued, "database disconnected by client") << "what the queued query was told";
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "what on_disconnected read";
    EXPECT_EQ(seen.at_down, "database disconnected by client") << "what on_down read";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user})) << "on_disconnected";
    EXPECT_FALSE(db.is_reconnecting()) << "a reconnection run started after a disconnect()";
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user})) << "on_down";
    EXPECT_EQ(std::string{db.error().what()}, "database disconnected by client");
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.startups(), 1) << "an attempt was made after the disconnect()";
}

// The same window, a connect() begun in it -- which disconnect() allows -- and whose transport is made under the
// callback: the loss of the OLD link, read as the peer's, wrote `down` over that connect()'s state and moved the epoch
// under it. The connect() begun there comes up once the disconnect() is over.
TEST(PgsqlStartupError, AConnectBegunUnderAFailureCallbackOfADisconnectOutlivesTheLossOfTheOldLink) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), until_released()}});
    Backend next({kAnsweringSession});
    ASSERT_TRUE(backend.listening() && next.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto said       = std::make_shared<Said>();
    bool lost_under = false;
    db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, next.dsn(), said));
        backend.release();
        lost_under = qb::pg::test::pump_until([&seen] { return !seen.disconnects.empty(); }, 10s);
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the query never left";
    db.disconnect();
    ASSERT_TRUE(lost_under) << "the link was not lost under the failure callback: the case tests nothing";
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 5s)) << "the connect() begun under the callback never answered";
    EXPECT_TRUE(said->ok) << "the connect() begun under the callback did not come up: " << db.error().what();
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user})) << "on_disconnected of the old link";
    EXPECT_EQ(answer_of(db), 1) << "the session that connect() brought up answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&next] { return next.ended(); }, 10s)) << "the second backend never saw the client's close";
    backend.join();
    next.join();
    EXPECT_TRUE(backend.scripted() && next.scripted());
}

// And what waited to install a link is let go when the disconnect() is over, whether or not it found a link to drop.
// The connect() is begun under a DRAINED callback -- the failure callback of a query queued behind the one in flight --
// and the old link is lost under it: the drain ends, nothing is left to drop, no teardown follows -- the attempt was
// let go by its own deadline alone, 10 s with nothing set.
TEST(PgsqlStartupError, AConnectBegunUnderADrainedCallbackOfADisconnectIsLetGoWhenTheDisconnectIsOver) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), until_released()}});
    Backend next({kAnsweringSession});
    ASSERT_TRUE(backend.listening() && next.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto said       = std::make_shared<Said>();
    bool lost_under = false;
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, next.dsn(), said));
        backend.release();
        lost_under = qb::pg::test::pump_until([&seen] { return !seen.disconnects.empty(); }, 10s);
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the query never left";
    db.disconnect();
    ASSERT_TRUE(lost_under) << "the link was not lost under the drained callback: the case tests nothing";
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 2s))
        << "the connect() begun under the drained callback was not let go when the disconnect() ended: it waits for its deadline";
    EXPECT_TRUE(said->ok) << "the connect() begun under the drained callback did not come up: " << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the session that connect() brought up answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&next] { return next.ended(); }, 10s)) << "the second backend never saw the client's close";
    backend.join();
    next.join();
    EXPECT_TRUE(backend.scripted() && next.scripted());
}

// The loss path's twin of that rule. A lost link's on(disconnected) wrote the loss in error() -- the server's FATAL that
// had ended the session, else `database disconnected` -- BEFORE it failed the work in flight and drained what was
// queued: a failure callback that submits again (refused: the handle is down) was the last writer, and on_disconnected,
// on_down and error() read the refused push. Here the server's FATAL, a query queued behind the one it answered.
TEST(PgsqlStartupError, ADrainedCallbackOfALostLinkThatSubmitsAgainDoesNotTakeTheServersFatalFromError) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText))}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string refused, read_by_the_next;
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.execute("SELECT 3", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    });
    // The failure callback drained after it reads the connection's word too, not the refused push of the one before.
    db.execute("SELECT 4", qb::pg::discard_query, [&](qb::pg::error::db_error const &) { read_by_the_next = db.error().code; });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s)) << "the connection never went down";
    const auto o = outcome_of(backend, db, false);
    ASSERT_FALSE(refused.empty()) << "the drained callback's query was not refused: the case tests nothing";
    EXPECT_EQ(read_by_the_next, "57P01") << "error() read by the failure callback drained after the one that submitted again";
    EXPECT_EQ(seen.code_at_disconnected, "57P01") << "on_disconnected read " << seen.at_disconnected;
    EXPECT_EQ(seen.at_down, kAdminText) << "on_down";
    EXPECT_EQ(o.code, "57P01") << "error() after the loss's drain: " << o.what;
    EXPECT_TRUE(o.from_server);
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// The same for the drain a callback's return runs: the link is lost under a completion callback that runs the loop --
// the client's own refusal, called back from execute(); the hooks read the loss there --, and the work queued under it
// is failed when that callback returns. A failure callback of it that submits again left error() reading the refused
// push.
TEST(PgsqlStartupError, AWorkDrainedAfterACallbackOfALostLinkDoesNotTakeTheLossFromError) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), until_released()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        lost_under = false;
    std::string refused, under;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
            db.execute("SELECT 3", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
        });
        backend.release(); // the backend closes the link now: lost under this callback, the drain owed to its return
        lost_under = qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s);
        under      = db.error().what();
    });
    ASSERT_FALSE(refused.empty()) << "the drained callback's query was not refused: the case tests nothing";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(lost_under) << "the link was not lost under the callback: the case tests nothing";
    EXPECT_EQ(under, "database disconnected") << "error() under the callback, once the link was lost";
    EXPECT_EQ(seen.at_disconnected, "database disconnected") << "on_disconnected";
    EXPECT_EQ(o.what, "database disconnected") << "error() after the drain the callback's return ran";
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// Where that last word stops: a failure callback of the loss's drain that begins another connection owns error() from
// there -- here a connect() to a port nobody listens on, failed under the callback: error() reads that failure.
TEST(PgsqlStartupError, ADrainedCallbackOfALostLinkThatConnectsOwnsError) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText))}});
    ASSERT_TRUE(backend.listening());
    const auto dead_port = a_port_nobody_listens_on();
    ASSERT_NE(dead_port, 0);
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto said           = std::make_shared<Said>();
    bool answered_under = false;
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.execute("SELECT 9", qb::pg::discard_query, qb::pg::discard_error); // refused first: not the connection's word
        qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, dsn_of(dead_port), said));
        answered_under = qb::pg::test::pump_until([&said] { return said->answered; }, 10s);
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "the connect() never answered";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(answered_under) << "the connect() did not fail under the drained callback: the case tests nothing";
    EXPECT_FALSE(said->ok);
    EXPECT_EQ(o.what, "connection / TLS handshake failed") << "error() is not the connect()'s that the callback began";
    EXPECT_EQ(seen.at_disconnected, "connection / TLS handshake failed") << "on_disconnected, which runs after the drain";
}

// prepare_reconnect() does nothing under a completion callback of the connection: the frames under the callback still
// read what it resets. Under the refusal's callback after its disconnect() -- the teardown over, which is all it
// looked at -- it ran whole: error() reset under the callback, the current command and the queue's state rewritten.
TEST(PgsqlStartupError, PrepareReconnectUnderTheRefusalsCallbackAfterItsDisconnectDoesNothing) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        called = false;
    std::string before, after;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        called = true;
        db.disconnect();
        before = db.error().what();
        db.prepare_reconnect();
        after = db.error().what();
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(called) << "the client did not refuse the unknown statement from execute()";
    EXPECT_EQ(before, "database disconnected by client");
    EXPECT_EQ(after, before) << "prepare_reconnect() reset error() under the callback";
    EXPECT_EQ(o.what, "database disconnected by client") << "error() once the callback returned";
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// Nor while a link is installed: a disconnect() made outside a callback fails the query in flight with the link still
// open, and prepare_reconnect() called from that failure callback closed the transport of a link whose watcher is
// started, and reset error() under the callback.
TEST(PgsqlStartupError, PrepareReconnectUnderAFailureCallbackOfADisconnectDoesNothing) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        called = false;
    std::string before, after;
    db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        called = true;
        before = db.error().what();
        db.prepare_reconnect();
        after = db.error().what();
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the query never left";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(called) << "the query in flight was not failed by disconnect()";
    EXPECT_EQ(before, "database disconnected by client");
    EXPECT_EQ(after, before) << "prepare_reconnect() reset error() under the callback";
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_EQ(o.what, "database disconnected by client");
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client") << "on_disconnected";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// A refusal callback that THROWS out of execute() -- the client's own refusal of an unknown statement, called back from
// the call -- left the session unable to send: the queue stayed stopped on a live session, and every later query
// waited for a ReadyForQuery no query had asked for. The queue goes on as if the callback had returned; the exception
// reaches the caller of execute() all the same.
TEST(PgsqlStartupError, ARefusalsCallbackThatThrowsLeavesTheQueueGoing) {
    Backend backend({kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    EXPECT_THROW(db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query,
                            [](qb::pg::error::db_error const &) { throw std::runtime_error("thrown by the refusal's callback"); }),
                 std::runtime_error);
    ASSERT_EQ(db.state(), qb::io::connection_state::ready) << "the session did not survive the throw: the case tests nothing";
    std::string why;
    EXPECT_EQ(answer_of(db, &why), 1) << "a query submitted after the throw was never answered (" << why << ")";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// A wait that EXPIRES inside a reconnection run is one more attempt of it: the link is lost under a callback that runs
// the loop and never returns in time, a policy of two attempts is armed, and each attempt is held to its deadline --
// its transport closed unstarted --, `on_retry` and the back-off between them, the run spent at the second.
TEST(PgsqlStartupError, AWaitThatExpiresInsideAReconnectionRunIsOneMoreAttempt) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), until_released()}, may_not_start(kHeldSession), may_not_start(kHeldSession)});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    std::vector<int>          retried;
    std::vector<qb::duration> waits;
    std::vector<std::string>  between;
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}
                                 .with_max_attempts(2)
                                 .with_initial_delay(10ms)
                                 .with_jitter(false)
                                 .with_connect_timeout(kShortDeadline)
                                 .with_on_retry([&](int attempt, qb::duration wait) {
                                     retried.push_back(attempt);
                                     waits.push_back(wait);
                                     between.push_back(db.error().what());
                                 }));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool lost_under = false, spent_under = false, recovering_under = false;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        backend.release(); // the backend closes the link now: lost under this callback, the run starts under it
        lost_under       = qb::pg::test::pump_until([&seen] { return !seen.disconnects.empty(); }, 10s);
        recovering_under = db.is_reconnecting();
        // Ten times what two attempts held to their deadline take: the run spends its policy under the callback.
        spent_under = qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 20 * kShortDeadline);
    });
    ASSERT_TRUE(lost_under) << "the link's loss was not read under the callback: the case tests nothing";
    ASSERT_TRUE(recovering_under) << "no reconnection run started under the callback: the case tests nothing";
    ASSERT_TRUE(spent_under) << "the run did not spend its policy under the callback";
    EXPECT_EQ(retried, (std::vector<int>{1})) << "on_retry";
    EXPECT_EQ(waits, (std::vector<qb::duration>{10ms})) << "the back-off";
    EXPECT_EQ(between, (std::vector<std::string>{kCallbackHeld})) << "the first attempt's error, read by on_retry";
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::retries_exhausted}));
    EXPECT_EQ(std::string{db.error().what()}, "reconnection attempts exhausted -- the last attempt: " + kCallbackHeld);
    EXPECT_FALSE(db.is_reconnecting());
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the two transports close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.startups(), 1) << "a StartupMessage left under the callback";
    EXPECT_EQ(backend.unstarted(), 2) << "the two attempts' transports were not closed unstarted";
}

// And the run's own words stay through the drain its callback's return runs: a policy of zero attempts armed, the link
// lost under a callback that runs the loop -- the run ends under it, saying why the session ended --, and the callback
// returns: the loss does not take its last word back from the run.
TEST(PgsqlStartupError, AnArmedRunOfZeroAttemptsThatEndsUnderACallbackKeepsItsWords) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), until_released()}});
    ASSERT_TRUE(backend.listening());
    std::vector<std::string> between;
    qb::pg::tcp::database    db;
    Watched                  seen;
    seen.watch(db);
    db.enable_auto_reconnect(two_attempts(db, between, 0));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        spent_under = false;
    std::string refused;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        // Work queued under the callback, failed when it returns, whose failure callback submits again: refused.
        db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
            db.execute("SELECT 3", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
        });
        backend.release(); // the backend closes the link now: lost under this callback, the run starts and ends under it
        spent_under = qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s);
    });
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(spent_under) << "the run did not end under the callback: the case tests nothing";
    ASSERT_FALSE(refused.empty()) << "the drained callback's query was not refused: the case tests nothing";
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::retries_exhausted}));
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the policy allows none; the session ended with: database disconnected");
    EXPECT_EQ(seen.at_down, o.what) << "on_down";
    EXPECT_TRUE(between.empty());
}

// An ADOPTION begun under the refusal's callback after its disconnect(), and not awaited there, completes once the
// callback has returned: the second look of an adoption's wait, where a link may be installed.
TEST(PgsqlStartupError, AnAdoptionBegunUnderTheRefusalsCallbackAfterItsDisconnectCompletesOnceItReturned) {
    Backend backend({kHeldSession, kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto said   = std::make_shared<Said>();
    bool called = false, opened = false, answered_under = true;
    int  startups_under = 0;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        called = true;
        qb::io::tcp::socket fresh;
        opened        = fresh.connect_v4("127.0.0.1", backend.port()) == 0;
        auto adoption = db.connect(backend.dsn(), std::move(fresh));
        db.disconnect();
        qb::io::async::coro_scheduler().spawn(await_in_a_coroutine(std::move(adoption), said));
        qb::pg::test::pump_for(50ms); // the adoption begins under the callback, and waits for its return
        answered_under = said->answered;
        startups_under = backend.startups();
    });
    ASSERT_TRUE(called) << "the client did not refuse the unknown statement from execute()";
    ASSERT_TRUE(opened) << "no transport to the backend: the case tests nothing";
    EXPECT_FALSE(answered_under) << "the adoption answered under the callback";
    EXPECT_EQ(startups_under, 1) << "a StartupMessage left under the callback";
    ASSERT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 5s)) << "the adoption never answered";
    EXPECT_TRUE(said->ok) << "the adoption did not come up once the callback returned: " << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the adopted session answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.startups(), 2);
}

// The deadline's last look. A wait whose deadline falls reads once more whether a link may be installed, and installs
// when it may: the callback returned between the timer and the frame. The deadline is made to fall with the loop's
// timers ALONE under the callback (the thread sleeps past it, then libev runs once: no coroutine is resumed), so the
// attempt is queued by its deadline and runs after the callback's return. The premise is asserted: the attempt WAS
// parked in the link wait before the thread slept, and its deadline DID fall under the callback with nothing run (the
// scheduler holds a frame to run, and connect() has not answered). The deadline is 2 s: no stall of the loop that
// runs before the sleep can reach it.
TEST(PgsqlStartupError, AnAttemptWhoseDeadlineFellAsItsCallbackReturnedInstallsItsLink) {
    Backend backend({kHeldSession, kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database   db;
    const ThreadSuspensions recorded;
    ASSERT_TRUE(recorded.on) << "the thread's suspensions cannot be recorded: the case tests nothing";
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(with_deadline(backend, kLastLookDeadline))));
    auto said   = std::make_shared<Said>();
    bool called = false, waited_under = false, queued_under = false, answered_under = true;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        called = true;
        db.disconnect();
        qb::io::async::coro_scheduler().spawn(connect_again_in_a_coroutine(db, said));
        // The transport is made, and the attempt waits for this callback.
        waited_under = qb::pg::test::pump_until([] { return a_frame_waits_for_a_link(); }, kLastLookDeadline / 2);
        std::this_thread::sleep_for(kLastLookDeadline + 100ms);                                       // its deadline passes with nothing run
        ev_run(static_cast<struct ev_loop *>(qb::io::async::listener::current.loop()), EVRUN_NOWAIT); // the timers alone
        queued_under   = qb::io::async::coro_scheduler().pending_count() > 0;
        answered_under = said->answered;
    });
    ASSERT_TRUE(called) << "the client did not refuse the unknown statement from execute()";
    ASSERT_TRUE(waited_under) << "the attempt was not parked in the link wait under the callback: the case tests nothing";
    ASSERT_TRUE(queued_under) << "the wait's deadline did not fall under the callback: the case tests nothing";
    ASSERT_FALSE(answered_under) << "the attempt ran under the callback: the case tests nothing";
    ASSERT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 5s)) << "connect() never answered";
    EXPECT_TRUE(said->ok) << "the callback had returned when the attempt ran again, and no link was installed: " << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the session connected after the callback answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// The same last look for an adoption.
TEST(PgsqlStartupError, AnAdoptionWhoseDeadlineFellAsItsCallbackReturnedInstallsItsLink) {
    Backend backend({kHeldSession, kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database   db;
    const ThreadSuspensions recorded;
    ASSERT_TRUE(recorded.on) << "the thread's suspensions cannot be recorded: the case tests nothing";
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(with_deadline(backend, kLastLookDeadline))));
    auto said   = std::make_shared<Said>();
    bool called = false, opened = false, waited_under = false, queued_under = false, answered_under = true;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        called = true;
        qb::io::tcp::socket fresh;
        opened = fresh.connect_v4("127.0.0.1", backend.port()) == 0;
        // Made while the connection is ready: it keeps its options -- that deadline.
        auto adoption = db.connect(backend.dsn(), std::move(fresh));
        db.disconnect();
        qb::io::async::coro_scheduler().spawn(await_in_a_coroutine(std::move(adoption), said));
        // The adoption begins, and waits for this callback.
        waited_under = qb::pg::test::pump_until([] { return a_frame_waits_for_a_link(); }, kLastLookDeadline / 2);
        std::this_thread::sleep_for(kLastLookDeadline + 100ms);                                       // its deadline passes with nothing run
        ev_run(static_cast<struct ev_loop *>(qb::io::async::listener::current.loop()), EVRUN_NOWAIT); // the timers alone
        queued_under   = qb::io::async::coro_scheduler().pending_count() > 0;
        answered_under = said->answered;
    });
    ASSERT_TRUE(called) << "the client did not refuse the unknown statement from execute()";
    ASSERT_TRUE(opened) << "no transport to the backend: the case tests nothing";
    ASSERT_TRUE(waited_under) << "the adoption was not parked in the link wait under the callback: the case tests nothing";
    ASSERT_TRUE(queued_under) << "the wait's deadline did not fall under the callback: the case tests nothing";
    ASSERT_FALSE(answered_under) << "the adoption ran under the callback: the case tests nothing";
    ASSERT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 5s)) << "the adoption never answered";
    EXPECT_TRUE(said->ok) << "the callback had returned when the adoption ran again, and no link was installed: " << db.error().what();
    EXPECT_EQ(answer_of(db), 1) << "the adopted session answers nothing";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// An error callback that THROWS does not leave the connection half ended. disconnect() outside a callback fails the
// query in flight first: that callback's exception left through disconnect() before the drain, the last word and the
// drop -- the link stayed installed, the queued work was neither failed nor sent, no hook was told, and the NEXT
// session sent the old queue. Every step goes on as if the callback had returned; then the exception reaches the caller.
TEST(PgsqlStartupError, ADisconnectWhoseErrorCallbackThrowsCompletesThenThrows) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    Backend next({{say(authentication_ok()), say(ready_for_query()), read_query()}}, 1500ms);
    ASSERT_TRUE(backend.listening() && next.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string queued;
    db.execute("SELECT 1", qb::pg::discard_query,
               [](qb::pg::error::db_error const &) { throw std::runtime_error("thrown by the error callback"); });
    db.execute("SELECT 2", qb::pg::discard_query, [&queued](qb::pg::error::db_error const &e) { queued = e.what(); });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the query never left";
    EXPECT_THROW(db.disconnect(), std::runtime_error);
    EXPECT_EQ(queued, "database disconnected by client") << "the queued query was not failed by the disconnect()";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 2s)) << "the link was not dropped: its backend still holds it";
    backend.join();
    EXPECT_TRUE(backend.scripted()) << "the client did not close the link";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user})) << "on_disconnected";
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user})) << "on_down";
    EXPECT_EQ(std::string{db.error().what()}, "database disconnected by client");
    // The next session sends nothing of the old queue.
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(next.dsn()))) << db.error().what();
    qb::pg::test::pump_for(100ms);
    db.disconnect();
    next.join();
    EXPECT_EQ(next.queries(), 0) << "the next session sent the old queue: " << next.last_message().c_str();
}

// The same throw at a link's loss: on(disconnected) fails the query in flight first, and the exception left it before
// the drain, the hooks and the decision -- no hook, no run, `reconnecting` for ever with a policy armed. The loss goes
// on; the exception is contained there, as the drain's are.
TEST(PgsqlStartupError, ALostLinkWhoseErrorCallbackThrowsIsToldAndDecided) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}, kTooManyForRole}, 5s);
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(1s));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string queued;
    db.execute("SELECT 1", qb::pg::discard_query,
               [](qb::pg::error::db_error const &) { throw std::runtime_error("thrown by the error callback"); });
    db.execute("SELECT 2", qb::pg::discard_query, [&queued](qb::pg::error::db_error const &e) { queued = e.what(); });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 5s)) << "the connection never settled: no run was started";
    const auto o = outcome_of(backend, db, false);
    EXPECT_EQ(queued, "database disconnected") << "the queued query was not failed by the loss";
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer})) << "on_disconnected";
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::retries_exhausted})) << "on_down";
    EXPECT_EQ(o.startups, 2) << "the run did not make its attempt";
    EXPECT_FALSE(db.is_reconnecting());
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
}

// The same refusal reached UNDER the read dispatch -- the unknown statement is queued behind a query in flight, and
// refused when that query's ReadyForQuery is read --: there the exception ends the link (qb-io ends a connection whose
// handler throws), and nothing more is sent. The queue went on first: the next query was written, sent on the link the
// exception was ending, executed by the server, and reported failed.
TEST(PgsqlStartupError, ARefusalsCallbackThatThrowsUnderTheReadDispatchSendsNothingMore) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})),
          read_query()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string third;
    db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query,
               [](qb::pg::error::db_error const &) { throw std::runtime_error("thrown under the read dispatch"); });
    db.execute("SELECT 3", qb::pg::discard_query, [&third](qb::pg::error::db_error const &e) { third = e.what(); });
    EXPECT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s)) << "the exception did not end the link";
    (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s);
    backend.join();
    EXPECT_EQ(backend.queries(), 1) << "the query behind the refusal was sent on the link the exception was ending: "
                                    << backend.last_message().c_str();
    EXPECT_FALSE(third.empty()) << "the query behind the refusal was never failed";
}

// The same refusal under a handler of the read dispatch that CONTAINS what the callback throws -- on_notify, on a ready,
// idle session --: the exception ends nothing there, and the session goes on. The dispatch on the stack was taken for
// a caller that ends the link: the exception left at once and the live session was left unable to send, for good.
TEST(PgsqlStartupError, ARefusalsCallbackThatThrowsUnderAHandlerThatContainsItLeavesTheSessionSending) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), until_released(), say(notification("startup_error_channel")), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::notify_cb_consumer db;
    bool                            notified = false, threw = false;
    db.on_notify([&](qb::pg::notification &&) {
        notified = true;
        db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&threw](qb::pg::error::db_error const &) {
            threw = true;
            throw std::runtime_error("thrown under on_notify");
        });
    });
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    backend.release(); // the NOTIFY falls on the ready, idle session
    ASSERT_TRUE(qb::pg::test::pump_until([&notified] { return notified; }, 10s)) << "the notification never came";
    ASSERT_TRUE(threw) << "the refusal's callback did not run and throw: the case tests nothing";
    ASSERT_EQ(db.state(), qb::io::connection_state::ready) << "the exception ended the link: the case tests nothing";
    int outcome = 0;
    db.execute(
        "SELECT 0", [&outcome](qb::pg::transaction &, qb::pg::results) { outcome = 1; },
        [&outcome](qb::pg::error::db_error const &) { outcome = -1; });
    EXPECT_TRUE(qb::pg::test::pump_until([&outcome] { return outcome != 0; }, 2s)) << "a query submitted after the throw was never sent";
    EXPECT_EQ(outcome, 1);
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.queries(), 1);
}

// And what that callback queued before it threw does not wait for the next execute(): it leaves when the handler has
// returned without the exception, in order.
TEST(PgsqlStartupError, WhatARefusalsCallbackQueuedBeforeItThrewLeavesWhenItsHandlerHasReturned) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), until_released(), say(notification("startup_error_channel")), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::notify_cb_consumer db;
    std::vector<int>                answered;
    db.on_notify([&](qb::pg::notification &&) {
        db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
            db.execute("SELECT 1", [&answered](qb::pg::transaction &, qb::pg::results) { answered.push_back(1); }, qb::pg::discard_error);
            db.execute("SELECT 2", [&answered](qb::pg::transaction &, qb::pg::results) { answered.push_back(2); }, qb::pg::discard_error);
            throw std::runtime_error("thrown under on_notify");
        });
    });
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    backend.release();
    EXPECT_TRUE(qb::pg::test::pump_until([&answered] { return answered.size() == 2; }, 2s))
        << "what was queued behind the refusal waits for the next execute(): " << answered.size() << " answered";
    EXPECT_EQ(answered, (std::vector<int>{1, 2}));
    EXPECT_EQ(db.state(), qb::io::connection_state::ready);
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.queries(), 2);
}

// Who owns error(): the connection's own events, and of a callback only its connect() and disconnect(). The error of a
// connect() awaited under the refusal's callback -- held to its deadline -- is the connection's word once that callback
// returns, whatever the drain its return runs: a drained failure callback that submits again wrote its refused push
// over it.
TEST(PgsqlStartupError, TheErrorOfAConnectAwaitedUnderACallbackOutlivesTheDrainOfItsReturn) {
    Backend backend({kHeldSession, may_not_start(kHeldSession)});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(with_deadline(backend, kShortDeadline))));
    bool        up = true;
    std::string refused, under;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
            db.execute("SELECT 3", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
        });
        db.disconnect();
        up    = static_cast<bool>(qb::io::async::run_sync(db.connect()));
        under = db.error().what();
    });
    EXPECT_FALSE(up) << "a link was installed under the callback";
    ASSERT_EQ(under, kCallbackHeld) << "connect() did not end on its deadline under the callback: the case tests nothing";
    ASSERT_FALSE(refused.empty()) << "the drained callback's query was not refused: the case tests nothing";
    EXPECT_EQ(std::string{db.error().what()}, kCallbackHeld) << "error() once the callback returned and its disconnect() drained";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the transports close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// A teardown that runs after a connect() began writes nothing in error(): that connect() owns it. The server's FATAL
// answers the query in flight; its error callback -- of the read dispatch -- disconnects, begins a connect() to a port
// nobody listens on and runs the loop until it has failed. The teardown the dispatch's return owes then wrote the old
// session's FATAL over that connect()'s error.
TEST(PgsqlStartupError, ATeardownThatRunsAfterAConnectBeganWritesNothingInError) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText)), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    const auto dead_port = a_port_nobody_listens_on();
    ASSERT_NE(dead_port, 0);
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto        said           = std::make_shared<Said>();
    bool        answered_under = false;
    std::string handed;
    db.execute("SELECT 0", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
        handed = e.code;
        db.disconnect();
        qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, dsn_of(dead_port), said));
        answered_under = qb::pg::test::pump_until([&said] { return said->answered; }, 10s);
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    ASSERT_EQ(handed, "57P01") << "the query was not failed by the server's FATAL: the case tests nothing";
    ASSERT_TRUE(answered_under) << "the connect() did not fail under the callback: the case tests nothing";
    EXPECT_FALSE(said->ok);
    EXPECT_EQ(std::string{db.error().what()}, "connection / TLS handshake failed") << "error() once the old link's teardown ran";
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::peer);
    EXPECT_EQ(seen.disconnects, (std::vector<qb::io::down_reason>{qb::io::down_reason::user})) << "on_disconnected of the old link";
}

// A drained callback that connects, and a later one that submits again: the connect() failed under the first -- the
// connection's word from there --, and the second's refused push does not take it.
TEST(PgsqlStartupError, ADrainedCallbackThatConnectsKeepsErrorThroughALaterOneThatSubmitsAgain) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), say(fatal("57P01", kAdminText))}});
    ASSERT_TRUE(backend.listening());
    const auto dead_port = a_port_nobody_listens_on();
    ASSERT_NE(dead_port, 0);
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto        said           = std::make_shared<Said>();
    bool        answered_under = false;
    std::string refused;
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, dsn_of(dead_port), said));
        answered_under = qb::pg::test::pump_until([&said] { return said->answered; }, 10s);
    });
    db.execute("SELECT 4", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.execute("SELECT 5", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    });
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "the connect() never answered";
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(answered_under) << "the connect() did not fail under the drained callback: the case tests nothing";
    ASSERT_FALSE(refused.empty()) << "the later drained callback's query was not refused: the case tests nothing";
    EXPECT_EQ(o.what, "connection / TLS handshake failed") << "error() is not the connect()'s that a drained callback began";
}

// A callback that disconnects, then submits again, then throws: of the three only the disconnect() is the connection's
// word. A pin: green before this round's rule. on_down is told inside that disconnect(), before the push and the
// throw, so it reads nothing they wrote: error() after the statement is what the case holds.
TEST(PgsqlStartupError, ACallbackThatDisconnectsSubmitsAgainThenThrowsLeavesTheClientsEnd) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string refused;
    EXPECT_THROW(db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query,
                            [&](qb::pg::error::db_error const &) {
                                db.disconnect();
                                db.execute("SELECT 3", qb::pg::discard_query,
                                           [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
                                throw std::runtime_error("thrown after the disconnect()");
                            }),
                 std::runtime_error);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    const auto o = outcome_of(backend, db, false);
    ASSERT_FALSE(refused.empty()) << "the query submitted after the disconnect() was not refused: the case tests nothing";
    EXPECT_EQ(o.what, "database disconnected by client");
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// A fluent `.error()` READS error(): at a session's end it is handed the connection's word, never what an earlier
// callback of that end wrote over it -- the refused push of the callback of the query in flight, or of a drained one.
// A fluent node holds no query: nothing put the word back before it.
TEST(PgsqlStartupError, AFluentErrorOfADrainIsHandedTheConnectionsWordNotAnEarlierCallbacksRefusedPush) {
    for (const bool queued : {false, true}) {
        SCOPED_TRACE(queued ? "the callback of a drained query" : "the callback of the query in flight");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        std::string handed, refused;
        if (queued)
            db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error);
        db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
              db.execute("SELECT 3", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
          }).error([&handed](qb::pg::error::db_error const &e) { handed = e.what(); });
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "no query left";
        db.disconnect();
        ASSERT_FALSE(refused.empty()) << "the query submitted by the failure callback was not refused: the case tests nothing";
        EXPECT_EQ(handed, "database disconnected by client");
        EXPECT_EQ(std::string{db.error().what()}, "database disconnected by client");
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
        backend.join();
        EXPECT_TRUE(backend.scripted());
    }
}

// A fluent `.error()` runs in its node's destructor, after the drain told its observer: what it writes -- here a query
// submitted again, refused -- is put back before the next drained query's callback, which reads error(), by the
// restore that precedes each drained query alone.
TEST(PgsqlStartupError, WhatAFluentErrorOfADrainWritesIsPutBackBeforeTheNextDrainedCallback) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string refused, read_after;
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).error([&](qb::pg::error::db_error const &) {
        db.execute("SELECT 3", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    });
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) { read_after = db.error().what(); });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "no query left";
    db.disconnect();
    ASSERT_FALSE(refused.empty()) << "the fluent callback's query was not refused: the case tests nothing";
    EXPECT_EQ(read_after, "database disconnected by client") << "the next drained callback read the fluent callback's refused push";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// And where nothing follows the drain -- deferred to the return of the refusal's callback that disconnected, called
// from execute(), its teardown already run in that call --, what the drain's last fluent `.error()` writes is put back
// by the drain's last restore alone: error() reads the client's end once execute() has returned.
TEST(PgsqlStartupError, WhatTheLastFluentErrorOfADeferredDrainWritesIsPutBackAtItsEnd) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string refused;
    db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        db.execute("SELECT 3", qb::pg::discard_query, qb::pg::discard_error).error([&](qb::pg::error::db_error const &) {
            db.execute("SELECT 5", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
        });
        db.disconnect();
    });
    ASSERT_FALSE(refused.empty()) << "the fluent callback's query was not refused: the case tests nothing";
    EXPECT_EQ(std::string{db.error().what()}, "database disconnected by client") << "the drain's last callback's refused push stayed";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.queries(), 0);
}

// A hook is a callback the connection calls: what its own push wrote is not the connection's error either. on_down is
// the last one told -- nothing follows it that would put the word back.
TEST(PgsqlStartupError, WhatAHooksOwnRefusedPushWroteIsNotTheConnectionsError) {
    Backend backend({kTooManyForRole});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    std::string           refused;
    db.on_down([&](qb::io::down_reason) {
        db.execute("SELECT 9", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    });
    const bool connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    const auto o         = outcome_of(backend, db, connected);
    ASSERT_FALSE(refused.empty()) << "the hook's query was not refused: the case tests nothing";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "53300") << o.what;
}

// A hook is told on the connection's own word: a query refused while the handshake ran -- the statement of its caller,
// no callback of the connection's on the stack -- wrote its refusal in error(), and on_connected, told once the session
// is ready, would read that refusal as the connection's error. It reads the attempt's own word (nothing to say yet).
TEST(PgsqlStartupError, OnConnectedReadsTheConnectionsWordNotAQueryRefusedDuringTheHandshake) {
    Backend backend({{say(authentication_ok()), until_released(), say(ready_for_query()), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    std::string           at_connected;
    bool                  told = false;
    db.on_connected([&] {
        told         = true;
        at_connected = db.error().what();
    });
    auto said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.startups() == 1; }, 10s)) << "no StartupMessage";
    ASSERT_EQ(db.state(), qb::io::connection_state::handshaking);
    std::string refused;
    db.execute("SELECT 9", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    ASSERT_FALSE(refused.empty()) << "the query was not refused: the case tests nothing";
    backend.release(); // ReadyForQuery: the session is ready, on_connected is told
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "connect() never answered";
    EXPECT_TRUE(said->ok);
    ASSERT_TRUE(told) << "on_connected was not told: the case tests nothing";
    EXPECT_NE(at_connected, refused) << "on_connected read the refused query's words as the connection's error";
    EXPECT_EQ(at_connected, "unknown error");
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// The same for on_disconnected, where a run follows: a policy of zero attempts armed, a ready link lost, the hook
// submits -- the run's words carry why the session ended, not the hook's refused push.
TEST(PgsqlStartupError, AnArmedRunOfZeroAttemptsKeepsWhyTheSessionEndedThroughAHookThatSubmits) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}});
    ASSERT_TRUE(backend.listening());
    std::vector<std::string> between;
    qb::pg::tcp::database    db;
    std::string              refused;
    bool                     down = false;
    db.on_disconnected([&](qb::io::down_reason) {
        db.execute("SELECT 9", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    });
    db.on_down([&down](qb::io::down_reason) { down = true; });
    db.enable_auto_reconnect(two_attempts(db, between, 0));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error);
    EXPECT_TRUE(qb::pg::test::pump_until([&down] { return down; }, 10s)) << "the connection never went down";
    const auto o = outcome_of(backend, db, false);
    ASSERT_FALSE(refused.empty()) << "the hook's query was not refused: the case tests nothing";
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the policy allows none; the session ended with: database disconnected");
}

// And for a query refused with no callback of the connection on the stack -- submitted between the loss and the run
// it started --: the run's words are made of the connection's own word (enter_down_()).
TEST(PgsqlStartupError, AnArmedRunOfZeroAttemptsKeepsWhyTheSessionEndedThroughAQueryRefusedBeforeItRan) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}});
    ASSERT_TRUE(backend.listening());
    std::vector<std::string> between;
    qb::pg::tcp::database    db;
    Watched                  seen;
    seen.watch(db);
    db.enable_auto_reconnect(two_attempts(db, between, 0));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    (void) quiet_frames();
    db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error);
    // libev alone: the loss is read and the run spawned; no coroutine has run.
    const auto until = std::chrono::steady_clock::now() + 10s;
    while (db.state() == qb::io::connection_state::ready && std::chrono::steady_clock::now() < until)
        ev_run(static_cast<struct ev_loop *>(qb::io::async::listener::current.loop()), EVRUN_NOWAIT);
    ASSERT_EQ(db.state(), qb::io::connection_state::reconnecting) << "the run is not what follows the loss: the case tests nothing";
    ASSERT_TRUE(seen.downs.empty()) << "the run ended with libev alone: the case tests nothing";
    std::string refused;
    db.execute("SELECT 9", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    ASSERT_FALSE(refused.empty()) << "the query was not refused: the case tests nothing";
    EXPECT_TRUE(qb::pg::test::pump_until([&seen] { return !seen.downs.empty(); }, 10s)) << "the connection never went down";
    const auto o = outcome_of(backend, db, false);
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the policy allows none; the session ended with: database disconnected");
    EXPECT_EQ(seen.at_down, o.what) << "on_down";
}

// A query refused while the handshake runs -- nobody's callback: the statement of the caller --, then the link lost
// before AuthenticationOk: the attempt ends with the loss, read on the connection's own word (on(disconnected)).
TEST(PgsqlStartupError, ALinkLostBeforeAuthenticationOkReadsAsTheLossAfterAQueryRefusedMeanwhile) {
    Backend backend({{until_released()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    auto                  said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.startups() == 1; }, 10s)) << "no StartupMessage";
    ASSERT_EQ(db.state(), qb::io::connection_state::handshaking);
    std::string refused;
    db.execute("SELECT 9", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    ASSERT_FALSE(refused.empty()) << "the query was not refused: the case tests nothing";
    backend.release(); // the backend closes the link: nothing was answered
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "connect() never answered";
    const auto o = outcome_of(backend, db, said->ok);
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.what, "database disconnected");
    EXPECT_EQ(o.reason, qb::io::down_reason::peer);
}

// A notice handler that submits, then disconnects, before AuthenticationOk: disconnect() reads error() to decide what
// an attempt that holds no error of its own ends with -- on the connection's own word, not on the refused push.
TEST(PgsqlStartupError, ADisconnectThatEndsAnAttemptReadsTheConnectionsWordNotARefusedPush) {
    Backend backend({{say(notice_response("before the authentication's answer")), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    std::string refused;
    db.on_notice([&](qb::pg::notice const &) {
        db.execute("SELECT 9", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
        db.disconnect();
    });
    const bool connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    const auto o = outcome_of(backend, db, connected);
    ASSERT_FALSE(refused.empty()) << "the notice handler's query was not refused: the case tests nothing";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(seen.at_down, "database disconnected by client") << "on_down";
    EXPECT_EQ(o.what, "database disconnected by client");
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

// Where disconnect() does nothing it puts nothing back: the error callback of a query REFUSED on a connection that is
// idle, or down, calls disconnect() -- and the statement that pushed it still reports its refusal. disconnect() began
// with the restore in every state: `execute(...).await()` then reported what error() held before the push.
TEST(PgsqlStartupError, ADisconnectWithNoSessionToEndLeavesARefusedPushItsRefusal) {
    const std::string refusal = "connection is not established; query rejected (the handle is disconnected)";
    {
        SCOPED_TRACE("a connection that never connected");
        qb::pg::tcp::database db;
        std::string           handed;
        auto                  st = db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
                        handed = e.what();
                        db.disconnect();
                                     }).await();
        ASSERT_EQ(handed, refusal) << "the query was not refused: the case tests nothing";
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_EQ(std::string{st.error().what()}, refusal) << "the await()'s status";
    }
    {
        SCOPED_TRACE("a connection that is down");
        Backend backend({kTooManyForRole});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_FALSE(qb::io::async::run_sync(db.connect(backend.dsn())));
        backend.join();
        ASSERT_EQ(db.state(), qb::io::connection_state::down);
        std::string handed;
        auto        st = db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
                        handed = e.what();
                        db.disconnect();
                           }).await();
        ASSERT_EQ(handed, refusal) << "the query was not refused: the case tests nothing";
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_EQ(std::string{st.error().what()}, refusal) << "the await()'s status";
    }
}

// A link installed is the attempt's from then on: what error() held before it -- an earlier connect()'s error, kept
// aside when a query was refused while the transport was being made -- is not put back over the attempt's own.
TEST(PgsqlStartupError, AnInstalledLinkForgetsTheWordKeptBeforeIt) {
    Backend backend({kTooManyForRole, {}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_FALSE(qb::io::async::run_sync(db.connect(backend.dsn())));
    ASSERT_EQ(std::string{db.error().code}, "53300");
    auto said = std::make_shared<Said>();
    (void) quiet_frames();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), said));
    qb::io::async::coro_scheduler().run_ready(1); // the connect() is begun: its transport is being made
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the transport is not being made: the case tests nothing";
    std::string refused;
    db.execute("SELECT 9", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    ASSERT_FALSE(refused.empty()) << "the query was not refused: the case tests nothing";
    // The backend reads the second StartupMessage and closes the link.
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "connect() never answered";
    const auto o = outcome_of(backend, db, said->ok);
    EXPECT_EQ(o.startups, 2);
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.what, "database disconnected") << "the first connect()'s error came back over the second attempt's";
}

// The handshake hook is ended by what ends its attempt. A hook that waits on anything but its own session -- here a
// timer -- was ended by nothing: at the attempt's deadline the link was dropped and the hook slept on, connect()
// unanswered and `state()` reading `handshaking` until it returned. The deadline cancels it: its frame is destroyed.
TEST(PgsqlStartupError, AHookThatWaitsElsewhereIsEndedByItsAttemptsDeadline) {
    Backend backend({kHeldSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    auto                  hook = std::make_shared<HookTrace>();
    db.set_handshake([hook](qb::pg::handshake_session &) { return sleeping_hook(hook, 3s); });
    auto said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(await_in_a_coroutine(db.connect(with_deadline(backend, kShortDeadline)), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&hook] { return hook->began; }, 10s)) << "the hook never ran";
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 5 * kShortDeadline))
        << "connect() was not answered at its attempt's deadline: it waits for the hook";
    EXPECT_FALSE(said->ok);
    EXPECT_NE(db.state(), qb::io::connection_state::handshaking) << "the connection still reads `handshaking` on a link long gone";
    EXPECT_EQ(std::string{db.error().what()}, "connection timeout");
    // Destroyed from the loop, well before the hook's 3 s are over: `destroyed` is what holds the case.
    EXPECT_TRUE(qb::pg::test::pump_until([&hook] { return hook->destroyed; }, 2s)) << "the cancelled hook's frame was not destroyed";
    EXPECT_FALSE(hook->resumed) << "the cancelled hook went on";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// By a disconnect(): the awaiting connect() is answered at the caller's next pass, the hook's frame destroyed from the
// loop once no coroutine of the thread is executing.
TEST(PgsqlStartupError, ADisconnectEndsAHookThatWaitsElsewhere) {
    Backend backend({kHeldSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    auto                  hook = std::make_shared<HookTrace>();
    db.set_handshake([hook](qb::pg::handshake_session &) { return sleeping_hook(hook, 3s); });
    auto said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&hook] { return hook->began; }, 10s)) << "the hook never ran";
    ASSERT_EQ(db.state(), qb::io::connection_state::handshaking);
    db.disconnect();
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_TRUE(said->answered) << "connect() was not answered at the caller's next pass: it waits for the hook";
    EXPECT_FALSE(said->ok);
    EXPECT_TRUE(qb::pg::test::pump_until([&hook] { return hook->destroyed; }, 2s)) << "the cancelled hook's frame was not destroyed";
    EXPECT_FALSE(hook->resumed) << "the cancelled hook went on";
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// By the connection's destruction, whatever the hook waits on: a timer, a query of its own session, another
// connection. Each hook's frame is destroyed where it waits (under AddressSanitizer: no report), from the loop, and
// connect() is answered at the next pass.
TEST(PgsqlStartupError, AConnectionDestroyedEndsItsHookWhereverItWaits) {
    for (const auto waits_on : {HookWaits::timer, HookWaits::own_query, HookWaits::another_connection}) {
        SCOPED_TRACE(waits_on == HookWaits::timer       ? "a timer"
                     : waits_on == HookWaits::own_query ? "a query of its own session"
                                                        : "another connection");
        // The hook's own query is read and never answered; the other connection's backend reads its startup and holds.
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
        Backend other({{until_released()}});
        ASSERT_TRUE(backend.listening() && other.listening());
        auto                  hook = std::make_shared<HookTrace>();
        qb::pg::tcp::database elsewhere;
        auto                  db = std::make_unique<qb::pg::tcp::database>();
        db->set_handshake([hook, waits_on, &elsewhere, dsn = other.dsn()](qb::pg::handshake_session &hs) {
            return waiting_hook(hook, waits_on, &hs, &elsewhere, dsn);
        });
        auto said = std::make_shared<Said>();
        qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(*db, backend.dsn(), said));
        ASSERT_TRUE(qb::pg::test::pump_until([&hook] { return hook->began; }, 10s)) << "the hook never ran";
        qb::pg::test::pump_for(20ms); // it waits now
        ASSERT_FALSE(hook->resumed) << "the hook is not waiting: the case tests nothing";
        db.reset();
        qb::io::async::run(EVRUN_NOWAIT);
        EXPECT_TRUE(said->answered) << "connect() was not answered at the next pass";
        EXPECT_FALSE(said->ok);
        EXPECT_TRUE(qb::pg::test::pump_until([&hook] { return hook->destroyed; }, 2s)) << "the hook's frame was not destroyed";
        elsewhere.disconnect();
        other.release();
        qb::pg::test::pump_for(50ms);
        EXPECT_FALSE(hook->resumed) << "the destroyed hook was resumed";
        backend.join();
        other.join();
    }
}

// The hook belongs to the handshake that runs it (H1): a run whose awaiting coroutine is destroyed while its hook
// waits destroys the hook with its frames. The hook's runner was the scheduler's own and outlived them: the hook went
// on, detached, after the disconnect() asked of whoever destroyed the run. And that run, destroyed during its
// handshake, leaves the connection `handshaking`.
TEST(PgsqlStartupError, ARunDestroyedWhileItsHookWaitsDestroysTheHook) {
    Backend backend({kHeldSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    auto                  hook = std::make_shared<HookTrace>();
    db.set_handshake([hook](qb::pg::handshake_session &) { return sleeping_hook(hook, 3s); });
    auto       said      = std::make_shared<Said>();
    auto      &scheduler = qb::io::async::coro_scheduler();
    const auto run       = scheduler.spawn_tracked(run_in_a_coroutine(db, backend.dsn(), qb::pg::RetryPolicy{}.with_max_attempts(1), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&hook] { return hook->began; }, 10s)) << "the hook never ran";
    ASSERT_FALSE(hook->resumed) << "the hook is not waiting: the case tests nothing";
    scheduler.cancel_spawned(run); // the coroutine that awaited the run, and the run's frames with it
    EXPECT_TRUE(hook->destroyed) << "the hook outlived the handshake that ran it";
    EXPECT_EQ(db.state(), qb::io::connection_state::handshaking);
    db.disconnect();
    EXPECT_FALSE(said->answered);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// The hook never STARTS after what ended its attempt (H2). The handshake queues the hook's runner and waits; a
// disconnect() made before the runner first ran let the handshake go -- behind the runner, which then called the hook.
// The steps are counted: the startup's ReadyForQuery is read with libev alone, the handshake is run alone, and the
// premise is asserted -- one frame queued before (the handshake), one after (the runner), the hook not begun.
TEST(PgsqlStartupError, AHookIsNotStartedAfterTheDisconnectThatEndedItsAttempt) {
    Backend backend({{say(authentication_ok()), until_released(), say(ready_for_query()), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    auto                  hook = std::make_shared<HookTrace>();
    db.set_handshake([hook](qb::pg::handshake_session &) { return sleeping_hook(hook, 3s); });
    auto  said      = std::make_shared<Said>();
    auto &scheduler = qb::io::async::coro_scheduler();
    (void) quiet_frames();
    scheduler.spawn(connect_in_a_coroutine(db, backend.dsn(), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.startups() == 1; }, 10s)) << "no StartupMessage";
    qb::pg::test::pump_for(20ms); // AuthenticationOk is read
    ASSERT_EQ(scheduler.pending_count(), 0u) << "a frame waits to run before the startup is over: the case tests nothing";
    backend.release();
    const auto until = std::chrono::steady_clock::now() + 10s;
    while (scheduler.pending_count() == 0 && std::chrono::steady_clock::now() < until)
        ev_run(static_cast<struct ev_loop *>(qb::io::async::listener::current.loop()), EVRUN_NOWAIT); // libev alone
    ASSERT_EQ(scheduler.pending_count(), 1u) << "the handshake alone is not what waits to run: the case tests nothing";
    scheduler.run_ready(1); // the handshake: it queues the hook's runner, and waits
    ASSERT_EQ(scheduler.pending_count(), 1u) << "the hook's runner is not what waits to run: the case tests nothing";
    ASSERT_FALSE(hook->began);
    db.disconnect();
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_FALSE(hook->began) << "the hook was started after the disconnect() that ended its attempt";
    EXPECT_TRUE(said->answered) << "connect() was not answered at the caller's next pass";
    EXPECT_FALSE(said->ok);
    qb::pg::test::pump_for(50ms);
    EXPECT_FALSE(hook->began) << "the hook was started after the disconnect() that ended its attempt";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// One behaviour at a loss, at the deadline and at a disconnect() (H3): a hook that awaits a query of its own session is
// resumed by that query's failure first, and goes on. At a disconnect() the handshake was let go BEFORE the session's
// end failed the query: the hook was destroyed with its reply unread.
TEST(PgsqlStartupError, ADisconnectResumesAHookThatAwaitsItsOwnQueryByThatQuerysFailureFirst) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    auto                  hook = std::make_shared<HookTrace>();
    std::string           reply;
    db.set_handshake([hook, &reply](qb::pg::handshake_session &hs) { return replying_hook(hook, hs, &reply); });
    auto said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the hook's query never left";
    ASSERT_FALSE(hook->resumed);
    db.disconnect();
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_EQ(reply, "database disconnected by client") << "the hook did not read its query's failure";
    EXPECT_TRUE(hook->resumed) << "the hook was not resumed by its query's failure";
    EXPECT_TRUE(said->answered) << "connect() was not answered at the caller's next pass";
    EXPECT_FALSE(said->ok) << "the verdict of a hook whose attempt a disconnect() ended decided something";
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
    EXPECT_TRUE(qb::pg::test::pump_until([&hook] { return hook->destroyed; }, 2s)) << "the hook's frame is still there";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// An EXECUTING hook is never destroyed (H4). qb-core resumes a coroutine INLINE where its `ask` reply is routed, with no
// drain on the stack -- the case does the same by hand, under qb-io's own mark of such a resume --; a hook resumed so
// that ends its attempt and runs the loop from its body has its handshake resumed there, which destroyed the hook's
// frame under its own body. The cancel waits: the hook goes on to where it next waits, and is destroyed there once no
// coroutine of the thread is executing. connect() does not wait for that: it is answered by the pass the hook ran.
TEST(PgsqlStartupError, AHookThatRunsTheLoopUnderAnInlineResumeIsNotDestroyedUnderItsOwnBody) {
    Backend backend({kHeldSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    auto                  hook = std::make_shared<HookTrace>();
    Parked                parked;
    pumping_shared = PumpingShared{hook.get(), &parked, &db, false};
    db.set_handshake([hook](qb::pg::handshake_session &) { return pumping_hook(hook); });
    auto said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&parked] { return static_cast<bool>(parked.frame); }, 10s)) << "the hook never waited";
    {
        const qb::io::async::detail::inline_resume_scope as_an_ask_reply; // what qb-core holds around such a resume
        parked.frame.resume();
    }
    const bool alive_after = pumping_shared.alive_after;
    EXPECT_TRUE(alive_after) << "the hook's frame was destroyed under its own body";
    EXPECT_TRUE(said->answered) << "connect() waited for the hook: it was not answered by the pass the hook ran";
    EXPECT_FALSE(said->ok);
    if (alive_after) {
        EXPECT_TRUE(hook->resumed);
        EXPECT_FALSE(hook->destroyed) << "the hook was destroyed while a coroutine of the thread was executing";
        EXPECT_TRUE(qb::pg::test::pump_until([&hook] { return hook->destroyed; }, 2s)) << "the hook that waits elsewhere was never cancelled";
    }
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// After a hook the connection calls, nothing of the connection is read unless it is still alive: a hook may destroy it
// -- `on_retry` above all, whose caller looks at the alive token right after it for that order. The restore made after
// the hook read the freed connection (AddressSanitizer: heap-use-after-free in restore_error_()).
TEST(PgsqlStartupError, AConnectionDestroyedByItsOnRetryHookIsNotReadAgain) {
    Backend backend({kTooManyForRole});
    ASSERT_TRUE(backend.listening());
    auto db     = std::make_unique<qb::pg::tcp::database>();
    auto said   = std::make_shared<Said>();
    auto policy = qb::pg::RetryPolicy{}.with_max_attempts(2).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(5s).with_on_retry(
        [&db](int, qb::duration) { db.reset(); });
    qb::io::async::coro_scheduler().spawn(run_in_a_coroutine(*db, backend.dsn(), std::move(policy), said));
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "the run never answered";
    EXPECT_FALSE(said->ok);
    EXPECT_EQ(db, nullptr) << "on_retry was not told: the case tests nothing";
    backend.join();
}

// The same for on_down, told when a plain connect() fails.
TEST(PgsqlStartupError, AConnectionDestroyedByItsOnDownHookIsNotReadAgain) {
    Backend backend({kTooManyForRole});
    ASSERT_TRUE(backend.listening());
    auto db   = std::make_unique<qb::pg::tcp::database>();
    auto said = std::make_shared<Said>();
    db->on_down([&db](qb::io::down_reason) { db.reset(); });
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(*db, backend.dsn(), said));
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "connect() never answered";
    EXPECT_FALSE(said->ok);
    EXPECT_EQ(db, nullptr) << "on_down was not told: the case tests nothing";
    backend.join();
}

// And for on_connected, told when the session is ready: the connect() that ran it answers false.
TEST(PgsqlStartupError, AConnectionDestroyedByItsOnConnectedHookIsNotReadAgain) {
    Backend backend({kHeldSession});
    ASSERT_TRUE(backend.listening());
    auto db   = std::make_unique<qb::pg::tcp::database>();
    auto said = std::make_shared<Said>();
    db->on_connected([&db] { db.reset(); });
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(*db, backend.dsn(), said));
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "connect() never answered";
    EXPECT_FALSE(said->ok);
    EXPECT_EQ(db, nullptr) << "on_connected was not told: the case tests nothing";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// The step the read dispatch gives the queue when a handler contained a refusal's exception is the library's: a second
// refusal reached there, whose callback throws too, is contained and logged, and the queue goes on -- the link stays,
// whichever callback of the chain threw first. Its exception left on(message) and ended the link.
TEST(PgsqlStartupError, ASecondThrowingRefusalReachedAsTheQueueGoesOnLeavesTheSessionSending) {
    for (const bool first_throws : {true, false}) {
        SCOPED_TRACE(first_throws ? "the first callback throws too" : "the second callback alone throws");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), until_released(), say(notification("startup_error_channel")), read_query(),
              say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::notify_cb_consumer db;
        std::vector<int>                answered;
        std::string                     failed;
        int                             refused = 0;
        db.on_notify([&](qb::pg::notification &&) {
            db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
                ++refused;
                db.execute("startup_error_no_such_statement_2", qb::pg::params{}, qb::pg::discard_query,
                           [&refused](qb::pg::error::db_error const &) {
                               ++refused;
                               throw std::runtime_error("the second refusal");
                           });
                db.execute(
                    "SELECT 1", [&answered](qb::pg::transaction &, qb::pg::results) { answered.push_back(1); },
                    [&failed](qb::pg::error::db_error const &e) { failed = e.what(); });
                if (first_throws)
                    throw std::runtime_error("the first refusal");
            });
        });
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        backend.release();
        EXPECT_TRUE(qb::pg::test::pump_until([&] { return answered.size() == 1 || !failed.empty(); }, 2s))
            << "SELECT 1 was neither answered nor failed";
        EXPECT_EQ(refused, 2) << "the two refusals' callbacks did not both run";
        EXPECT_EQ(answered, (std::vector<int>{1})) << "SELECT 1 failed: " << failed;
        EXPECT_EQ(db.state(), qb::io::connection_state::ready);
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
        backend.join();
        EXPECT_EQ(backend.queries(), 1);
    }
}

// An await() made in a callback of a session's end -- here a drained error callback that runs a statement on its own
// connection, refused at once -- does not wipe the connection's word: the later drained callbacks and on_down read the
// loss, not `unknown error`. (Whether it flipped the rest of the drain -- `.then()` run, `.error()` skipped -- is read
// too.)
TEST(PgsqlStartupError, AnAwaitInADrainedCallbackLeavesTheConnectionsWord) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}}); // the link goes after SELECT 1
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        then_ran = false, error_ran = false, awaited = false;
    std::string read_after, at_down;
    db.on_down([&](qb::io::down_reason) { at_down = db.error().what(); });
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        (void) db.execute("SELECT 9", qb::pg::discard_query, qb::pg::discard_error).await();
        awaited = true;
    });
    db.execute("SELECT 3", qb::pg::discard_query, qb::pg::discard_error)
        .then([&then_ran](qb::pg::transaction &) { then_ran = true; })
        .error([&error_ran](qb::pg::error::db_error const &) { error_ran = true; });
    db.execute("SELECT 4", qb::pg::discard_query, [&](qb::pg::error::db_error const &) { read_after = db.error().what(); });
    ASSERT_TRUE(qb::pg::test::pump_until([&at_down] { return !at_down.empty(); }, 10s)) << "the connection never went down";
    ASSERT_TRUE(awaited) << "the drained callback did not await: the case tests nothing";
    EXPECT_EQ(read_after, "database disconnected");
    EXPECT_EQ(at_down, "database disconnected");
    EXPECT_FALSE(then_ran);
    EXPECT_TRUE(error_ran);
    backend.join();
}

// Nor does it reset what the drain set on the connection's root: an await() made in a drained fluent `.error()` -- no
// query node reports a failure after it -- left the root's result true, and the `.then()` queued right behind it ran,
// for work that never ran.
TEST(PgsqlStartupError, AnAwaitInADrainedFluentErrorRunsNoThenBehindIt) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}}); // the link goes after SELECT 1
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        then_ran = false, awaited = false;
    std::string at_down;
    db.on_down([&](qb::io::down_reason) { at_down = db.error().what(); });
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error)
        .error([&](qb::pg::error::db_error const &) {
            (void) db.execute("SELECT 9", qb::pg::discard_query, qb::pg::discard_error).await();
            awaited = true;
        })
        .then([&then_ran](qb::pg::transaction &) { then_ran = true; });
    ASSERT_TRUE(qb::pg::test::pump_until([&at_down] { return !at_down.empty(); }, 10s)) << "the connection never went down";
    ASSERT_TRUE(awaited) << "the fluent callback did not await: the case tests nothing";
    EXPECT_FALSE(then_ran) << "a .then() of the drain ran: the await() reset the root's result";
    EXPECT_EQ(at_down, "database disconnected");
    backend.join();
}

// The same for an await() made in a hook: on_down awaits a statement on its own connection, refused at once, and
// error() after the connect() reads the attempt's error, not `unknown error`.
TEST(PgsqlStartupError, AnAwaitInAHookLeavesTheConnectionsWord) {
    Backend backend({kTooManyForRole});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    std::string           refused;
    db.on_down([&](qb::io::down_reason) {
        auto st = db.execute("SELECT 9", qb::pg::discard_query, qb::pg::discard_error).await();
        refused = st.error().what();
    });
    const bool connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    const auto o         = outcome_of(backend, db, connected);
    ASSERT_FALSE(refused.empty()) << "the hook did not await a refused statement: the case tests nothing";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.code, "53300") << o.what;
}

// Two hooks of one connection can be alive at once: a hook let go by its attempt's end lives until it can be destroyed
// -- here, for as long as a coroutine resumed inline runs the loop --, while the next attempt's hook runs. Said in the
// texts, held here; each is destroyed once it can be.
TEST(PgsqlStartupError, TwoHooksOfOneConnectionCanBeAliveAtOnce) {
    Backend backend({{say(authentication_ok()), say(ready_for_query())}, kHeldSession}); // the first link closes under its hook
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    int                   alive = 0, most = 0;
    db.set_handshake([&alive, &most](qb::pg::handshake_session &) { return counting_hook(&alive, &most); });
    auto said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(
        run_in_a_coroutine(db, backend.dsn(), qb::pg::RetryPolicy{}.with_max_attempts(2).with_initial_delay(1ms).with_jitter(false), said));
    {
        const qb::io::async::detail::inline_resume_scope pumping; // a coroutine qb-core resumed inline that runs the loop
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.startups() == 2; }, 10s)) << "no second attempt";
        EXPECT_TRUE(qb::pg::test::pump_until([&most] { return most == 2; }, 10s))
            << "the first hook was gone before the second began: the window the texts state was not met";
    }
    EXPECT_TRUE(qb::pg::test::pump_until([&alive] { return alive == 1; }, 2s)) << "the first hook was never destroyed";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&alive] { return alive == 0; }, 2s)) << "the second hook was never destroyed";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// A fluent `.error()` chained INSIDE a block is handed the drain's error: a node the drain fails carries it. It read its
// parent node's error, which no drain wrote: `unknown error`.
TEST(PgsqlStartupError, AFluentErrorInsideABlockIsHandedTheDrainsError) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("BEGIN"), backend_msg('Z', {'T'})})),
          read_query(), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string handed;
    db.begin(
        [&handed](qb::pg::transaction &tr) {
            tr.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
            tr.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error).error([&handed](qb::pg::error::db_error const &e) {
                handed = e.what();
            });
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 2; }, 10s)) << "the block's first query never left";
    db.disconnect();
    EXPECT_EQ(handed, "database disconnected by client");
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// A database destroyed with queued work of a live session runs none of its callbacks -- its fluent `.then()` included,
// which ran in the destructor of its node (the parent's result reads true: nothing failed it).
TEST(PgsqlStartupError, ADatabaseDestroyedWithQueuedWorkRunsNoneOfItsFluentCallbacks) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    auto db = std::make_unique<qb::pg::tcp::database>();
    ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
    bool then_ran = false, error_ran = false, query_called = false;
    db->execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    db->execute(
          "SELECT 2", [&query_called](qb::pg::transaction &, qb::pg::results) { query_called = true; },
          [&query_called](qb::pg::error::db_error const &) { query_called = true; })
        .then([&then_ran](qb::pg::transaction &) { then_ran = true; })
        .error([&error_ran](qb::pg::error::db_error const &) { error_ran = true; });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "SELECT 1 never left";
    db.reset();
    EXPECT_FALSE(query_called);
    EXPECT_FALSE(then_ran) << "a fluent .then() of the queued work ran during the destruction";
    EXPECT_FALSE(error_ran);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// A new session starts with the connection's result true: the drain's failure belongs to the session that ended. The
// root's result -- which only await() ever set back -- kept the `false` the drain of the lost session left, and every
// top-level fluent `.then()` of the NEXT session was skipped, its `.error()` run, for a query that succeeded: after a
// reconnection, with or without a hook, and after a connect() made again.
TEST(PgsqlStartupError, ANewSessionStartsWithTheConnectionsResultTrue) {
    for (const int how : {0, 1, 3}) {
        SCOPED_TRACE(how == 0 ? "a reconnection, no hook" : how == 1 ? "a reconnection, on_connected queues a statement" : "connect() again");
        const auto o = then_after_a_drain(how);
        ASSERT_TRUE(o.reached) << "the next session was not reached: the case tests nothing";
        EXPECT_TRUE(o.then_ran) << "a .then() of the next session was skipped";
        EXPECT_FALSE(o.error_ran) << "an .error() of the next session ran for a query that succeeded";
    }
}

// An await() made in a hook of a LIVE session (on_connected) awaits as any caller does: it does not keep a result it
// found. With the drain's `false` found there after a reconnection, the `.then()` of the next session was skipped.
TEST(PgsqlStartupError, AnAwaitInOnConnectedAwaitsAsAnyCaller) {
    const auto o = then_after_a_drain(2);
    ASSERT_TRUE(o.reached) << "the next session was not reached: the case tests nothing";
    EXPECT_TRUE(o.then_ran) << "a .then() of the next session was skipped";
    EXPECT_FALSE(o.error_ran);
}

// A handshake hook whose query the server failed (the session goes on), then an await() in on_connected, then a
// top-level `.then()`: it runs -- the session begins at ready, where the result is reset whatever the hook left.
TEST(PgsqlStartupError, AnAwaitInOnConnectedResetsWhatTheHandshakeHookLeft) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    db.set_handshake([](qb::pg::handshake_session &hs) { return failing_query_hook(hs); });
    db.on_connected([&db] { (void) db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error).await(); });
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool then_ran = false, error_ran = false;
    db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error)
        .then([&then_ran](qb::pg::transaction &) { then_ran = true; })
        .error([&error_ran](qb::pg::error::db_error const &) { error_ran = true; });
    EXPECT_TRUE(qb::pg::test::pump_until([&] { return then_ran || error_ran; }, 5s));
    EXPECT_TRUE(then_ran);
    EXPECT_FALSE(error_ran);
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_EQ(backend.queries(), 3);
}

// Within ONE live session -- measured, as 3.3.0 did it: a failed statement leaves the connection's result false, and
// every later top-level `.then()` is skipped (its `.error()` run, handed that failure) until an await() resets it.
TEST(PgsqlStartupError, AFailedStatementOfALiveSessionSkipsLaterTopLevelThensUntilAnAwait) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        then_ran = false, error_ran = false, then_after_await = false;
    std::string handed;
    db.execute("SELECT bad", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error)
        .then([&then_ran](qb::pg::transaction &) { then_ran = true; })
        .error([&](qb::pg::error::db_error const &e) {
            error_ran = true;
            handed    = e.code;
        });
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return then_ran || error_ran; }, 5s));
    EXPECT_FALSE(then_ran) << "the documented contract changed: the parent's result was success again";
    EXPECT_TRUE(error_ran);
    EXPECT_EQ(handed, "42703");
    (void) db.await();
    db.execute("SELECT 3", qb::pg::discard_query, qb::pg::discard_error).then([&](qb::pg::transaction &) { then_after_await = true; });
    EXPECT_TRUE(qb::pg::test::pump_until([&then_after_await] { return then_after_await; }, 5s)) << "await() did not reset it";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// What the connection's own events say during an await()'s pump stands: on_connected awaits a statement, the link is
// lost under it -- on_down reads the loss, and so does error() after the connect(): the await() wrote `unknown error`
// over it.
TEST(PgsqlStartupError, WhatTheConnectionSaysDuringAnAwaitsPumpStands) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}}); // the link goes under the hook's statement
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    std::string           at_down;
    bool                  awaited = false;
    db.on_connected([&] {
        (void) db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await();
        awaited = true;
    });
    db.on_down([&](qb::io::down_reason) { at_down = db.error().what(); });
    (void) qb::io::async::run_sync(db.connect(backend.dsn()));
    EXPECT_TRUE(qb::pg::test::pump_until([&at_down] { return !at_down.empty(); }, 10s)) << "the connection never went down";
    ASSERT_TRUE(awaited) << "the hook did not await: the case tests nothing";
    EXPECT_EQ(at_down, "database disconnected");
    EXPECT_EQ(std::string{db.error().what()}, "database disconnected");
    backend.join();
}

// An await() made by a caller the connection does not call back -- not owned -- leaves error() as 3.3.0 did: the neutral
// baseline. Kept there, a statement's 42703 was read back as "a failure recorded" by the next await() that found nothing
// queued (it returned false for a call that did nothing), and handed as a stale SQLSTATE to a later .error() whose
// failure writes no error (a success callback that throws).
TEST(PgsqlStartupError, AnAwaitThatIsNotOwnedLeavesErrorAs330Did) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),
          say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_query(),
          say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_query(),
          say(together({command_complete("SELECT 1"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    {
        SCOPED_TRACE("(a) the next await() that finds nothing queued");
        auto failed = db.execute("SELECT bad", qb::pg::discard_query, qb::pg::discard_error).await();
        EXPECT_FALSE(failed);
        EXPECT_EQ(std::string{failed.error().code}, "42703") << "the status lost the statement's error";
        EXPECT_STREQ(db.error().what(), "unknown error") << "error() kept the statement's error after its await()";
        auto nothing = db.await();
        EXPECT_TRUE(nothing) << "an await() with nothing queued reported " << nothing.error().what();
    }
    {
        SCOPED_TRACE("(b) a later .error() whose failure writes no error");
        EXPECT_FALSE(db.execute("SELECT bad", qb::pg::discard_query, qb::pg::discard_error).await());
        bool        error_ran = false;
        std::string handed    = "not handed";
        db.execute(
              "SELECT 1", [](qb::pg::transaction &, qb::pg::results) { throw std::runtime_error("thrown by the success callback"); },
              qb::pg::discard_error)
            .error([&](qb::pg::error::db_error const &e) {
                error_ran = true;
                handed    = e.code;
            });
        ASSERT_TRUE(qb::pg::test::pump_until([&error_ran] { return error_ran; }, 5s)) << "the .error() never ran";
        EXPECT_NE(handed, "42703") << "the .error() was handed the earlier statement's SQLSTATE";
    }
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// A session begins for the user at ready: a handshake hook's failed statement, or a push refused while the hook ran, is
// the handshake's -- the session's first top-level .then() was skipped, its .error() run (with the hook's 42703).
TEST(PgsqlStartupError, WhatTheHandshakeFailedDoesNotCarryIntoTheSession) {
    {
        SCOPED_TRACE("a hook's failed statement");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), read_query(),
              say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_query(),
              say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        db.set_handshake([](qb::pg::handshake_session &hs) { return failing_query_hook(hs); });
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        bool then_ran = false, error_ran = false;
        db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error)
            .then([&then_ran](qb::pg::transaction &) { then_ran = true; })
            .error([&error_ran](qb::pg::error::db_error const &) { error_ran = true; });
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return then_ran || error_ran; }, 5s));
        EXPECT_TRUE(then_ran) << "the session's first .then() was skipped";
        EXPECT_FALSE(error_ran);
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
        backend.join();
    }
    {
        SCOPED_TRACE("a push refused while the hook ran");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})),
              read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        std::string           refused;
        db.set_handshake([dbp = &db, &refused](qb::pg::handshake_session &) { return refused_push_hook(dbp, &refused); });
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        ASSERT_FALSE(refused.empty()) << "the hook's push was not refused: the scope tests nothing";
        bool then_ran = false, error_ran = false;
        db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error)
            .then([&then_ran](qb::pg::transaction &) { then_ran = true; })
            .error([&error_ran](qb::pg::error::db_error const &) { error_ran = true; });
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return then_ran || error_ran; }, 5s));
        EXPECT_TRUE(then_ran) << "the session's first .then() was skipped";
        EXPECT_FALSE(error_ran);
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
        backend.join();
        EXPECT_EQ(backend.queries(), 1) << "the refused push was sent";
    }
}

// One rule for await() and error(): a session of the connection that ENDED under an await() -- the link's loss, a FATAL
// then the loss, a disconnect() made meanwhile (here from a timer) -- leaves error() and the result with the
// connection's word, whoever awaited. A plain top-level await() reset it to `unknown error`.
TEST(PgsqlStartupError, AnAwaitUnderWhichTheSessionEndedKeepsTheConnectionsWord) {
    {
        SCOPED_TRACE("the link lost under the await()");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}}); // closes under the statement
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        EXPECT_FALSE(db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await());
        EXPECT_STREQ(db.error().what(), "database disconnected");
        backend.join();
    }
    {
        SCOPED_TRACE("a FATAL, then the loss, under the await()");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), read_query(),
              say(fatal("57P05", "terminating connection due to idle-session timeout"))}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        EXPECT_FALSE(db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await());
        EXPECT_EQ(std::string{db.error().code}, "57P05") << db.error().what();
        backend.join();
    }
    {
        SCOPED_TRACE("a disconnect() from a timer under the await()");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        qb::io::async::callback([&db] { db.disconnect(); }, 50ms);
        EXPECT_FALSE(db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await());
        EXPECT_STREQ(db.error().what(), "database disconnected by client");
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
        backend.join();
    }
}

// A session begins at ready for error() as for the result: a handshake hook's tolerated ERROR stayed in error(), so the
// session's first await() with nothing queued reported it as its own failure, and a later .error() whose failure writes
// no error was handed its SQLSTATE.
TEST(PgsqlStartupError, ASessionBeginsAtReadyWithErrorNeutral) {
    {
        SCOPED_TRACE("(a) error() and the first empty await()");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), read_query(),
              say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        db.set_handshake([](qb::pg::handshake_session &hs) { return failing_query_hook(hs); });
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        ASSERT_EQ(backend.queries(), 1) << "the hook's statement never reached the backend: the scope tests nothing";
        EXPECT_STREQ(db.error().what(), "unknown error") << "the hook's error carried into the session";
        auto nothing = db.await();
        EXPECT_TRUE(nothing) << "the session's first empty await() reported " << nothing.error().what();
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
        backend.join();
    }
    {
        SCOPED_TRACE("(b) a later .error() whose failure writes no error");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), read_query(),
              say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_query(),
              say(together({command_complete("SELECT 1"), ready_for_query()})), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        db.set_handshake([](qb::pg::handshake_session &hs) { return failing_query_hook(hs); });
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        bool        error_ran = false;
        std::string handed    = "not handed";
        db.execute(
              "SELECT 1", [](qb::pg::transaction &, qb::pg::results) { throw std::runtime_error("thrown by the success callback"); },
              qb::pg::discard_error)
            .error([&](qb::pg::error::db_error const &e) {
                error_ran = true;
                handed    = e.code;
            });
        ASSERT_TRUE(qb::pg::test::pump_until([&error_ran] { return error_ran; }, 5s)) << "the .error() never ran";
        EXPECT_NE(handed, "42703") << "the .error() was handed the hook's SQLSTATE";
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
        backend.join();
    }
}

// An await() under a handler of its own connection's read dispatch (on_notify) with work queued could never return:
// nothing of the connection is read until the handler returns. It hung (3.3.0 the same); it is refused at once, and
// the statement leaves -- it was sent -- and is answered once the handler has returned. A watchdog, joined on every way
// out, ends the process if it hangs.
TEST(PgsqlStartupError, AnAwaitUnderTheReadDispatchIsRefused) {
    std::atomic<bool> done{false};
    std::thread       watchdog([&done] {
        for (int i = 0; i < 200 && !done; ++i)
            std::this_thread::sleep_for(100ms);
        if (!done) {
            std::fputs("AnAwaitUnderTheReadDispatchIsRefused: await() did not return within 20 s\n", stderr);
            std::_Exit(3);
        }
    });
    const auto        stop_watching = qb::scope_guard([&] {
        done = true;
        watchdog.join();
    });
    Backend           backend(
        {{say(authentication_ok()), say(ready_for_query()), until_released(), say(notification("startup_error_channel")), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::notify_cb_consumer db;
    bool                            returned = false, ok = true, answered = false;
    std::string                     why;
    db.on_notify([&](qb::pg::notification &&) {
        auto st =
            db.execute("SELECT 0", [&answered](qb::pg::transaction &, qb::pg::results) { answered = true; }, qb::pg::discard_error).await();
        returned = true;
        ok       = static_cast<bool>(st);
        why      = st.error().what();
    });
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&returned] { return returned; }, 10s)) << "the notification never came";
    EXPECT_FALSE(ok);
    EXPECT_NE(why.find("read dispatch"), std::string::npos) << why;
    EXPECT_TRUE(qb::pg::test::pump_until([&answered] { return answered; }, 5s)) << "the statement was never answered";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// The refusal's border on the other side: on_connected is resumed through the coroutine scheduler, outside on(message)
// -- not a handler of the read dispatch, not a completion callback. An await() there that finds work queued is NOT
// refused: its statement leaves, is answered, and the status is a success.
TEST(PgsqlStartupError, AnAwaitInOnConnectedThatFindsWorkQueuedIsNotRefused) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 1"), ready_for_query()})),
          read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    bool                  ran = false, ok = false, answered = false;
    std::string           why = "not awaited";
    db.on_connected([&] {
        ran = true;
        auto st =
            db.execute("SELECT 1", [&answered](qb::pg::transaction &, qb::pg::results) { answered = true; }, qb::pg::discard_error).await();
        ok  = static_cast<bool>(st);
        why = st.error().what();
    });
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    ASSERT_TRUE(qb::pg::test::pump_until([&ran] { return ran; }, 5s)) << "on_connected was never told";
    EXPECT_TRUE(ok) << "the await() in on_connected was refused or failed: " << why;
    EXPECT_TRUE(answered) << "its statement was never answered";
    EXPECT_EQ(backend.queries(), 1) << "the backend did not read the statement";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

// An await()'s status is a record of its own window: a failure written on the awaiting node while it pumps is recorded
// then, and nothing that resets the shared state later in the same loop turn turns it into a success. Over a Unix-domain
// socket with a reconnection policy armed, the run's first attempt connects in the loss's own turn and its install
// reset the result and error() before the await() read them: the statement the loss failed was reported as a SUCCESS.
// Twins: the same over TCP (the connect completes on a later turn) and over the Unix socket with no policy. error()
// after the await() is the connection's word at return: the loss -- or, a new attempt installed meanwhile, that
// attempt's.
TEST(PgsqlStartupError, AStatementTheLossFailedIsNeverReportedAsSuccess) {
#ifndef _WIN32
    {
        SCOPED_TRACE("a Unix-domain socket, a reconnection policy armed");
        UdsBackend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}, {read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        db.enable_auto_reconnect(
            qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(2s));
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn()))) << db.error().what();
        const auto seen = await_one_statement_through_the_loss(db);
        ASSERT_TRUE(seen.failed_by_callback) << "the statement was not failed: the scope tests nothing";
        EXPECT_EQ(seen.handed, "database disconnected");
        EXPECT_FALSE(seen.status_ok) << "await() reported success for a statement the loss failed";
        EXPECT_EQ(seen.status_what, "database disconnected");
        if (seen.state_after == qb::io::connection_state::handshaking) {
            EXPECT_EQ(seen.error_after, "unknown error") << "a new attempt was installed: error() is its";
        } else {
            EXPECT_EQ(seen.error_after, "database disconnected");
        }
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
        backend.join();
    }
    {
        SCOPED_TRACE("a Unix-domain socket, no policy");
        UdsBackend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn()))) << db.error().what();
        const auto seen = await_one_statement_through_the_loss(db);
        ASSERT_TRUE(seen.failed_by_callback);
        EXPECT_FALSE(seen.status_ok) << seen.status_what;
        EXPECT_EQ(seen.error_after, "database disconnected");
        backend.join();
    }
#endif
    {
        SCOPED_TRACE("loopback TCP, a reconnection policy armed");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}, {read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        db.enable_auto_reconnect(
            qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(2s));
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        const auto seen = await_one_statement_through_the_loss(db);
        ASSERT_TRUE(seen.failed_by_callback);
        EXPECT_FALSE(seen.status_ok) << seen.status_what;
        EXPECT_EQ(seen.status_what, "database disconnected");
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
        backend.join();
    }
}

// The same on a live session, with no loss: a nested await() that pumps while the outer one's statement fails, then
// resets the shared state on its exit, made the outer one report SUCCESS for its failed statement (3.3.0 the same, read).
// The outer await()'s record keeps the failure.
TEST(PgsqlStartupError, ANestedAwaitOnALiveSessionLeavesTheOuterAwaitItsFailure) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(),                 // SELECT 2, the coroutine's
          say(together({command_complete("SELECT 0"), ready_for_query()})), read_query(), // SELECT bad, the outer
          say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_query(),
          say(together({command_complete("SELECT 0"), ready_for_query()})), // SELECT 3, the nested
          read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto in = std::make_shared<Inner>();
    qb::io::async::coro_scheduler().spawn(coroutine_then_await(db, in));
    ASSERT_TRUE(qb::pg::test::pump_until([&in] { return in->pushed; }, 5s));
    bool failed = false;
    auto st     = db.execute("SELECT bad", qb::pg::discard_query, [&failed](qb::pg::error::db_error const &) { failed = true; }).await();
    ASSERT_TRUE(failed) << "the outer statement did not fail: the case tests nothing";
    ASSERT_TRUE(in->resumed) << "the coroutine did not run inside the outer await(): the case tests nothing";
    EXPECT_FALSE(st) << "the outer await() reported success for its failed statement";
    EXPECT_EQ(std::string{st.error().code}, "42703");
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
    backend.join();
    EXPECT_EQ(backend.queries(), 3) << "the three statements did not all reach the backend";
}

// What an await() waits on may be destroyed under it: on_connected -- a hook the texts allow to destroy the connection --
// ran inside the pump of an await() made from main and destroyed it; the await() read and wrote the freed connection
// (heap-use-after-free, v3.3.0 the same; a frame unlink tried before this fix wrote into it too). The destruction now tells the
// await()'s frame, tested after each turn of its pump: it returns at once, false, reading nothing of the connection.
// Twin: the hook does not destroy.
TEST(PgsqlStartupError, AnAwaitSurvivesOnConnectedDestroyingTheConnection) {
    {
        SCOPED_TRACE("on_connected destroys the connection");
        const auto seen = await_while_a_hook_destroys(DestroyIn::on_connected, true);
        EXPECT_EQ(seen.connected, 1) << "on_connected did not run inside the await(): the case tests nothing";
        EXPECT_FALSE(seen.owner_alive);
        EXPECT_FALSE(seen.ok);
        EXPECT_EQ(seen.what, "the connection was destroyed while this await() waited");
    }
    {
        SCOPED_TRACE("on_connected does not destroy it");
        const auto seen = await_while_a_hook_destroys(DestroyIn::on_connected, false);
        EXPECT_EQ(seen.connected, 1);
        EXPECT_TRUE(seen.owner_alive);
        EXPECT_TRUE(seen.ok) << seen.what;
    }
}

// The same through on_down ending a connect() that did not reach ready: the backend closes the link under the hook's
// statement, the attempt fails, and on_down destroys the connection inside the await()'s pump.
TEST(PgsqlStartupError, AnAwaitSurvivesOnDownDestroyingTheConnection) {
    {
        SCOPED_TRACE("on_down destroys the connection");
        const auto seen = await_while_a_hook_destroys(DestroyIn::on_down, true);
        EXPECT_EQ(seen.downs, 1) << "on_down did not run inside the await(): the case tests nothing";
        EXPECT_FALSE(seen.owner_alive);
        EXPECT_FALSE(seen.ok);
        EXPECT_EQ(seen.what, "the connection was destroyed while this await() waited");
    }
    {
        SCOPED_TRACE("on_down does not destroy it");
        const auto seen = await_while_a_hook_destroys(DestroyIn::on_down, false);
        EXPECT_EQ(seen.downs, 1);
        EXPECT_TRUE(seen.owner_alive);
        EXPECT_FALSE(seen.ok) << "the hook's statement, failed by the loss, was reported as a success";
    }
}

// A block's await() made from main, outside the block's callbacks, pumps until the block's queue is empty -- and the
// block's node is popped and destroyed by its completion inside that pump: the await() read the freed node
// (heap-use-after-free, v3.3.0 the same). The node's destruction tells the frame: the await() returns the block's outcome
// -- the first failure of its subtree, the failing statement's error, which the block records when its child fails; or
// success -- and reads nothing of it again. Twin: the same awaited on the connection (never the
// block node's own neutral text).
TEST(PgsqlStartupError, AnAwaitThroughABlockOutsideItsCallbacksReturnsTheBlocksOutcome) {
    {
        SCOPED_TRACE("through the block");
        const auto seen = await_a_block_outside_its_callbacks(true, false);
        EXPECT_TRUE(seen.ok) << seen.what;
        EXPECT_EQ(seen.end_query, "commit") << "the end query the backend read";
        EXPECT_EQ(seen.queries, 4);
    }
    {
        SCOPED_TRACE("through the block, its second statement failing");
        const auto seen = await_a_block_outside_its_callbacks(true, true);
        EXPECT_FALSE(seen.ok) << "the block's failure was reported as a success";
        EXPECT_EQ(seen.code, "42703") << "the block's status does not say why it failed: " << seen.what;
        EXPECT_EQ(seen.what, "column \"bad\" does not exist");
        EXPECT_EQ(seen.end_query, "rollback") << "the end query the backend read";
        EXPECT_EQ(seen.queries, 4);
    }
    {
        SCOPED_TRACE("on the connection");
        const auto seen = await_a_block_outside_its_callbacks(false, false);
        EXPECT_TRUE(seen.ok) << seen.what;
        EXPECT_EQ(seen.end_query, "commit") << "the end query the backend read";
        EXPECT_EQ(seen.queries, 4);
    }
}

// A session that BEGINS while an await() waits wins over "not ready at entry": an await() made from main during a
// handshake whose hook tolerated an ERROR (42P01, then the connection's word) left that ERROR in error() once the
// session was ready inside its pump -- written back over the session's neutral start ("a session begins at ready ...
// error() neutral, whatever its handshake failed"). Twin: no await() during the handshake.
TEST(PgsqlStartupError, AnAwaitAcrossTheSessionsStartLeavesErrorNeutral) {
    for (const bool await_it : {true, false}) {
        SCOPED_TRACE(await_it ? "an await() during the handshake" : "no await() during the handshake");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), read_query(),
              say(together({error_response("ERROR", "42P01", "relation \"missing_table\" does not exist"), ready_for_query()})), read_query(),
              until_released(), say(together({command_complete("SELECT 1"), ready_for_query()})), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        std::string           first, second;
        db.set_handshake([&first, &second](qb::pg::handshake_session &hs) { return tolerant_hook(hs, &first, &second); });
        auto said = std::make_shared<Said>();
        qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), said));
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 2; }, 5s)) << "the hook's second statement never left";
        ASSERT_EQ(std::string{db.error().code}, "42P01") << "the tolerated ERROR was not the connection's word: the case tests nothing";
        backend.release();
        if (await_it) {
            auto st = db.await(); // the hook's second statement is queued: it pumps across the session's start
            EXPECT_TRUE(st) << st.error().what();
        }
        ASSERT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 5s));
        EXPECT_TRUE(said->ok);
        EXPECT_EQ(db.state(), qb::io::connection_state::ready);
        EXPECT_EQ(std::string{db.error().code}, "") << "the handshake's ERROR outlived the session's start: " << db.error().what();
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
        backend.join();
    }
}

// The reported mark travels with its word: an await() reported the loss; a statement submitted then was refused (the
// loss kept beside error()); an empty await() reported the refusal; disconnect() put the loss back -- and the mark was
// cleared with it, so the next empty await() reported the loss a second time, nothing having failed since (88a98f7
// and v3.3.0 reported success).
TEST(PgsqlStartupError, ALossReportedOnceIsNotReportedAgainWhenPutBack) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}, {read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false).with_connect_timeout(2s));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto outer = db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await();
    ASSERT_FALSE(outer);
    ASSERT_EQ(std::string{outer.error().what()}, "database disconnected");
    std::string refused;
    db.execute("SELECT 2", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e) { refused = e.what(); });
    ASSERT_EQ(refused, "connection is not established; query rejected (the handle is disconnected)") << "premise";
    auto flushed = db.await();
    EXPECT_FALSE(flushed) << "the refusal, not reported yet, was not reported";
    db.disconnect();
    EXPECT_EQ(std::string{db.error().what()}, "database disconnected") << "disconnect() between two attempts keeps the loss";
    auto next = db.await();
    EXPECT_TRUE(next) << "the loss, reported by the first await(), was reported again: " << next.error().what();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
    backend.join();
}

// A frame keeps the FIRST failure of its window, the cause, and a session's end is recorded when the connection says
// its word, before any callback of the user runs: the in-flight statement's error callback, run by the loss, submitted
// again -- refused --, and the await()'s status carried that refusal instead of the loss that failed the awaited
// statement. Twin: the callback submits nothing.
TEST(PgsqlStartupError, ACallbacksRefusalDoesNotReplaceTheLossInTheStatus) {
    for (const bool push : {true, false}) {
        SCOPED_TRACE(push ? "the error callback submits again" : "the error callback submits nothing");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}}); // closes under SELECT 1
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db; // no policy: down after the loss
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        std::string handed, refused;
        auto        st =
            db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
                  handed = e.what();
                  if (push)
                      db.execute("SELECT 2", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e2) { refused = e2.what(); });
              }).await();
        EXPECT_EQ(handed, "database disconnected");
        if (push) {
            EXPECT_EQ(refused, "connection is not established; query rejected (the handle is disconnected)") << "premise";
        }
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().what()}, "database disconnected") << "the status carries another statement's refusal";
        EXPECT_EQ(std::string{db.error().what()}, "database disconnected");
        backend.join();
    }
}

// Pins of what the texts now say, as 3.3.0 did. An await() reports the failures of its own
// window; a failure found unreported at entry is reported by an await() that finds nothing queued -- with work queued it
// stays error()'s word and that await() reports its own window.
TEST(PgsqlStartupError, AFailureFoundAtEntryIsReportedByAnAwaitThatFindsNothingQueued) {
    for (const bool queue_second : {true, false}) {
        SCOPED_TRACE(queue_second ? "work queued at entry" : "nothing queued at entry");
        Script script{
            say(authentication_ok()), say(ready_for_query()), read_query(),
            say(together({error_response("ERROR", "42P01", "relation \"missing\" does not exist"), ready_for_query()}))
        };
        if (queue_second) {
            script.push_back(read_query());
            script.push_back(say(together({command_complete("SELECT 1"), ready_for_query()})));
        }
        script.push_back(read_until_closed());
        Backend backend({script});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        bool failed = false;
        db.execute("SELECT * FROM missing", qb::pg::discard_query, [&failed](qb::pg::error::db_error const &) { failed = true; });
        ASSERT_TRUE(qb::pg::test::pump_until([&failed] { return failed; }, 5s)) << "the first statement did not fail";
        auto first = queue_second ? db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await() : db.await();
        if (queue_second) {
            EXPECT_TRUE(first) << "an await() with work queued reports its own window";
            EXPECT_EQ(std::string{db.error().what()}, "unknown error") << "the await() resets error() at its exit, as 3.3.0 did";
        } else {
            EXPECT_FALSE(first) << "the failure found unreported at entry was not reported";
            EXPECT_EQ(std::string{first.error().code}, "42P01");
        }
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
        backend.join();
    }
}

// error() becomes the new attempt's once its link is INSTALLED; until then it is the loss: over TCP the run's first
// attempt has begun when the await() returns (`reconnecting`), its link not installed yet.
TEST(PgsqlStartupError, ErrorIsTheLossUntilTheNewAttemptsLinkIsInstalled) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}, {read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(0ms).with_jitter(false).with_connect_timeout(2s));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto st = db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await();
    EXPECT_FALSE(st);
    EXPECT_EQ(std::string{st.error().what()}, "database disconnected");
    EXPECT_EQ(db.state(), qb::io::connection_state::reconnecting);
    EXPECT_EQ(std::string{db.error().what()}, "database disconnected") << "no link of the new attempt was installed yet";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
    backend.join();
}

// "Never a success for a failure recorded on the awaiting node" -- a statement a savepoint recovered is not one: its
// failure callback ran, the savepoint rolled back and released, and the await() reports success.
TEST(PgsqlStartupError, AStatementASavepointRecoveredLeavesTheAwaitASuccess) {
    auto ok_rfq = [](char const *tag) {
        return say(together({command_complete(tag), ready_for_query()}));
    };
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), ok_rfq("BEGIN"), read_query(), ok_rfq("SAVEPOINT"), read_query(),
          say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_query(),
          ok_rfq("ROLLBACK"), read_query(), ok_rfq("RELEASE"), read_query(), ok_rfq("COMMIT"), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool stmt_failed = false, savepoint_error = false;
    auto st = db.begin([&](qb::pg::detail::Transaction &tr) {
                    tr.savepoint(
                        "sp",
                        [&](qb::pg::detail::Transaction &sp) {
                            sp.execute("SELECT bad", qb::pg::discard_query, [&](qb::pg::error::db_error const &) { stmt_failed = true; });
                        },
                        [&](qb::pg::error::db_error const &) { savepoint_error = true; });
                }).await();
    ASSERT_TRUE(stmt_failed) << "the statement did not fail: the case tests nothing";
    EXPECT_TRUE(savepoint_error);
    EXPECT_TRUE(st) << st.error().what();
    EXPECT_EQ(backend.queries(), 6);
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
    backend.join();
    EXPECT_EQ(std::string{backend.last_message().c_str()}, "commit") << "the end query the backend read";
}

// A block that FAILED is never committed: an await() never changes a node's state below the root, and the Begin node
// keeps an abort mark that its COMMIT / ROLLBACK choice reads. A block whose begin callback threw after queuing its
// statements, awaited from main, had its result reset by the await(): its statements all ran and it was COMMITTED (the
// backend read BEGIN | INSERT 1 | INSERT 2 | COMMIT; live PostgreSQL kept 2 rows), its status success. Each way a block
// fails -- its callback throws, a statement fails, a `.then()` chained in it throws --, awaited from main and not: the
// backend reads ROLLBACK and never COMMIT, the awaited block's status says why.
TEST(PgsqlStartupError, AFailedBlockIsNeverCommittedAwaitedOrNot) {
    struct Row {
        BlockFails  how;
        char const *name, *why, *code;
    };
    for (auto const &row :
         {Row{BlockFails::begin_callback_throws, "the begin callback throws", "validation failed: abort this block", "00000"},
          Row{BlockFails::a_statement_fails, "a statement fails", "column \"bad\" does not exist", "42703"},
          Row{BlockFails::a_then_throws, "a .then() throws", "the then refused the row", "00000"}}) {
        for (const bool await_it : {true, false}) {
            SCOPED_TRACE(std::string{row.name} + (await_it ? ", awaited from main" : ", not awaited"));
            const auto seen = a_failed_block(row.how, await_it);
            EXPECT_EQ(seen.read.find("COMMIT"), std::string::npos) << "a failed block was COMMITTED: " << seen.read;
            EXPECT_NE(seen.read.find("ROLLBACK"), std::string::npos) << seen.read;
            EXPECT_EQ(seen.read.find("INSERT INTO t VALUES (2)"), std::string::npos) << "a failed block sent its next statement: " << seen.read;
            EXPECT_FALSE(seen.heard.empty()) << "the block's error callback heard nothing";
            if (await_it) {
                EXPECT_NE(seen.status.find("FAILED"), std::string::npos) << seen.status;
                EXPECT_NE(seen.status.find(row.why), std::string::npos) << "the block's status does not say why: " << seen.status;
            }
        }
    }
}

// A session's end is recorded, as the connection says its word, on EVERY await() frame open on the connection -- a
// block's too --, before any callback of the user runs: through a block awaited outside its callbacks, the in-flight
// statement's error callback pushed on the block -- refused -- and the block's status carried that refusal instead of
// the loss. Twin: the callback pushes nothing.
TEST(PgsqlStartupError, ABlocksStatusCarriesTheLossNotACallbacksRefusal) {
    for (const bool push : {true, false}) {
        SCOPED_TRACE(push ? "the statement's error callback pushes on the block" : "it pushes nothing");
        Responder backend([](std::string const &text, int index) {
            Answer a = answer_by_text(text);
            if (index == 1) {
                a.kind = Answer::Kind::close; // the block's statement: the backend closes under it once released
                a.hold = true;
            }
            return a;
        });
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db; // no policy: down after the loss
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        qb::pg::detail::Transaction *block = nullptr;
        std::string                  handed, refused;
        db.begin([&](qb::pg::detail::Transaction &tr) {
            block = &tr;
            tr.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
                handed = e.what();
                if (push)
                    block->execute("SELECT 3", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e2) { refused = e2.what(); });
            });
        });
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return block != nullptr && backend.queries() == 2; }, 5s));
        backend.release();
        auto st = block->await();
        EXPECT_EQ(handed, "database disconnected");
        if (push) {
            EXPECT_EQ(refused, "connection is not established; query rejected (the handle is disconnected)") << "premise";
        }
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().what()}, "database disconnected") << "the block's status: " << shown(st);
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
        backend.join();
    }
    {
        // The in-flight statement belongs to a SAVEPOINT of the awaited block: its failure is recorded, before its
        // callback, on the savepoint only (query_failed(): the node and its parent) -- the block's frame hears the loss
        // from the session's end recorded on every frame, or from no one before that callback's refused push.
        SCOPED_TRACE("a savepoint's statement in flight; its callback pushes on the block");
        Responder backend([](std::string const &text, int index) {
            Answer a = answer_by_text(text);
            if (text.rfind("SAVEPOINT", 0) == 0)
                a.tag = "SAVEPOINT";
            if (index == 2) {
                a.kind = Answer::Kind::close; // the savepoint's statement: the backend closes under it once released
                a.hold = true;
            }
            return a;
        });
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        qb::pg::detail::Transaction *block = nullptr;
        std::string                  handed, refused;
        db.begin([&](qb::pg::detail::Transaction &tr) {
            block = &tr;
            tr.savepoint("sp", [&](qb::pg::detail::Transaction &sp) {
                sp.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
                    handed = e.what();
                    block->execute("SELECT 3", qb::pg::discard_query, [&refused](qb::pg::error::db_error const &e2) { refused = e2.what(); });
                });
            });
        });
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return block != nullptr && backend.queries() == 3; }, 5s));
        backend.release();
        auto st = block->await();
        EXPECT_EQ(handed, "database disconnected");
        EXPECT_EQ(refused, "connection is not established; query rejected (the handle is disconnected)") << "premise";
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().what()}, "database disconnected") << "the block's status: " << shown(st);
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
        backend.join();
    }
}

// A failing statement's error is recorded BEFORE its callback runs, on the connection too: its error callback called
// disconnect(), whose client's end was recorded first, and the status said `database disconnected by client` instead of
// the ERROR that failed the awaited statement (3.3.0 said the ERROR). And the first failure of a window is its cause:
// two statements failing in one window, the status carries the first (3.3.0: the last).
TEST(PgsqlStartupError, AFailingStatementsErrorIsRecordedBeforeItsCallback) {
    {
        SCOPED_TRACE("the failing statement's callback disconnects");
        Responder backend([](std::string const &text, int) { return answer_by_text(text); });
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        std::string handed;
        auto        st = db.execute("SELECT * FROM bad2", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
                        handed = e.what();
                        db.disconnect();
                           }).await();
        EXPECT_EQ(handed, "relation \"bad2\" does not exist");
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().code}, "42P01") << "the cause was replaced: " << shown(st);
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
        backend.join();
    }
    {
        SCOPED_TRACE("two statements fail in one window");
        Responder backend([](std::string const &text, int) { return answer_by_text(text); });
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        db.execute("SELECT bad1", qb::pg::discard_query, qb::pg::discard_error);
        db.execute("SELECT * FROM bad2", qb::pg::discard_query, qb::pg::discard_error);
        auto st = db.await();
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().code}, "42703") << "not the window's first failure: " << shown(st);
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
        backend.join();
    }
}

// A statement whose SUCCESS callback throws: its error is recorded on the connection's frames as through a block -- the
// same text both ways. On the connection the status carried the connection's word (neutral, `unknown error`); through a
// block, the client error.
TEST(PgsqlStartupError, AThrowingSuccessCallbacksErrorIsTheStatusOnTheConnectionAndThroughABlock) {
    for (const bool through_block : {false, true}) {
        SCOPED_TRACE(through_block ? "through a block" : "on the connection");
        Responder backend([](std::string const &text, int index) {
            Answer a = answer_by_text(text);
            a.hold   = index == 1;
            return a;
        });
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        std::string handed;
        auto        thrower = [](qb::pg::detail::Transaction &) {
            throw std::runtime_error("the row is not what we wanted");
        };
        auto on_err = [&handed](qb::pg::error::db_error const &e) {
            handed = e.what();
        };
        std::string status;
        if (through_block) {
            qb::pg::detail::Transaction *block = nullptr;
            db.begin([&](qb::pg::detail::Transaction &tr) {
                block = &tr;
                tr.execute("SELECT 1", thrower, on_err);
            });
            ASSERT_TRUE(qb::pg::test::pump_until([&] { return block != nullptr && backend.queries() == 2; }, 5s));
            backend.release();
            auto st = block->await();
            status  = shown(st);
            (void) db.await();
        } else {
            db.execute("SELECT 0", qb::pg::discard_query, qb::pg::discard_error);
            db.execute("SELECT 1", thrower, on_err);
            backend.release();
            auto st = db.await();
            status  = shown(st);
        }
        EXPECT_EQ(handed, "the row is not what we wanted");
        EXPECT_NE(status.find("FAILED"), std::string::npos) << status;
        EXPECT_NE(status.find("'the row is not what we wanted'"), std::string::npos) << status;
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
        backend.join();
    }
}

// A savepoint whose callback threw after queuing its statements is rolled back to (ROLLBACK TO, RELEASE) and the
// enclosing block goes on and commits -- by design. Its own outcome is a failure: awaited from outside its callbacks it
// reported ok, and a fluent `.error()` chained in it did not run while a `.then()` did -- on_before_pop() hands the
// enclosing block the cleanup's result (true), and that true was what the savepoint's frame and its fluent children read
// as it went. Now its await() reports the throw, its `.error()` runs and its `.then()` does not, as for a block; what the
// backend reads is unchanged.
TEST(PgsqlStartupError, ASavepointWhoseCallbackThrewReportsItsFailure) {
    // It sends nothing it queued: the held query is its ROLLBACK TO, and its EndSavePoint keeps it alive
    // until that is answered -- awaited from main meanwhile, it reports the throw.
    for (const bool await_it : {true, false}) {
        SCOPED_TRACE(await_it ? "the savepoint awaited from main" : "not awaited");
        Responder backend([](std::string const &text, int index) {
            Answer a = answer_by_text(text);
            for (auto const *tag : {"SAVEPOINT", "RELEASE", "ROLLBACK"})
                if (text.rfind(tag, 0) == 0)
                    a.tag = tag;
            a.hold = index == 2; // the savepoint's ROLLBACK TO: held until main has made its decision
            return a;
        });
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        qb::pg::detail::Transaction *sp_node = nullptr;
        std::string                  sp_heard, block_heard;
        bool                         error_ran = false, then_ran = false;
        db.begin(
            [&](qb::pg::detail::Transaction &tr) {
                tr.savepoint(
                    "sp",
                    [&](qb::pg::detail::Transaction &sp) {
                        sp_node = &sp;
                        sp.execute("INSERT INTO t VALUES (1)", qb::pg::discard_query, qb::pg::discard_error)
                            .error([&error_ran](qb::pg::error::db_error const &) { error_ran = true; })
                            .then([&then_ran](qb::pg::detail::Transaction &) { then_ran = true; });
                        sp.execute("INSERT INTO t VALUES (2)", qb::pg::discard_query, qb::pg::discard_error);
                        throw std::runtime_error("abort the savepoint");
                    },
                    [&sp_heard](qb::pg::error::db_error const &e) { sp_heard = e.what(); });
                tr.execute("INSERT INTO t VALUES (3)", qb::pg::discard_query, qb::pg::discard_error);
            },
            [&block_heard](qb::pg::error::db_error const &e) { block_heard = e.what(); });
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return sp_node != nullptr && backend.queries() == 3; }, 5s))
            << "the savepoint's callback never ran, or its ROLLBACK TO never left";
        backend.release();
        if (await_it) {
            auto st = sp_node->await(); // from main, outside every callback of the connection
            EXPECT_FALSE(st) << "a savepoint whose callback threw reported success";
            EXPECT_EQ(std::string{st.error().what()}, "abort the savepoint") << shown(st);
        }
        (void) qb::pg::test::pump_until(
            [&backend] { return backend.read().find("COMMIT") != std::string::npos || backend.read().find("| ROLLBACK") != std::string::npos; },
            5s);
        (void) db.await();
        const std::string read = backend.read();
        EXPECT_EQ(read, "BEGIN | SAVEPOINT \"SP\" | ROLLBACK TO SAVEPOINT \"SP\" | RELEASE SAVEPOINT \"SP\" | INSERT INTO t VALUES (3) | "
                        "COMMIT")
            << "what the backend read";
        EXPECT_EQ(sp_heard, "abort the savepoint") << "the savepoint's error callback";
        EXPECT_TRUE(block_heard.empty()) << "the enclosing block failed: " << block_heard;
        EXPECT_TRUE(error_ran) << "the savepoint's fluent .error() did not run";
        EXPECT_FALSE(then_ran) << "the savepoint's fluent .then() ran";
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
        backend.join();
    }
}

// The cause travels with the failure, to every node it fails: a failing statement's error is
// recorded, before its callback runs, on the statement and on every node above it up to the root or to the first
// savepoint (which may recover it), and a node below the root keeps it in its error(); a begin callback's throw tells the
// connection too. (1) A block's failing statement whose error callback disconnects, the block awaited ON THE CONNECTION,
// reported `database disconnected by client` (3.3.0: the statement's ERROR). (2) A failing statement one callback deep
// -- queued from a statement's success callback -- left the awaited block or savepoint `unknown error`. (3) A begin
// callback's throw, or a block statement's success callback's, awaited on the connection: `unknown error`. (4) A fluent
// `.error()` in a block or a savepoint rolled back to was handed `unknown error`.
TEST(PgsqlStartupError, TheCauseTravelsWithTheFailureToEveryNodeItFails) {
    using Tx     = qb::pg::detail::Transaction;
    auto code_of = [](Tx::status &st) {
        return std::string{st.error().code};
    };
    {
        SCOPED_TRACE("(1) a block's failing statement disconnects in its error callback, awaited on the connection");
        TxSession s;
        auto      st =
            s.db.begin([&](Tx &tr) { tr.execute(kBad, qb::pg::discard_query, [&](qb::pg::error::db_error const &) { s.db.disconnect(); }); },
                       qb::pg::discard_error)
                .await();
        EXPECT_FALSE(st);
        EXPECT_EQ(code_of(st), "42703") << shown(st);
    }
    for (const bool through_savepoint : {false, true})
        for (const bool deep : {true, false}) {
            SCOPED_TRACE(std::string{"(2) "} + (deep ? "one callback deep" : "direct")
                         + (through_savepoint ? ", the savepoint awaited" : ", the block awaited"));
            TxSession s([through_savepoint](std::string const &, int index) {
                Wish w;
                w.hold = index == (through_savepoint ? 2 : 1);
                return w;
            });
            Tx       *awaited = nullptr;
            auto      body    = [deep](Tx &on) {
                if (deep)
                    on.execute(insert(1), [](Tx &q) { q.execute(kBad, qb::pg::discard_query, qb::pg::discard_error); }, qb::pg::discard_error);
                else {
                    on.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error);
                    on.execute(kBad, qb::pg::discard_query, qb::pg::discard_error);
                }
            };
            s.db.begin(
                [&](Tx &tr) {
                    if (through_savepoint)
                        tr.savepoint(
                            "sp1",
                            [&](Tx &sp) {
                                awaited = &sp;
                                body(sp);
                            },
                            qb::pg::discard_error);
                    else {
                        awaited = &tr;
                        body(tr);
                    }
                },
                qb::pg::discard_error);
            ASSERT_TRUE(qb::pg::test::pump_until([&] { return awaited != nullptr && s.backend.queries() >= (through_savepoint ? 3 : 2); }, 5s));
            s.backend.release();
            auto st = awaited->await();
            (void) s.db.await();
            EXPECT_FALSE(st);
            EXPECT_EQ(code_of(st), "42703") << shown(st);
        }
    {
        SCOPED_TRACE("(3) the begin callback threw and the block's error callback disconnects, awaited on the connection");
        TxSession s;
        auto      st = s.db.begin([](Tx &) { throw std::runtime_error("the callback threw"); },
                                  [&s](qb::pg::error::db_error const &) { s.db.disconnect(); })
                           .await();
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().what()}, "the callback threw")
            << "the throw is told before the block's error callback runs: " << shown(st);
    }
    for (const int where : {1, 2, 0}) {
        SCOPED_TRACE(where == 1   ? "(3) the begin callback threw, awaited on the connection"
                     : where == 2 ? "(3) a block statement's success callback threw, awaited on the connection"
                                  : "(3) a top-level statement's success callback threw (the twin)");
        TxSession s;
        auto      thrower = [](Tx &) {
            throw std::runtime_error("the callback threw");
        };
        auto st = where == 0 ? s.db.execute(insert(1), thrower, qb::pg::discard_error).await()
                             : s.db.begin(
                                       [&, where](Tx &tr) {
                                           if (where == 1)
                                               throw std::runtime_error("the callback threw");
                                           tr.execute(insert(1), thrower, qb::pg::discard_error);
                                       },
                                       qb::pg::discard_error)
                                   .await();
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().what()}, "the callback threw") << shown(st);
    }
    for (const int where : {1, 2, 0, 3}) {
        SCOPED_TRACE(where == 1   ? "(4) a fluent .error() in a block"
                     : where == 2 ? "(4) in a savepoint rolled back to"
                     : where == 0 ? "(4) on the connection (the twin)"
                                  : "(4) in a savepoint whose callback threw (the twin)");
        TxSession   s;
        std::string handed = "<never ran>";
        auto        fluent = [&handed](qb::pg::error::db_error const &e) {
            handed = std::string{e.code} + " " + e.what();
        };
        if (where == 0)
            (void) s.db.execute(kBad, qb::pg::discard_query, qb::pg::discard_error).error(fluent).await();
        else
            (void) s.db
                .begin(
                    [&, where](Tx &tr) {
                        if (where == 1)
                            tr.execute(kBad, qb::pg::discard_query, qb::pg::discard_error).error(fluent);
                        else
                            tr.savepoint(
                                "sp1",
                                [&, where](Tx &sp) {
                                    if (where == 2)
                                        sp.execute(kBad, qb::pg::discard_query, qb::pg::discard_error).error(fluent);
                                    else {
                                        sp.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error).error(fluent);
                                        throw std::runtime_error("the savepoint callback threw");
                                    }
                                },
                                qb::pg::discard_error);
                    },
                    qb::pg::discard_error)
                .await();
        EXPECT_EQ(handed,
                  where == 3 ? std::string{"00000 the savepoint callback threw"} : std::string{"42703 column \"bad_col\" does not exist"});
    }
}

// Every statement has ONE outcome: a statement queued on a block that has failed was dropped with neither callback --
// one its failing statement's error callback queued, one queued after the failing one -- and a coroutine that awaited a
// statement of that block was never resumed (3.3.0 the same). Not sent, each is told now, a client error naming the
// block's failure; the coroutine resumes with it. Twin: the block does not fail -- everything is sent and succeeds.
// The coroutine, told, tries again on the block while its ROLLBACK is in flight (the block's End keeps
// it alive until then): told again, never left waiting. The same with no block: a statement queued from a top-level
// statement's callback after one that failed was dropped untold; it is told now.
TEST(PgsqlStartupError, AStatementQueuedOnAFailedBlockGetsItsOneOutcome) {
    using Tx = qb::pg::detail::Transaction;
    for (const bool fail : {true, false}) {
        SCOPED_TRACE(fail ? "the block fails" : "the block does not fail (the twin)");
        TxSession   s([](std::string const &text, int index) {
            Wish w;
            // the block's first statement: held until the coroutine has queued its own; the block's ROLLBACK: held
            // until the coroutine, told "not sent", has tried again on the block
            w.hold = index == 1 || text == "ROLLBACK";
            return w;
        });
        Tx         *block = nullptr;
        std::string e3, e7, ok3;
        auto        awaited = std::make_shared<AwaitedOnTheBlock>();
        s.db.begin(
            [&](Tx &tr) {
                block = &tr;
                tr.execute(fail ? std::string{kBad} : insert(1), qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
                    block->execute(insert(7), qb::pg::discard_query, [&e7](qb::pg::error::db_error const &e) { e7 = e.what(); });
                });
                tr.execute(insert(3), [&ok3](Tx &) { ok3 = "ok"; }, [&e3](qb::pg::error::db_error const &e) { e3 = e.what(); });
                qb::io::async::coro_scheduler().spawn(await_a_statement_of(tr, awaited));
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return awaited->pushed && s.backend.queries() >= 2; }, 5s));
        s.backend.release();
        if (fail) {
            EXPECT_TRUE(qb::pg::test::pump_until([&] { return awaited->tried_again; }, 3s))
                << "the coroutine was never resumed, or tried nothing again";
            s.backend.release(); // the ROLLBACK
        }
        (void) s.db.await();
        EXPECT_TRUE(qb::pg::test::pump_until([&] { return awaited->resumed; }, 3s))
            << "the coroutine awaiting a statement of the block was never resumed";
        const std::string read = s.backend.read();
        if (fail) {
            EXPECT_NE(e3.find("not sent: the block it was queued in had failed"), std::string::npos)
                << "the statement queued after: '" << e3 << "'";
            EXPECT_NE(e3.find("bad_col"), std::string::npos) << "the block's cause: '" << e3 << "'";
            EXPECT_NE(e7.find("not sent"), std::string::npos) << "the statement its error callback queued: '" << e7 << "'";
            EXPECT_FALSE(awaited->ok);
            EXPECT_NE(awaited->what.find("not sent"), std::string::npos) << awaited->what;
            EXPECT_TRUE(qb::pg::test::pump_until([&] { return awaited->resumed_again; }, 3s))
                << "its retry on the failed block was never resumed";
            EXPECT_NE(awaited->again.find("not sent: the block it was queued in has ended, rolled back"), std::string::npos)
                << "told when its closing node went, the block ended: " << awaited->again;
            EXPECT_EQ(read, "BEGIN | INSERT INTO T (BAD_COL) VALUES (99) | ROLLBACK") << "nothing queued on the failed block was sent";
        } else {
            EXPECT_EQ(ok3, "ok");
            EXPECT_TRUE(awaited->ok) << awaited->what;
            EXPECT_EQ(read, "BEGIN | INSERT INTO T VALUES (1) | INSERT INTO T VALUES (3) | INSERT INTO T VALUES (5) | COMMIT");
        }
    }
    {
        SCOPED_TRACE("no block: a top-level statement's callback queued a failing statement and another");
        TxSession   s;
        std::string e5;
        s.db.execute(
            insert(1),
            [&e5](Tx &q) {
                q.execute(kBad, qb::pg::discard_query, qb::pg::discard_error);
                q.execute(insert(5), qb::pg::discard_query, [&e5](qb::pg::error::db_error const &e) { e5 = e.what(); });
            },
            qb::pg::discard_error);
        auto st = s.db.await();
        EXPECT_FALSE(st);
        EXPECT_EQ(e5, "not sent: the statement it was queued under had failed -- column \"bad_col\" does not exist");
        EXPECT_EQ(s.backend.read(), "INSERT INTO T VALUES (1) | INSERT INTO T (BAD_COL) VALUES (99)")
            << "a statement of the failed node was sent";
    }
}

// No failure without its cause. (1) An await() opened between a statement's ERROR and its
// ReadyForQuery -- two reads, main pumping by itself between them -- reported FAILED `unknown error`: its entry reset the
// connection's word and the pop failed the node again with no cause. (2) `db.await()` after a failed block's own await()
// reported `unknown error` (the ROLLBACK's node popped false with no cause). Both report the statement's cause now.
TEST(PgsqlStartupError, NoFailureIsReportedWithoutItsCause) {
    using Tx = qb::pg::detail::Transaction;
    for (const int who : {0, 1, 2}) {
        SCOPED_TRACE(who == 0   ? "(1) the connection, a block's statement"
                     : who == 1 ? "(1) the block"
                                : "(1) the connection, a top-level statement");
        TxSession s([](std::string const &text, int) {
            Wish w;
            w.split = text.find("BAD") != std::string::npos;
            return w;
        });
        Tx       *block  = nullptr;
        bool      failed = false;
        auto      on_err = [&failed](qb::pg::error::db_error const &) {
            failed = true;
        };
        if (who == 2)
            s.db.execute(kBad, qb::pg::discard_query, on_err);
        else
            s.db.begin(
                [&](Tx &tr) {
                    block = &tr;
                    tr.execute(kBad, qb::pg::discard_query, on_err);
                },
                qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&failed] { return failed; }, 5s)) << "the ERROR never arrived";
        s.backend.release();
        auto st = who == 1 ? block->await() : s.db.await();
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().code}, "42703") << shown(st);
    }
    {
        SCOPED_TRACE("(2) db.await() after the failed block's own await()");
        TxSession s([](std::string const &, int index) {
            Wish w;
            w.hold = index == 1;
            return w;
        });
        Tx       *block = nullptr;
        s.db.begin(
            [&](Tx &tr) {
                block = &tr;
                tr.execute(kBad, qb::pg::discard_query, qb::pg::discard_error);
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return block != nullptr && s.backend.queries() >= 2; }, 5s));
        s.backend.release();
        auto first  = block->await();
        auto second = s.db.await();
        EXPECT_EQ(std::string{first.error().code}, "42703") << shown(first);
        EXPECT_FALSE(second);
        EXPECT_EQ(std::string{second.error().code}, "42703") << "the ROLLBACK reported without its cause: " << shown(second);
    }
}

// A failed block's ROLLBACK, heard by an await() on the connection after the block's (or a savepoint's) own await(),
// reports the block's cause -- 17 awaited runs of a matrix that end in ROLLBACK, each `FAILED unknown error` on
// the connection, at three entry points. The block's own await() reports the same cause. `begin_cb_throws` sends nothing it queued:
// the hold catches its ROLLBACK, while its End keeps the block alive.
TEST(PgsqlStartupError, AFailedBlocksRollbackReportsTheBlocksCauseOnTheConnection) {
    using Tx = qb::pg::detail::Transaction;
    enum class Through { block, savepoint };
    struct Run {
        char const                      *name;
        Through                          through;
        char const                      *cause; ///< a fragment of the cause the connection's await() reports
        std::function<void(Tx &, Tx *&)> body;  ///< the begin callback's body; sets the savepoint awaited, if any
    };
    auto ok                   = qb::pg::discard_query;
    auto none                 = qb::pg::discard_error;
    auto sp_rollback_to_fails = [ok, none](Tx &tr, Tx *&sp_out) {
        tr.execute(insert(1), ok, none);
        tr.savepoint(
            "sp1",
            [&sp_out, ok, none](Tx &sp) {
                sp_out = &sp;
                sp.execute(insert(2), ok, none);
                sp.execute("RELEASE SAVEPOINT \"sp1\"", ok, none);
                sp.execute(kBad, ok, none);
            },
            none);
        tr.execute(insert(3), ok, none).then([](Tx &) {});
    };
    auto sp_release_fails = [ok, none](Tx &tr, Tx *&sp_out) {
        tr.execute(insert(1), ok, none);
        tr.savepoint(
            "sp1",
            [&sp_out, ok, none](Tx &sp) {
                sp_out = &sp;
                sp.execute(insert(2), ok, none);
                sp.execute("RELEASE SAVEPOINT \"sp1\"", ok, none);
            },
            none);
        tr.execute(insert(3), ok, none);
    };
    auto sp_recovered_then_block_stmt_fails = [ok, none](Tx &tr, Tx *&sp_out) {
        tr.execute(insert(1), ok, none);
        tr.savepoint(
            "sp1",
            [&sp_out, ok, none](Tx &sp) {
                sp_out = &sp;
                sp.execute(kBad, ok, none);
            },
            none);
        tr.execute(insert(3), ok, none);
        tr.execute("INSERT INTO t (bad_col2) VALUES (98)", ok, none);
        tr.execute(insert(6), ok, none).then([](Tx &) {}).error([](qb::pg::error::db_error const &) {});
    };
    const std::vector<Run> runs = {
        {"stmt_fails", Through::block, "\"bad_col\"",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(insert(1), ok, none);
             tr.execute(kBad, ok, none);
             tr.execute(insert(3), ok, none).then([](Tx &) {}).error([](qb::pg::error::db_error const &) {});
         }},
        {"nested_stmt_fails", Through::block, "\"bad_col\"",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(insert(1), [ok, none](Tx &q) { q.execute(kBad, ok, none); }, none);
             tr.execute(insert(3), ok, none);
         }},
        {"success_cb_throws", Through::block, "the success callback threw",
         [none](Tx &tr, Tx *&) { tr.execute(insert(1), [](Tx &) { throw std::runtime_error("the success callback threw"); }, none); }},
        {"begin_cb_throws", Through::block, "the begin callback threw",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(insert(1), ok, none);
             throw std::runtime_error("the begin callback threw");
         }},
        {"then_throws", Through::block, "the then threw",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(insert(1), ok, none).then([](Tx &) { throw std::runtime_error("the then threw"); });
             tr.execute(insert(3), ok, none);
         }},
        {"nested_then_throws", Through::block, "the nested then threw",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(
                 insert(1),
                 [ok, none](Tx &q) { q.execute(insert(2), ok, none).then([](Tx &) { throw std::runtime_error("the nested then threw"); }); },
                 none);
             tr.execute(insert(3), ok, none);
         }},
        {"fluent_error_throws", Through::block, "\"bad_col\"",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(insert(1), ok, none);
             tr.execute(kBad, ok, none).error([](qb::pg::error::db_error const &) { throw std::runtime_error("the fluent error threw"); });
             tr.execute(insert(3), ok, none);
         }},
        {"unknown_prepared_refused", Through::block, "couldn't be processed",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(insert(1), ok, none);
             tr.execute("startup_error_no_such_statement", qb::pg::detail::QueryParams{}, ok, none);
             tr.execute(insert(3), ok, none);
         }},
        {"stmt_fails_its_error_cb_queues_on_the_block", Through::block, "\"bad_col\"",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(insert(1), ok, none);
             tr.execute(kBad, ok, [&tr, ok, none](qb::pg::error::db_error const &) { tr.execute(insert(7), ok, none); });
             tr.execute(insert(3), ok, none);
         }},
        {"stmt_fails_its_error_cb_sets_the_blocks_result_true", Through::block, "\"bad_col\"",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(insert(1), ok, none);
             tr.execute(kBad, ok, [&tr](qb::pg::error::db_error const &) { tr.result(true); });
             tr.execute(insert(3), ok, none).then([](Tx &q) { q.result(true); });
         }},
        {"sp_create_fails", Through::block, "a bad savepoint",
         [ok, none](Tx &tr, Tx *&) {
             tr.execute(insert(1), ok, none);
             tr.savepoint("bad", [ok, none](Tx &sp) { sp.execute(insert(2), ok, none); }, none);
             tr.execute(insert(3), ok, none);
         }},
        {"sp_rollback_to_fails", Through::block, "savepoint does not exist", sp_rollback_to_fails},
        {"sp_rollback_to_fails", Through::savepoint, "savepoint does not exist", sp_rollback_to_fails},
        {"sp_release_fails", Through::block, "savepoint does not exist", sp_release_fails},
        {"sp_release_fails", Through::savepoint, "savepoint does not exist", sp_release_fails},
        {"sp_recovered_then_block_stmt_fails", Through::block, "\"bad_col2\"", sp_recovered_then_block_stmt_fails},
        {"sp_recovered_then_block_stmt_fails", Through::savepoint, "\"bad_col2\"", sp_recovered_then_block_stmt_fails},
    };
    // When the connection's await() opens: at once (the ROLLBACK still queued), once the backend has read the end word
    // (as a matrix run did), or once the ROLLBACK was answered and the block's error callback told -- nothing
    // queued at entry: a throw leaves the connection no word, and the cause found is reported.
    enum class Entry { at_once, end_word_read, drained };
    for (auto const &run : runs)
        for (const Entry entry : {Entry::at_once, Entry::end_word_read, Entry::drained}) {
            SCOPED_TRACE(std::string{
                             entry == Entry::at_once         ? "at once: "
                             : entry == Entry::end_word_read ? "the end word read: "
                                                             : "drained: "
                         }
                         + std::string{run.name} + (run.through == Through::block ? ", the block awaited" : ", the savepoint awaited"));
            const int hold = run.through == Through::savepoint ? 3 : 1;
            TxSession s([hold](std::string const &, int index) {
                Wish w;
                w.hold = index == hold;
                return w;
            });
            Tx       *block = nullptr, *sp = nullptr;
            bool      rolled_back = false;
            s.db.begin(
                [&](Tx &tr) {
                    block = &tr;
                    run.body(tr, sp);
                },
                [&rolled_back](qb::pg::error::db_error const &e) {
                    if (std::string_view{e.what()} == "rollback processed due to a query failure")
                        rolled_back = true;
                });
            Tx *const *awaited = run.through == Through::block ? &block : &sp;
            ASSERT_TRUE(qb::pg::test::pump_until([&] { return *awaited != nullptr && s.backend.queries() >= hold + 1; }, 5s))
                << s.backend.read();
            s.backend.release();
            auto              st  = (*awaited)->await();
            const std::string own = st.error().what();
            if (entry == Entry::end_word_read) {
                ASSERT_TRUE(qb::pg::test::pump_until(
                    [&] {
                        auto const read = s.backend.read();
                        return read.size() >= 8 && read.substr(read.size() - 8) == "ROLLBACK";
                    },
                    5s));
            } else if (entry == Entry::drained) {
                ASSERT_TRUE(qb::pg::test::pump_until([&rolled_back] { return rolled_back; }, 5s)) << "the block's ROLLBACK was never answered";
            }
            auto root = s.db.await();
            EXPECT_FALSE(root);
            EXPECT_NE(std::string{root.error().what()}.find(run.cause), std::string::npos) << "the ROLLBACK without its cause: " << shown(root);
            if (run.through == Through::block) {
                EXPECT_EQ(own, std::string{root.error().what()}) << "the block's own await() and the connection's";
            }
            const std::string read = s.backend.read();
            EXPECT_EQ(read.substr(read.size() >= 8 ? read.size() - 8 : 0), "ROLLBACK") << read;
        }
}

// A savepoint's error callback that throws -- told of a RECOVERED savepoint -- is contained as a block's other callbacks
// are: the enclosing block is aborted (ROLLBACK), its cause the throw, and the link goes on. It ended the link (the reads
// stopped at RELEASE; 3.3.0 the same).
TEST(PgsqlStartupError, ASavepointsErrorCallbackThatThrowsAbortsTheBlockNotTheLink) {
    using Tx = qb::pg::detail::Transaction;
    TxSession   s;
    std::string block_heard;
    auto        st = s.db.begin(
                             [&](Tx &tr) {
                          tr.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error);
                          tr.savepoint(
                              "sp1", [](Tx &sp) { sp.execute(kBad, qb::pg::discard_query, qb::pg::discard_error); },
                              [](qb::pg::error::db_error const &) { throw std::runtime_error("the savepoint's error callback threw"); });
                          tr.execute(insert(3), qb::pg::discard_query, qb::pg::discard_error);
                             },
                             [&block_heard](qb::pg::error::db_error const &e) { block_heard = e.what(); })
                         .await();
    EXPECT_FALSE(st);
    EXPECT_EQ(std::string{st.error().what()}, "the savepoint's error callback threw") << shown(st);
    EXPECT_EQ(s.db.state(), qb::io::connection_state::ready) << "the throw ended the link";
    const std::string read = s.backend.read();
    EXPECT_EQ(read.substr(read.size() >= 8 ? read.size() - 8 : 0), "ROLLBACK") << read;
    EXPECT_EQ(read.find("INSERT INTO T VALUES (3)"), std::string::npos) << "the aborted block went on: " << read;
    auto after = s.db.execute(insert(9), qb::pg::discard_query, qb::pg::discard_error).await();
    EXPECT_TRUE(after) << "the connection is not usable after: " << shown(after);
}

// A begin callback that throws after queuing a statement: nothing is on the wire before its throw (measured: the bytes
// queued for the server do not grow inside the callback) -- the queue went on after it and SENT that statement into a
// block that had already failed, then rolled it back (3.3.0 the same). The statement is not sent now: it is told, with
// the throw.
TEST(PgsqlStartupError, ABeginCallbackThatThrowsSendsNothingItQueued) {
    using Tx = qb::pg::detail::Transaction;
    TxSession     s;
    std::uint64_t before = 0, after = 0;
    std::string   told;
    auto          st = s.db.begin(
                               [&](Tx &tr) {
                          before = s.db.stats().bytes_sent;
                          tr.execute(insert(1), qb::pg::discard_query, [&told](qb::pg::error::db_error const &e) { told = e.what(); });
                          after = s.db.stats().bytes_sent;
                          throw std::runtime_error("abort");
                               },
                               qb::pg::discard_error)
                           .await();
    EXPECT_FALSE(st);
    EXPECT_EQ(std::string{st.error().what()}, "abort") << shown(st);
    EXPECT_EQ(after, before) << "the statement was on the wire before the throw";
    EXPECT_EQ(s.backend.read(), "BEGIN | ROLLBACK") << "a statement of the failed block was sent";
    EXPECT_EQ(told, "not sent: the block it was queued in had failed -- abort");
}

// A COMMIT that PostgreSQL answers with ROLLBACK -- the transaction had failed -- is a FAILURE (25P02), never a success
// (pgx's ErrTxCommitRollback, pgjdbc's raiseExceptionOnSilentRollback). `co_await db.commit()` after a failed statement
// answered ok (3.3.0 the same), and `with_transaction` whose body did not look at a failed Reply answered ok while
// nothing was kept; the callback block's own COMMIT, and `execute("COMMIT")`, alike. with_transaction sends ROLLBACK, not
// COMMIT, when the block reads failed at the body's end.
TEST(PgsqlStartupError, ACommitAnsweredRollbackIsAFailure) {
    using Tx = qb::pg::detail::Transaction;
    {
        SCOPED_TRACE("co_await db.commit() after a failed statement");
        TxSession   s;
        bool        bad_ok = true, commit_ok = true;
        std::string commit_code;
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            (void) co_await s.db.begin();
            (void) co_await s.db.execute(insert(1));
            auto bad    = co_await s.db.execute(kBad);
            bad_ok      = bad.ok();
            auto c      = co_await s.db.commit();
            commit_ok   = c.ok();
            commit_code = c.ok() ? std::string{} : std::string{c.error().code};
            co_return;
        }());
        EXPECT_FALSE(bad_ok) << "premise";
        EXPECT_FALSE(commit_ok) << "commit() answered ok for a COMMIT answered ROLLBACK";
        EXPECT_EQ(commit_code, "25P02");
    }
    {
        SCOPED_TRACE("with_transaction whose body swallows a failed Reply");
        TxSession   s;
        bool        ok = true;
        std::string code;
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            auto r = co_await qb::pg::with_transaction(s.db, [](Tx &tr) -> qb::io::async::task<void> {
                (void) co_await tr.execute(insert(1));
                (void) co_await tr.execute(kBad); // the body looks at neither
                (void) co_await tr.execute(insert(3));
                co_return;
            });
            ok     = r.ok();
            code   = r.ok() ? std::string{} : std::string{r.error().code};
            co_return;
        }());
        EXPECT_FALSE(ok) << "with_transaction answered ok for a transaction that was rolled back";
        EXPECT_EQ(code, "25P02");
        const std::string read = s.backend.read();
        EXPECT_EQ(read.find("COMMIT"), std::string::npos) << "a COMMIT was sent for a failed block: " << read;
        EXPECT_EQ(read.substr(read.size() >= 8 ? read.size() - 8 : 0), "ROLLBACK") << read;
    }
    {
        SCOPED_TRACE("the callback block's own COMMIT answered ROLLBACK");
        TxSession   s([](std::string const &text, int) {
            Wish w;
            w.commit_says_rollback = text == "COMMIT";
            return w;
        });
        std::string heard;
        auto        st = s.db.begin([](Tx &tr) { tr.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error); },
                                    [&heard](qb::pg::error::db_error const &e) { heard = e.code; })
                             .await();
        EXPECT_FALSE(st) << shown(st);
        EXPECT_EQ(std::string{st.error().code}, "25P02") << shown(st);
        EXPECT_EQ(heard, "25P02") << "the block's error callback";
    }
    {
        SCOPED_TRACE("execute(\"COMMIT\") answered ROLLBACK");
        TxSession   s([](std::string const &text, int) {
            Wish w;
            w.commit_says_rollback = text == "COMMIT";
            return w;
        });
        std::string heard;
        (void) s.db.execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error).await();
        auto st = s.db.execute("commit", qb::pg::discard_query, [&heard](qb::pg::error::db_error const &e) { heard = e.code; }).await();
        EXPECT_FALSE(st);
        EXPECT_EQ(heard, "25P02");
    }
    {
        SCOPED_TRACE("the twin: a COMMIT answered COMMIT");
        TxSession s;
        bool      commit_ok = false;
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            (void) co_await s.db.begin();
            (void) co_await s.db.execute(insert(1));
            auto c    = co_await s.db.commit();
            commit_ok = c.ok();
            co_return;
        }());
        EXPECT_TRUE(commit_ok);
    }
}

// The cause an await() finds when nothing was queued at its entry and error() holds none (a throw leaves the connection
// no word) is the first that reached the connection since its result was last made true -- reported by that await()
// ONCE, never told to a later failure, never over a cause error() holds, forgotten when a session begins or the result
// is made true. error() reads as before in every scope.
TEST(PgsqlStartupError, AFoundCauseIsReportedOnceAndNeverForALaterFailure) {
    using Tx = qb::pg::detail::Transaction;
    {
        SCOPED_TRACE("reported by the await() that finds it, once");
        TxSession s;
        a_throw_failed_block_drained(s, "throw A");
        auto first = s.db.await();
        EXPECT_FALSE(first);
        EXPECT_EQ(std::string{first.error().what()}, "throw A") << shown(first);
        auto second = s.db.await();
        EXPECT_TRUE(second) << "reported again: " << shown(second);
        EXPECT_EQ(std::string{s.db.error().what()}, "unknown error") << "error() as before";
    }
    {
        SCOPED_TRACE("a failure inside an await()'s window is not told to a later one");
        TxSession s;
        auto      in_window = s.db.begin([](Tx &) { throw std::runtime_error("throw A"); }, qb::pg::discard_error).await();
        EXPECT_EQ(std::string{in_window.error().what()}, "throw A") << shown(in_window);
        a_throw_failed_block_drained(s, "throw B");
        auto later = s.db.await();
        EXPECT_EQ(std::string{later.error().what()}, "throw B") << "the later failure was told the old cause: " << shown(later);
    }
    {
        SCOPED_TRACE("a cause error() holds is reported, not the one found before it");
        TxSession s;
        a_throw_failed_block_drained(s, "throw A");
        bool failed = false;
        s.db.execute(kBad, qb::pg::discard_query, [&failed](qb::pg::error::db_error const &) { failed = true; });
        ASSERT_TRUE(qb::pg::test::pump_until([&failed] { return failed; }, 5s));
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.db.state() == qb::io::connection_state::ready && s.backend.queries() >= 3; }, 5s));
        auto st = s.db.await();
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().code}, "42703") << "error()'s cause: " << shown(st);
    }
    {
        SCOPED_TRACE("a new session forgets it");
        TxSession   s;
        TxResponder other;
        a_throw_failed_block_drained(s, "throw A");
        s.db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.ended(); }, 5s));
        ASSERT_TRUE(qb::io::async::run_sync(s.db.connect(other.dsn())));
        bool rolled_back = false;
        s.db.begin([](Tx &) { throw std::runtime_error("throw B"); },
                   [&rolled_back](qb::pg::error::db_error const &e) {
                       if (std::string_view{e.what()} == "rollback processed due to a query failure")
                           rolled_back = true;
                   });
        ASSERT_TRUE(qb::pg::test::pump_until([&rolled_back] { return rolled_back; }, 5s));
        auto st = s.db.await();
        EXPECT_EQ(std::string{st.error().what()}, "throw B") << "the earlier session's cause: " << shown(st);
        s.db.disconnect();
        (void) qb::pg::test::pump_until([&other] { return other.ended(); }, 5s);
        other.join();
    }
    {
        SCOPED_TRACE("the result made true forgets it");
        TxSession s;
        a_throw_failed_block_drained(s, "throw A");
        s.db.result(true);
        a_throw_failed_block_drained(s, "throw B");
        auto st = s.db.await();
        EXPECT_EQ(std::string{st.error().what()}, "throw B") << shown(st);
    }
}

// A statement that must run after a failure is queued on the CONNECTION: one queued on the failed statement's node --
// the handle of the callback it was queued from -- or on the failed block is not sent and is told so (3.3.0 dropped it
// untold; nothing changes on the wire), one queued on the connection runs after it (outside
// blocks).
TEST(PgsqlStartupError, AStatementThatMustRunAfterAFailureIsQueuedOnTheConnection) {
    using Tx = qb::pg::detail::Transaction;
    for (const bool in_block : {false, true}) {
        SCOPED_TRACE(in_block ? "the failed statement is a block's" : "the failed statement was queued from a top-level statement's callback");
        TxSession   s;
        std::string on_handle, on_connection;
        auto        after_the_failure = [&](Tx &handle) {
            handle.execute(insert(5), qb::pg::discard_query, [&on_handle](qb::pg::error::db_error const &e) { on_handle = e.what(); });
            s.db.execute(
                insert(6), [&on_connection](Tx &) { on_connection = "ok"; },
                [&on_connection](qb::pg::error::db_error const &e) { on_connection = e.what(); });
        };
        if (in_block)
            s.db.begin(
                [&](Tx &tr) {
                    tr.execute(kBad, qb::pg::discard_query,
                               [&tr, &after_the_failure](qb::pg::error::db_error const &) { after_the_failure(tr); });
                },
                qb::pg::discard_error);
        else
            s.db.execute(
                insert(1),
                [&](Tx &q) {
                    q.execute(kBad, qb::pg::discard_query, [&q, &after_the_failure](qb::pg::error::db_error const &) { after_the_failure(q); });
                },
                qb::pg::discard_error);
        (void) s.db.await();
        (void) s.db.await();
        EXPECT_EQ(on_handle, std::string{
                                 in_block ? "not sent: the block it was queued in had failed -- "
                                          : "not sent: the statement it was queued under had failed -- "
                             } + "column \"bad_col\" does not exist");
        EXPECT_EQ(on_connection, "ok");
        EXPECT_EQ(s.backend.read(), in_block ? "BEGIN | INSERT INTO T (BAD_COL) VALUES (99) | ROLLBACK | INSERT INTO T VALUES (6)"
                                             : "INSERT INTO T VALUES (1) | INSERT INTO T (BAD_COL) VALUES (99) | INSERT INTO T VALUES (6)");
    }
}

// A COMMIT or an END executed as a PREPARED statement, answered ROLLBACK, is the same failure (25P02) as through the
// simple protocol: the statement's SQL is read from the statement cache, where it is while it executes. On cdb1d6e
// (and 979ed77) both answered ok, live too. Twin: a prepared COMMIT of a good block.
TEST(PgsqlStartupError, ACommitAnsweredRollbackIsAFailureThroughAPreparedStatement) {
    for (char const *word : {"COMMIT", "END"}) {
        for (const bool fail : {true, false}) {
            SCOPED_TRACE(std::string{"prepared "} + word + (fail ? ", the block failed" : ", the block good (the twin)"));
            TxSession s;
            ASSERT_TRUE(s.db.prepare("end_it", word, qb::pg::type_oid_sequence{}, qb::pg::discard_prepare, qb::pg::discard_error).await());
            bool        ok = !fail;
            std::string code;
            qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
                (void) co_await s.db.begin();
                (void) co_await s.db.execute(insert(1));
                if (fail)
                    (void) co_await s.db.execute(kBad);
                auto c = co_await s.db.execute("end_it", qb::pg::detail::QueryParams{});
                ok     = c.ok();
                code   = c.ok() ? std::string{} : std::string{c.error().code};
                co_return;
            }());
            EXPECT_EQ(ok, !fail) << code;
            EXPECT_EQ(code, fail ? "25P02" : "");
        }
    }
}

// A query stream's shared block ends with commit(): a COMMIT answered ROLLBACK there is the stream's failure (25P02),
// never its success -- an inherited rule (a pin on cdb1d6e; 979ed77 answered ok). Twin: the
// COMMIT answered COMMIT.
TEST(PgsqlStartupError, AStreamsSharedBlockCommitAnsweredRollbackIsAFailure) {
    for (const bool rolled_back : {true, false}) {
        SCOPED_TRACE(rolled_back ? "the stream's COMMIT answered ROLLBACK" : "answered COMMIT (the twin)");
        TxSession   s([rolled_back](std::string const &text, int) {
            Wish w;
            w.commit_says_rollback = rolled_back && text == "COMMIT";
            return w;
        });
        bool        ok = !rolled_back;
        std::string code;
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            auto r = co_await s.db.query_stream("SELECT 1", 10, [](auto const &) {});
            ok     = r.ok();
            code   = r.ok() ? std::string{} : std::string{r.error().code};
            co_return;
        }());
        const std::string read = s.backend.read();
        EXPECT_EQ(read.substr(read.size() >= 6 ? read.size() - 6 : 0), "COMMIT") << read;
        EXPECT_EQ(ok, !rolled_back) << code << " -- " << read;
        EXPECT_EQ(code, rolled_back ? "25P02" : "");
    }
}

// The session ends while a failed block's ROLLBACK is in flight: a statement queued meanwhile on the kept block is told
// what every other statement of that drain is told -- the connection's word --, one rule for one event; on cdb1d6e it
// was told "not sent: the block it was queued in had failed" when its closing node went.
TEST(PgsqlStartupError, AStatementQueuedOnAKeptBlockIsToldTheDrainsWord) {
    using Tx = qb::pg::detail::Transaction;
    TxSession   s([](std::string const &text, int index) {
        Wish w;
        w.hold  = index == 1 || text == "ROLLBACK"; // the failing statement, then the block's ROLLBACK
        w.close = text == "ROLLBACK";               // released, the backend closes the link under the ROLLBACK
        return w;
    });
    auto        awaited = std::make_shared<AwaitedOnTheBlock>();
    std::string on_connection;
    s.db.begin(
        [&](Tx &tr) {
            tr.execute(kBad, qb::pg::discard_query, qb::pg::discard_error);
            qb::io::async::coro_scheduler().spawn(await_a_statement_of(tr, awaited));
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return awaited->pushed && s.backend.queries() >= 2; }, 5s));
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return awaited->tried_again && s.backend.queries() >= 3; }, 5s))
        << "the coroutine never tried again on the kept block";
    s.db.execute(insert(9), qb::pg::discard_query, [&on_connection](qb::pg::error::db_error const &e) { on_connection = e.what(); });
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return awaited->resumed_again && !on_connection.empty(); }, 5s));
    EXPECT_EQ(awaited->again, on_connection) << "a statement of the kept block and one on the connection, told by the same drain";
    EXPECT_EQ(awaited->again.find("not sent"), std::string::npos) << awaited->again;
}

// Only a query's FIRST CommandComplete can be its COMMIT's. A string whose first statement is COMMIT /
// END and which later rolls back -- a ROLLBACK, a ROLLBACK TO SAVEPOINT, an ABORT -- committed: it was told FAILED
// (25P02 "nothing of it was committed") on 9b6b9e5 (59849f3's rule read every tag). In a failed transaction the
// COMMIT's own answer is the string's: 25P02, and what follows the COMMIT in the string ran after it.
TEST(PgsqlStartupError, ACommittedTransactionIsNeverToldFailedByALaterStatementsRollback) {
    struct Row {
        char const *sql;
        bool        failed_txn;
        char const *code;
    };
    for (auto const &row :
         {Row{"COMMIT; BEGIN; INSERT INTO t VALUES (71); ROLLBACK", false, ""},
          Row{"COMMIT; BEGIN; SAVEPOINT a; INSERT INTO t VALUES (81); ROLLBACK TO a; INSERT INTO t VALUES (82); COMMIT", false, ""},
          Row{"END; ABORT", false, ""}, Row{"COMMIT; SELECT 1", false, ""}, Row{"COMMIT; SELECT 1", true, "25P02"},
          Row{"COMMIT; BEGIN; INSERT INTO t VALUES (71); ROLLBACK", true, "25P02"}}) {
        SCOPED_TRACE(std::string{row.sql} + (row.failed_txn ? ", a failed transaction" : ", a good transaction"));
        TxSession   s;
        std::string code = "<not answered>";
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            (void) co_await s.db.begin();
            (void) co_await s.db.execute(insert(1));
            if (row.failed_txn)
                (void) co_await s.db.execute(kBad);
            auto r = co_await s.db.execute(row.sql);
            code   = r.ok() ? std::string{} : std::string{r.error().code};
            co_return;
        }());
        EXPECT_EQ(code, row.code) << s.backend.read();
    }
}

// A block or a savepoint failed by a `.then()` that threw -- inside the pop of one of its children -- takes
// a failed node's own step at once: the connection's await() reports THE THROW (9b6b9e5: the refusal of the next
// statement, where 3.3.0 and an earlier fix read the throw), the refused statement is told "the block it was queued in", and the
// block is KEPT until its ROLLBACK is answered (9b6b9e5: freed, a use-after-free awaited from main). The same under a
// top-level statement's handle, and through a savepoint (its ROLLBACK TO).
TEST(PgsqlStartupError, AThenThatThrowsFailsItsNodeAtOnce) {
    using Tx = qb::pg::detail::Transaction;
    for (const bool queued_after : {true, false}) {
        SCOPED_TRACE(queued_after ? "a block's .then() throws, a statement queued after it" : "nothing queued after (the twin)");
        TxSession   s;
        std::string e3;
        s.db.begin(
            [&](Tx &tr) {
                tr.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error).then([](Tx &) {
                    throw std::runtime_error("the then threw");
                });
                if (queued_after)
                    tr.execute(insert(3), qb::pg::discard_query, [&e3](qb::pg::error::db_error const &e) { e3 = e.what(); });
            },
            qb::pg::discard_error);
        auto st = s.db.await();
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().what()}, "the then threw") << "the connection's status names a consequence: " << shown(st);
        if (queued_after) {
            EXPECT_EQ(e3, "not sent: the block it was queued in had failed -- the then threw");
        }
        EXPECT_EQ(s.backend.read(), "BEGIN | INSERT INTO T VALUES (1) | ROLLBACK");
    }
    {
        SCOPED_TRACE("under a top-level statement's handle");
        TxSession   s;
        std::string e3;
        s.db.execute(
            insert(1),
            [&](Tx &q) {
                q.execute(insert(2), qb::pg::discard_query, qb::pg::discard_error).then([](Tx &) {
                    throw std::runtime_error("the then threw");
                });
                q.execute(insert(3), qb::pg::discard_query, [&e3](qb::pg::error::db_error const &e) { e3 = e.what(); });
            },
            qb::pg::discard_error);
        auto st = s.db.await();
        EXPECT_EQ(std::string{st.error().what()}, "the then threw") << shown(st);
        EXPECT_EQ(e3, "not sent: the statement it was queued under had failed -- the then threw");
        EXPECT_EQ(s.backend.read(), "INSERT INTO T VALUES (1) | INSERT INTO T VALUES (2)");
    }
    {
        SCOPED_TRACE("a savepoint's .then() throws, a statement queued after it in the savepoint");
        TxSession   s;
        std::string e4, sp_heard;
        auto        st = s.db.begin(
                                 [&](Tx &tr) {
                              tr.savepoint(
                                  "sp1",
                                  [&](Tx &sp) {
                                      sp.execute(insert(2), qb::pg::discard_query, qb::pg::discard_error).then([](Tx &) {
                                          throw std::runtime_error("the sp then threw");
                                      });
                                      sp.execute(insert(4), qb::pg::discard_query, [&e4](qb::pg::error::db_error const &e) { e4 = e.what(); });
                                  },
                                  [&sp_heard](qb::pg::error::db_error const &e) { sp_heard = e.what(); });
                              tr.execute(insert(3), qb::pg::discard_query, qb::pg::discard_error);
                                 },
                                 qb::pg::discard_error)
                             .await();
        EXPECT_EQ(e4, "not sent: the block it was queued in had failed -- the sp then threw");
        const std::string read = s.backend.read();
        EXPECT_EQ(read.find("INSERT INTO T VALUES (4)"), std::string::npos) << read;
        EXPECT_NE(read.find("ROLLBACK TO SAVEPOINT"), std::string::npos) << read;
        EXPECT_EQ(read.substr(read.size() >= 6 ? read.size() - 6 : 0), "COMMIT") << "the enclosing block goes on and commits: " << read;
    }
    for (const int how : {0, 1, 2}) { // the begin callback threw (twin), a .then() threw, a fluent .error() threw (twin)
        SCOPED_TRACE(how == 0   ? "kept: a begin callback that threw (the twin)"
                     : how == 1 ? "kept: a block failed by a .then() that threw"
                                : "kept: a fluent .error() that threw (the twin)");
        TxSession s([](std::string const &text, int) {
            Wish w;
            w.hold = text == "ROLLBACK";
            return w;
        });
        Tx       *block = nullptr;
        s.db.begin(
            [&block, how](Tx &tr) {
                block = &tr;
                if (how == 0) {
                    tr.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error);
                    throw std::runtime_error("the begin callback threw");
                }
                if (how == 1)
                    tr.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error).then([](Tx &) {
                        throw std::runtime_error("the then threw");
                    });
                if (how == 2)
                    tr.execute(kBad, qb::pg::discard_query, qb::pg::discard_error).error([](qb::pg::error::db_error const &) {
                        throw std::runtime_error("the fluent error threw");
                    });
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until(
            [&s] {
                auto const read = s.backend.read();
                return read.size() >= 8 && read.substr(read.size() - 8) == "ROLLBACK";
            },
            5s));
        auto st = block->await(); // the ROLLBACK in flight, held: the block is kept, valid
        EXPECT_FALSE(st);
        EXPECT_EQ(std::string{st.error().what()}, how == 0   ? "the begin callback threw"
                                                  : how == 1 ? "the then threw"
                                                             : "column \"bad_col\" does not exist")
            << shown(st);
        s.backend.release();
        (void) s.db.await();
    }
    {
        SCOPED_TRACE("kept: a savepoint failed by a .then() that threw, its ROLLBACK TO held");
        TxSession s([](std::string const &text, int) {
            Wish w;
            w.hold = text.rfind("ROLLBACK TO", 0) == 0;
            return w;
        });
        Tx       *sp_node = nullptr;
        s.db.begin(
            [&sp_node](Tx &tr) {
                tr.savepoint(
                    "sp1",
                    [&sp_node](Tx &sp) {
                        sp_node = &sp;
                        sp.execute(insert(2), qb::pg::discard_query, qb::pg::discard_error).then([](Tx &) {
                            throw std::runtime_error("the sp then threw");
                        });
                    },
                    qb::pg::discard_error);
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("ROLLBACK TO") != std::string::npos; }, 5s));
        auto st = sp_node->await();
        EXPECT_EQ(std::string{st.error().what()}, "the sp then threw") << shown(st);
        s.backend.release();
        (void) s.db.await();
    }
}

// A database destroyed while a block is kept runs NONE of its callbacks -- what was queued on the kept
// block included (9b6b9e5: its error callback ran inside ~Database, and a coroutine parked on it was resumed); an
// await() of the kept block under which a timer destroys the connection returns at once.
TEST(PgsqlStartupError, ADatabaseDestroyedWhileABlockIsKeptRunsNoneOfItsCallbacks) {
    using Tx           = qb::pg::detail::Transaction;
    auto hold_rollback = [](std::string const &text, int) {
        Wish w;
        w.hold = text == "ROLLBACK";
        return w;
    };
    {
        SCOPED_TRACE("callbacks");
        TxResponder backend(hold_rollback);
        ASSERT_TRUE(backend.listening());
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
        Tx  *block      = nullptr;
        bool destroying = false;
        int  on_kept = 0, on_connection = 0;
        db->begin(
            [&block](Tx &tr) {
                block = &tr;
                tr.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error);
                throw std::runtime_error("the begin callback threw");
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("ROLLBACK") != std::string::npos; }, 5s));
        block->execute(insert(7), qb::pg::discard_query, [&](qb::pg::error::db_error const &) { on_kept += destroying ? 1 : 0; });
        db->execute(insert(8), qb::pg::discard_query, [&](qb::pg::error::db_error const &) { on_connection += destroying ? 1 : 0; });
        destroying = true;
        db.reset();
        destroying = false;
        EXPECT_EQ(on_connection, 0) << "the twin";
        EXPECT_EQ(on_kept, 0) << "a callback of the destroyed connection ran in its destructor";
        backend.release();
        backend.join();
    }
    {
        SCOPED_TRACE("coroutines");
        TxResponder backend(hold_rollback);
        ASSERT_TRUE(backend.listening());
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
        Tx *block = nullptr;
        db->begin(
            [&block](Tx &tr) {
                block = &tr;
                throw std::runtime_error("the begin callback threw");
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("ROLLBACK") != std::string::npos; }, 5s));
        auto on_block = std::make_shared<AwaitedOnTheBlock>(), on_connection = std::make_shared<AwaitedOnTheBlock>();
        qb::io::async::coro_scheduler().spawn(await_a_statement_of(*block, on_block));
        qb::io::async::coro_scheduler().spawn(await_a_statement_of(*db, on_connection));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return on_block->pushed && on_connection->pushed; }, 5s));
        db.reset();
        qb::pg::test::pump_for(50ms);
        EXPECT_FALSE(on_connection->resumed) << "the twin";
        EXPECT_FALSE(on_block->resumed) << "a coroutine of the destroyed connection was resumed by its destructor: " << on_block->what;
        backend.release();
        backend.join();
    }
    {
        SCOPED_TRACE("a timer destroys the connection under an await() of the kept block");
        TxResponder backend(hold_rollback);
        ASSERT_TRUE(backend.listening());
        auto owner = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(owner->connect(backend.dsn())));
        Tx  *block   = nullptr;
        bool e7_told = false;
        owner->begin(
            [&block](Tx &tr) {
                block = &tr;
                throw std::runtime_error("the begin callback threw");
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("ROLLBACK") != std::string::npos; }, 5s));
        block->execute(insert(7), qb::pg::discard_query, [&e7_told](qb::pg::error::db_error const &) { e7_told = true; });
        qb::io::async::callback([&owner] { owner.reset(); }, 30ms);
        auto st = block->await();
        EXPECT_EQ(owner, nullptr);
        EXPECT_EQ(std::string{st.error().what()}, "the connection was destroyed while this await() waited") << shown(st);
        EXPECT_FALSE(e7_told) << "a callback of the destroyed connection ran";
        backend.release();
        backend.join();
    }
}

// On the fake backend: a COMMIT behind a comment, an empty statement or a form feed, and PREPARE TRANSACTION,
// answered ROLLBACK, are the same failure (25P02); answered COMMIT / PREPARE TRANSACTION, a success. 9b6b9e5 read the
// first word after blanks only (ok for all five), and no PREPARE TRANSACTION.
TEST(PgsqlStartupError, ACommitBehindACommentOrAPrepareTransactionAnsweredRollbackIsAFailure) {
    for (char const *sql : {"/* app */ COMMIT", "-- done\nCOMMIT", "; COMMIT", "\fCOMMIT", "PREPARE TRANSACTION 'gid'"}) {
        for (const bool failed_txn : {true, false}) {
            SCOPED_TRACE(std::string{sql} + (failed_txn ? ", a failed transaction" : ", a good transaction"));
            TxSession   s;
            std::string code = "<not answered>";
            bool        open = true;
            qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
                (void) co_await s.db.begin();
                (void) co_await s.db.execute(insert(1));
                if (failed_txn)
                    (void) co_await s.db.execute(kBad);
                auto r = co_await s.db.execute(sql);
                code   = r.ok() ? std::string{} : std::string{r.error().code};
                open   = s.db.in_transaction();
                co_return;
            }());
            EXPECT_EQ(code, failed_txn ? "25P02" : "");
            EXPECT_FALSE(open) << "the statement ended the block";
        }
    }
}

// A with_transaction body that ENDED the block itself owns its outcome. Its own commit() answered
// ROLLBACK, ignored: with_transaction never answers ok (9b6b9e5: ok, then a COMMIT of its own to an idle session, a 25P01
// warning); a body that commits or rolls back deliberately keeps 3.3.0's result (ok); nothing more is sent after the
// body's own end. Twin: a body that swallows a failure and leaves the block open is rolled back.
TEST(PgsqlStartupError, AWithTransactionWhoseBodyEndedTheBlockOwnsItsOutcome) {
    using Tx = qb::pg::detail::Transaction;
    enum class Body { commits_after_a_failure, rolls_back_after_a_failure, commits_a_good_block, swallows_a_failure };
    for (const Body body :
         {Body::commits_after_a_failure, Body::rolls_back_after_a_failure, Body::commits_a_good_block, Body::swallows_a_failure}) {
        SCOPED_TRACE(body == Body::commits_after_a_failure      ? "the body commits after a failure and ignores the answer"
                     : body == Body::rolls_back_after_a_failure ? "the body rolls back after a failure"
                     : body == Body::commits_a_good_block       ? "the body commits a good block"
                                                                : "the body swallows a failure (the twin)");
        TxSession   s;
        std::string reported = "<not answered>";
        qb::io::async::run_sync([&]() -> qb::io::async::task<void> {
            auto r   = co_await qb::pg::with_transaction(s.db, [body](Tx &tr) -> qb::io::async::task<void> {
                (void) co_await tr.execute(insert(1));
                if (body != Body::commits_a_good_block)
                    (void) co_await tr.execute(kBad);
                if (body == Body::rolls_back_after_a_failure)
                    (void) co_await tr.rollback();
                else if (body != Body::swallows_a_failure)
                    (void) co_await tr.commit();
                co_return;
            });
            reported = r.ok() ? std::string{"ok"} : std::string{r.error().code};
            co_return;
        }());
        EXPECT_EQ(reported, body == Body::commits_after_a_failure || body == Body::swallows_a_failure ? "25P02" : "ok");
        const std::string read = s.backend.read();
        const std::string last = body == Body::commits_after_a_failure || body == Body::commits_a_good_block ? "COMMIT" : "ROLLBACK";
        EXPECT_EQ(read.substr(read.size() >= last.size() ? read.size() - last.size() : 0), last) << read;
        EXPECT_EQ(read.find(last + " | "), std::string::npos) << "a second end sent after the body's own: " << read;
    }
}

// The transaction status is known at the ERROR, not one message late -- with_transaction sends ROLLBACK,
// never COMMIT, whatever the read boundary (9b6b9e5: the ERROR and its ReadyForQuery in two reads, the body resumed on the
// stale `T`, COMMIT then ROLLBACK); and in_transaction() says "over" once a COMMIT answered ROLLBACK has ended it, before
// its ReadyForQuery is read.
TEST(PgsqlStartupError, TheTransactionStatusIsKnownAtTheAnswerNotOneMessageLate) {
    using Tx = qb::pg::detail::Transaction;
    for (const bool split : {true, false}) {
        SCOPED_TRACE(split ? "the body's last statement fails, its ERROR and ReadyForQuery in two reads" : "in one read (the twin)");
        TxSession   s([split](std::string const &text, int) {
            Wish w;
            w.split = split && text.find("BAD") != std::string::npos;
            return w;
        });
        std::string reported = "<not answered>";
        bool        resumed = false, done = false;
        qb::io::async::coro_scheduler().spawn([](TxSession &session, std::string &out, bool &seen, bool &fin) -> qb::io::async::task<void> {
            auto r = co_await qb::pg::with_transaction(session.db, [&seen](Tx &tr) -> qb::io::async::task<void> {
                (void) co_await tr.execute(insert(1));
                (void) co_await tr.execute(kBad); // its last statement: the body does not look at it
                seen = true;
            });
            out    = r.ok() ? std::string{"ok"} : std::string{r.error().code};
            fin    = true;
        }(s, reported, resumed, done));
        if (split) {
            ASSERT_TRUE(qb::pg::test::pump_until([&resumed] { return resumed; }, 5s));
            qb::pg::test::pump_for(20ms);
            s.backend.release();
        }
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, 5s));
        EXPECT_EQ(reported, "25P02");
        EXPECT_EQ(s.backend.read(), "BEGIN | INSERT INTO T VALUES (1) | INSERT INTO T (BAD_COL) VALUES (99) | ROLLBACK");
    }
    {
        SCOPED_TRACE("in_transaction() after a COMMIT answered ROLLBACK, its ReadyForQuery not yet read");
        TxSession s([](std::string const &text, int) {
            Wish w;
            w.split = text == "COMMIT";
            return w;
        });
        bool      open = true, answered = false;
        qb::io::async::coro_scheduler().spawn([](TxSession &session, bool &still_open, bool &fin) -> qb::io::async::task<void> {
            (void) co_await session.db.begin();
            (void) co_await session.db.execute(kBad);
            (void) co_await session.db.commit();
            still_open = session.db.in_transaction();
            fin        = true;
        }(s, open, answered));
        ASSERT_TRUE(qb::pg::test::pump_until([&answered] { return answered; }, 5s));
        EXPECT_FALSE(open) << "in_transaction() said open for a transaction that is over";
        s.backend.release();
        (void) s.db.await();
    }
}

// A statement a failed node refuses is a COMPLETED query -- on_query_complete told, stats() counting it
// (9b6b9e5: neither); the twin, at a drain, already counted the kept block's.
TEST(PgsqlStartupError, AStatementAFailedNodeRefusesIsACompletedQuery) {
    using Tx = qb::pg::detail::Transaction;
    TxSession   s;
    std::string hooked;
    s.db.on_query_complete([&hooked](qb::pg::query_info const &q) {
        hooked +=
            std::string{hooked.empty() ? "" : " | "} + (q.sql.empty() ? std::string{"<end>"} : std::string{q.sql}) + (q.ok ? ":ok" : ":failed");
    });
    const auto before = s.db.stats();
    (void) s.db
        .begin(
            [](Tx &tr) {
                tr.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error);
                tr.execute(kBad, qb::pg::discard_query, qb::pg::discard_error);
                tr.execute(insert(3), qb::pg::discard_query, qb::pg::discard_error);
                tr.execute(insert(4), qb::pg::discard_query, qb::pg::discard_error);
            },
            qb::pg::discard_error)
        .await();
    const auto after = s.db.stats();
    EXPECT_EQ(after.queries - before.queries, 6u) << hooked; // BEGIN, INSERT 1, the bad one, INSERT 3, INSERT 4, ROLLBACK
    EXPECT_EQ(after.errors - before.errors, 3u) << hooked;
    EXPECT_NE(hooked.find("INSERT INTO t VALUES (3):failed"), std::string::npos) << hooked;
    EXPECT_NE(hooked.find("INSERT INTO t VALUES (4):failed"), std::string::npos) << hooked;
}

// A callback that throws sends NOTHING it queued, at every level. A top-level statement's success callback
// queued two statements then threw: 9b6b9e5 SENT the first after the throw (3.3.0 the same) and refused the second with
// `unknown error`; now neither is sent and both are told, the throw as the cause. Twin: in a block.
TEST(PgsqlStartupError, ACallbackThatThrowsSendsNothingItQueuedAtAnyLevel) {
    using Tx = qb::pg::detail::Transaction;
    for (const bool in_block : {false, true}) {
        SCOPED_TRACE(in_block ? "a block's statement (the twin)" : "a top-level statement");
        TxSession   s;
        std::string e2, e3;
        auto        statement = [&](Tx &on) {
            on.execute(
                insert(1),
                [&](Tx &q) {
                    q.execute(insert(2), qb::pg::discard_query, [&e2](qb::pg::error::db_error const &e) { e2 = e.what(); });
                    q.execute(insert(3), qb::pg::discard_query, [&e3](qb::pg::error::db_error const &e) { e3 = e.what(); });
                    throw std::runtime_error("the success callback threw");
                },
                qb::pg::discard_error);
        };
        if (in_block)
            s.db.begin([&statement](Tx &tr) { statement(tr); }, qb::pg::discard_error);
        else
            statement(s.db);
        auto st = s.db.await();
        EXPECT_EQ(std::string{st.error().what()}, "the success callback threw") << shown(st);
        const std::string told =
            std::string{
                in_block ? "not sent: the block it was queued in had failed -- " : "not sent: the statement it was queued under had failed -- "
            }
            + "the success callback threw";
        EXPECT_EQ(e2, told);
        EXPECT_EQ(e3, told);
        EXPECT_EQ(s.backend.read(), in_block ? "BEGIN | INSERT INTO T VALUES (1) | ROLLBACK" : "INSERT INTO T VALUES (1)");
    }
}

// The refusal told while the failed block is kept ("... had failed") and the one told when its closing
// node goes ("... has ended, rolled back") read differently: after the second, the handle is gone. A statement first
// queued on an already-kept block is told the second (measured).
TEST(PgsqlStartupError, ARefusalSaysWhetherItsBlockHasEnded) {
    using Tx = qb::pg::detail::Transaction;
    TxSession   s([](std::string const &text, int) {
        Wish w;
        w.hold = text == "ROLLBACK";
        return w;
    });
    Tx         *block = nullptr;
    std::string first, later;
    s.db.begin(
        [&](Tx &tr) {
            block = &tr;
            tr.execute(insert(1), qb::pg::discard_query, [&first](qb::pg::error::db_error const &e) { first = e.what(); });
            throw std::runtime_error("the begin callback threw");
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("ROLLBACK") != std::string::npos; }, 5s));
    block->execute(insert(7), qb::pg::discard_query, [&later](qb::pg::error::db_error const &e) { later = e.what(); });
    s.backend.release();
    (void) s.db.await();
    EXPECT_EQ(first, "not sent: the block it was queued in had failed -- the begin callback threw");
    EXPECT_EQ(later, "not sent: the block it was queued in has ended, rolled back -- the begin callback threw");
}

// An error callback that queues again on its failed block each time it is told is told again at once, for
// as long as it does -- never sent (3.3.0 dropped the first retry untold); bounded here at 1500 generations, past the 1000
// after which the module logs one warning.
TEST(PgsqlStartupError, AnErrorCallbackThatQueuesAgainOnItsFailedBlockIsToldEachTime) {
    using Tx = qb::pg::detail::Transaction;
    TxSession                 s;
    Tx                       *block = nullptr;
    int                       told  = 0;
    constexpr int             cap   = 1500;
    std::function<void(Tx &)> again = [&](Tx &tr) {
        tr.execute(insert(9), qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
            if (++told < cap)
                again(*block);
        });
    };
    auto st = s.db.begin(
                      [&](Tx &tr) {
                          block = &tr;
                          again(tr);
                          throw std::runtime_error("the begin callback threw");
                      },
                      qb::pg::discard_error)
                  .await();
    EXPECT_EQ(told, cap);
    EXPECT_EQ(std::string{st.error().what()}, "the begin callback threw") << shown(st);
    EXPECT_EQ(s.backend.read(), "BEGIN | ROLLBACK");
}

// The found cause goes where error() is reset for a new attempt (prepare_reconnect(), a new link): never
// read after a disconnect(). G0 reported once; G1 error()'s cause over it; G2 the client's end; G3 after
// prepare_reconnect(), a new attempt owes nothing: ok (9b6b9e5: `boom`; 1ba1d75: FAILED `unknown error`, 3.3.0 the
// same); G4 a later success does not make the result true: still reported, once.
TEST(PgsqlStartupError, AFoundCauseIsNeverReadAfterANewAttempt) {
    using Tx = qb::pg::detail::Transaction;
    for (const int then_what : {0, 1, 2, 3, 4}) {
        SCOPED_TRACE("G" + std::to_string(then_what));
        TxSession s;
        bool      done = false;
        s.db.execute(
            insert(1),
            [&done](Tx &) {
                done = true;
                throw std::runtime_error("boom");
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, 5s));
        qb::pg::test::pump_for(20ms);
        if (then_what == 1) {
            bool failed = false;
            s.db.execute(kBad, qb::pg::discard_query, [&failed](qb::pg::error::db_error const &) { failed = true; });
            ASSERT_TRUE(qb::pg::test::pump_until([&failed] { return failed; }, 5s));
            qb::pg::test::pump_for(20ms);
        }
        if (then_what == 2 || then_what == 3)
            s.db.disconnect();
        if (then_what == 3)
            s.db.prepare_reconnect();
        if (then_what == 4) {
            bool ok = false;
            s.db.execute(insert(2), [&ok](Tx &) { ok = true; }, qb::pg::discard_error);
            ASSERT_TRUE(qb::pg::test::pump_until([&ok] { return ok; }, 5s));
            qb::pg::test::pump_for(20ms);
        }
        auto              first = s.db.await();
        const std::string what  = first.error().what();
        if (then_what == 0 || then_what == 4) {
            EXPECT_EQ(what, "boom");
        } else if (then_what == 1) {
            EXPECT_EQ(std::string{first.error().code}, "42703") << what;
        } else if (then_what == 2) {
            EXPECT_NE(what.find("disconnected"), std::string::npos) << what;
        } else {
            EXPECT_TRUE(first) << "the old session's failure, owed by a new attempt: " << shown(first);
        }
        auto second = s.db.await();
        if (then_what != 2 && then_what != 3) {
            EXPECT_TRUE(second) << "reported again: " << shown(second);
        }
    }
}

// A pin: two failures with distinct SQLSTATEs, a savepoint recovering the first -- the savepoint's
// fluent `.error()` is handed 23505, the block and the connection report 22012, and the statement queued after the block's
// failing one is told the block's.
TEST(PgsqlStartupError, ASavepointRecoversOneFailureTheBlockFailsWithAnother) {
    using Tx = qb::pg::detail::Transaction;
    TxSession   s([](std::string const &text, int index) {
        Wish w;
        w.hold = index == 1;
        if (text.find("VALUES (20)") != std::string::npos)
            w.force_error_code = "23505";
        if (text.find("VALUES (30)") != std::string::npos)
            w.force_error_code = "22012";
        return w;
    });
    Tx         *block = nullptr;
    std::string sp_fluent, e4;
    s.db.begin(
        [&](Tx &tr) {
            block = &tr;
            tr.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error);
            tr.savepoint(
                "sp1",
                [&](Tx &sp) {
                    sp.execute(insert(20), qb::pg::discard_query, qb::pg::discard_error).error([&sp_fluent](qb::pg::error::db_error const &e) {
                        sp_fluent = e.code;
                    });
                },
                qb::pg::discard_error);
            tr.execute(insert(30), qb::pg::discard_query, qb::pg::discard_error);
            tr.execute(insert(4), qb::pg::discard_query, [&e4](qb::pg::error::db_error const &e) { e4 = e.what(); });
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return block != nullptr && s.backend.queries() >= 2; }, 5s));
    s.backend.release();
    auto bst = block->await();
    auto rst = s.db.await();
    EXPECT_EQ(sp_fluent, "23505");
    EXPECT_EQ(std::string{bst.error().code}, "22012") << shown(bst);
    EXPECT_EQ(std::string{rst.error().code}, "22012") << shown(rst);
    EXPECT_EQ(e4, "not sent: the block it was queued in had failed -- forced by the case");
}

// Pins: a kept block awaited from main with a statement queued on it, the session lost under its
// ROLLBACK -- the block reports its throw, the statement is told the connection's word; nested, a savepoint kept, its
// ROLLBACK TO failing, the block kept in turn -- every statement told, none sent.
TEST(PgsqlStartupError, AKeptBlockAtTheSessionsEndAndNested) {
    using Tx = qb::pg::detail::Transaction;
    {
        SCOPED_TRACE("I: the session lost while a kept block is awaited with a statement queued on it");
        TxResponder backend([](std::string const &text, int) {
            Wish w;
            w.hold  = text == "ROLLBACK";
            w.close = text == "ROLLBACK";
            return w;
        });
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        Tx         *block = nullptr;
        std::string e7;
        db.begin(
            [&block](Tx &tr) {
                block = &tr;
                tr.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error);
                throw std::runtime_error("the begin callback threw");
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("ROLLBACK") != std::string::npos; }, 5s));
        block->execute(insert(7), qb::pg::discard_query, [&e7](qb::pg::error::db_error const &e) { e7 = e.what(); });
        qb::io::async::callback([&backend] { backend.release(); }, 20ms); // the backend closes the link under the ROLLBACK
        auto st = block->await();
        EXPECT_EQ(std::string{st.error().what()}, "the begin callback threw") << shown(st);
        EXPECT_EQ(e7, "database disconnected");
        backend.join();
    }
    {
        SCOPED_TRACE("J3: a savepoint kept, its ROLLBACK TO fails, its block kept");
        TxSession   s([](std::string const &text, int) {
            Wish w;
            if (text.rfind("ROLLBACK TO", 0) == 0) {
                w.hold             = true;
                w.force_error_code = "3B001";
            } else if (text == "ROLLBACK") {
                w.hold = true;
            }
            return w;
        });
        Tx         *block = nullptr, *sp_node = nullptr;
        std::string e2, e21, e3, e31;
        auto        tell = [](std::string &into) {
            return [&into](qb::pg::error::db_error const &e) {
                into = e.what();
            };
        };
        s.db.begin(
            [&](Tx &tr) {
                block = &tr;
                tr.savepoint(
                    "sp1",
                    [&](Tx &sp) {
                        sp_node = &sp;
                        sp.execute(insert(2), qb::pg::discard_query, tell(e2));
                        throw std::runtime_error("the sp callback threw");
                    },
                    qb::pg::discard_error);
                tr.execute(insert(3), qb::pg::discard_query, tell(e3));
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("ROLLBACK TO") != std::string::npos; }, 5s));
        sp_node->execute(insert(21), qb::pg::discard_query, tell(e21));
        s.backend.release(); // ROLLBACK TO fails: the block fails
        ASSERT_TRUE(qb::pg::test::pump_until(
            [&s] {
                auto const read = s.backend.read();
                return read.size() >= 8 && read.substr(read.size() - 8) == "ROLLBACK";
            },
            5s));
        block->execute(insert(31), qb::pg::discard_query, tell(e31));
        s.backend.release();
        auto rst = s.db.await();
        EXPECT_FALSE(rst);
        EXPECT_FALSE(e2.empty() || e21.empty() || e3.empty() || e31.empty()) << e2 << " / " << e21 << " / " << e3 << " / " << e31;
        EXPECT_EQ(s.backend.read(), "BEGIN | SAVEPOINT \"SP1\" | ROLLBACK TO SAVEPOINT \"SP1\" | ROLLBACK");
    }
}

// prepare_reconnect() begins a new attempt with nothing owed: the old session's statements were each told their outcome
// when it ended; the root's result is made true where error() is reset for it. Every reader of the
// root's result between prepare_reconnect() and the next ready: an await() opened after it (before connect()), result(),
// the new handshake's hook (an await() and result() made there) under connect() and under a run (connect_with_retry()),
// the connect() or the run that waits for the attempt, an await() after ready. Twin: without prepare_reconnect(),
// disconnect() alone leaves the client's end, reported (G2).
TEST(PgsqlStartupError, PrepareReconnectBeginsANewAttemptWithNothingOwed) {
    using Tx = qb::pg::detail::Transaction;
    enum class Then { read_before_connect, read_in_the_hook_only, read_in_a_runs_hook, nothing_prepared };
    for (const Then then : {Then::read_before_connect, Then::read_in_the_hook_only, Then::read_in_a_runs_hook, Then::nothing_prepared}) {
        const bool prepare = then != Then::nothing_prepared;
        SCOPED_TRACE(then == Then::read_before_connect     ? "disconnect(), prepare_reconnect(), read before connect()"
                     : then == Then::read_in_the_hook_only ? "disconnect(), prepare_reconnect(), read in the new handshake only"
                     : then == Then::read_in_a_runs_hook   ? "disconnect(), prepare_reconnect(), connect_with_retry(): read in its hook"
                                                           : "disconnect() alone (the twin)");
        TxSession s;
        bool      done = false;
        s.db.execute(
            insert(1),
            [&done](Tx &) {
                done = true;
                throw std::runtime_error("boom");
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, 5s));
        qb::pg::test::pump_for(20ms);
        ASSERT_FALSE(s.db.result()) << "the precondition: the root's result is false, nothing awaited it";
        s.db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.ended(); }, 5s));
        if (!prepare) {
            auto st = s.db.await();
            EXPECT_FALSE(st);
            EXPECT_NE(std::string{st.error().what()}.find("disconnected"), std::string::npos) << shown(st);
            continue;
        }
        s.db.prepare_reconnect();
        if (then == Then::read_before_connect) {
            EXPECT_TRUE(s.db.result()) << "result() after prepare_reconnect()";
            auto before_connect = s.db.await();
            EXPECT_TRUE(before_connect) << "an await() after prepare_reconnect(), before connect(): " << shown(before_connect);
        }
        TxResponder       next;
        std::vector<bool> hook_await, hook_result;
        s.db.set_handshake([&](qb::pg::handshake_session &) -> qb::io::async::task<bool> {
            hook_result.push_back(s.db.result());
            hook_await.push_back(static_cast<bool>(s.db.await()));
            co_return true;
        });
        const bool up = then == Then::read_in_a_runs_hook
                            ? qb::io::async::run_sync(s.db.connect_with_retry(next.dsn(), qb::pg::RetryPolicy{}.with_max_attempts(1)))
                            : static_cast<bool>(qb::io::async::run_sync(s.db.connect(next.dsn())));
        EXPECT_TRUE(up) << "the connect() or the run that waits for the new attempt";
        ASSERT_EQ(hook_await.size(), 1u) << "the new handshake's hook never ran";
        EXPECT_TRUE(hook_result[0]) << "result() in the new handshake's hook";
        EXPECT_TRUE(hook_await[0]) << "an await() in the new handshake's hook";
        auto after_ready = s.db.await();
        EXPECT_TRUE(after_ready) << shown(after_ready);
        s.db.disconnect();
        (void) qb::pg::test::pump_until([&next] { return next.ended(); }, 5s);
        next.join();
    }
}

// channel_binding's default is `prefer` in every build (no build-dependent initialiser in the public
// header; without TLS it binds nothing). In a build without TLS `require` cannot be met: connect() refuses it naming the
// build, before anything is sent. With TLS, `require` on tcp::database is refused before anything is sent too (this
// client's choice: libpq's documentation does not say when it fails there).
TEST(PgsqlStartupError, ChannelBindingRequireWithoutTlsAndTheBuildsDefault) {
    EXPECT_EQ(qb::pg::connection_options{}.channel_binding, qb::pg::channel_binding_mode::prefer);
#ifdef QB_HAS_SSL
    const std::string named = "channel_binding=require, and this connection is not TLS";
#else
    const std::string named = "channel_binding=require, and this build has no TLS (qb built without OpenSSL)";
#endif
    qb::io::tcp::listener listener;
    ASSERT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
    auto options =
        qb::pg::connection_options::parse("tcp://test:test@127.0.0.1:" + std::to_string(listener.local_endpoint().port()) + "[test]");
    options.channel_binding = qb::pg::channel_binding_mode::require;
    qb::pg::tcp::database db;
    EXPECT_FALSE(qb::io::async::run_sync(db.connect(options)));
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::handshake_refused);
    EXPECT_EQ(std::string{db.error().what()}.rfind(named, 0), 0u) << db.error().what();
    EXPECT_LE(qb::io::socket::handle_read_ready(listener.native_handle(), std::chrono::milliseconds(200)), 0)
        << "the client connected: something was sent before the refusal";
    listener.disconnect();
}

// with_transaction sends ROLLBACK after a failed COMMIT whose ReadyForQuery left the block open: a COMMIT an ERROR
// pre-empted (57014 here, as a cancel read before the command runs) leaves the block open and failed (Z:E), the ERROR
// and its ReadyForQuery in one read and in two. The session is idle after it and the next with_transaction
// runs.
TEST(PgsqlStartupError, WithTransactionRollsBackAFailedCommitThatLeftItsBlockOpen) {
    for (const bool split : {false, true}) {
        SCOPED_TRACE(split ? "the ERROR and its ReadyForQuery in two reads" : "in one read");
        auto        commits = std::make_shared<int>(0);
        TxSession   s([split, commits](std::string const &text, int) {
            Wish w;
            if (text == "COMMIT" && ++*commits == 1) { // the first COMMIT only: the next with_transaction's is answered
                w.force_error_code = "57014";
                w.split            = split;
            }
            return w;
        });
        std::string reported = "<not answered>";
        bool        done     = false;
        qb::io::async::coro_scheduler().spawn([](TxSession &session, std::string &out, bool &fin) -> qb::io::async::task<void> {
            auto r = co_await qb::pg::with_transaction(
                session.db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(1)); });
            out = r.ok() ? std::string{"ok"} : std::string{r.error().code};
            fin = true;
        }(s, reported, done));
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("COMMIT") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(20ms);
        s.backend.release(); // the ReadyForQuery of a split answer
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, 5s));
        const bool  failed_block = s.db.in_failed_transaction();
        std::string next         = "<not answered>";
        bool        next_done    = false;
        qb::io::async::coro_scheduler().spawn([](TxSession &session, std::string &out, bool &fin) -> qb::io::async::task<void> {
            auto r = co_await qb::pg::with_transaction(
                session.db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(2)); });
            out = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
            fin = true;
        }(s, next, next_done));
        ASSERT_TRUE(qb::pg::test::pump_until([&next_done] { return next_done; }, 5s));
        const std::string reads = s.backend.read();
        EXPECT_EQ(reported, "57014");
        EXPECT_NE(reads.find("COMMIT | ROLLBACK"), std::string::npos) << "no ROLLBACK after the failed COMMIT: " << reads;
        EXPECT_FALSE(failed_block) << "with_transaction returned and left the session in a failed block";
        EXPECT_EQ(next, "ok") << "the next with_transaction on this connection: " << next;
    }
}

namespace startup_error_test {
/// A unit of work: its with_transaction's verdict (the SQLSTATE, `ok`), and that its body ran.
qb::io::async::task<void>
unit_of_work(qb::pg::tcp::database &db, std::string sql, std::string &verdict, bool &body_ran, bool &done) {
    auto r  = co_await qb::pg::with_transaction(db, [&body_ran, sql](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute(sql);
        body_ran = true;
    });
    verdict = r.ok() ? std::string{"ok"} : std::string{r.error().code};
    done    = true;
}

/// Another unit of work on the same connection: it waits until the connection is out of a block (or, `retries`, calls
/// with_transaction and tries again when told the connection is in one), then runs two statements in a transaction;
/// `*refusals`, when given, counts the tries refused. A retrying unit waits for `go` by yield, so its first try comes in
/// the loop turn where `go` turned true -- the first unit's block still open --; every other wait, a retry's included, is
/// a timer of the loop: a yield is resumed again in the same turn, up to 65536 times, and a refused unit retried that way
/// spent the turn's CPU before the loop read the server's answer -- on a Debug build sharing its CPUs with three more
/// binaries (ctest -j4), past the case's bound.
qb::io::async::task<void>
other_unit(qb::pg::tcp::database &db, std::string first, std::string second, bool const &go, bool retries, std::string &verdict, bool &done,
           int *refusals = nullptr) {
    for (;;) {
        if (!go) {
            if (retries)
                co_await yield_step();
            else
                co_await qb::io::async::sleep(1ms);
            continue;
        }
        if (!retries && db.in_transaction()) {
            co_await qb::io::async::sleep(1ms);
            continue;
        }
        auto r = co_await qb::pg::with_transaction(db, [&first, &second](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
            auto one = co_await tr.execute(first);
            if (!one.ok())
                throw qb::pg::transaction_abort{one.error()};
            auto two = co_await tr.execute(second);
            if (!two.ok())
                throw qb::pg::transaction_abort{two.error()};
        });
        if (retries && !r.ok() && std::string{r.error().what()}.find("being begun or being rolled back") != std::string::npos) {
            if (refusals != nullptr)
                ++*refusals;
            co_await qb::io::async::sleep(1ms);
            continue;
        }
        verdict = r.ok() ? std::string{"ok"} : std::string{r.error().code};
        break;
    }
    done = true;
}
} // namespace startup_error_test

// A COMMIT that RAN and failed -- a serialization failure, a deferred constraint: ERROR, then ReadyForQuery 'I', in one
// read and in two -- ended the block, rolled back. Another unit of work that begins on the connection once it is out of
// the block -- waiting for it, or trying again when refused -- runs in a block of its own: the first unit sends nothing
// after its failed COMMIT, so nothing ends the other's block; both are told their own outcome. The unit that tries again
// was refused at least once: its first try comes while the first unit's block is open (Huly QB-1283).
TEST(PgsqlStartupError, AFailedCommitThatEndedItsBlockEndsNoOtherUnitsBlock) {
    for (const bool split : {false, true})
        for (const bool retries : {false, true}) {
            SCOPED_TRACE(std::string{split ? "ERROR and ReadyForQuery in two reads" : "in one read"}
                         + (retries ? ", the other unit retries" : ""));
            auto        commits = std::make_shared<int>(0);
            TxSession   s([split, commits](std::string const &text, int) {
                Wish w;
                if (text == "COMMIT" && ++*commits == 1) {
                    w.force_error_code = "40001";
                    w.error_ends_block = true;
                    w.split            = split;
                }
                return w;
            });
            std::string a = "<not answered>", b = "<not answered>";
            bool        body_ran = false, a_done = false, b_done = false;
            int         refusals = 0;
            qb::io::async::coro_scheduler().spawn(unit_of_work(s.db, insert(1), a, body_ran, a_done));
            qb::io::async::coro_scheduler().spawn(other_unit(s.db, insert(2), insert(3), body_ran, retries, b, b_done, &refusals));
            if (split) {
                ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("COMMIT") != std::string::npos; }, kAnswerWait));
                qb::pg::test::pump_for(20ms);
                s.backend.release(); // the failed COMMIT's ReadyForQuery
            }
            ASSERT_TRUE(qb::pg::test::pump_until([&] { return a_done && b_done; }, kAnswerWait));
            qb::pg::test::pump_for(20ms);
            EXPECT_EQ(a, "40001");
            EXPECT_EQ(b, "ok");
            EXPECT_EQ(s.backend.read(),
                      "BEGIN | INSERT INTO T VALUES (1) | COMMIT | BEGIN | INSERT INTO T VALUES (2) | INSERT INTO T VALUES (3) | COMMIT")
                << "something was sent after the failed COMMIT, or the other unit's block was ended";
            if (retries) {
                EXPECT_GT(refusals, 0) << "the unit that tries again was never refused: the row retries nothing";
            }
        }
}

// The body ends its block itself with a COMMIT the server fails (ERROR, then ReadyForQuery 'I'), and does not read the
// reply: in one read and in two, with_transaction tells the failure, with the server's error, and sends nothing more.
TEST(PgsqlStartupError, ABodysOwnCommitThatFailedIsTheFailure) {
    for (const bool split : {false, true}) {
        SCOPED_TRACE(split ? "ERROR and ReadyForQuery in two reads" : "in one read");
        TxSession   s([split](std::string const &text, int) {
            Wish w;
            if (text == "COMMIT") {
                w.force_error_code = "40001";
                w.error_ends_block = true;
                w.split            = split;
            }
            return w;
        });
        std::string out  = "<not answered>";
        bool        done = false;
        qb::io::async::coro_scheduler().spawn([](TxSession &session, std::string &o, bool &fin) -> qb::io::async::task<void> {
            auto r = co_await qb::pg::with_transaction(session.db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
                (void) co_await tr.execute(insert(1));
                (void) co_await tr.execute("COMMIT"); // the body ends its block; the reply is not read
            });
            o      = r.ok() ? std::string{"ok"} : std::string{r.error().code};
            fin    = true;
        }(s, out, done));
        if (split) {
            ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("COMMIT") != std::string::npos; }, 5s));
            qb::pg::test::pump_for(20ms);
            s.backend.release();
        }
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, 5s));
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(out, "40001") << "a transaction its COMMIT failed (rolled back) was told something else";
        EXPECT_EQ(s.backend.read(), "BEGIN | INSERT INTO T VALUES (1) | COMMIT") << "something was sent after the body's COMMIT";
    }
}

// The body ends its block itself -- a COMMIT the server accepts, a ROLLBACK (a dry run) --: its outcome is how that block
// ended, success with the body's value, nothing more sent; and another unit that begins right after is untouched.
TEST(PgsqlStartupError, ABodyThatEndedItsBlockOwnsItsOutcomeAndTouchesNoOtherUnit) {
    for (char const *end : {"COMMIT", "ROLLBACK"}) {
        SCOPED_TRACE(end);
        TxSession   s;
        std::string a = "<not answered>", b = "<not answered>";
        bool        body_ran = false, a_done = false, b_done = false;
        qb::io::async::coro_scheduler().spawn([](TxSession &session, std::string sql, std::string &o, bool &ran,
                                                 bool &fin) -> qb::io::async::task<void> {
            auto r = co_await qb::pg::with_transaction(session.db, [&ran, sql](qb::pg::detail::Transaction &tr) -> qb::io::async::task<int> {
                (void) co_await tr.execute(insert(1));
                (void) co_await tr.execute(sql);
                ran = true;
                co_return 7;
            });
            o      = r.ok() ? "ok " + std::to_string(r.result()) : std::string{r.error().code};
            fin    = true;
        }(s, end, a, body_ran, a_done));
        qb::io::async::coro_scheduler().spawn(other_unit(s.db, insert(2), insert(3), body_ran, false, b, b_done));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return a_done && b_done; }, 5s));
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(a, "ok 7");
        EXPECT_EQ(b, "ok");
        EXPECT_EQ(s.backend.read(), std::string{"BEGIN | INSERT INTO T VALUES (1) | "} + end
                                        + " | BEGIN | INSERT INTO T VALUES (2) | INSERT INTO T VALUES (3) | COMMIT");
    }
}

// Two units of work begun in one drain: the first's BEGIN is queued, not answered yet. The second is refused at its
// entry, "a block is open, being begun or being rolled back": it sends nothing -- through 3.3.0 and since, its BEGIN, its mode and its
// statement timeout with it, ran in the first's block before it was refused --, its body never runs; the first commits
// its own (Huly QB-1283).
TEST(PgsqlStartupError, TwoWithTransactionsBegunInOneDrainRunOneAtATime) {
    TxSession   s;
    std::string a = "<not answered>", b = "<not answered>";
    bool        a_ran = false, b_ran = false, a_done = false, b_done = false;
    qb::io::async::coro_scheduler().spawn(unit_of_work(s.db, insert(1), a, a_ran, a_done));
    qb::io::async::coro_scheduler().spawn(unit_of_work(s.db, insert(2), b, b_ran, b_done));
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return a_done && b_done; }, 5s));
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(a, "ok");
    EXPECT_TRUE(a_ran);
    EXPECT_NE(b, "ok") << "the second unit ran in the first's block";
    EXPECT_FALSE(b_ran) << "the second unit's body ran in a block that is not its own";
    EXPECT_EQ(s.backend.read(), "BEGIN | INSERT INTO T VALUES (1) | COMMIT") << "the refused unit sent something";
}

// A body that ends its block and begins another in one string (`COMMIT; BEGIN`): its block ended there, committed --
// its outcome --, and the block it then began, which plain SQL opened, is committed when the body returns, as through
// 3.3.0: the unit never answers with a block left open (Huly QB-1283).
TEST(PgsqlStartupError, ABodyThatEndsItsBlockAndBeginsAnotherHasThatOneCommitted) {
    TxSession   s;
    std::string out  = "<not answered>";
    bool        done = false;
    qb::io::async::coro_scheduler().spawn([](TxSession &session, std::string &o, bool &fin) -> qb::io::async::task<void> {
        auto r = co_await qb::pg::with_transaction(session.db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
            (void) co_await tr.execute(insert(1));
            (void) co_await tr.execute("COMMIT; BEGIN");
        });
        o      = r.ok() ? std::string{"ok"} : std::string{r.error().code};
        fin    = true;
    }(s, out, done));
    ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, 5s));
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(out, "ok");
    EXPECT_FALSE(s.db.in_transaction()) << "the unit answered with the block its body began left open";
    EXPECT_EQ(s.backend.read(), "BEGIN | INSERT INTO T VALUES (1) | COMMIT; BEGIN | COMMIT");
}

// A unit of work whose frame is destroyed in the middle of its body -- the caller's deadline fell, a when_any lost --
// leaves its block to the connection, which ends it by the unit's own rule: once every statement queued before has had
// its ReadyForQuery, ROLLBACK if that block is still open. The next with_transaction on the connection runs.
namespace startup_error_test {
/// Completes once `fact()` holds, read every scheduler turn. Raced against a unit (when_any), it destroys the unit's frame
/// at that fact, where a caller's deadline would: a fact, never a duration that a slow build could reach before the
/// case's window opens, or a fast one after it closes.
qb::io::async::task<void>
when_fact(std::function<bool()> fact) {
    while (!fact())
        co_await yield_step();
}

/// What a unit raced against when_fact() was told: "destroyed where it waited" when the fact came first.
std::string
told_of(qb::io::async::when_any_result const &r) {
    if (r.index == 1)
        return "destroyed where it waited";
    auto reply = r.get<qb::pg::Reply<void>>();
    return reply.ok() ? std::string{"ok"} : std::string{reply.error().code};
}
} // namespace startup_error_test

TEST(PgsqlStartupError, AWithTransactionWhoseFrameIsDestroyedLeavesNoBlockOpen) {
    TxSession   s([](std::string const &text, int) {
        Wish w;
        w.hold = text == "INSERT INTO T VALUES (1)"; // answered once the frame is gone
        return w;
    });
    std::string first      = "<not answered>";
    bool        first_done = false;
    // The frame is destroyed once the server has read the held INSERT: the unit waits there, its block open.
    qb::io::async::coro_scheduler().spawn([](TxSession &session, std::string &out, bool &fin) -> qb::io::async::task<void> {
        auto r = co_await qb::io::async::when_any(qb::pg::with_transaction(session.db,
                                                                           [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
                                                                               (void) co_await tr.execute(insert(1));
                                                                               (void) co_await tr.execute(insert(2));
                                                                           }),
                                                  when_fact([&session] { return session.backend.saw("INSERT INTO T VALUES (1)"); }));
        out    = told_of(r);
        fin    = true;
    }(s, first, first_done));
    ASSERT_TRUE(qb::pg::test::pump_until([&first_done] { return first_done; }, kAnswerWait));
    EXPECT_EQ(first, "destroyed where it waited");
    s.backend.release();
    std::string second     = "<not answered>";
    bool        second_ran = false, second_done = false;
    qb::io::async::coro_scheduler().spawn(other_unit(s.db, insert(3), insert(4), first_done, false, second, second_done));
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return second_done; }, 5s));
    (void) second_ran;
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(second, "ok");
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(s.backend.read(),
              "BEGIN | INSERT INTO T VALUES (1) | ROLLBACK | BEGIN | INSERT INTO T VALUES (3) | INSERT INTO T VALUES (4) | COMMIT");
}

namespace startup_error_test {
/// A unit of work whose body runs `first` -- unless empty --, then waits, its frame alive: the case destroys that frame by
/// setting `destroy` -- a fact of its own order --, or its thread's end does. `frame_gone` is set when the body's frame is
/// destroyed.
qb::io::async::task<void>
waiting_unit(qb::pg::tcp::database &db, std::string first, bool const &destroy, std::shared_ptr<std::atomic<bool>> frame_gone, bool &done) {
    struct mark {
        std::shared_ptr<std::atomic<bool>> gone;
        ~mark() {
            *gone = true;
        }
    };
    (void) co_await qb::io::async::when_any(
        qb::pg::with_transaction(db,
                                 [first, frame_gone](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
                                     mark m{frame_gone};
                                     if (!first.empty())
                                         (void) co_await tr.execute(first);
                                     for (;;)
                                         co_await yield_step();
                                 }),
        when_fact([&destroy] { return destroy; }));
    done = true;
}
} // namespace startup_error_test

// A case that fails fatally ends the coroutines it spawned before its locals die: the listener the shared pump header
// installs is in gtest's list, and a fatal failure -- not a non-fatal one -- destroys a unit waiting at a held statement,
// its block left to the connection's rule; the connection goes on (Huly QB-1283).
TEST(PgsqlStartupError, AFatalFailureEndsTheCasesUnitsBeforeItsLocalsDie) {
    auto &listeners = ::testing::UnitTest::GetInstance()->listeners();
    auto *installed = listeners.Release(qb::pg::test::units_end_at_a_fatal_failure_listener);
    EXPECT_EQ(installed, qb::pg::test::units_end_at_a_fatal_failure_listener) << "the listener is not in gtest's list";
    if (installed != nullptr)
        listeners.Append(installed);
    TxSession s([](std::string const &text, int) {
        Wish w;
        w.hold = text == "INSERT INTO T VALUES (1)";
        return w;
    });
    auto      gone  = std::make_shared<std::atomic<bool>>(false);
    bool      never = false, done = false;
    qb::io::async::coro_scheduler().spawn(waiting_unit(s.db, insert(1), never, gone, done));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("INSERT") != std::string::npos; }, kAnswerWait));
    qb::pg::test::units_end_at_a_fatal_failure_listener->OnTestPartResult(
        ::testing::TestPartResult(::testing::TestPartResult::kNonFatalFailure, __FILE__, __LINE__, "a non-fatal failure"));
    EXPECT_FALSE(gone->load()) << "a non-fatal failure ended the case's units";
    qb::pg::test::units_end_at_a_fatal_failure_listener->OnTestPartResult(
        ::testing::TestPartResult(::testing::TestPartResult::kFatalFailure, __FILE__, __LINE__, "a fatal failure"));
    EXPECT_TRUE(gone->load()) << "a fatal failure left the case's unit suspended";
    EXPECT_FALSE(done) << "the unit was resumed rather than destroyed";
    s.backend.release();
    std::string next      = "<not answered>";
    bool        next_done = false;
    const bool  go        = true;
    qb::io::async::coro_scheduler().spawn(other_unit(s.db, insert(2), insert(3), go, false, next, next_done));
    ASSERT_TRUE(qb::pg::test::pump_until([&next_done] { return next_done; }, kAnswerWait));
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(next, "ok");
    EXPECT_EQ(s.backend.read(),
              "BEGIN | INSERT INTO T VALUES (1) | ROLLBACK | BEGIN | INSERT INTO T VALUES (2) | INSERT INTO T VALUES (3) | COMMIT");
}

// A unit of work's frame destroyed while its block is open, in every order with the connection's own end: the frame
// destroyed AFTER the connection is destroyed, after its thread's loop is gone, after the link is lost, after
// disconnect(); and BEFORE them -- the connection's own sync point then drained by the loss, or discarded with the
// connection --. Nothing is read of a connection that is gone, no ROLLBACK is sent where no block can be open, and the
// case's sanitizers are the judge (Huly QB-1283).
TEST(PgsqlStartupError, AnAbandonedBlockSurvivesEveryTeardownOrder) {
    enum class order { connection_destroyed, loop_gone, link_lost, disconnected, abandoned_then_lost, abandoned_then_destroyed };
    for (const auto o :
         {order::connection_destroyed, order::loop_gone, order::link_lost, order::disconnected, order::abandoned_then_lost,
          order::abandoned_then_destroyed}) {
        const bool before = o == order::abandoned_then_lost || o == order::abandoned_then_destroyed;
        SCOPED_TRACE(static_cast<int>(o));
        TxResponder backend([o, before](std::string const &text, int) {
            Wish w;
            if (text == "INSERT INTO T VALUES (1)") {
                w.hold  = before;                                                   // the frame goes while it waits
                w.close = o == order::link_lost || o == order::abandoned_then_lost; // the link ends without an answer
            }
            return w;
        });
        ASSERT_TRUE(backend.listening());
        auto gone = std::make_shared<std::atomic<bool>>(false);
        if (o == order::loop_gone) {
            // A thread of its own: its connection, its loop and its scheduler end with it, the unit still waiting. What
            // the unit reads outlives that thread: its loop runs once more as it is torn down.
            bool        never = false, thread_done = false;
            std::thread worker([&backend, gone, &never, &thread_done] {
                qb::pg::tcp::database db;
                if (!qb::io::async::run_sync(db.connect(backend.dsn())))
                    return;
                qb::io::async::coro_scheduler().spawn(waiting_unit(db, insert(1), never, gone, thread_done));
                // The unit waits at its INSERT, its block open, when the thread ends.
                (void) qb::pg::test::pump_until([&backend] { return backend.read().find("INSERT") != std::string::npos; }, kAnswerWait);
            });
            worker.join();
            backend.release();
            (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s);
            backend.join();
            EXPECT_EQ(backend.read(), "BEGIN | INSERT INTO T VALUES (1)");
            std::cout << "loop gone: the unit's frame destroyed with its thread: " << gone->load() << std::endl;
            continue;
        }
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
        bool destroy = false, done = false;
        qb::io::async::coro_scheduler().spawn(waiting_unit(*db, insert(1), destroy, gone, done));
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("INSERT") != std::string::npos; }, 5s));
        if (before) {
            destroy = true; // the frame is gone first, waiting at the held INSERT
            ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, kAnswerWait));
            if (o == order::abandoned_then_destroyed)
                db.reset();
            backend.release(); // abandoned_then_lost: the server closes the link instead of answering
        } else {
            if (o == order::connection_destroyed)
                db.reset();
            else if (o == order::disconnected)
                db->disconnect();
            destroy = true; // the frame goes after the connection's end
            ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, kAnswerWait));
        }
        qb::pg::test::pump_for(50ms);
        db.reset();
        (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s);
        backend.join();
        EXPECT_TRUE(gone->load()) << "the body's frame was not destroyed";
        EXPECT_EQ(backend.read(), "BEGIN | INSERT INTO T VALUES (1)") << "something was sent where no block could be open";
    }
}

namespace startup_error_test {
/// A unit of work whose body runs `insert(1)` -- the link ends under it -- then waits, its frame alive, until `go`; or
/// until `destroy`, the case's fact, destroys its frame where it waits: what it is told goes to `verdict` ("destroyed
/// where it waited").
qb::io::async::task<void>
unit_across_a_link(qb::pg::tcp::database &db, bool const &go, bool const &destroy, std::shared_ptr<std::atomic<bool>> frame_gone,
                   std::string &verdict, bool &done) {
    struct mark {
        std::shared_ptr<std::atomic<bool>> gone;
        ~mark() {
            *gone = true;
        }
    };
    try {
        // The 20 s bound a hang, never the case's event: a body told to return returns at once -- each of the two cases
        // that use it took 2.8 s and 1.0 s whole under ThreadSanitizer, the trigger of a destroyed row included: 20 s is
        // seven times that whole or more, and twenty times the wait it bounds.
        auto r = co_await qb::io::async::when_any(
            qb::io::async::with_deadline(
                qb::pg::with_transaction(db,
                                         [&go, frame_gone](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
                                             mark m{frame_gone};
                                             (void) co_await tr.execute(insert(1));
                                             while (!go)
                                                 co_await yield_step();
                                         }),
                std::chrono::steady_clock::now() + 20s),
            when_fact([&destroy] { return destroy; }));
        if (r.index == 1) {
            verdict = "destroyed where it waited";
        } else {
            auto reply = r.get<qb::pg::Reply<void>>();
            verdict    = reply.ok() ? std::string{"ok"} : std::string{reply.error().what()};
        }
    } catch (qb::io::async::timeout_error const &) {
        verdict = "timeout_error";
    }
    done = true;
}
} // namespace startup_error_test

namespace startup_error_test {
/// Another coroutine's block, by plain SQL: BEGIN, `sql`, COMMIT; "ok" when the three succeeded.
qb::io::async::task<void>
plain_sql_block(qb::pg::tcp::database &db, std::string sql, std::string &verdict, bool &done) {
    qb::pg::detail::Transaction &tr = db;
    auto                         b  = co_await tr.execute("BEGIN");
    auto                         i  = co_await tr.execute(sql);
    auto                         c  = co_await tr.execute("COMMIT");
    verdict                         = b.ok() && i.ok() && c.ok() ? std::string{"ok"} : std::string{"a statement failed"};
    done                            = true;
}
} // namespace startup_error_test

// A unit's block never crosses a link. The link is lost with the block open, the connection connects again, and a second
// unit begins its own block on the new session; then the first unit's body returns, or its frame is destroyed. The first
// unit sends nothing on the new session -- no COMMIT, no ROLLBACK into the block the second unit holds open -- and a body
// that returns is told its session is gone: the new session's server reads the second unit's statements alone (Huly
// QB-1283).
TEST(PgsqlStartupError, ABlockNeverCrossesALink) {
    for (const bool plain : {false, true})
        for (const bool destroyed : {false, true}) {
            SCOPED_TRACE(
                std::string{destroyed ? "the first unit's frame destroyed after the reconnection" : "the first unit's body returns after it"}
                + (plain ? "; the new session's block opened by plain SQL" : "; the new session's block a unit's"));
            TxResponder first_link([](std::string const &text, int) {
                Wish w;
                w.close = text == "INSERT INTO T VALUES (1)"; // the link ends, the block open
                return w;
            });
            TxResponder second_link([](std::string const &text, int) {
                Wish w;
                w.hold = text == "INSERT INTO T VALUES (2)"; // the second unit's block stays open until release()
                return w;
            });
            ASSERT_TRUE(first_link.listening() && second_link.listening());
            qb::pg::tcp::database db;
            ASSERT_TRUE(qb::io::async::run_sync(db.connect(first_link.dsn())));
            bool        go = false, first_done = false, second_done = false, second_ran = false;
            std::string first = "<not told>", second = "<not told>";
            auto        gone    = std::make_shared<std::atomic<bool>>(false);
            bool        destroy = false;
            qb::io::async::coro_scheduler().spawn(unit_across_a_link(db, go, destroy, gone, first, first_done));
            ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s))
                << "the premise: the link lost";
            ASSERT_TRUE(qb::io::async::run_sync(db.connect(second_link.dsn()))) << db.error().what();
            if (plain)
                qb::io::async::coro_scheduler().spawn(plain_sql_block(db, insert(2), second, second_done));
            else
                qb::io::async::coro_scheduler().spawn(unit_of_work(db, insert(2), second, second_ran, second_done));
            ASSERT_TRUE(qb::pg::test::pump_until([&second_link] { return second_link.read().find("INSERT") != std::string::npos; }, 5s));
            ASSERT_FALSE(first_done) << "the premise: the first unit outlives the reconnection";
            if (destroyed) { // the first unit's frame destroyed now, the second unit's block open: a fact, not a duration
                destroy = true;
                ASSERT_TRUE(qb::pg::test::pump_until([&first_done] { return first_done; }, kAnswerWait));
            } else { // the first unit's body returns: what its wrapper queues waits behind the second unit's statement
                go = true;
                // Its body's frame gone: the wrapper went on in that step, its end queued -- a fact, not a duration.
                ASSERT_TRUE(qb::pg::test::pump_until([&gone] { return gone->load(); }, kAnswerWait));
            }
            second_link.release(); // what the first unit queued would leave now, inside the second unit's block
            ASSERT_TRUE(qb::pg::test::pump_until([&] { return first_done && second_done; }, 5s));
            db.disconnect();
            (void) qb::pg::test::pump_until([&] { return first_link.ended() && second_link.ended(); }, 5s);
            first_link.join();
            second_link.join();
            EXPECT_TRUE(gone->load()) << "the first unit's frame was not destroyed";
            EXPECT_EQ(first_link.read(), "BEGIN | INSERT INTO T VALUES (1)");
            EXPECT_EQ(second_link.read(), "BEGIN | INSERT INTO T VALUES (2) | COMMIT") << "the first unit sent on the new session";
            EXPECT_EQ(second, "ok");
            if (destroyed)
                EXPECT_EQ(first, "destroyed where it waited");
            else
                EXPECT_NE(first.find("connection is not established"), std::string::npos) << first;
        }
}

namespace startup_error_test {
/// A unit whose body runs `statements`, then waits, its frame alive, until `go`; then runs `after` -- on whatever session
/// the connection has then --, and returns, or aborts.
qb::io::async::task<void>
unit_then_wait(qb::pg::tcp::database &db, std::vector<std::string> statements, std::vector<std::string> after, bool const &go, bool aborts,
               bool &returned, std::string &verdict, bool &done) {
    try {
        auto r = co_await qb::pg::with_transaction(
            db, [statements, after, &go, aborts, &returned](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
                for (auto const &sql : statements)
                    (void) co_await tr.execute(sql);
                while (!go)
                    co_await yield_step();
                for (auto const &sql : after)
                    (void) co_await tr.execute(sql);
                returned = true; // the unit's end is queued in this same step, behind what is in flight
                if (aborts)
                    throw qb::pg::transaction_abort{qb::pg::error::client_error{"the body's own abort"}};
            });
        verdict = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    } catch (std::exception const &e) {
        verdict = std::string{"threw: "} + e.what();
    }
    done = true;
}
} // namespace startup_error_test

// A unit acts on its own session only: its link lost under its body, the connection connects again. Another coroutine
// opens a block by plain SQL on the new session, then the first unit's body returns, or aborts: the unit sends nothing
// on that session -- no COMMIT, no ROLLBACK of the other coroutine's work --, and is told what its own session said: the
// failure of a block lost with its link, word for word, or the success of a block its body committed before the loss.
// Or the BODY goes on after the loss: what it sends goes on the next session like any statement of the connection --
// a row committed alone, a block it opens left open, ended by no unit --, and the unit is told the loss, word for word
// (Huly QB-1283).
TEST(PgsqlStartupError, AUnitSendsNothingOnASessionItDidNotBeginIn) {
    static std::string const lost = "connection is not established; query rejected (the handle is disconnected)";
    struct Row {
        char const              *what;
        std::vector<std::string> body, after;
        std::string              closes_on;
        bool                     aborts, other, open_after;
        std::string              second_reads, told;
    };
    for (auto const &row : {
             Row{"its block lost with the link; the body returns",
                 {insert(1)},
                 {},
                 "INSERT INTO T VALUES (1)",
                 false,
                 true,
                 false,
                 "BEGIN | INSERT INTO T VALUES (2) | COMMIT",
                 lost},
             Row{"its block lost with the link; the body aborts",
                 {insert(1)},
                 {},
                 "INSERT INTO T VALUES (1)",
                 true,
                 true,
                 false,
                 "BEGIN | INSERT INTO T VALUES (2) | COMMIT",
                 "the body's own abort"},
             Row{"its body committed, then the link lost",
                 {insert(1), "COMMIT", "SELECT 'later'"},
                 {},
                 "SELECT 'LATER'",
                 false,
                 true,
                 false,
                 "BEGIN | INSERT INTO T VALUES (2) | COMMIT",
                 "ok"},
             Row{"its block lost with the link; the body sends one row after it",
                 {insert(1)},
                 {insert(9)},
                 "INSERT INTO T VALUES (1)",
                 false,
                 false,
                 false,
                 "INSERT INTO T VALUES (9)",
                 lost},
             Row{"its block lost with the link; the body begins a block after it",
                 {insert(1)},
                 {"BEGIN", insert(9)},
                 "INSERT INTO T VALUES (1)",
                 false,
                 false,
                 true,
                 "BEGIN | INSERT INTO T VALUES (9)",
                 lost},
         }) {
        SCOPED_TRACE(row.what);
        TxResponder first_link([closes_on = row.closes_on](std::string const &text, int) {
            Wish w;
            w.close = text == closes_on;
            return w;
        });
        TxResponder second_link([](std::string const &text, int) {
            Wish w;
            w.hold = text == "INSERT INTO T VALUES (2)"; // the other coroutine's block stays open until release()
            return w;
        });
        ASSERT_TRUE(first_link.listening() && second_link.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first_link.dsn())));
        bool        go = false, returned = false, first_done = false, other_done = !row.other;
        std::string first = "<not told>", other = row.other ? "<not told>" : "ok";
        qb::io::async::coro_scheduler().spawn(unit_then_wait(db, row.body, row.after, go, row.aborts, returned, first, first_done));
        ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, kAnswerWait))
            << "the premise: the link lost";
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second_link.dsn()))) << db.error().what();
        if (row.other) {
            qb::io::async::coro_scheduler().spawn(plain_sql_block(db, insert(2), other, other_done));
            ASSERT_TRUE(
                qb::pg::test::pump_until([&second_link] { return second_link.read().find("INSERT") != std::string::npos; }, kAnswerWait));
        }
        go = true; // the first unit's body goes on now; the other coroutine's block, if any, open, its statement in flight
        ASSERT_TRUE(qb::pg::test::pump_until([&returned] { return returned; }, kAnswerWait));
        second_link.release(); // the unit's end, queued behind that statement, reads the block the other coroutine opened
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return first_done && other_done; }, kAnswerWait));
        EXPECT_EQ(db.in_transaction(), row.open_after);
        if (row.open_after) { // a block nobody ends: the next unit is refused, and sends nothing
            bool        ran = false, done = false;
            std::string next = "<not told>";
            qb::io::async::coro_scheduler().spawn(unit_of_work(db, insert(5), next, ran, done));
            ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, kAnswerWait));
            EXPECT_NE(next, "ok");
            EXPECT_FALSE(ran);
        }
        db.disconnect();
        (void) qb::pg::test::pump_until([&] { return first_link.ended() && second_link.ended(); }, kAnswerWait);
        first_link.join();
        second_link.join();
        EXPECT_EQ(second_link.read(), row.second_reads) << "the first unit sent on the new session";
        EXPECT_EQ(other, "ok");
        if (row.aborts)
            EXPECT_EQ(first.substr(0, row.told.size()), row.told) << first;
        else
            EXPECT_EQ(first, row.told) << "the unit's word, whatever its body did after the loss";
    }
}

namespace startup_error_test {
std::string first_words(std::string const &reads); // defined below: the first word of each statement read
enum class GoingOn { one_after_reconnection, two_while_down, one_on_another_object, a_stream_after_reconnection, a_query_after_reconnection };
/// A unit whose link is closed under its first statement; then its body goes on as `how` says, once `go` reads true.
qb::io::async::task<void>
unit_going_on(qb::pg::tcp::database &db, qb::pg::tcp::database &other, GoingOn how, bool const &go, std::string &body_said,
              std::string &verdict, bool &done) {
    auto r = co_await qb::pg::with_transaction(
        db, [&db, &other, how, &go, &body_said](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
            (void) co_await tr.execute(insert(1)); // the link is closed under it
            while (!go)
                co_await yield_step();
            auto said = [&body_said](bool ok, std::string const &what) {
                body_said += (body_said.empty() ? "" : "; ") + (ok ? std::string{"ok"} : what);
            };
            switch (how) {
                case GoingOn::one_after_reconnection: {
                    auto r1 = co_await tr.execute(insert(9));
                    said(r1.ok(), r1.ok() ? std::string{} : std::string{r1.error().what()});
                } break;
                case GoingOn::two_while_down: {
                    auto r1 = co_await tr.execute(insert(9));
                    said(r1.ok(), r1.ok() ? std::string{} : std::string{r1.error().what()});
                    auto r2 = co_await tr.execute(insert(10));
                    said(r2.ok(), r2.ok() ? std::string{} : std::string{r2.error().what()});
                } break;
                case GoingOn::one_on_another_object: {
                    qb::pg::detail::Transaction &o  = other;
                    auto                         r1 = co_await o.execute("INSERT INTO AUDIT VALUES (7)");
                    said(r1.ok(), r1.ok() ? std::string{} : std::string{r1.error().what()});
                } break;
                case GoingOn::a_stream_after_reconnection: {
                    auto r1 = co_await db.query_stream("SELECT g", 10, [](auto const &) {});
                    said(r1.ok(), r1.ok() ? std::string{} : std::string{r1.error().what()});
                } break;
                case GoingOn::a_query_after_reconnection: {
                    auto r1 = co_await tr.query("INSERT INTO T VALUES ($1)", 9);
                    said(r1.ok(), r1.ok() ? std::string{} : std::string{r1.error().what()});
                } break;
            }
        });
    verdict = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    done    = true;
}
} // namespace startup_error_test

// What a unit is told after its link was lost does not depend on what its body did after it: the loss, word for word.
// Its body goes on -- on the next session through execute(), query() or a stream; while the connection is down; on
// another database object --: each statement goes where any statement of that handle goes, and the unit says nothing
// of it (Huly QB-1283).
TEST(PgsqlStartupError, AUnitsFailureAfterItsLinkWasLostIsTheLossWhateverItsBodyDid) {
    static std::string const lost = "connection is not established; query rejected (the handle is disconnected)";
    struct Row {
        char const *what;
        GoingOn     how;
        bool        reconnects;
        std::string second_reads, other_reads, body_said;
    };
    for (auto const &row : {
             Row{"one INSERT after the reconnection", GoingOn::one_after_reconnection, true, "INSERT", "", "ok"},
             Row{"two INSERTs while the connection is down", GoingOn::two_while_down, false, "", "", lost + "; " + lost},
             Row{"one INSERT on another database object", GoingOn::one_on_another_object, false, "", "INSERT", "ok"},
             Row{"a stream after the reconnection", GoingOn::a_stream_after_reconnection, true, "BEGIN DECLARE FETCH CLOSE COMMIT", "", "ok"},
             Row{"query(sql, 9) after the reconnection", GoingOn::a_query_after_reconnection, true, "INSERT", "", "ok"},
         }) {
        SCOPED_TRACE(row.what);
        TxResponder                first_link([](std::string const &text, int) {
            Wish w;
            w.close = text == "INSERT INTO T VALUES (1)";
            return w;
        });
        std::optional<TxResponder> second_link;
        if (row.reconnects)
            second_link.emplace();
        TxResponder other_server;
        ASSERT_TRUE(first_link.listening() && other_server.listening());
        qb::pg::tcp::database db, other;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first_link.dsn())));
        ASSERT_TRUE(qb::io::async::run_sync(other.connect(other_server.dsn())));
        bool        go = false, done = false;
        std::string body_said, told  = "<not told>";
        qb::io::async::coro_scheduler().spawn(unit_going_on(db, other, row.how, go, body_said, told, done));
        ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, kAnswerWait))
            << "the premise: the link lost";
        if (row.reconnects) {
            ASSERT_TRUE(qb::io::async::run_sync(db.connect(second_link->dsn()))) << db.error().what();
        }
        go = true;
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, kAnswerWait));
        EXPECT_EQ(told, lost) << "the unit's word, whatever its body did after the loss";
        EXPECT_EQ(body_said, row.body_said);
        db.disconnect();
        other.disconnect();
        (void) qb::pg::test::pump_until([&] { return first_link.ended() && other_server.ended() && (!second_link || second_link->ended()); },
                                        kAnswerWait);
        first_link.join();
        EXPECT_EQ(first_link.read(), "BEGIN | INSERT INTO T VALUES (1)");
        if (second_link) {
            second_link->join();
            EXPECT_EQ(first_words(second_link->read()), row.second_reads) << second_link->read();
        }
        other_server.join();
        EXPECT_EQ(first_words(other_server.read()), row.other_reads) << other_server.read();
    }
}

// What was a session's ends with it: its transaction status and the record of a unit's block. A unit's block is open,
// a statement of the connection's callbacks runs in it, and the session ends under that statement -- the link lost, or
// disconnect() --, then nothing connects again, or an attempt follows that the server refuses after AuthenticationOk.
// From the statement's own error callback on, in_transaction() reads false; a new unit is told the connection is not
// established -- never that a transaction block is open --, and the unit whose block it was is told its session is gone.
// Then the connection connects again, and a new unit runs in a block of its own (Huly QB-1283).
TEST(PgsqlStartupError, WhatWasASessionsEndsWithIt) {
    enum class End { lost, disconnected, lost_then_refused };
    for (const End end : {End::lost, End::disconnected, End::lost_then_refused}) {
        SCOPED_TRACE(end == End::lost ? "the link lost" : end == End::disconnected ? "disconnect()" : "the link lost, then an attempt refused");
        TxResponder            first_link([end](std::string const &text, int) {
            Wish w;
            if (text == "INSERT INTO T VALUES (9)") {
                w.close = end != End::disconnected; // the session ends under the statement, the block open
                w.hold  = end == End::disconnected; // held: disconnect() ends the session under it
            }
            return w;
        });
        std::optional<Backend> refusing; // made only where it is used: an unused one waits for its first connection
        if (end == End::lost_then_refused)
            refusing.emplace(std::vector<Script>{kTooManyForRole}, 1s);
        TxResponder next_link;
        ASSERT_TRUE(first_link.listening() && (!refusing || refusing->listening()) && next_link.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first_link.dsn())));
        bool        go = false, first_done = false;
        std::string first = "<not told>";
        auto        gone  = std::make_shared<std::atomic<bool>>(false);
        const bool  never = false;
        qb::io::async::coro_scheduler().spawn(unit_across_a_link(db, go, never, gone, first, first_done));
        ASSERT_TRUE(
            qb::pg::test::pump_until([&first_link] { return first_link.read().find("INSERT INTO T VALUES (1)") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(50ms); // the unit's INSERT answered: its block open, nothing of it in flight
        const bool in_block           = db.in_transaction();
        int        told_in_callback   = 0;
        bool       in_block_when_told = true;
        db.execute(
            "INSERT INTO T VALUES (9)", [](qb::pg::detail::Transaction &) {},
            [&db, &told_in_callback, &in_block_when_told](qb::pg::error::db_error const &) {
                ++told_in_callback;
                in_block_when_told = db.in_transaction();
            });
        ASSERT_TRUE(
            qb::pg::test::pump_until([&first_link] { return first_link.read().find("INSERT INTO T VALUES (9)") != std::string::npos; }, 5s));
        if (end == End::disconnected) {
            db.disconnect();
            first_link.release();
        }
        ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s)) << "the premise: no link";
        bool refused = false;
        if (end == End::lost_then_refused)
            refused = !qb::io::async::run_sync(db.connect(refusing->dsn()));
        const bool in_transaction_after = db.in_transaction();
        auto       second               = qb::io::async::run_sync(qb::pg::with_transaction(
            db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(2)); }));
        go                              = true;
        ASSERT_TRUE(qb::pg::test::pump_until([&first_done] { return first_done; }, 5s));
        const bool again               = qb::io::async::run_sync(db.connect(next_link.dsn()));
        auto       third               = qb::io::async::run_sync(qb::pg::with_transaction(
            db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(3)); }));
        const bool in_transaction_last = db.in_transaction();
        db.disconnect();
        (void) qb::pg::test::pump_until([&] { return first_link.ended() && next_link.ended(); }, 5s);
        first_link.join();
        next_link.join();
        EXPECT_TRUE(in_block) << "the premise: the unit's block open on the session";
        if (end == End::lost_then_refused) {
            EXPECT_TRUE(refused) << "the premise: the server refused the attempt";
        }
        EXPECT_EQ(told_in_callback, 1) << "the premise: the statement in flight was told the session's end";
        EXPECT_FALSE(in_block_when_told) << "the statement's error callback read the block of a session that had ended";
        EXPECT_FALSE(in_transaction_after) << "no session: in_transaction() reads the block of a session that ended";
        ASSERT_FALSE(second.ok());
        EXPECT_NE(std::string{second.error().what()}.find("connection is not established"), std::string::npos) << second.error().what();
        EXPECT_EQ(std::string{second.error().what()}.find("transaction block"), std::string::npos) << second.error().what();
        EXPECT_NE(first.find("connection is not established"), std::string::npos) << first;
        EXPECT_TRUE(again) << db.error().what();
        EXPECT_TRUE(third.ok()) << (third.ok() ? "" : third.error().what());
        EXPECT_EQ(next_link.read(), "BEGIN | INSERT INTO T VALUES (3) | COMMIT") << "the new unit's own block";
        EXPECT_FALSE(in_transaction_last);
    }
}

// A server that holds the ReadyForQuery of a failed COMMIT: the wrapper waits for it as every statement waits for its
// answer -- here until the caller's deadline ends the wrapper. Once the answer comes, the connection ends the block by
// the rule: still open and failed ('E', a COMMIT an ERROR pre-empted) it is rolled back; ended ('I', a COMMIT that ran
// and failed) nothing is sent. The next with_transaction runs.
TEST(PgsqlStartupError, ACallersDeadlineOverAHeldReadyForQueryLeavesTheBlockToTheRule) {
    for (const bool ran : {false, true}) {
        SCOPED_TRACE(ran ? "the COMMIT ran and failed: 'I'" : "an ERROR pre-empted the COMMIT: 'E'");
        auto        commits = std::make_shared<int>(0);
        TxSession   s([ran, commits](std::string const &text, int) {
            Wish w;
            if (text == "COMMIT" && ++*commits == 1) {
                w.force_error_code = ran ? "40001" : "57014";
                w.error_ends_block = ran;
                w.split            = true; // the ERROR now, the ReadyForQuery once release() is called
            }
            return w;
        });
        std::string first      = "<not answered>";
        bool        first_done = false;
        // The frame is destroyed once the server has read the COMMIT, whose ReadyForQuery it holds.
        qb::io::async::coro_scheduler().spawn([](TxSession &session, std::string &out, bool &fin) -> qb::io::async::task<void> {
            auto r = co_await qb::io::async::when_any(
                qb::pg::with_transaction(
                    session.db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(1)); }),
                when_fact([&session] { return session.backend.saw("COMMIT"); }));
            out = told_of(r);
            fin = true;
        }(s, first, first_done));
        ASSERT_TRUE(qb::pg::test::pump_until([&first_done] { return first_done; }, kAnswerWait));
        EXPECT_EQ(first, "destroyed where it waited") << "the wrapper ended before the held answer came";
        s.backend.release();
        std::string second      = "<not answered>";
        bool        second_done = false;
        qb::io::async::coro_scheduler().spawn(other_unit(s.db, insert(2), insert(3), first_done, false, second, second_done));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return second_done; }, 5s));
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(second, "ok");
        EXPECT_EQ(s.backend.read(), std::string{"BEGIN | INSERT INTO T VALUES (1) | COMMIT | "} + (ran ? "" : "ROLLBACK | ")
                                        + "BEGIN | INSERT INTO T VALUES (2) | INSERT INTO T VALUES (3) | COMMIT");
    }
}

// query_stream's own block takes the same rule: its COMMIT that RAN and failed ended the block -- nothing is sent after
// it, and another unit that begins then is untouched --; one an ERROR pre-empted left it open and failed -- ROLLBACK, and
// the next stream opens a block of its own, never joining a failed one.
TEST(PgsqlStartupError, AStreamsOwnBlockEndsByTheServersWord) {
    for (const bool ran : {true, false}) {
        SCOPED_TRACE(ran ? "its COMMIT ran and failed: 'I'" : "an ERROR pre-empted its COMMIT: 'E'");
        auto        commits = std::make_shared<int>(0);
        TxSession   s([ran, commits](std::string const &text, int) {
            Wish w;
            if (text == "COMMIT" && ++*commits == 1) {
                w.force_error_code = ran ? "40001" : "57014";
                w.error_ends_block = ran;
            }
            return w;
        });
        std::string a = "<not answered>", b = "<not answered>";
        bool        streamed = false, a_done = false, b_done = false;
        qb::io::async::coro_scheduler().spawn([](TxSession &session, std::string &o, bool &ran_, bool &fin) -> qb::io::async::task<void> {
            auto r = co_await session.db.query_stream("SELECT 1", 10, [](auto const &) {});
            ran_   = true;
            o      = r.ok() ? std::string{"ok"} : std::string{r.error().code};
            fin    = true;
        }(s, a, streamed, a_done));
        qb::io::async::coro_scheduler().spawn(other_unit(s.db, insert(2), insert(3), streamed, false, b, b_done));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return a_done && b_done; }, 5s));
        qb::pg::test::pump_for(20ms);
        const std::string reads = s.backend.read();
        EXPECT_EQ(a, ran ? "40001" : "57014");
        EXPECT_EQ(b, "ok");
        const auto commit = reads.find("| COMMIT");
        ASSERT_NE(commit, std::string::npos) << reads;
        EXPECT_EQ(reads.substr(commit), std::string{"| COMMIT | "} + (ran ? "" : "ROLLBACK | ")
                                            + "BEGIN | INSERT INTO T VALUES (2) | INSERT INTO T VALUES (3) | COMMIT")
            << reads;
    }
}

// An ERROR that answers a statement which would end the block is not guessed: one that did not run -- a syntax error in
// the COMMIT text: PostgreSQL 18.7 answers E:42601 | Z:E -- leaves the block open and failed; one that
// ran -- a deferred constraint at COMMIT: E:23503 | Z:I -- ended it, rolled back. Inside the error callback, the
// ReadyForQuery not read yet, the status is the one before (in a block, nothing failed); after it, the
// server's word.
TEST(PgsqlStartupError, AnErrorOfAStatementThatWouldEndTheBlockLeavesTheStatusToItsReadyForQuery) {
    for (const bool ran : {false, true}) {
        SCOPED_TRACE(ran ? "the COMMIT ran and failed: Z:I" : "the COMMIT did not run: Z:E");
        TxSession s([ran](std::string const &text, int) {
            Wish w;
            if (text.rfind("COMMIT", 0) == 0) {
                w.force_error_code = ran ? "23503" : "42601";
                w.error_ends_block = ran;
                w.split            = true;
            }
            return w;
        });
        bool      in_txn = false, last_failed = true, told = false;
        ASSERT_TRUE(s.db.execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error).await());
        s.db.execute(ran ? "COMMIT" : "COMMIT garbage", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
            in_txn      = s.db.in_transaction();
            last_failed = s.db.last_transaction_failed();
            told        = true;
        });
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return told; }, 5s));
        s.backend.release();
        (void) s.db.await();
        EXPECT_TRUE(in_txn) << "inside the error callback, the block was read as over: the server had not said it";
        EXPECT_FALSE(last_failed) << "inside the error callback, the block was read as ended, failed";
        if (ran) {
            EXPECT_FALSE(s.db.in_transaction()) << "after Z:I";
            EXPECT_TRUE(s.db.last_transaction_failed()) << "after Z:I: the block the COMMIT ended had failed";
        } else {
            EXPECT_TRUE(s.db.in_failed_transaction()) << "after Z:E";
            EXPECT_FALSE(s.db.last_transaction_failed());
            (void) s.db.execute("ROLLBACK", qb::pg::discard_query, qb::pg::discard_error).await();
        }
    }
}

// A statement queued on a kept SAVEPOINT -- a savepoint whose callback threw, its ROLLBACK TO in flight -- is told its
// savepoint was rolled back, never that the block "has ended, rolled back": the block goes on and
// commits what it did.
TEST(PgsqlStartupError, AStatementQueuedOnAKeptSavepointIsToldTheSavepointWasRolledBack) {
    TxSession                    s([](std::string const &text, int) {
        Wish w;
        w.hold = text.rfind("ROLLBACK TO", 0) == 0;
        return w;
    });
    qb::pg::detail::Transaction *sp = nullptr;
    std::string                  told;
    s.db.begin(
        [&sp](qb::pg::detail::Transaction &block) {
            block.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error);
            block.savepoint(
                "sp1",
                [&sp](qb::pg::detail::Transaction &inner) {
                    sp = &inner;
                    throw std::runtime_error("the sp callback threw");
                },
                qb::pg::discard_error);
            block.execute(insert(3), qb::pg::discard_query, qb::pg::discard_error);
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("ROLLBACK TO") != std::string::npos; }, 5s));
    ASSERT_NE(sp, nullptr);
    sp->execute(insert(7), qb::pg::discard_query, [&told](qb::pg::error::db_error const &e) { told = e.what(); });
    s.backend.release();
    auto              st   = s.db.await();
    const std::string read = s.backend.read();
    EXPECT_TRUE(st) << shown(st);
    ASSERT_GE(read.size(), 6u);
    EXPECT_EQ(read.substr(read.size() - 6), "COMMIT") << "the premise: the block went on and committed -- " << read;
    EXPECT_NE(read.find("INSERT INTO T VALUES (3)"), std::string::npos) << read; // the responder reads upper case
    EXPECT_EQ(read.find("INSERT INTO T VALUES (7)"), std::string::npos) << "the statement queued on the kept savepoint was sent: " << read;
    EXPECT_EQ(told, "not sent: the savepoint it was queued in was rolled back -- the sp callback threw");
}

// START TRANSACTION starts a block for the client's own reading as BEGIN does -- PostgreSQL 18.7 answers its own tag,
// C:START TRANSACTION: last_transaction_failed() is cleared by it, and an ERROR later in the same
// string is read at that ERROR -- the block failed (Z:E) --, not one message late.
TEST(PgsqlStartupError, StartTransactionStartsABlockForTheClientsReading) {
    TxSession s;
    ASSERT_TRUE(s.db.execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error).await());
    (void) s.db.execute(kBad, qb::pg::discard_query, qb::pg::discard_error).await();
    (void) s.db.execute("COMMIT", qb::pg::discard_query, qb::pg::discard_error).await();
    ASSERT_TRUE(s.db.last_transaction_failed()) << "the premise: a COMMIT answered ROLLBACK";
    ASSERT_TRUE(s.db.execute("START TRANSACTION", qb::pg::discard_query, qb::pg::discard_error).await());
    EXPECT_FALSE(s.db.last_transaction_failed()) << "START TRANSACTION did not clear the failed block's mark";
    EXPECT_TRUE(s.db.in_transaction());
    (void) s.db.execute("ROLLBACK", qb::pg::discard_query, qb::pg::discard_error).await();
    bool failed_at_error = false, told = false;
    s.db.execute(std::string{"START TRANSACTION; "} + kBad, qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        failed_at_error = s.db.in_failed_transaction();
        told            = true;
    });
    (void) s.db.await();
    EXPECT_TRUE(told);
    EXPECT_TRUE(failed_at_error) << "the ERROR after START TRANSACTION in one string was read one message late";
    EXPECT_TRUE(s.db.in_failed_transaction());
    (void) s.db.execute("ROLLBACK", qb::pg::discard_query, qb::pg::discard_error).await();
}

#ifdef QB_HAS_SSL
// channel_binding, on libpq's model: every cell of {disable, prefer, require} x {the server
// offers SCRAM-SHA-256-PLUS and SCRAM-SHA-256, SCRAM-SHA-256 alone, -PLUS alone, a cleartext password, MD5, trust} x
// {TLS with an end-point hash, TLS without one (an Ed25519 certificate), a cleartext link}: what the client answers --
// the SASL mechanism and its gs2 header, the password --, or the refusal, before which NOTHING was answered (the
// backend received no password message, no SASL response); on a cleartext link channel_binding=require is refused
// before anything is sent (the backend never sees a connection), and SCRAM-SHA-256-PLUS offered there is refused whatever
// else is offered (libpq's rule; 3.3.0 answered `n,,` beside SCRAM-SHA-256).
TEST(PgsqlStartupError, ChannelBindingEveryCell) {
    struct Expect {
        std::string mechanism, gs2, refused; ///< refused: a fragment of the error, empty when the client answers
        bool        ready  = false;          ///< trust: the session comes up
        bool        nobody = false;          ///< refused before connecting
    };
    auto expected = [](std::string const &cb, Ask ask, Link link) -> Expect {
        const bool tls = link != Link::cleartext, hash = link == Link::tls_with_hash;
        if (!tls && cb == "require")
            return {"", "", "channel_binding=require, and this connection is not TLS", false, true};
        if (ask == Ask::trust)
            return cb == "require" ? Expect{"", "", "channel_binding=require: the server authenticated the client without channel binding"}
                                   : Expect{"", "", "", true};
        if (ask == Ask::cleartext || ask == Ask::md5)
            return cb == "require"
                       ? Expect{"", "", std::string{"channel_binding=require: the server asked for "} + (ask == Ask::md5 ? "md5" : "password")}
                       : Expect{};
        const bool plus = ask != Ask::sasl_plain, plain = ask != Ask::sasl_plus;
        if (!tls && plus) // libpq's rule: -PLUS offered on a link that is not TLS, whatever else is offered
            return {"", "", "the server offers SCRAM-SHA-256-PLUS on a connection that is not TLS"};
        if (cb == "disable")
            return plain ? Expect{"SCRAM-SHA-256", "n,,", ""}
                         : Expect{"", "", "channel_binding=disable: the server offers only SCRAM-SHA-256-PLUS"};
        if (cb == "require") {
            if (plus && hash)
                return {"SCRAM-SHA-256-PLUS", "p=tls-server-end-point,,", ""};
            return {
                "", "",
                plus ? "channel_binding=require: the server offers SCRAM-SHA-256-PLUS, which needs the TLS end-point hash"
                     : "channel_binding=require: the server offers SCRAM-SHA-256, and the session needs SCRAM-SHA-256-PLUS"
            };
        }
        if (!tls)
            return {"SCRAM-SHA-256", "n,,", ""};
        if (plus)
            return hash ? Expect{"SCRAM-SHA-256-PLUS", "p=tls-server-end-point,,", ""} : Expect{"", "", "which needs the TLS end-point hash"};
        return {"SCRAM-SHA-256", "y,,", ""};
    };
    for (std::string const cb : {"disable", "prefer", "require"})
        for (const Link link : {Link::tls_with_hash, Link::tls_without_hash, Link::cleartext})
            for (const Ask ask : {Ask::sasl_plus_and_plain, Ask::sasl_plain, Ask::sasl_plus, Ask::cleartext, Ask::md5, Ask::trust}) {
                if (link == Link::cleartext && cb == "require" && ask != Ask::sasl_plus_and_plain)
                    continue; // one cell says it: refused before anything is sent, whatever the server would ask
                SCOPED_TRACE("channel_binding=" + cb + ", ask " + std::to_string(static_cast<int>(ask)) + ", link "
                             + std::to_string(static_cast<int>(link)));
                const auto e = expected(cb, ask, link);
                const auto c = auth_cell(link, ask, cb, "");
                ASSERT_TRUE(c.listening) << "this OpenSSL did not take the certificate the test made";
                if (e.nobody) {
                    EXPECT_FALSE(c.backend_connected) << "something was sent before the refusal";
                    EXPECT_EQ(c.down, qb::io::down_reason::handshake_refused);
                    EXPECT_NE(c.error.find(e.refused), std::string::npos) << c.error;
                    continue;
                }
                if (!e.refused.empty()) {
                    EXPECT_FALSE(c.connected);
                    EXPECT_EQ(c.down, qb::io::down_reason::handshake_refused) << "a refusal is terminal, never retried";
                    EXPECT_FALSE(c.answered) << "answered before the refusal: " << c.mechanism << " " << c.gs2 << c.password;
                    EXPECT_NE(c.error.find(e.refused), std::string::npos) << c.error;
                } else if (e.ready) {
                    EXPECT_TRUE(c.connected) << c.error;
                } else if (ask == Ask::cleartext) {
                    EXPECT_EQ(c.password, "secret-pw");
                } else if (ask == Ask::md5) {
                    EXPECT_EQ(c.password.rfind("md5", 0), 0u) << c.password;
                } else {
                    EXPECT_EQ(c.mechanism, e.mechanism);
                    EXPECT_EQ(c.gs2, e.gs2);
                }
            }
}

// require_auth, on libpq's model: a list of the methods the client accepts, or of their
// negations, against each request -- a request outside it is refused BEFORE the client answers it (no password message,
// no SASL response reached the backend); the trust server is `none`. Invalid values are refused at connect(), before
// anything is sent, naming the option and the value: an unknown method, a mixed list, a repeated method, and an unknown
// channel_binding value.
TEST(PgsqlStartupError, RequireAuthAgainstEachRequest) {
    struct Row {
        char const *list;
        Ask         ask;
        bool        accepted;
    };
    for (auto const &row :
         {Row{"password", Ask::cleartext, true}, Row{"password", Ask::md5, false}, Row{"password", Ask::sasl_plain, false},
          Row{"password", Ask::trust, false}, Row{"md5", Ask::md5, true}, Row{"md5", Ask::cleartext, false},
          Row{"scram-sha-256", Ask::sasl_plus_and_plain, true}, Row{"scram-sha-256", Ask::cleartext, false}, Row{"none", Ask::trust, true},
          Row{"none", Ask::cleartext, false}, Row{"!password", Ask::cleartext, false}, Row{"!password", Ask::md5, true},
          Row{"!password", Ask::trust, true}, Row{"!none", Ask::trust, false}, Row{"!none", Ask::cleartext, true},
          Row{"password,md5", Ask::md5, true}, Row{"password, md5", Ask::cleartext, true}, Row{"password,md5", Ask::sasl_plain, false},
          Row{"scram-sha-256,none", Ask::trust, true}}) {
        SCOPED_TRACE(std::string{"require_auth="} + row.list + ", ask " + std::to_string(static_cast<int>(row.ask)));
        const auto c = auth_cell(Link::tls_with_hash, row.ask, "prefer", row.list);
        ASSERT_TRUE(c.listening);
        if (row.accepted) {
            EXPECT_TRUE(c.answered || c.connected) << c.error;
        } else {
            EXPECT_FALSE(c.answered) << "answered before the refusal: " << c.mechanism << c.password;
            EXPECT_FALSE(c.connected);
            EXPECT_EQ(c.down, qb::io::down_reason::handshake_refused);
            EXPECT_NE(c.error.find(std::string{"require_auth="} + row.list), std::string::npos) << c.error;
        }
    }
    // oauth, libpq's name for a server that asks for an OAuth bearer token (SASL OAUTHBEARER): refused by require_auth
    // under a positive list without it; allowed by the list, refused all the same -- this client cannot answer it; a SCRAM
    // request is refused under `oauth`, answered under `!oauth`.
    {
        const auto c = auth_cell(Link::tls_with_hash, Ask::sasl_oauth, "prefer", "scram-sha-256");
        EXPECT_FALSE(c.answered);
        EXPECT_EQ(c.down, qb::io::down_reason::handshake_refused);
        EXPECT_NE(c.error.find("require_auth=scram-sha-256: the server asked for oauth (SASL OAUTHBEARER) authentication"), std::string::npos)
            << c.error;
        const auto d = auth_cell(Link::tls_with_hash, Ask::sasl_oauth, "prefer", "oauth");
        EXPECT_FALSE(d.answered);
        EXPECT_EQ(d.down, qb::io::down_reason::handshake_refused);
        EXPECT_NE(d.error.find("OAUTHBEARER"), std::string::npos) << d.error;
        EXPECT_NE(d.error.find("which this client does not implement"), std::string::npos) << d.error;
        const auto e = auth_cell(Link::tls_with_hash, Ask::sasl_plain, "prefer", "oauth");
        EXPECT_FALSE(e.answered);
        EXPECT_NE(e.error.find("require_auth=oauth: the server asked for scram-sha-256"), std::string::npos) << e.error;
        const auto f = auth_cell(Link::tls_with_hash, Ask::sasl_plain, "prefer", "!oauth");
        EXPECT_TRUE(f.answered) << f.error;
        EXPECT_EQ(f.mechanism, "SCRAM-SHA-256");
    }
    // "The authentication handshake is not fully completed": an AuthenticationOk at the client's first SCRAM message, no
    // final message -- refused under require_auth=scram-sha-256, as under every setting (the mutual-auth gate).
    for (const char *list : {"scram-sha-256", ""}) {
        SCOPED_TRACE(std::string{"an unfinished SCRAM exchange, require_auth="} + list);
        const auto c = auth_cell(Link::tls_with_hash, Ask::sasl_then_ok, "prefer", list);
        EXPECT_TRUE(c.answered) << "the precondition: the client sent its first SCRAM message";
        EXPECT_FALSE(c.connected);
        EXPECT_EQ(c.down, qb::io::down_reason::handshake_refused);
        EXPECT_NE(c.error.find("AuthenticationOk without a verified SCRAM server signature"), std::string::npos) << c.error;
    }
    struct Invalid {
        Cb          channel_binding;
        char const *require_auth, *named;
    };
    for (auto const &bad :
         {Invalid{"prefer", "kerberos", "invalid require_auth method: \"kerberos\""},
          Invalid{"prefer", "password,!md5", "negative and positive methods cannot be mixed"},
          Invalid{"prefer", "md5,md5", "the method \"md5\" is named more than once"},
          Invalid{static_cast<qb::pg::channel_binding_mode>(7), "", "invalid channel_binding value: 7"}}) {
        SCOPED_TRACE(std::string{"channel_binding="} + std::to_string(static_cast<int>(bad.channel_binding.mode))
                     + ", require_auth=" + bad.require_auth);
        const auto c = auth_cell(Link::cleartext, Ask::cleartext, bad.channel_binding, bad.require_auth);
        ASSERT_TRUE(c.listening);
        EXPECT_FALSE(c.backend_connected) << "something was sent before the refusal";
        EXPECT_FALSE(c.connected);
        EXPECT_EQ(c.down, qb::io::down_reason::handshake_refused);
        EXPECT_NE(c.error.find(bad.named), std::string::npos) << c.error;
    }
}

// Each connect form's argument defines the options of THAT connection, a conninfo string's model:
// on one database, after connect(options) with require_auth=scram-sha-256 -- a cleartext request refused, nothing
// sent --, a DSN without the parameters connects with the defaults (the password is answered) and the same DSN with them
// refuses and sends nothing; the same for the adoption; and the forms with options an adoption and a run did not have --
// connect(options, raw_io), connect_with_retry(options, policy) -- require what they are given, without a DSN. Each form
// with options follows a row that left the defaults stored, so that a form that stored nothing reads the defaults.
TEST(PgsqlStartupError, EachConnectFormDefinesItsConnectionsOptions) {
    enum class Form { options, dsn, dsn_with_parameters, adopted_dsn, adopted_dsn_with_parameters, adopted_options, run, run_dsn };
    struct Row {
        Form        form;
        char const *name;
        bool        answered;
    };
    qb::pg::tcp::database db;
    for (auto const &row :
         {Row{Form::options, "connect(options), require_auth=scram-sha-256", false}, Row{Form::dsn, "connect(dsn)", true},
          Row{Form::dsn_with_parameters, "connect(dsn?require_auth=scram-sha-256)", false},
          Row{Form::adopted_dsn_with_parameters, "connect(dsn?require_auth=scram-sha-256, raw_io)", false},
          Row{Form::adopted_dsn, "connect(dsn, raw_io)", true}, Row{Form::adopted_options, "connect(options, raw_io)", false},
          Row{Form::dsn, "connect(dsn), again", true}, Row{Form::run, "connect_with_retry(options, policy)", false},
          Row{Form::dsn, "connect(dsn), once more", true},
          Row{Form::run_dsn, "connect_with_retry(dsn?require_auth=scram-sha-256, policy)", false}}) {
        SCOPED_TRACE(row.name);
        AuthBackend backend(Ask::cleartext, std::nullopt);
        ASSERT_TRUE(backend.listening());
        const std::string plain   = "tcp://test:secret-pw@127.0.0.1:" + std::to_string(backend.port()) + "[test]";
        const std::string with    = plain + "?require_auth=scram-sha-256";
        auto              options = qb::pg::connection_options::parse(plain);
        options.require_auth      = "scram-sha-256";
        auto adopt                = [&backend] {
            qb::io::tcp::socket raw;
            EXPECT_EQ(raw.connect_v4("127.0.0.1", backend.port()), 0);
            return raw;
        };
        const auto policy = qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false);
        bool       up     = true;
        switch (row.form) {
            case Form::options:
                up = qb::io::async::run_sync(db.connect(options));
                break;
            case Form::dsn:
                up = qb::io::async::run_sync(db.connect(plain));
                break;
            case Form::dsn_with_parameters:
                up = qb::io::async::run_sync(db.connect(with));
                break;
            case Form::adopted_dsn:
                up = qb::io::async::run_sync(db.connect(plain, adopt()));
                break;
            case Form::adopted_dsn_with_parameters:
                up = qb::io::async::run_sync(db.connect(with, adopt()));
                break;
            case Form::adopted_options:
                up = qb::io::async::run_sync(db.connect(options, adopt()));
                break;
            case Form::run:
                up = qb::io::async::run_sync(db.connect_with_retry(options, policy));
                break;
            case Form::run_dsn:
                up = qb::io::async::run_sync(db.connect_with_retry(with, policy));
                break;
        }
        const std::string error = db.error().what();
        db.disconnect();
        (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s);
        backend.join();
        EXPECT_FALSE(up) << "the backend closes after a password: never ready";
        EXPECT_EQ(backend.answered.load(), row.answered) << error;
        if (row.answered) {
            EXPECT_EQ(backend.password, "secret-pw");
        } else {
            EXPECT_NE(error.find("require_auth=scram-sha-256"), std::string::npos) << error;
        }
    }
}

// connect() with options on a READY connection answers true only when the session was made under equal options; else
// false at once, the session left as it is -- never a silent true (3.3.0 answered true, `ssl_verify`
// included). The forms without options answer true, as before.
TEST(PgsqlStartupError, ConnectOnAReadySessionAnswersTrueOnlyUnderEqualOptions) {
    AuthBackend backend(Ask::trust, std::nullopt);
    ASSERT_TRUE(backend.listening());
    const std::string     dsn     = "tcp://test:secret-pw@127.0.0.1:" + std::to_string(backend.port()) + "[test]";
    const auto            options = qb::pg::connection_options::parse(dsn);
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(options))) << db.error().what();
    EXPECT_TRUE(qb::io::async::run_sync(db.connect(options))) << "equal options";
    EXPECT_TRUE(qb::io::async::run_sync(db.connect(dsn))) << "the same DSN";
    EXPECT_TRUE(qb::io::async::run_sync(db.connect())) << "no options: the session's";
    EXPECT_TRUE(qb::io::async::run_sync(db.connect_with_retry(options, qb::pg::RetryPolicy{}))) << "equal options, a run";
    auto other         = options;
    other.require_auth = "password";
    EXPECT_FALSE(qb::io::async::run_sync(db.connect(other))) << "require_auth differs";
    other            = options;
    other.ssl_verify = qb::pg::ssl_verify_mode::full;
    EXPECT_FALSE(qb::io::async::run_sync(db.connect(other))) << "ssl_verify differs";
    EXPECT_FALSE(qb::io::async::run_sync(db.connect(dsn + "?channel_binding=disable"))) << "channel_binding differs";
    EXPECT_FALSE(qb::io::async::run_sync(db.connect_with_retry(other, qb::pg::RetryPolicy{}))) << "ssl_verify differs, a run";
    EXPECT_EQ(db.state(), qb::io::connection_state::ready) << "a refused connect() left the session as it was";
    db.disconnect();
    (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s);
    backend.join();
}

// A connect form given a string it refuses answers false at once, never throwing: on a connection that is not ready,
// error() names the refusal; on a READY one the session and error() are left as they are -- error() is that session's
// word -- and the refusal is logged; connection_options::parse() on the same string says why, throwing. Every form that
// takes a string: connect(dsn), connect(dsn, raw_io), connect_with_retry(dsn, policy) (Huly QB-1283).
TEST(PgsqlStartupError, AConnectFormAnswersFalseForAStringItRefuses) {
    const std::string bad_tail = "?bogus=1";
    {
        SCOPED_TRACE("not ready");
        TxResponder backend;
        ASSERT_TRUE(backend.listening());
        const std::string     bad = backend.dsn() + bad_tail;
        qb::pg::tcp::database db;
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(bad)));
        EXPECT_NE(std::string{db.error().what()}.find("unknown parameter \"bogus\""), std::string::npos) << db.error().what();
        EXPECT_FALSE(qb::io::async::run_sync(db.connect_with_retry("tcp://u:p@127.0.0.1:1?channel_binding=require", qb::pg::RetryPolicy{})));
        EXPECT_NE(std::string{db.error().what()}.find("a '?' list in the host and port"), std::string::npos) << db.error().what();
        qb::io::tcp::socket raw;
        ASSERT_EQ(raw.connect_v4("127.0.0.1", static_cast<std::uint16_t>(std::stoi(backend.dsn().substr(backend.dsn().rfind(':') + 1)))), 0);
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(bad, std::move(raw))));
        EXPECT_NE(std::string{db.error().what()}.find("unknown parameter \"bogus\""), std::string::npos) << db.error().what();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s)) << "the transport it was given was not closed";
        backend.join();
        EXPECT_EQ(backend.queries(), 0);
    }
    {
        SCOPED_TRACE("ready");
        TxSession         s;
        const std::string bad    = s.backend.dsn() + bad_tail;
        const std::string before = s.db.error().what();
        EXPECT_FALSE(qb::io::async::run_sync(s.db.connect(bad)));
        EXPECT_FALSE(qb::io::async::run_sync(s.db.connect_with_retry(bad, qb::pg::RetryPolicy{})));
        qb::io::tcp::socket raw;
        ASSERT_EQ(raw.connect_v4("127.0.0.1", static_cast<std::uint16_t>(std::stoi(s.backend.dsn().substr(s.backend.dsn().rfind(':') + 1)))),
                  0);
        EXPECT_FALSE(qb::io::async::run_sync(s.db.connect(bad, std::move(raw))));
        EXPECT_EQ(s.db.state(), qb::io::connection_state::ready);
        EXPECT_EQ(std::string{s.db.error().what()}, before) << "a refused connect wrote the ready session's error()";
        auto empty = s.db.await();
        EXPECT_TRUE(static_cast<bool>(empty)) << "the next empty await() reported something new: " << empty.error().what();
        EXPECT_TRUE(static_cast<bool>(qb::io::async::run_sync(s.db.execute(insert(1))))) << "the session no longer answers";
    }
    EXPECT_THROW((void) qb::pg::connection_options::parse("tcp://u:p@h:5432[db]" + bad_tail), std::runtime_error) << "parse() says why";
}

// connect() with options decides at its call what its awaiter answers: called while another connect's handshake is in
// progress -- its options cannot be applied -- it answers false, even when it is awaited after that handshake made the
// session ready under the other options (Huly QB-1283).
TEST(PgsqlStartupError, ConnectDecidesAtItsCallWhatItsAwaiterAnswers) {
    Backend backend({{until_released(), say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    bool                  first = false, first_done = false;
    qb::io::async::coro_scheduler().spawn([](qb::pg::tcp::database &d, std::string dsn, bool &ok, bool &fin) -> qb::io::async::task<void> {
        ok  = co_await d.connect(dsn);
        fin = true;
    }(db, backend.dsn(), first, first_done));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.startups() == 1; }, 5s));
    auto other         = qb::pg::connection_options::parse(backend.dsn());
    other.require_auth = "none";
    auto later         = db.connect(other); // the handshake under the first call's options is in progress
    backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&first_done] { return first_done; }, 5s));
    ASSERT_TRUE(first) << db.error().what();
    EXPECT_FALSE(qb::io::async::run_sync(std::move(later)))
        << "a session made under other options answered a call that could not apply its own";
    db.disconnect();
    (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s);
    backend.join();
    // Made on a connection that is idle, its options replaced by another call before it is awaited: it answers its own
    // attempt -- none, the session the other call made is not its own --, false.
    TxResponder           second;
    qb::pg::tcp::database idle;
    auto                  mine = idle.connect(second.dsn());
    auto                  next = qb::pg::connection_options::parse(second.dsn());
    next.require_auth          = "none";
    ASSERT_TRUE(qb::io::async::run_sync(idle.connect(next))) << idle.error().what();
    EXPECT_FALSE(qb::io::async::run_sync(std::move(mine))) << "a call answered by a session made under the options of another";
    idle.disconnect();
    (void) qb::pg::test::pump_until([&second] { return second.ended(); }, 5s);
    second.join();
}

// "Equal options" compares require_auth as the list it parses to: order and blanks do not make two lists (Huly QB-1283).
TEST(PgsqlStartupError, EqualOptionsCompareRequireAuthAsTheListItParsesTo) {
    TxResponder backend;
    ASSERT_TRUE(backend.listening());
    auto options         = qb::pg::connection_options::parse(backend.dsn());
    options.require_auth = "none, password";
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(options))) << db.error().what();
    for (char const *same : {"password,none", " password , none ", "none,password"}) {
        options.require_auth = same;
        EXPECT_TRUE(qb::io::async::run_sync(db.connect(options))) << same;
    }
    options.require_auth = "password";
    EXPECT_FALSE(qb::io::async::run_sync(db.connect(options))) << "a list that parses to other methods";
    db.disconnect();
    (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s);
    backend.join();
}

namespace startup_error_test {

/// Every connect form given `options` -- and `dsn`, when there is one --, awaited in one coroutine on a ready connection:
/// the forms that answered false, or "".
qb::io::async::task<std::string>
refusing_forms(qb::pg::tcp::database &db, qb::pg::connection_options options, std::string dsn) {
    std::string refused;
    const auto  told = [&refused](char const *form, bool up) {
        refused += up ? "" : std::string(form) + "; ";
    };
    bool up = co_await db.connect(options);
    told("connect(options)", up);
    up = co_await db.connect_with_retry(options, qb::pg::RetryPolicy{});
    told("connect_with_retry(options)", up);
    if (!dsn.empty()) {
        up = co_await db.connect(dsn);
        told("connect(dsn)", up);
        up = co_await db.connect_with_retry(dsn, qb::pg::RetryPolicy{});
        told("connect_with_retry(dsn)", up);
    }
    up = co_await db.connect();
    told("connect()", up);
    co_return refused;
}

/// Whether the connection's link has TCP keepalive on with `interval` seconds between probes -- off when 0.
testing::AssertionResult
link_keepalive_is(qb::pg::tcp::database &db, int interval) {
    const auto link = db.transport().native_handle();
    int        on = 0, seconds = interval;
    if (qb::io::socket::get_optval(link, SOL_SOCKET, SO_KEEPALIVE, on) != 0)
        return testing::AssertionFailure() << "SO_KEEPALIVE could not be read";
#ifdef TCP_KEEPINTVL
    if (interval != 0 && qb::io::socket::get_optval(link, IPPROTO_TCP, TCP_KEEPINTVL, seconds) != 0)
        return testing::AssertionFailure() << "TCP_KEEPINTVL could not be read";
#endif
    if ((on != 0) == (interval != 0) && seconds == interval)
        return testing::AssertionSuccess();
    return testing::AssertionFailure() << "keepalive " << (on != 0 ? "on" : "off") << ", interval " << seconds << ", expected " << interval;
}

/// connection_options' fields, every one, in their order: a field added to the struct does not compile here until it is
/// named, and EveryFieldOfTheOptionsButTheAliasCounts then fails until connect() on a ready connection compares it.
auto
fields_of(qb::pg::connection_options &options) {
    auto &[alias, schema, uri, database, user, password, connect_timeout, ssl_verify, ssl_root_cert, ssl_cert, ssl_key, keepalive_interval,
           keepalive_probes, keepalive_idle, channel_binding, require_auth] = options;
    return std::tie(alias, schema, uri, database, user, password, connect_timeout, ssl_verify, ssl_root_cert, ssl_cert, ssl_key,
                    keepalive_interval, keepalive_probes, keepalive_idle, channel_binding, require_auth);
}

/// Another value of a field.
template <typename Field>
void
change(Field &field) {
    if constexpr (std::is_base_of_v<std::string, Field>)
        field += "x";
    else if constexpr (std::is_same_v<Field, qb::duration>)
        field += 1s;
    else if constexpr (std::is_same_v<Field, qb::pg::ssl_verify_mode>)
        field = qb::pg::ssl_verify_mode::full;
    else if constexpr (std::is_same_v<Field, qb::pg::channel_binding_mode>)
        field = qb::pg::channel_binding_mode::disable;
    else
        ++field;
}

} // namespace startup_error_test

// A program that calls connect() on a ready connection with the options of its last connect is answered true, as in
// 3.3.0, whatever enable_keepalive() set, or cleared, and whatever reconnection ran in between: the options compared are
// those that connect was given, whichever form gave them. The control: another password is still refused (Huly QB-1283).
TEST(PgsqlStartupError, TheLastConnectsOptionsStayEqualWhateverKeepaliveIsSetSince) {
    enum class Made { constructor, dsn, options, run_dsn, run_options, adopted_dsn, adopted_options };
    struct Row {
        char const *name;
        Made        made;
        bool        own; ///< its options carry a keepalive of their own
    };
    for (const Row row :
         {Row{"the constructor's string, connect()", Made::constructor, false}, Row{"connect(dsn)", Made::dsn, false},
          Row{"connect(options)", Made::options, true}, Row{"connect_with_retry(dsn)", Made::run_dsn, false},
          Row{"connect_with_retry(options)", Made::run_options, true}, Row{"connect(dsn, raw_io)", Made::adopted_dsn, false},
          Row{"connect(options, raw_io)", Made::adopted_options, true}}) {
        SCOPED_TRACE(row.name);
        Backend backend({{say(authentication_ok()), say(ready_for_query()), until_released()}, kHeldSession});
        ASSERT_TRUE(backend.listening());
        auto options = qb::pg::connection_options::parse(backend.dsn());
        if (row.own) {
            options.keepalive_interval = 7;
            options.keepalive_idle     = 30;
            options.keepalive_probes   = 5;
        }
        const std::string   dsn = row.own ? std::string{} : backend.dsn(); // a string carries no keepalive
        qb::io::tcp::socket raw;
        if (row.made == Made::adopted_dsn || row.made == Made::adopted_options) {
            ASSERT_EQ(raw.connect_v4("127.0.0.1", backend.port()), 0);
        }
        const auto db =
            row.made == Made::constructor ? std::make_unique<qb::pg::tcp::database>(dsn) : std::make_unique<qb::pg::tcp::database>();
        const auto once = qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false);
        db->enable_auto_reconnect(once);
        bool up = false;
        switch (row.made) {
            case Made::constructor:
                up = qb::io::async::run_sync(db->connect());
                break;
            case Made::dsn:
                up = qb::io::async::run_sync(db->connect(dsn));
                break;
            case Made::options:
                up = qb::io::async::run_sync(db->connect(options));
                break;
            case Made::run_dsn:
                up = qb::io::async::run_sync(db->connect_with_retry(dsn, once));
                break;
            case Made::run_options:
                up = qb::io::async::run_sync(db->connect_with_retry(options, once));
                break;
            case Made::adopted_dsn:
                up = qb::io::async::run_sync(db->connect(dsn, std::move(raw)));
                break;
            case Made::adopted_options:
                up = qb::io::async::run_sync(db->connect(options, std::move(raw)));
                break;
        }
        ASSERT_TRUE(up) << db->error().what();
        const auto refusing = [&] {
            return qb::io::async::run_sync(refusing_forms(*db, options, dsn));
        };
        EXPECT_EQ(refusing(), "") << "as connected";
        EXPECT_TRUE(link_keepalive_is(*db, row.own ? 7 : 0));
        db->enable_keepalive(10, 20, 4);
        EXPECT_EQ(refusing(), "") << "after enable_keepalive(10, 20, 4)";
        EXPECT_TRUE(link_keepalive_is(*db, 10));
        db->enable_keepalive(0);
        EXPECT_EQ(refusing(), "") << "after enable_keepalive(0)";
        db->enable_keepalive(10, 20, 4);
        backend.release(); // the link goes; the run makes another
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return backend.startups() == 2 && db->is_connected(); }, kAnswerWait)) << "no reconnection";
        EXPECT_EQ(refusing(), "") << "after enable_keepalive(10, 20, 4) and a reconnection";
        EXPECT_TRUE(link_keepalive_is(*db, 10)) << "the keepalive asked for did not reach the next link";
        auto other = options;
        other.password += "x";
        EXPECT_FALSE(qb::io::async::run_sync(db->connect(other))) << "options that differ were taken for the last connect's";
        EXPECT_TRUE(db->is_connected());
        db->disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, kAnswerWait));
        backend.join();
        EXPECT_TRUE(backend.scripted());
        EXPECT_EQ(backend.startups(), 2) << "a call on the ready connection dialled";
    }
}

// Every field of the options but the alias, a label, makes connect() on a ready connection answer false when it alone
// differs from the last connect's, before and after enable_keepalive(): a field added to connection_options is not
// forgotten there (fields_of()) (Huly QB-1283).
TEST(PgsqlStartupError, EveryFieldOfTheOptionsButTheAliasCounts) {
    TxSession s;
    auto      options = qb::pg::connection_options::parse(s.backend.dsn());
    for (const bool enabled : {false, true}) {
        if (enabled)
            s.db.enable_keepalive(10, 20, 4);
        const auto counts = [&](auto &field, std::size_t place) {
            SCOPED_TRACE("field " + std::to_string(place) + " of connection_options" + (enabled ? ", after enable_keepalive()" : ""));
            const auto kept = field;
            change(field);
            EXPECT_EQ(qb::io::async::run_sync(s.db.connect(options)), place == 0) << "connect(options)";
            EXPECT_EQ(qb::io::async::run_sync(s.db.connect_with_retry(options, qb::pg::RetryPolicy{})), place == 0)
                << "connect_with_retry(options)";
            field = kept;
        };
        std::apply(
            [&counts](auto &...field) {
                std::size_t place = 0; // the alias first
                (counts(field, place++), ...);
            },
            fields_of(options));
        EXPECT_TRUE(qb::io::async::run_sync(s.db.connect(options))) << "the options as they were given";
    }
    EXPECT_EQ(s.db.state(), qb::io::connection_state::ready);
}

// Options that carry the keepalive enable_keepalive() set are the connection's as it runs: true, as in 3.3.0. Carried in
// part, beside another difference, or once it is no longer set, they differ (Huly QB-1283).
TEST(PgsqlStartupError, OptionsThatCarryTheKeepaliveSetSinceAreEqual) {
    TxSession  s;
    const auto given           = qb::pg::connection_options::parse(s.backend.dsn());
    auto       carried         = given;
    carried.keepalive_interval = 10;
    carried.keepalive_idle     = 20;
    carried.keepalive_probes   = 4;
    const auto answered        = [&s](qb::pg::connection_options const &options) {
        const bool up  = qb::io::async::run_sync(s.db.connect(options));
        const bool run = qb::io::async::run_sync(s.db.connect_with_retry(options, qb::pg::RetryPolicy{}));
        EXPECT_EQ(up, run) << "connect() and connect_with_retry() answer differently";
        return up;
    };
    EXPECT_FALSE(answered(carried)) << "before enable_keepalive()";
    s.db.enable_keepalive(10, 20, 4);
    EXPECT_TRUE(answered(carried)) << "what enable_keepalive() set";
    EXPECT_TRUE(answered(given)) << "what the last connect was given";
    for (int qb::pg::connection_options::*const field :
         {&qb::pg::connection_options::keepalive_interval, &qb::pg::connection_options::keepalive_idle,
          &qb::pg::connection_options::keepalive_probes}) {
        auto part = carried;
        ++(part.*field);
        EXPECT_FALSE(answered(part)) << "one keepalive field is neither what was set nor what was given";
    }
    auto other = carried;
    other.password += "x";
    EXPECT_FALSE(answered(other)) << "the password differs";
    s.db.enable_keepalive(0);
    EXPECT_FALSE(answered(carried)) << "no longer what is set";
    EXPECT_TRUE(answered(given));
}

// The keepalive a program asked for last is every later link's, whichever form connects: enable_keepalive() holds over a
// connect given a string, which carries none, or options that carry none, as it does over connect(); options that carry
// one (an interval past 0) take its place, and theirs goes with them. 3.3.0 lost enable_keepalive()'s at every connect
// given a string or options (measured); the other rows are 3.3.0's (Huly QB-1283).
TEST(PgsqlStartupError, TheKeepaliveAskedForLastIsEveryLaterLinks) {
    Backend backend(std::vector<Script>(18, kHeldSession));
    ASSERT_TRUE(backend.listening());
    const std::string     dsn  = backend.dsn();
    const auto            none = qb::pg::connection_options::parse(dsn);
    const auto            once = qb::pg::RetryPolicy{}.with_max_attempts(1);
    qb::pg::tcp::database db{dsn};
    auto                  own = none;
    own.keepalive_interval    = 7;
    const auto raw            = [&backend] {
        qb::io::tcp::socket transport;
        EXPECT_EQ(transport.connect_v4("127.0.0.1", backend.port()), 0);
        return transport;
    };
    int        links = 0;
    const auto link  = [&](char const *how, auto &&connect, int interval) {
        SCOPED_TRACE(how);
        ASSERT_TRUE(qb::io::async::run_sync(connect())) << db.error().what();
        EXPECT_EQ(backend.startups(), ++links);
        EXPECT_TRUE(link_keepalive_is(db, interval));
        db.disconnect();
    };
    const auto enabled = [&](char const *how, auto &&connect, int interval) {
        db.enable_keepalive(10, 20, 4);
        link(how, connect, interval);
    };
    enabled("connect()", [&] { return db.connect(); }, 10);
    enabled("connect(timeout)", [&] { return db.connect(5s); }, 10);
    enabled("connect_with_retry(policy)", [&] { return db.connect_with_retry(once); }, 10);
    enabled("connect(dsn)", [&] { return db.connect(dsn); }, 10);
    enabled("connect(options)", [&] { return db.connect(none); }, 10);
    enabled("connect_with_retry(dsn)", [&] { return db.connect_with_retry(dsn, once); }, 10);
    enabled("connect_with_retry(options)", [&] { return db.connect_with_retry(none, once); }, 10);
    enabled("connect(dsn, raw_io)", [&] { return db.connect(dsn, raw()); }, 10);
    enabled("connect(options, raw_io)", [&] { return db.connect(none, raw()); }, 10);
    link("connect(dsn) once more", [&] { return db.connect(dsn); }, 10);
    link("connect(options with a keepalive)", [&] { return db.connect(own); }, 7);
    link("connect() after them", [&] { return db.connect(); }, 7);
    link("connect(dsn) after them", [&] { return db.connect(dsn); }, 0);
    enabled("connect_with_retry(options with a keepalive)", [&] { return db.connect_with_retry(own, once); }, 7);
    enabled("connect(options with a keepalive, raw_io)", [&] { return db.connect(own, raw()); }, 7);
    db.enable_keepalive(0);
    link("enable_keepalive(0), connect(dsn)", [&] { return db.connect(dsn); }, 0);
    link("connect(options with a keepalive) after enable_keepalive(0)", [&] { return db.connect(own); }, 7);
    link(
        "connect(options with a keepalive), enable_keepalive(), then awaited",
        [&] {
            auto called = db.connect(own); // the options are taken at the call: what is set after it is asked for last
            db.enable_keepalive(12);
            return called;
        },
        12);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, kAnswerWait));
    backend.join();
    EXPECT_TRUE(backend.scripted());
}

#ifndef _WIN32
// A Unix socket is dialled by either spelling of its scheme -- `socket`, the documents' own, which qb-io does not know and
// which connected nowhere through 3.3.0, and `unix` -- at every place the client dials: the first connection, cancel(),
// cancel_async() and the reconnection run. On the ready connection the two spellings of one path are equal options; another
// path is not. The path holds a `=` and two `:`, which are its own (Huly QB-1283).
TEST(PgsqlStartupError, AUnixSocketIsDialledByEitherSpellingOfItsScheme) {
    std::vector<std::uint8_t> key;
    qb::pg::test::fake::put_i32(key, 4242); // the pid and the secret a CancelRequest carries
    qb::pg::test::fake::put_i32(key, 77);
    for (std::string const scheme : {"unix", "socket"}) {
        SCOPED_TRACE(scheme);
        const auto opened = together({authentication_ok(), qb::pg::test::fake::backend_msg('K', key), ready_for_query()});
        UdsBackend backend({{say(opened), read_query()}, {}, {}, {say(opened), read_until_closed()}}, // a session, two cancels, a session
                           "-a=b:c:d.sock");
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false));
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn(scheme)))) << db.error().what();
        EXPECT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn("unix")))) << "the same path, spelled unix";
        EXPECT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn("socket")))) << "the same path, spelled socket";
        auto elsewhere = qb::pg::connection_options::parse(backend.dsn(scheme));
        elsewhere.uri += "x";
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(elsewhere))) << "another path";
        EXPECT_TRUE(db.cancel()) << "cancel() did not reach the socket";
        EXPECT_TRUE(qb::io::async::run_sync(db.cancel_async())) << "cancel_async() did not reach the socket";
        db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error); // read, then the link ends: the run dials again
        EXPECT_TRUE(qb::pg::test::pump_until([&] { return backend.startups() == 4 && db.is_connected(); }, kAnswerWait))
            << "the reconnection run did not reach the socket: " << backend.startups() << " connections, " << db.error().what();
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, kAnswerWait));
        backend.join();
    }
}
#endif // !_WIN32

// The two options are read per attempt, from the options that attempt was given: a request seen on one link does not make
// the next link's AuthenticationOk-alone a request (require_auth=password refuses the trust server after a link that asked
// for a cleartext password, on the same database); connect(dsn, raw_io) parses its DSN like connect(dsn), so a
// channel_binding=disable set before it is not kept: over a link that gives the hash, the adopted transport binds.
TEST(PgsqlStartupError, TheAuthenticationOptionsAreReadPerAttempt) {
    {
        qb::pg::tcp::ssl::database db;
        auto                       connect_to = [&db](AuthBackend &backend) {
            auto options = qb::pg::connection_options::parse("tcp://test:secret-pw@127.0.0.1:" + std::to_string(backend.port()) + "[test]");
            options.require_auth = "password";
            const bool ready     = qb::io::async::run_sync(db.connect(options));
            (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s);
            backend.join();
            return ready;
        };
        AuthBackend asks(Ask::cleartext, server_tls(EndPointHash::computable));
        ASSERT_TRUE(asks.listening());
        EXPECT_FALSE(connect_to(asks)) << "the backend closes after the password";
        EXPECT_EQ(asks.password, "secret-pw") << "require_auth=password let the cleartext request through";
        AuthBackend trusts(Ask::trust, server_tls(EndPointHash::computable));
        ASSERT_TRUE(trusts.listening());
        EXPECT_FALSE(connect_to(trusts)) << "the request of the previous link counted for this one";
        EXPECT_NE(std::string{db.error().what()}.find("require_auth=password: the server authenticated the client without asking"),
                  std::string::npos)
            << db.error().what();
        db.disconnect();
    }
    {
        qb::pg::tcp::ssl::database db;
        AuthBackend                first(Ask::sasl_plus_and_plain, server_tls(EndPointHash::computable));
        ASSERT_TRUE(first.listening());
        auto options = qb::pg::connection_options::parse("tcp://test:secret-pw@127.0.0.1:" + std::to_string(first.port()) + "[test]");
        options.channel_binding = qb::pg::channel_binding_mode::disable;
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(options)));
        (void) qb::pg::test::pump_until([&first] { return first.ended(); }, 10s);
        first.join();
        EXPECT_EQ(first.gs2, "n,,") << "the precondition: channel_binding=disable was applied";
        db.disconnect();
        TlsSaslBackend adopted({"SCRAM-SHA-256-PLUS", "SCRAM-SHA-256"}, server_tls(EndPointHash::computable));
        ASSERT_TRUE(adopted.listening());
        const auto c = connect_over_tls(adopted, db);
        ASSERT_TRUE(c.negotiated && c.end_point_hash) << "the adopted link gives no end-point hash: the case tests nothing";
        EXPECT_EQ(adopted.mechanism(), "SCRAM-SHA-256-PLUS") << "connect(dsn, raw_io) kept the channel_binding of an earlier connect()";
        EXPECT_EQ(adopted.first_message().rfind("p=tls-server-end-point,,", 0), 0u) << adopted.first_message();
        db.disconnect();
    }
}

#endif // QB_HAS_SSL

// The link's install sets no result, as in 3.3.0: a lost session's drain left the result false, no await() reported it,
// and an empty await() made during the next handshake (here from the handshake hook) reports that failure; on the first
// connect, nothing failed, it succeeds. Setting the result at the install made the second one a success.
TEST(PgsqlStartupError, AnEmptyAwaitDuringALaterHandshakeReportsTheEarlierDrainsFailure) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query()}, // the link goes under SELECT 1
         {say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    std::vector<bool>     reported;
    db.set_handshake([dbp = &db, &reported](qb::pg::handshake_session &) { return flushing_hook(dbp, &reported); });
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error); // no await(): the drain's failure stays unreported
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return reported.size() == 2 && db.state() == qb::io::connection_state::ready; }, 10s))
        << "the reconnection's handshake never ran its hook";
    EXPECT_TRUE(reported[0]) << "on the first connect nothing had failed";
    EXPECT_FALSE(reported[1]) << "the earlier drain's failure, never reported, was not reported during the next handshake";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
    backend.join();
}

namespace startup_error_test {

/// A handshake hook that records what an empty await() made there reported.
qb::io::async::task<bool>
recording_hook(qb::pg::tcp::database *db, std::vector<std::string> *said) {
    auto st = db->await();
    said->push_back(shown(st));
    co_return true;
}

} // namespace startup_error_test

// The root's kept cause lives exactly as long as the false result it explains: a reconnection run's
// new link resets error() and keeps the result, and the cause with it. The empty await() in its handshake hook, after a
// lost session whose failure nobody awaited, reports that loss in its own words, `database disconnected` (9b6b9e5 the
// same; 1ba1d75 and 44caece: FAILED `unknown error`, the install forgot the cause). The first connect's hook: ok; an
// await() after ready: ok (a session's ready made the result true and cleared the cause).
TEST(PgsqlStartupError, ARunsNewLinkKeepsTheCauseOfTheLossItOwes) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query()}, // the link goes under SELECT 1
         {say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database    db;
    std::vector<std::string> said;
    db.set_handshake([dbp = &db, &said](qb::pg::handshake_session &) { return recording_hook(dbp, &said); });
    db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false));
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error); // no await(): the loss stays owed
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return said.size() == 2 && db.state() == qb::io::connection_state::ready; }, 10s))
        << "the reconnection's handshake never ran its hook";
    EXPECT_EQ(said[0].rfind("ok", 0), 0u) << "the first connect's hook: " << said[0];
    EXPECT_EQ(said[1].rfind("FAILED", 0), 0u) << "the owed loss was not reported: " << said[1];
    EXPECT_NE(said[1].find("database disconnected"), std::string::npos) << "the owed loss without its own words: " << said[1];
    auto after = db.await();
    EXPECT_TRUE(after) << "after ready: " << shown(after);
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
    backend.join();
}

// An await() made while the connection is not ready leaves error() and the word kept beside it as found: the caller's
// own flush between two attempts reset it, and the disconnect() that ended the run then found no error of its own and
// read "by client" instead of the last attempt's error. Its status reports the attempt's failure once: a second empty
// await() reports success, error() still holding the word.
TEST(PgsqlStartupError, AnAwaitBetweenTwoAttemptsLeavesTheLastAttemptsError) {
    Backend backend({kTooManyForRole}, 100ms);
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database    db;
    std::vector<std::string> between;
    auto                     said   = std::make_shared<Said>();
    auto                     policy = two_attempts(db, between).with_initial_delay(500ms);
    qb::io::async::coro_scheduler().spawn(run_in_a_coroutine(db, backend.dsn(), std::move(policy), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&between] { return between.size() == 1; }, 10s)) << "the first attempt never failed";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the run is not between two attempts";
    ASSERT_EQ(std::string{db.error().code}, "53300") << "the attempt's error was not there: the case tests nothing";
    auto first = db.await(); // nothing queued: the caller's flush, outside every callback of the connection
    EXPECT_FALSE(first) << "the attempt's failure, not reported yet, was not reported";
    EXPECT_EQ(std::string{first.error().code}, "53300");
    EXPECT_EQ(std::string{db.error().code}, "53300") << "the await() reset the connection's word";
    auto second = db.await();
    EXPECT_TRUE(second) << "a failure already reported was reported again: " << second.error().what();
    EXPECT_EQ(std::string{db.error().code}, "53300");
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "the run never answered";
    const auto o = outcome_of(backend, db, said->ok);
    EXPECT_EQ(o.code, "53300") << "error() after disconnect() between two attempts: " << o.what;
}

// A nested await() in the loss's turn -- a coroutine of the same program, resumed by the drain, flushing with an empty
// await() -- reset the root's result and error() before the outer await() read them: the outer one reported SUCCESS for
// the statement the loss failed (3.3.0 the same). Its record keeps the failure. Twin: the coroutine without its
// flush.
TEST(PgsqlStartupError, ANestedAwaitInTheLossTurnLeavesTheOuterAwaitItsFailure) {
    for (const bool flush : {true, false}) {
        SCOPED_TRACE(flush ? "the coroutine flushes with an empty await()" : "the coroutine does not flush");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}}); // closes after the first statement
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        auto in = std::make_shared<Inner>();
        qb::io::async::coro_scheduler().spawn(coroutine_then_flush(db, in, flush));
        ASSERT_TRUE(qb::pg::test::pump_until([&in] { return in->pushed; }, 5s));
        const auto seen = await_one_statement_through_the_loss(db);
        ASSERT_TRUE(seen.failed_by_callback) << "the outer statement was not failed: the scope tests nothing";
        ASSERT_TRUE(in->resumed) << "the coroutine did not run inside the outer await(): the scope tests nothing";
        EXPECT_FALSE(seen.status_ok) << "the outer await() reported success for the statement the loss failed";
        EXPECT_EQ(seen.status_what, "database disconnected");
        EXPECT_EQ(seen.error_after, "database disconnected");
        if (flush) {
            EXPECT_FALSE(in->inner_ok) << "the nested empty await() did not report the loss";
        }
        backend.join();
    }
}

// The server's ERROR for the query a disconnect() already failed, read under a drained callback that runs the loop, is
// not the connection's word: logged, nothing written. It replaced "by client" in error(), on_disconnected and on_down.
TEST(PgsqlStartupError, ALateErrorReadAfterTheSessionEndedIsNotTheConnectionsWord) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), until_released(),
          say(together({error_response("ERROR", "42703", "column \"bad\" does not exist"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool read_under = false;
    db.execute("SELECT bad", qb::pg::discard_query, qb::pg::discard_error);
    db.execute("SELECT 2", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
        const auto before = db.stats().bytes_received;
        backend.release(); // the server's answer to the first query leaves now: an ERROR
        read_under = qb::pg::test::pump_until([&db, before] { return db.stats().bytes_received > before; }, 10s);
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the first query never reached the backend";
    db.disconnect();
    ASSERT_TRUE(read_under) << "the ERROR was not read under the drained callback: the case tests nothing";
    EXPECT_STREQ(db.error().what(), "database disconnected by client");
    EXPECT_EQ(seen.at_disconnected, "database disconnected by client");
    EXPECT_EQ(seen.at_down, "database disconnected by client");
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// An await() through a block's node in a drained callback leaves that node's result and error as found: the `.then()`
// queued behind it in the block ran for drained work -- "owned" was decided on the node, not on the connection.
TEST(PgsqlStartupError, AnAwaitThroughABlockInADrainLeavesTheBlocksResult) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("BEGIN"), backend_msg('Z', {'T'})})),
          read_query(), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool then_ran = false, awaited = false;
    db.begin(
        [&](qb::pg::transaction &tr) {
            tr.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
            tr.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error)
                .error([block = &tr, &awaited](qb::pg::error::db_error const &) {
                    (void) block->execute("SELECT 9", qb::pg::discard_query, qb::pg::discard_error).await();
                    awaited = true;
                })
                .then([&then_ran](qb::pg::transaction &) { then_ran = true; });
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 2; }, 10s)) << "the block's first query never left";
    db.disconnect();
    ASSERT_TRUE(awaited) << "the block's fluent callback did not await: the case tests nothing";
    EXPECT_FALSE(then_ran) << "the await() reset the block's result: its .then() ran for drained work";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// An await() under a completion callback of its own LIVE connection could never return -- the queue does not advance
// under the callback, and the running command is still at its front --: it is refused at once, saying why, and the
// statement it was given leaves once the callback has returned. A watchdog ends the process if it hangs.
TEST(PgsqlStartupError, AnAwaitUnderACompletionCallbackOfItsOwnLiveConnectionIsRefused) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})),
          read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::atomic<bool> done{false};
    std::thread       watchdog([&done] {
        for (int i = 0; i < 100 && !done; ++i)
            std::this_thread::sleep_for(100ms);
        if (!done) {
            std::fputs("AnAwaitUnderACompletionCallbackOfItsOwnLiveConnectionIsRefused: await() did not return within 10 s\n", stderr);
            std::_Exit(3);
        }
    });
    bool              returned = false, ok = true, second = false;
    std::string       why;
    db.execute(
        "SELECT 1",
        [&](qb::pg::transaction &, qb::pg::results) {
            auto st =
                db.execute("SELECT 2", [&second](qb::pg::transaction &, qb::pg::results) { second = true; }, qb::pg::discard_error).await();
            returned = true;
            ok       = static_cast<bool>(st);
            why      = st.error().what();
        },
        qb::pg::discard_error);
    const bool in_time = qb::pg::test::pump_until([&returned] { return returned; }, 5s);
    done               = true;
    watchdog.join();
    ASSERT_TRUE(in_time) << "await() under the completion callback did not return";
    EXPECT_FALSE(ok);
    EXPECT_NE(why.find("completion callback"), std::string::npos) << why;
    EXPECT_TRUE(qb::pg::test::pump_until([&second] { return second; }, 5s)) << "the statement it was given never left";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// The same class on a session that has ENDED: under a completion callback the drain waits for the callback's return,
// so work queued on the connection never leaves either -- the query in flight at a disconnect() made outside any
// callback, whose error callback awaits; a success callback that calls disconnect() and then awaits. Both hung; both
// are refused at once, and the connection's word stands. A watchdog ends the process if one hangs.
TEST(PgsqlStartupError, AnAwaitUnderACompletionCallbackOfAnEndedSessionIsRefusedNotHung) {
    std::atomic<bool> done{false};
    std::thread       watchdog([&done] {
        for (int i = 0; i < 200 && !done; ++i)
            std::this_thread::sleep_for(100ms);
        if (!done) {
            std::fputs("AnAwaitUnderACompletionCallbackOfAnEndedSessionIsRefusedNotHung: await() did not return within 20 s\n", stderr);
            std::_Exit(3);
        }
    });
    const auto        stop_watching = qb::scope_guard([&] { // every way out joins it, a failed ASSERT included
        done = true;
        watchdog.join();
    });
    {
        SCOPED_TRACE("the query in flight at a disconnect()");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        bool        returned = false, ok = true;
        std::string why, queued;
        db.execute("SELECT 1", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
            auto st  = db.execute("SELECT 9", qb::pg::discard_query, qb::pg::discard_error).await();
            returned = true;
            ok       = static_cast<bool>(st);
            why      = st.error().what();
        });
        db.execute("SELECT 2", qb::pg::discard_query, [&queued](qb::pg::error::db_error const &e) { queued = e.what(); });
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "SELECT 1 never left";
        db.disconnect();
        ASSERT_TRUE(returned);
        EXPECT_FALSE(ok);
        EXPECT_NE(why.find("completion callback"), std::string::npos) << why;
        EXPECT_EQ(queued, "database disconnected by client");
        EXPECT_EQ(std::string{db.error().what()}, "database disconnected by client");
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
        backend.join();
    }
    {
        SCOPED_TRACE("a success callback that disconnects, then awaits");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})),
              read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        bool        returned = false, ok = true;
        std::string why;
        db.execute(
            "SELECT 1",
            [&](qb::pg::transaction &, qb::pg::results) {
                db.disconnect();
                auto st  = db.execute("SELECT 9", qb::pg::discard_query, qb::pg::discard_error).await();
                returned = true;
                ok       = static_cast<bool>(st);
                why      = st.error().what();
            },
            qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&returned] { return returned; }, 10s)) << "await() did not return";
        EXPECT_FALSE(ok);
        EXPECT_NE(why.find("completion callback"), std::string::npos) << why;
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
        EXPECT_EQ(std::string{db.error().what()}, "database disconnected by client");
        backend.join();
    }
}

// The refusal's border: under a completion callback an await() that finds nothing queued on its node -- a fluent
// `.then()` at the end of the queue, the node already popped -- has nothing to wait for and returns at once, as in 3.3.0;
// only one that finds work queued is refused.
TEST(PgsqlStartupError, AnAwaitThatFindsNothingQueuedUnderACompletionCallbackReturnsAtOnce) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 0"), ready_for_query()})),
          read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool        returned = false, ok = false;
    std::string why;
    db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).then([&](qb::pg::transaction &) {
        auto st  = db.await();
        returned = true;
        ok       = static_cast<bool>(st);
        why      = st.error().what();
    });
    ASSERT_TRUE(qb::pg::test::pump_until([&returned] { return returned; }, 5s)) << "the .then() never ran";
    EXPECT_TRUE(ok) << why;
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// The way the texts give to destroy the connection from a callback that must not: defer the destruction, and let nothing
// run the loop until every callback of the connection on the stack has returned -- it runs from the loop once the
// callback, and the disconnect() under which the drain called it, have returned.
TEST(PgsqlStartupError, ADestructionDeferredFromADrainedCallbackRunsOnceItHasReturned) {
    Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query(), read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    auto db = std::make_unique<qb::pg::tcp::database>();
    ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
    db->execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    db->execute("SELECT 2", qb::pg::discard_query, [&db](qb::pg::error::db_error const &) { qb::io::async::defer([&db] { db.reset(); }); });
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "SELECT 1 never left";
    db->disconnect();
    EXPECT_NE(db, nullptr) << "destroyed under the disconnect()";
    EXPECT_TRUE(qb::pg::test::pump_until([&db] { return db == nullptr; }, 10s)) << "the deferred destruction never ran";
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
}

// A notify consumer's hook is a hook: on_pg_notify_down awaits a statement on its own connection, refused there, and
// on_down -- told right after -- reads the attempt's error, not `unknown error`.
TEST(PgsqlStartupError, AnAwaitInAConsumersHookLeavesTheConnectionsWord) {
    Backend backend({kTooManyForRole});
    ASSERT_TRUE(backend.listening());
    AwaitingConsumer db;
    std::string      at_down;
    db.on_down([&](qb::io::down_reason) { at_down = db.error().code; });
    EXPECT_FALSE(qb::io::async::run_sync(db.connect(backend.dsn())));
    backend.join();
    ASSERT_FALSE(db.refused.empty()) << "the consumer's hook did not await a refused statement: the case tests nothing";
    EXPECT_EQ(at_down, "53300");
    EXPECT_EQ(std::string{db.error().code}, "53300");
}

// The hooks that may destroy the connection, where no case held them: on_down ending a connect_with_retry() whose
// attempts are spent, a reconnection run that spends its policy, and an adoption that fails.
TEST(PgsqlStartupError, AConnectionDestroyedByOnDownEndingARunOrAnAdoptionIsNotReadAgain) {
    {
        SCOPED_TRACE("connect_with_retry()");
        Backend backend({kTooManyForRole, kTooManyForRole});
        ASSERT_TRUE(backend.listening());
        auto db   = std::make_unique<qb::pg::tcp::database>();
        auto said = std::make_shared<Said>();
        db->on_down([&db](qb::io::down_reason) { db.reset(); });
        qb::io::async::coro_scheduler().spawn(run_in_a_coroutine(
            *db, backend.dsn(), qb::pg::RetryPolicy{}.with_max_attempts(2).with_initial_delay(10ms).with_jitter(false), said));
        EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "the run never answered";
        EXPECT_FALSE(said->ok);
        EXPECT_EQ(db, nullptr) << "on_down was not told: the case tests nothing";
        backend.join();
    }
    {
        SCOPED_TRACE("a reconnection run");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_query()}, kTooManyForRole});
        ASSERT_TRUE(backend.listening());
        auto db = std::make_unique<qb::pg::tcp::database>();
        db->on_down([&db](qb::io::down_reason) { db.reset(); });
        db->enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(1).with_initial_delay(10ms).with_jitter(false));
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
        db->execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error); // the link goes; the run makes one attempt, refused
        EXPECT_TRUE(qb::pg::test::pump_until([&db] { return db == nullptr; }, 10s)) << "on_down was not told: the case tests nothing";
        backend.join();
    }
    {
        SCOPED_TRACE("an adoption");
        Backend backend({kTooManyForRole});
        ASSERT_TRUE(backend.listening());
        auto                db = std::make_unique<qb::pg::tcp::database>();
        qb::io::tcp::socket fresh;
        ASSERT_EQ(fresh.connect_v4("127.0.0.1", backend.port()), 0);
        auto said = std::make_shared<Said>();
        db->on_down([&db](qb::io::down_reason) { db.reset(); });
        qb::io::async::coro_scheduler().spawn(await_in_a_coroutine(db->connect(backend.dsn(), std::move(fresh)), said));
        EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "the adoption never answered";
        EXPECT_FALSE(said->ok);
        EXPECT_EQ(db, nullptr) << "on_down was not told: the case tests nothing";
        backend.join();
    }
}

// What a block's `.error()` is handed is the block's last error -- here the drain's, which differs from the connection's
// word: a FATAL ends the session (the word), the link's loss drains the block with `database disconnected`.
TEST(PgsqlStartupError, ABlocksErrorIsHandedTheDrainsErrorNotTheConnectionsWord) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("BEGIN"), backend_msg('Z', {'T'})})),
          read_query(), say(fatal("57P01", "terminating connection due to administrator command"))}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    std::string in_block, top_level;
    bool        down = false;
    db.on_down([&down](qb::io::down_reason) { down = true; });
    db.begin(
          [&](qb::pg::transaction &tr) {
              tr.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
              tr.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error).error([&in_block](qb::pg::error::db_error const &e) {
                  in_block = e.what();
              });
          },
          qb::pg::discard_error)
        .error([&top_level](qb::pg::error::db_error const &e) { top_level = e.code; });
    ASSERT_TRUE(qb::pg::test::pump_until([&down] { return down; }, 10s)) << "the connection never went down";
    EXPECT_EQ(in_block, "database disconnected") << "the block's .error() was not handed the drain's error";
    EXPECT_EQ(top_level, "57P01") << "the top-level .error() was not handed the connection's word";
    EXPECT_EQ(std::string{db.error().code}, "57P01");
    backend.join();
}

// An adoption superseded before its coroutine first runs closes the transport it was given: it stayed open in the
// connection until the next adoption or the destructor.
TEST(PgsqlStartupError, AnAdoptionSupersededBeforeItRunsClosesItsTransport) {
    Backend backend({may_not_start(kHeldSession)});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    qb::io::tcp::socket   fresh;
    ASSERT_EQ(fresh.connect_v4("127.0.0.1", backend.port()), 0);
    auto said = std::make_shared<Said>();
    (void) quiet_frames();
    ASSERT_EQ(qb::io::async::coro_scheduler().pending_count(), 0u) << "a frame an earlier case left waits to run: the case tests nothing";
    qb::io::async::coro_scheduler().spawn(await_in_a_coroutine(db.connect(backend.dsn(), std::move(fresh)), said));
    qb::io::async::coro_scheduler().run_ready(1); // the awaiting coroutine alone: the adoption is begun, its coroutine has not run
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the adoption was not begun: the case tests nothing";
    ASSERT_FALSE(said->answered);
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 2s)) << "the superseded adoption never answered";
    EXPECT_FALSE(said->ok);
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 2s))
        << "the transport was not closed: the backend still holds it";
    backend.join();
    EXPECT_TRUE(backend.scripted());
    EXPECT_EQ(backend.unstarted(), 1);
}

// A disconnect() made by the handshake hook once its query was answered (`handshaking`, a live session,
// the hook resumed from the scheduler: outside any callback) -- the client's end, connect() false, never ready.
TEST(PgsqlStartupError, ADisconnectFromTheHookAfterItsQueryIsTheClients) {
    Backend backend({kAnsweringSession});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    Watched               seen;
    seen.watch(db);
    int         connected_events = 0;
    std::string reply;
    db.on_connected([&connected_events] { ++connected_events; });
    db.set_handshake([&db, &reply](qb::pg::handshake_session &hs) { return disconnecting_hook(hs, &db, &reply); });
    const bool connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    const auto o = outcome_of(backend, db, connected, connected_events);
    ASSERT_EQ(reply, "ok") << "the hook's query was not answered: the case tests nothing";
    EXPECT_TRUE(o.scripted) << "the client did not close the link";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.on_connected, 0);
    EXPECT_EQ(o.what, "database disconnected by client");
    EXPECT_EQ(seen.at_down, "database disconnected by client") << "on_down";
    EXPECT_EQ(seen.downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(o.reason, qb::io::down_reason::user);
}

#ifdef QB_HAS_SSL
// SCRAM-SHA-256-PLUS and
// SCRAM-SHA-256 offered on a TLS link that gives the client no end-point hash. Who decides that the hash is empty is the
// peer -- here a certificate whose signature digest cannot be computed, which anyone who answers the TLS handshake of a
// client that does not verify can present, relaying a real server's list as it is. Before the fix it answered SCRAM-SHA-256 with
// the gs2 flag "n", which a server accepts: the relayed exchange completed unbound, where the "y" of the last release
// was refused by PostgreSQL (28000). The client refuses: it answers no mechanism, and the connection is down with
// handshake_refused.
TEST(PgsqlStartupError, ScramPlusOnATlsLinkWithNoEndPointHashIsARefusal) {
    TlsSaslBackend backend({"SCRAM-SHA-256-PLUS", "SCRAM-SHA-256"}, server_tls(EndPointHash::not_computable));
    ASSERT_TRUE(backend.listening()) << "this OpenSSL did not take the certificate the test made";
    qb::pg::tcp::ssl::database db;
    const auto                 c = connect_over_tls(backend, db);
    backend.join();
    ASSERT_TRUE(c.negotiated) << "the TLS negotiation over the test's certificate failed";
    ASSERT_TRUE(c.peer_certificate) << "the link has no peer certificate: the case tests another cause of an empty hash";
    ASSERT_FALSE(c.end_point_hash) << "the link gives an end-point hash: the case tests nothing";
    EXPECT_TRUE(c.backend_ended) << "the backend never saw the client's close";
    EXPECT_FALSE(backend.answered()) << "the client answered " << backend.mechanism() << " with " << backend.first_message();
    EXPECT_TRUE(backend.closed_by_client()) << "the client did not close the link";
    EXPECT_FALSE(c.connected);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::handshake_refused);
    EXPECT_EQ(std::string{db.error().what()}, kNoEndPointHash);
}

// -PLUS offered ALONE on that link: the same refusal, the same words (it was a refusal already, in the cleartext
// link's words).
TEST(PgsqlStartupError, ScramPlusAloneOnATlsLinkWithNoEndPointHashIsARefusal) {
    TlsSaslBackend backend({"SCRAM-SHA-256-PLUS"}, server_tls(EndPointHash::not_computable));
    ASSERT_TRUE(backend.listening()) << "this OpenSSL did not take the certificate the test made";
    qb::pg::tcp::ssl::database db;
    const auto                 c = connect_over_tls(backend, db);
    backend.join();
    ASSERT_TRUE(c.negotiated) << "the TLS negotiation over the test's certificate failed";
    ASSERT_TRUE(c.peer_certificate) << "the link has no peer certificate: the case tests another cause of an empty hash";
    ASSERT_FALSE(c.end_point_hash) << "the link gives an end-point hash: the case tests nothing";
    EXPECT_TRUE(c.backend_ended) << "the backend never saw the client's close";
    EXPECT_FALSE(backend.answered()) << "the client answered " << backend.mechanism() << " with " << backend.first_message();
    EXPECT_TRUE(backend.closed_by_client()) << "the client did not close the link";
    EXPECT_FALSE(c.connected);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::handshake_refused);
    EXPECT_EQ(std::string{db.error().what()}, kNoEndPointHash);
}

// The cause an operator meets with nobody in the way: a server whose certificate is signed Ed25519, and which offers
// -PLUS as PostgreSQL does on every TLS link. That signature has no digest of its own: RFC 5929 defines no end-point
// hash for it, and PostgreSQL and libpq compute none. The client bound all the same -- SCRAM-SHA-256-PLUS, "p=", a
// SHA-256 of the certificate that no server shares --, which PostgreSQL ends with an error of its own (measured on
// 18.7: FATAL XX000 "could not find digest for NID UNDEF"). It refuses, in words that name the cause.
TEST(PgsqlStartupError, ScramPlusBehindAnEd25519CertificateIsARefusal) {
    if (EVP_PKEY *probe = EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519")) {
        EVP_PKEY_free(probe);
    } else {
        GTEST_SKIP() << "this OpenSSL makes no Ed25519 key: there is no such certificate to present";
    }
    TlsSaslBackend backend({"SCRAM-SHA-256-PLUS", "SCRAM-SHA-256"}, server_tls(EndPointHash::no_digest));
    ASSERT_TRUE(backend.listening()) << "this OpenSSL did not make the Ed25519 certificate";
    qb::pg::tcp::ssl::database db;
    const auto                 c = connect_over_tls(backend, db);
    backend.join();
    ASSERT_TRUE(c.negotiated) << "the TLS negotiation over the Ed25519 certificate failed";
    ASSERT_TRUE(c.peer_certificate) << "the link has no peer certificate: the case tests another cause of an empty hash";
    EXPECT_FALSE(c.end_point_hash) << "the link gives an end-point hash for a signature that has no digest";
    EXPECT_TRUE(c.backend_ended) << "the backend never saw the client's close";
    EXPECT_FALSE(backend.answered()) << "the client answered " << backend.mechanism() << " with " << backend.first_message();
    EXPECT_TRUE(backend.closed_by_client()) << "the client did not close the link";
    EXPECT_FALSE(c.connected);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::handshake_refused);
    EXPECT_EQ(std::string{db.error().what()}, kNoEndPointHash);
}

// The same server on the client's own default link -- connect(dsn), nothing set: the SSLRequest, a TLS handshake that
// verifies no certificate, the suites OpenSSL offers by default. The refusal is reached there: the link the two cases
// above negotiated by hand, with its premise read on the socket, is the one the client makes by itself.
TEST(PgsqlStartupError, ScramPlusOnTheDefaultTlsLinkWithNoEndPointHashIsARefusal) {
    TlsSaslBackend backend({"SCRAM-SHA-256-PLUS", "SCRAM-SHA-256"}, server_tls(EndPointHash::not_computable));
    ASSERT_TRUE(backend.listening()) << "this OpenSSL did not take the certificate the test made";
    qb::pg::tcp::ssl::database db;
    const bool connected = qb::io::async::run_sync(db.connect("tcp://test:test@127.0.0.1:" + std::to_string(backend.port()) + "[test]"));
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend never saw the client's close";
    backend.join();
    EXPECT_FALSE(backend.answered()) << "the client answered " << backend.mechanism() << " with " << backend.first_message();
    EXPECT_TRUE(backend.closed_by_client()) << "the client did not close the link, or never reached the SASL request";
    EXPECT_FALSE(connected);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::handshake_refused);
    EXPECT_EQ(std::string{db.error().what()}, kNoEndPointHash);
}

// disconnect() while the transport is being made -- here the TLS negotiation of a secure
// database, its SSLRequest read and never answered: no session and no link yet, and error() held no error of its own,
// so the connection went down with `user` and "unknown error". It reads the client's end. And the connect() that
// awaits that attempt is answered at the caller's next pass: it was answered when the connector reported -- when the
// peer answered or closed, at `connect_timeout` when it did neither -- with the connection long `down`.
TEST(PgsqlStartupError, ADisconnectWhileTheTransportIsBeingMadeIsTheClients) {
    Backend backend({{until_released()}}); // it reads the 8-octet SSLRequest as the startup packet, and HOLDS: it never closes first
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::ssl::database       db;
    std::string                      at_down;
    std::vector<qb::io::down_reason> downs;
    db.on_down([&](qb::io::down_reason r) {
        at_down = db.error().what();
        downs.push_back(r);
    });
    auto said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.startups() == 1; }, 10s)) << "the SSLRequest never came";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the transport is not being made: the case tests nothing";
    db.disconnect();
    EXPECT_FALSE(said->answered) << "connect() answered under disconnect(), which runs no loop pass";
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_TRUE(said->answered) << "connect() was not answered at the caller's next loop pass: it waits for the connector's report";
    EXPECT_FALSE(said->ok);
    // The connector still holds its socket, its SSLRequest unanswered: the backend is released and closes, and the
    // connector's report then finds the attempt gone.
    backend.release();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend did not end once released";
    backend.join();
    EXPECT_TRUE(backend.scripted()) << "the backend gave up before the case released it";
    EXPECT_EQ(std::string{db.error().what()}, "database disconnected by client");
    EXPECT_EQ(at_down, "database disconnected by client") << "on_down";
    EXPECT_EQ(downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::user}));
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
}

// d2's letter: "no error of its own" was read on error() alone, which a connect() does not reset. A connect() begun on a
// connection whose error() still held an EARLIER connect()'s error -- here one to a port nobody listens on, failed --
// kept that error through a disconnect() made while its transport was being made: down, `user`, and the failure of
// another connection. The lifecycle a connect() begins has no error of its own until one of its attempts ends or
// installs its link: the client's end, as on a first connect().
TEST(PgsqlStartupError, ADisconnectWhileTheTransportIsBeingMadeForgetsAnEarlierConnectsError) {
    Backend backend({{until_released()}}); // it reads the 8-octet SSLRequest as the startup packet, and HOLDS: it never closes first
    ASSERT_TRUE(backend.listening());
    const auto dead_port = a_port_nobody_listens_on();
    ASSERT_NE(dead_port, 0);
    qb::pg::tcp::ssl::database       db;
    std::string                      at_down;
    std::vector<qb::io::down_reason> downs;
    db.on_down([&](qb::io::down_reason r) {
        at_down = db.error().what();
        downs.push_back(r);
    });
    ASSERT_FALSE(qb::io::async::run_sync(db.connect(dsn_of(dead_port)))) << "somebody listens on the port that was free";
    const std::string earlier = db.error().what();
    ASSERT_EQ(earlier, "connection / TLS handshake failed") << "the earlier connect() did not fail on its transport";
    auto said = std::make_shared<Said>();
    qb::io::async::coro_scheduler().spawn(connect_in_a_coroutine(db, backend.dsn(), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.startups() == 1; }, 10s)) << "the SSLRequest never came";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the transport is not being made: the case tests nothing";
    ASSERT_EQ(std::string{db.error().what()}, earlier) << "error() no longer holds the earlier connect()'s: the case tests nothing";
    db.disconnect();
    EXPECT_FALSE(said->answered) << "connect() answered under disconnect(), which runs no loop pass";
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_TRUE(said->answered) << "connect() was not answered at the caller's next loop pass: it waits for the connector's report";
    EXPECT_FALSE(said->ok);
    // The connector still holds its socket, its SSLRequest unanswered: the backend is released and closes, and the
    // connector's report then finds the attempt gone.
    backend.release();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend did not end once released";
    backend.join();
    EXPECT_TRUE(backend.scripted()) << "the backend gave up before the case released it";
    EXPECT_EQ(std::string{db.error().what()}, "database disconnected by client");
    EXPECT_EQ(at_down, "database disconnected by client") << "on_down";
    EXPECT_EQ(downs, (std::vector<qb::io::down_reason>{qb::io::down_reason::peer, qb::io::down_reason::user}));
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
}

/// connect_with_retry() of a secure database in a coroutine: the run's frames belong to the coroutine that awaits it.
qb::io::async::task<void>
secure_run_in_a_coroutine(qb::pg::tcp::ssl::database &db, std::string dsn, qb::pg::RetryPolicy policy, std::shared_ptr<Said> said) {
    const bool ok  = co_await db.connect_with_retry(dsn, std::move(policy));
    said->ok       = ok;
    said->answered = true;
}

// And an attempt whose awaiting coroutine is destroyed while its transport is being made leaves the connection by
// itself: the connection keeps nothing of a frame that is gone, and a disconnect() after it resumes nothing.
TEST(PgsqlStartupError, ARunDestroyedWhileItsTransportIsBeingMadeLeavesTheConnectionByItself) {
    Backend backend({{until_released()}}); // it reads the 8-octet SSLRequest as the startup packet, and holds
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::ssl::database db;
    auto                       said      = std::make_shared<Said>();
    auto                      &scheduler = qb::io::async::coro_scheduler();
    const auto                 frames    = quiet_frames();
    auto                       policy    = qb::pg::RetryPolicy{}.with_max_attempts(1).with_jitter(false).with_connect_timeout(5s);
    const auto                 run       = scheduler.spawn_tracked(secure_run_in_a_coroutine(db, backend.dsn(), std::move(policy), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.startups() == 1; }, 10s)) << "the SSLRequest never came";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the transport is not being made: the case tests nothing";
    scheduler.cancel_spawned(run); // the coroutine that awaited the run, and the attempt's frames with it
    EXPECT_EQ(scheduler.active_count(), frames) << "a coroutine of the run outlived the one that awaited it";
    db.disconnect();
    qb::pg::test::pump_for(20ms);
    EXPECT_FALSE(said->answered) << "a destroyed coroutine was resumed";
    EXPECT_EQ(db.state(), qb::io::connection_state::down);
    EXPECT_EQ(db.down_reason(), qb::io::down_reason::user);
    backend.release();
    EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s)) << "the backend did not end once released";
    backend.join();
    EXPECT_TRUE(backend.scripted()) << "the backend gave up before the case released it";
}

// The rows around it, on the wire. A TLS link that gives the hash, -PLUS offered: the client binds -- SCRAM-SHA-256-PLUS,
// "p=tls-server-end-point".
TEST(PgsqlStartupError, ScramPlusOnATlsLinkThatGivesTheEndPointHashBinds) {
    TlsSaslBackend backend({"SCRAM-SHA-256-PLUS", "SCRAM-SHA-256"}, server_tls(EndPointHash::computable));
    ASSERT_TRUE(backend.listening()) << "this OpenSSL did not take the certificate the test made";
    qb::pg::tcp::ssl::database db;
    const auto                 c = connect_over_tls(backend, db);
    backend.join();
    ASSERT_TRUE(c.negotiated) << "the TLS negotiation over the test's certificate failed";
    ASSERT_TRUE(c.end_point_hash) << "the link gives no end-point hash: the case tests nothing";
    ASSERT_TRUE(backend.answered()) << "the client sent no SASLInitialResponse: " << db.error().what();
    EXPECT_EQ(backend.mechanism(), "SCRAM-SHA-256-PLUS");
    EXPECT_EQ(backend.first_message().substr(0, 24), "p=tls-server-end-point,,") << "the client's first message: " << backend.first_message();
}

// A TLS link, -PLUS not offered: "y" -- the client could bind and thinks the server cannot, which a server whose
// -PLUS was stripped on the way refuses. The hash is not asked for.
TEST(PgsqlStartupError, ScramOnATlsLinkWhoseServerOffersNoPlusSaysItCouldBind) {
    TlsSaslBackend backend({"SCRAM-SHA-256"}, server_tls(EndPointHash::not_computable));
    ASSERT_TRUE(backend.listening()) << "this OpenSSL did not take the certificate the test made";
    qb::pg::tcp::ssl::database db;
    const auto                 c = connect_over_tls(backend, db);
    backend.join();
    ASSERT_TRUE(c.negotiated) << "the TLS negotiation over the test's certificate failed";
    ASSERT_TRUE(backend.answered()) << "the client sent no SASLInitialResponse: " << db.error().what();
    EXPECT_EQ(backend.mechanism(), "SCRAM-SHA-256");
    EXPECT_EQ(backend.first_message().substr(0, 3), "y,,") << "the client's first message: " << backend.first_message();
}

// ssl_verify=full, a server whose certificate no store vouches for: refused for that certificate -- the backend reads the
// client's alert, "unknown ca" --, and the program is told so: 3.3.0's words for an attempt whose transport failed, then the
// reason TLS gave, on error() and in the hook. Without it a refused certificate reads as a port nobody listens on; there no
// TLS spoke, and the words stay 3.3.0's. The control: the same server, ssl_verify=none, handshakes and is answered (Huly
// QB-1283).
TEST(PgsqlStartupError, VerifyFullTellsWhyItRefusedASelfSignedServersCertificate) {
    const std::string base = "connection / TLS handshake failed";
    for (const bool verifies : {true, false}) {
        SCOPED_TRACE(verifies ? "ssl_verify=full" : "ssl_verify=none");
        TlsSaslBackend backend({"SCRAM-SHA-256"}, server_tls(EndPointHash::computable));
        ASSERT_TRUE(backend.listening()) << "this OpenSSL did not take the certificate the test made";
        auto options            = qb::pg::connection_options::parse("tcp://test:test@127.0.0.1:" + std::to_string(backend.port()) + "[test]");
        options.ssl_verify      = verifies ? qb::pg::ssl_verify_mode::full : qb::pg::ssl_verify_mode::none;
        options.connect_timeout = 30s;
        qb::pg::tcp::ssl::database db;
        std::string                at_hook = "<not run>";
        db.on_down([&](qb::io::down_reason) { at_hook = db.error().what(); });
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(options))) << "a session began: this backend answers no SASLInitialResponse";
        const std::string told = db.error().what();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 30s)) << "the backend never saw the end of the link";
        backend.join();
        if (verifies) {
            EXPECT_FALSE(backend.handshake_completed()) << "the handshake of a self-signed server was completed";
            EXPECT_EQ(backend.tls_reason(), SSL_R_TLSV1_ALERT_UNKNOWN_CA)
                << "ended for something else than the certificate: " << backend.tls_words();
            EXPECT_EQ(told.rfind(base + ": certificate verify failed: ", 0), 0u) << told;
            EXPECT_EQ(at_hook, told) << "on_down reads the same";
        } else {
            EXPECT_TRUE(backend.handshake_completed()) << "ssl_verify=none did not give the verification up: " << backend.tls_words();
            EXPECT_TRUE(backend.answered()) << "the client sent no SASLInitialResponse: " << told;
            EXPECT_EQ(told.find(base), std::string::npos) << told;
        }
    }
    // A port nobody listens on: no TLS spoke, and the words stay as they were.
    qb::pg::tcp::ssl::database refused;
    const auto                 port = a_port_nobody_listens_on();
    ASSERT_NE(port, 0);
    EXPECT_FALSE(qb::io::async::run_sync(refused.connect("tcp://test:test@127.0.0.1:" + std::to_string(port) + "[test]")));
    EXPECT_EQ(std::string{refused.error().what()}, base);
}

// A cleartext link, SCRAM-SHA-256 offered: "n" -- no binding applies there; the one link that says it. (-PLUS offered
// beside it on a link that is not TLS is refused, libpq's rule: ChannelBindingEveryCell.)
TEST(PgsqlStartupError, ScramOnACleartextLinkSaysItDoesNotBind) {
    Backend backend({{say(authentication_sasl({"SCRAM-SHA-256"})), read_message('p')}});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    const bool            connected = qb::io::async::run_sync(db.connect(backend.dsn()));
    const auto            o         = outcome_of(backend, db, connected);
    ASSERT_TRUE(o.scripted) << "the client sent no SASLInitialResponse: " << o.what;
    // SASLInitialResponse: the mechanism, NUL-terminated; the first message's length (int32); the first message.
    const auto &body = backend.last_message();
    const auto  nul  = body.find('\0');
    ASSERT_TRUE(nul != std::string::npos && body.size() >= nul + 8) << "the SASLInitialResponse is malformed";
    EXPECT_EQ(body.substr(0, nul), "SCRAM-SHA-256");
    EXPECT_EQ(body.substr(nul + 5, 3), "n,,") << "the client's first message";
}
#endif // QB_HAS_SSL

namespace startup_error_test {
/// A ParameterStatus: the parameter and its value.
std::vector<std::uint8_t>
parameter_status(std::string const &key, std::string const &value) {
    std::vector<std::uint8_t> body(key.begin(), key.end());
    body.push_back(0);
    body.insert(body.end(), value.begin(), value.end());
    body.push_back(0);
    return backend_msg('S', body);
}

/// A unit of work of one statement begun now; what it is told (its answer's text, "ok" once it committed).
qb::io::async::task<void>
one_statement_unit(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(
        db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute("SELECT 1"); });
    *told = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
} // namespace startup_error_test

// What the server answers after the client's disconnect() ended the session -- read under the failure callback of the
// query in flight, a callback that runs the loop, the link not dropped yet -- is no longer the session's: a BEGIN's
// answer opens no block on a connection that has no session, a SET's ParameterStatus is not recorded. Applied, the
// BEGIN's `C:BEGIN | Z:T` left the connection in a transaction block with no session: in_transaction() true under the
// callback and once disconnect() returned, a unit begun then refused as nested (Huly QB-1283).
TEST(PgsqlStartupError, AnAnswerReadAfterTheSessionsEndIsNotTheSessions) {
    for (const bool begin : {true, false}) {
        SCOPED_TRACE(begin ? "a BEGIN's answer" : "a SET's ParameterStatus");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), read_query(), until_released(),
              say(begin ? together({command_complete("BEGIN"), backend_msg('Z', {'T'})})
                        : together({parameter_status("application_name", "after-the-end"), command_complete("SET"), ready_for_query()})),
              read_until_closed()},
             {say(authentication_ok()), say(parameter_status("application_name", "next")), say(ready_for_query()), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        bool                       called = false, read_under = false, in_block_under = true;
        std::optional<std::string> parameter_under;
        std::uint64_t              bytes_before = 0;
        db.execute(begin ? "BEGIN" : "SET application_name = 'after-the-end'", qb::pg::discard_query, [&](qb::pg::error::db_error const &) {
            called       = true;
            bytes_before = db.stats().bytes_received;
            backend.release();
            // A callback that runs the loop: the server's answer is read under it, the link still open.
            read_under     = qb::pg::test::pump_until([&] { return db.stats().bytes_received > bytes_before; }, 5s);
            in_block_under = db.in_transaction();
            if (const auto v = db.parameter_status("application_name"))
                parameter_under = std::string{*v};
        });
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.queries() == 1; }, 10s)) << "the statement never left";
        db.disconnect();
        ASSERT_TRUE(called) << "the statement in flight was not failed by disconnect()";
        ASSERT_TRUE(read_under) << "the server's answer was not read under the failure callback: the case tests nothing";
        EXPECT_FALSE(in_block_under) << "in_transaction() under the callback, the session over";
        EXPECT_FALSE(db.in_transaction()) << "in_transaction() once disconnect() returned";
        EXPECT_NE(parameter_under, std::optional<std::string>{"after-the-end"}) << "a ParameterStatus of a session that was over";
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(one_statement_unit(db, told));
        EXPECT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s));
        EXPECT_EQ(told->find("being begun or being rolled back"), std::string::npos) << "a unit begun with no session: " << *told;
        db.prepare_reconnect();
        EXPECT_FALSE(db.in_transaction()) << "after prepare_reconnect()";
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn()))) << db.error().what();
        EXPECT_FALSE(db.in_transaction()) << "the next session";
        EXPECT_EQ(db.parameter_status("application_name"), std::optional<std::string_view>{"next"});
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
    }
}

// last_transaction_failed() is the session's word on the last block a statement ended: a session's end -- the client's
// disconnect(), the link lost -- ends it with the session, as it ends the transaction status. Kept, a COMMIT answered
// ROLLBACK of a session that was over still read "failed" on a connection that had no session (Huly QB-1283).
TEST(PgsqlStartupError, TheLastBlocksFailureIsTheSessions) {
    for (const bool lost : {false, true}) {
        SCOPED_TRACE(lost ? "the link lost" : "disconnect()");
        Backend backend(
            {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("ROLLBACK"), ready_for_query()})),
              lost ? until_released() : read_until_closed()},
             {say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        auto st = db.execute("COMMIT", qb::pg::discard_query, qb::pg::discard_error).await();
        ASSERT_FALSE(st) << "the premise: a COMMIT answered ROLLBACK is a failure";
        ASSERT_TRUE(db.last_transaction_failed()) << "the premise: the session's last block failed";
        if (lost) {
            backend.release();
            ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 10s));
        } else
            db.disconnect();
        EXPECT_FALSE(db.last_transaction_failed()) << "the session is over";
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn()))) << db.error().what();
        EXPECT_FALSE(db.last_transaction_failed()) << "the next session, which ended no block";
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 10s));
    }
}

// prepare_reconnect() between two attempts of a run does nothing: the run owns the connection. No session, no link and
// no callback of the connection on the stack there -- the run's state is what says so. Ran whole, it reset error(), the
// last attempt's, under the run. The run then makes its second attempt and is spent as if the call had not been made.
TEST(PgsqlStartupError, PrepareReconnectBetweenTwoAttemptsOfARunDoesNothing) {
    Backend backend({kTooManyForRole, kTooManyForRole});
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database    db;
    std::vector<std::string> between;
    auto                     said   = std::make_shared<Said>();
    auto                     policy = two_attempts(db, between).with_initial_delay(500ms);
    qb::io::async::coro_scheduler().spawn(run_in_a_coroutine(db, backend.dsn(), std::move(policy), said));
    ASSERT_TRUE(qb::pg::test::pump_until([&between] { return between.size() == 1; }, 10s)) << "the first attempt never failed";
    ASSERT_EQ(db.state(), qb::io::connection_state::connecting) << "the run is not between two attempts";
    const std::string before = db.error().what();
    ASSERT_EQ(std::string{db.error().code}, "53300") << "error() is not the first attempt's: the case tests nothing";
    db.prepare_reconnect();
    EXPECT_EQ(db.state(), qb::io::connection_state::connecting) << "prepare_reconnect() moved the run";
    EXPECT_EQ(std::string{db.error().what()}, before) << "prepare_reconnect() reset error() between two attempts";
    EXPECT_EQ(std::string{db.error().code}, "53300");
    EXPECT_TRUE(qb::pg::test::pump_until([&said] { return said->answered; }, 10s)) << "the run never answered";
    const auto o = outcome_of(backend, db, said->ok);
    EXPECT_EQ(o.startups, 2) << "the run did not make its second attempt";
    EXPECT_FALSE(o.connected);
    EXPECT_EQ(o.reason, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: too many connections for role \"test\" (SQLSTATE 53300)");
}

namespace startup_error_test {
/// One query_stream on `db`; what it was told -- "ok", its failure, or what its row callback threw.
qb::io::async::task<void>
one_stream(qb::pg::tcp::database &db, bool throws, std::function<void()> on_begin, std::shared_ptr<std::string> told) {
    if (on_begin)
        on_begin();
    try {
        auto r = co_await db.query_stream("SELECT g", 10, [throws](auto const &) {
            if (throws)
                throw std::runtime_error("the row callback refused");
        });
        *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    } catch (std::exception const &e) {
        *told = std::string{"threw: "} + e.what();
    }
}

/// The second stream: begun once `go()` reads true, `turns` scheduler turns later; `*begun` set as query_stream() is
/// called -- the stream runs, in that same step, to the wait where it suspends.
qb::io::async::task<void>
one_stream_when(qb::pg::tcp::database &db, std::function<bool()> go, int turns, std::shared_ptr<std::string> told,
                std::shared_ptr<bool> begun = std::make_shared<bool>(false)) {
    while (!go())
        co_await yield_step();
    for (int i = 0; i < turns; ++i)
        co_await yield_step();
    *begun = true;
    auto r = co_await db.query_stream("SELECT g", 10, [](auto const &) {});
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}

/// The first word of each statement the server read, in order.
std::string
first_words(std::string const &reads) {
    std::string out;
    std::size_t from = 0;
    while (from <= reads.size()) {
        const auto to   = std::min(reads.find(" | ", from), reads.size());
        const auto text = reads.substr(from, to - from);
        out += (out.empty() ? "" : " ") + text.substr(0, text.find(' '));
        from = to + 3;
    }
    return out;
}
} // namespace startup_error_test

// A stream begun while the last stream out of the streams' block is ending it waits for that end, and runs in a block
// of its own, which it ends; begun while the first still holds its seat, it joins that block. Begun at the ending stream's sync point -- 0 to 4
// scheduler turns after its CLOSE was answered --, its BEGIN went out before that COMMIT, landed in the block being ended, and the COMMIT ended
// it under the new stream; begun while that COMMIT was in flight, it opened a block whose record the ending stream let go as its own: both
// streams were told ok, the second block stayed open, and every statement after it ran in a block nobody ended. The first stream's row callback
// threw: its block is rolled back, whatever stream begins during its end (Huly QB-1283).
TEST(PgsqlStartupError, AStreamBegunWhileTheStreamsBlockEndsHasABlockOfItsOwn) {
    struct Row {
        std::string name;
        int         turns;        ///< after the first stream's CLOSE was answered; -1: once its COMMIT is read, held
        bool        first_throws; ///< the first stream's row callback throws: its block is rolled back
    };
    std::vector<Row> rows;
    for (int turns = 0; turns <= 4; ++turns)
        rows.push_back({std::to_string(turns) + " turn(s) after the first stream's CLOSE was answered", turns, false});
    rows.push_back({"while the first stream's COMMIT is in flight", -1, false});
    rows.push_back({"the first stream's row callback threw; the second begun at its sync point", 0, true});
    rows.push_back({"the first stream's row callback threw; the second begun 1 turn later", 1, true});
    for (auto const &row : rows) {
        SCOPED_TRACE(row.name);
        auto      commits = std::make_shared<int>(0), fetches = std::make_shared<int>(0);
        const int hold_commit = row.turns < 0 ? 1 : 0;
        TxSession s([commits, fetches, hold_commit, throws = row.first_throws](std::string const &text, int) {
            Wish w;
            if (text == "COMMIT" && ++*commits == hold_commit)
                w.hold = true; // the first stream's COMMIT, held until the second stream has begun
            if (text.rfind("FETCH", 0) == 0 && ++*fetches == 1)
                w.one_row = throws;
            return w;
        });
        auto      close_done = std::make_shared<bool>(false);
        s.db.on_query_complete([close_done](qb::pg::query_info const &info) {
            if (info.sql.rfind("CLOSE", 0) == 0)
                *close_done = true;
        });
        auto first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(one_stream(s.db, row.first_throws, {}, first));
        std::function<bool()> go    = row.turns < 0 ? std::function<bool()>{[&s] { return s.backend.saw("COMMIT"); }}
                                                    : std::function<bool()>{[close_done] { return *close_done; }};
        auto                  begun = std::make_shared<bool>(false);
        qb::io::async::coro_scheduler().spawn(one_stream_when(s.db, go, std::max(row.turns, 0), second, begun));
        if (row.turns < 0) {
            ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("COMMIT") != std::string::npos; }, 5s));
            // The second stream has begun -- it called query_stream() and waits -- while the COMMIT is held: a fact.
            ASSERT_TRUE(qb::pg::test::pump_until([begun] { return *begun; }, 5s));
            s.backend.release();
        }
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return *first != "<not told>" && *second != "<not told>"; }, 5s));
        qb::pg::test::pump_for(20ms);
        s.db.on_query_complete(nullptr);
        EXPECT_EQ(*first, row.first_throws ? "threw: the row callback refused" : "ok");
        EXPECT_EQ(*second, "ok");
        EXPECT_FALSE(s.db.in_transaction()) << "a block of the streams was left open";
        ASSERT_TRUE(s.db.execute(insert(9), qb::pg::discard_query, qb::pg::discard_error).await()) << "a statement after both";
        // Begun while the first stream still held its seat (its CLOSE answered, the stream not resumed yet), the second joins
        // its block, which the last one out ends; begun once that block is being ended, it has a block of its own.
        const std::string reads = first_words(s.backend.read()), end = row.first_throws ? "ROLLBACK" : "COMMIT";
        const std::string joined = "BEGIN DECLARE FETCH CLOSE DECLARE FETCH CLOSE " + end + " INSERT";
        const std::string own    = "BEGIN DECLARE FETCH CLOSE " + end + " BEGIN DECLARE FETCH CLOSE COMMIT INSERT";
        if (row.turns < 0) // begun while that block was being ended: a block of its own, never the one its COMMIT ends
            EXPECT_EQ(reads, own) << s.backend.read();
        else
            EXPECT_TRUE(reads == joined || reads == own) << s.backend.read();
    }
}

namespace startup_error_test {
/// One query_stream raced against a trigger that fires `turns` scheduler turns after `*go` reads true: the trigger
/// winning, the stream's frame is destroyed where it waits, as a caller's deadline or a lost when_any destroys it.
qb::io::async::task<void>
raced_stream(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await db.query_stream("SELECT g", 10, [](auto const &) {});
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
qb::io::async::task<void>
race_trigger(std::shared_ptr<bool> go, int turns) {
    while (!*go)
        co_await yield_step();
    for (int i = 0; i < turns; ++i)
        co_await yield_step();
}
qb::io::async::task<void>
one_stream_raced(qb::pg::tcp::database &db, std::shared_ptr<bool> go, int turns, std::shared_ptr<std::string> told) {
    auto r = co_await qb::io::async::when_any(raced_stream(db, told), race_trigger(std::move(go), turns));
    if (r.index == 1)
        *told = "destroyed where it waited";
}
} // namespace startup_error_test

// A stream whose frame is destroyed while it ends the streams' block -- a lost when_any, as a caller's deadline would,
// while it waits for the server's word on that block behind a statement of the application's -- leaves the block to the
// connection, which rolls it back. A stream begun meanwhile waits for that end: its BEGIN follows the ROLLBACK, never
// lands in the block being rolled back (Huly QB-1283).
TEST(PgsqlStartupError, AStreamThatWaitsForAnAbandonedStreamsBlockBeginsAfterItsEnd) {
    auto      closes = std::make_shared<int>(0);
    TxSession s([closes](std::string const &text, int) {
        Wish w;
        // The first stream's CLOSE, then the application's statement queued behind it: both held, so that the stream waits
        // at its sync point behind that statement when its frame is destroyed.
        w.hold = (text.rfind("CLOSE", 0) == 0 && ++*closes == 1) || text == "SELECT 'GUEST'"; // read in capitals
        return w;
    });
    auto      go    = std::make_shared<bool>(false);
    auto      first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go, 3, first));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("CLOSE") != std::string::npos; }, 5s));
    s.db.execute("SELECT 'guest'", qb::pg::discard_query, qb::pg::discard_error); // queued behind the CLOSE
    s.backend.release();                                                          // the CLOSE answered
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'GUEST'") != std::string::npos; }, 5s)) << s.backend.read();
    // The CLOSE was answered before the server read the statement behind it: the first stream, resumed one turn after
    // that answer, waits at its sync point. Three turns later its frame is destroyed there.
    *go = true;
    qb::io::async::coro_scheduler().spawn(one_stream_when(s.db, std::function<bool()>{[] { return true; }}, 0, second));
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    EXPECT_EQ(*first, "destroyed where it waited") << "the first stream ended before its frame was destroyed";
    s.backend.release(); // the application's statement answered
    ASSERT_TRUE(qb::pg::test::pump_until([&second] { return *second != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*second, "ok");
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN DECLARE FETCH CLOSE SELECT ROLLBACK BEGIN DECLARE FETCH CLOSE COMMIT") << s.backend.read();
}

int
main(int argc, char **argv) {
    qb::io::async::init();
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}

namespace startup_error_test {
/// A block opened by `begin()` -- the typed door, awaited in a coroutine of its own --, then held open.
qb::io::async::task<void>
typed_begin(qb::pg::tcp::database &db, bool &begun) {
    qb::pg::detail::Transaction &tr = db;
    (void) co_await tr.begin(qb::pg::transaction_mode{qb::pg::isolation_level::read_committed, true});
    begun = true;
}
} // namespace startup_error_test

// No BEGIN of a unit or of a stream reaches the server inside a block it did not open. A block is opened -- by begin()
// or a BEGIN in a string -- and, in the same pass, before its BEGIN is answered, a unit begins: the unit's entry finds no
// block yet, but at its BEGIN's turn the server has said a block is open, and that BEGIN -- its mode, its SET LOCAL --
// is not sent; the unit is refused, its body never runs. The fluent Begin's block is a node of its own, ended by its
// COMMIT before the unit's turn comes: the unit's BEGIN follows that COMMIT (Huly QB-1283).
TEST(PgsqlStartupError, NoUnitsBeginEntersABlockOpenedByAnotherDoor) {
    enum class Door { typed, fluent, string };
    for (const Door door : {Door::typed, Door::fluent, Door::string}) {
        SCOPED_TRACE(door == Door::typed ? "begin()" : door == Door::fluent ? "the fluent Begin" : "a BEGIN in a string");
        TxSession   s;
        bool        begun = false, ran = false, done = false;
        std::string unit = "<not told>";
        if (door == Door::typed)
            qb::io::async::coro_scheduler().spawn(typed_begin(s.db, begun));
        else if (door == Door::fluent)
            s.db.begin([&begun](auto &) { begun = true; }, [](auto const &) {});
        else
            s.db.execute("BEGIN", [&begun](qb::pg::detail::Transaction &, qb::pg::results) { begun = true; }, qb::pg::discard_error);
        qb::io::async::coro_scheduler().spawn(unit_of_work(s.db, insert(1), unit, ran, done));
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, kAnswerWait));
        qb::pg::test::pump_for(20ms);
        EXPECT_TRUE(begun) << "the premise: the other block's own BEGIN was answered";
        if (door == Door::fluent) {
            EXPECT_EQ(unit, "ok");
            EXPECT_EQ(first_words(s.backend.read()), "BEGIN COMMIT BEGIN INSERT COMMIT") << s.backend.read();
        } else {
            EXPECT_NE(unit, "ok") << "the unit ran in a block it did not open";
            EXPECT_FALSE(ran) << "the unit's body ran in a block it did not open";
            EXPECT_EQ(first_words(s.backend.read()), "BEGIN") << s.backend.read();
            EXPECT_TRUE(s.db.in_transaction());
        }
    }
}

namespace startup_error_test {
/// A block by `begin()`, then a row; what both were told.
qb::io::async::task<void>
typed_block_with_a_row(qb::pg::tcp::database &db, std::string &told, bool &done) {
    qb::pg::detail::Transaction &tr = db;
    auto                         b  = co_await tr.begin();
    auto                         i  = co_await tr.execute(insert(2));
    told = std::string{b.ok() ? "BEGIN ok" : "BEGIN failed"} + ", " + (i.ok() ? "row ok" : std::string{"row failed: "} + i.error().what());
    done = true;
}
/// A unit whose continuation disconnects the connection in the step it is told.
qb::io::async::task<void>
unit_then_disconnect(qb::pg::tcp::database &db, std::string &verdict, bool &body_ran, bool &done) {
    auto r  = co_await qb::pg::with_transaction(db, [&body_ran](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        body_ran = true;
        (void) co_await tr.execute(insert(1));
    });
    verdict = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    db.disconnect();
    done = true;
}
} // namespace startup_error_test

// A unit refused at its BEGIN's turn is told under the connection's completion counter; its owner that disconnects the
// connection in that very step -- the refusal's continuation -- ends it once the queue's step is over: the other
// coroutine's row, queued behind, is told it was not sent; nothing is read after the end (run under ASan) (Huly
// QB-1283).
TEST(PgsqlStartupError, AUnitRefusedAtItsTurnWhoseOwnerDisconnectsAtOnceLeavesNothingBehind) {
    TxSession   s;
    bool        a_done = false, u_done = false, ran = false;
    std::string a = "<not told>", u = "<not told>";
    qb::io::async::coro_scheduler().spawn(typed_block_with_a_row(s.db, a, a_done));
    qb::io::async::coro_scheduler().spawn(unit_then_disconnect(s.db, u, ran, u_done));
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return a_done && u_done; }, kAnswerWait));
    qb::pg::test::pump_for(20ms);
    EXPECT_NE(u.find("being begun or being rolled back"), std::string::npos) << u;
    EXPECT_FALSE(ran);
    EXPECT_EQ(a.substr(0, 20), "BEGIN ok, row failed") << a;
    EXPECT_EQ(s.db.state(), qb::io::connection_state::down);
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN") << s.backend.read();
}

namespace startup_error_test {
/// A unit whose body runs one query_stream on the unit's own connection: the stream finds the unit's block open at its
/// entry and is its guest. What the stream and the unit are told.
qb::io::async::task<void>
unit_with_a_stream(qb::pg::tcp::database &db, std::string &stream, std::string &unit, bool &done) {
    auto r = co_await qb::pg::with_transaction(db, [&db, &stream](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute(insert(1));
        auto s = co_await db.query_stream("SELECT g", 10, [](auto const &) {});
        stream = s.ok() ? std::string{"ok"} : std::string{s.error().what()};
    });
    unit   = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    done   = true;
}
} // namespace startup_error_test

namespace startup_error_test {
/// A query_stream of batches of one row (the scripted server answers each FETCH with one row): what it is told, how many
/// rows its callback saw. A failure reads `<what()> || <code> <severity> | <the server's own message>`.
qb::io::async::task<void>
stream_of_ones(qb::pg::tcp::database &db, std::shared_ptr<std::string> told, std::shared_ptr<int> rows) {
    auto r = co_await db.query_stream("SELECT g", 1, [rows](auto const &) { ++*rows; });
    if (r.ok()) {
        *told = "ok";
        co_return;
    }
    auto const &e = r.error();
    *told         = std::string{e.what()} + " || " + e.code + " " + e.severity + " | "
                    + (e.server_fields() ? e.server_fields()->message : std::string{"<no server fields>"});
}
/// A unit, then -- in its own coroutine, at its verdict -- a stream of 10-row batches: what that stream is told.
qb::io::async::task<void>
unit_then_a_stream(qb::pg::tcp::database &db, std::string &unit, bool &done, std::shared_ptr<std::string> next) {
    bool ran = false, unit_done = false;
    co_await unit_of_work(db, insert(1), unit, ran, unit_done);
    auto r = co_await db.query_stream("SELECT g", 10, [](auto const &) {});
    *next  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    done   = true;
}
/// A stream of 10-row batches whose first row's callback queues `then`: what it is told.
qb::io::async::task<void>
stream_queuing(qb::pg::tcp::database &db, std::vector<std::string> then, std::shared_ptr<std::string> told) {
    auto r = co_await db.query_stream("SELECT g", 10, [&db, then](auto const &) {
        for (auto const &sql : then)
            db.execute(sql, [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
    });
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
} // namespace startup_error_test

// No BEGIN of a stream enters a block it did not open, and a stream that meets an open block -- at its entry or at its
// BEGIN's turn -- is that block's guest. A unit and a stream begun in one pass: at the stream's entry no block is open;
// at its BEGIN's turn the unit's block is: that BEGIN is not sent, the stream joins the block, and the unit's COMMIT at
// its end ends it -- the client sees that end: nothing more of the stream is sent, and it is told so, with the rows it
// delivered (34000, no server fields). A stream begun in the unit's body and awaited there ends before the block:
// unchanged. One beside a block plain SQL opened joins it, its owner ends it. The scripted server keeps the cursors' fate
// (Huly QB-1283).
TEST(PgsqlStartupError, NoStreamsBeginEntersAUnitsBlock) {
    auto seen_end = [](int cursor, int rows) {
        return "query_stream: the block of this stream's cursor \"qb_stream_cursor_" + std::to_string(cursor)
               + "\" ended before the stream did -- nothing more of the stream was sent; " + std::to_string(rows)
               + " row(s) delivered || 34000 ERROR | <no server fields>";
    };
    // Nothing of a stream after the block's end: no FETCH and no CLOSE read after the first COMMIT.
    auto nothing_after_commit = [](std::string const &words) {
        const auto at = words.find("COMMIT");
        return at == std::string::npos || (words.find("FETCH", at) == std::string::npos && words.find("CLOSE", at) == std::string::npos);
    };
    auto ones = [](std::string const &text, int) {
        Wish w;
        w.one_row = text.rfind("FETCH", 0) == 0;
        return w;
    };
    {
        SCOPED_TRACE("a unit and a stream in one pass: a guest at its BEGIN's turn, told when the unit's COMMIT ends it");
        TxSession   s(ones);
        bool        ran = false, done = false;
        std::string unit = "<not told>";
        auto        told = std::make_shared<std::string>("<not told>");
        auto        rows = std::make_shared<int>(0);
        qb::io::async::coro_scheduler().spawn(unit_of_work(s.db, insert(1), unit, ran, done));
        qb::io::async::coro_scheduler().spawn(stream_of_ones(s.db, told, rows));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return done && *told != "<not told>"; }, kAnswerWait));
        EXPECT_EQ(unit, "ok");
        EXPECT_EQ(*told, seen_end(0, *rows));
        const std::string words = first_words(s.backend.read());
        EXPECT_EQ(words.substr(0, 14), "BEGIN INSERT D") << s.backend.read();
        EXPECT_EQ(std::count(words.begin(), words.end(), 'B'), 1) << "a second BEGIN: " << s.backend.read();
        EXPECT_TRUE(nothing_after_commit(words)) << s.backend.read();
        EXPECT_FALSE(s.db.in_transaction());
    }
    {
        SCOPED_TRACE("a unit and two streams in one pass: the second joined the first; both guests, both told");
        TxSession   s(ones);
        bool        ran = false, done = false;
        std::string unit = "<not told>";
        auto        a = std::make_shared<std::string>("<not told>"), b = std::make_shared<std::string>("<not told>");
        auto        rows_a = std::make_shared<int>(0), rows_b = std::make_shared<int>(0);
        qb::io::async::coro_scheduler().spawn(unit_of_work(s.db, insert(1), unit, ran, done));
        qb::io::async::coro_scheduler().spawn(stream_of_ones(s.db, a, rows_a));
        qb::io::async::coro_scheduler().spawn(stream_of_ones(s.db, b, rows_b));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return done && *a != "<not told>" && *b != "<not told>"; }, kAnswerWait));
        EXPECT_EQ(unit, "ok");
        EXPECT_EQ(*a, seen_end(0, *rows_a));
        EXPECT_EQ(*b, seen_end(1, *rows_b));
        const std::string words = first_words(s.backend.read());
        EXPECT_EQ(std::count(words.begin(), words.end(), 'B'), 1) << "a second BEGIN: " << s.backend.read();
        EXPECT_TRUE(nothing_after_commit(words)) << s.backend.read();
    }
    {
        SCOPED_TRACE("a unit and a stream in one pass, then a stream: the guest held no seat, the next opens a block of its own");
        TxSession   s(ones);
        bool        ran = false, done = false;
        std::string unit = "<not told>";
        auto        told = std::make_shared<std::string>("<not told>"), next = std::make_shared<std::string>("<not told>");
        auto        rows = std::make_shared<int>(0);
        qb::io::async::coro_scheduler().spawn(unit_of_work(s.db, insert(1), unit, ran, done));
        qb::io::async::coro_scheduler().spawn(stream_of_ones(s.db, told, rows));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return done && *told != "<not told>"; }, kAnswerWait));
        qb::io::async::coro_scheduler().spawn(one_stream_when(s.db, [] { return true; }, 0, next));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return *next != "<not told>"; }, kAnswerWait));
        EXPECT_EQ(*told, seen_end(0, *rows));
        EXPECT_NE(*next, "<not told>");
        const std::string words = first_words(s.backend.read());
        const auto        last  = words.rfind("COMMIT");
        EXPECT_NE(words.find("BEGIN DECLARE", words.find("COMMIT")), std::string::npos) << "the next stream's own block: " << s.backend.read();
        EXPECT_NE(last, std::string::npos);
    }
    {
        SCOPED_TRACE("a unit and a stream in one pass; the unit's coroutine begins a stream at its verdict: a block of its own");
        TxSession   s(ones);
        bool        done = false;
        std::string unit = "<not told>";
        auto        told = std::make_shared<std::string>("<not told>"), next = std::make_shared<std::string>("<not told>");
        auto        rows = std::make_shared<int>(0);
        qb::io::async::coro_scheduler().spawn(unit_then_a_stream(s.db, unit, done, next));
        qb::io::async::coro_scheduler().spawn(stream_of_ones(s.db, told, rows));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return done && *told != "<not told>"; }, kAnswerWait));
        EXPECT_EQ(unit, "ok");
        EXPECT_EQ(*told, seen_end(0, *rows));
        EXPECT_EQ(*next, "ok") << s.backend.read();
        const std::string words = first_words(s.backend.read());
        EXPECT_NE(words.find("BEGIN DECLARE", words.find("COMMIT")), std::string::npos) << "the next stream's own block: " << s.backend.read();
    }
    {
        SCOPED_TRACE("a guest of a plain block whose callback queues COMMIT and BEGIN: its CLOSE is dropped, the next block untouched");
        TxSession s(ones);
        auto      told = std::make_shared<std::string>("<not told>");
        s.db.execute("BEGIN", [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.db.in_transaction(); }, kAnswerWait));
        qb::io::async::coro_scheduler().spawn(stream_queuing(s.db, {"COMMIT", "BEGIN"}, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return *told != "<not told>"; }, kAnswerWait));
        std::string insert = "<not told>";
        s.db.execute(
            "INSERT INTO T VALUES (1)", [&insert](qb::pg::detail::Transaction &, qb::pg::results) { insert = "ok"; },
            [&insert](qb::pg::error::db_error const &e) { insert = e.code; });
        ASSERT_TRUE(qb::pg::test::pump_until([&insert] { return insert != "<not told>"; }, kAnswerWait));
        EXPECT_EQ(*told, "ok") << "its one row delivered, nothing left to close";
        EXPECT_EQ(insert, "ok") << s.backend.read();
        EXPECT_TRUE(nothing_after_commit(first_words(s.backend.read()))) << s.backend.read();
    }
    {
        SCOPED_TRACE("a stream of its own block, ended under it by another coroutine's COMMIT: the client saw that end");
        TxSession s(ones);
        auto      told = std::make_shared<std::string>("<not told>");
        auto      rows = std::make_shared<int>(0);
        qb::io::async::coro_scheduler().spawn(stream_of_ones(s.db, told, rows));
        ASSERT_TRUE(qb::pg::test::pump_until([&rows] { return *rows >= 1; }, kAnswerWait));
        s.db.execute("COMMIT", [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return *told != "<not told>"; }, kAnswerWait));
        EXPECT_EQ(*told, seen_end(0, *rows));
        EXPECT_TRUE(nothing_after_commit(first_words(s.backend.read()))) << s.backend.read();
    }
    {
        SCOPED_TRACE("a guest of a plain block: at its first row the block is taken from it; what is sent, what it is told");
        struct Take {
            char const *sql;
            bool        seen;        ///< the client sees the block's end
            bool        server_said; ///< the server's 34000 tells it (its block lives, or the end is not seen)
        };
        for (auto const &take :
             {Take{"COMMIT", true, false}, Take{"SELECT 1; COMMIT; BEGIN", true, false}, Take{"COMMIT AND CHAIN", true, false},
              Take{"SELECT 1; ROLLBACK", true, false}, Take{"SELECT 1; ROLLBACK; BEGIN", false, true}, Take{"CLOSE ALL", false, true},
              Take{"ROLLBACK TO SAVEPOINT SP", false, true}}) {
            SCOPED_TRACE(take.sql);
            TxSession s(ones);
            auto      told = std::make_shared<std::string>("<not told>");
            auto      rows = std::make_shared<int>(0);
            s.db.execute("BEGIN", [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
            s.db.execute("SAVEPOINT SP", [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
            ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.db.in_transaction(); }, kAnswerWait));
            qb::io::async::coro_scheduler().spawn(stream_of_ones(s.db, told, rows));
            ASSERT_TRUE(qb::pg::test::pump_until([&rows] { return *rows >= 1; }, kAnswerWait));
            s.db.execute(take.sql, [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
            ASSERT_TRUE(qb::pg::test::pump_until([&] { return *told != "<not told>"; }, kAnswerWait));
            const std::string reads = s.backend.read();
            const auto        at    = reads.find(take.sql);
            ASSERT_NE(at, std::string::npos) << reads;
            const std::string after = first_words(reads.substr(at + std::string{take.sql}.size()));
            if (take.seen) {
                EXPECT_EQ(*told, seen_end(0, *rows));
                EXPECT_EQ(after.find("FETCH"), std::string::npos) << "a FETCH after its block's end: " << reads;
            } else {
                const std::string words = "cursor \"QB_STREAM_CURSOR_0\" does not exist";
                EXPECT_EQ(*told, words + " || 34000 ERROR | " + words);
                EXPECT_NE(after.find("FETCH"), std::string::npos) << reads;
            }
            EXPECT_EQ(after.find("CLOSE"), std::string::npos) << "a CLOSE after its block's end or the server's 34000: " << reads;
        }
    }
    {
        SCOPED_TRACE("a stream begun while its block's COMMIT is queued: nothing of it sent");
        TxSession s(ones);
        auto      told = std::make_shared<std::string>("<not told>");
        auto      rows = std::make_shared<int>(0);
        s.db.execute("BEGIN", [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.db.in_transaction(); }, kAnswerWait));
        s.db.execute("COMMIT", [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
        qb::io::async::coro_scheduler().spawn(stream_of_ones(s.db, told, rows));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return *told != "<not told>"; }, kAnswerWait));
        EXPECT_EQ(*told, seen_end(0, 0));
        EXPECT_EQ(first_words(s.backend.read()), "BEGIN COMMIT") << s.backend.read();
    }
    {
        SCOPED_TRACE("a stream awaited in the unit's body: its guest, unchanged");
        TxSession   s;
        bool        done = false;
        std::string unit = "<not told>", stream = "<not told>";
        qb::io::async::coro_scheduler().spawn(unit_with_a_stream(s.db, stream, unit, done));
        ASSERT_TRUE(qb::pg::test::pump_until([&done] { return done; }, kAnswerWait));
        EXPECT_EQ(stream, "ok");
        EXPECT_EQ(unit, "ok");
        EXPECT_EQ(first_words(s.backend.read()), "BEGIN INSERT DECLARE FETCH CLOSE COMMIT") << s.backend.read();
    }
    {
        SCOPED_TRACE("a block plain SQL opened, and a stream in one pass: it joins, the block's owner ends it");
        TxSession s;
        bool      begun = false;
        auto      told  = std::make_shared<std::string>("<not told>");
        s.db.execute("BEGIN", [&begun](qb::pg::detail::Transaction &, qb::pg::results) { begun = true; }, qb::pg::discard_error);
        qb::io::async::coro_scheduler().spawn(one_stream(s.db, false, {}, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return *told != "<not told>"; }, kAnswerWait));
        EXPECT_TRUE(begun);
        EXPECT_EQ(*told, "ok");
        EXPECT_EQ(first_words(s.backend.read()), "BEGIN DECLARE FETCH CLOSE") << s.backend.read();
        EXPECT_TRUE(s.db.in_transaction()) << "the block plain SQL opened is its owner's to end";
    }
}

namespace startup_error_test {
/// `turns` scheduler turns from now, queues `then` on `db`; `*queued` once it did.
qb::io::async::task<void>
queue_after(qb::pg::tcp::database &db, int turns, std::vector<std::string> then, std::shared_ptr<bool> queued) {
    for (int i = 0; i < turns; ++i)
        co_await yield_step();
    for (auto const &sql : then)
        db.execute(sql, [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
    *queued = true;
}
/// The first word of each statement the server read from the first one that is `sql` on.
std::string
read_from(std::string const &reads, std::string const &sql) {
    const auto at = reads.find(sql);
    return at == std::string::npos ? "<" + sql + " not read>" : first_words(reads.substr(at));
}
} // namespace startup_error_test

// What the streams send for their own block after another coroutine's string ended it, at four moments. A statement of
// the streams' block -- its FETCH, the last one out's COMMIT or ROLLBACK, the ROLLBACK of a frame destroyed while it
// waits or before its BEGIN was answered -- goes on the wire only while, at its turn, the count of block ends the client
// saw is its block's and the record the connection keeps of it says it lives. Six strings: a COMMIT or ROLLBACK AND
// CHAIN first in its string (counted, the record armed again on the chained block), "SELECT 1; COMMIT; BEGIN" (counted,
// the record ended at the BEGIN's tag), "SELECT 1; ROLLBACK; BEGIN" (not counted -- a later ROLLBACK's tag is ROLLBACK
// TO SAVEPOINT's too --, the record ended), "SELECT 1; COMMIT AND CHAIN" (counted, armed again), "SELECT 1; ROLLBACK AND
// CHAIN" (neither: the client cannot see that end). Each cell asserts what the server read from the string on and
// whether a block is open after. Five strings: nothing of the streams after the string, the block the string opened or
// chained left open. The last one, pinned: the stream's FETCH goes into the chained block and fails it (34000), the last
// one out's COMMIT or ROLLBACK goes into it and ends it. v3.3.0, run on PostgreSQL 18.7 with COMMIT AND CHAIN, sent its
// FETCH and CLOSE into the chained block, then its ROLLBACK, or its COMMIT, answered ROLLBACK (Huly QB-1283).
TEST(PgsqlStartupError, TheStreamsSendForTheirBlockOnlyWhileTheClientReadsItAsTheirs) {
    struct Form {
        char const *sql;
        bool        seen; ///< the client sees the end: counted, or the record ended
    };
    const Form forms[] = {{"COMMIT AND CHAIN", true},          {"ROLLBACK AND CHAIN", true},         {"SELECT 1; COMMIT; BEGIN", true},
                          {"SELECT 1; ROLLBACK; BEGIN", true}, {"SELECT 1; COMMIT AND CHAIN", true}, {"SELECT 1; ROLLBACK AND CHAIN", false}};
    enum class Moment { fetching, decided_before, destroyed_waiting, destroyed_before_begin };
    const std::pair<Moment, char const *> moments[] = {
        {Moment::fetching, "the stream fetching"},
        {Moment::decided_before, "the last one out's decision taken before the string was answered"},
        {Moment::destroyed_waiting, "its frame destroyed where it waits, the string queued before"},
        {Moment::destroyed_before_begin, "its frame destroyed before its BEGIN was answered, the string queued behind it"}
    };
    auto queue = [](TxSession &s, std::string const &sql) {
        s.db.execute(sql, [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
    };
    auto first_word = [](std::string const &sql) {
        return sql.substr(0, sql.find(' '));
    };
    for (auto const &[moment, said] : moments) {
        for (auto const &form : forms) {
            SCOPED_TRACE(std::string{said} + " | " + form.sql);
            const std::string sql  = form.sql;
            std::string       told = "<not told>";
            std::string       reads;
            bool              open_after = false;
            switch (moment) {
                case Moment::fetching: {
                    TxSession s([](std::string const &text, int) {
                        Wish w;
                        w.one_row = text.rfind("FETCH", 0) == 0;
                        return w;
                    });
                    auto      t    = std::make_shared<std::string>("<not told>");
                    auto      rows = std::make_shared<int>(0);
                    qb::io::async::coro_scheduler().spawn(stream_of_ones(s.db, t, rows));
                    ASSERT_TRUE(qb::pg::test::pump_until([&rows] { return *rows >= 1; }, kAnswerWait));
                    queue(s, sql);
                    ASSERT_TRUE(qb::pg::test::pump_until([&t] { return *t != "<not told>"; }, kAnswerWait)) << s.backend.read();
                    qb::pg::test::pump_for(20ms);
                    told       = *t;
                    reads      = s.backend.read();
                    open_after = s.db.in_transaction();
                    if (form.seen)
                        EXPECT_EQ(told.substr(0, 46), "query_stream: the block of this stream's curso") << told;
                    else
                        EXPECT_EQ(told,
                                  "cursor \"QB_STREAM_CURSOR_0\" does not exist || 34000 ERROR | cursor \"QB_STREAM_CURSOR_0\" does not exist");
                } break;
                case Moment::decided_before: {
                    auto      closes = std::make_shared<int>(0);
                    TxSession s([closes](std::string const &text, int) {
                        Wish w;
                        w.hold = (text.rfind("CLOSE", 0) == 0 && ++*closes == 1) || text == "SELECT 'APP'"; // read in capitals
                        return w;
                    });
                    auto      t      = std::make_shared<std::string>("<not told>");
                    auto      queued = std::make_shared<bool>(false);
                    qb::io::async::coro_scheduler().spawn(one_stream(s.db, false, {}, t));
                    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("CLOSE") != std::string::npos; }, 5s));
                    queue(s, "SELECT 'app'"); // behind the CLOSE
                    s.backend.release();      // the CLOSE answered
                    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'APP'") != std::string::npos; }, 5s));
                    // The stream, resumed one turn after its CLOSE's answer, waits at its sync point behind the held statement;
                    // three turns later the string is queued behind that sync point.
                    qb::io::async::coro_scheduler().spawn(queue_after(s.db, 3, {sql}, queued));
                    ASSERT_TRUE(qb::pg::test::pump_until([&queued] { return *queued; }, 5s));
                    s.backend.release(); // the held statement answered: the sync point's turn, then the string's
                    ASSERT_TRUE(qb::pg::test::pump_until([&t] { return *t != "<not told>"; }, 5s)) << s.backend.read();
                    qb::pg::test::pump_for(20ms);
                    told       = *t;
                    reads      = s.backend.read();
                    open_after = s.db.in_transaction();
                    EXPECT_EQ(told, "ok") << "every row delivered";
                } break;
                case Moment::destroyed_waiting:
                case Moment::destroyed_before_begin: {
                    const bool waiting = moment == Moment::destroyed_waiting;
                    auto       held    = std::make_shared<int>(0);
                    TxSession  s([held, waiting](std::string const &text, int) {
                        Wish w;
                        w.hold = waiting ? (text.rfind("CLOSE", 0) == 0 && ++*held == 1) || text == "SELECT 'GUEST'"
                                         : text.rfind("BEGIN", 0) == 0 && ++*held == 1; // the stream's BEGIN
                        return w;
                    });
                    auto       go    = std::make_shared<bool>(false);
                    auto       first = std::make_shared<std::string>("<not told>");
                    qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go, waiting ? 3 : 0, first));
                    char const *held_at = waiting ? "CLOSE" : "BEGIN";
                    ASSERT_TRUE(qb::pg::test::pump_until([&s, held_at] { return s.backend.read().find(held_at) != std::string::npos; }, 5s));
                    if (waiting) {
                        queue(s, "SELECT 'guest'"); // behind the CLOSE, then the string
                        queue(s, sql);
                        s.backend.release(); // the CLOSE answered
                        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'GUEST'") != std::string::npos; }, 5s));
                        // The stream, resumed one turn after its CLOSE's answer, waits at its sync point behind the string;
                        // three turns later its frame is destroyed there.
                    } else {
                        queue(s, sql); // behind the stream's BEGIN, not answered
                    }
                    *go = true;
                    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
                    EXPECT_EQ(*first, "destroyed where it waited") << "the stream ended before its frame was destroyed";
                    s.backend.release(); // the held statement answered: the string, then what the streams queued
                    ASSERT_TRUE(qb::pg::test::pump_until([&s, &sql] { return s.backend.read().find(sql) != std::string::npos; }, 5s))
                        << s.backend.read();
                    qb::pg::test::pump_for(20ms);
                    told       = *first;
                    reads      = s.backend.read();
                    open_after = s.db.in_transaction();
                } break;
            }
            std::string after = first_word(sql);
            if (!form.seen)
                after += moment == Moment::fetching ? " FETCH ROLLBACK" : moment == Moment::decided_before ? " COMMIT" : " ROLLBACK";
            EXPECT_EQ(read_from(reads, sql), after) << reads;
            EXPECT_EQ(open_after, form.seen) << (form.seen ? "the block the string opened or chained, its owner's, was ended"
                                                           : "pinned: the "
                                                             "streams ended it")
                                             << " -- " << reads;
        }
    }
}

// A TLS option is applied or refused, never ignored. ssl_verify=full asks the server's certificate to be verified; on
// a type that makes no TLS -- tcp::database, whose link is cleartext, a socket's included -- no link could verify it:
// refused before any link, naming the TLS type, in the string and on the struct alike, as channel_binding=require is.
// Through 3.3.0, and on this line before, such a connection came up READY in cleartext, unverified, without a word.
// `none` is what such a link does; a value cast into the enumeration is refused on either type, naming it (Huly
// QB-1283).
TEST(PgsqlStartupError, SslVerifyFullOnATypeThatMakesNoTlsIsRefusedBeforeAnyLink) {
    for (const bool in_string : {true, false}) {
        SCOPED_TRACE(in_string ? "?ssl_verify=full in the string" : "ssl_verify = full on the struct");
        qb::io::tcp::listener listener;
        ASSERT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        const std::string dsn     = "tcp://test:test@127.0.0.1:" + std::to_string(listener.local_endpoint().port()) + "[test]";
        auto              options = qb::pg::connection_options::parse(in_string ? dsn + "?ssl_verify=full" : dsn);
        if (!in_string)
            options.ssl_verify = qb::pg::ssl_verify_mode::full;
        ASSERT_EQ(options.ssl_verify, qb::pg::ssl_verify_mode::full);
        qb::pg::tcp::database db;
        EXPECT_FALSE(qb::io::async::run_sync(db.connect(options)));
        EXPECT_NE(std::string{db.error().what()}.find("ssl_verify=full, and this connection is not TLS"), std::string::npos)
            << db.error().what();
        EXPECT_NE(std::string{db.error().what()}.find("tcp::ssl::database"), std::string::npos) << db.error().what();
        EXPECT_EQ(db.down_reason(), qb::io::down_reason::handshake_refused);
        EXPECT_LE(qb::io::socket::handle_read_ready(listener.native_handle(), 200ms), 0) << "a link was made";
        if (in_string) { // connect(dsn), the string form, answers the same
            qb::pg::tcp::database by_string;
            EXPECT_FALSE(qb::io::async::run_sync(by_string.connect(dsn + "?ssl_verify=full")));
            EXPECT_NE(std::string{by_string.error().what()}.find("this connection is not TLS"), std::string::npos);
        }
        listener.disconnect();
    }
    for (const bool tls : {false, true}) {
#ifndef QB_HAS_SSL
        if (tls)
            continue; // no TLS type in a build without OpenSSL
#endif
        SCOPED_TRACE(tls ? "a value cast into ssl_verify_mode, on the TLS type" : "a value cast into ssl_verify_mode, on the cleartext type");
        qb::io::tcp::listener listener;
        ASSERT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        auto options =
            qb::pg::connection_options::parse("tcp://test:test@127.0.0.1:" + std::to_string(listener.local_endpoint().port()) + "[test]");
        options.ssl_verify = static_cast<qb::pg::ssl_verify_mode>(7);
        std::string why;
        if (tls) {
#ifdef QB_HAS_SSL
            qb::pg::tcp::ssl::database db;
            EXPECT_FALSE(qb::io::async::run_sync(db.connect(options)));
            why = db.error().what();
#endif
        } else {
            qb::pg::tcp::database db;
            EXPECT_FALSE(qb::io::async::run_sync(db.connect(options)));
            why = db.error().what();
        }
        EXPECT_EQ(why, "invalid ssl_verify value: 7 (none or full)");
        EXPECT_LE(qb::io::socket::handle_read_ready(listener.native_handle(), 200ms), 0) << "a link was made";
        listener.disconnect();
    }
    {
        SCOPED_TRACE("ssl_verify=none on a cleartext type: what its link does");
        Backend backend({{say(authentication_ok()), say(ready_for_query()), read_until_closed()}});
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        EXPECT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn() + "?ssl_verify=none"))) << db.error().what();
        db.disconnect();
        (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, kAnswerWait);
        backend.join();
    }
}

namespace startup_error_test {
/// A query_stream of batches of one row raced against a trigger `turns` scheduler turns after `*go` reads true: the
/// trigger winning, the stream's frame is destroyed where it waits, as a caller's deadline or a lost when_any destroys
/// it. `on_first_row`, if set, runs at its first row.
qb::io::async::task<void>
raced_ones(qb::pg::tcp::database &db, std::shared_ptr<std::string> told, std::function<void()> on_first_row) {
    int  rows = 0;
    auto r    = co_await db.query_stream("SELECT g", 1, [&rows, on_first_row](auto const &) {
        if (++rows == 1 && on_first_row)
            on_first_row();
    });
    *told     = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
qb::io::async::task<void>
ones_raced(qb::pg::tcp::database &db, std::shared_ptr<bool> go, int turns, std::shared_ptr<std::string> told,
           std::function<void()> on_first_row = {}) {
    auto r = co_await qb::io::async::when_any(raced_ones(db, told, std::move(on_first_row)), race_trigger(std::move(go), turns));
    if (r.index == 1)
        *told = "destroyed where it waited";
}
/// A stream of batches of one row begun at once, `*begun` set as query_stream() is called: what it is told, in
/// stream_of_ones()'s words, and how many rows it delivered.
qb::io::async::task<void>
ones_begun(qb::pg::tcp::database &db, std::shared_ptr<std::string> told, std::shared_ptr<int> rows, std::shared_ptr<bool> begun) {
    *begun = true;
    co_await stream_of_ones(db, std::move(told), std::move(rows));
}
/// The responder's rule for the second stream's cursor ("QB_STREAM_CURSOR_<n>"): its first two FETCHes answer one row
/// each, the third none -- two rows delivered.
inline bool
two_rows_for(std::string const &text, std::string const &cursor, int &fetches) {
    return text == "FETCH 1 FROM " + cursor && ++fetches <= 2;
}
} // namespace startup_error_test

// A stream begun after another stream's frame was destroyed -- a retry after a deadline, the most ordinary program that
// destroys a stream -- is never a guest of the block that destruction abandons: it waits for that block's ROLLBACK to
// be answered, then delivers its rows in a block of its own. At each moment the frame can be destroyed at (its BEGIN
// queued behind another statement, not sent; a FETCH in flight; its next FETCH queued behind another statement; its
// CLOSE in flight), the second stream is told ok with its two rows, and the server read the whole of what is asserted.
// Before, it was made a guest of the abandoned block, whose ROLLBACK ran before its DECLARE: told the client's 34000,
// nothing of it sent, 0 rows (Huly QB-1283).
TEST(PgsqlStartupError, AStreamBegunAfterAStreamWasDestroyedDeliversItsRowsInABlockOfItsOwn) {
    enum class At { begin_queued, fetch_in_flight, between_fetches, close_in_flight };
    for (const At at : {At::begin_queued, At::fetch_in_flight, At::between_fetches, At::close_in_flight}) {
        SCOPED_TRACE(at == At::begin_queued      ? "its BEGIN queued behind another statement, not sent"
                     : at == At::fetch_in_flight ? "a FETCH in flight"
                     : at == At::between_fetches ? "its next FETCH queued behind another statement"
                                                 : "its CLOSE in flight");
        auto                  firsts = std::make_shared<int>(0), seconds = std::make_shared<int>(0);
        TxSession             s([at, firsts, seconds](std::string const &text, int) {
            Wish w;
            if (text == "FETCH 1 FROM QB_STREAM_CURSOR_0") {
                w.one_row = true; // the first stream fetches row after row
                w.hold    = at == At::fetch_in_flight && ++*firsts == 2;
            }
            w.one_row = w.one_row || two_rows_for(text, "QB_STREAM_CURSOR_1", *seconds);
            w.hold    = w.hold || text == "SELECT 'BUSY'" || (at == At::close_in_flight && text == "CLOSE QB_STREAM_CURSOR_0");
            return w;
        });
        auto                  go    = std::make_shared<bool>(false);
        auto                  first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
        auto                  rows  = std::make_shared<int>(0);
        auto                  begun = std::make_shared<bool>(false);
        std::function<void()> on_first_row;
        if (at == At::between_fetches) // its next FETCH queued behind this statement
            on_first_row = [&s] {
                s.db.execute("SELECT 'busy'", qb::pg::discard_query, qb::pg::discard_error);
            };
        if (at == At::begin_queued)
            s.db.execute("SELECT 'busy'", qb::pg::discard_query, qb::pg::discard_error); // its BEGIN queued behind it
        qb::io::async::coro_scheduler().spawn(at == At::close_in_flight ? one_stream_raced(s.db, go, 3, first)
                                                                        : ones_raced(s.db, go, 3, first, on_first_row));
        const std::string waits_at = at == At::begin_queued      ? "'BUSY'"
                                     : at == At::fetch_in_flight ? "FETCH 1 FROM QB_STREAM_CURSOR_0 | FETCH 1 FROM QB_STREAM_CURSOR_0"
                                     : at == At::between_fetches ? "'BUSY'"
                                                                 : "CLOSE";
        ASSERT_TRUE(qb::pg::test::pump_until([&s, &waits_at] { return s.backend.read().find(waits_at) != std::string::npos; }, 5s))
            << s.backend.read();
        *go = true;
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
        EXPECT_EQ(*first, "destroyed where it waited");
        qb::io::async::coro_scheduler().spawn(ones_begun(s.db, second, rows, begun));
        ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun; }, 5s));
        qb::pg::test::pump_for(20ms);
        s.backend.release(); // what held the first stream answered
        ASSERT_TRUE(qb::pg::test::pump_until([&second] { return *second != "<not told>"; }, 5s)) << s.backend.read();
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(*second, "ok") << s.backend.read();
        EXPECT_EQ(*rows, 2);
        EXPECT_FALSE(s.db.in_transaction());
        // The second stream's block; the first stream's BEGIN, queued and not sent at its destruction, is never sent.
        const std::string own = "BEGIN DECLARE FETCH FETCH FETCH CLOSE COMMIT";
        EXPECT_EQ(first_words(s.backend.read()), at == At::begin_queued      ? "SELECT " + own
                                                 : at == At::fetch_in_flight ? "BEGIN DECLARE FETCH FETCH ROLLBACK " + own
                                                 : at == At::between_fetches ? "BEGIN DECLARE FETCH SELECT FETCH ROLLBACK " + own
                                                                             : "BEGIN DECLARE FETCH CLOSE ROLLBACK " + own)
            << s.backend.read();
    }
}

// The same, the first stream's frame destroyed while its BEGIN was sent and not answered: the second stream, begun before
// that answer, waits for the ROLLBACK the BEGIN's answer queues, then opens a block of its own (Huly QB-1283).
TEST(PgsqlStartupError, AStreamBegunAfterAStreamDestroyedBeforeItsBeginWasAnsweredRunsInABlockOfItsOwn) {
    auto      held = std::make_shared<int>(0);
    TxSession s([held](std::string const &text, int) {
        Wish w;
        w.hold = text.rfind("BEGIN", 0) == 0 && ++*held == 1; // the first stream's BEGIN, held
        return w;
    });
    auto      go    = std::make_shared<bool>(false);
    auto      first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
    auto      begun = std::make_shared<bool>(false);
    qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go, 0, first));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
    *go = true;
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    EXPECT_EQ(*first, "destroyed where it waited");
    qb::io::async::coro_scheduler().spawn(one_stream_when(s.db, std::function<bool()>{[] { return true; }}, 0, second, begun));
    ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun; }, 5s));
    qb::pg::test::pump_for(20ms);
    s.backend.release(); // the first stream's BEGIN answered
    ASSERT_TRUE(qb::pg::test::pump_until([&second] { return *second != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*second, "ok") << s.backend.read();
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN ROLLBACK BEGIN DECLARE FETCH CLOSE COMMIT") << s.backend.read();
}

// Two streams begun while the block a destroyed stream abandoned is being ended: both wait for its ROLLBACK, then share
// one block -- the first to go on queues its BEGIN, and the second, finding the streams' block queued, joins it --, and
// both deliver their rows; the last one out commits it (Huly QB-1283).
TEST(PgsqlStartupError, TwoStreamsBegunWhileAnAbandonedBlockIsEndedDeliverTheirRowsInOneBlock) {
    auto      held = std::make_shared<int>(0), b = std::make_shared<int>(0), c = std::make_shared<int>(0);
    TxSession s([held, b, c](std::string const &text, int) {
        Wish w;
        w.hold    = text.rfind("BEGIN", 0) == 0 && ++*held == 1;
        w.one_row = two_rows_for(text, "QB_STREAM_CURSOR_1", *b) || two_rows_for(text, "QB_STREAM_CURSOR_2", *c);
        return w;
    });
    auto      go    = std::make_shared<bool>(false);
    auto      first = std::make_shared<std::string>("<not told>");
    auto      told  = std::vector{std::make_shared<std::string>("<not told>"), std::make_shared<std::string>("<not told>")};
    auto      rows  = std::vector{std::make_shared<int>(0), std::make_shared<int>(0)};
    auto      begun = std::vector{std::make_shared<bool>(false), std::make_shared<bool>(false)};
    qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go, 0, first));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
    *go = true;
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    for (std::size_t i = 0; i < 2; ++i)
        qb::io::async::coro_scheduler().spawn(ones_begun(s.db, told[i], rows[i], begun[i]));
    ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun[0] && *begun[1]; }, 5s));
    qb::pg::test::pump_for(20ms);
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told[0] != "<not told>" && *told[1] != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(*told[i], "ok") << s.backend.read();
        EXPECT_EQ(*rows[i], 2);
    }
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN ROLLBACK BEGIN DECLARE DECLARE FETCH FETCH FETCH FETCH FETCH FETCH CLOSE CLOSE COMMIT")
        << s.backend.read();
}

// A stream that waits for the end of a block a destroyed stream abandoned is let go when the connection ends meanwhile --
// disconnect(), the link lost under the held BEGIN, a server's FATAL (57P01, as pg_terminate_backend()) --: it is
// refused exactly as a statement queued at that moment is, one text by the one function that writes it, whatever ended
// the session; and no coroutine is left suspended (Huly QB-1283).
TEST(PgsqlStartupError, AStreamWaitingForAnAbandonedBlocksEndIsToldTheConnectionsEnd) {
    enum class End { disconnected, lost, fatal };
    for (const End end : {End::disconnected, End::lost, End::fatal}) {
        SCOPED_TRACE(end == End::disconnected ? "disconnect() while the second stream waits"
                     : end == End::lost       ? "the link lost under the first stream's BEGIN"
                                              : "a FATAL under the first stream's BEGIN");
        const auto frames = qb::io::async::coro_scheduler().active_count();
        {
            auto      held = std::make_shared<int>(0);
            TxSession s([held, end](std::string const &text, int) {
                Wish w;
                w.hold  = text.rfind("BEGIN", 0) == 0 && ++*held == 1;
                w.close = w.hold && end == End::lost;  // released, the backend ends the link without an answer
                w.fatal = w.hold && end == End::fatal; // released, it answers a FATAL, then ends the link
                return w;
            });
            auto      go    = std::make_shared<bool>(false);
            auto      first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
            auto      rows  = std::make_shared<int>(0);
            auto      begun = std::make_shared<bool>(false);
            qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go, 0, first));
            ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
            *go = true;
            ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
            qb::io::async::coro_scheduler().spawn(ones_begun(s.db, second, rows, begun));
            ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun; }, 5s));
            qb::pg::test::pump_for(20ms);
            if (end == End::disconnected)
                s.db.disconnect();
            else
                s.backend.release();
            ASSERT_TRUE(qb::pg::test::pump_until([&second] { return *second != "<not told>"; }, 5s)) << s.backend.read();
            // A statement queued at that moment: what it is told is what the stream was told.
            std::string queued = "<not told>";
            s.db.execute("SELECT 1", qb::pg::discard_query, [&queued](qb::pg::error::db_error const &e) { queued = e.what(); });
            ASSERT_TRUE(qb::pg::test::pump_until([&queued] { return queued != "<not told>"; }, 5s));
            qb::pg::test::pump_for(20ms);
            EXPECT_EQ(second->substr(0, second->find(" || ")), queued);
            EXPECT_EQ(queued, "connection is not established; query rejected (the handle is disconnected)");
            EXPECT_EQ(*rows, 0);
            EXPECT_EQ(first_words(s.backend.read()), "BEGIN") << s.backend.read();
            s.backend.release(); // the held BEGIN let go: the backend ends at once
        }
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(qb::io::async::coro_scheduler().active_count(), frames) << "a coroutine of the case is still suspended";
    }
}

// A stream whose frame is destroyed while it waits for the end of a block another destroyed stream abandoned leaves
// nothing behind: no seat, no wait. The next stream still delivers its rows in a block of its own (Huly QB-1283).
TEST(PgsqlStartupError, AStreamDestroyedWhileItWaitsForAnAbandonedBlocksEndLeavesNothingBehind) {
    auto       held = std::make_shared<int>(0), c = std::make_shared<int>(0);
    TxSession  s([held, c](std::string const &text, int) {
        Wish w;
        w.hold    = text.rfind("BEGIN", 0) == 0 && ++*held == 1;
        w.one_row = two_rows_for(text, "QB_STREAM_CURSOR_1", *c); // the third stream's: the second named no cursor
        return w;
    });
    const auto frames = qb::io::async::coro_scheduler().active_count();
    auto       go = std::make_shared<bool>(false), go_second = std::make_shared<bool>(false);
    auto       first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
    auto       third = std::make_shared<std::string>("<not told>");
    auto       rows  = std::make_shared<int>(0);
    auto       begun = std::make_shared<bool>(false);
    qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go, 0, first));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
    *go = true;
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go_second, 3, second)); // waits for the abandoned block's end
    qb::pg::test::pump_for(20ms);
    *go_second = true;
    ASSERT_TRUE(qb::pg::test::pump_until([&second] { return *second != "<not told>"; }, 5s));
    EXPECT_EQ(*second, "destroyed where it waited");
    qb::io::async::coro_scheduler().spawn(ones_begun(s.db, third, rows, begun));
    ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun; }, 5s));
    qb::pg::test::pump_for(20ms);
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&third] { return *third != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*third, "ok") << s.backend.read();
    EXPECT_EQ(*rows, 2);
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN ROLLBACK BEGIN DECLARE FETCH FETCH FETCH CLOSE COMMIT") << s.backend.read();
    EXPECT_EQ(qb::io::async::coro_scheduler().active_count(), frames) << "a coroutine of the case is still suspended";
}

// A caller's block open before a stream that is its guest: that stream's frame destroyed while its FETCH is in flight
// leaves nothing to end -- no ROLLBACK is queued for a block the streams did not open --, and a retry is the same
// block's guest, delivers its rows, and leaves the caller's block open (Huly QB-1283).
TEST(PgsqlStartupError, AStreamRetriedInsideTheCallersBlockIsItsGuestAndEndsNothing) {
    auto      firsts = std::make_shared<int>(0), seconds = std::make_shared<int>(0);
    TxSession s([firsts, seconds](std::string const &text, int) {
        Wish w;
        if (text == "FETCH 1 FROM QB_STREAM_CURSOR_0") {
            w.one_row = true;
            w.hold    = ++*firsts == 2;
        }
        w.one_row = w.one_row || two_rows_for(text, "QB_STREAM_CURSOR_1", *seconds);
        return w;
    });
    ASSERT_TRUE(s.db.execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error).await());
    ASSERT_TRUE(s.db.in_transaction()) << "the premise: the caller's block is open";
    auto go    = std::make_shared<bool>(false);
    auto first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
    auto rows  = std::make_shared<int>(0);
    auto begun = std::make_shared<bool>(false);
    qb::io::async::coro_scheduler().spawn(ones_raced(s.db, go, 3, first));
    ASSERT_TRUE(qb::pg::test::pump_until(
        [&s] { return s.backend.read().find("FETCH 1 FROM QB_STREAM_CURSOR_0 | FETCH 1 FROM QB_STREAM_CURSOR_0") != std::string::npos; }, 5s))
        << s.backend.read();
    *go = true;
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    EXPECT_EQ(*first, "destroyed where it waited");
    qb::io::async::coro_scheduler().spawn(ones_begun(s.db, second, rows, begun));
    ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun; }, 5s));
    qb::pg::test::pump_for(20ms);
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&second] { return *second != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*second, "ok") << s.backend.read();
    EXPECT_EQ(*rows, 2);
    EXPECT_TRUE(s.db.in_transaction()) << "a stream ended the caller's block";
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN DECLARE FETCH FETCH DECLARE FETCH FETCH FETCH CLOSE") << s.backend.read();
}

namespace startup_error_test {
/// Another coroutine's INSERT, awaited; `*begun` once it is queued.
qb::io::async::task<void>
an_insert_awaited(qb::pg::tcp::database &db, std::shared_ptr<bool> begun, std::shared_ptr<std::string> told) {
    *begun = true;
    auto r = co_await db.execute(insert(7));
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
/// A stream raced against a trigger; the trigger winning, the SAME coroutine then awaits an INSERT -- a write after the
/// stream's deadline.
qb::io::async::task<void>
raced_then_an_insert(qb::pg::tcp::database &db, std::shared_ptr<bool> go, std::shared_ptr<std::string> first,
                     std::shared_ptr<std::string> told) {
    auto r = co_await qb::io::async::when_any(raced_stream(db, first), race_trigger(std::move(go), 0));
    if (r.index == 1)
        *first = "destroyed where it waited";
    auto i = co_await db.execute(insert(7));
    *told  = i.ok() ? std::string{"ok"} : std::string{i.error().what()};
}
/// Sends a last statement and waits for its answer -- 10 s, which only a hang reaches --: the connection sends one query at
/// a time, in order, so everything queued before it has been read by the server and answered. That statement is then the
/// last the server read.
inline bool
a_last_statement_is_answered(TxSession &s) {
    auto answered = std::make_shared<bool>(false);
    s.db.execute(
        "SELECT 'last'", [answered](qb::pg::detail::Transaction &, qb::pg::results) { *answered = true; },
        [answered](qb::pg::error::db_error const &) { *answered = true; });
    return qb::pg::test::pump_until([answered] { return *answered; }, 10s);
}
} // namespace startup_error_test

// Nothing a program queues after a stream's frame was destroyed runs inside that stream's block. The same coroutine
// writes once its when_any lost: the stream's BEGIN not at its turn yet is never sent -- the server reads the INSERT
// alone --; its BEGIN in flight, the block's end was queued at the destruction, before the INSERT, and is sent at its
// turn because that BEGIN opened the block -- BEGIN, ROLLBACK, INSERT --; its BEGIN in flight and answered with an
// ERROR, that end is not sent -- BEGIN, INSERT. What stays of one connection being one session: an INSERT ANOTHER
// coroutine queued BEFORE the destruction, behind the BEGIN already sent, runs in the block and is rolled back with it.
// Each INSERT is told ok; outside the block, what it did stays (Huly QB-1283).
TEST(PgsqlStartupError, AStatementQueuedAfterAStreamWasDestroyedRunsOutsideItsBlock) {
    enum class At { begin_not_at_its_turn, begin_in_flight, begin_failed, another_coroutine_before };
    for (const At at : {At::begin_not_at_its_turn, At::begin_in_flight, At::begin_failed, At::another_coroutine_before}) {
        SCOPED_TRACE(at == At::begin_not_at_its_turn ? "its BEGIN not at its turn: the same coroutine's INSERT after"
                     : at == At::begin_in_flight     ? "its BEGIN in flight: the same coroutine's INSERT after"
                     : at == At::begin_failed        ? "its BEGIN in flight, answered with an ERROR: the INSERT after"
                                                     : "another coroutine's INSERT queued before, behind the sent BEGIN");
        auto      held = std::make_shared<int>(0);
        TxSession s([held, at](std::string const &text, int) {
            Wish w;
            if (at == At::begin_not_at_its_turn)
                w.hold = text == "SELECT 'BUSY'"; // the stream's BEGIN queued behind it
            else if (text.rfind("BEGIN", 0) == 0 && ++*held == 1) {
                w.hold             = true; // the stream's BEGIN, sent and held
                w.force_error_code = at == At::begin_failed ? "57014" : "";
            }
            return w;
        });
        if (at == At::begin_not_at_its_turn)
            s.db.execute("SELECT 'busy'", qb::pg::discard_query, qb::pg::discard_error);
        auto go    = std::make_shared<bool>(false);
        auto first = std::make_shared<std::string>("<not told>"), told = std::make_shared<std::string>("<not told>");
        auto begun = std::make_shared<bool>(false);
        if (at == At::another_coroutine_before)
            qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go, 0, first));
        else
            qb::io::async::coro_scheduler().spawn(raced_then_an_insert(s.db, go, first, told));
        char const *held_at = at == At::begin_not_at_its_turn ? "'BUSY'" : "BEGIN";
        ASSERT_TRUE(qb::pg::test::pump_until([&s, held_at] { return s.backend.read().find(held_at) != std::string::npos; }, 5s));
        if (at == At::another_coroutine_before) { // queued before the destruction, behind the BEGIN already sent
            qb::io::async::coro_scheduler().spawn(an_insert_awaited(s.db, begun, told));
            ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun; }, 5s));
        }
        *go = true;
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
        EXPECT_EQ(*first, "destroyed where it waited");
        // The coroutine that wrote `first` queued its INSERT in the same step: nothing is left to wait for before the release.
        s.backend.release();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s)) << s.backend.read();
        ASSERT_TRUE(a_last_statement_is_answered(s)) << s.backend.read();
        EXPECT_EQ(*told, "ok");
        EXPECT_FALSE(s.db.in_transaction());
        EXPECT_EQ(first_words(s.backend.read()), at == At::begin_not_at_its_turn ? "SELECT INSERT SELECT"
                                                 : at == At::begin_in_flight     ? "BEGIN ROLLBACK INSERT SELECT"
                                                 : at == At::begin_failed        ? "BEGIN INSERT SELECT"
                                                                                 : "BEGIN INSERT ROLLBACK SELECT")
            << s.backend.read();
    }
}

namespace startup_error_test {
/// A stream whose BEGIN string fails after its BEGIN ran -- the block opened, then failed --; at that failure, at once,
/// a second stream: what both were told, how many rows the second delivered.
qb::io::async::task<void>
failed_then_another(qb::pg::tcp::database &db, std::shared_ptr<std::string> first, std::shared_ptr<std::string> second,
                    std::shared_ptr<int> rows) {
    auto r = co_await db.query_stream("SELECT g", 1, [](auto const &) {});
    *first = r.ok() ? std::string{"ok"} : r.error().code;
    co_await stream_of_ones(db, std::move(second), std::move(rows));
}
} // namespace startup_error_test

// A stream's BEGIN string -- `BEGIN; SET LOCAL statement_timeout = N` under set_timeout() -- whose second statement is
// answered with an ERROR (a cancel landing between the two) leaves the block its BEGIN opened, failed; the stream fails
// and the block's ROLLBACK is queued. A stream begun at that failure, at once, waits for that ROLLBACK, then opens a block
// of its own and delivers its rows -- never the guest of the block being rolled back, its DECLARE not sent (Huly
// QB-1283).
TEST(PgsqlStartupError, AStreamBegunWhenAStreamsBeginStringFailedWaitsForThatBlocksEnd) {
    auto      begins = std::make_shared<int>(0), b = std::make_shared<int>(0);
    TxSession s([begins, b](std::string const &text, int) {
        Wish w;
        if (text.rfind("BEGIN", 0) == 0 && ++*begins == 1)
            w.later_error_code = "57014"; // its SET LOCAL answered: canceling statement due to user request
        w.one_row = two_rows_for(text, "QB_STREAM_CURSOR_1", *b);
        return w;
    });
    s.db.set_timeout(std::chrono::milliseconds(1000)); // the BEGIN string carries its SET LOCAL
    auto first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
    auto rows = std::make_shared<int>(0);
    qb::io::async::coro_scheduler().spawn(failed_then_another(s.db, first, second, rows));
    ASSERT_TRUE(qb::pg::test::pump_until([&second] { return *second != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*first, "57014") << "the premise: the first stream's BEGIN string failed after its BEGIN";
    EXPECT_EQ(*second, "ok") << s.backend.read();
    EXPECT_EQ(*rows, 2);
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN ROLLBACK BEGIN DECLARE FETCH FETCH FETCH CLOSE COMMIT") << s.backend.read();
}

namespace startup_error_test {
/// A unit whose BEGIN string fails after its BEGIN ran; at its answer, at once, a second unit: what both were told.
qb::io::async::task<void>
failed_unit_then_another(qb::pg::tcp::database &db, std::shared_ptr<std::string> first, std::shared_ptr<std::string> second) {
    auto insert_of = [](int n) {
        return [n](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
            (void) co_await tr.execute(insert(n));
        };
    };
    auto a  = co_await qb::pg::with_transaction(db, insert_of(3));
    *first  = a.ok() ? std::string{"ok"} : a.error().code;
    auto b  = co_await qb::pg::with_transaction(db, insert_of(4));
    *second = b.ok() ? std::string{"ok"} : std::string{b.error().what()};
}
} // namespace startup_error_test

// The same of a unit of work: its BEGIN string's SET LOCAL answered with an ERROR leaves the block its BEGIN opened,
// failed. The unit ends that block itself before it answers -- its body never runs --, and a unit begun at that answer, at
// once, finds no block open: it runs in its own and commits (Huly QB-1283).
TEST(PgsqlStartupError, AUnitWhoseBeginStringFailedEndsTheBlockItOpenedBeforeItAnswers) {
    auto      begins = std::make_shared<int>(0);
    TxSession s([begins](std::string const &text, int) {
        Wish w;
        if (text.rfind("BEGIN", 0) == 0 && ++*begins == 1)
            w.later_error_code = "57014"; // its SET LOCAL answered: canceling statement due to user request
        return w;
    });
    s.db.set_timeout(std::chrono::milliseconds(1000)); // the BEGIN string carries its SET LOCAL
    auto first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(failed_unit_then_another(s.db, first, second));
    ASSERT_TRUE(qb::pg::test::pump_until([&second] { return *second != "<not told>"; }, 5s)) << s.backend.read();
    EXPECT_EQ(*first, "57014") << "the premise: the first unit's BEGIN string failed after its BEGIN";
    EXPECT_EQ(*second, "ok") << s.backend.read();
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN ROLLBACK BEGIN INSERT COMMIT") << s.backend.read();
}

// The count a stream's block lives by is taken at its BEGIN's turn, not when that BEGIN is queued: a fluent block queued
// just before the stream ends (its COMMIT) before the stream's BEGIN is sent, and the stream's own block is read as live
// -- told ok, its COMMIT sent (Huly QB-1283).
TEST(PgsqlStartupError, AStreamQueuedBehindAFluentBlockRunsInItsOwn) {
    TxSession s;
    bool      begun = false;
    auto      told  = std::make_shared<std::string>("<not told>");
    s.db.begin(
        [&begun](auto &tr) {
            begun = true;
            tr.execute(insert(3), [](qb::pg::detail::Transaction &) {}, [](qb::pg::error::db_error const &) {});
        },
        [](auto const &) {});
    qb::io::async::coro_scheduler().spawn(one_stream(s.db, false, {}, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_TRUE(begun);
    EXPECT_EQ(*told, "ok") << s.backend.read();
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN INSERT COMMIT BEGIN DECLARE FETCH CLOSE COMMIT") << s.backend.read();
}

// A stream started while the caller's own BEGIN is in flight: its BEGIN reaches its turn after the caller's was answered,
// is not sent, and the stream is the caller's block's guest -- it opens no block and ends none: its cursor declared,
// fetched and closed in the caller's block, which stays open (Huly QB-1283).
TEST(PgsqlStartupError, AStreamBegunWhileTheCallersBeginIsInFlightIsThatBlocksGuest) {
    TxSession s;
    auto      told = std::make_shared<std::string>("<not told>");
    s.db.execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error); // the caller's BEGIN, not awaited
    qb::io::async::coro_scheduler().spawn(one_stream(s.db, false, {}, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*told, "ok");
    EXPECT_TRUE(s.db.in_transaction()) << "the stream ended the caller's block";
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN DECLARE FETCH CLOSE") << s.backend.read();
}

// A stream started while the caller's begin() is in flight, its frame destroyed before its own BEGIN's turn: that BEGIN,
// at its turn, finds the caller's block open and is not sent -- the block is the caller's, and nothing of the streams
// reaches the wire for it: no ROLLBACK, no COMMIT. A stream begun after the destruction waits for that turn, then runs as
// the caller's block's guest and delivers its rows; the caller's block is still open, and the caller's COMMIT ends it.
// A ROLLBACK queued for the abandoned record there would end the CALLER's block (Huly QB-1283).
TEST(PgsqlStartupError, AStreamDestroyedBeforeItsBeginsTurnInsideTheCallersBlockEndsNothingOfIt) {
    auto      held = std::make_shared<int>(0), b = std::make_shared<int>(0);
    TxSession s([held, b](std::string const &text, int) {
        Wish w;
        w.hold    = text.rfind("BEGIN", 0) == 0 && ++*held == 1; // the caller's BEGIN, held: the stream's queued behind it
        w.one_row = two_rows_for(text, "QB_STREAM_CURSOR_1", *b);
        return w;
    });
    auto      caller = std::make_shared<std::string>("<not told>");
    s.db.execute("BEGIN", [caller](qb::pg::detail::Transaction &, qb::pg::results) { *caller = "ok"; }, qb::pg::discard_error);
    auto go    = std::make_shared<bool>(false);
    auto first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
    auto rows  = std::make_shared<int>(0);
    auto begun = std::make_shared<bool>(false);
    qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go, 0, first));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
    qb::pg::test::pump_for(20ms); // the stream's BEGIN queued behind the caller's
    *go = true;
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    EXPECT_EQ(*first, "destroyed where it waited");
    qb::io::async::coro_scheduler().spawn(ones_begun(s.db, second, rows, begun));
    ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun; }, 5s));
    qb::pg::test::pump_for(20ms);
    s.backend.release(); // the caller's BEGIN answered: the stream's, at its turn, finds that block open
    ASSERT_TRUE(qb::pg::test::pump_until([&second] { return *second != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*caller, "ok");
    EXPECT_EQ(*second, "ok") << s.backend.read();
    EXPECT_EQ(*rows, 2);
    EXPECT_TRUE(s.db.in_transaction()) << "the caller's block was ended by a stream";
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN DECLARE FETCH FETCH FETCH CLOSE") << "nothing of the streams after the answer";
    ASSERT_TRUE(s.db.execute("COMMIT", qb::pg::discard_query, qb::pg::discard_error).await()) << "the caller's COMMIT";
    EXPECT_FALSE(s.db.in_transaction());
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN DECLARE FETCH FETCH FETCH CLOSE COMMIT") << s.backend.read();
}

namespace startup_error_test {
/// A unit of work (one INSERT in its body) raced against a trigger `turns` scheduler turns after `*go` reads true; the
/// trigger winning, its frame is destroyed where it waits, and the SAME coroutine then awaits one INSERT.
qb::io::async::task<void>
raced_unit_then_an_insert(qb::pg::tcp::database &db, std::shared_ptr<bool> go, int turns, std::shared_ptr<std::string> first,
                          std::shared_ptr<std::string> told) {
    auto unit = [](qb::pg::tcp::database &d, std::shared_ptr<std::string> t) -> qb::io::async::task<void> {
        auto r = co_await qb::pg::with_transaction(
            d, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(1)); });
        *t = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    };
    auto r = co_await qb::io::async::when_any(unit(db, first), race_trigger(std::move(go), turns));
    if (r.index == 1)
        *first = "destroyed where it waited";
    auto i = co_await db.execute(insert(7));
    *told  = i.ok() ? std::string{"ok"} : std::string{i.error().what()};
}
} // namespace startup_error_test

// One rule for an abandoned block, a unit's as the streams': a unit's frame destroyed (a deadline, a lost when_any), the
// SAME coroutine then writes. Its BEGIN not at its turn yet (queued behind a busy statement) is never sent: the server
// reads the INSERT alone. Its BEGIN in flight: the block's ROLLBACK is queued at the destruction, before the INSERT --
// BEGIN, ROLLBACK, INSERT. Its block open, one of its statements in flight: the same -- BEGIN, its INSERT, ROLLBACK,
// the INSERT after. Nothing queued after the destruction runs in that block; the INSERT is told ok, and stays (Huly
// QB-1283).
TEST(PgsqlStartupError, AStatementQueuedAfterAUnitWasDestroyedRunsOutsideItsBlock) {
    enum class At { begin_not_at_its_turn, begin_in_flight, statement_in_flight };
    for (const At at : {At::begin_not_at_its_turn, At::begin_in_flight, At::statement_in_flight}) {
        SCOPED_TRACE(at == At::begin_not_at_its_turn ? "its BEGIN not at its turn"
                     : at == At::begin_in_flight     ? "its BEGIN in flight"
                                                     : "its block open, its statement in flight");
        TxSession s([at](std::string const &text, int) {
            Wish w;
            w.hold = at == At::begin_not_at_its_turn ? text == "SELECT 'BUSY'"
                     : at == At::begin_in_flight     ? text.rfind("BEGIN", 0) == 0
                                                     : text == "INSERT INTO T VALUES (1)";
            return w;
        });
        if (at == At::begin_not_at_its_turn)
            s.db.execute("SELECT 'busy'", qb::pg::discard_query, qb::pg::discard_error);
        auto go    = std::make_shared<bool>(false);
        auto first = std::make_shared<std::string>("<not told>"), told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(raced_unit_then_an_insert(s.db, go, 0, first, told));
        char const *held_at = at == At::begin_not_at_its_turn ? "'BUSY'" : at == At::begin_in_flight ? "BEGIN" : "VALUES (1)";
        ASSERT_TRUE(qb::pg::test::pump_until([&s, held_at] { return s.backend.read().find(held_at) != std::string::npos; }, 5s));
        qb::pg::test::pump_for(20ms);
        *go = true;
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
        EXPECT_EQ(*first, "destroyed where it waited");
        qb::pg::test::pump_for(20ms);
        s.backend.release();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s)) << s.backend.read();
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(*told, "ok");
        EXPECT_FALSE(s.db.in_transaction());
        EXPECT_EQ(first_words(s.backend.read()), at == At::begin_not_at_its_turn ? "SELECT INSERT"
                                                 : at == At::begin_in_flight     ? "BEGIN ROLLBACK INSERT"
                                                                                 : "BEGIN INSERT ROLLBACK INSERT")
            << s.backend.read();
    }
}

// The promise is the LAST stream's: a stream destroyed while another stream still shares the block abandons nothing --
// that block lives on with its sharer, and, while a block is open, every statement of the connection runs in it, whoever
// queued it: the destroyed stream's coroutine writes, and its INSERT runs in that block -- committed with it when the
// sharer ends normally, told ok and rolled back with it when the sharer fails (Huly QB-1283).
TEST(PgsqlStartupError, AWriteAfterAStreamWasDestroyedRunsInTheBlockAnotherStreamStillShares) {
    for (const bool fetch_fails : {false, true}) {
        SCOPED_TRACE(fetch_fails ? "the sharer's FETCH fails" : "the sharer ends normally");
        auto      b = std::make_shared<int>(0);
        TxSession s([b, fetch_fails](std::string const &text, int) {
            Wish w;
            w.hold = text == "SELECT 'BUSY'";
            if (fetch_fails && text == "FETCH 1 FROM QB_STREAM_CURSOR_1")
                w.force_error_code = "22012";
            else
                w.one_row = two_rows_for(text, "QB_STREAM_CURSOR_1", *b);
            return w;
        });
        s.db.execute("SELECT 'busy'", qb::pg::discard_query, qb::pg::discard_error);
        auto go    = std::make_shared<bool>(false);
        auto first = std::make_shared<std::string>("<not told>"), told = std::make_shared<std::string>("<not told>");
        auto second = std::make_shared<std::string>("<not told>");
        auto rows   = std::make_shared<int>(0);
        auto begun  = std::make_shared<bool>(false);
        qb::io::async::coro_scheduler().spawn(raced_then_an_insert(s.db, go, first, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'BUSY'") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(10ms);
        qb::io::async::coro_scheduler().spawn(ones_begun(s.db, second, rows, begun)); // joins the first's block
        ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun; }, 5s));
        qb::pg::test::pump_for(10ms);
        *go = true; // the first stream's frame destroyed; its coroutine then queues an INSERT
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
        qb::pg::test::pump_for(10ms);
        s.backend.release();
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return *told != "<not told>" && *second != "<not told>"; }, 5s)) << s.backend.read();
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(*first, "destroyed where it waited");
        EXPECT_EQ(*told, "ok");
        EXPECT_FALSE(s.db.in_transaction());
        EXPECT_EQ(first_words(s.backend.read()), fetch_fails ? "SELECT BEGIN DECLARE INSERT FETCH CLOSE ROLLBACK"
                                                             : "SELECT BEGIN DECLARE INSERT FETCH FETCH FETCH CLOSE COMMIT")
            << s.backend.read();
    }
}

namespace startup_error_test {
/// The caller's own unit, step by step on the coroutine API: begin(), an INSERT, rollback(); each answer recorded.
qb::io::async::task<void>
callers_begin_insert_rollback(qb::pg::tcp::database &db, std::shared_ptr<bool> begun, std::shared_ptr<std::string> told) {
    *begun = true;
    auto b = co_await db.begin();
    *told  = std::string{"begin:"} + (b.ok() ? "ok" : b.error().what());
    auto i = co_await db.execute(insert(8));
    *told += std::string{" insert:"} + (i.ok() ? "ok" : i.error().what());
    auto r = co_await db.rollback();
    *told += std::string{" rollback:"} + (r.ok() ? "ok" : r.error().what());
}
/// A stream raced against a trigger; the trigger winning, the SAME coroutine then runs two units of work, one after the
/// other (one INSERT each).
qb::io::async::task<void>
raced_then_two_units(qb::pg::tcp::database &db, std::shared_ptr<bool> go, std::shared_ptr<std::string> first,
                     std::shared_ptr<std::string> told) {
    auto r = co_await qb::io::async::when_any(raced_stream(db, first), race_trigger(std::move(go), 0));
    if (r.index == 1)
        *first = "destroyed where it waited";
    for (int n : {9, 10}) {
        auto u = co_await qb::pg::with_transaction(
            db, [n](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(n)); });
        *told += std::string{*told == "" ? "" : " "} + (u.ok() ? "ok" : std::string{u.error().what()});
    }
}
} // namespace startup_error_test

// A begin() is no unit: called while a stream's BEGIN is in flight it is sent, the server answers it inside the streams'
// block (PostgreSQL warns 25001: nothing opens), and the caller is told ok; the streams' end -- here the ROLLBACK queued
// when that stream's frame is destroyed -- then ends what the caller takes for its block: its INSERT runs outside any
// block and stays, its rollback() is told ok and undoes nothing. A unit (with_transaction) is refused in that place
// (Huly QB-1283).
TEST(PgsqlStartupError, ACallersBeginBehindAStreamsBeginInFlightIsEndedByTheStreamsEnd) {
    auto      held = std::make_shared<int>(0);
    TxSession s([held](std::string const &text, int) {
        Wish w;
        w.hold = text.rfind("BEGIN", 0) == 0 && ++*held == 1; // the stream's BEGIN, sent and held
        return w;
    });
    auto      go    = std::make_shared<bool>(false);
    auto      first = std::make_shared<std::string>("<not told>"), told = std::make_shared<std::string>("<not told>");
    auto      begun = std::make_shared<bool>(false);
    qb::io::async::coro_scheduler().spawn(one_stream_raced(s.db, go, 0, first));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
    qb::io::async::coro_scheduler().spawn(callers_begin_insert_rollback(s.db, begun, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&begun] { return *begun; }, 5s));
    qb::pg::test::pump_for(10ms);
    *go = true;
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return told->find("rollback:") != std::string::npos; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*told, "begin:ok insert:ok rollback:ok");
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN BEGIN ROLLBACK INSERT ROLLBACK") << s.backend.read();
}

// A stream destroyed while its BEGIN waits in the client's queue: that BEGIN is never sent, and it stops counting at the
// destruction -- a unit begun at once by the same coroutine runs (it read no BEGIN to come), then a second one: neither
// is refused as nested, and the abandoned BEGIN's node, when it goes, gives nothing back twice (Huly QB-1283).
TEST(PgsqlStartupError, AUnitBegunAfterAStreamWhoseBeginWillNeverBeSentRuns) {
    TxSession s([](std::string const &text, int) {
        Wish w;
        w.hold = text == "SELECT 'BUSY'";
        return w;
    });
    s.db.execute("SELECT 'busy'", qb::pg::discard_query, qb::pg::discard_error);
    auto go    = std::make_shared<bool>(false);
    auto first = std::make_shared<std::string>("<not told>"), told = std::make_shared<std::string>("");
    qb::io::async::coro_scheduler().spawn(raced_then_two_units(s.db, go, first, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'BUSY'") != std::string::npos; }, 5s));
    qb::pg::test::pump_for(10ms);
    *go = true;
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    qb::pg::test::pump_for(10ms);
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return told->find(' ') != std::string::npos; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*first, "destroyed where it waited");
    EXPECT_EQ(*told, "ok ok");
    EXPECT_EQ(first_words(s.backend.read()), "SELECT BEGIN INSERT COMMIT BEGIN INSERT COMMIT") << s.backend.read();
}

namespace startup_error_test {
/// A stream of batches of ten, as one_stream(), whose frame the case destroys itself (spawn_tracked, cancel_spawned).
qb::io::async::task<void>
a_stream_to_cancel(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await db.query_stream("SELECT g", 10, [](auto const &) {});
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
} // namespace startup_error_test

// Nothing is pushed onto a session that has ended: a stream whose BEGIN was sent, the session ended by disconnect()
// before that BEGIN was answered, its frame then destroyed before it resumed -- the abandoned block's end is not queued
// on the handle that is down, so nothing writes the refusal of a push over what the connection says of its end
// (Huly QB-1283).
TEST(PgsqlStartupError, AnAbandonedBlockAfterTheSessionEndedQueuesNothing) {
    TxSession s([](std::string const &text, int) {
        Wish w;
        w.hold = text.rfind("BEGIN", 0) == 0; // the stream's BEGIN, sent and held
        return w;
    });
    auto      told   = std::make_shared<std::string>("<not told>");
    auto     &sched  = qb::io::async::coro_scheduler();
    auto      stream = sched.spawn_tracked(a_stream_to_cancel(s.db, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
    s.db.disconnect();            // the session ends, the BEGIN failed; the stream's frame not resumed yet
    sched.cancel_spawned(stream); // destroyed before it resumes: its guard runs on an ended session
    EXPECT_EQ(std::string{s.db.error().what()}, "database disconnected by client");
    EXPECT_EQ(*told, "<not told>");
    s.backend.release();
}

namespace startup_error_test {
/// A unit of work, one INSERT of `n` in its body: what it is told.
qb::io::async::task<void>
a_unit_of(qb::pg::tcp::database &db, int n, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(
        db, [n](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(n)); });
    *told = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
/// A unit (INSERT 1 in its body) raced against race_trigger(go, 0); the trigger winning, the SAME coroutine then begins a
/// stream, or a unit of INSERT 2, and records what it is told; then, once `*later` reads true, one more unit (INSERT 3).
qb::io::async::task<void>
raced_unit_then(qb::pg::tcp::database &db, std::shared_ptr<bool> go, bool stream_next, std::shared_ptr<std::string> first,
                std::shared_ptr<std::string> next, std::shared_ptr<bool> later, std::shared_ptr<std::string> last) {
    auto r = co_await qb::io::async::when_any(a_unit_of(db, 1, first), race_trigger(std::move(go), 0));
    if (r.index == 1)
        *first = "destroyed where it waited";
    if (stream_next)
        co_await a_stream_to_cancel(db, next);
    else
        co_await a_unit_of(db, 2, next);
    while (!*later)
        co_await yield_step();
    co_await a_unit_of(db, 3, last);
}
} // namespace startup_error_test

// The count of the BEGINs queued is given back once, whatever ends the BEGIN's node: a unit's or a stream's BEGIN waits in
// the client's queue behind a busy statement, and the session ends (disconnect()) before its turn -- the drain ends that
// node, then the frame returns the refusal. Nothing is counted any more: the connection connects again, and a unit
// there runs its block (Huly QB-1283).
TEST(PgsqlStartupError, ABeginDrainedBeforeItsTurnLeavesNothingCounted) {
    for (const bool stream : {false, true}) {
        SCOPED_TRACE(stream ? "a stream's BEGIN drained" : "a unit's BEGIN drained");
        TxResponder first([](std::string const &text, int) {
            Wish w;
            w.hold = text == "SELECT 'BUSY'";
            return w;
        });
        TxResponder second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        db.execute("SELECT 'busy'", qb::pg::discard_query, qb::pg::discard_error);
        auto told = std::make_shared<std::string>("<not told>");
        if (stream)
            qb::io::async::coro_scheduler().spawn(a_stream_to_cancel(db, told));
        else
            qb::io::async::coro_scheduler().spawn(a_unit_of(db, 1, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.read().find("'BUSY'") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(20ms);
        db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s));
        qb::pg::test::pump_for(20ms);
        EXPECT_FALSE(static_cast<qb::pg::detail::Transaction &>(db).block_begin_queued());
        first.release();
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn()))) << db.error().what();
        auto next = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(a_unit_of(db, 2, next));
        ASSERT_TRUE(qb::pg::test::pump_until([&next] { return *next != "<not told>"; }, 5s));
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(*next, "ok");
        EXPECT_EQ(second.read(), "BEGIN | INSERT INTO T VALUES (2) | COMMIT");
        db.disconnect();
        (void) qb::pg::test::pump_until([&] { return first.ended() && second.ended(); }, 5s);
        first.join();
        second.join();
    }
}

// A unit's frame that outlives its connection calls nothing: its BEGIN in flight, or queued behind a busy statement, the
// connection is destroyed (its queue discarded, no callback), then the frame is destroyed -- the record's link to the
// connection was cut with its BEGIN's node, and the frame's owner reaches nothing (Huly QB-1283). Run under
// AddressSanitizer, its use after free is the failure.
TEST(PgsqlStartupError, AUnitsFrameDestroyedAfterItsConnectionCallsNothing) {
    for (const bool queued : {false, true}) {
        SCOPED_TRACE(queued ? "its BEGIN queued" : "its BEGIN in flight");
        TxResponder backend([queued](std::string const &text, int) {
            Wish w;
            w.hold = queued ? text == "SELECT 'BUSY'" : text.rfind("BEGIN", 0) == 0;
            return w;
        });
        ASSERT_TRUE(backend.listening());
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
        if (queued)
            db->execute("SELECT 'busy'", qb::pg::discard_query, qb::pg::discard_error);
        auto  told  = std::make_shared<std::string>("<not told>");
        auto &sched = qb::io::async::coro_scheduler();
        auto  frame = sched.spawn_tracked(a_unit_of(*db, 1, told));
        ASSERT_TRUE(
            qb::pg::test::pump_until([&backend, queued] { return backend.read().find(queued ? "'BUSY'" : "BEGIN") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(20ms);
        db.reset(); // the connection destroyed; the unit's frame still waits at its BEGIN
        qb::pg::test::pump_for(20ms);
        sched.cancel_spawned(frame); // reaches nothing of the destroyed connection
        EXPECT_EQ(*told, "<not told>");
        backend.release();
        (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s);
        backend.join();
        EXPECT_EQ(first_words(backend.read()), queued ? "SELECT" : "BEGIN") << backend.read();
    }
}

// A unit whose BEGIN is answered with an ERROR -- its block never opens --, or whose block its COMMIT ended, and whose
// frame returns has nothing to end: nothing is queued for it. The session then ends with a statement still queued behind
// it: what the drain reports, to on_query_complete, is that statement alone -- no ROLLBACK the program never asked for
// (Huly QB-1283).
TEST(PgsqlStartupError, AUnitThatEndedOrNeverOpenedItsBlockQueuesNothingForIt) {
    for (const bool begin_failed : {true, false}) {
        SCOPED_TRACE(begin_failed ? "its BEGIN answered with an ERROR" : "its COMMIT answered");
        auto      held = std::make_shared<int>(0);
        TxSession s([begin_failed, held](std::string const &text, int) {
            Wish w;
            if (text.rfind(begin_failed ? "BEGIN" : "COMMIT", 0) == 0 && ++*held == 1) {
                w.hold             = true;
                w.force_error_code = begin_failed ? "XX000" : "";
            }
            w.hold = w.hold || text == "SELECT 'SLOW'";
            return w;
        });

        std::vector<std::string> completed;
        s.db.on_query_complete([&completed](qb::pg::query_info const &info) {
            completed.push_back(std::string{info.sql.empty() ? (info.kind == qb::pg::query_kind::rollback ? "ROLLBACK" : "?") : info.sql});
        });
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(a_unit_of(s.db, 1, told));
        ASSERT_TRUE(qb::pg::test::pump_until(
            [&s, begin_failed] { return s.backend.read().find(begin_failed ? "BEGIN" : "COMMIT") != std::string::npos; }, 5s));
        s.db.execute("SELECT 'slow'", qb::pg::discard_query, qb::pg::discard_error); // behind it, before its answer
        qb::pg::test::pump_for(10ms);
        s.backend.release(); // answered; SELECT 'SLOW' sent and held
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s));
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'SLOW'") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(10ms);
        s.db.disconnect(); // the session ends: what is queued is drained
        qb::pg::test::pump_for(20ms);
        s.db.on_query_complete(nullptr);
        s.backend.release();
        EXPECT_EQ(*told == "ok", !begin_failed) << "the premise: " << *told;
        for (auto const &c : completed)
            EXPECT_EQ(c.find("ROLLBACK"), std::string::npos) << "a ROLLBACK nobody asked for: " << c;
        EXPECT_EQ(first_words(s.backend.read()), begin_failed ? "BEGIN SELECT" : "BEGIN INSERT COMMIT SELECT") << s.backend.read();
    }
}

// A stream whose BEGIN is answered with an ERROR leaves nothing to end: no gate is raised for it. A statement of another
// coroutine is queued behind that BEGIN and held; once the stream has returned, a second stream is begun, then another
// coroutine queues an INSERT: the second stream's BEGIN goes first, and the INSERT runs in its block, as everything queued
// while a block is open does (Huly QB-1283).
TEST(PgsqlStartupError, AStreamWhoseBeginFailedRaisesNoGate) {
    auto      begins = std::make_shared<int>(0);
    TxSession s([begins](std::string const &text, int) {
        Wish w;
        if (text.rfind("BEGIN", 0) == 0 && ++*begins == 1) {
            w.hold             = true;
            w.force_error_code = "XX000";
        }
        w.hold = w.hold || text == "SELECT 'SLOW'";
        return w;
    });
    auto      first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(a_stream_to_cancel(s.db, first));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
    s.db.execute("SELECT 'slow'", qb::pg::discard_query, qb::pg::discard_error);
    qb::pg::test::pump_for(10ms);
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'SLOW'") != std::string::npos; }, 5s));
    qb::pg::test::pump_for(10ms);
    qb::io::async::coro_scheduler().spawn(a_stream_to_cancel(s.db, second));
    qb::pg::test::pump_for(10ms);
    std::string inserted = "<not told>";
    s.db.execute(
        insert(5), [&inserted](qb::pg::detail::Transaction &, qb::pg::results) { inserted = "ok"; },
        [&inserted](qb::pg::error::db_error const &e) { inserted = e.what(); });
    qb::pg::test::pump_for(10ms);
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return *second != "<not told>" && inserted != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*second, "ok");
    EXPECT_EQ(inserted, "ok");
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN SELECT BEGIN INSERT DECLARE FETCH CLOSE COMMIT") << s.backend.read();
}

// The rule is about the queue's ORDER: the ROLLBACK of an abandoned block takes its place in the queue at the
// destruction. What the queue places ahead of it runs in the block and is undone with it -- what was queued before, and
// what a callback of a statement queued before queues later, under that statement: a unit's block open, its INSERT 1 in
// flight, another piece of code queued a SELECT whose callback queues INSERT 9; the unit's frame destroyed; the SELECT
// answered after the destruction, INSERT 9 goes under it, ahead of the ROLLBACK. What the queue places behind it -- the
// same coroutine's INSERT 7 -- runs outside (Huly QB-1283).
TEST(PgsqlStartupError, WhatACallbackOfAStatementQueuedBeforeQueuesRunsAheadOfTheRollback) {
    TxSession s([](std::string const &text, int) {
        Wish w;
        w.hold = text == "INSERT INTO T VALUES (1)";
        return w;
    });
    auto      go    = std::make_shared<bool>(false);
    auto      first = std::make_shared<std::string>("<not told>"), told = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(raced_unit_then_an_insert(s.db, go, 0, first, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("VALUES (1)") != std::string::npos; }, 5s));
    bool        after_the_destruction = false;
    std::string nine                  = "<not told>";
    s.db.execute(
        "SELECT 'peer'",
        [&nine, &after_the_destruction, first](qb::pg::detail::Transaction &t, qb::pg::results) {
            after_the_destruction = *first == "destroyed where it waited";
            t.execute(
                insert(9), [&nine](qb::pg::detail::Transaction &, qb::pg::results) { nine = "ok"; },
                [&nine](qb::pg::error::db_error const &e) { nine = e.what(); });
        },
        qb::pg::discard_error);
    qb::pg::test::pump_for(10ms);
    *go = true;
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
    qb::pg::test::pump_for(10ms);
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return nine != "<not told>" && *told != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_TRUE(after_the_destruction) << "the premise: INSERT 9 queued after the destruction";
    EXPECT_EQ(nine, "ok");
    EXPECT_EQ(*told, "ok");
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN INSERT SELECT INSERT ROLLBACK INSERT") << s.backend.read();
}

// Whoever owned the abandoned block -- here a unit --, what the same coroutine begins next: a stream waits for that
// block's ROLLBACK, then opens its own block; a unit is refused while that block is open or its BEGIN counted, with the
// one refusal text; once the ROLLBACK is answered, one more unit runs -- nothing counted is left behind (Huly QB-1283).
TEST(PgsqlStartupError, WhatACoroutineBeginsRightAfterItsUnitWasDestroyed) {
    for (const bool stream_next : {true, false})
        for (const bool begin_in_flight : {false, true}) {
            SCOPED_TRACE(std::string{stream_next ? "a stream next" : "a unit next"} + (begin_in_flight ? "; BEGIN in flight" : "; block open"));
            auto      seen_begin = std::make_shared<bool>(false); // only the first BEGIN (the destroyed unit's) is held
            TxSession s([begin_in_flight, seen_begin](std::string const &text, int) {
                Wish w;
                w.hold =
                    begin_in_flight ? text.rfind("BEGIN", 0) == 0 && !*seen_begin && (*seen_begin = true) : text == "INSERT INTO T VALUES (1)";
                return w;
            });
            auto      go = std::make_shared<bool>(false), later = std::make_shared<bool>(false);
            auto      first = std::make_shared<std::string>("<not told>"), next = std::make_shared<std::string>("<not told>");
            auto      last = std::make_shared<std::string>("<not told>");
            qb::io::async::coro_scheduler().spawn(raced_unit_then(s.db, go, stream_next, first, next, later, last));
            ASSERT_TRUE(qb::pg::test::pump_until(
                [&s, begin_in_flight] { return s.backend.read().find(begin_in_flight ? "BEGIN" : "VALUES (1)") != std::string::npos; }, 5s));
            qb::pg::test::pump_for(10ms);
            *go = true;
            ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
            qb::pg::test::pump_for(10ms);
            s.backend.release();
            ASSERT_TRUE(qb::pg::test::pump_until([&next] { return *next != "<not told>"; }, 5s)) << s.backend.read();
            ASSERT_TRUE(qb::pg::test::pump_until(
                [&s] { return s.backend.read().find("ROLLBACK") != std::string::npos && !s.db.in_transaction(); }, 5s)); // answered
            qb::pg::test::pump_for(20ms);
            *later = true;
            ASSERT_TRUE(qb::pg::test::pump_until([&last] { return *last != "<not told>"; }, 5s)) << s.backend.read();
            qb::pg::test::pump_for(20ms);
            EXPECT_EQ(*first, "destroyed where it waited");
            EXPECT_EQ(*last, "ok") << "a unit once that block's ROLLBACK was answered";
            const std::string abandoned = begin_in_flight ? "BEGIN ROLLBACK" : "BEGIN INSERT ROLLBACK";
            if (stream_next) {
                EXPECT_EQ(*next, "ok");
                EXPECT_EQ(first_words(s.backend.read()), abandoned + " BEGIN DECLARE FETCH CLOSE COMMIT BEGIN INSERT COMMIT")
                    << s.backend.read();
            } else {
                EXPECT_NE(next->find("being begun or being rolled back"), std::string::npos) << *next;
                EXPECT_EQ(first_words(s.backend.read()), abandoned + " BEGIN INSERT COMMIT") << s.backend.read();
            }
        }
}

namespace startup_error_test {
/// A unit begun on the node of a statement -- its callback's Transaction& --, whose body waits for `*go` and sends
/// nothing: that node, its queue empty once the unit's BEGIN is answered, is popped while the unit's block is open.
qb::io::async::task<void>
a_unit_on_a_node(qb::pg::detail::Transaction &node, std::shared_ptr<bool> go, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(node, [go](qb::pg::detail::Transaction &) -> qb::io::async::task<void> {
        while (!*go)
            co_await yield_step();
    });
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
} // namespace startup_error_test

// A unit's frame that outlives the node it was begun on calls nothing of that node: the unit is begun from a statement's
// callback, on that statement's node, behind a statement the callback queued there first (held, so that the node lives
// until the unit's BEGIN is queued under it); the BEGIN opens the block, the node is popped, then the frame is destroyed
// -- the block is left to the connection, reached through the record's link, and rolled back (Huly QB-1283). Run under
// AddressSanitizer, a use after free of the node is the failure.
TEST(PgsqlStartupError, AUnitsFrameDestroyedAfterTheNodeItWasBegunOnEndsItsBlock) {
    TxSession s([](std::string const &text, int) {
        Wish w;
        w.hold = text == "SELECT 'HOLD'";
        return w;
    });

    auto  go      = std::make_shared<bool>(false);
    auto  told    = std::make_shared<std::string>("<not told>");
    auto &sched   = qb::io::async::coro_scheduler();
    using tracked = decltype(sched.spawn_tracked(a_unit_on_a_node(s.db, go, told)));
    std::optional<tracked> frame;
    s.db.execute(
        "SELECT 'node'",
        [&frame, &sched, go, told](qb::pg::detail::Transaction &node, qb::pg::results) {
            node.execute("SELECT 'hold'", qb::pg::discard_query, qb::pg::discard_error);
            frame.emplace(sched.spawn_tracked(a_unit_on_a_node(node, go, told)));
        },
        qb::pg::discard_error);
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'HOLD'") != std::string::npos; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms); // the unit begun: its BEGIN queued under the node, behind the held statement
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.db.in_transaction(); }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    ASSERT_TRUE(frame.has_value());
    sched.cancel_spawned(*frame);
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return !s.db.in_transaction(); }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*told, "<not told>");
    EXPECT_EQ(first_words(s.backend.read()), "SELECT SELECT BEGIN ROLLBACK") << s.backend.read();
}

// Two abandoned blocks, one gate: a unit's BEGIN in flight, a stream begun behind it, another coroutine's SELECT queued
// behind that; the unit's frame destroyed (its ROLLBACK queued behind the SELECT, the gate up). The unit's BEGIN is
// answered with an ERROR, the stream's BEGIN opens the streams' block, the SELECT is held; the stream is destroyed (its
// block's ROLLBACK queued behind the unit's). A third stream begun now waits until the LAST of the two ROLLBACKs is
// answered -- the point behind the unit's lets nobody go while the block it finds open is an abandoned one -- then opens
// a block of its own and delivers its rows (Huly QB-1283).
TEST(PgsqlStartupError, AStreamBegunWhileTwoAbandonedBlocksEndWaitsForTheLast) {
    auto      begins = std::make_shared<int>(0);
    TxSession s([begins](std::string const &text, int) {
        Wish w;
        if (text.rfind("BEGIN", 0) == 0 && ++*begins == 1) {
            w.hold             = true;
            w.force_error_code = "XX000";
        }
        w.hold = w.hold || text == "SELECT 'X'";
        return w;
    });

    auto  unit = std::make_shared<std::string>("<not told>"), stream = std::make_shared<std::string>("<not told>");
    auto  third = std::make_shared<std::string>("<not told>");
    auto &sched = qb::io::async::coro_scheduler();
    auto  u     = sched.spawn_tracked(a_unit_of(s.db, 1, unit));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
    auto st = sched.spawn_tracked(a_stream_to_cancel(s.db, stream)); // its BEGIN queued behind the unit's
    qb::pg::test::pump_for(10ms);
    s.db.execute("SELECT 'x'", qb::pg::discard_query, qb::pg::discard_error);
    sched.cancel_spawned(u); // the unit's ROLLBACK queued behind the SELECT, the gate up
    s.backend.release();     // the unit's BEGIN answered ERROR; the stream's BEGIN opens its block; the SELECT held
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'X'") != std::string::npos; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    ASSERT_TRUE(s.db.in_transaction()) << "the premise: the stream's block open";
    sched.cancel_spawned(st); // its block's ROLLBACK queued behind the unit's
    qb::io::async::coro_scheduler().spawn(a_stream_to_cancel(s.db, third));
    qb::pg::test::pump_for(10ms);
    s.backend.release();
    ASSERT_TRUE(qb::pg::test::pump_until([&third] { return *third != "<not told>"; }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(20ms);
    EXPECT_EQ(*third, "ok") << s.backend.read();
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN BEGIN SELECT DECLARE ROLLBACK BEGIN DECLARE FETCH CLOSE COMMIT") << s.backend.read();
}

namespace startup_error_test {
/// A unit whose body sends `first` (a chain, or nothing when empty), then INSERT 1.
qb::io::async::task<void>
a_unit_that_sends(qb::pg::tcp::database &db, std::string first, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [first](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        if (!first.empty())
            (void) co_await tr.execute(first);
        (void) co_await tr.execute(insert(1));
    });
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
} // namespace startup_error_test

// A block its record still names when the unit's frame is destroyed is ended by the rule, and the streams' gate falls
// once the point behind its ROLLBACK is reached, whatever that ROLLBACK met: the body chained the block (COMMIT AND
// CHAIN, ROLLBACK AND CHAIN) -- the record is the chained block, its ROLLBACK is sent --, or the server refused that
// ROLLBACK -- the block stays open and failed until the session ends (a stream begun then is its guest and is told the
// server's 25P02, a write is refused by the server, a unit by the client). Then the session's end, and a stream on the
// next session (Huly QB-1283).
TEST(PgsqlStartupError, AnAbandonedBlockItsRecordStillNamesIsEndedAndTheGateFalls) {
    struct Row {
        char const *said;
        std::string first;   ///< what the body sends before its INSERT
        bool        refused; ///< the rule's ROLLBACK answered with an ERROR
    };
    const Row rows[] = {
        {"the body chained it: COMMIT AND CHAIN", "COMMIT AND CHAIN", false},
        {"the body chained it: ROLLBACK AND CHAIN", "ROLLBACK AND CHAIN", false},
        {"the rule's ROLLBACK refused by the server", "", true}
    };
    for (auto const &row : rows) {
        SCOPED_TRACE(row.said);
        TxResponder second;
        ASSERT_TRUE(second.listening());
        TxSession s([refused = row.refused](std::string const &text, int) {
            Wish w;
            w.hold             = text == "INSERT INTO T VALUES (1)";
            w.force_error_code = refused && text == "ROLLBACK" ? "XX000" : "";
            return w;
        });

        auto  told  = std::make_shared<std::string>("<not told>");
        auto &sched = qb::io::async::coro_scheduler();
        auto  u     = sched.spawn_tracked(a_unit_that_sends(s.db, row.first, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("VALUES (1)") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(10ms);
        sched.cancel_spawned(u); // its block open: the rule queues its ROLLBACK and a hold of the gate behind it
        s.backend.release();
        (void) qb::pg::test::pump_until([&s] { return s.backend.read().find("ROLLBACK", s.backend.read().find("(1)")) != std::string::npos; },
                                        5s);
        qb::pg::test::pump_for(20ms);
        const std::string abandoned = row.first.empty() ? "BEGIN INSERT ROLLBACK" : "BEGIN " + first_words(row.first) + " INSERT ROLLBACK";
        EXPECT_EQ(first_words(s.backend.read()), abandoned) << s.backend.read();
        EXPECT_EQ(s.db.in_transaction(), row.refused) << "the block ended by its ROLLBACK, or left failed by its refusal";

        auto stream = std::make_shared<std::string>("<not told>");
        sched.spawn(a_stream_to_cancel(s.db, stream));
        EXPECT_TRUE(qb::pg::test::pump_until([&stream] { return *stream != "<not told>"; }, 5s)) << "the gate never fell: " << s.backend.read();
        std::string five = "<not told>";
        s.db.execute(
            insert(5), [&five](qb::pg::detail::Transaction &, qb::pg::results) { five = "ok"; },
            [&five](qb::pg::error::db_error const &e) { five = e.what(); });
        EXPECT_TRUE(qb::pg::test::pump_until([&five] { return five != "<not told>"; }, 5s));
        auto unit = std::make_shared<std::string>("<not told>");
        sched.spawn(a_unit_of(s.db, 2, unit));
        EXPECT_TRUE(qb::pg::test::pump_until([&unit] { return *unit != "<not told>"; }, 5s));
        qb::pg::test::pump_for(20ms);
        if (row.refused) {
            EXPECT_NE(stream->find("current transaction is aborted"), std::string::npos) << *stream;
            EXPECT_NE(five.find("current transaction is aborted"), std::string::npos) << five;
            EXPECT_NE(unit->find("being begun or being rolled back"), std::string::npos) << *unit;
            EXPECT_EQ(first_words(s.backend.read()), abandoned + " DECLARE INSERT") << s.backend.read();
            EXPECT_TRUE(s.db.in_transaction());
        } else {
            EXPECT_EQ(*stream, "ok");
            EXPECT_EQ(five, "ok");
            EXPECT_EQ(*unit, "ok");
            EXPECT_EQ(first_words(s.backend.read()), abandoned + " BEGIN DECLARE FETCH CLOSE COMMIT INSERT BEGIN INSERT COMMIT")
                << s.backend.read();
            EXPECT_FALSE(s.db.in_transaction());
        }
        s.db.disconnect(); // the session's end: no block, nothing held
        EXPECT_FALSE(s.db.in_transaction());
        const bool again = qb::io::async::run_sync(s.db.connect(second.dsn()));
        EXPECT_TRUE(again) << s.db.error().what();
        auto next = std::make_shared<std::string>("<not told>");
        if (again)
            sched.spawn(a_stream_to_cancel(s.db, next));
        EXPECT_TRUE(qb::pg::test::pump_until([&next] { return *next != "<not told>"; }, 5s)) << "the next session's stream waited";
        EXPECT_EQ(*next, "ok");
        EXPECT_EQ(first_words(second.read()), "BEGIN DECLARE FETCH CLOSE COMMIT") << second.read();
        s.db.disconnect();
        (void) qb::pg::test::pump_until([&second] { return second.ended(); }, 5s);
        second.join();
    }
}

// A stream's frame that outlives its connection touches nothing of it: its BEGIN queued behind a busy statement, or in
// flight, or the stream the guest of a block the caller opened (no record of its own, no seat: its unwind touches
// nothing); the connection destroyed (its queue discarded, no callback), then the frame destroyed -- its guard reaches
// the connection through its record's link only, cut with the connection (Huly QB-1283). Run under AddressSanitizer, a
// use after free is the failure.
TEST(PgsqlStartupError, AStreamsFrameDestroyedAfterItsConnectionTouchesNothingOfIt) {
    enum class At { queued, in_flight, guest };
    for (const At at : {At::queued, At::in_flight, At::guest}) {
        SCOPED_TRACE(at == At::queued ? "its BEGIN queued" : at == At::in_flight ? "its BEGIN in flight" : "a guest of the caller's block");
        TxResponder backend([at](std::string const &text, int) {
            Wish w;
            w.hold = at == At::queued      ? text == "SELECT 'BUSY'"
                     : at == At::in_flight ? text.rfind("BEGIN", 0) == 0
                                           : text.rfind("DECLARE", 0) == 0;
            return w;
        });
        ASSERT_TRUE(backend.listening());
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
        if (at == At::queued)
            db->execute("SELECT 'busy'", qb::pg::discard_query, qb::pg::discard_error);
        if (at == At::guest) {
            db->execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error);
            ASSERT_TRUE(qb::pg::test::pump_until([&db] { return db->in_transaction(); }, 5s));
        }
        auto        told  = std::make_shared<std::string>("<not told>");
        auto       &sched = qb::io::async::coro_scheduler();
        auto        frame = sched.spawn_tracked(a_stream_to_cancel(*db, told));
        char const *held  = at == At::queued ? "'BUSY'" : at == At::in_flight ? "BEGIN" : "DECLARE";
        ASSERT_TRUE(qb::pg::test::pump_until([&backend, held] { return backend.read().find(held) != std::string::npos; }, 5s));
        qb::pg::test::pump_for(20ms);
        db.reset(); // the connection destroyed; the stream's frame still waits
        qb::pg::test::pump_for(20ms);
        sched.cancel_spawned(frame); // touches nothing of the destroyed connection
        EXPECT_EQ(*told, "<not told>");
        backend.release();
        (void) qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s);
        backend.join();
    }
}

// A BEGIN refused by the server has nothing to end from its ERROR on, also when its ReadyForQuery comes in a later read:
// the frame resumes at the ERROR and returns before the BEGIN's node ends, and its record is no longer linked. A unit:
// nothing is queued for it -- the drain at the session's end reports no ROLLBACK. A stream: no gate is raised -- the
// next stream's BEGIN goes before another coroutine's INSERT, which runs in its block (Huly QB-1283).
TEST(PgsqlStartupError, ABeginRefusedInTwoReadsLeavesNothingToEnd) {
    for (const bool stream : {false, true}) {
        SCOPED_TRACE(stream ? "a stream" : "a unit");
        auto      begins = std::make_shared<int>(0);
        TxSession s([begins](std::string const &text, int) {
            Wish w;
            if (text.rfind("BEGIN", 0) == 0 && ++*begins == 1) {
                w.hold             = true;
                w.split            = true;
                w.force_error_code = "XX000";
            }
            w.hold = w.hold || text == "SELECT 'SLOW'";
            return w;
        });

        std::vector<std::string> completed;
        s.db.on_query_complete([&completed](qb::pg::query_info const &info) {
            completed.push_back(std::string{info.sql.empty() ? (info.kind == qb::pg::query_kind::rollback ? "ROLLBACK" : "?") : info.sql});
        });
        auto first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
        if (stream)
            qb::io::async::coro_scheduler().spawn(a_stream_to_cancel(s.db, first));
        else
            qb::io::async::coro_scheduler().spawn(a_unit_of(s.db, 1, first));
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("BEGIN") != std::string::npos; }, 5s));
        s.db.execute("SELECT 'slow'", qb::pg::discard_query, qb::pg::discard_error);
        qb::pg::test::pump_for(10ms);
        s.backend.release(); // the ERROR only
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return *first != "<not told>"; }, 5s));
        qb::pg::test::pump_for(20ms); // the frame returned; the BEGIN's ReadyForQuery not read yet
        s.backend.release();          // its ReadyForQuery; SELECT 'SLOW' sent and held
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("'SLOW'") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(10ms);
        EXPECT_NE(*first, "ok") << "the premise: its BEGIN refused";
        if (stream) {
            qb::io::async::coro_scheduler().spawn(a_stream_to_cancel(s.db, second));
            qb::pg::test::pump_for(10ms);
            std::string inserted = "<not told>";
            s.db.execute(
                insert(5), [&inserted](qb::pg::detail::Transaction &, qb::pg::results) { inserted = "ok"; },
                [&inserted](qb::pg::error::db_error const &e) { inserted = e.what(); });
            qb::pg::test::pump_for(10ms);
            s.backend.release();
            ASSERT_TRUE(qb::pg::test::pump_until([&] { return *second != "<not told>" && inserted != "<not told>"; }, 5s)) << s.backend.read();
            qb::pg::test::pump_for(20ms);
            EXPECT_EQ(*second, "ok");
            EXPECT_EQ(inserted, "ok");
            EXPECT_EQ(first_words(s.backend.read()), "BEGIN SELECT BEGIN INSERT DECLARE FETCH CLOSE COMMIT") << s.backend.read();
        } else {
            s.db.disconnect(); // the session ends: what is queued is drained
            qb::pg::test::pump_for(20ms);
            s.backend.release();
            for (auto const &c : completed)
                EXPECT_EQ(c.find("ROLLBACK"), std::string::npos) << "a ROLLBACK nobody asked for: " << c;
            EXPECT_EQ(first_words(s.backend.read()), "BEGIN SELECT") << s.backend.read();
        }
        s.db.on_query_complete(nullptr);
    }
}

namespace startup_error_test {
/// The responder's rule for one session of a seeded program: the k-th BEGIN refused (XX000) when bit k of `refuse` is
/// set, its ERROR and ReadyForQuery then in two reads when bit k of `split` is (the program releases it at its next step);
/// everything else accepted.
struct seeded_rule {
    std::uint64_t    refuse = 0, split = 0;
    std::atomic<int> begins{0}, splits{0};
};
/// A unit or a stream of a seeded program: what it was told, and whether its frame was destroyed.
struct seeded_frame {
    std::coroutine_handle<>      frame;
    std::shared_ptr<std::string> told      = std::make_shared<std::string>("<not told>");
    int                          unit      = 0; ///< its INSERT's value; 0: a stream
    bool                         destroyed = false;
};
/// A unit whose body chains its block first or not, then inserts `n`.
qb::io::async::task<void>
a_seeded_unit(qb::pg::tcp::database &db, bool chain, int n, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [chain, n](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        if (chain)
            (void) co_await tr.execute("COMMIT AND CHAIN");
        (void) co_await tr.execute(insert(n));
    });
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
/// The values the statements a session's server read left committed, by PostgreSQL's rule: an accepted BEGIN opens a
/// block; in it an INSERT waits for COMMIT (kept; AND CHAIN keeps the block open) or ROLLBACK (undone), and the
/// session's end undoes it; outside a block an INSERT is kept at once.
void
add_committed(std::string const &reads, std::uint64_t refuse, std::set<int> &committed) {
    bool             in_block = false;
    int              begins   = 0;
    std::vector<int> pending;
    for (std::size_t at = 0; at < reads.size();) {
        const auto        end  = reads.find(" | ", at);
        const std::string text = reads.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at                     = end == std::string::npos ? reads.size() : end + 3;
        if (text.rfind("BEGIN", 0) == 0) {
            const int k = begins++;
            in_block    = in_block || !(k < 64 && (refuse >> k & 1));
        } else if (text.rfind("INSERT INTO T VALUES (", 0) == 0) {
            const int v = std::atoi(text.c_str() + 22);
            if (in_block)
                pending.push_back(v);
            else
                committed.insert(v);
        } else if (text.rfind("COMMIT", 0) == 0) {
            committed.insert(pending.begin(), pending.end());
            pending.clear();
            in_block = text == "COMMIT AND CHAIN";
        } else if (text.rfind("ROLLBACK", 0) == 0) {
            pending.clear();
            in_block = false;
        }
    }
}
} // namespace startup_error_test

// Seeded programs on the responder, 200 seeds: units (a body that chains its block once in four) and streams begun,
// statements queued from a callback of another, frames destroyed where they wait, the session ended and another begun;
// each BEGIN accepted or refused by the seed, its ERROR and ReadyForQuery in one read or two; the loop turned a seeded
// number of times between steps, no wall clock. Once quiet: every frame not destroyed was told, no BEGIN is counted, no
// block is open, a stream begun then is told (the gate is down), and every unit told ok has its INSERT committed (no
// ROLLBACK went into its block). Then frames begun at the end and the connection go in a seeded order, the connection
// first or last -- under AddressSanitizer, a use after free is the failure. A seed replays its program and its loop
// turns; how the server's thread answers within them is the run's. A failing seed prints its replay: QB_PG_SEEDED=<seed>
// runs that one, and the program, each server's wire and what each frame was told (Huly QB-1283).
TEST(PgsqlStartupError, SeededProgramsLeaveTheConnectionQuiet) {
    using startup_error_test::seeded_frame;
    using startup_error_test::seeded_rule;
    auto               &sched  = qb::io::async::coro_scheduler();
    const char         *one    = std::getenv("QB_PG_SEEDED");
    const std::uint32_t first  = one != nullptr ? static_cast<std::uint32_t>(std::strtoul(one, nullptr, 10)) : 1;
    const std::uint32_t end    = one != nullptr ? first + 1 : 201;
    auto const         *result = ::testing::UnitTest::GetInstance()->current_test_info()->result();
    for (std::uint32_t seed = first; seed < end; ++seed) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        const int                                 parts_before = result->total_part_count();
        std::mt19937_64                           rng(seed);
        std::string                               program;
        std::vector<std::shared_ptr<seeded_rule>> rules;
        std::vector<std::unique_ptr<TxResponder>> servers;
        int                                       released = 0;
        auto                                      serve    = [&]() -> TxResponder                                         &{
            auto r    = std::make_shared<seeded_rule>();
            r->refuse = rng() & rng(); // about one BEGIN in four refused
            r->split  = rng();
            rules.push_back(r);
            released = 0;
            servers.push_back(std::make_unique<TxResponder>([r](std::string const &text, int) {
                Wish w;
                if (text.rfind("BEGIN", 0) == 0) {
                    const int k = r->begins++;
                    if (k < 64 && (r->refuse >> k & 1)) {
                        w.force_error_code = "XX000";
                        w.split            = (r->split >> k & 1) != 0; // the ERROR at once, its ReadyForQuery at a release
                        r->splits += w.split ? 1 : 0;
                    }
                }
                return w;
            }));
            return *servers.back();
        };
        auto release = [&] { // a split ReadyForQuery goes at the program's next step
            for (; released < rules.back()->splits.load(); ++released)
                servers.back()->release();
        };
        auto turns = [&](std::uint64_t n) { // the loop turned n times: what runs between two steps, no clock read
            program += " turns " + std::to_string(n) + ";";
            for (; n != 0; --n)
                qb::io::async::run(EVRUN_NOWAIT);
        };
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(serve().dsn())));
        std::vector<seeded_frame> frames;
        int                       value = 1;
        auto                      begin = [&](std::vector<seeded_frame> &into) {
            seeded_frame f;
            if (rng() % 2) {
                f.unit           = value++;
                const bool chain = rng() % 4 == 0;
                program += " unit " + std::to_string(f.unit) + (chain ? " chaining;" : ";");
                f.frame = sched.spawn_tracked(startup_error_test::a_seeded_unit(*db, chain, f.unit, f.told));
            } else {
                program += " stream;";
                f.frame = sched.spawn_tracked(a_stream_to_cancel(*db, f.told));
            }
            into.push_back(std::move(f));
        };
        auto destroy = [&](seeded_frame &f) {
            if (!f.destroyed && *f.told == "<not told>") // still suspended: its handle is still its own
                sched.cancel_spawned(f.frame);
            f.destroyed = true;
        };
        for (int step = 0; step < 12; ++step) {
            switch (rng() % 7) {
                case 0:
                case 1:
                case 2:
                    begin(frames);
                    break;
                case 3: {
                    const int m = 1000 + value++;
                    program += " callback inserting " + std::to_string(m) + ";";
                    db->execute(
                        "SELECT 'cb'",
                        [m](qb::pg::detail::Transaction &t, qb::pg::results) {
                            t.execute(insert(m), qb::pg::discard_query, qb::pg::discard_error);
                        },
                        qb::pg::discard_error);
                    break;
                }
                case 4:
                    if (!frames.empty()) {
                        const auto k = rng() % frames.size();
                        program += " destroy frame " + std::to_string(k) + ";";
                        destroy(frames[k]);
                    }
                    break;
                case 5:
                    if (servers.size() == 1 && rng() % 2) {
                        program += " session ended, another begun;";
                        db->disconnect();
                        ASSERT_TRUE(qb::io::async::run_sync(db->connect(serve().dsn()))) << db->error().what();
                    }
                    break;
                default:
                    break;
            }
            release();
            turns(rng() % 4);
        }
        const bool quiet = qb::pg::test::pump_until(
            [&] {
                release();
                return std::all_of(frames.begin(), frames.end(), [](seeded_frame const &f) { return f.destroyed || *f.told != "<not told>"; });
            },
            10s);
        EXPECT_TRUE(quiet) << "a frame never told";
        // Everything queued before it has had its answer once a statement queued now is answered: the queue's order.
        bool drained = false;
        db->execute(
            "SELECT 'quiet'", [&drained](qb::pg::detail::Transaction &, qb::pg::results) { drained = true; },
            [&drained](qb::pg::error::db_error const &) { drained = true; });
        EXPECT_TRUE(qb::pg::test::pump_until(
            [&] {
                release();
                return drained;
            },
            10s))
            << "the connection's queue never drained";
        EXPECT_FALSE(static_cast<qb::pg::detail::Transaction &>(*db).block_begin_queued());
        EXPECT_FALSE(db->in_transaction()) << "a block left open";
        auto probe = std::make_shared<std::string>("<not told>");
        sched.spawn(a_stream_to_cancel(*db, probe));
        EXPECT_TRUE(qb::pg::test::pump_until(
            [&] {
                release();
                return *probe != "<not told>";
            },
            5s))
            << "the streams' gate stayed up";
        std::set<int> committed;
        for (std::size_t i = 0; i < servers.size(); ++i)
            startup_error_test::add_committed(servers[i]->read(), rules[i]->refuse, committed);
        for (auto const &f : frames) {
            if (f.unit != 0 && *f.told == "ok") {
                EXPECT_TRUE(committed.count(f.unit)) << "unit " << f.unit << " told ok, its INSERT undone";
            }
        }
        if (result->total_part_count() != parts_before) { // what replays it
            std::string told;
            for (std::size_t k = 0; k < frames.size(); ++k)
                told += " [" + std::to_string(k) + (frames[k].unit != 0 ? " unit " + std::to_string(frames[k].unit) : std::string{" stream"})
                        + (frames[k].destroyed ? " destroyed" : "") + ": " + *frames[k].told + "]";
            std::printf("[seeded] replay: QB_PG_SEEDED=%u --gtest_filter=PgsqlStartupError.SeededProgramsLeaveTheConnectionQuiet\n"
                        "[seeded] program:%s\n[seeded] told:%s\n",
                        seed, program.c_str(), told.c_str());
            for (std::size_t i = 0; i < servers.size(); ++i)
                std::printf("[seeded] server %zu read: %s\n", i, servers[i]->read().c_str());
        }
        // The end: frames begun now, then they and the connection go in a seeded order.
        std::vector<seeded_frame> last;
        for (auto n = rng() % 3; n != 0; --n)
            begin(last);
        turns(rng() % 2);
        const bool connection_first = rng() % 2 != 0;
        if (connection_first)
            db.reset();
        for (auto &f : last)
            destroy(f);
        for (auto &f : frames)
            destroy(f);
        db.reset();
        qb::pg::test::pump_for(2ms);
        for (auto &s : servers)
            s->join(); // a ReadyForQuery still held is let go
    }
}

namespace startup_error_test {
/// A unit whose body reads its statement's reply and, refused, throws `transaction_abort{reply.error()}`, as
/// with_transaction's text prescribes.
qb::io::async::task<void>
a_unit_aborting_on_its_reply(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        auto one = co_await tr.execute(insert(2));
        if (!one.ok())
            throw qb::pg::transaction_abort{one.error()};
    });
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
/// A unit whose body ends its own block and opens another by plain SQL: the unit's COMMIT ends that one when it answers.
qb::io::async::task<void>
a_unit_leaving_a_plain_block(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute("COMMIT");
        (void) co_await tr.execute("BEGIN");
    });
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
/// A unit whose body runs a statement the server fails and goes on without reading it: the unit rolls the failed block
/// back when the body returns.
qb::io::async::task<void>
a_unit_going_on_after_a_failure(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(
        db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute("BAD"); });
    *told = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
/// How many statements the server read are exactly `sql`.
inline int
count_read(std::string const &reads, std::string const &sql) {
    int         n    = 0;
    std::size_t from = 0;
    while (from <= reads.size()) {
        const auto to = std::min(reads.find(" | ", from), reads.size());
        n += reads.compare(from, to - from, sql) == 0 ? 1 : 0;
        from = to + 3;
    }
    return n;
}
/// What a frame is waiting at when its session ends and its connection is destroyed right after.
enum class waiting_at {
    gate,
    stream_begin,
    fetch,
    unit_begin,
    unit_body,
    unit_commit,
    unit_body_aborts,
    unit_plain_commit,
    unit_failed_rollback
};
/// The program of one row: a stream or a unit begun, held by the server where `at` says (a stream waiting at the gate
/// behind a unit's abandoned block); its told string.
struct resumed_after {
    TxResponder                            backend;
    std::unique_ptr<qb::pg::tcp::database> db   = std::make_unique<qb::pg::tcp::database>();
    std::shared_ptr<std::string>           told = std::make_shared<std::string>("<not told>");
    std::coroutine_handle<>                frame;

    explicit resumed_after(waiting_at at)
        : backend([at, commits = std::make_shared<int>(0)](std::string const &text, int) {
            Wish w;
            w.hold = (at == waiting_at::gate && text == "INSERT INTO T VALUES (1)")
                     || ((at == waiting_at::stream_begin || at == waiting_at::unit_begin) && text.rfind("BEGIN", 0) == 0)
                     || (at == waiting_at::fetch && text.rfind("FETCH", 0) == 0)
                     || ((at == waiting_at::unit_body || at == waiting_at::unit_body_aborts) && text == "INSERT INTO T VALUES (2)")
                     || (at == waiting_at::unit_commit && text == "COMMIT")
                     || (at == waiting_at::unit_plain_commit && text == "COMMIT" && ++*commits == 2) // the unit's own
                     || (at == waiting_at::unit_failed_rollback && text == "ROLLBACK");
            return w;
        }) {}
    /// The frame begun and waiting where `at` says.
    bool
    set_up(waiting_at at) {
        if (!qb::io::async::run_sync(db->connect(backend.dsn())))
            return false;
        auto &sched = qb::io::async::coro_scheduler();
        if (at == waiting_at::gate) { // a unit's frame destroyed with its block open: the gate held behind its ROLLBACK
            auto unit = sched.spawn_tracked(a_unit_that_sends(*db, "", std::make_shared<std::string>()));
            if (!qb::pg::test::pump_until([this] { return backend.read().find("VALUES (1)") != std::string::npos; }, 5s))
                return false;
            qb::pg::test::pump_for(10ms);
            sched.cancel_spawned(unit);
        }
        const bool stream = at == waiting_at::gate || at == waiting_at::stream_begin || at == waiting_at::fetch;
        frame             = stream                                   ? sched.spawn_tracked(a_stream_to_cancel(*db, told))
                            : at == waiting_at::unit_body_aborts     ? sched.spawn_tracked(a_unit_aborting_on_its_reply(*db, told))
                            : at == waiting_at::unit_plain_commit    ? sched.spawn_tracked(a_unit_leaving_a_plain_block(*db, told))
                            : at == waiting_at::unit_failed_rollback ? sched.spawn_tracked(a_unit_going_on_after_a_failure(*db, told))
                                                                     : sched.spawn_tracked(a_unit_of(*db, 2, told));
        char const *held  = at == waiting_at::gate                                              ? "VALUES (1)"
                            : at == waiting_at::fetch                                           ? "FETCH"
                            : at == waiting_at::unit_body || at == waiting_at::unit_body_aborts ? "VALUES (2)"
                            : at == waiting_at::unit_commit                                     ? "COMMIT"
                                                                                                : "BEGIN";
        const int   need  = at == waiting_at::unit_plain_commit ? 2 : 1; // its own COMMIT is the second one
        if (at == waiting_at::unit_plain_commit)
            held = "COMMIT";
        if (at == waiting_at::unit_failed_rollback)
            held = "ROLLBACK";
        if (!qb::pg::test::pump_until(
                [this, held, need] {
                    return need == 1 ? backend.read().find(held) != std::string::npos : count_read(backend.read(), held) >= need;
                },
                5s))
            return false;
        qb::pg::test::pump_for(20ms);
        return *told == "<not told>";
    }
};
} // namespace startup_error_test

namespace startup_error_test {
/// The session ends (disconnect()) -- what the drain failed hands the waiting frame to the scheduler -- and the
/// connection is destroyed before the scheduler's next pass: deferred as the hooks' text prescribes (async::defer), then
/// at once. The frame reads its connection's liveness, held by value, after its resumption, and is told the refusal every
/// statement gets once its connection is gone, word for word, wherever it waited -- never what the session's end told
/// the statement it waited on ("database disconnected by client") --; at a COMMIT the server read and never answered,
/// that the outcome is unknown: the transaction may have been committed, never a refusal. Under AddressSanitizer, a use
/// after free is the failure (Huly QB-1283).
inline void
resumed_after_its_connections_destruction(waiting_at at) {
    const std::string refusal  = qb::pg::detail::pg_not_connected_error().what();
    const bool        in_doubt = at == waiting_at::unit_commit || at == waiting_at::unit_plain_commit; // its COMMIT read
    for (const bool deferred : {true, false}) {
        SCOPED_TRACE(deferred ? "the destruction deferred past the step" : "destroyed in the same step");
        resumed_after r(at);
        ASSERT_TRUE(r.set_up(at)) << r.backend.read();
        r.db->disconnect(); // the session's end: the frame handed to the scheduler
        if (deferred) {
            auto *db = &r.db;
            qb::io::async::defer([db] { db->reset(); });
        } else
            r.db.reset();
        ASSERT_TRUE(qb::pg::test::pump_until([&r] { return *r.told != "<not told>"; }, 5s)) << "never resumed";
        EXPECT_FALSE(r.db) << "the premise: destroyed before the frame's resumption";
        if (in_doubt) {
            EXPECT_NE(r.told->find("may have been committed (its outcome is unknown)"), std::string::npos) << *r.told;
        } else {
            EXPECT_EQ(*r.told, refusal);
        }
        r.backend.release();
    }
}
} // namespace startup_error_test

// No coroutine of the module touches its connection after the connection's destruction when it is RESUMED after it, and
// each is told the same refusal: one case per place a frame waits -- a stream at the gate, at its BEGIN, at its FETCH;
// a unit at its BEGIN, at its body's statement, at its COMMIT (Huly QB-1283).
TEST(PgsqlStartupError, AStreamWaitingAtTheGateResumedAfterItsConnectionsDestructionTouchesNothing) {
    startup_error_test::resumed_after_its_connections_destruction(startup_error_test::waiting_at::gate);
}
TEST(PgsqlStartupError, AStreamResumedAtItsBeginAfterItsConnectionsDestructionTouchesNothing) {
    startup_error_test::resumed_after_its_connections_destruction(startup_error_test::waiting_at::stream_begin);
}
TEST(PgsqlStartupError, AStreamResumedAtItsFetchAfterItsConnectionsDestructionTouchesNothing) {
    startup_error_test::resumed_after_its_connections_destruction(startup_error_test::waiting_at::fetch);
}
TEST(PgsqlStartupError, AUnitResumedAtItsBeginAfterItsConnectionsDestructionTouchesNothing) {
    startup_error_test::resumed_after_its_connections_destruction(startup_error_test::waiting_at::unit_begin);
}
TEST(PgsqlStartupError, AUnitResumedAfterItsBodyAfterItsConnectionsDestructionTouchesNothing) {
    startup_error_test::resumed_after_its_connections_destruction(startup_error_test::waiting_at::unit_body);
}
TEST(PgsqlStartupError, AUnitResumedAtItsCommitAfterItsConnectionsDestructionTouchesNothing) {
    startup_error_test::resumed_after_its_connections_destruction(startup_error_test::waiting_at::unit_commit);
}
// The body written as with_transaction's text prescribes -- it reads its statement's reply and throws
// transaction_abort{reply.error()} -- and the COMMIT a unit sends for a block plain SQL left open after its body ended its
// own: resumed after the connection's destruction, the unit is told the refusal there too (Huly QB-1283).
TEST(PgsqlStartupError, AUnitWhoseBodyAbortsOnItsReplyResumedAfterItsConnectionsDestructionIsToldTheRefusal) {
    startup_error_test::resumed_after_its_connections_destruction(startup_error_test::waiting_at::unit_body_aborts);
}
TEST(PgsqlStartupError, AUnitResumedAtThePlainBlocksCommitAfterItsConnectionsDestructionIsToldTheRefusal) {
    startup_error_test::resumed_after_its_connections_destruction(startup_error_test::waiting_at::unit_plain_commit);
}
// ... and the ROLLBACK a unit sends for the block a failed statement of its body left failed, the body gone on.
TEST(PgsqlStartupError, AUnitResumedAtTheRollbackOfItsFailedBlockAfterItsConnectionsDestructionIsToldTheRefusal) {
    startup_error_test::resumed_after_its_connections_destruction(startup_error_test::waiting_at::unit_failed_rollback);
}

namespace startup_error_test {
/// A unit whose body records that it ran, then inserts 7.
qb::io::async::task<void>
a_unit_marking(qb::pg::tcp::database &db, std::shared_ptr<bool> body_ran, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [body_ran](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        *body_ran = true;
        (void) co_await tr.execute(insert(7));
    });
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
/// One receive() of a co-consumer, kept.
qb::io::async::task<void>
receive_one(qb::pg::tcp::notify_co_consumer &c, std::shared_ptr<std::optional<qb::pg::notification>> got, std::shared_ptr<bool> done) {
    auto n = co_await c.receive();
    *got   = std::move(n);
    *done  = true;
}
} // namespace startup_error_test

// A unit whose BEGIN was answered OK, resumed after its connection's destruction, runs no body: the connection is
// destroyed in the loop turn that read that answer, before the turn's coroutines run (async::defer from
// on_query_complete, which runs ahead of them). The unit is told the refusal every statement gets once its connection is
// gone; the server read its BEGIN and nothing more. Under AddressSanitizer, a body run on the destroyed connection is a
// use after free (Huly QB-1283).
TEST(PgsqlStartupError, AUnitWhoseBeginWasAnsweredResumedAfterItsConnectionsDestructionRunsNoBody) {
    TxResponder backend;
    ASSERT_TRUE(backend.listening());
    auto db = std::make_unique<qb::pg::tcp::database>();
    ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
    auto *slot      = &db;
    auto  destroyed = std::make_shared<bool>(false);
    db->on_query_complete([slot, destroyed](qb::pg::query_info const &q) {
        if (q.ok && q.sql.rfind("BEGIN", 0) == 0)
            qb::io::async::defer([slot, destroyed] {
                slot->reset();
                *destroyed = true;
            });
    });
    auto told = std::make_shared<std::string>("<not told>");
    auto ran  = std::make_shared<bool>(false);
    qb::io::async::coro_scheduler().spawn(startup_error_test::a_unit_marking(*db, ran, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s)) << backend.read();
    EXPECT_TRUE(*destroyed) << "the premise: the connection destroyed in the turn that read the BEGIN's answer";
    EXPECT_FALSE(*ran) << "the body ran on a destroyed connection";
    EXPECT_EQ(*told, std::string{qb::pg::detail::pg_not_connected_error().what()});
    EXPECT_EQ(first_words(backend.read()), "BEGIN") << backend.read();
    backend.join();
}

// A unit whose BEGIN is dropped at its turn -- a block plain SQL opened is open there --, its connection destroyed in the
// loop turn that read that block's BEGIN (async::defer from on_query_complete, ahead of the turn's coroutines): resumed,
// the unit is told the refusal every statement gets once its connection is gone, not the nesting refusal; no body runs,
// and the server read the plain BEGIN alone (Huly QB-1283).
TEST(PgsqlStartupError, AUnitWhoseBeginWasDroppedAtItsTurnResumedAfterItsConnectionsDestructionIsToldTheRefusal) {
    TxResponder backend([](std::string const &text, int) {
        Wish w;
        w.hold = text == "BEGIN"; // the plain BEGIN, held: the unit's own queues behind it
        return w;
    });
    ASSERT_TRUE(backend.listening());
    auto db = std::make_unique<qb::pg::tcp::database>();
    ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
    db->execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error);
    auto told = std::make_shared<std::string>("<not told>");
    auto ran  = std::make_shared<bool>(false);
    qb::io::async::coro_scheduler().spawn(startup_error_test::a_unit_marking(*db, ran, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("BEGIN") != std::string::npos; }, 5s));
    qb::pg::test::pump_for(10ms);
    ASSERT_EQ(*told, "<not told>") << "the premise: the unit waits at its BEGIN";
    auto *slot      = &db;
    auto  destroyed = std::make_shared<bool>(false);
    db->on_query_complete([slot, destroyed](qb::pg::query_info const &q) {
        if (q.ok && q.sql.rfind("BEGIN", 0) == 0)
            qb::io::async::defer([slot, destroyed] {
                slot->reset();
                *destroyed = true;
            });
    });
    backend.release(); // the plain BEGIN answered: a block is open at the unit's BEGIN's turn
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s)) << backend.read();
    EXPECT_TRUE(*destroyed) << "the premise: the connection destroyed in the turn that read the plain BEGIN's answer";
    EXPECT_FALSE(*ran) << "the body ran";
    EXPECT_EQ(*told, std::string{qb::pg::detail::pg_not_connected_error().what()});
    EXPECT_EQ(first_words(backend.read()), "BEGIN") << backend.read();
    backend.join();
}

// A stream whose rows were all delivered and whose session ends before the streams' block is committed -- its CLOSE
// held, the session ended by disconnect(), the connection alive -- is told the failure, never ok: its block was never
// committed. The words are the refusal a statement gets once its session is gone, those 3.3.0 told (its COMMIT, queued
// on the handle that was down, refused), those a unit gets for its block lost with its session. The server read BEGIN
// DECLARE FETCH CLOSE, no COMMIT (Huly QB-1283).
TEST(PgsqlStartupError, AStreamWhoseSessionEndsBeforeItsBlockIsCommittedIsToldTheRefusal) {
    TxResponder backend([](std::string const &text, int) {
        Wish w;
        w.hold = text.rfind("CLOSE", 0) == 0;
        return w;
    });
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto told = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(startup_error_test::a_stream_to_cancel(db, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("CLOSE") != std::string::npos; }, 5s)) << backend.read();
    qb::pg::test::pump_for(10ms);
    ASSERT_EQ(*told, "<not told>") << "the premise: the stream waits at its CLOSE, its rows delivered";
    db.disconnect();
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s));
    EXPECT_EQ(*told, std::string{qb::pg::detail::pg_not_connected_error().what()}) << "a block never committed was told ok";
    EXPECT_EQ(first_words(backend.read()), "BEGIN DECLARE FETCH CLOSE") << backend.read();
    backend.release();
    backend.join();
}

namespace startup_error_test {
/// A unit whose body ends its own block, then opens another by plain SQL and inserts 3 in it: the unit ends that block.
qb::io::async::task<void>
a_unit_opening_a_plain_block(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute("COMMIT");
        (void) co_await tr.execute("BEGIN");
        (void) co_await tr.execute(insert(3));
    });
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
/// The coroutine API across a session's end: begin() and an INSERT, disconnect(), connect() to `second`; then `then` --
/// "commit", "commit twice", "rollback, commit", "begin, commit", "begin, commit twice" --, each answer in `*told`.
qb::io::async::task<void>
a_raw_block_across_sessions(qb::pg::tcp::database &db, std::string second, std::string then, std::shared_ptr<std::string> told) {
    auto word = [](auto const &r) {
        return r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    };
    auto b = co_await db.begin();
    auto i = co_await db.execute(insert(4));
    db.disconnect();
    const bool  again = co_await db.connect(second);
    std::string said  = word(b) + " | " + word(i) + " | " + (again ? "connected" : "not connected");
    if (then == "commit" || then == "commit twice")
        said += " | " + word(co_await db.commit());
    if (then == "commit twice")
        said += " | " + word(co_await db.commit());
    if (then == "rollback, commit") {
        said += " | " + word(co_await db.rollback());
        said += " | " + word(co_await db.commit());
    }
    if (then == "begin, commit" || then == "begin, commit twice") {
        said += " | " + word(co_await db.begin());
        said += " | " + word(co_await db.commit());
    }
    if (then == "begin, commit twice")
        said += " | " + word(co_await db.commit());
    *told = said;
}
/// A unit whose body ends its session (disconnect(), its INSERT answered), then connect() to `second` and a COMMIT: the
/// unit's answer, the connection's and the COMMIT's in `*told`.
qb::io::async::task<void>
a_unit_lost_then_a_commit(qb::pg::tcp::database &db, std::string second, std::shared_ptr<std::string> told) {
    auto word = [](auto const &r) {
        return r.ok() ? std::string{"ok"} : std::string{r.error().what()};
    };
    auto       u     = co_await qb::pg::with_transaction(db, [&db](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute(insert(5));
        db.disconnect();
    });
    const bool again = co_await db.connect(second);
    *told            = word(u) + " | " + (again ? "connected" : "not connected") + " | " + word(co_await db.commit());
}
} // namespace startup_error_test

// A unit whose body ended its own block and opened another by plain SQL, the session ended (disconnect()) at that block's
// INSERT: the unit was to COMMIT that block; the session is gone, so the block was never committed -- the unit is told the
// refusal, as 3.3.0 told it (its COMMIT refused on the handle that was down), never ok. The connection keeps the trace of
// a session that ended inside a block nobody watched. The server read BEGIN COMMIT BEGIN INSERT (Huly QB-1283).
TEST(PgsqlStartupError, AUnitWhosePlainBlockIsLostWithItsSessionIsToldTheRefusal) {
    TxResponder backend([](std::string const &text, int) {
        Wish w;
        w.hold = text == "INSERT INTO T VALUES (3)"; // the responder reads a statement in upper case
        return w;
    });
    ASSERT_TRUE(backend.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    auto told = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(startup_error_test::a_unit_opening_a_plain_block(db, told));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("VALUES (3)") != std::string::npos; }, 5s)) << backend.read();
    qb::pg::test::pump_for(10ms);
    ASSERT_EQ(*told, "<not told>") << "the premise: the body waits at its plain block's INSERT";
    db.disconnect();
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s));
    EXPECT_EQ(*told, std::string{qb::pg::detail::pg_not_connected_error().what()}) << "a plain block lost with its session was told ok";
    EXPECT_EQ(first_words(backend.read()), "BEGIN COMMIT BEGIN INSERT") << backend.read();
    backend.release();
    backend.join();
}

namespace startup_error_test {
/// A unit whose body ends its own block, opens another by plain SQL and inserts 3 in it, every reply read, then waits for
/// `go` -- other work of the body, a timer, a call elsewhere -- before it returns.
qb::io::async::task<void>
a_unit_whose_plain_block_waits(qb::pg::tcp::database &db, std::shared_ptr<bool> go, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [go](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute("COMMIT");
        (void) co_await tr.execute("BEGIN");
        (void) co_await tr.execute(insert(3));
        while (!*go)
            co_await qb::io::async::sleep(std::chrono::milliseconds(2));
    });
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
} // namespace startup_error_test

// A unit resumed after its connection's destruction answers for the block plain SQL left open on its own session as every
// unit does: that block was never committed, so the unit is told the refusal, never ok. Its body ended its own block
// (committed) and opened another by plain SQL; that block's INSERT held, the session ended by disconnect() and the
// connection destroyed before the unit resumed -- deferred as the hooks' text prescribes, then at once --; or the
// connection destroyed with the session live while the body does other work, the destruction ending the session. The
// unit reads what its session left in its own record (its liveness), never the destroyed connection: under
// AddressSanitizer, a read of the connection is a use after free (Huly QB-1283).
TEST(PgsqlStartupError, AUnitResumedAfterItsConnectionsDestructionIsToldItsLostPlainBlock) {
    const std::string refusal = qb::pg::detail::pg_not_connected_error().what();
    for (const bool deferred : {true, false}) {
        SCOPED_TRACE(deferred ? "the destruction deferred past the step" : "destroyed in the same step");
        TxResponder backend([](std::string const &text, int) {
            Wish w;
            w.hold = text == "INSERT INTO T VALUES (3)"; // the responder reads a statement in upper case
            return w;
        });
        ASSERT_TRUE(backend.listening());
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(startup_error_test::a_unit_opening_a_plain_block(*db, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("VALUES (3)") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(10ms);
        ASSERT_EQ(*told, "<not told>") << "the premise: the body waits at its plain block's INSERT";
        db->disconnect();
        if (deferred) {
            auto *held = &db;
            qb::io::async::defer([held] { held->reset(); });
        } else
            db.reset();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s)) << "never resumed";
        EXPECT_FALSE(db) << "the premise: destroyed before the unit resumed";
        EXPECT_EQ(*told, refusal) << "a plain block lost with the unit's session was told ok";
        EXPECT_EQ(first_words(backend.read()), "BEGIN COMMIT BEGIN INSERT") << backend.read();
        backend.release();
    }
    {
        SCOPED_TRACE("destroyed with its session live, the body doing other work");
        TxResponder backend;
        ASSERT_TRUE(backend.listening());
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
        auto go   = std::make_shared<bool>(false);
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(startup_error_test::a_unit_whose_plain_block_waits(*db, go, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.saw("VALUES (3)"); }, 5s)) << backend.read();
        qb::pg::test::pump_for(10ms);
        ASSERT_EQ(*told, "<not told>") << "the premise: the body does other work, its plain block open";
        db.reset(); // the session ends with the destruction
        *go = true;
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s)) << "never resumed";
        EXPECT_EQ(*told, refusal) << "a plain block lost with the unit's session was told ok";
        EXPECT_EQ(first_words(backend.read()), "BEGIN COMMIT BEGIN INSERT") << backend.read();
    }
}

// The coroutine API's COMMIT on a session that did not begin the block it would end: begin() and an INSERT, the session
// ended by disconnect(), connect() to a new one. That block was lost with its session; the server would answer COMMIT (no
// transaction in progress, a warning) and the program be told ok. The COMMIT is refused, never sent, as a connection error
// naming the cause -- the family of the refusal a lost block gets --, once: a second COMMIT goes out. A ROLLBACK goes out,
// told ok (nothing was committed), and ends the refusal; so does a BEGIN on the new session (Huly QB-1283).
TEST(PgsqlStartupError, TheCoroutineApisCommitOfABlockLostWithItsSessionIsRefused) {
    const std::string refused =
        "transaction block lost with its session; query rejected (nothing done in that block, the last one of the session, was committed)";
    struct Row {
        char const *then;
        char const *said;        ///< what each statement was told after the reconnection; R: the refusal
        char const *second_read; ///< what the new session's server read
    };
    for (auto const &row :
         {Row{"commit", "R", ""}, Row{"commit twice", "R | ok", "COMMIT"}, Row{"rollback, commit", "ok | ok", "ROLLBACK COMMIT"},
          Row{"begin, commit", "ok | ok", "BEGIN COMMIT"}, Row{"begin, commit twice", "ok | ok | ok", "BEGIN COMMIT COMMIT"}}) {
        SCOPED_TRACE(row.then);
        TxResponder first, second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(startup_error_test::a_raw_block_across_sessions(db, second.dsn(), row.then, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        std::string expected = std::string{"ok | ok | connected | "} + row.said;
        if (const auto at = expected.find('R'); at != std::string::npos)
            expected.replace(at, 1, refused);
        EXPECT_EQ(*told, expected);
        EXPECT_EQ(first_words(first.read()), "BEGIN INSERT") << first.read();
        EXPECT_EQ(second.read().empty() ? std::string{} : first_words(second.read()), row.second_read) << second.read();
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

// The trace is never a unit's: a unit's own block lost with its session is told to the unit itself (the refusal), and
// a COMMIT on the next session goes out and is told ok, as before (Huly QB-1283).
TEST(PgsqlStartupError, AUnitsOwnBlockLostWithItsSessionLeavesTheNextCommitAlone) {
    TxResponder first, second;
    ASSERT_TRUE(first.listening() && second.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
    auto told = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(startup_error_test::a_unit_lost_then_a_commit(db, second.dsn(), told));
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
    EXPECT_EQ(*told, std::string{qb::pg::detail::pg_not_connected_error().what()} + " | connected | ok");
    EXPECT_EQ(first_words(first.read()), "BEGIN INSERT") << first.read();
    EXPECT_EQ(first_words(second.read()), "COMMIT") << second.read();
    db.disconnect();
    qb::pg::test::pump_for(5ms);
}

// A receiver handed a gap marker reads nothing of its consumer when it is resumed after the consumer's destruction: a
// receiver parked in receive(), a marker handed to it as a reconnected session's ready hands one (on_pg_notify_gap), the
// consumer destroyed before the receiver's turn. It resumes with the marker; the marker's account stays the consumer's.
// Under AddressSanitizer, reading that account is a use after free (Huly QB-1283). No server.
TEST(PgsqlStartupError, AReceiverHandedAGapResumedAfterItsConsumersDestructionReadsNothingOfIt) {
    auto c    = std::make_unique<qb::pg::tcp::notify_co_consumer>();
    auto got  = std::make_shared<std::optional<qb::pg::notification>>();
    auto done = std::make_shared<bool>(false);
    qb::io::async::coro_scheduler().spawn(startup_error_test::receive_one(*c, got, done));
    qb::pg::test::pump_for(5ms);
    ASSERT_FALSE(*done) << "the premise: the receiver parked";
    c->on_pg_notify_gap(qb::io::gap_info{qb::io::gap_reason::reconnect, 0}); // handed to the parked receiver
    ASSERT_FALSE(*done) << "the premise: handed, not resumed yet";
    c.reset(); // the consumer destroyed before the receiver's turn
    ASSERT_TRUE(qb::pg::test::pump_until([&done] { return *done; }, 2s)) << "never resumed";
    ASSERT_TRUE(got->has_value());
    EXPECT_EQ((*got)->kind, qb::pg::notification_kind::gap);
}

// No hold of the streams' gate is left on it when the next session's stream begins: the last one out of the streams'
// block (its COMMIT held by the server), or the point behind an abandoned unit's ROLLBACK (its INSERT held), holds the
// gate while a stream waits there; disconnect() ends the session: the waiting stream is told the refusal, and the last
// one out its COMMIT's outcome, before any session follows; the connection connects again, and a stream there opens its
// block and delivers its rows. Red when the drained point gives nothing back. It does not tell a hold its owner gave
// back from one the session's end would clear: no program was found in which the two differ (Huly QB-1283).
TEST(PgsqlStartupError, AHoldOfAnEndedSessionLeavesTheNextSessionsGateOpen) {
    const std::string refusal = qb::pg::detail::pg_not_connected_error().what();
    for (const bool unit : {false, true}) {
        SCOPED_TRACE(unit ? "the point behind an abandoned unit's ROLLBACK" : "the last one out of the streams' block");
        TxResponder first([unit](std::string const &text, int) {
            Wish w;
            w.hold = unit ? text == "INSERT INTO T VALUES (1)" : text == "COMMIT";
            return w;
        });
        ASSERT_TRUE(first.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        auto &sched  = qb::io::async::coro_scheduler();
        auto  holder = std::make_shared<std::string>("<not told>"), waiter = std::make_shared<std::string>("<not told>");
        if (unit) {
            auto u = sched.spawn_tracked(a_unit_that_sends(db, "", holder));
            ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.read().find("VALUES (1)") != std::string::npos; }, 5s));
            qb::pg::test::pump_for(10ms);
            sched.cancel_spawned(u); // its ROLLBACK queued behind the held INSERT, the point behind it holds the gate
        } else {
            sched.spawn(a_stream_to_cancel(db, holder));
            ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.read().find("COMMIT") != std::string::npos; }, 5s));
        }
        sched.spawn(a_stream_to_cancel(db, waiter));
        qb::pg::test::pump_for(20ms);
        ASSERT_EQ(*waiter, "<not told>") << "the premise: it waits at the gate";
        db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&waiter] { return *waiter != "<not told>"; }, 5s)) << "the waiter never told";
        EXPECT_EQ(*waiter, refusal);
        if (!unit) { // the last one out waits on nothing a later session gives: told with no server behind it
            EXPECT_TRUE(qb::pg::test::pump_until([&holder] { return *holder != "<not told>"; }, 5s)) << "the last one out never told";
            EXPECT_NE(holder->find("its outcome is unknown"), std::string::npos) << *holder;
        }
        first.release();
        TxResponder second;
        ASSERT_TRUE(second.listening());
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
        auto next = std::make_shared<std::string>("<not told>");
        sched.spawn(a_stream_to_cancel(db, next));
        EXPECT_TRUE(qb::pg::test::pump_until([&next] { return *next != "<not told>"; }, 5s)) << "the next session's gate stayed up";
        EXPECT_EQ(*next, "ok");
        EXPECT_EQ(first_words(second.read()), "BEGIN DECLARE FETCH CLOSE COMMIT") << second.read();
        db.disconnect();
        first.join();
        second.join();
    }
}

// A stream let go by the session's end and resumed after its connection's destruction is told the refusal, whatever is
// given back to the gate after that destruction: the last one out's COMMIT is answered -- its frame due to resume first
// --, then in the same loop turn disconnect() lets the waiting stream go behind it and the connection is destroyed
// (async::defer from on_query_complete). The last one out then gives its hold back to a gate the destruction emptied:
// nothing to give back to, and the stream that resumes next finds no hold (Huly QB-1283).
TEST(PgsqlStartupError, AStreamLetGoAsItsConnectionIsDestroyedIsToldTheRefusal) {
    const std::string refusal = qb::pg::detail::pg_not_connected_error().what();
    TxResponder       backend([](std::string const &text, int) {
        Wish w;
        w.hold = text == "COMMIT";
        return w;
    });
    ASSERT_TRUE(backend.listening());
    auto db = std::make_unique<qb::pg::tcp::database>();
    ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
    auto &sched = qb::io::async::coro_scheduler();
    auto  last = std::make_shared<std::string>("<not told>"), waiter = std::make_shared<std::string>("<not told>");
    sched.spawn(a_stream_to_cancel(*db, last));
    ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("COMMIT") != std::string::npos; }, 5s));
    sched.spawn(a_stream_to_cancel(*db, waiter));
    qb::pg::test::pump_for(20ms);
    ASSERT_EQ(*waiter, "<not told>") << "the premise: it waits at the gate";
    auto *slot      = &db;
    auto  destroyed = std::make_shared<bool>(false);
    db->on_query_complete([slot, destroyed](qb::pg::query_info const &q) {
        if (q.ok && q.sql == "COMMIT")
            qb::io::async::defer([slot, destroyed] {
                (*slot)->disconnect();
                slot->reset();
                *destroyed = true;
            });
    });
    backend.release(); // the COMMIT answered: the last one out's frame is due to resume before the waiter's
    ASSERT_TRUE(qb::pg::test::pump_until([&waiter] { return *waiter != "<not told>"; }, 5s)) << "the waiter never told";
    EXPECT_TRUE(*destroyed) << "the premise: the connection destroyed in the turn that read the COMMIT's answer";
    EXPECT_EQ(*last, "ok") << "its COMMIT was answered";
    EXPECT_EQ(*waiter, refusal);
    backend.join();
}

// The connection's destruction lets no waiter of the streams' gate go, and nothing given back afterwards does: the
// last one out of the streams' block holds the gate (its COMMIT held by the server) and a stream waits; the connection
// is destroyed, then the last one out's frame (its guard gives its hold back), then the waiter's -- and the other order,
// the frames first. The waiter is never resumed (Huly QB-1283). Run under AddressSanitizer.
TEST(PgsqlStartupError, AStreamWaitingWhenItsConnectionIsDestroyedIsNeverResumed) {
    for (const bool connection_first : {true, false}) {
        SCOPED_TRACE(connection_first ? "the connection first" : "the frames first");
        TxResponder backend([](std::string const &text, int) {
            Wish w;
            w.hold = text == "COMMIT";
            return w;
        });
        ASSERT_TRUE(backend.listening());
        auto db = std::make_unique<qb::pg::tcp::database>();
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(backend.dsn())));
        auto  last = std::make_shared<std::string>("<not told>"), waiter = std::make_shared<std::string>("<not told>");
        auto &sched = qb::io::async::coro_scheduler();
        auto  l     = sched.spawn_tracked(a_stream_to_cancel(*db, last));
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.read().find("COMMIT") != std::string::npos; }, 5s));
        auto w = sched.spawn_tracked(a_stream_to_cancel(*db, waiter));
        qb::pg::test::pump_for(20ms);
        ASSERT_EQ(*waiter, "<not told>") << "the premise: it waits at the gate";
        if (connection_first)
            db.reset();
        sched.cancel_spawned(l); // its guard gives its hold back
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(*waiter, "<not told>") << "a waiter let go: " << backend.read();
        if (*waiter == "<not told>")
            sched.cancel_spawned(w);
        db.reset();
        qb::pg::test::pump_for(10ms);
        backend.release();
    }
}

// A unit's block is ended by its abandoned block's ROLLBACK, whichever block its record names at that ROLLBACK's turn:
// the body's COMMIT AND CHAIN, or ROLLBACK AND CHAIN, still in flight when the frame is destroyed -- the record follows
// the chain, the ROLLBACK ends the chained block, and what is queued after runs outside it (another coroutine's INSERT
// told ok and kept, a stream, a unit). A block another owner's BEGIN opened is never its own: another coroutine's
// string `COMMIT; BEGIN` queued before the destruction ends the record at its BEGIN's tag, and the ROLLBACK is not
// sent into the block that BEGIN opened (Huly QB-1283).
TEST(PgsqlStartupError, AUnitsBlockIsEndedWhereverItsChainLedIt) {
    struct Row {
        char const *said;
        std::string body;  ///< what the body sends, held by the server
        std::string other; ///< another coroutine's string queued in the block before the destruction
    };
    const Row rows[] = {
        {"its body's COMMIT AND CHAIN in flight", "COMMIT AND CHAIN", ""},
        {"its body's ROLLBACK AND CHAIN in flight", "ROLLBACK AND CHAIN", ""},
        {"another coroutine's COMMIT; BEGIN", "", "COMMIT; BEGIN"},
    };
    for (auto const &row : rows) {
        SCOPED_TRACE(row.said);
        TxSession s([held = row.body.empty() ? std::string{"INSERT INTO T VALUES (1)"} : row.body](std::string const &text, int) {
            Wish w;
            w.hold = text == held;
            return w;
        });

        auto  told  = std::make_shared<std::string>("<not told>");
        auto &sched = qb::io::async::coro_scheduler();
        auto  u     = sched.spawn_tracked(a_unit_that_sends(s.db, row.body, told));
        ASSERT_TRUE(qb::pg::test::pump_until(
            [&s, &row] { return s.backend.read().find(row.body.empty() ? "VALUES (1)" : row.body) != std::string::npos; }, 5s));
        std::string other = "<not told>";
        if (!row.other.empty())
            s.db.execute(
                row.other, [&other](qb::pg::detail::Transaction &, qb::pg::results) { other = "ok"; },
                [&other](qb::pg::error::db_error const &e) { other = e.what(); });
        qb::pg::test::pump_for(10ms);
        sched.cancel_spawned(u); // the chain (or the INSERT) in flight: the rule queues the ROLLBACK
        s.backend.release();
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return !s.db.block_begin_queued() && s.backend.queries() > 0; }, 5s));
        qb::pg::test::pump_for(50ms);
        std::string five = "<not told>";
        s.db.execute(
            insert(5), [&five](qb::pg::detail::Transaction &, qb::pg::results) { five = "ok"; },
            [&five](qb::pg::error::db_error const &e) { five = e.what(); });
        ASSERT_TRUE(qb::pg::test::pump_until([&five] { return five != "<not told>"; }, 5s));
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(five, "ok");
        if (row.other.empty()) {
            EXPECT_EQ(first_words(s.backend.read()), "BEGIN " + first_words(row.body) + " ROLLBACK INSERT") << s.backend.read();
            EXPECT_FALSE(s.db.in_transaction()) << "INSERT 5 ran outside any block: kept";
            auto stream = std::make_shared<std::string>("<not told>"), unit = std::make_shared<std::string>("<not told>");
            sched.spawn(a_stream_to_cancel(s.db, stream));
            ASSERT_TRUE(qb::pg::test::pump_until([&stream] { return *stream != "<not told>"; }, 5s));
            sched.spawn(a_unit_of(s.db, 6, unit));
            ASSERT_TRUE(qb::pg::test::pump_until([&unit] { return *unit != "<not told>"; }, 5s));
            EXPECT_EQ(*stream, "ok");
            EXPECT_EQ(*unit, "ok");
        } else {
            EXPECT_EQ(other, "ok");
            EXPECT_EQ(first_words(s.backend.read()), "BEGIN INSERT COMMIT; INSERT")
                << "no ROLLBACK into the block BEGIN opened: " << s.backend.read();
            EXPECT_TRUE(s.db.in_transaction()) << "the block the other coroutine's BEGIN opened is left to it";
        }
    }
}

// The streams never chain: a chain in their block is another coroutine's, and the chained block is that coroutine's. A
// stream's FETCH held, another coroutine's COMMIT AND CHAIN then INSERT 7 queued; the FETCH answered, the stream's frame
// destroyed after the chain, or not destroyed; that coroutine's COMMIT queued: nothing of the streams goes into the
// chained block, the streams' abandoned block's ROLLBACK included -- INSERT 7 and its COMMIT told ok, kept (Huly QB-1283).
TEST(PgsqlStartupError, TheStreamsBlockChainedByAnotherCoroutineIsLeftToIt) {
    for (const bool destroyed : {true, false}) {
        SCOPED_TRACE(destroyed ? "the stream's frame destroyed after the chain" : "the stream not destroyed");
        TxSession s([](std::string const &text, int) {
            Wish w;
            w.hold = text.rfind("FETCH", 0) == 0 || text == "INSERT INTO T VALUES (7)";
            return w;
        });

        auto  told  = std::make_shared<std::string>("<not told>");
        auto &sched = qb::io::async::coro_scheduler();
        auto  f     = sched.spawn_tracked(a_stream_to_cancel(s.db, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("FETCH") != std::string::npos; }, 5s));
        std::string chain = "<not told>", seven = "<not told>", commit = "<not told>";
        s.db.execute(
            "COMMIT AND CHAIN", [&chain](qb::pg::detail::Transaction &, qb::pg::results) { chain = "ok"; },
            [&chain](qb::pg::error::db_error const &e) { chain = e.what(); });
        s.db.execute(
            insert(7), [&seven](qb::pg::detail::Transaction &, qb::pg::results) { seven = "ok"; },
            [&seven](qb::pg::error::db_error const &e) { seven = e.what(); });
        s.backend.release(); // the FETCH: the stream queues its CLOSE behind the chain and INSERT 7 (held)
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.read().find("(7)") != std::string::npos; }, 5s));
        qb::pg::test::pump_for(10ms);
        if (destroyed)
            sched.cancel_spawned(f);
        s.db.execute(
            "COMMIT", [&commit](qb::pg::detail::Transaction &, qb::pg::results) { commit = "ok"; },
            [&commit](qb::pg::error::db_error const &e) { commit = e.what(); });
        s.backend.release(); // INSERT 7
        ASSERT_TRUE(qb::pg::test::pump_until([&commit] { return commit != "<not told>"; }, 5s)) << s.backend.read();
        qb::pg::test::pump_for(20ms);
        EXPECT_EQ(chain, "ok");
        EXPECT_EQ(seven, "ok");
        EXPECT_EQ(commit, "ok");
        EXPECT_EQ(first_words(s.backend.read()), "BEGIN DECLARE FETCH COMMIT INSERT COMMIT") << s.backend.read();
        EXPECT_FALSE(s.db.in_transaction());
    }
}

namespace startup_error_test {
/// What a reply said: "ok", or its error's text -- prefixed "IN DOUBT: " when its value says the outcome is unknown
/// (SQLSTATE 08007, transaction_resolution_unknown: the statement may have been processed).
template <typename R>
std::string
said(R const &r) {
    if (r.ok())
        return "ok";
    const bool doubt = r.error().sqlstate == qb::pg::sqlstate::transaction_resolution_unknown;
    return (doubt ? std::string{"IN DOUBT: "} : std::string{}) + r.error().what();
}
/// begin() and an INSERT, then `end` -- held or dropped by the server --; the session ends meanwhile (the case's
/// disconnect(), or the server's close); then connect() to `second` and `then`, each statement's answer in `*told`.
qb::io::async::task<void>
a_block_whose_end_is_in_flight(qb::pg::tcp::database &db, std::string end, std::string second, std::vector<std::string> then,
                               std::shared_ptr<std::string> told) {
    std::string out = said(co_await db.begin());
    out += " | " + said(co_await db.execute(insert(4)));
    out += " | " + said(co_await db.execute(end));
    const bool again = co_await db.connect(second);
    out += std::string{" | "} + (again ? "connected" : "not connected");
    for (auto const &sql : then)
        out += " | " + said(co_await db.execute(sql));
    *told = out;
}
/// A unit whose body ends its own block by COMMIT (`body_commits`), or leaves it to the unit's COMMIT; the told answer.
qb::io::async::task<void>
a_unit_ending_its_block(qb::pg::tcp::database &db, bool body_commits, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [body_commits](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute(insert(8));
        if (body_commits)
            (void) co_await tr.execute("COMMIT");
    });
    *told  = said(r);
}
/// A stream of one batch: its rows, its CLOSE, then -- the last one out -- its COMMIT; the told answer.
qb::io::async::task<void>
a_stream_of_one_batch(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await db.query_stream("SELECT g", 10, [](auto const &) {});
    *told  = said(r);
}
/// A unit whose body ends its own block, opens another by plain SQL, inserts 3 in it -- every reply ok --, then waits for
/// `go` and sends `then` (none, "SELECT 1", "BEGIN" + an INSERT, "COMMIT") before it returns.
qb::io::async::task<void>
a_unit_whose_plain_block_then(qb::pg::tcp::database &db, std::shared_ptr<bool> go, std::string then, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [go, then](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute("COMMIT");
        (void) co_await tr.execute("BEGIN");
        (void) co_await tr.execute(insert(3));
        while (!*go)
            co_await qb::io::async::sleep(std::chrono::milliseconds(2));
        if (then == "select")
            (void) co_await tr.execute("SELECT 1");
        if (then == "begin") {
            (void) co_await tr.execute("BEGIN");
            (void) co_await tr.execute(insert(4));
        }
        if (then == "commit")
            (void) co_await tr.execute("COMMIT");
    });
    *told  = said(r);
}
/// One statement of another coroutine, its answer in `*told`.
qb::io::async::task<void>
a_statement_of_its_own(qb::pg::tcp::database &db, std::string sql, std::shared_ptr<std::string> told) {
    *told = said(co_await db.execute(sql));
}
/// A unit of one INSERT (7).
qb::io::async::task<void>
a_unit_inserting_seven(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(
        db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(7)); });
    *told = said(r);
}
/// begin() and a SELECT on `db`'s session, then that session ended by disconnect(): a plain block lost with it.
inline void
lose_a_plain_block(qb::pg::tcp::database &db) {
    ASSERT_TRUE(qb::io::async::run_sync(db.begin()).ok());
    ASSERT_TRUE(qb::io::async::run_sync(db.execute("SELECT 1")).ok());
    db.disconnect();
}
} // namespace startup_error_test

// A block whose end left the client and whose answer the session's end took -- a COMMIT the server read and never
// answered, an END, a PREPARE TRANSACTION, a COMMIT later in its string; the session ended by disconnect() or by the
// server's close --: its outcome is unknown. The statement is told so -- the value SQLSTATE 08007, the text naming the
// cause and what may exist --, never that nothing was committed; and the next session's COMMIT, before any BEGIN there,
// is refused the same way, never sent, once; so is its ROLLBACK, which would be told ok for a block it ends nothing of
// (Huly QB-1283).
TEST(PgsqlStartupError, ABlocksEndInFlightWhenItsSessionEndsIsToldItsOutcomeIsUnknown) {
    struct Row {
        char const *name;
        std::string end;             ///< the block's end, as sent
        std::string read;            ///< as the server reads it
        bool        close;           ///< the server closes the link on it; else the case's disconnect()
        char const *exists;          ///< what the text says may exist
        char const *then = "COMMIT"; ///< the next session's first statement, sent twice
    };
    for (auto const &row :
         {Row{"COMMIT, disconnect()", "COMMIT", "COMMIT", false, "may have been committed"},
          Row{"COMMIT, the link lost", "COMMIT", "COMMIT", true, "may have been committed"},
          Row{"END", "END", "END", false, "may have been committed"},
          Row{"PREPARE TRANSACTION", "PREPARE TRANSACTION 'g'", "PREPARE TRANSACTION 'G'", false,
              "prepared transaction may exist on the server"},
          Row{"a COMMIT later in its string", "INSERT INTO t VALUES (5); COMMIT", "INSERT INTO T VALUES (5); COMMIT", false,
              "may have been committed"},
          Row{"a COMMIT after an E'' literal continued past a newline", "SELECT E'x'\n'\\' ' ; COMMIT", "SELECT E'X'\n'\\' ' ; COMMIT", false,
              "may have been committed"},
          Row{"COMMIT, then a ROLLBACK", "COMMIT", "COMMIT", false, "may have been committed", "ROLLBACK"},
          Row{"PREPARE TRANSACTION, then a ROLLBACK", "PREPARE TRANSACTION 'g'", "PREPARE TRANSACTION 'G'", false,
              "prepared transaction may exist on the server", "ROLLBACK"}}) {
        SCOPED_TRACE(row.name);
        startup_error_test::TxResponder first([row](std::string const &text, int) {
            startup_error_test::Wish w;
            w.hold  = !row.close && text == row.read;
            w.close = row.close && text == row.read;
            return w;
        }),
            second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(
            startup_error_test::a_block_whose_end_is_in_flight(db, row.end, second.dsn(), {row.then, row.then}, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&first, &row] { return first.saw(row.read); }, 5s)) << first.read();
        if (!row.close) {
            qb::pg::test::pump_for(10ms);
            ASSERT_EQ(*told, "<not told>") << "the premise: the block's end in flight";
            db.disconnect();
        }
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        // ok | ok | <the end> | connected | <the next COMMIT> | <the one after>
        std::vector<std::string> parts;
        for (std::size_t from = 0; from <= told->size();) {
            const auto to = std::min(told->find(" | ", from), told->size());
            parts.push_back(told->substr(from, to - from));
            from = to + 3;
        }
        ASSERT_EQ(parts.size(), 6u) << *told;
        EXPECT_EQ(parts[0] + " | " + parts[1] + " | " + parts[3], "ok | ok | connected") << *told;
        for (const std::size_t at : {std::size_t{2}, std::size_t{4}}) {
            EXPECT_EQ(parts[at].rfind("IN DOUBT: ", 0), 0u) << parts[at];
            EXPECT_NE(parts[at].find(row.exists), std::string::npos) << parts[at];
            EXPECT_EQ(parts[at].find("nothing done in that block, the last one of the session, was committed"), std::string::npos) << parts[at];
        }
        EXPECT_EQ(parts[4].find("IN DOUBT: query rejected"), 0u)
            << "the next session's " << row.then << " is refused, never sent: " << parts[4];
        EXPECT_EQ(parts[5], "ok") << "once: the one after it goes out";
        EXPECT_EQ(second.read(), row.then) << second.read();
        first.release();
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

// A unit's and a stream's block end in flight when the session ends: the body's own COMMIT, the unit's COMMIT, the
// last stream out's COMMIT -- each read by the server and never answered: the unit, the stream, is told the outcome is
// unknown (SQLSTATE 08007), never the refusal of a statement that never left (Huly QB-1283).
TEST(PgsqlStartupError, AUnitsAndAStreamsEndInFlightWhenTheSessionEndsIsToldItsOutcomeIsUnknown) {
    for (std::string who : {"the body's COMMIT", "the unit's COMMIT", "the last stream out's COMMIT"}) {
        SCOPED_TRACE(who);
        startup_error_test::TxResponder backend([](std::string const &text, int) {
            startup_error_test::Wish w;
            w.hold = text == "COMMIT";
            return w;
        });
        ASSERT_TRUE(backend.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        auto told = std::make_shared<std::string>("<not told>");
        if (who == "the last stream out's COMMIT")
            qb::io::async::coro_scheduler().spawn(startup_error_test::a_stream_of_one_batch(db, told));
        else
            qb::io::async::coro_scheduler().spawn(startup_error_test::a_unit_ending_its_block(db, who == "the body's COMMIT", told));
        ASSERT_TRUE(qb::pg::test::pump_until([&backend] { return backend.saw("COMMIT"); }, 5s)) << backend.read();
        qb::pg::test::pump_for(10ms);
        ASSERT_EQ(*told, "<not told>") << "the premise: the COMMIT in flight";
        db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s));
        EXPECT_EQ(told->rfind("IN DOUBT: ", 0), 0u) << *told;
        EXPECT_NE(told->find("may have been committed"), std::string::npos) << *told;
        backend.release();
    }
}

// The COMMIT the callback API sends at the end of a block, in flight or answered ROLLBACK when the session ends: in doubt when
// that block was open; not when the block's own body had committed it -- the COMMIT finds an idle session, and ends nothing --,
// nor when the server answered it ROLLBACK: the next session's COMMIT is refused with the doubt, or sent (Huly QB-1283).
TEST(PgsqlStartupError, TheCallbackApisOwnCommitInFlightIsInDoubtOnlyWhereItHadABlockToEnd) {
    using namespace startup_error_test;
    struct Row {
        char const *name;
        bool        body_commits;
        bool        rolled_back; ///< the server answers that COMMIT ROLLBACK, then closes the link
        std::string told;        ///< to the block's error callback
        bool        next_sent;   ///< the next session's COMMIT goes out
    };
    for (auto const &row :
         {Row{"the block open", false, false, "08007", false}, Row{"committed by its body", true, false, "", true},
          Row{"answered ROLLBACK, the link lost behind it", false, true, "25P02", true}}) {
        SCOPED_TRACE(row.name);
        Script script{
            say(authentication_ok()),
            say(ready_for_query()),
            read_query(),
            say(together({command_complete("BEGIN"), backend_msg('Z', {'T'})})),
            read_query(),
            say(together(
                {command_complete(row.body_commits ? "COMMIT" : "INSERT 0 1"),
                 backend_msg('Z', {static_cast<std::uint8_t>(row.body_commits ? 'I' : 'T')})})),
            read_query()
        };
        if (row.rolled_back)
            script.push_back(say(command_complete("ROLLBACK")));
        else
            script.push_back(read_until_closed());
        Backend     first({script});
        TxResponder second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        std::string told = "<not told>";
        db.begin(
            [&row](qb::pg::detail::Transaction &tr) {
                tr.execute(row.body_commits ? std::string{"COMMIT"} : insert(4), qb::pg::discard_query, qb::pg::discard_error);
            },
            [&told](qb::pg::error::db_error const &e) { told = e.code; });
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.queries() == 3; }, 5s));
        if (!row.rolled_back) {
            ASSERT_EQ(told, "<not told>") << "the premise: the COMMIT in flight";
            db.disconnect();
        }
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return told != "<not told>" && first.ended() && !db.is_connected(); }, 10s));
        EXPECT_EQ(told, row.told);
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
        const auto next = said(qb::io::async::run_sync(db.execute("COMMIT")));
        if (row.next_sent)
            EXPECT_EQ(next, "ok");
        else
            EXPECT_EQ(next.rfind("IN DOUBT: query rejected", 0), 0u) << next;
        EXPECT_EQ(second.read(), row.next_sent ? "COMMIT" : "");
        db.disconnect();
        qb::pg::test::pump_for(1ms);
    }
}

namespace startup_error_test {
/// How a block ends in flight, for a session the server has ended already: by a statement of the program, by commit(),
/// or by the unit that owns the block.
enum class EndBy { statement, commit, unit };
/// A block with one INSERT, its session open; then, once `*go`, its end -- `sql`, commit(), or the return of its unit.
qb::io::async::task<void>
a_block_ended_once(qb::pg::tcp::database &db, EndBy by, std::string sql, std::shared_ptr<bool> go, std::shared_ptr<std::string> open,
                   std::shared_ptr<std::string> told) {
    auto wait = [go]() -> qb::io::async::task<void> {
        while (!*go)
            co_await qb::io::async::sleep(std::chrono::milliseconds(1));
    };
    if (by == EndBy::unit) {
        auto r = co_await qb::pg::with_transaction(db, [open, &wait](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
            *open = said(co_await tr.execute(insert(4)));
            co_await wait();
        });
        *told  = said(r);
        co_return;
    }
    // No co_await in an arm of `? :`: where its value is assigned, g++ 14.2 runs both arms.
    std::string answer = said(co_await db.begin());
    if (answer == "ok")
        answer = said(co_await db.execute(insert(4)));
    *open = answer;
    co_await wait();
    if (by == EndBy::commit)
        *told = said(co_await db.commit());
    else
        *told = said(co_await db.execute(sql));
}
/// A hook that accepts the session and leaves a COMMIT queued on it, awaited by a coroutine of its own.
qb::io::async::task<void>
a_commit_of_the_hook(qb::pg::handshake_session hs, std::shared_ptr<std::string> told) {
    *told = said(co_await hs.execute("INSERT INTO t VALUES (5); COMMIT")); // a COMMIT with something to end
}
qb::io::async::task<bool>
a_hook_leaving_a_commit(qb::pg::handshake_session &hs, std::shared_ptr<std::string> told) {
    qb::io::async::coro_scheduler().spawn(a_commit_of_the_hook(hs, told));
    co_return true;
}
} // namespace startup_error_test

// The server ends a session no query is in flight on -- an idle timeout, an administrator, a shutdown: its FATAL, then the
// link's close --, and the program's next statement leaves between the two: the FATAL read, the close not read yet. That
// statement is in flight when the link goes, and it is told once, by its own error, whatever it is and whoever sent it. A
// block's end -- COMMIT, commit(), a unit's COMMIT, a COMMIT later in its string, a PREPARE TRANSACTION -- reads as in
// doubt, the client not knowing whether the server read it; any other statement reads the loss. error() stays the
// server's FATAL, and the next session's COMMIT reads what became of the block, once (Huly QB-1283).
TEST(PgsqlStartupError, AStatementSentAfterTheServersFatalIsToldAtTheLinksLoss) {
    struct Server {
        char const *name, *code, *text;
    };
    struct Row {
        char const *name;
        EndBy       by;
        std::string sql;  ///< the statement, where the program writes it
        std::string told; ///< what it is told
        std::string next; ///< what the next session's COMMIT is told; empty: ok
    };
    const std::string in_doubt = "may have been committed", prepared = "prepared transaction may exist on the server";
    for (auto const &server :
         {Server{"idle in a transaction", "25P03", "terminating connection due to idle-in-transaction timeout"},
          Server{"an administrator, or a shutdown", "57P01", "terminating connection due to administrator command"},
          Server{"an idle session", "57P05", "terminating connection due to idle-session timeout"}}) {
        for (auto const &row :
             {Row{"COMMIT", EndBy::statement, "COMMIT", in_doubt, in_doubt}, Row{"commit()", EndBy::commit, "", in_doubt, in_doubt},
              Row{"INSERT; COMMIT", EndBy::statement, "INSERT INTO t VALUES (5); COMMIT", in_doubt, in_doubt},
              Row{"PREPARE TRANSACTION", EndBy::statement, "PREPARE TRANSACTION 'g'", prepared, prepared},
              Row{"a unit", EndBy::unit, "", in_doubt, ""},
              Row{"SELECT", EndBy::statement, "SELECT 1", "database disconnected",
                  "nothing done in that block, the last one of the session, was committed"}}) {
            SCOPED_TRACE(std::string{server.name} + ", " + row.name);
            Backend first(
                {{say(authentication_ok()), say(ready_for_query()), read_query(),
                  say(together({command_complete("BEGIN"), backend_msg('Z', {'T'})})), read_query(),
                  say(together({command_complete("INSERT 0 1"), backend_msg('Z', {'T'})})), say(fatal(server.code, server.text)),
                  read_query()}});
            TxResponder second;
            ASSERT_TRUE(first.listening() && second.listening());
            auto                  go   = std::make_shared<bool>(false);
            auto                  open = std::make_shared<std::string>("<not told>"), told = std::make_shared<std::string>("<not told>");
            int                   lost = 0, completed = 0;
            qb::pg::tcp::database db;
            std::string           at_loss;
            db.on_disconnected([&](qb::io::down_reason) {
                ++lost;
                at_loss = db.error().code;
            });
            ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
            qb::io::async::coro_scheduler().spawn(a_block_ended_once(db, row.by, row.sql, go, open, told));
            ASSERT_TRUE(
                qb::pg::test::pump_until([&] { return *open != "<not told>" && std::string_view{db.error().code} == server.code; }, 10s))
                << "the premise: the block open, the FATAL read with no query in flight: " << *open << ", " << db.error().what();
            ASSERT_EQ(*open, "ok");
            ASSERT_TRUE(db.in_transaction()) << "the premise: the client has not read the link's end";
            bool timed = false;
            db.on_query_complete([&completed, &timed](qb::pg::query_info const &info) {
                ++completed;
                timed = info.duration > qb::duration::zero();
            });
            *go = true;
            ASSERT_TRUE(qb::pg::test::pump_until([&] { return *told != "<not told>" && lost != 0; }, 10s)) << *told;
            EXPECT_NE(told->find(row.told), std::string::npos) << *told;
            EXPECT_EQ(told->rfind("IN DOUBT: ", 0) == 0, row.by != EndBy::statement || row.sql != "SELECT 1") << *told;
            EXPECT_EQ(completed, 1) << "one query completed after the FATAL, once";
            EXPECT_TRUE(timed) << "it completes as the query in flight it was, its duration measured, not as one never sent";
            EXPECT_EQ(at_loss, server.code) << "error() at the loss is the server's FATAL";
            EXPECT_TRUE(qb::pg::test::pump_until([&first] { return first.ended(); }, 10s));
            first.join();
            EXPECT_TRUE(first.scripted()) << "the server read the statement, then closed the link";

            db.on_query_complete(nullptr);
            ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
            const std::string next = said(qb::io::async::run_sync(db.execute("COMMIT")));
            if (row.next.empty()) {
                EXPECT_EQ(next, "ok") << "the unit was told: nothing is left for the next session";
            } else {
                EXPECT_NE(next.find(row.next), std::string::npos) << next;
                EXPECT_EQ(said(qb::io::async::run_sync(db.execute("COMMIT"))), "ok") << "once";
            }
            EXPECT_EQ(second.read(), "COMMIT");
            db.disconnect();
            qb::pg::test::pump_for(1ms);
        }
    }
}

// The same end of a session, by the client: the server refuses the LISTEN a reconnection replays, and the attempt drops
// its link with a COMMIT the handshake hook left queued in flight on it. That COMMIT is told once, in doubt, and the run
// goes on to its next attempt with the replay's error (Huly QB-1283).
TEST(PgsqlStartupError, AStatementOfTheHookInFlightWhenTheReplayFailsIsToldOnce) {
    Backend backend(
        {{say(authentication_ok()), say(ready_for_query()), read_query(), say(command_complete("LISTEN")), say(ready_for_query())},
         {say(authentication_ok()), say(ready_for_query()), read_query(), until_released(),
          say(together({error_response("ERROR", "25006", "cannot execute LISTEN during recovery"), ready_for_query()})), read_query(),
          read_until_closed()}});
    ASSERT_TRUE(backend.listening());
    std::vector<std::string>         between;
    std::vector<qb::io::down_reason> downs;
    auto                             told = std::make_shared<std::string>("<not told>");
    qb::pg::tcp::database            db;
    db.enable_auto_reconnect(two_attempts(db, between, 1));
    db.on_down([&downs](qb::io::down_reason r) { downs.push_back(r); });
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
    bool hooked = false;
    db.set_handshake([told, &hooked](qb::pg::handshake_session &hs) {
        hooked = true;
        return a_hook_leaving_a_commit(hs, told);
    });
    ASSERT_TRUE(db.listen(std::string("startup_error_channel"), qb::pg::discard_query, qb::pg::discard_error).await())
        << "the first session's LISTEN failed: " << db.error().what();
    ASSERT_TRUE(qb::pg::test::pump_until([&hooked] { return hooked; }, 15s)) << "the hook of the second session never ran";
    qb::pg::test::pump_for(5ms); // the coroutine the hook spawned queues its COMMIT behind the LISTEN, unanswered until then
    backend.release();
    EXPECT_TRUE(qb::pg::test::pump_until([&] { return !downs.empty() && *told != "<not told>"; }, 15s)) << *told;
    const auto o = outcome_of(backend, db, false);
    ASSERT_TRUE(o.scripted) << "the backend's script did not run whole: the COMMIT was not sent behind the replay";
    EXPECT_NE(told->find("may have been committed"), std::string::npos) << *told;
    EXPECT_EQ(o.what, "reconnection attempts exhausted -- the last attempt: cannot execute LISTEN during recovery (SQLSTATE 25006)");
}

// A string that carries a COMMIT or a PREPARE TRANSACTION, answered before the session's end came: by the FATAL that ends
// the session -- its tags sent before it or not --, by an ERROR of a later statement under whose callback the program
// disconnects, by its success, under whose callback it does. What that string may have done to the block is not lost with
// its answer: the next session's COMMIT is told the outcome is unknown, never that nothing was committed; and where the
// server's word settles it -- the string rolled back or left the block, or a ReadyForQuery said the session is idle --, the
// COMMIT is told that, or sent. The string itself is told the server's answer, which says nothing of an end it carried: the
// refusal says it, whatever block that string left open behind it, and where it left none. A block that had failed has its
// COMMIT answered ROLLBACK, and the server goes on with the string: what the rest of it leaves is read the same way. A string
// still in flight is read whole from the state it was sent in: the same words wherever its answer was cut (Huly QB-1283).
TEST(PgsqlStartupError, AStringTheServerAnsweredBeforeTheSessionsEndLeavesItsBlocksOutcomeUnknown) {
    enum class Then { server_closes, disconnect_in_callback, disconnect_after };
    enum class Sent { in_a_block, in_a_failed_block, idle }; ///< what the string was sent in
    struct Row {
        char const               *name;
        std::string               sql;
        std::vector<std::uint8_t> answer; ///< in one send
        Then                      then;
        std::string               told; ///< the string's own answer: "ok", or an SQLSTATE
        std::string               next; ///< what the next session's COMMIT is told; empty: sent, ok
        Sent                      sent = Sent::in_a_block;
    };
    const std::string cut = "INSERT INTO t VALUES (5); COMMIT; SELECT 1", in_doubt = "may have been committed";
    const std::string lost     = "nothing done in that block, the last one of the session, was committed";
    const auto        inserted = command_complete("INSERT 0 1"), committed = command_complete("COMMIT"), end = fatal("57P01", kAdminText);
    const std::string prepared = "prepared transaction may exist on the server";
    const auto        rolled = command_complete("ROLLBACK"), begun = command_complete("BEGIN"), gid = command_complete("PREPARE TRANSACTION");
    const auto        zero  = error_response("ERROR", "22012", "division by zero");
    auto              ready = [](char status) {
        return backend_msg('Z', {static_cast<std::uint8_t>(status)});
    };
    for (auto const &row :
         {Row{"a FATAL after the COMMIT's tag", cut, together({inserted, committed, end}), Then::server_closes, "57P01", in_doubt},
          Row{"a FATAL, no tag before it", cut, end, Then::server_closes, "57P01", in_doubt},
          Row{"a FATAL answers COMMIT", "COMMIT", end, Then::server_closes, "57P01", in_doubt},
          Row{"a FATAL after a PREPARE TRANSACTION", "INSERT INTO t VALUES (5); PREPARE TRANSACTION 'g'; SELECT 1",
              together({inserted, command_complete("PREPARE TRANSACTION"), end}), Then::server_closes, "57P01",
              "prepared transaction may exist on the server"},
          Row{"a FATAL after the COMMIT's tag, disconnect() in its callback", cut, together({inserted, committed, end}),
              Then::disconnect_in_callback, "57P01", in_doubt},
          Row{"a FATAL answers a string that ends nothing", "INSERT INTO t VALUES (5); SELECT 1", end, Then::server_closes, "57P01", lost},
          Row{"a FATAL answers a ROLLBACK", "ROLLBACK", end, Then::server_closes, "57P01", lost},
          Row{"a FATAL after a COMMIT and a BEGIN", "INSERT INTO t VALUES (5); COMMIT; BEGIN; SELECT 1",
              together({inserted, committed, begun, end}), Then::server_closes, "57P01", in_doubt},
          Row{"a FATAL, no tag before it, a BEGIN behind the COMMIT", "COMMIT; BEGIN; SELECT 1", end, Then::server_closes, "57P01", in_doubt},
          Row{"a FATAL after a COMMIT AND CHAIN", "COMMIT AND CHAIN; SELECT 1", together({committed, end}), Then::server_closes, "57P01",
              in_doubt},
          Row{"a FATAL after a PREPARE TRANSACTION and a BEGIN", "PREPARE TRANSACTION 'g'; BEGIN; SELECT 1", together({gid, begun, end}),
              Then::server_closes, "57P01", prepared},
          Row{"a FATAL, no tag before it, a PREPARE TRANSACTION behind a COMMIT",
              "COMMIT; BEGIN; INSERT INTO t VALUES (5); PREPARE TRANSACTION 'g'; SELECT 1", end, Then::server_closes, "57P01", prepared},
          Row{"a FATAL after a ROLLBACK and a BEGIN", "ROLLBACK; BEGIN; SELECT 1", together({rolled, begun, end}), Then::server_closes, "57P01",
              lost},
          // Sent on an idle session: the FATAL is the string's whole answer, and says nothing of its COMMIT: the next one says it.
          Row{"idle, a FATAL, a block opened and committed in the string", "BEGIN; INSERT INTO t VALUES (5); SELECT 1; COMMIT", end,
              Then::server_closes, "57P01", in_doubt, Sent::idle},
          Row{"idle, a FATAL after the BEGIN's tag, the same string", "BEGIN; INSERT INTO t VALUES (5); SELECT 1; COMMIT",
              together({begun, inserted, end}), Then::server_closes, "57P01", in_doubt, Sent::idle},
          Row{"idle, a FATAL after the BEGIN's tag, a ROLLBACK behind it", "BEGIN; INSERT INTO t VALUES (5); SELECT 1; ROLLBACK",
              together({begun, inserted, end}), Then::server_closes, "57P01", "", Sent::idle},
          // The block had failed: its COMMIT is answered ROLLBACK, the string told so, and the server goes on with it.
          Row{"failed, the link lost after the COMMIT's ROLLBACK, a BEGIN and an INSERT, a COMMIT behind them",
              "COMMIT; BEGIN; INSERT INTO t VALUES (5); COMMIT", together({rolled, begun, inserted}), Then::server_closes, "25P02", in_doubt,
              Sent::in_a_failed_block},
          Row{"failed, the link lost after that ROLLBACK alone", "COMMIT; BEGIN; INSERT INTO t VALUES (5); COMMIT", rolled, Then::server_closes,
              "25P02", in_doubt, Sent::in_a_failed_block},
          Row{"failed, disconnect() in its callback", "COMMIT; BEGIN; INSERT INTO t VALUES (5); COMMIT",
              together({rolled, begun, inserted, committed, ready('I')}), Then::disconnect_in_callback, "25P02", in_doubt,
              Sent::in_a_failed_block},
          Row{"failed, a FATAL after the BEGIN's tag", "COMMIT; BEGIN; INSERT INTO t VALUES (5); COMMIT", together({rolled, begun, end}),
              Then::server_closes, "25P02", in_doubt, Sent::in_a_failed_block},
          Row{"failed, the link lost after that ROLLBACK, no COMMIT behind the BEGIN", "COMMIT; BEGIN; INSERT INTO t VALUES (5)", rolled,
              Then::server_closes, "25P02", lost, Sent::in_a_failed_block},
          Row{"failed, a COMMIT AND CHAIN answered ROLLBACK", "COMMIT AND CHAIN; INSERT INTO t VALUES (5)", rolled, Then::server_closes,
              "25P02", lost, Sent::in_a_failed_block},
          Row{"failed, a COMMIT behind that chain", "COMMIT AND CHAIN; INSERT INTO t VALUES (5); COMMIT", rolled, Then::server_closes, "25P02",
              in_doubt, Sent::in_a_failed_block},
          Row{"failed, a PREPARE TRANSACTION answered ROLLBACK, another behind it",
              "PREPARE TRANSACTION 'f'; BEGIN; INSERT INTO t VALUES (5); PREPARE TRANSACTION 'g'", together({rolled, begun}),
              Then::server_closes, "25P02", prepared, Sent::in_a_failed_block},
          // Read three ways, neither setting reported: nothing, a PREPARE TRANSACTION and a BEGIN, a PREPARE TRANSACTION alone.
          Row{"failed, a PREPARE TRANSACTION behind it, and a BEGIN one reading finds",
              "COMMIT; SELECT 'a\\' || '; PREPARE TRANSACTION $$g$$; SELECT E'\x83\x5C\\'; BEGIN; --'", rolled, Then::server_closes, "25P02",
              prepared, Sent::in_a_failed_block},
          Row{"failed, nothing that ends or opens a block behind it", "COMMIT; SELECT 1", rolled, Then::server_closes, "25P02", "",
              Sent::in_a_failed_block},
          Row{"failed, its ReadyForQuery read", "COMMIT; BEGIN; INSERT INTO t VALUES (5); COMMIT",
              together({rolled, begun, inserted, committed, ready('I')}), Then::disconnect_after, "25P02", "", Sent::in_a_failed_block},
          // The string still in flight, its answer cut: what is told depends on the string and on what it was sent in, not on the cut.
          Row{"idle, the link lost, a block opened and rolled back in the string",
              "BEGIN; INSERT INTO t VALUES (5); ROLLBACK; INSERT INTO t VALUES (6)",
              {},
              Then::server_closes,
              "00000",
              "",
              Sent::idle},
          Row{"idle, the link lost after the BEGIN's tag, the same string",
              "BEGIN; INSERT INTO t VALUES (5); ROLLBACK; INSERT INTO t VALUES (6)", together({begun, inserted}), Then::server_closes, "00000",
              "", Sent::idle},
          Row{"idle, the link lost, a block opened and committed in the string",
              "BEGIN; INSERT INTO t VALUES (5); COMMIT",
              {},
              Then::server_closes,
              "08007",
              "",
              Sent::idle},
          Row{"idle, the link lost after the BEGIN's tag, the same", "BEGIN; INSERT INTO t VALUES (5); COMMIT", together({begun, inserted}),
              Then::server_closes, "08007", "", Sent::idle},
          Row{"idle, the link lost after the COMMIT's tag, the same", "BEGIN; INSERT INTO t VALUES (5); COMMIT",
              together({begun, inserted, committed}), Then::server_closes, "08007", "", Sent::idle},
          Row{"the link lost after the COMMIT's tag", "COMMIT; SELECT 1", committed, Then::server_closes, "08007", in_doubt},
          Row{"the link lost after the tags of a COMMIT and a BEGIN, a COMMIT behind them", "COMMIT; BEGIN; INSERT INTO t VALUES (5); COMMIT",
              together({committed, begun}), Then::server_closes, "08007", in_doubt},
          Row{"the link lost after the tags of a COMMIT and a BEGIN", "COMMIT; BEGIN; INSERT INTO t VALUES (5)", together({committed, begun}),
              Then::server_closes, "08007", lost},
          Row{"the link lost after the tags of a ROLLBACK and an INSERT", "ROLLBACK; INSERT INTO t VALUES (5)", together({rolled, inserted}),
              Then::server_closes, "00000", lost},
          Row{"an ERROR after a PREPARE TRANSACTION's tag, disconnect() in its callback",
              "INSERT INTO t VALUES (5); PREPARE TRANSACTION 'g'; SELECT 1", together({inserted, gid, zero, ready('I')}),
              Then::disconnect_in_callback, "22012", prepared},
          Row{"a FATAL the peer went on after", cut, together({inserted, committed, end, ready('I')}), Then::disconnect_after, "57P01", ""},
          Row{"an ERROR after the COMMIT's tag, its ReadyForQuery read", cut, together({inserted, committed, zero, ready('I')}),
              Then::disconnect_after, "22012", ""},
          Row{"an ERROR after the COMMIT's tag, disconnect() in its callback", cut, together({inserted, committed, zero, ready('I')}),
              Then::disconnect_in_callback, "22012", in_doubt},
          Row{"an ERROR after a COMMIT and a BEGIN, disconnect() in its callback", "INSERT INTO t VALUES (5); COMMIT; BEGIN; SELECT 1",
              together({inserted, committed, command_complete("BEGIN"), zero, ready('E')}), Then::disconnect_in_callback, "22012", lost},
          Row{"an ERROR before any COMMIT, disconnect() in its callback", cut, together({zero, ready('E')}), Then::disconnect_in_callback,
              "22012", lost},
          Row{"its success, disconnect() in its callback", "INSERT INTO t VALUES (5); COMMIT", together({inserted, committed, ready('I')}),
              Then::disconnect_in_callback, "ok", ""},
          Row{"its success, a block chained, disconnect() in its callback", "INSERT INTO t VALUES (5); COMMIT AND CHAIN",
              together({inserted, committed, ready('T')}), Then::disconnect_in_callback, "ok", lost}}) {
        SCOPED_TRACE(row.name);
        Script script{say(authentication_ok()), say(ready_for_query())};
        if (row.sent != Sent::idle)
            script.insert(script.end(), {read_query(), say(together({begun, ready('T')})), read_query(),
                                         say(row.sent == Sent::in_a_block ? together({inserted, ready('T')}) : together({zero, ready('E')}))});
        script.insert(script.end(), {read_query(), say(row.answer), row.then == Then::server_closes ? say({}) : read_until_closed()});
        Backend     first({script});
        TxResponder second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        if (row.sent != Sent::idle) {
            ASSERT_TRUE(qb::io::async::run_sync(db.begin()).ok());
            ASSERT_EQ(qb::io::async::run_sync(db.execute(insert(4))).ok(), row.sent == Sent::in_a_block);
        }
        std::string told;
        auto        answered = [&](std::string what) {
            told = std::move(what);
            if (row.then == Then::disconnect_in_callback)
                db.disconnect();
        };
        db.execute(
            row.sql, [&](qb::pg::detail::Transaction &, qb::pg::results) { answered("ok"); },
            [&](qb::pg::error::db_error const &e) { answered(e.code); });
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return !told.empty(); }, 10s));
        EXPECT_EQ(told, row.told);
        if (row.then == Then::disconnect_after) {
            ASSERT_TRUE(qb::pg::test::pump_until([&db] { return !db.in_transaction(); }, 10s)) << "the premise: its ReadyForQuery was read";
            db.disconnect();
        }
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return first.ended() && !db.is_connected(); }, 10s));
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
        const std::string next = said(qb::io::async::run_sync(db.execute("COMMIT")));
        if (row.next.empty()) {
            EXPECT_EQ(next, "ok") << "no block is left, and the string was told what is known of its own: the COMMIT is sent";
        } else {
            EXPECT_NE(next.find(row.next), std::string::npos) << next;
            EXPECT_EQ(next.rfind("IN DOUBT: ", 0) == 0, row.next != lost) << next;
            EXPECT_EQ(said(qb::io::async::run_sync(db.execute("COMMIT"))), "ok") << "once";
        }
        EXPECT_EQ(second.read(), "COMMIT");
        db.disconnect();
        TxResponder third;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(third.dsn())));
        EXPECT_EQ(said(qb::io::async::run_sync(db.execute("COMMIT"))), "ok") << "the session between ended idle: it left nothing";
        db.disconnect();
        qb::pg::test::pump_for(1ms);
    }
}

namespace startup_error_test {
/// A unit whose body sends `sql` and reads no reply of it; `fails`: a statement before it, which the server refuses.
qb::io::async::task<void>
a_unit_reading_no_reply(qb::pg::tcp::database &db, std::string sql, std::shared_ptr<std::string> told, bool fails = false) {
    auto r = co_await qb::pg::with_transaction(db, [sql, fails](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        if (fails)
            (void) co_await tr.execute("SELECT 1/0");
        (void) co_await tr.execute(sql);
    });
    *told  = said(r);
}
/// A unit whose body sends `sql` and disconnects under its callback, whatever the answer.
qb::io::async::task<void>
a_unit_disconnecting_under_its_answer(qb::pg::tcp::database &db, std::string sql, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [sql, &db](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        auto answered = std::make_shared<bool>(false);
        auto end      = [answered, &db] {
            *answered = true;
            db.disconnect();
        };
        tr.execute(sql, [end](qb::pg::detail::Transaction &, qb::pg::results) { end(); }, [end](qb::pg::error::db_error const &) { end(); });
        while (!*answered)
            co_await qb::io::async::sleep(std::chrono::milliseconds(1));
    });
    *told  = said(r);
}
} // namespace startup_error_test

// The same string sent by a unit's body that reads no reply: the unit answers for its block, and a COMMIT of it the server
// may have run -- its FATAL answered the string, or the body disconnected under the string's answer, before its
// ReadyForQuery was read -- is in doubt, never "nothing of it was committed", whatever ended or opened a block behind it in
// the string. A block that string opened behind the unit's end is nobody's: where its end never left the next session's
// COMMIT is refused, wherever the answer was cut (Huly QB-1283).
TEST(PgsqlStartupError, AUnitWhoseBodysStringAFatalAnsweredIsToldWhatThatStringLeaves) {
    const auto inserted = command_complete("INSERT 0 1"), committed = command_complete("COMMIT"), end = fatal("57P01", kAdminText);
    struct Row {
        char const               *name;
        std::string               sql;
        std::vector<std::uint8_t> answer;
        std::string               told;
        bool                      in_doubt;
        bool                      disconnects = false; ///< the body disconnects under the answer
        std::string               next        = "";    ///< what the next session's COMMIT is told; empty: sent, ok
        bool                      failed      = false; ///< the unit's block had failed before the string
    };
    const std::string lost = qb::pg::detail::pg_block_lost_error().what(), in_doubt = "may have been committed";
    const auto        rolled = command_complete("ROLLBACK"), begun = command_complete("BEGIN"), gid = command_complete("PREPARE TRANSACTION");
    const auto        zero     = error_response("ERROR", "22012", "division by zero");
    const std::string prepared = "prepared transaction may exist on the server";
    for (auto const &row :
         {Row{"after the COMMIT's tag", "INSERT INTO t VALUES (5); COMMIT; SELECT 1", together({inserted, committed, end}),
              "may have been committed", true},
          Row{"COMMIT first, its tag read", "COMMIT; SELECT 1", together({committed, end}), "may have been committed", true},
          Row{"no tag before it", "INSERT INTO t VALUES (5); COMMIT; SELECT 1", end, "may have been committed", true},
          Row{"no end in the string", "INSERT INTO t VALUES (5); SELECT 1", end, "query rejected", false},
          Row{"an ERROR after the COMMIT's tag, disconnect()", "COMMIT; SELECT 1",
              together({committed, error_response("ERROR", "22012", "division by zero"), backend_msg('Z', {'I'})}), "may have been committed",
              true, true},
          Row{"its success, disconnect()", "INSERT INTO t VALUES (5); COMMIT", together({inserted, committed, backend_msg('Z', {'I'})}),
              "may have been committed", true, true},
          Row{"success, no end in the string, disconnect()", "INSERT INTO t VALUES (5); SELECT 1",
              together({inserted, command_complete("SELECT 1"), backend_msg('Z', {'T'})}), "query rejected", false, true},
          // A ROLLBACK behind the unit's end takes nothing back from it, nor a COMMIT from a PREPARE TRANSACTION.
          Row{"an ERROR after the tags of a COMMIT and a ROLLBACK, disconnect()", "INSERT INTO t VALUES (5); COMMIT; ROLLBACK; SELECT 1",
              together({inserted, committed, rolled, zero, backend_msg('Z', {'I'})}), in_doubt, true, true},
          Row{"an ERROR after the tags of a PREPARE TRANSACTION and a ROLLBACK, disconnect()", "PREPARE TRANSACTION 'g'; ROLLBACK; SELECT 1",
              together({gid, rolled, zero, backend_msg('Z', {'I'})}), prepared, true, true},
          Row{"an ERROR after the tags of a PREPARE TRANSACTION and a COMMIT, disconnect()", "PREPARE TRANSACTION 'g'; COMMIT; SELECT 1",
              together({gid, committed, zero, backend_msg('Z', {'I'})}), prepared, true, true},
          Row{"an ERROR after the tag of a ROLLBACK, disconnect()", "ROLLBACK; SELECT 1", together({rolled, zero, backend_msg('Z', {'I'})}),
              "query rejected", false, true},
          Row{"its success, a ROLLBACK behind its COMMIT, disconnect()", "INSERT INTO t VALUES (5); COMMIT; ROLLBACK",
              together({inserted, committed, rolled, backend_msg('Z', {'I'})}), in_doubt, true, true},
          // And a BEGIN behind that end, the statement after it refused: the unit's own block is not forgotten for the other.
          Row{"an ERROR after the tags of a COMMIT and a BEGIN, disconnect()", "COMMIT; BEGIN; SELECT 1/0",
              together({committed, begun, zero, backend_msg('Z', {'E'})}), in_doubt, true, true, in_doubt},
          Row{"an ERROR after the tags of a COMMIT, a BEGIN and a ROLLBACK, disconnect()", "COMMIT; BEGIN; ROLLBACK; SELECT 1/0",
              together({committed, begun, rolled, zero, backend_msg('Z', {'I'})}), in_doubt, true, true, in_doubt},
          Row{"an ERROR after the tags of a PREPARE TRANSACTION and a BEGIN, disconnect()", "PREPARE TRANSACTION 'g'; BEGIN; SELECT 1/0",
              together({gid, begun, zero, backend_msg('Z', {'E'})}), prepared, true, true, prepared},
          Row{"the same, a PREPARE TRANSACTION of the second block", "COMMIT; BEGIN; PREPARE TRANSACTION 'g'; SELECT 1/0",
              together({committed, begun, gid, zero, backend_msg('Z', {'I'})}), prepared, true, true, prepared},
          Row{"an ERROR after the tags of a ROLLBACK, a BEGIN and a COMMIT, disconnect()", "ROLLBACK; BEGIN; SELECT f(); COMMIT; SELECT 1/0",
              together({rolled, begun, command_complete("SELECT 1"), committed, zero, backend_msg('Z', {'I'})}), in_doubt, true, true,
              in_doubt},
          Row{"an ERROR after the tags of a ROLLBACK and a BEGIN, disconnect()", "ROLLBACK; BEGIN; SELECT 1/0",
              together({rolled, begun, zero, backend_msg('Z', {'E'})}), "query rejected", false, true, lost},
          Row{"its success, a BEGIN behind its COMMIT, disconnect()", "COMMIT; BEGIN; INSERT INTO t VALUES (5)",
              together({committed, begun, inserted, backend_msg('Z', {'T'})}), "query rejected", false, true, lost},
          // A BEGIN behind the unit's end opens a block of nobody's.
          Row{"a FATAL after a COMMIT and a BEGIN", "COMMIT; BEGIN; SELECT 1", together({committed, begun, end}), in_doubt, true, false,
              in_doubt},
          Row{"a FATAL after the COMMIT's tag, a BEGIN behind it", "COMMIT; BEGIN; SELECT 1", together({committed, end}), in_doubt, true, false,
              lost},
          Row{"the link lost, a BEGIN behind the COMMIT", "COMMIT; BEGIN; INSERT INTO t VALUES (5)", {}, in_doubt, true, false, lost},
          Row{"the link lost after the COMMIT's tag, a BEGIN behind it", "COMMIT; BEGIN; INSERT INTO t VALUES (5)", committed, in_doubt, true,
              false, lost},
          Row{"the link lost after the BEGIN's tag", "COMMIT; BEGIN; INSERT INTO t VALUES (5)", together({committed, begun}), in_doubt, true,
              false, lost},
          Row{"the link lost after the BEGIN's tag, a ROLLBACK behind it", "COMMIT; BEGIN; INSERT INTO t VALUES (5); ROLLBACK",
              together({committed, begun}), "ok", false},
          Row{"the link lost, a chain of the unit's own block", "COMMIT AND CHAIN; INSERT INTO t VALUES (5)", committed, in_doubt, true},
          // The unit's block had failed: its COMMIT is answered ROLLBACK, and the server goes on with the string.
          Row{"failed, the link lost after the COMMIT's ROLLBACK, a block committed behind it",
              "COMMIT; BEGIN; INSERT INTO t VALUES (5); COMMIT", rolled, in_doubt, true, false, "", true},
          Row{"failed, the link lost after the BEGIN's tag, a block committed behind it", "COMMIT; BEGIN; INSERT INTO t VALUES (5); COMMIT",
              together({rolled, begun}), "nothing of it", false, false, in_doubt, true},
          Row{"failed, the link lost after the COMMIT's ROLLBACK, a block opened behind it", "COMMIT; BEGIN; INSERT INTO t VALUES (5)", rolled,
              "query rejected", false, false, lost, true}}) {
        SCOPED_TRACE(row.name);
        Script script{
            say(authentication_ok()), say(ready_for_query()), read_query(), say(together({begun, backend_msg('Z', {'T'})})), read_query()
        };
        if (row.failed)
            script.insert(script.end(), {say(together({zero, backend_msg('Z', {'E'})})), read_query()});
        script.insert(script.end(), {say(row.answer), row.disconnects ? read_until_closed() : say({})});
        Backend     backend({script});
        TxResponder second;
        ASSERT_TRUE(backend.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(row.disconnects ? a_unit_disconnecting_under_its_answer(db, row.sql, told)
                                                              : a_unit_reading_no_reply(db, row.sql, told, row.failed));
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        EXPECT_NE(told->find(row.told), std::string::npos) << *told;
        EXPECT_EQ(told->rfind("IN DOUBT: ", 0) == 0, row.in_doubt) << *told;
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return backend.ended() && !db.is_connected(); }, 10s));
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
        const std::string next = said(qb::io::async::run_sync(db.execute("COMMIT")));
        if (row.next.empty())
            EXPECT_EQ(next, "ok") << "the unit was told: nothing is left for the next session";
        else
            EXPECT_NE(next.find(row.next), std::string::npos) << next;
        db.disconnect();
        qb::pg::test::pump_for(1ms);
    }
}

// A unit answers for the block plain SQL left open on its own session from what that session left, whatever follows
// before it resumes: its body ended its own block, opened another by plain SQL and inserted 3 there (every reply ok),
// then did other work while the session ended (disconnect()) and the connection was connected to another server. There,
// before the unit ends: nothing; the body's SELECT; the body's BEGIN and INSERT; the body's COMMIT (refused); another
// coroutine's unit; another plain block lost with the next session. Each time the block holding row 3 was never
// committed -- the first server read no COMMIT after it --: the unit is told the refusal, never ok (Huly QB-1283).
TEST(PgsqlStartupError, AUnitsLostPlainBlockIsToldWhateverFollowsBeforeTheUnitEnds) {
    const std::string refusal = qb::pg::detail::pg_not_connected_error().what();
    for (std::string then : {"nothing", "select", "begin", "commit", "another unit", "another loss"}) {
        SCOPED_TRACE(then);
        startup_error_test::TxResponder first, second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        auto go   = std::make_shared<bool>(false);
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(startup_error_test::a_unit_whose_plain_block_then(db, go, then, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.saw("VALUES (3)"); }, 5s)) << first.read();
        qb::pg::test::pump_for(10ms);
        db.disconnect(); // the link lost while the body does other work
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
        if (then == "another unit") {
            auto other = std::make_shared<std::string>("<not told>");
            qb::io::async::coro_scheduler().spawn(startup_error_test::a_unit_inserting_seven(db, other));
            ASSERT_TRUE(qb::pg::test::pump_until([&other] { return *other != "<not told>"; }, 5s));
            EXPECT_EQ(*other, "ok");
        }
        std::unique_ptr<startup_error_test::TxResponder> third; // a server read only by that row: an idle one waits to be met
        if (then == "another loss") {
            third = std::make_unique<startup_error_test::TxResponder>();
            ASSERT_TRUE(third->listening());
            startup_error_test::lose_a_plain_block(db);
            ASSERT_TRUE(qb::io::async::run_sync(db.connect(third->dsn())));
        }
        *go = true;
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s));
        EXPECT_EQ(first_words(first.read()), "BEGIN COMMIT BEGIN INSERT") << "the premise: row 3's block was never committed";
        EXPECT_EQ(*told, refusal) << "a unit whose plain block was lost told: " << *told;
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

// The refusal of a lost block's end reads every statement of a string as PostgreSQL's scanner does: a COMMIT later in
// the string, or behind a comment a carriage return ends, is refused; a word in a literal, a quoted identifier, a dollar
// quote or a comment is no statement; a string that opens its own block first, or rolls back first, is sent;
// `PREPARE transaction AS ...` prepares a statement named transaction; `COMMIT\xE9` is one identifier, whatever the
// program's locale (a byte above 0x7F continues an identifier, keywords fold ASCII only). Each row after a plain block
// lost with its session, on a connection to another server: refused, never sent, or sent (Huly QB-1283).
TEST(PgsqlStartupError, TheRefusalOfALostBlocksEndReadsEveryStatementAsTheServerDoes) {
    // Locale names and installed locales vary. Try the Turkish single-byte locale (POSIX, then Windows)
    // for the dotted i, but exercise every statement even on a host with only the guaranteed C locale.
    struct RestoreCtype {
        std::string previous;
        ~RestoreCtype() {
            if (!previous.empty()) {
                EXPECT_NE(std::setlocale(LC_CTYPE, previous.c_str()), nullptr);
            }
        }
    };
    struct Row {
        std::string text;
        bool        refused;
        char const *locale; ///< LC_CTYPE for the row; null: the program's
    };
    const std::string lost = qb::pg::detail::pg_block_lost_error().what();
    for (auto const &row :
         {Row{"INSERT INTO t VALUES (5); COMMIT", true, nullptr}, Row{"SELECT 1; -- c\rCOMMIT", true, nullptr},
          Row{"select 1;; end work", true, nullptr}, Row{"COMMIT AND CHAIN", true, nullptr},
          Row{"PREPARE transaction AS SELECT 1", false, nullptr}, Row{"PREPARE transaction (int) AS SELECT $1", false, nullptr},
          Row{"COMMIT\xE9", false, nullptr}, Row{"COMMIT\x80", false, "C"}, Row{"COMMIT\xE9", false, "tr_TR.ISO8859-9"},
          Row{"commit", true, "tr_TR.ISO8859-9"}, Row{"SELECT 'x;COMMIT'", false, nullptr}, Row{"SELECT E'\\';COMMIT'", false, nullptr},
          Row{"SELECT $q$;COMMIT$q$", false, nullptr}, Row{"SELECT \"a;COMMIT\"", false, nullptr},
          Row{"SELECT 1 /* ; COMMIT /* nested */ ; */", false, nullptr}, Row{"BEGIN; INSERT INTO t VALUES (6); COMMIT", false, nullptr},
          Row{"SELECT 1; ROLLBACK; COMMIT", false, nullptr},
          // A '' literal continued past a newline goes on in its own mode (E: a backslash escapes the quote), a `--` comment
          // before that newline or after it included; with no newline there is no continuation.
          Row{"SELECT E'x'\n'\\' ' ; COMMIT", true, nullptr}, Row{"SELECT E'x' -- c\n -- d\n'\\' ' ; COMMIT", true, nullptr},
          Row{"SELECT E'x'\n'\\' ; COMMIT '", false, nullptr}, Row{"SELECT 'x'\n'\\' ; COMMIT", true, nullptr},
          // A CREATE [OR REPLACE] FUNCTION / PROCEDURE whose body is BEGIN ATOMIC ... END -- a CASE ... END inside it -- is one
          // statement, as the server's grammar splits it; a `;` inside parentheses ends nothing.
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1; END", false, nullptr},
          Row{"create or replace procedure p() begin atomic insert into t values (1); end", false, nullptr},
          Row{"CREATE FUNCTION f(x int) RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT CASE WHEN x > 0 THEN 1 ELSE 0 END; END", false, nullptr},
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1; END; COMMIT", true, nullptr},
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql AS 'SELECT 1'; END", true, nullptr},
          Row{"CREATE TABLE b (id int); SELECT CASE WHEN true THEN 1 END; END", true, nullptr}, Row{"SELECT (1; COMMIT)", false, nullptr},
          // A body opens at the two tokens BEGIN ATOMIC only: a routine named begin opens none.
          Row{"CREATE FUNCTION begin() RETURNS int LANGUAGE sql AS 'SELECT 1'; COMMIT", true, nullptr},
          Row{"create or replace procedure Begin() language sql begin /* atomic? */ atomic select 1; end; commit", true, nullptr},
          // A statement of a body that is no routine's definition opens none: `begin atomic` there is a column named begin
          // labelled atomic.
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT begin atomic FROM (SELECT 1 AS begin) s; END; COMMIT", true,
              nullptr},
          Row{"CREATE PROCEDURE p() LANGUAGE sql BEGIN ATOMIC SELECT 1; SELECT begin atomic FROM (SELECT 1 AS begin) s; END; COMMIT", true,
              nullptr},
          // The body closes at the END that stands where one of its statements would begin, and nowhere else: a column
          // labelled `case` or `end` in it -- bare, after AS, qualified, in RETURNING, beside a real CASE ... END -- is a name.
          // A COMMIT after such a body is refused; a string that is only such a definition ends nothing and is sent.
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1 AS case; END; COMMIT", true, nullptr},
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1 case; END; END", true, nullptr},
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1 AS end; END", false, nullptr},
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1 end; END", false, nullptr},
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT s.case FROM (SELECT 1 AS \"case\") s; END; COMMIT", true,
              nullptr},
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT s.end FROM (SELECT 1 AS \"end\") s; END", false, nullptr},
          Row{"CREATE PROCEDURE p() LANGUAGE sql BEGIN ATOMIC INSERT INTO t VALUES (1) RETURNING id case; END; COMMIT", true, nullptr},
          Row{"CREATE PROCEDURE p() LANGUAGE sql BEGIN ATOMIC INSERT INTO t VALUES (1) RETURNING id end; END", false, nullptr},
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT CASE WHEN true THEN 1 END end; END", false, nullptr},
          Row{"CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT CASE WHEN true THEN 1 END case; END; COMMIT", true, nullptr},
          Row{"create procedure p() language sql begin atomic select 1 end; select 2 case;\n/* c */ end -- c\n; commit", true, nullptr},
          Row{"CREATE PROCEDURE p() LANGUAGE sql BEGIN ATOMIC END; COMMIT", true, nullptr},
          Row{"CREATE PROCEDURE p() LANGUAGE sql BEGIN ATOMIC ; ; END", false, nullptr},
          // The two tokens BEGIN ATOMIC inside parentheses open no body: a parameter named begin of a type named atomic.
          Row{"CREATE FUNCTION g(begin atomic) RETURNS int LANGUAGE sql RETURN begin; COMMIT", true, nullptr},
          // The grammar takes a routine's definition as a statement of a body, a body in it (the server refuses the outer
          // definition once it has parsed the whole string): what follows the inner END is the outer body's.
          Row{"CREATE PROCEDURE p() BEGIN ATOMIC CREATE FUNCTION g() RETURNS int BEGIN ATOMIC SELECT 1; END; COMMIT; END", false, nullptr},
          Row{"CREATE PROCEDURE p() BEGIN ATOMIC CREATE FUNCTION g() RETURNS int BEGIN ATOMIC SELECT 1; END; END; COMMIT", true, nullptr},
          // Each statement of a body is read from its own first word: behind a definition, `begin atomic` is a column again.
          Row{"CREATE PROCEDURE p() BEGIN ATOMIC CREATE FUNCTION g() RETURNS int RETURN 1; SELECT begin atomic FROM (SELECT 1 AS begin) s; "
              "END; COMMIT",
              true, nullptr}}) {
        SCOPED_TRACE(row.text);
        startup_error_test::TxResponder first, second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        startup_error_test::lose_a_plain_block(db);
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
        std::string active;
        auto        r = [&] {
            RestoreCtype restore;
            if (row.locale) {
                restore.previous = std::setlocale(LC_CTYPE, nullptr);
                if (!std::setlocale(LC_CTYPE, row.locale) && !std::setlocale(LC_CTYPE, "tr-TR")) {
                    EXPECT_NE(std::setlocale(LC_CTYPE, "C"), nullptr);
                }
                active = std::setlocale(LC_CTYPE, nullptr);
            }
            return qb::io::async::run_sync(db.execute(row.text));
        }();
        SCOPED_TRACE(active);
        if (row.refused) {
            EXPECT_EQ(startup_error_test::said(r), lost);
            EXPECT_EQ(second.read(), "") << "refused, never sent";
        } else {
            EXPECT_NE(startup_error_test::said(r), lost);
            EXPECT_NE(second.read(), "") << "sent";
        }
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

// The record of a plain block lost with its session -- what refuses its end later -- holds until that block's end is
// told, whatever session or server comes after: a session with only autocommit work, ended in turn, then a third on
// another server, whose first COMMIT is refused; a BEGIN answered there instead ends it (Huly QB-1283).
TEST(PgsqlStartupError, TheRecordOfALostBlockHoldsUntilItsEndIsTold) {
    for (const bool begin_first : {false, true}) {
        SCOPED_TRACE(begin_first ? "a BEGIN answered first" : "the COMMIT first");
        startup_error_test::TxResponder first, second, third;
        ASSERT_TRUE(first.listening() && second.listening() && third.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        startup_error_test::lose_a_plain_block(db);
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
        ASSERT_TRUE(qb::io::async::run_sync(db.execute("SELECT 1")).ok());
        db.disconnect();
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(third.dsn())));
        if (begin_first) {
            ASSERT_TRUE(qb::io::async::run_sync(db.begin()).ok());
        }
        auto c = qb::io::async::run_sync(db.commit());
        EXPECT_EQ(startup_error_test::said(c), begin_first ? std::string{"ok"} : std::string{qb::pg::detail::pg_block_lost_error().what()});
        EXPECT_EQ(third.read().empty() ? std::string{} : first_words(third.read()), begin_first ? "BEGIN COMMIT" : "") << third.read();
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

// The callback API's COMMIT refused for a block lost with its session, from main on an idle connection (the refusal
// runs inside execute()): the connection's await() reports the refusal whatever its error callback does -- returns, or
// throws (Huly QB-1283).
TEST(PgsqlStartupError, TheCallbackApisRefusedCommitIsWhatAwaitReportsWhateverItsCallbackDoes) {
    const std::string lost = qb::pg::detail::pg_block_lost_error().what();
    for (const bool throws : {false, true}) {
        SCOPED_TRACE(throws ? "the error callback throws" : "the error callback returns");
        startup_error_test::TxResponder first, second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        startup_error_test::lose_a_plain_block(db);
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
        int         told = 0;
        std::string handed;
        auto        st = db.execute("COMMIT", qb::pg::discard_query, [&](qb::pg::error::db_error const &e) {
                        ++told;
                        handed = e.what();
                        if (throws)
                            throw std::runtime_error("the error callback threw");
                           }).await();
        EXPECT_EQ(told, 1);
        EXPECT_EQ(handed, lost);
        EXPECT_FALSE(static_cast<bool>(st));
        EXPECT_EQ(std::string{st.error().what()}, lost);
        EXPECT_EQ(second.read(), "");
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

// The last stream out of the streams' block finds that block ended by a statement not of the streams -- another
// coroutine's ROLLBACK, queued between the stream's FETCH and its CLOSE --: nothing of the block was committed by the
// streams, and its COMMIT is not sent; the stream is told so (SQLSTATE 34000, the client's words), never ok. A COMMIT
// of another coroutine that ended it instead: committed, ok (Huly QB-1283).
TEST(PgsqlStartupError, AStreamsBlockEndedByAStatementNotOfTheStreamsIsToldItsEnd) {
    for (std::string end : {"ROLLBACK", "COMMIT"}) {
        SCOPED_TRACE(end);
        startup_error_test::TxSession s([](std::string const &text, int) {
            startup_error_test::Wish w;
            w.hold = text.rfind("FETCH", 0) == 0;
            return w;
        });
        auto                          told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(startup_error_test::a_stream_of_one_batch(s.db, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.saw("FETCH"); }, 5s)) << s.backend.read();
        auto other = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(startup_error_test::a_statement_of_its_own(s.db, end, other));
        qb::pg::test::pump_for(10ms);
        s.backend.release();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s));
        EXPECT_EQ(*other, "ok");
        EXPECT_EQ(first_words(s.backend.read()), "BEGIN DECLARE FETCH " + end) << "the streams' block ended by the other's " << end;
        if (end == "COMMIT") {
            EXPECT_EQ(*told, "ok");
        } else {
            EXPECT_NE(told->find("ended before the stream did"), std::string::npos) << *told;
        }
    }
}

// Two streams overlap in one block: the first CLOSE the server reads is held when the session ends (disconnect()), the
// other stream's CLOSE queued behind it. The stream whose CLOSE was held is not the last one out: it returns once its
// own work is done, its rows delivered -- its CLOSE unanswered, its cursor gone with the session --, told ok, as in 3.3.0;
// the block's fate, never committed, is told to the last one out, the refusal (Huly QB-1283).
TEST(PgsqlStartupError, AnEarlierStreamWhoseCloseIsLostWithTheSessionIsToldItsRowsTheLastOneOutTheBlock) {
    startup_error_test::TxSession s([closes = std::make_shared<int>(0)](std::string const &text, int) {
        startup_error_test::Wish w;
        w.hold = text.rfind("CLOSE", 0) == 0 && ++*closes == 1;
        return w;
    });
    auto                          first = std::make_shared<std::string>("<not told>"), second = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(startup_error_test::a_stream_of_one_batch(s.db, first));
    qb::io::async::coro_scheduler().spawn(startup_error_test::a_stream_of_one_batch(s.db, second));
    ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.saw("CLOSE"); }, 5s)) << s.backend.read();
    qb::pg::test::pump_for(10ms);
    ASSERT_EQ(*first + " " + *second, "<not told> <not told>") << "the premise: a stream waits at its CLOSE";
    s.db.disconnect();
    ASSERT_TRUE(qb::pg::test::pump_until([&] { return *first != "<not told>" && *second != "<not told>"; }, 5s));
    const std::string refusal = qb::pg::detail::pg_not_connected_error().what();
    EXPECT_TRUE((*first == "ok" && *second == refusal) || (*first == refusal && *second == "ok")) << *first << " / " << *second;
    EXPECT_EQ(first_words(s.backend.read()), "BEGIN DECLARE DECLARE FETCH FETCH CLOSE") << s.backend.read();
    s.backend.release();
}

namespace startup_error_test {
/// What an await() on the connection reports for a statement whose callback queues a SELECT (when `requeue`), the
/// statement refused at its turn, inside execute(): an unregistered prepared statement, or -- `lost_block` -- the COMMIT
/// of a block lost with its session; or, `succeeds`, a SELECT that succeeds. "told N | ok" or "told N | <error>".
inline std::string
an_await_over(qb::pg::tcp::database &db, std::string const &shape, bool requeue) {
    int  told  = 0;
    auto queue = [&db, requeue] {
        if (requeue)
            db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
    };
    auto on_fail = [&told, queue](qb::pg::error::db_error const &) {
        ++told;
        queue();
    };
    qb::pg::detail::Transaction::status st =
        shape == "succeeds"
            ? db.execute(
                    "SELECT 1", [&told, queue](qb::pg::detail::Transaction &, qb::pg::resultset) { ++told, queue(); }, qb::pg::discard_error)
                  .await()
        : shape == "refused" ? db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, on_fail).await()
                             : db.execute("COMMIT", qb::pg::discard_query, on_fail).await();
    return "told " + std::to_string(told) + " | " + (st ? std::string{"ok"} : std::string{st.error().what()});
}
} // namespace startup_error_test

// execute(...).await() reports the failure of the statement it covers, whatever that statement's callback queues after
// it: a statement refused at its turn inside execute() -- an unregistered prepared statement, the COMMIT of a block lost
// with its session -- whose error callback queues a SELECT. 3.3.0 reported ok: the await() found work queued, reset the
// connection's result and reported its own window, the SELECT's. A statement that succeeds and queues a SELECT is ok, as
// in 3.3.0 (Huly QB-1283).
TEST(PgsqlStartupError, AnAwaitReportsTheFailureOfTheStatementItCoversWhateverItsCallbackQueues) {
    const std::string lost = qb::pg::detail::pg_block_lost_error().what();
    for (std::string shape : {"refused", "lost block", "succeeds"})
        for (const bool requeue : {false, true}) {
            SCOPED_TRACE(shape + (requeue ? ", its callback queues a SELECT" : ", its callback queues nothing"));
            startup_error_test::TxResponder first;
            ASSERT_TRUE(first.listening());
            qb::pg::tcp::database db;
            ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
            std::unique_ptr<startup_error_test::TxResponder> second; // a server only that row meets: an idle one waits to be met
            if (shape == "lost block") {
                second = std::make_unique<startup_error_test::TxResponder>();
                ASSERT_TRUE(second->listening());
                startup_error_test::lose_a_plain_block(db);
                ASSERT_TRUE(qb::io::async::run_sync(db.connect(second->dsn())));
            }
            const std::string got = startup_error_test::an_await_over(db, shape, requeue);
            if (shape == "succeeds") {
                EXPECT_EQ(got, "told 1 | ok");
            } else {
                EXPECT_EQ(got.rfind("told 1 | ", 0), 0u) << got;
                EXPECT_NE(got, "told 1 | ok") << "the refused statement's failure lost to the await() of what its callback queued";
                if (shape == "lost block") {
                    EXPECT_EQ(got, "told 1 | " + lost);
                }
            }
            db.disconnect();
            qb::pg::test::pump_for(5ms);
        }
}

namespace startup_error_test {
/// A coroutine of the loop whose statement is refused at its turn, inside its own call: an unregistered prepared
/// statement. What it was told in `*told`.
qb::io::async::task<void>
a_coroutine_refused_at_its_turn(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto r = co_await db.execute("startup_error_no_such_statement", qb::pg::params{});
    *told  = r.ok() ? std::string{"ok"} : std::string{r.error().what()};
}
} // namespace startup_error_test

namespace startup_error_test {
/// `fn` run by a coroutine of the loop: what it calls is a call made while the loop runs.
qb::io::async::task<void>
run_in_a_coroutine(std::function<void()> fn) {
    fn();
    co_return;
}
/// A coroutine that waits for `*go`, then awaits the connection with nothing of its own queued: what it reports, in `*told`.
qb::io::async::task<void>
an_await_of_another_coroutine(qb::pg::tcp::database &db, std::shared_ptr<std::string> told) {
    auto st = db.await();
    *told   = st ? std::string{"ok"} : std::string{st.error().what()};
    co_return;
}
} // namespace startup_error_test

// A statement refused at its turn inside a call made while the loop runs -- by a coroutine, a timer, a deferred call --
// is told to its own caller, its error callback, only, as in 3.3.0: main's next await() reports its own work -- its
// own SELECT, or what that callback queued, ok --, and so does another coroutine's await() in the same turn of the loop,
// or another deferred call's in the same drain, which the loop's event count does not separate.
// An await() that finds nothing queued reports the failure it finds, as 3.3.0 did; a later success is ok (Huly QB-1283).
TEST(PgsqlStartupError, AFailureWrittenWhileTheLoopRunsIsToldToItsOwnCallerOnly) {
    enum class Await { empty, own_select, what_its_callback_queued, another_coroutine, another_deferred_call };
    for (std::string from : {"a coroutine", "a timer", "a deferred call"})
        for (const Await awaits :
             {Await::empty, Await::own_select, Await::what_its_callback_queued, Await::another_coroutine, Await::another_deferred_call}) {
            if ((awaits == Await::another_coroutine && from != "a coroutine")
                || (awaits == Await::another_deferred_call && from != "a deferred call"))
                continue;
            SCOPED_TRACE(from
                         + (awaits == Await::empty                      ? ", main's empty await()"
                            : awaits == Await::own_select               ? ", main's await() over its own SELECT"
                            : awaits == Await::what_its_callback_queued ? ", main's await() over what the error callback queued"
                            : awaits == Await::another_coroutine        ? ", another coroutine's await() in the same turn"
                                                                        : ", another deferred call's await() in the same drain"));
            const bool requeue =
                awaits == Await::what_its_callback_queued || awaits == Await::another_coroutine || awaits == Await::another_deferred_call;
            startup_error_test::TxSession s([requeue](std::string const &text, int) {
                startup_error_test::Wish w;
                w.hold = requeue && text == "SELECT 2"; // queued at the await()'s entry, its answer not read yet
                return w;
            });
            auto                          told    = std::make_shared<std::string>("<not told>");
            auto                          refused = [&s, told, requeue] {
                s.db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query,
                             [&s, told, requeue](qb::pg::error::db_error const &e) {
                                 *told = e.what();
                                 if (requeue)
                                     s.db.execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error);
                             });
            };
            auto other = std::make_shared<std::string>("<not told>");
            if (from == "a coroutine") {
                qb::io::async::coro_scheduler().spawn(startup_error_test::run_in_a_coroutine(refused));
                if (awaits == Await::another_coroutine) { // resumed after it, in the same drain, SELECT 2 queued and not answered
                    s.backend.release();
                    qb::io::async::coro_scheduler().spawn(startup_error_test::an_await_of_another_coroutine(s.db, other));
                }
            } else if (from == "a timer") {
                qb::io::async::callback(refused, 1ms);
            } else {
                qb::io::async::defer(refused);
                if (awaits == Await::another_deferred_call) { // drained after it, in the same drain, SELECT 2 queued and not answered
                    s.backend.release();
                    qb::io::async::defer([&s, other] {
                        auto st = s.db.await();
                        *other  = st ? std::string{"ok"} : std::string{st.error().what()};
                    });
                }
            }
            ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 5s));
            ASSERT_NE(*told, "ok") << "the premise: the statement was refused at its turn";
            if (awaits == Await::another_coroutine || awaits == Await::another_deferred_call) {
                ASSERT_TRUE(qb::pg::test::pump_until([&other] { return *other != "<not told>"; }, 5s));
                EXPECT_EQ(*other, "ok") << "another caller's await() reported a failure told to its own caller";
                continue;
            }
            if (requeue) {
                ASSERT_TRUE(qb::pg::test::pump_until([&s] { return s.backend.saw("SELECT 2"); }, 5s));
                s.backend.release(); // answered at once; read by the await() below
            }
            auto reported =
                awaits == Await::own_select ? s.db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await() : s.db.await();
            if (awaits == Await::empty) {
                EXPECT_FALSE(static_cast<bool>(reported)) << "nothing queued: the failure found, as 3.3.0 reported it";
                EXPECT_EQ(std::string{reported.error().what()}, *told);
            } else {
                EXPECT_TRUE(static_cast<bool>(reported))
                    << "an await() of its own work reported another caller's failure: " << reported.error().what();
            }
            auto later = s.db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await();
            EXPECT_TRUE(static_cast<bool>(later)) << "a later success reported the failure again: " << later.error().what();
        }
}

// The program's own calls, outside the loop: a statement refused inside execute() and told to its error callback, then
// another call and its await() -- a second statement, or the same chain going on (`execute(...).execute(...).await()`, the
// same two calls) -- reports that call's own work: ok, as 3.3.0 did; so does a bare await() after the loop ran an event
// of its own between, over what the refused statement's callback queued. The await() chained on the refused call itself
// reports the refusal, whatever its callback queued (Huly QB-1283).
TEST(PgsqlStartupError, AnAwaitReportsItsOwnCallsWorkNeverAnEarlierCallsHandledRefusal) {
    for (std::string shape : {"two statements", "one chain", "the loop ran between", "the refused call's own await()"}) {
        SCOPED_TRACE(shape);
        startup_error_test::TxSession s([shape](std::string const &text, int) {
            startup_error_test::Wish w;
            w.hold = shape == "the loop ran between" && text == "SELECT 1"; // queued at the await()'s entry, its answer not read yet
            return w;
        });
        int                           handled    = 0;
        bool                          selected   = false;
        auto                          on_refused = [&handled](qb::pg::error::db_error const &) {
            ++handled;
        };
        auto on_select = [&selected](qb::pg::detail::Transaction &, qb::pg::resultset) {
            selected = true;
        };
        qb::pg::detail::Transaction::status st =
            shape == "two statements" ? (s.db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, on_refused),
                                         s.db.execute("SELECT 1", on_select, qb::pg::discard_error).await())
            : shape == "one chain"    ? s.db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, on_refused)
                                            .execute("SELECT 1", on_select, qb::pg::discard_error)
                                            .await()
            : shape == "the loop ran between"
                ? [&] {
                      s.db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query,
                                   [&](qb::pg::error::db_error const &e) {
                                       on_refused(e);
                                       s.db.execute("SELECT 1", on_select, qb::pg::discard_error);
                                   });
                      bool fired = false;
                      qb::io::async::callback([&fired] { fired = true; }, 1ms); // an event of the loop's own
                      EXPECT_TRUE(qb::pg::test::pump_until([&] { return fired && s.backend.saw("SELECT 1"); }, 5s));
                      s.backend.release();
                      return s.db.await();
                  }()
                : s.db.execute("startup_error_no_such_statement", qb::pg::params{}, qb::pg::discard_query, on_refused).await();
        EXPECT_EQ(handled, 1) << "the premise: refused inside the call, told to its error callback";
        if (shape == "the refused call's own await()") {
            EXPECT_FALSE(static_cast<bool>(st)) << "the await() chained on the refused call lost its failure";
        } else {
            EXPECT_TRUE(selected);
            EXPECT_TRUE(static_cast<bool>(st)) << "the await() of its own SELECT reported an earlier call's handled refusal: "
                                               << st.error().what();
        }
    }
}

namespace startup_error_test {
/// `held` -- begin() and an INSERT first when `in_block` --, then, once the session ended under it, connect() to `second`,
/// COMMIT and COMMIT again: each answer in `*told` ("<held> | connected | <COMMIT> | <COMMIT>").
qb::io::async::task<void>
a_string_in_flight_then_commits(qb::pg::tcp::database &db, bool in_block, std::string held, std::string second, std::shared_ptr<bool> sent,
                                std::shared_ptr<std::string> told) {
    if (in_block) {
        (void) co_await db.begin();
        (void) co_await db.execute(insert(4));
    }
    *sent = true;
    std::string out;
    if (held == "begin()") // no conditional expression: g++ 14 runs the co_await of more than one of its arms
        out = said(co_await db.begin());
    else if (held == "commit()")
        out = said(co_await db.commit());
    else
        out = said(co_await db.execute(held));
    const bool again = co_await db.connect(second);
    out += std::string{" | "} + (again ? "connected" : "not connected");
    out += " | " + said(co_await db.execute("COMMIT"));
    out += " | " + said(co_await db.execute("COMMIT"));
    *told = out;
}
} // namespace startup_error_test

// The plain block open when the session ends with a string in flight is read to the string's last statement that ends or
// opens one: a BEGIN, an AND CHAIN after the block's COMMIT opened the block open at the end, whose end never left -- the
// next session's COMMIT is refused, nothing of it was committed --, from a block or from an idle session, the library's
// own BEGIN too; a string that opens nothing on an idle session leaves no block, nor does one that ended what it began
// there, whose own outcome alone is in doubt: the next COMMIT is sent. In a block, a COMMIT that had something to end, or
// a PREPARE TRANSACTION, leaves it in doubt whatever follows it in the string: the string itself is told what its own
// statements may have done, in their order (Huly QB-1283).
TEST(PgsqlStartupError, TheBlockOpenAtTheSessionsEndIsReadToTheLastStatementInFlightThatEndsOrOpensOne) {
    const std::string lost = std::string{qb::pg::detail::pg_block_lost_error().what()};
    const std::string loss = "database disconnected by client";
    // Told after `COMMIT; BEGIN; INSERT ...`, whose COMMIT may have committed the block before: the words name the block that
    // began, and it alone.
    EXPECT_EQ(
        lost,
        "transaction block lost with its session; query rejected (nothing done in that block, the last one of the session, was committed)");
    struct Row {
        bool        in_block;
        std::string held;
        char const *own;  ///< what the string is told: in doubt, or the loss
        char const *next; ///< the next session's COMMIT: "lost", "doubt", or "ok" (sent)
    };
    for (auto const &row :
         {Row{true, "COMMIT; BEGIN; INSERT INTO t VALUES (7)", "doubt", "lost"}, Row{true, "COMMIT AND CHAIN", "doubt", "lost"},
          Row{true, "COMMIT; BEGIN; INSERT INTO t VALUES (7); COMMIT", "doubt", "doubt"},
          Row{true, "ROLLBACK; BEGIN; INSERT INTO t VALUES (7)", "loss", "lost"}, Row{true, "INSERT INTO t VALUES (7)", "loss", "lost"},
          Row{false, "BEGIN; INSERT INTO t VALUES (8)", "loss", "lost"}, Row{false, "begin()", "loss", "lost"},
          Row{false, "SELECT 1", "loss", "ok"},
          // Sent outside any block, it ended what it began: the doubt is the string's, told to it. No block is left for the next
          // COMMIT to end, whether the string ran or not: sent, as in 3.3.0.
          Row{false, "BEGIN; INSERT INTO t VALUES (8); COMMIT", "doubt", "ok"}, Row{false, "INSERT INTO t VALUES (8); COMMIT", "doubt", "ok"},
          Row{false, "BEGIN; INSERT INTO t VALUES (8); COMMIT; SELECT 1", "doubt", "ok"},
          Row{false, "BEGIN; INSERT INTO t VALUES (8); COMMIT; BEGIN; ROLLBACK", "doubt", "ok"},
          Row{false, "BEGIN; INSERT INTO t VALUES (8); PREPARE TRANSACTION 'g'", "doubt", "ok"},
          // A block of it left open behind that COMMIT is lost with the session, and its end refused.
          Row{false, "BEGIN; INSERT INTO t VALUES (8); COMMIT; BEGIN; INSERT INTO t VALUES (9)", "doubt", "lost"},
          // Nothing for a COMMIT to end: PostgreSQL answers it with a warning, and refuses its AND CHAIN.
          Row{false, "COMMIT", "loss", "ok"}, Row{false, "commit()", "loss", "ok"}, Row{true, "commit()", "doubt", "doubt"},
          Row{false, "BEGIN; COMMIT", "loss", "ok"}, Row{false, "COMMIT; COMMIT", "loss", "ok"},
          // An end after the block's COMMIT, or after its PREPARE TRANSACTION, takes nothing back from it.
          Row{true, "INSERT INTO t VALUES (7); COMMIT; ROLLBACK", "doubt", "doubt"}, Row{true, "COMMIT; ROLLBACK", "doubt", "doubt"},
          Row{true, "COMMIT; BEGIN; INSERT INTO t VALUES (7); ROLLBACK", "doubt", "doubt"},
          Row{true, "PREPARE TRANSACTION 'g'; ROLLBACK", "doubt", "doubt"}, Row{true, "COMMIT AND CHAIN; ROLLBACK", "doubt", "doubt"},
          // A COMMIT right behind a ROLLBACK has nothing to commit, a BEGIN between them or not; a statement between them
          // may have written: the module does not know, in doubt.
          Row{true, "ROLLBACK; COMMIT", "loss", "lost"}, Row{true, "ROLLBACK; BEGIN; COMMIT", "loss", "lost"},
          Row{true, "ROLLBACK AND CHAIN; COMMIT", "loss", "lost"}, Row{true, "ROLLBACK; SELECT f(); COMMIT", "doubt", "doubt"},
          // A label `case` or `end` in a routine's body hides nothing of what follows the body, and ends nothing.
          Row{true, "CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1 AS case; END; COMMIT", "doubt", "doubt"},
          Row{true, "CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT 1 AS end; END; SELECT 1", "loss", "lost"},
          // Every word that ends or opens a block, behind comments too, however they nest.
          Row{false, "START TRANSACTION; INSERT INTO t VALUES (8)", "loss", "lost"},
          Row{false, "BEGIN; INSERT INTO t VALUES (8); ROLLBACK", "loss", "ok"},
          Row{false, "BEGIN; INSERT INTO t VALUES (8); ABORT", "loss", "ok"}, Row{true, "INSERT INTO t VALUES (7); END", "doubt", "doubt"},
          Row{true, "-- the end\n /* of it */ COMMIT", "doubt", "doubt"},
          Row{true, "INSERT INTO t VALUES (7); /* the end */ COMMIT; SELECT 1", "doubt", "doubt"},
          Row{true, "SELECT 1 /* ;/* ;/* ;/* ;/* ;/* ;/* ;/* */*/*/*/*/*/*/*/; COMMIT", "doubt", "doubt"},
          Row{true, "SELECT 1 /* ;/* ; COMMIT */*/", "loss", "lost"},
          // The setting never reported, a COMMIT by either value and a BEGIN by one alone: the word that tells less.
          Row{true, "COMMIT; SELECT 'a\\'; BEGIN; --'", "doubt", "doubt"},
          // Rolled back, then a statement of its own transaction: the words speak of the block.
          Row{true, "ROLLBACK; INSERT INTO t VALUES (7)", "loss", "lost"},
          // AND CHAIN opens a block where one is open; elsewhere PostgreSQL refuses it, and the string opened nothing.
          Row{false, "BEGIN; INSERT INTO t VALUES (8); COMMIT AND CHAIN", "doubt", "lost"},
          Row{false, "INSERT INTO t VALUES (8); COMMIT AND CHAIN", "loss", "ok"},
          Row{false, "BEGIN; ROLLBACK; ROLLBACK AND CHAIN", "loss", "ok"},
          // UTF-8 characters beside a quote or a backslash, a BEGIN or a COMMIT in the literal behind them: a server that cut
          // them two or four bytes at a time would find it outside, but takes no such character -- it refuses the string.
          Row{false, "INSERT INTO t VALUES (8); SELECT '5\xE2\x82\xAC', 'a; begin b'", "loss", "ok"},
          Row{false,
              "SELECT '\xE2\x82\xAC"
              "5', 'a; begin b'",
              "loss", "ok"},
          Row{false,
              "SELECT '\xE2\x82\xAC"
              "5', '\xE2\x82\xAC\\; begin b'",
              "loss", "ok"},
          Row{false, "SELECT E'\xC3\xA0\\\\', 'a; begin b'", "loss", "ok"}, Row{false, "SELECT E'\xC3\x80\\\\', 'a; begin b'", "loss", "ok"},
          Row{true, "SELECT '5\xE2\x82\xAC', 'a; commit b'", "loss", "lost"}}) {
        SCOPED_TRACE((row.in_block ? "in a block: " : "on an idle session: ") + row.held);
        const int                       held_at = row.in_block ? 2 : 0;
        startup_error_test::TxResponder first([held_at](std::string const &, int index) {
            startup_error_test::Wish w;
            w.hold = index == held_at;
            return w;
        }),
            second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        auto sent = std::make_shared<bool>(false);
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(
            startup_error_test::a_string_in_flight_then_commits(db, row.in_block, row.held, second.dsn(), sent, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&first, held_at] { return first.queries() > held_at; }, 5s)) << first.read();
        qb::pg::test::pump_for(10ms);
        ASSERT_EQ(*told, "<not told>") << "the premise: the string in flight";
        db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        std::vector<std::string> parts;
        for (std::size_t from = 0; from <= told->size();) {
            const auto to = std::min(told->find(" | ", from), told->size());
            parts.push_back(told->substr(from, to - from));
            from = to + 3;
        }
        ASSERT_EQ(parts.size(), 4u) << *told;
        if (std::string{row.own} == "doubt")
            EXPECT_EQ(parts[0].rfind("IN DOUBT: " + loss, 0), 0u) << parts[0];
        else
            EXPECT_EQ(parts[0], loss);
        EXPECT_EQ(parts[1], "connected");
        if (std::string{row.next} == "lost") {
            EXPECT_EQ(parts[2], lost) << "the block open at the end: its end never left";
            EXPECT_EQ(second.read(), "COMMIT") << "refused, never sent; the COMMIT after it goes out";
        } else if (std::string{row.next} == "doubt") {
            EXPECT_EQ(parts[2].rfind("IN DOUBT: query rejected", 0), 0u) << parts[2];
            EXPECT_EQ(second.read(), "COMMIT");
        } else {
            EXPECT_EQ(parts[2], "ok") << "no block open at the end: sent";
            EXPECT_EQ(second.read(), "COMMIT | COMMIT");
        }
        EXPECT_EQ(parts[3], "ok");
        first.release();
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

namespace startup_error_test {
/// A unit whose body ends the unit's block, then sends `sql` outside it, reads no reply, and returns once `go` is set.
qb::io::async::task<void>
a_unit_sending_behind_its_own_end(qb::pg::tcp::database &db, std::string sql, std::shared_ptr<bool> go, std::shared_ptr<std::string> told) {
    auto r = co_await qb::pg::with_transaction(db, [sql, go](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> {
        (void) co_await tr.execute("ROLLBACK");
        tr.execute(sql, [](qb::pg::detail::Transaction &, qb::pg::results) {}, qb::pg::discard_error);
        while (!*go)
            co_await qb::io::async::sleep(std::chrono::milliseconds(1));
    });
    *told  = said(r);
}
} // namespace startup_error_test

// A string that ended what it began, lost in flight on an idle session, leaves no block to the next session's COMMIT, and
// takes nothing from two others. The unit whose body sent it, its own block ended before, answers for it: in doubt, never
// ok, its connection destroyed too. And a plain block lost with an EARLIER session, whose end was still to be refused: the
// string's BEGIN would have ended that record, and nobody knows whether it ran; the next COMMIT is sent, never told that
// nothing of "the last block of the session" was committed where the string's may have been (Huly QB-1283).
TEST(PgsqlStartupError, AStringThatEndedItsOwnBlockInDoubtLeavesItToItsUnitAndNothingToTheNextCommit) {
    using namespace startup_error_test;
    const std::string held = "BEGIN; INSERT INTO t VALUES (8); COMMIT";
    enum class sent { by_a_unit, by_a_unit_then_destroyed, after_a_lost_block };
    for (const auto how : {sent::by_a_unit, sent::by_a_unit_then_destroyed, sent::after_a_lost_block}) {
        const bool unit = how != sent::after_a_lost_block;
        SCOPED_TRACE(!unit                    ? "a plain block lost with the session before"
                     : how == sent::by_a_unit ? "a unit's body sent it"
                                              : "a unit's body sent it, the connection destroyed");
        const int   ahead = unit ? 2 : 0;
        TxResponder first([ahead](std::string const &, int index) {
            Wish w;
            w.hold = index == ahead;
            return w;
        });
        ASSERT_TRUE(first.listening());
        auto db = std::make_unique<qb::pg::tcp::database>();
        if (!unit) {
            TxResponder before;
            ASSERT_TRUE(before.listening());
            ASSERT_TRUE(qb::io::async::run_sync(db->connect(before.dsn())));
            ASSERT_TRUE(qb::io::async::run_sync(db->begin()).ok());
            ASSERT_TRUE(qb::io::async::run_sync(db->execute(insert(4))).ok());
            db->disconnect();
        }
        ASSERT_TRUE(qb::io::async::run_sync(db->connect(first.dsn())));
        auto told = std::make_shared<std::string>("<not told>");
        auto go   = std::make_shared<bool>(false);
        if (unit)
            qb::io::async::coro_scheduler().spawn(a_unit_sending_behind_its_own_end(*db, held, go, told));
        else
            db->execute(
                held, [told](qb::pg::detail::Transaction &, qb::pg::results) { *told = "ok"; },
                [told](qb::pg::error::db_error const &e) {
                    const bool doubt = e.sqlstate == qb::pg::sqlstate::transaction_resolution_unknown;
                    *told            = (doubt ? "IN DOUBT: " : "") + std::string{e.what()};
                });
        ASSERT_TRUE(qb::pg::test::pump_until([&first, ahead] { return first.queries() > ahead; }, 5s)) << first.read();
        qb::pg::test::pump_for(5ms);
        ASSERT_EQ(*told, "<not told>") << "the premise: the string in flight";
        if (how == sent::by_a_unit_then_destroyed)
            db.reset();
        else
            db->disconnect();
        *go = true;
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        EXPECT_EQ(told->rfind("IN DOUBT: ", 0), 0u) << *told;
        EXPECT_NE(told->find("may have been committed"), std::string::npos) << *told;
        if (db) {
            TxResponder second;
            ASSERT_TRUE(second.listening());
            ASSERT_TRUE(qb::io::async::run_sync(db->connect(second.dsn())));
            EXPECT_EQ(said(qb::io::async::run_sync(db->execute("COMMIT"))), "ok");
            EXPECT_EQ(second.read(), "COMMIT");
            db->disconnect();
        }
        first.release();
        qb::pg::test::pump_for(5ms);
    }
}

namespace startup_error_test {
/// A unit, or a stream outside any block, then, once the session ended under it, connect() to `second` and COMMIT: each
/// answer in `*told`, " | " between them.
qb::io::async::task<void>
a_begin_in_flight_then_commit(qb::pg::tcp::database &db, bool unit, std::string second, std::shared_ptr<std::string> told) {
    std::string out;
    if (unit)
        out = said(co_await qb::pg::with_transaction(
            db, [](qb::pg::detail::Transaction &tr) -> qb::io::async::task<void> { (void) co_await tr.execute(insert(5)); }));
    else
        out = said(co_await db.query_stream("SELECT g", 10, [](auto const &) {}));
    const bool again = co_await db.connect(second);
    out += std::string{" | "} + (again ? "connected" : "not connected");
    *told = out + " | " + said(co_await db.execute("COMMIT"));
}
} // namespace startup_error_test

// The BEGIN of a unit or of a stream in flight when the session ends opened a block of theirs, none of the program's: they
// are told the loss, and the next session's COMMIT is sent, as 3.3.0 sent it (Huly QB-1283).
TEST(PgsqlStartupError, AUnitsOrAStreamsBeginInFlightWhenTheSessionEndsLeavesNoBlockOfTheProgram) {
    for (const bool unit : {true, false}) {
        SCOPED_TRACE(unit ? "a unit" : "a stream");
        startup_error_test::TxResponder first([](std::string const &, int) {
            startup_error_test::Wish w;
            w.hold = true;
            return w;
        }),
            second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(startup_error_test::a_begin_in_flight_then_commit(db, unit, second.dsn(), told));
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.saw("BEGIN"); }, 5s)) << first.read();
        ASSERT_EQ(*told, "<not told>") << "the premise: the BEGIN in flight";
        db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        EXPECT_EQ(*told, "database disconnected by client | connected | ok");
        EXPECT_EQ(first.read(), "BEGIN");
        EXPECT_EQ(second.read(), "COMMIT");
        first.release();
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

namespace startup_error_test {
/// begin() and an INSERT, a stream inside that block, then, once the session ended under it, connect() to `second` and COMMIT.
qb::io::async::task<void>
a_stream_in_a_plain_block_then_commit(qb::pg::tcp::database &db, std::string second, std::shared_ptr<std::string> told) {
    (void) co_await db.begin();
    (void) co_await db.execute(insert(4));
    (void) co_await db.query_stream("SELECT g", 10, [](auto const &) {});
    (void) co_await db.connect(second);
    *told = said(co_await db.execute("COMMIT"));
}
} // namespace startup_error_test

// A stream's statement in flight inside the program's own block when the session ends: that block is lost, its end never
// left, and the next session's COMMIT is refused (Huly QB-1283).
TEST(PgsqlStartupError, AStreamsStatementInFlightInTheProgramsBlockLeavesThatBlockLost) {
    startup_error_test::TxResponder first([](std::string const &text, int) {
        startup_error_test::Wish w;
        w.hold = text.rfind("DECLARE", 0) == 0;
        return w;
    }),
        second;
    ASSERT_TRUE(first.listening() && second.listening());
    qb::pg::tcp::database db;
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
    auto told = std::make_shared<std::string>("<not told>");
    qb::io::async::coro_scheduler().spawn(startup_error_test::a_stream_in_a_plain_block_then_commit(db, second.dsn(), told));
    ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.queries() > 2; }, 5s)) << first.read();
    ASSERT_EQ(*told, "<not told>") << "the premise: the stream's statement in flight";
    db.disconnect();
    ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
    EXPECT_EQ(*told, std::string{qb::pg::detail::pg_block_lost_error().what()});
    first.release();
    db.disconnect();
    qb::pg::test::pump_for(5ms);
}

namespace startup_error_test {
/// The settings a session reports before its first ReadyForQuery (ParameterStatus).
using Settings = std::vector<std::pair<std::string, std::string>>;
/// A session that reports `settings`, then: `ahead` statements answered inside a block, one string read and never
/// answered -- `reported` said during its flight (a ParameterStatus; none when its key is empty) --, the link held until
/// the client closes it.
inline Script
a_session_holding_a_string(Settings const &settings, int ahead, std::pair<std::string, std::string> const &reported = {}) {
    Script script{say(authentication_ok())};
    for (auto const &[key, value] : settings)
        script.push_back(say(parameter_status(key, value)));
    script.push_back(say(ready_for_query()));
    for (int at = 0; at < ahead; ++at) {
        script.push_back(read_query());
        script.push_back(say(together({command_complete(at == 0 ? "BEGIN" : "SELECT 1"), backend_msg('Z', {'T'})})));
    }
    script.push_back(read_query());
    if (!reported.first.empty())
        script.push_back(say(parameter_status(reported.first, reported.second)));
    script.push_back(read_until_closed());
    return script;
}
} // namespace startup_error_test

// A string is read with the settings its session reported, as the server reads it: in a client encoding whose
// characters hold bytes under 0x80 after their first (SJIS, SHIFT_JIS_2004, BIG5, GBK, GB18030), the byte 0x5C that ends
// such a character is no backslash -- it escapes no quote in an E'' literal, nor in a '' one with
// standard_conforming_strings off --, and one inside a dollar quote's tag ends no tag; a single-byte katakana of SJIS takes
// no byte after it. A N'' literal escapes as a '' one does: with standard_conforming_strings off, and only then. After a
// plain block lost with its session, on a session that reports the encoding, or that setting: a string whose
// COMMIT stands behind such a literal is refused, never sent; one whose COMMIT is inside the literal, or inside the dollar
// quote, ends nothing and is sent. The same bytes on a session that reports UTF8 hold a backslash (Huly QB-1283).
TEST(PgsqlStartupError, TheRefusalOfALostBlocksEndReadsAStringInTheSessionsClientEncoding) {
    using namespace startup_error_test;
    struct Row {
        char const *name;
        Settings    settings;
        std::string text;
        bool        refused;
    };
    const std::string lost = qb::pg::detail::pg_block_lost_error().what();
    for (auto const &row :
         {Row{"SJIS: the trail byte 0x5C escapes no quote", {{"client_encoding", "SJIS"}}, "SELECT E'\x83\x5C'; COMMIT; --'", true},
          Row{"SJIS: a backslash after that character escapes the quote",
              {{"client_encoding", "SJIS"}},
              "SELECT E'\x83\x5C\\'; COMMIT; --'",
              false},
          Row{"SJIS: the trail byte 0x5C in a dollar quote's tag",
              {{"client_encoding", "SJIS"}},
              "SELECT $t\x83\x5C$ ; COMMIT; $t\x83\x5C$",
              false},
          Row{"SJIS: a single-byte katakana, then a backslash", {{"client_encoding", "SJIS"}}, "SELECT E'\xB1\\'; COMMIT; --'", false},
          Row{"SHIFT_JIS_2004", {{"client_encoding", "SHIFT_JIS_2004"}}, "SELECT E'\x83\x5C'; COMMIT; --'", true},
          Row{"BIG5", {{"client_encoding", "BIG5"}}, "SELECT E'\xA4\x5C'; COMMIT; --'", true},
          Row{"GBK, standard_conforming_strings off",
              {{"client_encoding", "GBK"}, {"standard_conforming_strings", "off"}},
              "SELECT '\x81\x5C'; COMMIT; --'",
              true},
          Row{"GB18030", {{"client_encoding", "GB18030"}}, "SELECT E'\x81\x5C'; COMMIT; --'", true},
          Row{"N'', standard_conforming_strings off: a backslash escapes the quote, the COMMIT inside the literal",
              {{"standard_conforming_strings", "off"}},
              "SELECT N'a\\'; COMMIT; --'",
              false},
          Row{"N'', standard_conforming_strings off: the COMMIT behind that literal",
              {{"standard_conforming_strings", "off"}},
              "SELECT N'a\\' ; ' ; COMMIT",
              true},
          Row{"N'', standard_conforming_strings on: it escapes nothing",
              {{"standard_conforming_strings", "on"}},
              "SELECT N'a\\'; COMMIT; --'",
              true},
          Row{"the same bytes in UTF8: a backslash", {{"client_encoding", "UTF8"}}, "SELECT E'\x83\x5C'; COMMIT; --'", false}}) {
        SCOPED_TRACE(row.name);
        Backend first({a_session_holding_a_string({}, 2)}); // BEGIN, SELECT 1: a plain block, lost with the session
        Script  next{say(authentication_ok())};
        for (auto const &[key, value] : row.settings)
            next.push_back(say(parameter_status(key, value)));
        next.insert(next.end(), {say(ready_for_query()), read_query(), say(together({command_complete("SELECT 1"), ready_for_query()}))});
        Backend second({next});
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        lose_a_plain_block(db);
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn())));
        auto r = qb::io::async::run_sync(db.execute(row.text));
        if (row.refused) {
            EXPECT_EQ(said(r), lost);
            EXPECT_EQ(second.queries(), 0) << "refused, never sent";
        } else {
            EXPECT_EQ(said(r), "ok");
            EXPECT_EQ(second.queries(), 1) << "sent";
        }
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&] { return first.ended() && second.ended(); }, 5s));
    }
}

// A string in flight when its session ends is read as the server reads it, with the two settings the session had reported when
// the string was sent: the client encoding, and standard_conforming_strings (the next case holds that one's rule). One reading,
// and its answer is exact: a COMMIT inside a literal is none, whatever another encoding would find. Where the session never
// reported the encoding -- a pooler, a server that is not PostgreSQL -- a string with a byte above 0x7F is read by the rule of
// each client encoding whose characters hold bytes under 0x80, but where a server in that encoding refuses the string for
// its bytes: it runs nothing of it (measured on PostgreSQL 18.7). A COMMIT that one of those readings finds is in flight: the
// string and the next session's COMMIT are told the outcome is unknown, never "nothing ... was committed" (Huly QB-1283).
TEST(PgsqlStartupError, AStringInFlightIsReadWithTheClientEncodingTheSessionHadReportedWhenItWasSent) {
    using namespace startup_error_test;
    const std::string lost = std::string{qb::pg::detail::pg_block_lost_error().what()};
    const std::string loss = "database disconnected by client";
    struct Row {
        char const                         *name;
        Settings                            settings;
        std::string                         held;
        std::pair<std::string, std::string> reported; ///< during the flight; no key: nothing
        char const                         *own;      ///< what the string is told: in doubt, or the loss
        char const                         *next;     ///< the next session's COMMIT: "lost" or "doubt"
    };
    for (auto const &row :
         {Row{"SJIS: a COMMIT behind E'<83 5C>'", {{"client_encoding", "SJIS"}}, "SELECT E'\x83\x5C'; COMMIT; --'", {}, "doubt", "doubt"},
          Row{"BIG5: a COMMIT behind E'<A4 5C>'", {{"client_encoding", "BIG5"}}, "SELECT E'\xA4\x5C'; COMMIT; --'", {}, "doubt", "doubt"},
          Row{"nothing reported, the bytes of a session a reload made SJIS", {}, "SELECT E'\x83\x5C'; COMMIT; --'", {}, "doubt", "doubt"},
          // One reading, the session's: exact, whatever another encoding's would find.
          Row{"SJIS: a COMMIT inside E'<83 5C>\\'...', behind it for a session read as UTF8",
              {{"client_encoding", "SJIS"}},
              "SELECT E'\x83\x5C\\'; COMMIT; --'",
              {},
              "loss",
              "lost"},
          Row{"UTF8: the same bytes, the COMMIT behind the literal",
              {{"client_encoding", "UTF8"}},
              "SELECT E'\x83\x5C\\'; COMMIT; --'",
              {},
              "doubt",
              "doubt"},
          Row{"UTF8: a COMMIT inside E'<C3 5C>'...', behind it for a session read as GBK",
              {{"client_encoding", "UTF8"}},
              "SELECT E'\xC3\x5C'; COMMIT; --'",
              {},
              "loss",
              "lost"},
          Row{"GBK: a COMMIT inside E'<81 5C>\\'...', standard_conforming_strings never reported",
              {{"client_encoding", "GBK"}},
              "SELECT E'\x81\x5C\\'; COMMIT; --'",
              {},
              "loss",
              "lost"},
          Row{"GBK, that setting never reported: a COMMIT one value of it finds",
              {{"client_encoding", "GBK"}},
              "SELECT 'a\\'; COMMIT; --'",
              {},
              "doubt",
              "doubt"},
          // Never reported: by each encoding's rule, with the other setting as reported, or both its values.
          Row{"the encoding never reported: a COMMIT inside E'<83 5C>\\'...' for one rule, behind it for another",
              {},
              "SELECT E'\x83\x5C\\'; COMMIT; --'",
              {},
              "doubt",
              "doubt"},
          Row{"the encoding never reported, the setting off: a COMMIT behind the literal only where it is on",
              {{"standard_conforming_strings", "off"}},
              "SELECT E'\x83\x5Cn', 'a\\'; COMMIT; --'",
              {},
              "loss",
              "lost"},
          Row{"neither reported: a COMMIT one encoding finds, and only where the setting is off",
              {},
              "SELECT 'a\\' || ', E'\x83\x5C'; COMMIT; --'",
              {},
              "doubt",
              "doubt"},
          Row{"standard_conforming_strings off: a COMMIT behind 'a\\\\'",
              {{"standard_conforming_strings", "off"}},
              "SELECT 'a\\\\'; COMMIT; --'",
              {},
              "doubt",
              "doubt"},
          Row{"nothing reported, a COMMIT inside the literal unless it is off", {}, "SELECT 'a\\' || '; COMMIT; --'", {}, "doubt", "doubt"},
          Row{"nothing reported, a COMMIT inside the literal behind N'a\\'... unless it is off",
              {},
              "SELECT N'a\\' || '; COMMIT; --'",
              {},
              "doubt",
              "doubt"},
          Row{"the string sets standard_conforming_strings off, reported in flight",
              {{"standard_conforming_strings", "on"}},
              "SET standard_conforming_strings = off; SELECT 'a\\'; COMMIT; --'",
              {"standard_conforming_strings", "off"},
              "doubt",
              "doubt"},
          Row{"the string sets the client encoding, reported in flight",
              {{"client_encoding", "SJIS"}},
              "SET client_encoding = 'UTF8'; SELECT E'\x83\x5C'; COMMIT; --'",
              {"client_encoding", "UTF8"},
              "doubt",
              "doubt"},
          Row{"the string sets the client encoding, reported in flight: the COMMIT inside the literal for the one before",
              {{"client_encoding", "SJIS"}},
              "SET client_encoding = 'UTF8'; SELECT E'\x83\x5C\\'; COMMIT; --'",
              {"client_encoding", "UTF8"},
              "loss",
              "lost"},
          Row{"the same, the other way round",
              {{"client_encoding", "UTF8"}},
              "SET client_encoding = 'SJIS'; SELECT E'\x83\x5C'; COMMIT; --'",
              {"client_encoding", "SJIS"},
              "loss",
              "lost"},
          Row{"GB18030: a COMMIT behind E'<81 30 81 30><E9 5C>', whose first character is no two-byte one",
              {{"client_encoding", "GB18030"}},
              "SELECT E'\x81\x30\x81\x30\xE9\x5C'; COMMIT; --'",
              {},
              "doubt",
              "doubt"},
          // A server in EUC_TW takes any second byte in a character of BIG5: there a quote is one.
          Row{"BIG5 on a server in EUC_TW: a COMMIT behind '<A4 27>'",
              {{"client_encoding", "BIG5"}, {"server_encoding", "EUC_TW"}},
              "SELECT '\xA4''; COMMIT; --'",
              {},
              "doubt",
              "doubt"},
          Row{"the encoding never reported, on a server in MULE_INTERNAL: the same",
              {{"server_encoding", "MULE_INTERNAL"}},
              "SELECT '\xA4''; COMMIT; --'",
              {},
              "doubt",
              "doubt"},
          // Every reading agrees: exact.
          Row{"no backslash, no byte above 0x7F: a COMMIT inside a literal", {}, "SELECT 'a'; SELECT '; COMMIT; --'", {}, "loss", "lost"},
          Row{"an E'' literal escapes its quote whatever the setting", {}, "SELECT E'a\\'; COMMIT; --'", {}, "loss", "lost"},
          Row{"a UTF-8 character before a quote no rule takes", {}, "SELECT '\xC3\xA9'; SELECT '; COMMIT; --'", {}, "loss", "lost"},
          Row{"SJIS: one single-byte katakana before a quote, no second byte of a character to any other server",
              {{"client_encoding", "SJIS"}},
              "SELECT '\xB1'; SELECT '; COMMIT; --'",
              {},
              "loss",
              "lost"},
          Row{"SJIS: a single-byte katakana before a quote no rule takes",
              {{"client_encoding", "SJIS"}},
              "SELECT '\xB1\xB2'; SELECT '; COMMIT; --'",
              {},
              "loss",
              "lost"},
          Row{"a string that only sets it",
              {{"standard_conforming_strings", "on"}},
              "SET standard_conforming_strings = off",
              {"standard_conforming_strings", "off"},
              "loss",
              "lost"}}) {
        SCOPED_TRACE(row.name);
        Backend     first({a_session_holding_a_string(row.settings, 2, row.reported)});
        TxResponder second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        auto sent = std::make_shared<bool>(false);
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(a_string_in_flight_then_commits(db, true, row.held, second.dsn(), sent, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.queries() == 3; }, 5s));
        if (!row.reported.first.empty()) {
            ASSERT_TRUE(
                qb::pg::test::pump_until([&] { return db.parameter_status(row.reported.first) == std::string_view{row.reported.second}; }, 5s))
                << "the premise: the client read the report";
        }
        ASSERT_EQ(*told, "<not told>") << "the premise: the string in flight";
        db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        std::vector<std::string> parts;
        for (std::size_t from = 0; from <= told->size();) {
            const auto to = std::min(told->find(" | ", from), told->size());
            parts.push_back(told->substr(from, to - from));
            from = to + 3;
        }
        ASSERT_EQ(parts.size(), 4u) << *told;
        if (std::string{row.own} == "doubt")
            EXPECT_EQ(parts[0].rfind("IN DOUBT: " + loss, 0), 0u) << parts[0];
        else
            EXPECT_EQ(parts[0], loss);
        EXPECT_EQ(parts[1], "connected");
        if (std::string{row.next} == "lost")
            EXPECT_EQ(parts[2], lost) << "no statement of the string committed anything";
        else
            EXPECT_EQ(parts[2].rfind("IN DOUBT: query rejected", 0), 0u) << parts[2];
        EXPECT_EQ(second.read(), "COMMIT") << "refused, never sent; the COMMIT after it goes out";
        EXPECT_EQ(parts[3], "ok");
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&first] { return first.ended(); }, 5s));
    }
}

namespace startup_error_test {
/// A session that reports `settings`; `ahead` statements answered (BEGIN, then others: a block open); the statement that
/// sets standard_conforming_strings to `middle`, reported at its end (none when empty); one string read and never
/// answered, `flight` reported while it is in flight, then "reports_in_flight", which says they were read; the link held
/// until the client closes it.
inline Script
a_session_whose_setting_changes(Settings const &settings, int ahead, std::string const &middle, std::vector<std::string> const &flight) {
    Script script{say(authentication_ok())};
    for (auto const &[key, value] : settings)
        script.push_back(say(parameter_status(key, value)));
    script.push_back(say(ready_for_query()));
    const char status = ahead == 0 ? 'I' : 'T';
    for (int at = 0; at < ahead; ++at) {
        script.push_back(read_query());
        script.push_back(say(together({command_complete(at == 0 ? "BEGIN" : "INSERT 0 1"), backend_msg('Z', {'T'})})));
    }
    if (!middle.empty()) {
        script.push_back(read_query());
        script.push_back(say(together(
            {command_complete("SET"), parameter_status("standard_conforming_strings", middle),
             backend_msg('Z', {static_cast<std::uint8_t>(status)})})));
    }
    script.push_back(read_query());
    std::vector<std::uint8_t> reports; // in one piece: the client reads them all, or none
    for (auto const &value : flight)
        reports = together({reports, parameter_status("standard_conforming_strings", value)});
    if (!reports.empty())
        script.push_back(say(together({reports, parameter_status("reports_in_flight", "read")})));
    script.push_back(read_until_closed());
    return script;
}
} // namespace startup_error_test

// A backslash before a quote in a string in flight when its session ends: whether it escapes that quote is the word of the
// setting the session had reported when the string was SENT -- standard_conforming_strings --, whatever was reported since:
// a server reads a string whole, with the value before what it sets. A session that never reported it -- a pooler, a server
// that is not PostgreSQL -- says neither: the string is read with both values, and where they differ its outcome is in
// doubt: a COMMIT, or a BEGIN, one of them finds. Never a word that may be false: on an idle session, "nothing of it was
// committed" of a block one reading alone opens, nor "the block's COMMIT left" of a string in which no reading finds one. Where
// both values agree the answer is exact (Huly QB-1283).
TEST(PgsqlStartupError, ABackslashBeforeAQuoteInFlightIsReadAsTheSessionReportedWhenTheStringWasSent) {
    using namespace startup_error_test;
    const std::string lost   = qb::pg::detail::pg_block_lost_error().what();
    const std::string loss   = "database disconnected by client";
    const std::string behind = "SELECT 'a\\'; COMMIT; --'";            // a COMMIT behind the literal when on, inside it when off
    const std::string inside = "SELECT 'a\\' || '; COMMIT; --'";       // the other way round
    const std::string agreed = "SELECT 'a\\b'; SELECT '; COMMIT; --'"; // inside a literal by either value
    const std::string ghost  = "INSERT INTO t VALUES (8); SELECT 'C:\\', 'a; begin b'";                         // a BEGIN when off alone
    const std::string opens  = "INSERT INTO t VALUES (8); SELECT 'C:\\'; BEGIN; INSERT INTO t VALUES (9); --'"; // when on alone
    const std::string on = "on", off = "off", never;
    struct Row {
        char const              *name;
        bool                     in_block;
        std::string              start;  ///< the value reported as the session starts; empty: none
        std::string              middle; ///< set, and reported, by a statement before the string; empty: none
        std::string              held;
        std::vector<std::string> flight; ///< reported while the string is in flight
        char const              *own;    ///< what the string is told: "doubt", "prepared" (that doubt, of one), or the "loss"
        char const              *next;   ///< the next session's COMMIT: "lost", "doubt", "prepared", "open" (a block may have been open), "ok"
        Settings                 others = {};
    };
    for (auto const &row :
         {Row{"on: a COMMIT behind the literal", true, on, never, behind, {}, "doubt", "doubt"},
          Row{"on: a COMMIT inside the literal", true, on, never, inside, {}, "loss", "lost"},
          Row{"off: a COMMIT inside the literal", true, off, never, behind, {}, "loss", "lost"},
          Row{"off: a COMMIT behind the literal", true, off, never, inside, {}, "doubt", "doubt"},
          Row{"never reported: one value finds the COMMIT", true, never, never, behind, {}, "doubt", "doubt"},
          Row{"never reported: the other finds it", true, never, never, inside, {}, "doubt", "doubt"},
          Row{"never reported, both values agree", true, never, never, agreed, {}, "loss", "lost"},
          Row{"never reported, and an E'' literal", true, never, never, "SELECT E'a\\'; COMMIT; --'", {}, "loss", "lost"},
          // Changed in the middle of the session.
          Row{"on, then off: inside", true, on, off, behind, {}, "loss", "lost"},
          Row{"on, then off: behind", true, on, off, inside, {}, "doubt", "doubt"},
          Row{"off, then on: behind", true, off, on, behind, {}, "doubt", "doubt"},
          Row{"off, then on: inside", true, off, on, inside, {}, "loss", "lost"},
          Row{"reported by the middle statement alone", true, never, on, inside, {}, "loss", "lost"},
          // Changed by the string in flight: the value before decides.
          Row{"sent when on, off reported in flight: inside", true, on, never, inside, {off}, "loss", "lost"},
          Row{"sent when on, off reported in flight: behind", true, on, never, behind, {off}, "doubt", "doubt"},
          Row{"sent when off, on reported in flight: inside", true, off, never, behind, {on}, "loss", "lost"},
          Row{"sent when on, off then on then off reported in flight", true, on, never, inside, {off, on, off}, "loss", "lost"},
          Row{"sent when on, off then on reported in flight", true, on, never, inside, {off, on}, "loss", "lost"},
          Row{"set on in the middle, off reported in flight", true, off, on, inside, {off}, "loss", "lost"},
          Row{"never reported when it was sent, on reported in flight", true, never, never, inside, {on}, "doubt", "doubt"},
          // On an idle session: a BEGIN one value alone finds.
          Row{"idle, on: a BEGIN inside the literal", false, on, never, ghost, {}, "loss", "ok"},
          Row{"idle, on: a BEGIN behind the literal", false, on, never, opens, {}, "loss", "lost"},
          Row{"idle, off: a BEGIN behind the literal", false, off, never, ghost, {}, "loss", "lost"},
          Row{"idle, off: a BEGIN inside the literal", false, off, never, opens, {}, "loss", "ok"},
          Row{"idle, never reported: off alone finds the BEGIN", false, never, never, ghost, {}, "loss", "open"},
          Row{"idle, never reported: on alone finds the BEGIN", false, never, never, opens, {}, "loss", "open"},
          Row{"idle, never reported, both find it", false, never, never, "SELECT 'a\\b'; BEGIN", {}, "loss", "lost"},
          Row{"idle, never reported, neither finds it", false, never, never, "SELECT 'a\\b; begin b'", {}, "loss", "ok"},
          Row{"idle, never reported: a COMMIT and a BEGIN one value finds",
              false,
              never,
              never,
              "INSERT INTO t VALUES (8); SELECT 'a\\'; COMMIT; BEGIN; --'",
              {},
              "doubt",
              "open"},
          // Three answers: nothing (on), a PREPARE TRANSACTION and a BEGIN (off, byte by byte), a PREPARE TRANSACTION alone (off, SJIS).
          Row{"idle, never reported, nor the encoding: a PREPARE TRANSACTION, and a BEGIN behind it one reading finds",
              false,
              never,
              never,
              "SELECT 'a\\' || '; PREPARE TRANSACTION $$g$$; SELECT E'\x83\x5C\\'; BEGIN; --'",
              {},
              "prepared",
              "open"},
          Row{"idle, on then off", false, on, off, ghost, {}, "loss", "lost"},
          Row{"idle, sent when on, off reported in flight", false, on, never, ghost, {off}, "loss", "ok"},
          // The client encoding never reported, a reading of its own beside the byte by byte one: the same rule.
          Row{"idle, on: a BEGIN one encoding's reading alone finds", false, on, never, "SELECT E'\x83\x5C'; BEGIN; --'", {}, "loss", "open"},
          Row{"idle, on: the encoding reported, which finds none",
              false,
              on,
              never,
              "SELECT E'\x83\x5C'; BEGIN; --'",
              {},
              "loss",
              "ok",
              {{"client_encoding", "LATIN1"}}},
          Row{"idle, on: the encoding reported, which finds it",
              false,
              on,
              never,
              "SELECT E'\x83\x5C'; BEGIN; --'",
              {},
              "loss",
              "lost",
              {{"client_encoding", "SJIS"}}}}) {
        SCOPED_TRACE(row.name);
        const int ahead = row.in_block ? 2 : 0, held_at = ahead + (row.middle.empty() ? 0 : 1);
        Settings  settings = row.others;
        if (!row.start.empty())
            settings.emplace_back("standard_conforming_strings", row.start);
        Backend     first({a_session_whose_setting_changes(settings, ahead, row.middle, row.flight)});
        TxResponder second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn([](qb::pg::tcp::database &conn, bool in_block, std::string middle, std::string held,
                                                 std::string next, std::shared_ptr<std::string> said_so) -> qb::io::async::task<void> {
            if (in_block) {
                (void) co_await conn.begin();
                (void) co_await conn.execute(insert(4));
            }
            if (!middle.empty())
                (void) co_await conn.execute("SET standard_conforming_strings = " + middle);
            std::string out   = said(co_await conn.execute(held));
            const bool  again = co_await conn.connect(next);
            out += std::string{" | "} + (again ? "connected" : "not connected");
            out += " | " + said(co_await conn.execute("COMMIT"));
            out += " | " + said(co_await conn.execute("COMMIT"));
            *said_so = out;
        }(db, row.in_block, row.middle, row.held, second.dsn(), told));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return first.queries() == held_at + 1; }, 5s));
        const std::string &reported = !row.flight.empty() ? row.flight.back() : !row.middle.empty() ? row.middle : row.start;
        const auto         value    = [&db] {
            return std::string{db.parameter_status("standard_conforming_strings").value_or("")};
        };
        ASSERT_TRUE(qb::pg::test::pump_until(
            [&] { return value() == reported && (row.flight.empty() || db.parameter_status("reports_in_flight").has_value()); }, 5s))
            << "the premise: the client read the reports";
        ASSERT_EQ(*told, "<not told>") << "the premise: the string in flight";
        db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        std::vector<std::string> parts;
        for (std::size_t from = 0; from <= told->size();) {
            const auto to = std::min(told->find(" | ", from), told->size());
            parts.push_back(told->substr(from, to - from));
            from = to + 3;
        }
        ASSERT_EQ(parts.size(), 4u) << *told;
        const std::string own = row.own, next = row.next;
        if (own == "doubt")
            EXPECT_EQ(parts[0].rfind("IN DOUBT: " + loss + ": the block's COMMIT left the client", 0), 0u) << parts[0];
        else if (own == "prepared")
            EXPECT_EQ(parts[0].rfind("IN DOUBT: " + loss + ": the block's PREPARE TRANSACTION left the client", 0), 0u) << parts[0];
        else
            EXPECT_EQ(parts[0], loss);
        EXPECT_EQ(parts[1], "connected");
        if (next == "prepared")
            EXPECT_EQ(parts[2].rfind("IN DOUBT: query rejected: the block's PREPARE TRANSACTION left the client", 0), 0u) << parts[2];
        else if (next == "lost")
            EXPECT_EQ(parts[2], lost);
        else if (next == "doubt")
            EXPECT_EQ(parts[2].rfind("IN DOUBT: query rejected: the block's COMMIT left the client", 0), 0u) << parts[2];
        else if (next == "open")
            EXPECT_EQ(parts[2], "IN DOUBT: query rejected: the statements in flight when the session ended may have opened a transaction "
                                "block, lost with it, or may have been committed (their outcome is unknown)");
        else
            EXPECT_EQ(parts[2], "ok") << "no block was open at the end: sent, as 3.3.0 sent it";
        EXPECT_EQ(second.read(), next == "ok" ? "COMMIT | COMMIT" : "COMMIT") << "refused once, never sent; the COMMIT after it goes out";
        EXPECT_EQ(parts[3], "ok");
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&first] { return first.ended(); }, 5s));
    }
}

namespace startup_error_test {
/// A plain block lost with its session on `first`; on `second`, `text` prepared as a statement, then executed: what its
/// execution is told.
qb::io::async::task<void>
a_prepared_statement_after_a_lost_block(qb::pg::tcp::database &db, std::string first, std::string second, std::string text,
                                        std::shared_ptr<std::string> told) {
    (void) co_await db.connect(first);
    (void) co_await db.begin();
    (void) co_await db.execute("SELECT 1");
    db.disconnect();
    (void) co_await db.connect(second);
    db.prepare("startup_error_one_statement", text, qb::pg::type_oid_sequence{}, qb::pg::discard_prepare, qb::pg::discard_error);
    *told = said(co_await db.execute("startup_error_one_statement", qb::pg::detail::QueryParams{}));
}
} // namespace startup_error_test

// A prepared statement is one statement, parsed by the server when it was prepared: its first statement's leading
// keywords say how it ends a block, and nothing behind its first `;` is read -- the tail of a literal that was one token
// under the setting it was prepared with (a '' literal with a backslash before its quote, standard_conforming_strings
// off then) is no COMMIT. Executed after a plain block lost with its session: such a statement ends nothing and is sent; a
// prepared COMMIT is refused (Huly QB-1283).
TEST(PgsqlStartupError, APreparedStatementIsReadAsTheOneStatementItIs) {
    using namespace startup_error_test;
    const std::string lost = qb::pg::detail::pg_block_lost_error().what();
    struct Row {
        std::string text;
        bool        refused;
    };
    for (auto const &row : {Row{"SELECT 'a\\'; COMMIT; --'", false}, Row{"COMMIT", true}, Row{"; ; end", true}, Row{"SELECT 1", false}}) {
        SCOPED_TRACE(row.text);
        TxResponder first, second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        auto                  told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(a_prepared_statement_after_a_lost_block(db, first.dsn(), second.dsn(), row.text, told));
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        if (row.refused)
            EXPECT_EQ(*told, lost);
        else
            EXPECT_EQ(*told, "ok") << "a statement that ends nothing: sent";
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

namespace startup_error_test {
/// A plain block, then `text` prepared and executed -- held by the server --, the session ended under it: what the
/// execution is told, then, on `second`, the program's COMMIT of the block.
qb::io::async::task<void>
a_prepared_statement_in_flight_then_commits(qb::pg::tcp::database &db, std::string text, std::string second,
                                            std::shared_ptr<std::string> told) {
    (void) co_await db.begin();
    db.prepare("startup_error_in_flight", text, qb::pg::type_oid_sequence{}, qb::pg::discard_prepare, qb::pg::discard_error);
    std::string out   = said(co_await db.execute("startup_error_in_flight", qb::pg::detail::QueryParams{}));
    const bool  again = co_await db.connect(second);
    out += std::string{" | "} + (again ? "connected" : "not connected");
    out += " | " + said(co_await db.execute("COMMIT"));
    *told = out;
}
} // namespace startup_error_test

// A prepared statement in flight when its session ends is the one statement the server parsed: the tail of its text
// behind a `;` -- inside a literal for the server, under the setting it was prepared with -- is no COMMIT in flight; the
// execution is told the loss and the next session's COMMIT that nothing of the block was committed. A prepared COMMIT
// in flight leaves both in doubt (Huly QB-1283).
TEST(PgsqlStartupError, APreparedStatementInFlightIsReadAsTheOneStatementItIs) {
    using namespace startup_error_test;
    const std::string lost = std::string{qb::pg::detail::pg_block_lost_error().what()};
    const std::string loss = "database disconnected by client";
    struct Row {
        std::string text;
        std::string held; ///< how the server's record of it begins (upper case)
        bool        doubt;
    };
    for (auto const &row :
         {Row{"SELECT 'a\\'; COMMIT; --'", "SELECT 'A", false}, Row{"COMMIT", "COMMIT", true}, Row{"ROLLBACK", "ROLLBACK", false}}) {
        SCOPED_TRACE(row.text);
        TxResponder first([&row](std::string const &text, int) { return Wish{.hold = text.rfind(row.held, 0) == 0}; });
        TxResponder second;
        ASSERT_TRUE(first.listening() && second.listening());
        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        auto told = std::make_shared<std::string>("<not told>");
        qb::io::async::coro_scheduler().spawn(a_prepared_statement_in_flight_then_commits(db, row.text, second.dsn(), told));
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return first.saw(row.held); }, 5s)) << "the premise: the execution reached the server";
        ASSERT_EQ(*told, "<not told>") << "the premise: the execution in flight";
        db.disconnect();
        ASSERT_TRUE(qb::pg::test::pump_until([&told] { return *told != "<not told>"; }, 10s));
        first.release();
        const auto connected = told->find(" | connected | ");
        ASSERT_NE(connected, std::string::npos) << *told;
        const std::string own = told->substr(0, connected), next = told->substr(connected + 15);
        if (row.doubt) {
            EXPECT_EQ(own.rfind("IN DOUBT: " + loss, 0), 0u) << own;
            EXPECT_EQ(next.rfind("IN DOUBT: query rejected", 0), 0u) << next;
        } else {
            EXPECT_EQ(own, loss);
            EXPECT_EQ(next, lost) << "no statement of it committed anything";
        }
        db.disconnect();
        qb::pg::test::pump_for(5ms);
    }
}

namespace startup_error_test {

/// What the thread that counts asked of the global allocator: every allocation of this binary is shown to admit() first
/// (qb's qb_test_global_allocation.h), on the thread that makes it -- a backend's thread counts nothing here.
struct Asked {
    std::size_t calls = 0, bytes = 0, largest = 0;
    std::size_t from = 0, below = 0, between = 0; ///< how many asked for `from` bytes or more and less than `below`
    std::size_t sizes[8] = {};                    ///< what the first of them asked for
};
inline thread_local bool  counting = false;
inline thread_local Asked asked;
inline thread_local int   refuse = 0; ///< while counting: how many of the next blocks of that size are refused
inline thread_local int   spare  = 0; ///< after so many of them

/// A 32-byte value for a unit of work to answer.
struct FourWords {
    std::uint64_t a = 0, b = 0, c = 0, d = 0;
};

/// `units` units of work on `db`, one after the other, the body of each one statement and a `T`; how many succeeded.
template <typename T>
qb::io::async::task<int>
units_of_work(qb::pg::tcp::database &db, int units, std::string statement) {
    int ok = 0;
    for (int i = 0; i < units; ++i) {
        auto r = co_await qb::pg::with_transaction(db, [&statement](qb::pg::detail::Transaction &tr) -> qb::io::async::task<T> {
            (void) co_await tr.execute(statement);
            if constexpr (std::is_void_v<T>)
                co_return;
            else
                co_return T{};
        });
        ok += r.ok() ? 1 : 0;
    }
    co_return ok;
}

} // namespace startup_error_test

bool
qb::test::global_allocation::admit(std::size_t bytes) noexcept {
    if (startup_error_test::counting) {
        ++startup_error_test::asked.calls;
        startup_error_test::asked.bytes += bytes;
        if (bytes > startup_error_test::asked.largest)
            startup_error_test::asked.largest = bytes;
        if (bytes >= startup_error_test::asked.from && bytes < startup_error_test::asked.below) {
            startup_error_test::asked.sizes[startup_error_test::asked.between++ % std::size(startup_error_test::asked.sizes)] = bytes;
            if (startup_error_test::spare > 0)
                --startup_error_test::spare;
            else if (startup_error_test::refuse > 0) {
                --startup_error_test::refuse;
                return false;
            }
        }
    }
    return true;
}

// A unit of work takes its frames from the coroutine frame pool, whatever its body answers -- nothing, an int, a 32-byte
// value -- and when it rolls back: once two units have filled the pool's lists and the connection's buffers, no unit asks
// the global allocator for a block larger than the largest frame the pool keeps -- or than the largest its statements
// ask by themselves, the connection's read blocks. A frame past the pool is an aligned ::operator new and its delete at
// every unit: 3.3.0's unit made none, and the frame of `with_transaction` had grown past the pool's 4,096 bytes since
// (Huly QB-1283).
TEST(PgsqlStartupError, AUnitOfWorkTakesItsFramesFromTheFramePool) {
    if (!qb::test::global_allocation::replaced)
        GTEST_SKIP() << "the sanitizer's runtime owns the global allocation functions: nothing can be counted";
    using qb::io::async::detail::CoroutineFrameAllocator;
    constexpr int units = 32;
    TxSession     s;
    const auto    statements = [&s](int n) {
        return qb::io::async::run_sync([](qb::pg::tcp::database &db, int count) -> qb::io::async::task<int> {
            int ok = 0;
            for (int i = 0; i < count; ++i)
                ok += (co_await db.execute(insert(1))).ok() ? 1 : 0;
            co_return ok;
        }(s.db, n));
    };
    ASSERT_EQ(statements(2), 2);
    asked    = {};
    counting = true;
    ASSERT_EQ(statements(units), units);
    counting                  = false;
    const std::size_t bound   = std::max(CoroutineFrameAllocator::kAlign * CoroutineFrameAllocator::kMaxBucket, asked.largest);
    const auto        counted = [&](char const *what, auto &&run, int each) {
        SCOPED_TRACE(what);
        ASSERT_EQ(run(2), 2 * each) << "the premise: the two units that fill the pool's lists";
        asked        = {};
        counting     = true;
        const int ok = run(units);
        counting     = false;
        EXPECT_EQ(ok, units * each) << "the premise: every unit ended as its body did";
        EXPECT_LE(asked.largest, bound) << "a unit asked the global allocator for a block of " << asked.largest
                                        << " bytes: past the largest frame the pool keeps, taken and given back at every unit";
        std::cout << "a unit of work, " << what << ": " << asked.calls / units << " allocations and " << asked.bytes / units
                  << " bytes a unit, the largest block " << asked.largest << " bytes" << std::endl;
    };
    counted("its body answers nothing", [&](int n) { return qb::io::async::run_sync(units_of_work<void>(s.db, n, insert(1))); }, 1);
    counted("its body answers an int", [&](int n) { return qb::io::async::run_sync(units_of_work<int>(s.db, n, insert(1))); }, 1);
    counted("its body answers 32 bytes", [&](int n) { return qb::io::async::run_sync(units_of_work<FourWords>(s.db, n, insert(1))); }, 1);
    counted("its body's statement fails: rolled back", [&](int n) { return qb::io::async::run_sync(units_of_work<void>(s.db, n, kBad)); }, 0);
}

// The text a statement never sent is told -- why, and the server's message -- is made where one hears it, and nowhere
// else: a statement that fails with nothing queued behind it, alone, under another's callback, in a block, in a savepoint
// or in a unit of work, makes no block of the text's size (3.3.0 had no such text; it cost each failed statement three
// allocations and 950 instructions). With one queued behind it, the text is made and heard, octet for octet. The server's
// message is 2,000 bytes long, so that no other block of the operation has the text's size (Huly QB-1283).
TEST(PgsqlStartupError, ATextNoStatementHearsIsNotMade) {
    if (!qb::test::global_allocation::replaced)
        GTEST_SKIP() << "the sanitizer's runtime owns the global allocation functions: nothing can be counted";
    using Tx                  = qb::pg::detail::Transaction;
    const std::string message = std::string(2000, 'm');
#ifdef QB_WITH_LOGGING // the log line of a server's error copies its message, in blocks of the same size: none is written here
    const auto level = nanolog::is_logged(nanolog::log_level_debug) ? nanolog::log_level_debug : qb::io::log::Level::INFO;
    qb::io::log::setLevel(qb::io::log::Level::CRIT);
    const auto logs_again = qb::scope_guard([level] { qb::io::log::setLevel(level); });
#endif
    const auto sizes = [] {
        std::string list;
        for (std::size_t at = 0; at < std::min(asked.between, std::size(asked.sizes)); ++at)
            list += ' ' + std::to_string(asked.sizes[at]);
        return list;
    };
    TxSession s([&message](std::string const &text, int) {
        Wish w;
        if (text.find("BAD_COL") != std::string::npos) {
            w.force_error_code = "42703";
            w.force_error_text = message;
        }
        return w;
    });
    // `run` queues a failing statement on a node of its kind, and behind it one that would succeed when `behind`.
    const auto count = [&](char const *what, bool behind, std::string const &told, auto &&run) {
        SCOPED_TRACE(what);
        int  failed = 0, heard = 0, other = 0;
        auto queue = [&](Tx &node) {
            node.execute(kBad, qb::pg::discard_query, [&](qb::pg::error::db_error const &e) { (message == e.what() ? failed : other) += 1; });
            if (behind)
                node.execute(
                    insert(1), [&](Tx &) { ++other; }, [&](qb::pg::error::db_error const &e) { (told == e.what() ? heard : other) += 1; });
        };
        run(queue); // once uncounted: the connection's buffers have grown
        ASSERT_TRUE(qb::pg::test::pump_until([&] { return failed == 1; }, 5s));
        (void) s.db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await(); // the node has left
        asked       = {};
        asked.from  = message.size() + 50; // past the message's own copies, their headers and their rounding
        asked.below = message.size() + 200;
        counting    = true;
        run(queue);
        const bool ran = qb::pg::test::pump_until([&] { return failed == 2; }, 5s);
        (void) s.db.execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error).await();
        counting = false;
        ASSERT_TRUE(ran);
        EXPECT_EQ(heard, behind ? 2 : 0) << "the statement behind was not told its text";
        EXPECT_EQ(other, 0) << "a callback heard something else";
        if (behind)
            EXPECT_GT(asked.between, 0u) << "the premise: the count sees the text when it is made";
        else
            EXPECT_EQ(asked.between, 0u) << "a text nobody heard was made: blocks of" << sizes();
        std::cout << what << (behind ? ", one behind it: " : ": ") << asked.calls << " allocations, " << asked.between << " of the text's size"
                  << std::endl;
    };
    const std::string under = "not sent: the statement it was queued under had failed -- " + message;
    const std::string block = "not sent: the block it was queued in had failed -- " + message;
    for (const bool behind : {false, true}) {
        if (!behind) // on the connection a statement behind another is its own: sent
            count("a statement alone", false, {}, [&](auto &queue) { queue(s.db); });
        count("under a statement's callback", behind, under,
              [&](auto &queue) { s.db.execute(insert(2), [&queue](Tx &node) { queue(node); }, qb::pg::discard_error); });
        count("in a block", behind, block, [&](auto &queue) { s.db.begin([&queue](Tx &node) { queue(node); }, qb::pg::discard_error); });
        count("in a savepoint", behind, block, [&](auto &queue) {
            s.db.begin([&queue](Tx &tr) { tr.savepoint("sp", [&queue](Tx &node) { queue(node); }, qb::pg::discard_error); },
                       qb::pg::discard_error);
        });
    }
    asked        = {};
    asked.from   = message.size() + 50;
    asked.below  = message.size() + 200;
    counting     = true;
    const int ok = qb::io::async::run_sync(units_of_work<void>(s.db, 2, kBad));
    counting     = false;
    EXPECT_EQ(ok, 0);
    EXPECT_EQ(asked.between, 0u) << "a unit of work whose statement failed made a text nobody heard: blocks of" << sizes();
}

// Nothing is in flight once a session's end has told its queries, whatever threw meanwhile. A COMMIT in flight at the end is
// told its outcome unknown, in a text made there: where the allocation of that text is refused, the statement was left the
// query in flight while the drain told it and destroyed it, and the next look at the connection -- the link's own end,
// after a disconnect() -- failed it a second time through a node that had nothing left: the process died (3.3.0 cleared it
// after the drain). Now the drain tells it as it tells the others, once, and counts it as the sent statement it is
// (3.3.0 too); the connection then takes another session. Three ends: the client's; the peer's; the loss after a FATAL read
// with nothing in flight, the COMMIT sent between the two. Each with the first, the first two and the first eight of those
// texts refused (Huly QB-1283).
TEST(PgsqlStartupError, AQueryInFlightWhoseOutcomeCannotBeBuiltIsToldByTheDrainAndNothingStaysInFlight) {
    if (!qb::test::global_allocation::replaced)
        GTEST_SKIP() << "the sanitizer's runtime owns the global allocation functions: nothing can be refused";
    enum class End { client, peer, after_fatal };
    struct Row {
        char const *name;
        End         end;
        int         refused;
        bool        in_doubt; ///< the text is made at a later try, before the drain
    };
    const auto begun = together({command_complete("BEGIN"), backend_msg('Z', {'T'})});
    for (Row const &row :
         {Row{"a disconnect(), one refused", End::client, 1, true}, Row{"a disconnect(), two refused", End::client, 2, false},
          Row{"a disconnect(), eight refused", End::client, 8, false}, Row{"the peer's end, one refused", End::peer, 1, true},
          Row{"the peer's end, two refused", End::peer, 2, false}, Row{"the peer's end, eight refused", End::peer, 8, false},
          Row{"a loss after a FATAL, one refused", End::after_fatal, 1, false},
          Row{"a loss after a FATAL, eight refused", End::after_fatal, 8, false}}) {
        SCOPED_TRACE(row.name);
        Script script{say(authentication_ok()), say(ready_for_query()), read_query(), say(begun)};
        if (row.end == End::client)
            script.insert(script.end(), {read_query(), read_until_closed()});
        else if (row.end == End::peer)
            script.insert(script.end(), {read_query(), until_released()});
        else
            script.insert(script.end(), {until_released(), say(fatal("57P01", "terminating")), read_query()});
        Backend first({script});
        Backend second(
            {{say(authentication_ok()), say(ready_for_query()), read_query(), say(together({command_complete("SELECT 1"), ready_for_query()})),
              read_until_closed()}});
        ASSERT_TRUE(first.listening() && second.listening());

        qb::pg::tcp::database db;
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
        ASSERT_TRUE(db.execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error).await());
        const std::string        loss = row.end == End::client ? "database disconnected by client" : "database disconnected";
        std::vector<std::string> commit, behind; // what each statement's callbacks and the hook heard
        db.on_query_complete([&](qb::pg::query_info const &q) {
            (q.sql == "COMMIT" ? commit : behind).push_back(q.duration.count() > 0 ? "counted as sent" : "counted as never sent");
        });
        if (row.end == End::after_fatal) {
            first.release();
            ASSERT_TRUE(qb::pg::test::pump_until([&db] { return std::string_view{db.error().what()} == "terminating"; }, 5s));
        }
        const auto before = db.stats();
        db.execute(
            "COMMIT", [&](auto &&...) { commit.emplace_back("ok"); }, [&](qb::pg::error::db_error const &e) { commit.emplace_back(e.what()); });
        db.execute(
            "SELECT 2", [&](auto &&...) { behind.emplace_back("ok"); },
            [&](qb::pg::error::db_error const &e) { behind.emplace_back(e.what()); });
        const std::string doubt = qb::pg::detail::pg_end_in_doubt_error(loss, qb::pg::detail::plain_end::commit_in_doubt).what();
        if (row.end != End::after_fatal) {
            ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.queries() == 2; }, 5s)) << "the premise: the COMMIT is in flight";
        }
        asked       = {};
        asked.from  = doubt.size();                                 // the text's blocks, and no other of a session's end
        asked.below = std::min<std::size_t>(3 * doubt.size(), 512); // libstdc++ asks 512 for an empty std::queue: the drain's own
        refuse      = row.refused;
        counting    = true;
        if (row.end == End::client)
            try {
                db.disconnect();
            } catch (std::bad_alloc const &) { // what the telling threw, thrown again last
            }
        else
            first.release();
        const bool down = qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s);
        counting        = false;
        refuse          = 0;
        ASSERT_TRUE(down);
        EXPECT_GE(asked.between, 1u) << "the premise: a text was asked for, and refused";
        const std::vector<std::string> told{"counted as sent", row.in_doubt ? doubt : loss}, never{"counted as never sent", loss};
        EXPECT_EQ(commit, told);
        EXPECT_EQ(behind, never);
        EXPECT_EQ(db.stats().queries - before.queries, 2u);
        EXPECT_EQ(db.stats().errors - before.errors, 2u);

        db.on_query_complete(nullptr);
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn()))) << db.error().what();
        EXPECT_TRUE(db.execute("SELECT 3", qb::pg::discard_query, qb::pg::discard_error).await());
        db.disconnect();
        EXPECT_TRUE(qb::pg::test::pump_until([&] { return first.ended() && second.ended(); }, 5s));
        EXPECT_EQ(commit.size() + behind.size(), 4u) << "told again";
    }
}

// Whatever allocation of a session's end is refused, each of its statements is told, once, and the next session sends none of
// them. The end told nobody where one was refused before its first callback: the text it tells, made there; the name of a
// setting looked up; on libstdc++ the two blocks of each empty std::queue the drain moved the work into. disconnect() threw
// std::bad_alloc -- the process ended where a callback's return runs the drain --, and the next session sent what had been
// queued on this one, answered ok (3.3.0 too). Here each allocation asked for from the end on is refused in turn, one a
// session: statements on the connection behind a COMMIT in flight, in a block, on a block kept for its ROLLBACK; the client's
// end, the peer's, one inside a statement's callback, one after the server's FATAL. Callbacks alone: a coroutine is told
// through a reply made for it, whose own allocation is another matter (Huly QB-1283).
TEST(PgsqlStartupError, WhateverAllocationASessionsEndIsRefusedItsStatementsAreToldAndNoneIsSentLater) {
    if (!qb::test::global_allocation::replaced)
        GTEST_SKIP() << "the sanitizer's runtime owns the global allocation functions: nothing can be refused";
    enum class End { client, peer, in_a_callback, after_a_fatal };
    enum class Queued { on_the_connection, in_a_block, on_a_kept_block };
    struct Row {
        char const *name;
        End         end;
        Queued      queued;
    };
    using Tx             = qb::pg::detail::Transaction;
    const auto  begun    = together({command_complete("BEGIN"), backend_msg('Z', {'T'})});
    std::string answered = "SFATAL"; // with a DETAIL, a text of its own in the error
    for (std::string const &field : {std::string{"C57P01"}, "M" + kAdminText, "D" + std::string(300, 'd'), std::string{}})
        answered += '\0' + field;
    answered += '\0';
    int refused = 0;
    for (Row const &row :
         {Row{"a disconnect(), a COMMIT in flight", End::client, Queued::on_the_connection},
          Row{"a disconnect(), statements in a block", End::client, Queued::in_a_block},
          Row{"a disconnect(), statements on a kept block", End::client, Queued::on_a_kept_block},
          Row{"the peer's end, a COMMIT in flight", End::peer, Queued::on_the_connection},
          Row{"a disconnect() after the server's FATAL", End::after_a_fatal, Queued::on_the_connection},
          Row{"a disconnect() in a statement's callback", End::in_a_callback, Queued::on_the_connection}}) {
        for (int spared = 0;; ++spared) {
            SCOPED_TRACE(row.name + std::string{", refused after "} + std::to_string(spared));
            Script script{say(authentication_ok()), say(ready_for_query()), read_query(), say(begun), read_query()};
            if (row.end == End::after_a_fatal)
                script.push_back(say(backend_msg('E', {answered.begin(), answered.end()})));
            else if (row.end == End::in_a_callback)
                script.push_back(say(together({command_complete("SELECT 1"), backend_msg('Z', {'T'})})));
            script.push_back(row.end == End::peer ? until_released() : read_until_closed());
            Backend                         first({script});
            startup_error_test::TxResponder second;
            ASSERT_TRUE(first.listening() && second.listening());

            qb::pg::tcp::database db;
            ASSERT_TRUE(qb::io::async::run_sync(db.connect(first.dsn())));
            std::array<int, 3> heard{}; // by each statement: 1 an error, 100 a success
            Tx                *node  = nullptr;
            auto               queue = [&db](Tx &on, char const *sql, int &by) { // an await() of a callback told its end returns at once
                on.execute(
                    sql, [&by](auto &&...) { by += 100; },
                    [&by, &db](qb::pg::error::db_error const &) {
                        ++by;
                        (void) db.await();
                    });
            };
            auto refuse_one = [spared] {
                asked       = {};
                asked.below = ~std::size_t{0};
                spare       = spared;
                refuse      = 1;
                counting    = true;
            };
            if (row.queued == Queued::on_the_connection) {
                ASSERT_TRUE(db.execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error).await());
                if (row.end == End::in_a_callback) {
                    db.execute(
                        "SELECT 0",
                        [&](auto &&...) {
                            ++heard[0];
                            refuse_one();
                            db.disconnect();
                        },
                        qb::pg::discard_error);
                } else
                    queue(db, "COMMIT", heard[0]);
                queue(db, "SELECT 1", heard[1]);
                queue(db, "SELECT 2", heard[2]);
            } else if (row.queued == Queued::in_a_block) {
                db.begin(
                    [&](Tx &tr) {
                        queue(tr, "SELECT 0", heard[0]);
                        queue(tr, "SELECT 1", heard[1]);
                    },
                    qb::pg::discard_error);
                queue(db, "SELECT 2", heard[2]);
            } else {
                db.begin(
                    [&](Tx &tr) {
                        node = &tr;
                        throw std::runtime_error("the callback's own");
                    },
                    qb::pg::discard_error);
                heard[0] = 1;
            }
            if (row.end != End::in_a_callback) {
                ASSERT_TRUE(qb::pg::test::pump_until([&first] { return first.queries() == 2; }, 5s)) << "the premise: one in flight";
                if (node != nullptr) {
                    queue(*node, "SELECT 1", heard[1]);
                    queue(*node, "SELECT 2", heard[2]);
                }
                if (row.end == End::after_a_fatal) {
                    ASSERT_TRUE(qb::pg::test::pump_until([&heard] { return heard[0] == 1; }, 5s)) << "the premise: the FATAL was read";
                }
                refuse_one();
            }
            if (row.end == End::client || row.end == End::after_a_fatal)
                try {
                    db.disconnect();
                } catch (std::bad_alloc const &) { // what a telling threw, thrown again last
                }
            else if (row.end == End::peer)
                first.release();
            const bool down = qb::pg::test::pump_until([&db] { return db.state() == qb::io::connection_state::down; }, 5s);
            counting        = false;
            spare           = 0;
            const bool none = std::exchange(refuse, 0) != 0; // the end asked for no more than those spared
            ASSERT_TRUE(down);
            EXPECT_EQ(heard, (std::array<int, 3>{1, 1, 1})) << "a statement was not told its end, or twice: refused a block of "
                                                            << asked.sizes[static_cast<std::size_t>(spared) % std::size(asked.sizes)];
            ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn()))) << db.error().what();
            EXPECT_TRUE(db.execute("SELECT 3", qb::pg::discard_query, qb::pg::discard_error).await());
            EXPECT_EQ(second.read(), "SELECT 3") << "the next session sent what was queued on the one before";
            db.disconnect();
            EXPECT_TRUE(qb::pg::test::pump_until([&] { return first.ended() && second.ended(); }, 5s));
            if (none) {
                std::cout << row.name << ": " << spared << " allocations, each refused in turn" << std::endl;
                break;
            }
            ++refused;
            ASSERT_LT(spared, 200);
        }
    }
    EXPECT_GT(refused, 0) << "the premise: a session's end asks for something";
}

// The same question where a live session refuses the end of a block lost with an earlier one: the refusal's text is made
// before anything of the session changes. Where its allocation is refused, execute() throws, the statement stays queued,
// and the session goes on: the next call has it refused with its own word, then sends what is behind it. It was left
// waiting for the answer of a statement never sent, every later one with it (Huly QB-1283).
TEST(PgsqlStartupError, ARefusalWhoseTextCannotBeBuiltLeavesTheSessionGoing) {
    if (!qb::test::global_allocation::replaced)
        GTEST_SKIP() << "the sanitizer's runtime owns the global allocation functions: nothing can be refused";
    TxSession   first;
    TxResponder second;
    ASSERT_TRUE(second.listening());
    auto &db = first.db;
    ASSERT_TRUE(db.execute("BEGIN", qb::pg::discard_query, qb::pg::discard_error).await());
    db.disconnect();
    ASSERT_TRUE(qb::io::async::run_sync(db.connect(second.dsn()))) << db.error().what();

    std::vector<std::string> told;
    const auto               run = [&](char const *sql) {
        db.execute(
            sql, [&told](auto &&...) { told.emplace_back("ok"); }, [&told](qb::pg::error::db_error const &e) { told.emplace_back(e.what()); });
    };
    const std::string lost = qb::pg::detail::pg_block_lost_error().what();
    asked                  = {};
    asked.from             = lost.size();
    asked.below            = 3 * lost.size();
    refuse                 = 1;
    counting               = true;
    bool threw             = false;
    try {
        run("COMMIT");
    } catch (std::bad_alloc const &) {
        threw = true;
    }
    counting = false;
    refuse   = 0;
    EXPECT_TRUE(threw) << "the premise: the text was asked for in the call, and refused";
    EXPECT_TRUE(told.empty());
    run("SELECT 1");
    EXPECT_TRUE(qb::pg::test::pump_until([&told] { return told.size() == 2; }, 5s)) << "the session waits for an answer nobody owes it";
    EXPECT_EQ(told, (std::vector<std::string>{lost, "ok"}));
    EXPECT_EQ(second.read(), "SELECT 1") << "the COMMIT is refused, never sent";
    db.disconnect();
    EXPECT_TRUE(qb::pg::test::pump_until([&second] { return second.ended(); }, 5s));
}

namespace startup_error_test {

/// A class a program wrote for 3.3.0 on the connection: these members are its own, the library had none of these names. Each
/// notes that it was called; two give an answer of the program's.
class ProgramDatabase : public qb::pg::tcp::database {
    using Tx = qb::pg::detail::Transaction;

public:
    mutable std::set<std::string> called;
    char const                   *why    = nullptr;
    bool                          queued = false;

    // clang-format off
    void failed_() noexcept { called.insert("failed_"); }
    bool recovers_() const noexcept { called.insert("recovers_"); return false; }
    bool connection_ready_() const noexcept { called.insert("connection_ready_"); return true; }
    std::uint64_t sessions_ended_() const noexcept { called.insert("sessions_ended_"); return 0; }
    std::uint64_t sessions_begun_() const noexcept { called.insert("sessions_begun_"); return 0; }
    std::uint64_t block_ends_() const noexcept { called.insert("block_ends_"); return 0; }
    bool failed_block() const noexcept { called.insert("failed_block"); return false; }
    Tx *closer() const noexcept { called.insert("closer"); return nullptr; }
    void keep(std::unique_ptr<Tx>) noexcept { called.insert("keep"); }
    Tx *kept() const noexcept { called.insert("kept"); return nullptr; }
    qb::pg::detail::drained_query_observer *refusal_observer_() noexcept { called.insert("refusal_observer_"); return nullptr; }
    void keep_found_cause_(qb::pg::error::db_error const &) noexcept { called.insert("keep_found_cause_"); }
    qb::pg::error::db_error const *found_cause_() const noexcept { called.insert("found_cause_"); return nullptr; }
    void forget_found_cause_() noexcept { called.insert("forget_found_cause_"); }
    bool failed_in_call_() const noexcept { called.insert("failed_in_call_"); return false; }
    bool in_failed_transaction() const noexcept { called.insert("in_failed_transaction"); return false; }
    bool last_transaction_failed() const noexcept { called.insert("last_transaction_failed"); return false; }
    void at_its_turn_(bool) { called.insert("at_its_turn_"); }
    void on_block_begin_() noexcept { called.insert("on_block_begin_"); }
    void note_block_begin_(int) noexcept { called.insert("note_block_begin_"); }
    bool block_begin_queued() const noexcept { called.insert("block_begin_queued"); return queued; }
    bool block_owned() const noexcept { called.insert("block_owned"); return false; }
    bool calling_back() const noexcept { called.insert("calling_back"); return false; }
    char const *refuses_await() const noexcept { called.insert("refuses_await"); return why; }
    // clang-format on
};

} // namespace startup_error_test

// A member of the program's own class is never called in place of the library's: a class derived from the connection
// that declares, as it could for 3.3.0, a member of the name and signature of one of the library's hooks. It overrode the
// hook with no diagnostic: with an await(), a statement that fails, a unit of work, a savepoint and an end with work
// queued, 16 of these 24 were called and their answers believed -- a refuses_await() of the program's refused a sound
// statement's await() with its words, a block_begin_queued() of its own refused a unit (Huly QB-1283).
TEST(PgsqlStartupError, AMemberOfTheProgramsClassIsNeverTheLibrarysHook) {
    using Tx = qb::pg::detail::Transaction;
    struct Row {
        char const *name;
        char const *why;
        bool        queued;
    };
    for (Row const &row :
         {Row{"neutral answers", nullptr, false}, Row{"a refuses_await() of the program's", "the program's own words", false},
          Row{"a block_begin_queued() of the program's", nullptr, true}}) {
        SCOPED_TRACE(row.name);
        TxResponder     backend;
        ProgramDatabase db;
        db.why    = row.why;
        db.queued = row.queued;
        ASSERT_TRUE(backend.listening());
        ASSERT_TRUE(qb::io::async::run_sync(db.connect(backend.dsn())));

        auto sound = db.execute(insert(1), qb::pg::discard_query, qb::pg::discard_error).await();
        EXPECT_TRUE(sound) << sound.error().what();
        EXPECT_FALSE(db.execute(kBad, qb::pg::discard_query, qb::pg::discard_error).await());
        const auto unit = qb::io::async::run_sync(qb::pg::with_transaction(db, [](Tx &tr) -> qb::io::async::task<void> {
            const auto reply = co_await tr.execute(insert(2));
            EXPECT_TRUE(reply.ok());
        }));
        EXPECT_TRUE(unit.ok()) << unit.error().what();
        db.begin(
            [](Tx &tr) {
                tr.savepoint("s", [](Tx &inner) { inner.execute(kBad, qb::pg::discard_query, qb::pg::discard_error); }, qb::pg::discard_error);
                tr.execute(insert(3), qb::pg::discard_query, qb::pg::discard_error);
            },
            qb::pg::discard_error);
        (void) db.await();
        EXPECT_EQ(backend.read(),
                  "INSERT INTO T VALUES (1) | INSERT INTO T (BAD_COL) VALUES (99) | BEGIN | INSERT INTO T VALUES (2) | COMMIT | BEGIN | "
                  "SAVEPOINT \"S\" | INSERT INTO T (BAD_COL) VALUES (99) | ROLLBACK TO SAVEPOINT \"S\" | RELEASE SAVEPOINT \"S\" | "
                  "INSERT INTO T VALUES (3) | COMMIT");
        int told = 0;
        db.execute(insert(4), qb::pg::discard_query, [&told](qb::pg::error::db_error const &) { ++told; });
        db.execute(insert(5), qb::pg::discard_query, [&told](qb::pg::error::db_error const &) { ++told; });
        db.disconnect();
        EXPECT_EQ(told, 2);
        EXPECT_EQ(db.called, (std::set<std::string>{})) << "the library called these of the program's";
        EXPECT_TRUE(qb::pg::test::pump_until([&backend] { return backend.ended(); }, 5s));
    }
}
