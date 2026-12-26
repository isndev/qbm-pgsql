/**
 * @file unsendable-text.cpp
 * @brief A text that holds a null byte, where the protocol ends a text with one, fails its own operation and nothing of
 *        it is sent (Huly QB-1284).
 *
 * A fake backend records every frame it is sent and answers each as a server that finds nothing wrong would: what the
 * client refused is what is missing from its record, and what follows on the same session shows it goes on.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (the "License").
 */

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/async/coroutine/utils.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>

#include <qbm/pgsql/pgsql.h>

#include "../../shared/pg_fake_backend.h"

using namespace std::chrono_literals;
using namespace qb::pg::test::fake;

namespace unsendable_text_test {

using bytes = std::vector<std::uint8_t>;

/// @p text with a null byte in the place of its first '#'.
[[nodiscard]] std::string
with_null(std::string text) {
    text[text.find('#')] = '\0';
    return text;
}

[[nodiscard]] bytes
text_body(std::string const &text) {
    bytes b(text.begin(), text.end());
    b.push_back(0);
    return b;
}

/// The peer: one session, every frame recorded as "<tag> <first text>".
class backend {
public:
    std::vector<std::string> frames;
    bool                     connected = false;
    bool                     asks_password{false};

    void
    serve(qb::io::tcp::listener &listener, qb::duration patience) {
        qb::io::tcp::socket session;
        if (qb::io::socket::handle_read_ready(listener.native_handle(), patience) <= 0
            || listener.accept(session) != qb::io::SocketStatus::Done)
            return;
        connected = true;
        bytes startup;
        if (!read_startup(session, startup))
            return;
        bytes request;
        put_i32(request, asks_password ? 3 : 0); // AuthenticationCleartextPassword, or AuthenticationOk
        send(session, 'R', request);
        if (!asks_password)
            send(session, 'Z', {'I'});
        char status = 'I';
        for (;;) {
            std::uint8_t header[5];
            if (!recv_exact(session, header, sizeof header))
                break;
            bytes body(get_i32(header + 1) - 4);
            if (!recv_exact(session, body.data(), body.size()))
                break;
            const char        tag = static_cast<char>(header[0]);
            const std::string text(body.begin() + (tag == 'D' || tag == 'C' ? 1 : 0), std::find(body.begin(), body.end(), 0));
            if (tag != 'S' && tag != 'X')
                frames.push_back(std::string{tag} + ' ' + text);
            switch (tag) {
                case 'Q':
                    if (text.starts_with("BEGIN"))
                        status = 'T';
                    else if (text == "rollback")
                        status = 'I';
                    send(session, 'C', text_body(text.substr(0, text.find(' '))));
                    [[fallthrough]];
                case 'S':
                    send(session, 'Z', {static_cast<std::uint8_t>(status)});
                    break;
                case 'P':
                    send(session, '1', {});
                    break;
                case 'D':
                    send(session, 't', {0, 0});
                    send(session, 'n', {});
                    break;
                case 'B':
                    send(session, '2', {});
                    break;
                case 'E':
                    send(session, 'C', text_body("SELECT 0"));
                    break;
                default:
                    break;
            }
        }
        session.disconnect();
    }

private:
    static void
    send(qb::io::tcp::socket &session, char type, bytes const &body) {
        (void) send_all(session, backend_msg(type, body));
    }
};

struct wire {
    qb::io::tcp::listener      listener;
    backend                    server;
    std::thread                thread;
    qb::pg::connection_options options;
    qb::pg::tcp::database      db;
    std::vector<std::string>   told; ///< what each statement's callback was given, in order

    wire() {
        qb::io::async::init();
        EXPECT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        options = qb::pg::connection_options::parse("tcp://test:test@127.0.0.1:" + std::to_string(listener.local_endpoint().port()) + "[test]");
    }

    ~wire() {
        db.disconnect();
        if (thread.joinable())
            thread.join();
        listener.disconnect();
        qb::io::async::listener::current.clear();
    }

    bool
    connect(qb::duration patience = 5s) {
        thread = std::thread([this, patience] { server.serve(listener, patience); });
        return static_cast<bool>(qb::io::async::run_sync(db.connect(options)));
    }

