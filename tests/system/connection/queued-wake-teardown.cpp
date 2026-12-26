/**
 * @file qbm/pgsql/tests/system/connection/queued-wake-teardown.cpp
 * @brief A coroutine of the program's own type may be destroyed at any step of the module's waits (Huly QB-1292).
 *
 * A query and a `connect()` are awaited by whatever coroutine the program writes. Destroyed between the answer and the
 * loop's next pass, a coroutine whose type is not qb's leaves no wake behind; and one that goes on and queues itself keeps
 * that wake. qb's qb_test_queued_wake.h says how a wait is driven. No daemon: what a query waits for is told by the test,
 * and a loopback listener that never answers holds the handshakes.
 */

#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>

#include <qb/io/tcp/listener.h>
#include <qbm/pgsql/pgsql.h>

#include "qb_test_queued_wake.h"

namespace pgsql_queued_wake_test {

using qb::test::queued_wake::wait_on;
using namespace std::chrono_literals;

struct PgsqlQueuedWake : qb::test::queued_wake::Teardown {};

using reply_type = qb::pg::Reply<int>;
using tell_type  = std::function<void(reply_type &&)>;

/// A database whose server listens and never reads: its StartupMessage is never answered.
struct unanswered {
    qb::io::tcp::listener server;
    qb::pg::tcp::database db;

    unanswered() {
        EXPECT_EQ(server.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
    }
    auto
    connect() {
        return db.connect("tcp://u:p@127.0.0.1:" + std::to_string(server.local_endpoint().port()) + "[d]");
    }
};

QB_EVERY_STEP_OF(PgsqlQueuedWake, AQuery, [] {
    return wait_on(
        std::make_shared<tell_type>(),
        [](tell_type &tell) { return qb::pg::detail::make_pg_awaiter<int>([&tell](auto done) { tell = std::move(done); }); },
        [](tell_type &tell) {
            if (tell)
                tell(reply_type::success(7));
        });
})
auto const connects = [](unanswered &peer) {
    return peer.connect();
};

QB_EVERY_STEP_OF(PgsqlQueuedWake, AConnectWhoseServerLeaves,
                 [] { return wait_on(std::make_shared<unanswered>(), connects, [](unanswered &peer) { peer.server.close(); }); })
QB_EVERY_STEP_OF(PgsqlQueuedWake, AConnectGivenUp,
                 [] { return wait_on(std::make_shared<unanswered>(), connects, [](unanswered &peer) { peer.db.disconnect(); }); })

} // namespace pgsql_queued_wake_test
