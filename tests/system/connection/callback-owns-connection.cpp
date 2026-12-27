/**
 * @file callback-owns-connection.cpp
 * @brief A connection kept by nothing but a callback it was given ends after it, and nothing of it is read again
 *        (Huly QB-1351).
 *
 * `db->execute(sql, [db](auto &&...) { ... })` keeps its connection until the answer. When nothing else does, that
 * callback's end is the connection's, and the result is told from inside the connection: the read that brought the
 * answer, the drain of a lost link, `disconnect()`, the call that was refused. Every callback form in each of them; a
 * callback that throws, one that runs the loop, one whose captures can only be copied; the hooks, set, replaced, taken
 * off and replaced from within; the sink and the source of a COPY; and when each of them ends. A sanitizer says whether
 * something read the connection afterwards.
 *
 * A fake backend answers any statement. No daemon.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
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

using namespace std::chrono_literals;
using namespace qb::pg::test::fake;

namespace callback_owns_connection_test {

using bytes    = std::vector<std::uint8_t>;
using database = qb::pg::tcp::database;
using owner    = std::shared_ptr<database>;

/// What the server does with the statement a case is about.
enum class ending { answered, failed, link_lost, unanswered };

void
put_i16(bytes &b, std::uint16_t n) {
    b.push_back(static_cast<std::uint8_t>(n >> 8));
    b.push_back(static_cast<std::uint8_t>(n));
}

void
put_cstr(bytes &b, std::string const &s) {
    b.insert(b.end(), s.begin(), s.end());
    b.push_back(0);
}

/// A PostgreSQL that answers every statement with one row of one integer, and the one that names `target` as told.
class backend {
    qb::io::tcp::listener _listener;
    std::thread           _thread;
    char                  _status = 'I';

    static bytes
    row_description() {
        bytes b;
        put_i16(b, 1);
        put_cstr(b, "n");
        put_i32(b, 0);
        put_i16(b, 0);
        put_i32(b, 23); // int4
        put_i16(b, 4);
        put_i32(b, 0xFFFFFFFFu);
        put_i16(b, 0);
        return backend_msg('T', b);
    }

    static bytes
    row(bool binary) {
        bytes b;
        put_i16(b, 1);
        if (binary) {
            put_i32(b, 4);
            put_i32(b, 7);
        } else {
            put_i32(b, 1);
            b.push_back('7');
        }
        return backend_msg('D', b);
    }

    static bytes
    complete(std::string const &tag) {
        bytes b;
        put_cstr(b, tag);
        return backend_msg('C', b);
    }

    static bytes
    error() {
        bytes b;
        b.push_back('S');
        put_cstr(b, "ERROR");
        b.push_back('C');
        put_cstr(b, "22012");
        b.push_back('M');
        put_cstr(b, "division by zero");
        b.push_back(0);
        return backend_msg('E', b);
    }

    static bytes
    notice() {
        bytes b;
        b.push_back('S');
        put_cstr(b, "NOTICE");
        b.push_back('M');
        put_cstr(b, "noted");
        b.push_back(0);
        return backend_msg('N', b);
    }

    static bytes
    notification() {
        bytes b;
        put_i32(b, 1);
        put_cstr(b, "channel");
        put_cstr(b, "payload");
        return backend_msg('A', b);
    }

    static void
    add(bytes &out, bytes const &m) {
        out.insert(out.end(), m.begin(), m.end());
    }

    /// The answer to a simple query, all of it in one write: one read of the client's brings it.
    bytes
    answer(std::string const &sql) {
        bytes out;
        if (sql.starts_with("BEGIN"))
            _status = 'T', add(out, complete("BEGIN"));
        else if (sql.starts_with("COMMIT"))
            _status = 'I', add(out, complete("COMMIT"));
        else if (sql.starts_with("ROLLBACK") && sql.find("TO") == std::string::npos)
            _status = 'I', add(out, complete("ROLLBACK"));
        else if (sql.starts_with("COPY") && sql.find("FROM STDIN") != std::string::npos)
            return backend_msg('G', {0, 0, 0}); // CopyInResponse: the rest once the client's data has ended
        else if (sql.starts_with("COPY"))
            add(out, backend_msg('H', {0, 0, 0})), add(out, backend_msg('d', {'7', '\n'})), add(out, backend_msg('c', {})),
                add(out, complete("COPY 1"));
        else if (sql.starts_with("NOTICE"))
            add(out, notice()), add(out, complete("NOTICE"));
        else if (sql.starts_with("SELECT"))
            add(out, row_description()), add(out, row(false)), add(out, complete("SELECT 1"));
        else
            add(out, complete(sql.substr(0, sql.find(' '))));
        return out;
    }

    void
    serve(ending how, std::string const &target) {
        qb::io::tcp::socket s;
        bytes               body;
        bytes               ok;
        put_i32(ok, 0);
        if (qb::io::socket::handle_read_ready(_listener.native_handle(), 5s) <= 0 || _listener.accept(s) != qb::io::SocketStatus::Done
            || !read_startup(s, body) || !send_all(s, backend_msg('R', ok)) || !send_all(s, backend_msg('Z', {'I'})))
            return;
        bytes out;
        bool  failing = false;
        while (true) {
            std::uint8_t header[5];
            if (!recv_exact(s, header, 5, 20s))
                break;
            body.assign(get_i32(header + 1) - 4, 0);
            if (!body.empty() && !recv_exact(s, body.data(), body.size()))
                break;
            const std::string text(body.begin(), body.end());
            const char        tag = static_cast<char>(header[0]);
            if (tag == 'X')
                break;
            if (!target.empty() && (tag == 'Q' || tag == 'P' || tag == 'B') && text.find(target) != std::string::npos) {
                if (how == ending::link_lost)
                    break;
                if (how == ending::unanswered)
                    continue;
                if (how == ending::failed && !failing) {
                    failing = true;
                    add(out, error());
                    _status = _status == 'T' ? 'E' : _status;
                }
            }
            if (!failing) {
                if (tag == 'Q')
                    add(out, answer(text));
                else if (tag == 'P')
                    add(out, backend_msg('1', {}));
                else if (tag == 'D')
                    add(out, backend_msg('t', {0, 0})), add(out, row_description());
                else if (tag == 'B')
                    add(out, backend_msg('2', {}));
                else if (tag == 'E')
                    add(out, row(true)), add(out, complete("SELECT 1"));
                else if (tag == 'C')
                    add(out, backend_msg('3', {}));
                else if (tag == 'c')
                    add(out, complete("COPY 1"));
                else if (tag == 'f')
                    add(out, error());
                if (tag == 'Q' && text.starts_with("LISTEN"))
                    add(out, notification());
            }
            if (tag == 'Q' && !out.empty() && out[0] == 'G') {
                if (!send_all(s, std::exchange(out, {})))
                    break;
            } else if (tag == 'Q' || tag == 'S' || tag == 'c' || tag == 'f') {
                failing = false;
                add(out, backend_msg('Z', {static_cast<std::uint8_t>(_status)}));
                if (!send_all(s, std::exchange(out, {})))
                    break;
            }
        }
        s.close();
    }

public:
    explicit backend(ending how = ending::answered, std::string target = {}) {
        qb::io::async::init();
        if (_listener.listen_v4(0, "127.0.0.1") == qb::io::SocketStatus::Done)
            _thread = std::thread([this, how, target = std::move(target)] { serve(how, target); });
    }
    ~backend() {
        if (_thread.joinable())
            _thread.join();
        _listener.disconnect();
        qb::io::async::listener::current.clear();
    }

    template <typename Database = database>
    [[nodiscard]] std::shared_ptr<Database>
    connect(std::shared_ptr<Database> db = std::make_shared<Database>()) const {
        return static_cast<bool>(qb::io::async::run_sync(db->connect(dsn()))) ? db : nullptr;
    }
    [[nodiscard]] std::string
    dsn() const {
        return "tcp://test:test@127.0.0.1:" + std::to_string(_listener.local_endpoint().port()) + "[test]";
    }
};

/// Runs the loop until `done()`, five seconds at most.
template <typename Done>
bool
pump(Done done) {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (!done() && std::chrono::steady_clock::now() < until) {
        qb::io::async::run(EVRUN_NOWAIT); // a pass that waits would wait on: a coroutine of it may have ended the connection
        std::this_thread::sleep_for(50us);
    }
    return done();
}

/// How many times the callbacks of a case ran: the two it is about, and those that keep nothing.
struct told {
    int success = 0;
    int error   = 0;
    int other   = 0;

    [[nodiscard]] int
    all() const noexcept {
        return success + error + other;
    }
};

/// A callback that keeps the connection. A capture that is const can only be copied, never moved from.
template <typename Kept>
[[nodiscard]] auto
keeping(owner db, int &calls, std::function<void()> then = {}) {
    Kept kept = std::move(db);
    return [kept = std::conditional_t<std::is_const_v<Kept>, Kept &, Kept &&>(kept), &calls, then = std::move(then)](auto &&...) {
        ++calls;
        if (then)
            then();
    };
}
[[nodiscard]] auto
counting(int &calls) {
    return [&calls](auto &&...) {
        ++calls;
    };
}

/// A call form: the connection by its address, for the owner goes into the callbacks, whole.
struct form {
    char const                                                           *name;
    std::function<void(database *, owner, told &, std::function<void()>)> call;
};

/// Every form that takes callbacks. Both keep the connection: the last one to end is the last to keep it.
template <typename Kept = owner>
[[nodiscard]] std::vector<form>
forms() {
    static const auto file = [] {
        auto path =
            std::filesystem::temp_directory_path()
            / ("qbm-pgsql-callback-owns-connection-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".sql");
        std::ofstream(path) << "SELECT 1 -- target";
        return path;
    }();
    using qb::pg::params;
    using qb::pg::type_oid_sequence;
#define FORM(NAME, ...)                                                                           \
    form {                                                                                        \
        NAME, [](database *db, owner own, [[maybe_unused]] told &t, std::function<void()> then) { \
            [[maybe_unused]] auto ok = keeping<Kept>(own, t.success, then);                       \
            [[maybe_unused]] auto ko = keeping<Kept>(std::move(own), t.error, then);              \
            __VA_ARGS__;                                                                          \
        }                                                                                         \
    }
    return {
        FORM("execute", (void) db->execute("SELECT 1 -- target", std::move(ok), std::move(ko))),
        FORM("execute, no result", (void) db->execute(
                                       "UPDATE target", [ok = std::move(ok)](qb::pg::transaction &) { ok(); }, std::move(ko))),
        FORM("execute with parameters", (void) db->execute("named", params{std::string("target")}, std::move(ok), std::move(ko))),
        FORM("execute_file", (void) db->execute_file(file, std::move(ok), std::move(ko))),
        FORM("prepare", (void) db->prepare("p1", "SELECT target", type_oid_sequence{}, std::move(ok), std::move(ko))),
        FORM("prepare_file", (void) db->prepare_file("p2", file, type_oid_sequence{}, std::move(ok), std::move(ko))),
        FORM("begin", (void) db->begin(std::move(ok), std::move(ko))),
        FORM("savepoint", (void) db->savepoint("target", std::move(ok), std::move(ko))),
        FORM("notify", (void) db->notify("target", "payload", std::move(ok), std::move(ko))),
        FORM("notify, no payload", (void) db->notify("target", std::move(ok), std::move(ko))),
        FORM("listen", (void) db->listen("target", std::move(ok), std::move(ko))),
        FORM("unlisten", (void) db->unlisten("target", std::move(ok), std::move(ko))),
        FORM("unlisten_all", (void) db->unlisten_all(std::move(ok), std::move(ko))),
        FORM("then", (void) db->execute("SELECT 1 -- target", counting(t.other), counting(t.other)).then(std::move(ok))),
        FORM("success", (void) db->execute("SELECT 1 -- target", counting(t.other), counting(t.other)).success(std::move(ok))),
        FORM("error", (void) db->execute("SELECT 1 -- target", counting(t.other), counting(t.other)).error(std::move(ko))),
    };
#undef FORM
}

/// The statement "execute with parameters" names.
[[nodiscard]] bool
prepare_named(database &db) {
    return static_cast<bool>(db.prepare("named", "SELECT $1", {}, qb::pg::discard_prepare, qb::pg::discard_error).await());
}

/// The connection is kept by the callbacks alone, and ends with the last of them.
void
ends_with_its_callback(form const &f, ending how, std::function<void()> then = {}) {
    SCOPED_TRACE(f.name);
    backend server{how, "target"};
    auto    db = server.connect();
    ASSERT_TRUE(db);
    ASSERT_TRUE(prepare_named(*db));
    const std::weak_ptr<database> seen = db;
    told                          t;
    auto *const                   raw = db.get();
    f.call(raw, std::move(db), t, std::move(then));
    EXPECT_TRUE(pump([&] { return seen.expired(); }));
    EXPECT_GT(t.all(), 0);
}

/// Writes its name in a list as it ends.
[[nodiscard]] std::shared_ptr<void>
last_word(std::vector<std::string> &said, std::string name) {
    return {nullptr, [&said, name = std::move(name)](void *) { said.push_back(name); }};
}

} // namespace callback_owns_connection_test

using namespace callback_owns_connection_test;

TEST(CallbackOwnsConnection, AnsweredByTheServer) {
    for (auto const &f : forms())
        ends_with_its_callback(f, ending::answered);
}

TEST(CallbackOwnsConnection, FailedByTheServer) {
    for (auto const &f : forms())
        ends_with_its_callback(f, ending::failed);
}

TEST(CallbackOwnsConnection, LostWithItsLink) {
    for (auto const &f : forms())
        ends_with_its_callback(f, ending::link_lost);
}

TEST(CallbackOwnsConnection, CapturesThatAreCopied) {
    for (auto const how : {ending::answered, ending::failed, ending::link_lost})
        for (auto const &f : forms<owner const>())
            ends_with_its_callback(f, how);
}

TEST(CallbackOwnsConnection, CallbackThatThrows) {
    for (auto const how : {ending::answered, ending::failed, ending::link_lost})
        for (auto const &f : forms())
            ends_with_its_callback(f, how, [] { throw std::runtime_error("the callback's own"); });
}

TEST(CallbackOwnsConnection, CallbackThatRunsTheLoop) {
    for (auto const how : {ending::answered, ending::failed, ending::link_lost})
        for (auto const &f : forms())
            ends_with_its_callback(f, how, [] {
                for (int turn = 0; turn < 3; ++turn)
                    qb::io::async::run(EVRUN_NOWAIT);
            });
}

/// `disconnect()` tells what was in flight: it is the last call made on the connection, which has gone when it returns.
TEST(CallbackOwnsConnection, EndedByDisconnect) {
    for (auto const &f : forms()) {
        SCOPED_TRACE(f.name);
        backend server{ending::unanswered, "target"};
        auto    db = server.connect();
        ASSERT_TRUE(db);
        ASSERT_TRUE(prepare_named(*db));
        const std::weak_ptr<database> seen = db;
        told                          t;
        auto *const                   raw = db.get();
        f.call(raw, std::move(db), t, {});
        ASSERT_FALSE(seen.expired());
        raw->disconnect();
        EXPECT_TRUE(seen.expired());
        EXPECT_GT(t.all(), 0);
    }
}

/// A call refused at once tells its error callback from inside it, and is over with it.
TEST(CallbackOwnsConnection, RefusedByTheCall) {
    qb::io::async::init();
    for (auto const &f : forms()) {
        SCOPED_TRACE(f.name);
        const std::string_view name{f.name};
        if (name == "then" || name == "success" || name == "error")
            continue; // chained on a call that was refused: the connection is still read
        auto                          db   = std::make_shared<database>();
        const std::weak_ptr<database> seen = db;
        told                          t;
        auto *const                   raw = db.get();
        f.call(raw, std::move(db), t, {});
        EXPECT_TRUE(seen.expired());
        EXPECT_EQ(t.error, 1);
        EXPECT_EQ(t.success, 0);
    }
}

/// The same on a ready connection, by a statement it does not know. What that callback throws leaves the call, once that
/// call took its statement back from the connection: the connection ends as the exception leaves.
TEST(CallbackOwnsConnection, RefusedByTheCallOfAReadyConnection) {
    for (const bool thrown : {false, true}) {
        SCOPED_TRACE(thrown ? "thrown" : "returned");
        backend                       server;
        auto                          db   = server.connect();
        const std::weak_ptr<database> seen = db;
        told                          t;
        auto *const                   raw = db.get();
        ASSERT_NE(raw, nullptr);
        auto call = [&] {
            (void) raw->execute("unknown", qb::pg::params{1}, qb::pg::discard_query, keeping<owner>(std::move(db), t.error, [thrown] {
                                    if (thrown)
                                        throw std::runtime_error("the callback's own");
                                }));
        };
        if (thrown) {
            EXPECT_THROW(call(), std::runtime_error);
        } else {
            call();
        }
        EXPECT_TRUE(seen.expired());
        EXPECT_EQ(t.error, 1);
    }
}

/// `await()` on a connection that went with the callback it waited for reads nothing of it, and says it failed.
TEST(CallbackOwnsConnection, AwaitedToItsEnd) {
    backend                       server;
    auto                          db   = server.connect();
    const std::weak_ptr<database> seen = db;
    told                          t;
    auto *const                   raw = db.get();
    ASSERT_NE(raw, nullptr);
    EXPECT_FALSE(static_cast<bool>(raw->execute("SELECT 1", keeping<owner>(std::move(db), t.success), qb::pg::discard_error).await()));
    EXPECT_EQ(t.success, 1);
    EXPECT_TRUE(seen.expired());
}

// Owning is one thing: a callback that destroys its connection directly frees it under the call that runs the callback, and a
// Debug build says so (Huly QB-1363): under a call of the application's, and under the connection's own read. std::exit() from
// the callback is legal, the connection in static storage.
TEST(CallbackOwnsConnectionDeathTest, DestroyedDirectlyStopsADebugBuildAndExitDoesNot) {
    GTEST_FLAG_SET(death_test_style, "threadsafe"); // each child runs the case from its beginning: its own server, its own loop
    qb::io::async::init();
    auto db = std::make_unique<database>();
#ifndef NDEBUG
    EXPECT_DEATH((void) db->execute("SELECT 1", [](auto &&...) {}, [&db](auto &&...) { db.reset(); }), "destroyed by its own callback");
    EXPECT_DEATH(
        {
            backend server;
            auto    kept = server.connect();
            (void) kept->execute("SELECT 1", [&kept](auto &&...) { kept.reset(); }, qb::pg::discard_error);
            (void) pump([&kept] { return kept == nullptr; });
        },
        "destroyed by its own callback");
#endif
    EXPECT_EXIT(
        {
            static auto kept = std::move(db);
            (void) kept->execute("SELECT 1", [](auto &&...) {}, [](auto &&...) { std::exit(0); });
        },
        ::testing::ExitedWithCode(0), "");
}

/// When a callback ends: after the pass's other handlers, in the order they were told, before what `defer()` queued -- and
/// inside the call that tells it when that is the application's own.
TEST(CallbackOwnsConnection, OrderOfTheEnds) {
    backend                  server;
    auto                     db = server.connect();
    std::vector<std::string> said;
    ASSERT_TRUE(db);
    auto statement = [&](std::string name) {
        (void) db->execute(
            "SELECT 1",
            [&said, name, last = last_word(said, name + " ended")](auto &&...) {
                said.push_back(name);
                qb::io::async::defer([&said, name] { said.push_back(name + " deferred"); });
            },
            qb::pg::discard_error);
    };
    statement("a");
    ASSERT_TRUE(pump([&] { return said.size() == 3; }));
    EXPECT_EQ(said, (std::vector<std::string>{"a", "a ended", "a deferred"}));
    said.clear();
    // await() returns once the callback has ended.
    auto kept = last_word(said, "b ended");
    EXPECT_TRUE(static_cast<bool>(
        db->execute("SELECT 1", [&said, kept = std::move(kept)](auto &&...) { said.push_back("b"); }, qb::pg::discard_error).await()));
    EXPECT_EQ(said, (std::vector<std::string>{"b", "b ended"}));
    said.clear();
    db->disconnect();
    (void) db->execute("SELECT 1", qb::pg::discard_query, [&said, last = last_word(said, "c ended")](auto &&...) { said.push_back("c"); });
    EXPECT_EQ(said, (std::vector<std::string>{"c", "c ended"}));
}

/// A callback that waits to end does so in the loop, never in a call the application makes meanwhile: what makes that call,
/// another handler of the same pass, goes on with the connection.
TEST(CallbackOwnsConnection, NotEndedByAnotherCall) {
    backend                       server;
    auto                          db   = server.connect();
    const std::weak_ptr<database> seen = db;
    auto *const                   raw  = db.get();
    ASSERT_NE(raw, nullptr);
    bool usable  = false;
    auto handler = [&] {
        (void) raw->execute("SELECT 2", qb::pg::discard_query, qb::pg::discard_error);
        usable = raw->is_connected();
    };
    struct behind_the_read {
        decltype(handler) &run;
        void
        on(ev::timer &, int) {
            run();
        }
    } behind{handler};
    ev::timer pass{qb::io::async::listener::current.loop()};
    pass.set<behind_the_read, &behind_the_read::on>(&behind);
    (void) raw->execute("SELECT 1", [db = std::move(db), &pass](auto &&...) { pass.feed_event(EV_CUSTOM); }, qb::pg::discard_error);
    EXPECT_TRUE(pump([&] { return seen.expired(); }));
    EXPECT_TRUE(usable);
}

namespace callback_owns_connection_test {

/// Every hook, by what sets it. `last` is what the hook captured.
template <typename Database>
struct hook {
    char const                                                    *name;
    std::function<void(Database &, std::shared_ptr<void> const &)> set;
    std::function<void(Database &)>                                take_off;
};

template <typename Database>
[[nodiscard]] std::vector<hook<Database>>
hooks() {
    using ref  = Database &;
    using last = std::shared_ptr<void> const &;
    return {
        {"on_connected", [](ref db, last l) { db.on_connected([l] {}); }, [](ref db) { db.on_connected({}); }},
        {"on_disconnected", [](ref db, last l) { db.on_disconnected([l](auto) {}); }, [](ref db) { db.on_disconnected({}); }},
        {"on_down", [](ref db, last l) { db.on_down([l](auto) {}); }, [](ref db) { db.on_down({}); }},
        {"on_notice", [](ref db, last l) { db.on_notice([l](auto const &) {}); }, [](ref db) { db.on_notice({}); }},
        {"on_query_complete", [](ref db, last l) { db.on_query_complete([l](auto const &) {}); }, [](ref db) { db.on_query_complete({}); }},
        {"set_handshake",
         [](ref db, last l) { db.set_handshake([l](qb::pg::handshake_session) -> qb::io::async::task<bool> { co_return true; }); },
         [](ref db) { db.set_handshake({}); }},
        {"enable_auto_reconnect",
         [](ref db, last l) {
             qb::io::reconnect_policy policy;
             policy.on_retry = [l](int, auto) {
             };
             db.enable_auto_reconnect(std::move(policy));
         },
         [](ref db) { db.disable_auto_reconnect(); }},
    };
}

} // namespace callback_owns_connection_test

/// A hook taken off or replaced ends with the call that does it, its last step.
TEST(CallbackOwnsConnection, HookReplaced) {
    qb::io::async::init();
    for (auto const &h : hooks<database>())
        for (const bool replaced : {false, true}) {
            SCOPED_TRACE(h.name);
            auto                          db   = std::make_shared<database>();
            const std::weak_ptr<database> seen = db;
            auto *const                   raw  = db.get();
            h.set(*raw, std::move(db));
            ASSERT_FALSE(seen.expired());
            if (replaced)
                h.set(*raw, nullptr);
            else
                h.take_off(*raw);
            EXPECT_TRUE(seen.expired());
        }
}

/// Every hook replaced twice from a callback of the connection: they end once it is over, never under it.
TEST(CallbackOwnsConnection, HookReplacedUnderACallback) {
    for (auto const &h : hooks<database>()) {
        SCOPED_TRACE(h.name);
        backend server;
        auto    db = server.connect();
        ASSERT_TRUE(db);
        const std::weak_ptr<database> seen   = db;
        auto *const                   raw    = db.get();
        bool                          called = false;
        std::vector<std::string>      said;
        h.set(*raw, last_word(said, "first"));
        (void) raw->execute(
            "SELECT 1",
            [&, raw](auto &&...) {
                h.set(*raw, std::move(db));
                h.take_off(*raw);
                called = true;
                EXPECT_TRUE(said.empty());
                EXPECT_FALSE(seen.expired());
            },
            qb::pg::discard_error);
        EXPECT_TRUE(pump([&] { return seen.expired(); }));
        EXPECT_TRUE(called);
        EXPECT_EQ(said.size(), 1u);
    }
}

namespace callback_owns_connection_test {

/// How far the case below has gone.
struct handshake_steps {
    bool begun    = false; ///< the hook runs
    bool replaced = false; ///< the connection has let go of it: the copy that runs is the last to keep the connection
    bool told     = false; ///< the server's notice is being told
    bool ended    = false; ///< the hook has returned
};

qb::io::async::task<void>
asks_for_a_notice(qb::pg::handshake_session hs, handshake_steps &at) {
    while (!at.replaced)
        co_await qb::io::async::sleep(1ms);
    (void) co_await hs.execute("NOTICE");
}

qb::io::async::task<bool>
waits_for_the_notice(qb::pg::handshake_session &hs, handshake_steps &at) {
    at.begun = true;
    qb::io::async::coro_scheduler().spawn(asks_for_a_notice(hs, at));
    while (!at.told)
        co_await qb::io::async::sleep(1ms);
    at.ended = true;
    co_return true;
}

qb::io::async::task<void>
connects(database &db, std::string dsn) {
    (void) co_await db.connect(dsn);
}

} // namespace callback_owns_connection_test

/// The handshake runs a copy of its hook. Replaced meanwhile, that copy is the last; it ends under a callback that runs the
/// loop, and the connection once the read below has returned.
TEST(CallbackOwnsConnection, HandshakeHookThatEndsUnderACallback) {
    backend                       server;
    auto                          db   = std::make_shared<database>();
    const std::weak_ptr<database> seen = db;
    auto *const                   raw  = db.get();
    handshake_steps               at;
    raw->on_notice([&](auto const &) {
        at.told = true;
        EXPECT_TRUE(pump([&] { return at.ended; }));
        for (int pass = 0; pass < 3; ++pass)
            qb::io::async::run(EVRUN_NOWAIT); // the hook's coroutine is gone, and its copy with it
        EXPECT_FALSE(seen.expired());
    });
    raw->set_handshake([db = std::move(db), &at](qb::pg::handshake_session &hs) { return waits_for_the_notice(hs, at); });
    qb::io::async::coro_scheduler().spawn(connects(*raw, server.dsn()));
    ASSERT_TRUE(pump([&] { return at.begun; }));
    raw->set_handshake({});
    at.replaced = true;
    EXPECT_FALSE(seen.expired());
    EXPECT_TRUE(pump([&] { return seen.expired(); }));
    EXPECT_TRUE(at.ended);
}

/// A hook that takes itself off while it runs is held until it has returned, and the call that ran it is over.
TEST(CallbackOwnsConnection, HookThatTakesItselfOff) {
    {
        SCOPED_TRACE("on_notice");
        backend                       server;
        auto                          db   = server.connect();
        const std::weak_ptr<database> seen = db;
        auto *const                   raw  = db.get();
        ASSERT_NE(raw, nullptr);
        int calls = 0;
        raw->on_notice([db = std::move(db), &calls](auto const &) {
            db->on_notice({});
            ++calls;
            EXPECT_TRUE(db->is_connected());
        });
        (void) raw->execute("NOTICE", qb::pg::discard_query, qb::pg::discard_error);
        EXPECT_TRUE(pump([&] { return seen.expired(); }));
        EXPECT_EQ(calls, 1);
    }
    {
        SCOPED_TRACE("on_query_complete");
        backend                       server;
        auto                          db   = server.connect();
        const std::weak_ptr<database> seen = db;
        auto *const                   raw  = db.get();
        ASSERT_NE(raw, nullptr);
        int calls = 0;
        raw->on_query_complete([db = std::move(db), &calls](auto const &) {
            db->on_query_complete({});
            ++calls;
            EXPECT_TRUE(db->is_connected());
        });
        (void) raw->execute("SELECT 1", qb::pg::discard_query, qb::pg::discard_error);
        EXPECT_TRUE(pump([&] { return seen.expired(); }));
        EXPECT_EQ(calls, 1);
    }
    {
        SCOPED_TRACE("on_incoming_notify");
        backend                       server;
        auto                          db   = server.connect();
        const std::weak_ptr<database> seen = db;
        auto *const                   raw  = db.get();
        ASSERT_NE(raw, nullptr);
        int calls = 0;
        raw->on_incoming_notify([db = std::move(db), &calls](auto &&) {
            db->on_incoming_notify({});
            ++calls;
            EXPECT_TRUE(db->is_connected());
        });
        (void) raw->listen("channel", qb::pg::discard_query, qb::pg::discard_error);
        EXPECT_TRUE(pump([&] { return seen.expired(); }));
        EXPECT_EQ(calls, 1);
    }
    for (const bool down : {false, true}) {
        SCOPED_TRACE(down ? "on_down" : "on_disconnected");
        backend                       server{ending::link_lost, "target"};
        auto                          db   = server.connect();
        const std::weak_ptr<database> seen = db;
        auto *const                   raw  = db.get();
        ASSERT_NE(raw, nullptr);
        int  calls = 0;
        auto once  = [db = std::move(db), &calls, down](auto) {
            if (down)
                db->on_down({});
            else
                db->on_disconnected({});
            ++calls;
            EXPECT_FALSE(db->is_connected());
        };
        if (down)
            raw->on_down(std::move(once));
        else
            raw->on_disconnected(std::move(once));
        (void) raw->execute("SELECT 1 -- target", qb::pg::discard_query, qb::pg::discard_error);
        EXPECT_TRUE(pump([&] { return seen.expired(); }));
        EXPECT_EQ(calls, 1);
    }
    {
        SCOPED_TRACE("on_connected");
        backend                       server;
        auto                          db    = std::make_shared<database>();
        const std::weak_ptr<database> seen  = db;
        int                           calls = 0;
        db->on_connected([db, &calls] {
            db->on_connected({});
            ++calls;
            EXPECT_TRUE(db->is_connected());
        });
        (void) qb::io::async::run_sync(db->connect(server.dsn()));
        EXPECT_EQ(calls, 1);
        EXPECT_FALSE(seen.expired());
        db.reset();
        EXPECT_TRUE(pump([&] { return seen.expired(); }));
    }
}

/// The callbacks of the notification consumers, taken off by themselves and from outside.
TEST(CallbackOwnsConnection, NotifyConsumer) {
    using consumer = qb::pg::tcp::notify_cb_consumer;
    backend                       server;
    auto                          db   = server.connect(std::make_shared<consumer>());
    const std::weak_ptr<consumer> seen = db;
    auto *const                   raw  = db.get();
    ASSERT_NE(raw, nullptr);
    std::vector<std::string> said;
    raw->on_gap([last = last_word(said, "gap")](auto) {});
    raw->on_gap({});
    EXPECT_EQ(said, std::vector<std::string>{"gap"});
    int calls = 0;
    raw->on_notify([db = std::move(db), &calls](auto &&) {
        db->on_notify({});
        ++calls;
        EXPECT_TRUE(db->is_connected());
    });
    (void) raw->listen("channel", qb::pg::discard_query, qb::pg::discard_error);
    EXPECT_TRUE(pump([&] { return seen.expired(); }));
    EXPECT_EQ(calls, 1);

    using stream = qb::pg::tcp::notify_co_consumer;
    auto other   = std::make_shared<stream>();
    said.clear();
    other->on_notify([last = last_word(said, "notify")](auto &&) {}).on_notify_dropped([last = last_word(said, "dropped")](auto &&) {});
    other->on_notify({}).on_notify_dropped({});
    EXPECT_EQ(said, (std::vector<std::string>{"notify", "dropped"}));
}

/// The sink and the source of a COPY end with the coroutine that awaits it: once it is over, or once the read that
/// destroyed it under one of them is.
TEST(CallbackOwnsConnection, Copy) {
    for (const bool out : {true, false}) {
        SCOPED_TRACE(out ? "copy_out" : "copy_in");
        backend                       server;
        auto                          db   = server.connect();
        const std::weak_ptr<database> seen = db;
        auto *const                   raw  = db.get();
        ASSERT_NE(raw, nullptr);
        int calls = 0;
        if (out)
            qb::io::async::coro_scheduler().spawn([](database *of, owner kept, int &n) -> qb::io::async::task<void> {
                (void) co_await of->copy_out("COPY t TO STDOUT", [kept = std::move(kept), &n](std::string_view) { ++n; });
            }(raw, std::move(db), calls));
        else
            qb::io::async::coro_scheduler().spawn([](database *of, owner kept, int &n) -> qb::io::async::task<void> {
                (void) co_await of->copy_in("COPY t FROM STDIN", [kept = std::move(kept), &n]() -> std::optional<std::string> {
                    return n++ ? std::nullopt : std::optional<std::string>{"7\n"};
                });
            }(raw, std::move(db), calls));
        EXPECT_TRUE(pump([&] { return seen.expired(); }));
        EXPECT_GT(calls, 0);
    }
    for (const bool out : {true, false}) {
        SCOPED_TRACE(out ? "copy_out, its coroutine destroyed by the sink" : "copy_in, its coroutine destroyed by the source");
        backend                       server;
        auto                          db   = server.connect();
        const std::weak_ptr<database> seen = db;
        auto *const                   raw  = db.get();
        ASSERT_NE(raw, nullptr);
        int                     calls = 0;
        std::coroutine_handle<> running;
        auto                    destroy = [&running] {
            qb::io::async::coro_scheduler().cancel_spawned(std::exchange(running, {}));
        };
        if (out)
            running = qb::io::async::coro_scheduler().spawn_tracked(
                [](database *of, owner kept, int &n, std::function<void()> end) -> qb::io::async::task<void> {
                    (void) co_await of->copy_out("COPY t TO STDOUT", [kept = std::move(kept), &n, end = std::move(end)](std::string_view) {
                        ++n;
                        end();
                        EXPECT_TRUE(kept->is_connected());
                    });
                }(raw, std::move(db), calls, destroy));
        else
            running = qb::io::async::coro_scheduler().spawn_tracked(
                [](database *of, owner kept, int &n, std::function<void()> end) -> qb::io::async::task<void> {
                    (void) co_await of->copy_in("COPY t FROM STDIN",
                                                [kept = std::move(kept), &n, end = std::move(end)]() -> std::optional<std::string> {
                                                    ++n;
                                                    end();
                                                    EXPECT_TRUE(kept->is_connected());
                                                    return "7\n";
                                                });
                }(raw, std::move(db), calls, destroy));
        EXPECT_TRUE(pump([&] { return seen.expired(); }));
        EXPECT_EQ(calls, 1);
    }
}