    /// The session closed and the backend's record complete.
    std::vector<std::string> const &
    frames() {
        db.disconnect();
        if (thread.joinable())
            thread.join();
        return server.frames;
    }

    void
    query(std::string sql) {
        (void) db.execute(
            std::move(sql), [this](qb::pg::detail::Transaction &, qb::pg::results) { told.emplace_back("done"); },
            [this](qb::pg::error::db_error const &e) { told.emplace_back(kind(e) + e.what()); });
    }

    [[nodiscard]] static std::string
    kind(qb::pg::error::db_error const &e) {
        return dynamic_cast<qb::pg::error::client_error const *>(&e) ? "client: " : "other: ";
    }
};

using strings = std::vector<std::string>;

} // namespace unsendable_text_test

using namespace unsendable_text_test;

TEST(PgsqlUnsendableText, AQueryFailsWithItsNameAndTheSessionGoesOn) {
    wire w;
    ASSERT_TRUE(w.connect()) << w.db.error().what();
    const auto before = w.db.stats();
    w.query(with_null("SELECT 1# FROM t"));
    EXPECT_EQ(w.told, strings{"client: the query holds a null byte, at offset 8: PostgreSQL ends a text there"}) << "told in its call";
    w.query("SELECT 2");
    (void) w.db.await();
    ASSERT_EQ(w.told.size(), 2u);
    EXPECT_EQ(w.told[1], "done");
    const auto after = w.db.stats();
    EXPECT_EQ(after.errors - before.errors, 1u);
    EXPECT_EQ(w.frames(), strings{"Q SELECT 2"});
}

// Reached as the queue goes on, from the reply before it: told in its turn, and the next one goes.
TEST(PgsqlUnsendableText, AQueryQueuedBehindAnotherIsRefusedAtItsTurn) {
    wire w;
    ASSERT_TRUE(w.connect()) << w.db.error().what();
    w.query("SELECT 1");
    w.query(with_null("#"));
    w.query(with_null("SELECT 2#"));
    w.query("SELECT 3");
    EXPECT_TRUE(w.told.empty());
    (void) w.db.await();
    EXPECT_EQ(w.told, (strings{
                          "done", "client: the query holds a null byte, at offset 0: PostgreSQL ends a text there",
                          "client: the query holds a null byte, at offset 8: PostgreSQL ends a text there", "done"
                      }));
    EXPECT_EQ(w.frames(), (strings{"Q SELECT 1", "Q SELECT 3"}));
}

TEST(PgsqlUnsendableText, ACoroutineIsAnsweredTheRefusalAndAsksAgain) {
    wire w;
    ASSERT_TRUE(w.connect()) << w.db.error().what();
    strings told;
    qb::io::async::run_sync([](qb::pg::tcp::database &db, strings &answers) -> qb::io::async::task<void> {
        const auto refused = co_await db.execute(with_null("SELECT 1#"));
        answers.emplace_back(refused ? "done" : refused.error().what());
        const auto next = co_await db.execute("SELECT 2");
        answers.emplace_back(next ? "done" : next.error().what());
    }(w.db, told));
    EXPECT_EQ(told, (strings{"the query holds a null byte, at offset 8: PostgreSQL ends a text there", "done"}));
    EXPECT_EQ(w.frames(), strings{"Q SELECT 2"});
}

// A Parse carries two texts, one after the other: each is named, and the name is free for the statement that follows.
TEST(PgsqlUnsendableText, AStatementAndItsNameAreRefusedEachByItsOwnName) {
    wire w;
    ASSERT_TRUE(w.connect()) << w.db.error().what();
    strings    told;
    const auto prepare = [&](std::string const &name, std::string const &sql) {
        (void) w.db.prepare(
            name, sql, qb::pg::type_oid_sequence{},
            [&told](qb::pg::detail::Transaction &, qb::pg::detail::PreparedQuery const &) { told.emplace_back("done"); },
            [&told](qb::pg::error::db_error const &e) { told.emplace_back(wire::kind(e) + e.what()); });
        (void) w.db.await();
    };
    prepare(with_null("s#1"), "SELECT 1");
    prepare("s1", with_null("SELECT 1#"));
    prepare("s1", "SELECT 1");
    EXPECT_EQ(told, (strings{
                        "client: the statement's name holds a null byte, at offset 1: PostgreSQL ends a text there",
                        "client: the statement holds a null byte, at offset 8: PostgreSQL ends a text there", "done"
                    }));
    const auto reply = qb::io::async::run_sync(w.db.execute("s1", qb::pg::params{}));
    EXPECT_TRUE(reply) << reply.error().what();
    EXPECT_EQ(w.frames(), (strings{"P s1", "D s1", "B ", "E "}));
}

// In a block, a savepoint that cannot be named fails with its name, as one the server refuses does, and its block ends in
// a ROLLBACK.
TEST(PgsqlUnsendableText, ASavepointIsRefusedByItsName) {
    wire w;
    ASSERT_TRUE(w.connect()) << w.db.error().what();
    strings told;
    (void) w.db.begin(
        [&told](qb::pg::detail::Transaction &block) {
            (void) block.savepoint(
                with_null("p#1"), [&told](qb::pg::detail::Transaction &) { told.emplace_back("entered"); },
                [&told](qb::pg::error::db_error const &e) { told.emplace_back(wire::kind(e) + e.what()); });
        },
        [&told](qb::pg::error::db_error const &) { told.emplace_back("the block failed"); });
    (void) w.db.await();
    w.query("SELECT 1");
    (void) w.db.await();
    EXPECT_EQ(told, (strings{"client: the savepoint's name holds a null byte, at offset 1: PostgreSQL ends a text there", "the block failed"}));
    EXPECT_EQ(w.told, strings{"done"});
    EXPECT_EQ(w.frames(), (strings{"Q BEGIN ", "Q rollback", "Q SELECT 1"}));
}

// A channel and a payload leave quoted, inside a statement: each is named for what its caller gave it as, at its own offset,
// by both forms -- the callback one tells its error callback, then throws, as for an empty channel.
TEST(PgsqlUnsendableText, AChannelAndAPayloadAreNamedForWhatTheyAre) {
    wire w;
    ASSERT_TRUE(w.connect()) << w.db.error().what();
    const std::string channel = with_null("ch#1");
    const std::string payload = with_null("id=4#");
    const strings     why{
        "the LISTEN channel name holds a null byte, at offset 2: PostgreSQL ends a text there",
        "the UNLISTEN channel name holds a null byte, at offset 2: PostgreSQL ends a text there",
        "the NOTIFY channel name holds a null byte, at offset 2: PostgreSQL ends a text there",
        "the NOTIFY payload holds a null byte, at offset 4: PostgreSQL ends a text there",
    };
    strings answered;
    qb::io::async::run_sync([](qb::pg::tcp::database &db, std::string ch, std::string text, strings &answers) -> qb::io::async::task<void> {
        const auto keep = [&answers](qb::pg::Reply<void> const &reply) {
            answers.emplace_back(reply.ok() ? "done" : reply.error().what());
        };
        keep(co_await db.listen(ch));
        keep(co_await db.unlisten(ch));
        keep(co_await db.notify(ch, "id=42"));
        keep(co_await db.notify("jobs", text));
    }(w.db, channel, payload, answered));
    EXPECT_EQ(answered, why);

    strings    told;
    const auto keep = [&told](qb::pg::error::db_error const &e) {
        told.emplace_back(e.what());
    };
    using qb::pg::discard_query;
    using qb::pg::error::client_error;
    EXPECT_THROW((void) w.db.listen(channel, discard_query, keep), client_error);
    EXPECT_THROW((void) w.db.unlisten(channel, discard_query, keep), client_error);
    EXPECT_THROW((void) w.db.notify(channel, "id=42", discard_query, keep), client_error);
    EXPECT_THROW((void) w.db.notify("jobs", payload, discard_query, keep), client_error);
    EXPECT_EQ(told, why);

    EXPECT_TRUE(qb::io::async::run_sync(w.db.notify("jobs", "id=42")).ok());
    EXPECT_EQ(w.frames(), strings{"Q NOTIFY \"jobs\", $qb_notify$id=42$qb_notify$"});
}

// A stream sends its caller's text behind words of its own, in a block it opens: read before either.
TEST(PgsqlUnsendableText, AStreamIsRefusedBeforeItsBlockIsOpened) {
    wire w;
    ASSERT_TRUE(w.connect()) << w.db.error().what();
    strings answered;
    qb::io::async::run_sync([](qb::pg::tcp::database &db, strings &answers) -> qb::io::async::task<void> {
        const auto refused = co_await db.query_stream(with_null("SELECT 1#"), 10, [](auto const &) {});
        answers.emplace_back(refused.ok() ? "done" : refused.error().what());
        const auto next = co_await db.execute("SELECT 2");
        answers.emplace_back(next.ok() ? "done" : next.error().what());
    }(w.db, answered));
    EXPECT_EQ(answered, (strings{"the query holds a null byte, at offset 8: PostgreSQL ends a text there", "done"}));
    EXPECT_EQ(w.frames(), strings{"Q SELECT 2"});
}

// A COPY whose statement cannot be sent touches neither its source nor its sink, and leaves the connection to the next one.
TEST(PgsqlUnsendableText, ACopyIsRefusedAndTheNextOneRuns) {
    wire w;
    ASSERT_TRUE(w.connect()) << w.db.error().what();
    strings answered;
    int     touched = 0;
    qb::io::async::run_sync([](qb::pg::tcp::database &db, strings &answers, int &calls) -> qb::io::async::task<void> {
        const auto keep = [&answers](qb::pg::Reply<qb::pg::resultset> const &reply) {
            answers.emplace_back(reply.ok() ? "done" : reply.error().what());
        };
        keep(co_await db.copy_out(with_null("COPY t TO STDOUT#"), [&calls](std::string_view) { ++calls; }));
        keep(co_await db.copy_in(with_null("COPY t# FROM STDIN"), [&calls]() -> std::optional<std::string> {
            ++calls;
            return std::nullopt;
        }));
        keep(co_await db.copy_out("COPY t TO STDOUT", [&calls](std::string_view) { ++calls; }));
    }(w.db, answered, touched));
    EXPECT_EQ(answered, (strings{
                            "the query holds a null byte, at offset 16: PostgreSQL ends a text there",
                            "the query holds a null byte, at offset 6: PostgreSQL ends a text there", "done"
                        }));
    EXPECT_EQ(touched, 0);
    EXPECT_EQ(w.frames(), strings{"Q COPY t TO STDOUT"});
}

// The startup's texts are read before a connection is opened: refused, and not tried again.
TEST(PgsqlUnsendableText, TheTextsOfTheStartupRefuseTheConnectionBeforeItIsOpened) {
    const std::vector<std::pair<std::string, std::function<void(wire &)>>> cases{
        {"the user holds a null byte, at offset 1", [](wire &w) { w.options.user = with_null("u#database"); }},
        {"the database holds a null byte, at offset 0", [](wire &w) { w.options.database = with_null("#"); }},
        {"the startup option search_path holds a null byte, at offset 6",
         [](wire &w) { w.db.set_startup_option("search_path", with_null("public#role")); }},
        {"the name of a startup option holds a null byte, at offset 4", [](wire &w) { w.db.set_startup_option(with_null("role#x"), "admin"); }},
    };
    for (auto const &[why, spoil] : cases) {
        wire w;
        spoil(w);
        w.db.enable_auto_reconnect(qb::pg::RetryPolicy{}.with_max_attempts(5));
        EXPECT_FALSE(w.connect(200ms)) << why;
        EXPECT_NE(std::string{w.db.error().what()}.find(why), std::string::npos) << w.db.error().what();
        (void) w.frames();
        EXPECT_FALSE(w.server.connected) << why;
    }
}

// A password is sent as a text only when the server asks for it so.
TEST(PgsqlUnsendableText, APasswordAskedForAsTextIsRefusedAndNotSent) {
    for (const bool asked : {true, false}) {
        wire w;
        w.server.asks_password = asked;
        w.options.password     = with_null("secret#tail");
        EXPECT_EQ(w.connect(), !asked);
        if (asked) {
            const std::string said{w.db.error().what()};
            EXPECT_NE(said.find("the password holds a null byte"), std::string::npos) << said;
            EXPECT_EQ(said.find("secret"), std::string::npos) << said;
        }
        EXPECT_EQ(w.frames(), strings{});
    }
}
