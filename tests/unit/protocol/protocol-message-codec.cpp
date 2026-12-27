/**
 * @file protocol-message-codec.cpp
 * @brief Unit tests for the PostgreSQL wire-message framing + scalar codecs (no daemon).
 *
 * Pure-logic, daemon-free: no `qb::Main`, no event loop, no `RESOURCE_LOCK` (this file
 * anchors the `unit/protocol` dir). Covers the message framing helpers the client relies
 * on — length encoding, the read cursor, `discard_remaining`, the frontend/backend tag
 * sets, the packed multi-message send (`CopyFail` + `Sync`), the fixed 8-byte SSLRequest
 * pre-startup packet — plus the Bind format-code policy and the `TypeConverter` scalar
 * decoders that turn server wire bytes into C++ values.
 *
 * Restructured from `test-protocol-message.cpp` (renamed, its asserts tightened): the honest
 * daemon-free header is kept, the legacy `qb::io::async::init()` in `main` is dropped
 * (no event loop is touched here), `PackAppendsSecondMessageWireBytes` now DECODES the
 * embedded Sync's length + tag rather than asserting `n >= 10`, and the int8 decode
 * matrix is extended with negative-value sign-extension, text-OID `from_text`
 * round-trips, and a binary-NUMERIC codec unit (ground-truth anchored).
 *
 * @see qb::pg::detail::message
 * @see qb::pg::detail::TypeConverter
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

#include <gtest/gtest.h>

#include <qb/io/async.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include "../../shared/pg_wire_ground_truth.hpp"
#include <qbm/pgsql/pgsql.h>
#include "../../shared/pg_test_main.h"
#include "qb_test_global_allocation.h"

using namespace qb::pg;
using namespace qb::pg::detail;
using qb::pg::test::hex_to_bytes;

namespace protocol_message_codec_test {

static_assert(static_cast<unsigned>(static_cast<qb::pg::detail::message_tag>(0xD6)) == 0xD6);
static_assert(sizeof(qb::pg::detail::message_tag) == sizeof(int));
static_assert(std::is_same_v<std::underlying_type_t<qb::pg::detail::message_tag>, int>);

struct FramingProbeIO {
    using base_io_t = FramingProbeIO;

    qb::allocator::pipe<char>                input;
    std::unique_ptr<qb::pg::detail::message> delivered;
    int                                      count = 0;

    qb::allocator::pipe<char> &
    in() noexcept {
        return input;
    }

    void
    on(std::unique_ptr<qb::pg::detail::message> msg) noexcept {
        ++count;
        delivered = std::move(msg);
    }
};

} // namespace protocol_message_codec_test

namespace {
thread_local bool        counting = false;
thread_local std::size_t largest  = 0;
thread_local std::size_t large    = SIZE_MAX; ///< what a request is counted in `asked` from
thread_local int         asked    = 0;
} // namespace

bool
qb::test::global_allocation::admit(std::size_t bytes) noexcept {
    if (counting) {
        largest = std::max(largest, bytes);
        asked += bytes >= large;
    }
    return true;
}

namespace protocol_message_codec_test {

template <typename Buffer>
struct ContainerIO : FramingProbeIO {
    using base_io_t = ContainerIO;
    Buffer bytes;

    Buffer &
    in() noexcept {
        return bytes;
    }
};

/// A pipe of octets that are not char.
struct OctetPipe : qb::allocator::pipe<unsigned char> {
    using value_type = unsigned char;

    void
    push_back(unsigned char octet) {
        *allocate_back(1) = octet;
    }
    void
    clear() {
        reset();
    }
};

/// A buffer of the program's own: a pointer to octets that are not char, and a size() of a type of its own.
template <typename Size>
struct OctetBuffer {
    using value_type = unsigned char;
    std::vector<unsigned char> octets;

    const unsigned char *
    begin() const noexcept {
        return octets.data();
    }
    Size
    size() const noexcept {
        return static_cast<Size>(octets.size());
    }
    void
    push_back(unsigned char octet) {
        octets.push_back(octet);
    }
    void
    clear() {
        octets.clear();
    }
};

/// One octet of memory that is not the octet it stands for: its conversion to char says which.
struct Flipped {
    unsigned char stored;

    explicit Flipped(unsigned char octet) noexcept
        : stored(static_cast<unsigned char>(~octet)) {}
    operator char() const noexcept {
        return static_cast<char>(~stored);
    }
};

struct LimitedIO : FramingProbeIO {
    using base_io_t = LimitedIO;
    std::size_t limit;

    std::size_t
    max_message_size() const noexcept {
        return limit;
    }
};

class LimitedTcpClient : public qb::io::use<LimitedTcpClient>::tcp::client<> {
public:
    using Protocol = qb::protocol::pgsql<LimitedTcpClient>;

    int disconnected_reason = 0;
    int delivered           = 0;

    void
    on(Protocol::message &&) {
        ++delivered;
    }

    void
    on(qb::io::async::event::disconnected &&event) {
        disconnected_reason = event.reason;
    }
};

/// A client whose class has a max_message_size() of its own, which is not qb-io's limit.
template <std::size_t Own>
class OwnNameTcpClient : public qb::io::use<OwnNameTcpClient<Own>>::tcp::template client<> {
public:
    using Protocol = qb::protocol::pgsql<OwnNameTcpClient>;

    int         disconnected_reason = 0;
    std::size_t delivered           = 0;

    std::size_t
    max_message_size() const noexcept {
        return Own;
    }

    void
    on(typename Protocol::message msg) {
        delivered = msg->buffer_size();
    }

    void
    on(qb::io::async::event::disconnected &&event) {
        disconnected_reason = event.reason;
    }
};

/// Starts a client on a connection of its own, sends it `octets` and runs the loop until it delivers or ends.
template <typename Client, std::size_t N>
void
send_to(Client &client, const std::array<char, N> &octets) {
    using namespace std::chrono_literals;
    qb::io::tcp::listener listener;
    qb::io::tcp::socket   peer;
    ASSERT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
    ASSERT_EQ(client.transport().connect_v4("127.0.0.1", listener.local_endpoint().port()), qb::io::SocketStatus::Done);
    ASSERT_EQ(listener.accept(peer), qb::io::SocketStatus::Done);
    client.start();
    ASSERT_EQ(peer.write(octets.data(), octets.size()), static_cast<int>(octets.size()));
    // Turns of the loop as well as a time: a thread stopped before the first one has run none when the time is over.
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (int turn = 0; !client.delivered && !client.disconnected_reason && (turn < 1000 || std::chrono::steady_clock::now() < deadline);
         ++turn) {
        qb::io::async::run(EVRUN_NOWAIT);
        std::this_thread::sleep_for(1ms);
    }
}

template <typename Buffer>
void
append(Buffer &bytes, const std::vector<unsigned char> &octets) {
    for (const auto octet : octets)
        bytes.push_back(static_cast<typename Buffer::value_type>(octet));
}

template <typename Buffer>
void
check_container() {
    ContainerIO<Buffer>                      io;
    qb::protocol::pgsql<ContainerIO<Buffer>> framing{io};
    EXPECT_EQ(framing.getMessageSize(), 0u); // nothing received yet
    for (unsigned tag = 0; tag <= 0xff; ++tag) {
        // Another length stays in the storage behind the first four octets: the one read were the header taken too early.
        io.bytes.clear();
        append(io.bytes, {'Z', 0, 0, 0, 9});
        io.bytes.clear();
        append(io.bytes, {static_cast<unsigned char>(tag), 0, 0, 0});
        ASSERT_EQ(framing.getMessageSize(), 0u);
        append(io.bytes, {5});
        ASSERT_EQ(framing.getMessageSize(), 0u);
        append(io.bytes, {'I'});
        ASSERT_EQ(framing.getMessageSize(), 6u);
        framing.onMessage(6);
        ASSERT_TRUE(io.delivered);
        EXPECT_EQ(static_cast<unsigned>(io.delivered->tag()), tag);
    }
    EXPECT_EQ(io.count, 256);

    // A frame the framer owns in two parts, every value of an octet in its length and body.
    std::vector<unsigned char> wire(6000);
    for (std::size_t i = 0; i < wire.size(); ++i)
        wire[i] = static_cast<unsigned char>(i % 256);
    wire[0]           = 'D';
    const auto length = htonl(static_cast<std::uint32_t>(wire.size() - 1));
    std::memcpy(wire.data() + 1, &length, sizeof(length));
    io.bytes.clear();
    append(io.bytes, {wire.begin(), wire.begin() + 300});
    ASSERT_EQ(framing.getMessageSize(), 0u);
    append(io.bytes, {wire.begin() + 300, wire.end()});
    ASSERT_EQ(framing.getMessageSize(), wire.size());
    framing.onMessage(wire.size());
    ASSERT_EQ(io.count, 257);
    const auto [first, last] = io.delivered->buffer();
    EXPECT_TRUE(std::equal(first, last, wire.begin(), wire.end(), [](char a, unsigned char b) { return static_cast<unsigned char>(a) == b; }));
}

} // namespace protocol_message_codec_test

TEST(ProtocolMessageFraming, ContiguousContainersPreserveEveryTagByte) {
    protocol_message_codec_test::check_container<std::string>();
    protocol_message_codec_test::check_container<std::vector<char>>();
}

TEST(ProtocolMessageFraming, ABufferMayHoldAnyOctetTypeAndCountInAnyInteger) {
    using namespace protocol_message_codec_test;
    check_container<std::vector<unsigned char>>();
    check_container<std::vector<signed char>>();
    check_container<OctetPipe>();
    check_container<OctetBuffer<std::size_t>>();
    check_container<OctetBuffer<std::uint32_t>>();
    check_container<OctetBuffer<int>>();
    check_container<std::vector<int>>();     // read through the iterator: an element wider than its octet,
    check_container<std::vector<Flipped>>(); // and one whose memory is not its octet
}

TEST(ProtocolMessageFraming, NonContiguousInputPreservesFramesAcrossDequeBlocks) {
    using protocol_message_codec_test::ContainerIO;
    protocol_message_codec_test::check_container<std::deque<char>>();
    protocol_message_codec_test::check_container<std::deque<unsigned char>>();

    std::vector<char> wire(6000);
    wire[0]           = 'D';
    const auto length = htonl(static_cast<std::uint32_t>(wire.size() - 1));
    std::memcpy(wire.data() + 1, &length, sizeof(length));
    for (std::size_t i = 5; i < wire.size(); ++i)
        wire[i] = static_cast<char>(i % 251);
    ContainerIO<std::deque<char>>                      io;
    qb::protocol::pgsql<ContainerIO<std::deque<char>>> framing{io};
    io.bytes.insert(io.bytes.end(), wire.begin(), wire.begin() + 300);
    EXPECT_EQ(framing.getMessageSize(), 0u);
    io.bytes.insert(io.bytes.end(), wire.begin() + 300, wire.end());
    ASSERT_EQ(framing.getMessageSize(), wire.size());
    framing.onMessage(wire.size());
    ASSERT_TRUE(io.delivered);
    const auto [first, last] = io.delivered->buffer();
    EXPECT_TRUE(std::equal(first, last, wire.begin(), wire.end()));
}

TEST(ProtocolMessageFraming, CountsTheTagAgainstTheCurrentLimitFromTheFirstCompleteHeader) {
    using protocol_message_codec_test::LimitedIO;
    constexpr std::array<char, 262> wire = {'d', 0, 0, 1, 5, 'x'};
    for (const auto lower_at : {0u, 5u, 256u, 262u}) {
        SCOPED_TRACE(lower_at);
        LimitedIO                      io;
        qb::protocol::pgsql<LimitedIO> framing{io};
        io.limit = wire.size();
        if (lower_at) {
            std::memcpy(io.in().allocate_back(lower_at), wire.data(), lower_at);
            ASSERT_EQ(framing.getMessageSize(), lower_at == wire.size() ? wire.size() : 0u);
            ASSERT_TRUE(framing.ok());
        }
        if (lower_at == wire.size()) {
            framing.onMessage(wire.size());
            EXPECT_EQ(io.count, 1);
            continue;
        }
        if (!lower_at)
            std::memcpy(io.in().allocate_back(5), wire.data(), 5);
        --io.limit;
        EXPECT_EQ(framing.getMessageSize(), wire.size());
        EXPECT_TRUE(framing.ok()); // qb-io assigns message_too_large from the reported size
        EXPECT_EQ(io.count, 0);
    }
}

// A limit smaller than the shortest frame, five octets: every frame is over it, told at its header (Huly QB-1409).
TEST(ProtocolMessageFraming, ALimitNoFrameFitsRefusesEachAtItsHeader) {
    using protocol_message_codec_test::LimitedIO;
    constexpr std::array<char, 5> wire = {'c', 0, 0, 0, 4};
    for (const auto limit : {0u, 4u}) {
        SCOPED_TRACE(limit);
        LimitedIO                      io;
        qb::protocol::pgsql<LimitedIO> framing{io};
        io.limit = limit;
        std::memcpy(io.in().allocate_back(4), wire.data(), 4);
        ASSERT_EQ(framing.getMessageSize(), 0u);
        *io.in().allocate_back(1) = wire[4];
        EXPECT_EQ(framing.getMessageSize(), wire.size());
        EXPECT_TRUE(framing.ok()); // qb-io assigns message_too_large from the reported size
        // This frame is whole at its header, and its size is also what one accepted tells: no message is behind this one.
        framing.onMessage(wire.size());
        EXPECT_FALSE(framing.ok());
        EXPECT_EQ(io.count, 0);
    }
}

// The same through qb-io: the shortest frame there is ends the session (Huly QB-1409).
TEST(ProtocolMessageFraming, ALimitNoFrameFitsEndsTheSessionAtTheShortestOne) {
    qb::io::async::init();
    struct ResetLoop {
        ~ResetLoop() {
            qb::io::async::listener::current.clear();
        }
    } reset_loop;
    for (const auto limit : {0u, 4u, 5u}) {
        SCOPED_TRACE(limit);
        protocol_message_codec_test::OwnNameTcpClient<1000> client;
        client.set_max_message_size(limit);
        protocol_message_codec_test::send_to(client, std::array<char, 5>{'c', 0, 0, 0, 4});
        EXPECT_EQ(client.delivered, limit < 5 ? 0u : 5u);
        EXPECT_EQ(client.disconnected_reason, limit < 5 ? static_cast<int>(qb::io::async::event::disconnect_reason::message_too_large) : 0);
    }
}

TEST(ProtocolMessageFraming, OversizedHeaderDisconnectsWithMessageTooLargeBeforeItsBody) {
    using namespace std::chrono_literals;
    qb::io::async::init();
    struct ResetLoop {
        ~ResetLoop() {
            qb::io::async::listener::current.clear();
        }
    } reset_loop;

    protocol_message_codec_test::LimitedTcpClient client;
    qb::io::tcp::listener                         listener;
    qb::io::tcp::socket                           peer;
    ASSERT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
    ASSERT_EQ(client.transport().connect_v4("127.0.0.1", listener.local_endpoint().port()), qb::io::SocketStatus::Done);
    ASSERT_EQ(listener.accept(peer), qb::io::SocketStatus::Done);
    client.set_max_message_size(261);
    client.start();

    constexpr std::array<char, 5> header = {'d', 0, 0, 1, 5}; // declares a 262-byte frame
    ASSERT_EQ(peer.write(header.data(), header.size()), static_cast<int>(header.size()));
    for (int i = 0; i != 500 && !client.disconnected_reason; ++i) {
        qb::io::async::run(EVRUN_NOWAIT);
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(client.disconnected_reason, static_cast<int>(qb::io::async::event::disconnect_reason::message_too_large));
    EXPECT_EQ(client.delivered, 0);
}

TEST(ProtocolMessageFraming, AMemberNamedAsTheLimitInTheProgramsClassRefusesNoFrame) {
    qb::io::async::init();
    struct ResetLoop {
        ~ResetLoop() {
            qb::io::async::listener::current.clear();
        }
    } reset_loop;

    // Over the number of the class, under the limit of qb-io.
    protocol_message_codec_test::OwnNameTcpClient<100> client;
    constexpr std::array<char, 262>                    wire = {'d', 0, 0, 1, 5};
    protocol_message_codec_test::send_to(client, wire);
    EXPECT_EQ(client.delivered, wire.size());
    EXPECT_EQ(client.disconnected_reason, 0);
}

TEST(ProtocolMessageFraming, AMemberNamedAsTheLimitInTheProgramsClassLiftsNoLimit) {
    qb::io::async::init();
    struct ResetLoop {
        ~ResetLoop() {
            qb::io::async::listener::current.clear();
        }
    } reset_loop;

    // Under the number of the class, over the limit of qb-io: refused at the header of a 262-byte frame.
    protocol_message_codec_test::OwnNameTcpClient<1000> client;
    client.set_max_message_size(261);
    protocol_message_codec_test::send_to(client, std::array<char, 5>{'d', 0, 0, 1, 5});
    EXPECT_EQ(client.delivered, 0u);
    EXPECT_EQ(client.disconnected_reason, static_cast<int>(qb::io::async::event::disconnect_reason::message_too_large));
}

TEST(ProtocolMessageFraming, ALoopThatTakesARefusedSizeFindsTheProtocolInvalid) {
    using protocol_message_codec_test::LimitedIO;
    LimitedIO                       io;
    qb::protocol::pgsql<LimitedIO>  framing{io};
    constexpr std::array<char, 262> wire = {'d', 0, 0, 1, 5};
    io.limit                             = wire.size() - 1;
    std::memcpy(io.in().allocate_back(wire.size()), wire.data(), wire.size());
    ASSERT_EQ(framing.getMessageSize(), wire.size());
    ASSERT_TRUE(framing.ok());
    framing.onMessage(wire.size()); // the size of a refused frame: no message is behind it
    EXPECT_FALSE(framing.ok());
    EXPECT_EQ(io.count, 0);
}

TEST(ProtocolMessageFraming, ARefusedPartialFrameLeavesNoStateForTheNextStream) {
    using protocol_message_codec_test::LimitedIO;
    LimitedIO                      io;
    qb::protocol::pgsql<LimitedIO> framing{io};
    std::array<char, 300>          prefix{};
    prefix[0]                       = 'D';
    constexpr std::uint32_t length  = 5999;
    const auto              network = htonl(length);
    std::memcpy(prefix.data() + 1, &network, sizeof(network));
    io.limit = length + 1;
    std::memcpy(io.in().allocate_back(prefix.size()), prefix.data(), prefix.size());
    ASSERT_EQ(framing.getMessageSize(), 0u); // the framer holds the frame's length

    --io.limit;
    ASSERT_EQ(framing.getMessageSize(), length + 1); // qb-io refuses this reported size
    io.in().reset();                                 // a new stream has its own bytes
    io.limit                            = 6;
    constexpr std::array<char, 6> ready = {'Z', 0, 0, 0, 5, 'I'};
    std::memcpy(io.in().allocate_back(ready.size()), ready.data(), ready.size());
    ASSERT_EQ(framing.getMessageSize(), ready.size());
    framing.onMessage(ready.size());
    ASSERT_TRUE(io.delivered);
    EXPECT_EQ(io.delivered->tag(), qb::pg::detail::ready_for_query_tag);
}

TEST(ProtocolMessageFraming, AnInvalidatedHandlerDiscardsItsPartialFrame) {
    using protocol_message_codec_test::FramingProbeIO;
    FramingProbeIO                      io;
    qb::protocol::pgsql<FramingProbeIO> framing{io};
    std::array<char, 300>               prefix{};
    prefix[0]                       = 'D';
    constexpr std::uint32_t length  = 5999;
    const auto              network = htonl(length);
    std::memcpy(prefix.data() + 1, &network, sizeof(network));
    std::memcpy(io.in().allocate_back(prefix.size()), prefix.data(), prefix.size());
    ASSERT_EQ(framing.getMessageSize(), 0u);

    framing.not_ok();
    framing.onMessage(prefix.size()); // a defensive call after invalidation must forget the frame
    io.in().reset();
    constexpr std::array<char, 6> ready = {'Z', 0, 0, 0, 5, 'I'};
    std::memcpy(io.in().allocate_back(ready.size()), ready.data(), ready.size());
    EXPECT_EQ(framing.getMessageSize(), ready.size());
    EXPECT_EQ(io.count, 0); // the invalid protocol may no longer deliver messages
}

TEST(ProtocolMessageFraming, DatabaseDisconnectHandlerResetsItsPartialFrame) {
    qb::pg::tcp::database db;
    auto                 *framing = db.switch_protocol<qb::pg::tcp::database::pg_protocol>(db);
    ASSERT_NE(framing, nullptr);
    std::array<char, 300> prefix{};
    prefix[0]                       = 'D';
    constexpr std::uint32_t length  = 5999;
    const auto              network = htonl(length);
    std::memcpy(prefix.data() + 1, &network, sizeof(network));
    std::memcpy(db.in().allocate_back(prefix.size()), prefix.data(), prefix.size());
    ASSERT_EQ(framing->getMessageSize(), 0u);

    const qb::io::async::event::disconnected lost{};
    db.on(lost);
    db.in().reset(); // the next stream has its own bytes
    constexpr std::array<char, 6> ready = {'Z', 0, 0, 0, 5, 'I'};
    std::memcpy(db.in().allocate_back(ready.size()), ready.data(), ready.size());
    EXPECT_EQ(framing->getMessageSize(), ready.size());
}

// The length is decoded once, and the frame copied once, when its last octet is here (Huly QB-1410).
TEST(ProtocolMessageFraming, DecodesOnceAndCopiesTheFrameOnceItIsWhole) {
    using protocol_message_codec_test::FramingProbeIO;
    FramingProbeIO                      io;
    qb::protocol::pgsql<FramingProbeIO> framing{io};
    constexpr std::array<char, 262>     wire = {'d', 0, 0, 1, 5, 'x'};
    std::memcpy(io.in().allocate_back(5), wire.data(), 5);
    ASSERT_EQ(framing.getMessageSize(), 0u);
    // Change the already decoded length for one call. A second decode would end the frame here.
    io.in().begin()[3] = 0;
    io.in().begin()[4] = 4;
    ASSERT_EQ(framing.getMessageSize(), 0u);
    ASSERT_TRUE(framing.ok());
    io.in().begin()[3] = 1;
    io.in().begin()[4] = 5;
    std::memcpy(io.in().allocate_back(252), wire.data() + 5, 252);
    ASSERT_EQ(framing.getMessageSize(), 0u);
    // Nothing of it was copied yet: the message reads this octet as it is when the frame ends.
    io.in().begin()[5] = 'y';
    std::memcpy(io.in().allocate_back(5), wire.data() + 257, 5);
    ASSERT_EQ(framing.getMessageSize(), wire.size());
    // It is the message's own now.
    io.in().begin()[5] = 'z';
    ASSERT_EQ(framing.getMessageSize(), wire.size());
    framing.onMessage(wire.size());
    ASSERT_TRUE(io.delivered);
    char first = 0;
    ASSERT_TRUE(io.delivered->read(first));
    EXPECT_EQ(first, 'y');
}

TEST(ProtocolMessageFraming, AsksForNoMemoryBeforeTheFrameIsWholeThenForItsSizeOnce) {
    if (!qb::test::global_allocation::replaced)
        GTEST_SKIP() << "The sanitizer runtime owns global allocation";
    using protocol_message_codec_test::FramingProbeIO;
    FramingProbeIO                      io;
    qb::protocol::pgsql<FramingProbeIO> framing{io};
    constexpr std::size_t               block = 4096, blocks = 256;
    std::vector<char>                   wire(block * blocks); // 1 MiB, a block at a read
    wire[0]           = 'd';
    const auto length = htonl(static_cast<std::uint32_t>(wire.size() - 1));
    std::memcpy(wire.data() + 1, &length, sizeof(length));
    for (std::size_t i = 0; i < blocks; ++i) {
        std::memcpy(io.in().allocate_back(block), wire.data() + i * block, block);
        largest         = 0;
        asked           = 0;
        large           = wire.size();
        counting        = true;
        const auto size = framing.getMessageSize();
        counting        = false;
        ASSERT_TRUE(framing.ok());
        ASSERT_EQ(size, i + 1 < blocks ? 0u : wire.size());
        if (i + 1 < blocks) {
            ASSERT_EQ(largest, 0u) << "after " << i + 1 << " blocks";
        }
    }
    EXPECT_EQ(asked, 1) << "requests of the frame's size";
    EXPECT_LT(largest, wire.size() + block); // a standard library may ask for a little more, to align it
}

TEST(ProtocolMessageFraming, ReadyForQueryCompletesAcrossHeaderAndBodyFragments) {
    constexpr std::array<char, 6>                       wire       = {'Z', 0, 0, 0, 5, 'I'};
    constexpr std::array<std::array<std::size_t, 3>, 3> partitions = {{{6, 0, 0}, {1, 4, 1}, {5, 1, 0}}};

    for (const auto &parts : partitions) {
        protocol_message_codec_test::FramingProbeIO                      io;
        qb::protocol::pgsql<protocol_message_codec_test::FramingProbeIO> framing{io};
        std::size_t                                                      received = 0;
        for (const auto part : parts) {
            if (part == 0)
                continue;
            std::memcpy(io.in().allocate_back(part), wire.data() + received, part);
            received += part;

            const auto size = framing.getMessageSize();
            if (received < wire.size()) {
                EXPECT_EQ(size, 0u) << "partial ReadyForQuery after " << received << " bytes";
            } else {
                EXPECT_EQ(size, wire.size()) << "complete ReadyForQuery split after " << parts[0] << " bytes";
                if (size == wire.size())
                    framing.onMessage(size);
            }
        }
        EXPECT_EQ(io.count, 1);
        ASSERT_TRUE(io.delivered);
        EXPECT_EQ(io.delivered->tag(), ready_for_query_tag);
        char status = 0;
        ASSERT_TRUE(io.delivered->read(status));
        EXPECT_EQ(status, 'I');
    }
}

TEST(ProtocolMessageFraming, AFragmentedBinaryMessageKeepsItsBytesAndLeavesTheNextMessageIntact) {
    using protocol_message_codec_test::FramingProbeIO;
    FramingProbeIO                      io;
    qb::protocol::pgsql<FramingProbeIO> framing{io};
    // 257 bytes of CopyData, including NULs, then an empty CopyDone message.
    constexpr std::array<char, 5> head = {'d', 0, 0, 1, 5};
    constexpr std::array<char, 5> next = {'c', 0, 0, 0, 4};
    constexpr std::size_t         body = 257;
    for (char c : head) {
        *io.in().allocate_back(1) = c;
        ASSERT_EQ(framing.getMessageSize(), 0u);
    }
    for (std::size_t i = 0; i + 1 < body; ++i) {
        *io.in().allocate_back(1) = static_cast<char>(i % 127);
        ASSERT_EQ(framing.getMessageSize(), 0u);
        ASSERT_EQ(framing.getMessageSize(), 0u);
    }
    *io.in().allocate_back(1) = '\0';
    std::memcpy(io.in().allocate_back(next.size()), next.data(), next.size());
    const auto count = framing.getMessageSize();
    ASSERT_EQ(count, head.size() + body);
    ASSERT_EQ(framing.getMessageSize(), count);
    framing.onMessage(count);
    auto first = std::move(io.delivered);
    ASSERT_TRUE(first);
    std::memset(io.in().begin(), 0, count);
    io.in().free_front(count);
    ASSERT_EQ(framing.getMessageSize(), next.size());
    framing.onMessage(next.size());
    ASSERT_TRUE(io.delivered);
    EXPECT_EQ(io.count, 2);
    EXPECT_EQ(io.delivered->tag(), copy_done_tag);
    EXPECT_EQ(io.delivered->buffer_size(), next.size());
    io.in().free_front(next.size());
    ASSERT_EQ(first->tag(), copy_data_tag);
    ASSERT_EQ(first->buffer_size(), count);
    char c = 0;
    for (std::size_t i = 0; i + 1 < body; ++i) {
        ASSERT_TRUE(first->read(c));
        EXPECT_EQ(c, static_cast<char>(i % 127));
    }
    ASSERT_TRUE(first->read(c));
    EXPECT_EQ(c, '\0');
    EXPECT_TRUE(framing.ok());
}

TEST(ProtocolMessageFraming, ResetDiscardsThePartialFrameFromThePreviousStream) {
    using protocol_message_codec_test::FramingProbeIO;
    // The frame's length is held at each of them.
    for (const auto received : {6u, 256u, 261u}) {
        SCOPED_TRACE(received);
        FramingProbeIO                      io;
        qb::protocol::pgsql<FramingProbeIO> framing{io};
        constexpr std::array<char, 262>     partial = {'d', 0, 0, 1, 5, 'x'};
        constexpr std::array<char, 6>       ready   = {'Z', 0, 0, 0, 5, 'I'};
        std::memcpy(io.in().allocate_back(received), partial.data(), received);
        ASSERT_EQ(framing.getMessageSize(), 0u);
        io.in().reset();
        framing.reset();
        std::memcpy(io.in().allocate_back(ready.size()), ready.data(), ready.size());
        ASSERT_EQ(framing.getMessageSize(), ready.size());
        framing.onMessage(ready.size());
        ASSERT_TRUE(io.delivered);
        EXPECT_EQ(io.delivered->tag(), ready_for_query_tag);
        char status = 0;
        ASSERT_TRUE(io.delivered->read(status));
        EXPECT_EQ(status, 'I');
    }
}

TEST(ProtocolMessageFraming, ChecksBothLengthBoundsAsSoonAsTheHeaderArrives) {
    using protocol_message_codec_test::FramingProbeIO;
    for (const std::uint32_t length :
         std::array<std::uint32_t, 5>{0u, 3u, PG_PROTOCOL_MAX_MESSAGE_BYTES, PG_PROTOCOL_MAX_MESSAGE_BYTES + 1u, 0xffffffffu}) {
        SCOPED_TRACE(length);
        FramingProbeIO                      io;
        qb::protocol::pgsql<FramingProbeIO> framing{io};
        const auto                          network = htonl(length);
        auto                               *header  = io.in().allocate_back(1 + sizeof(network));
        *header                                     = 'd';
        std::memcpy(header + 1, &network, sizeof(network));
        EXPECT_EQ(framing.getMessageSize(), 0u);
        EXPECT_EQ(framing.ok(), length == PG_PROTOCOL_MAX_MESSAGE_BYTES);
        EXPECT_FALSE(io.delivered);
    }
}

// ===========================================================================
// Constants + SSLRequest pre-startup packet.
// ===========================================================================

TEST(ProtocolMessageConstants, MaxMessageBytesMatches256MiB) {
    EXPECT_EQ(PG_PROTOCOL_MAX_MESSAGE_BYTES, 256U * 1024U * 1024U);
}

// SSL negotiation: length 8 (Int32, network byte order) + request code 80877103 (Int32, BE).
// Same construction as `on_async_tcp_connected` in pgsql.h for `transport::stcp`.
TEST(ProtocolSslRequestWireFormat, MatchesPostgresqlDocumentation) {
    static constexpr std::array<std::uint8_t, 8> kExpected = {0x00, 0x00, 0x00, 0x08, 0x04, 0xD2, 0x16, 0x2F};
    static_assert(80877103u == 0x04D2162Fu);

    std::uint32_t               len  = htonl(8);
    std::uint32_t               code = htonl(0x04D2162F);
    std::array<std::uint8_t, 8> wire{};
    std::memcpy(wire.data(), &len, 4);
    std::memcpy(wire.data() + 4, &code, 4);
    EXPECT_EQ(wire, kExpected);
}

// ===========================================================================
// Bind/result format-code policy.
// ===========================================================================

TEST(ProtocolBindFormatPolicy, ScalarBinaryStringLikeText) {
    using qb::pg::oid;
    EXPECT_TRUE(qb::pg::type_oid_prefers_binary_result_format(oid::int4));
    EXPECT_TRUE(qb::pg::type_oid_prefers_binary_result_format(oid::int8));
    EXPECT_TRUE(qb::pg::type_oid_prefers_binary_result_format(oid::float8));
    EXPECT_TRUE(qb::pg::type_oid_prefers_binary_result_format(oid::boolean));
    EXPECT_TRUE(qb::pg::type_oid_prefers_binary_result_format(oid::jsonb));
    EXPECT_TRUE(qb::pg::type_oid_prefers_binary_result_format(oid::uuid));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::text));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::varchar));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::bpchar));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::unknown));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::json));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::tsvector));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::tsquery));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::name));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::regclass));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::regtype));
    EXPECT_FALSE(qb::pg::type_oid_prefers_binary_result_format(oid::cash));
}

TEST(SyncFieldFormatCodes, MatchesOidPolicy) {
    using qb::pg::oid;
    row_description_type desc;
    field_description    a{};
    a.type_oid    = oid::int4;
    a.format_code = protocol_data_format::Text;
    field_description b{};
    b.type_oid    = oid::text;
    b.format_code = protocol_data_format::Text;
    field_description c{};
    c.type_oid    = oid::jsonb;
    c.format_code = protocol_data_format::Text;
    desc.push_back(a);
    desc.push_back(b);
    desc.push_back(c);
    sync_field_format_codes_with_extended_query_bind(desc);
    EXPECT_EQ(desc[0].format_code, protocol_data_format::Binary);
    EXPECT_EQ(desc[1].format_code, protocol_data_format::Text);
    EXPECT_EQ(desc[2].format_code, protocol_data_format::Binary);
}

// ===========================================================================
// Integer binary decode — size-dispatch (int2/int4/int8) + sign extension.
// ===========================================================================

// Prepared-query int8 columns (e.g. COUNT(*)) are 8-byte big-endian; as<int32_t>() must
// not use only the first four octets (that yields 0 for small counts).
TEST(TypeConverterIntegerBinary, WidthDispatchDecodesInt2Int4Int8) {
    std::vector<byte> one(8, 0);
    one[7] = static_cast<byte>(1);
    EXPECT_EQ(TypeConverter<integer>::from_binary(one), 1);

    std::vector<byte> two_fifty_six(8, 0);
    two_fifty_six[6] = static_cast<byte>(1); // 0x0100 BE
    EXPECT_EQ(TypeConverter<integer>::from_binary(two_fifty_six), 256);

    std::vector<byte> int4(4, 0);
    int4[3] = static_cast<byte>(7);
    EXPECT_EQ(TypeConverter<integer>::from_binary(int4), 7);

    std::vector<byte> int2(2, 0);
    int2[1] = static_cast<byte>(42); // BE 42
    EXPECT_EQ(TypeConverter<integer>::from_binary(int2), 42);
}

// A negative int8 on the wire is all-0xFF in the high octets; the decoder must
// sign-extend, not read four zero octets (which would yield a bogus 0 or 0xFFFFFFFF).
TEST(TypeConverterIntegerBinary, NegativeInt8SignExtendsToInt32) {
    // -1 == 0xFFFFFFFFFFFFFFFF
    std::vector<byte> neg_one(8, static_cast<byte>(0xFF));
    EXPECT_EQ(TypeConverter<integer>::from_binary(neg_one), -1);

    // -256 == 0xFFFFFFFFFFFFFF00
    std::vector<byte> neg_256(8, static_cast<byte>(0xFF));
    neg_256[7] = static_cast<byte>(0x00);
    EXPECT_EQ(TypeConverter<integer>::from_binary(neg_256), -256);

    // int4 -1 (4-byte 0xFFFFFFFF) decodes to -1.
    std::vector<byte> int4_neg(4, static_cast<byte>(0xFF));
    EXPECT_EQ(TypeConverter<integer>::from_binary(int4_neg), -1);

    // int2 -42 (BE 0xFFD6) decodes to -42 through the smallint reader.
    std::vector<byte>  int2_neg(2, 0);
    const std::int16_t be = static_cast<std::int16_t>(htons(static_cast<std::uint16_t>(-42)));
    std::memcpy(int2_neg.data(), &be, sizeof(be));
    EXPECT_EQ(TypeConverter<integer>::from_binary(int2_neg), -42);
}

// bigint decode preserves the full 64-bit range (no int32 narrowing).
TEST(TypeConverterIntegerBinary, BigintDecodesFullRange) {
    std::vector<byte> max(8, 0);
    const bigint      be = static_cast<bigint>(qb::endian::to_big_endian(std::numeric_limits<bigint>::max()));
    std::memcpy(max.data(), &be, sizeof(be));
    EXPECT_EQ(TypeConverter<bigint>::from_binary(max), std::numeric_limits<bigint>::max());

    std::vector<byte> neg(8, 0);
    const bigint      be2 = static_cast<bigint>(qb::endian::to_big_endian(static_cast<bigint>(-9000000000LL)));
    std::memcpy(neg.data(), &be2, sizeof(be2));
    EXPECT_EQ(TypeConverter<bigint>::from_binary(neg), -9000000000LL);
}

// ===========================================================================
// text-OID from_text round-trips (text-routed types are decoded via from_text).
// ===========================================================================

TEST(TypeConverterFromText, TextRoutedTypesParseExactValues) {
    EXPECT_EQ(TypeConverter<std::string>::from_text("hello"), "hello");
    EXPECT_EQ(TypeConverter<integer>::from_text("-2147483648"), std::numeric_limits<integer>::min());
    EXPECT_EQ(TypeConverter<integer>::from_text("2147483647"), std::numeric_limits<integer>::max());
    EXPECT_EQ(TypeConverter<smallint>::from_text("-32768"), std::numeric_limits<smallint>::min());
    EXPECT_EQ(TypeConverter<bigint>::from_text("9223372036854775807"), std::numeric_limits<bigint>::max());
    EXPECT_TRUE(TypeConverter<bool>::from_text("t"));
    EXPECT_FALSE(TypeConverter<bool>::from_text("f"));
}

// Out-of-range text must throw rather than silently wrap (smallint narrowing guard).
TEST(TypeConverterFromText, SmallintOutOfRangeThrows) {
    EXPECT_THROW((void) TypeConverter<smallint>::from_text("40000"), std::exception);
}

// ===========================================================================
// Binary NUMERIC codec — ground-truth anchored (decode + round-trip).
// ===========================================================================

TEST(TypeConverterNumericBinary, DecodesServerSendBytes) {
    for (const auto &c : qb::pg::test::gt::numeric::finite) {
        const auto    bytes = hex_to_bytes(c.hex);
        const numeric got   = TypeConverter<numeric>::from_binary(bytes);
        EXPECT_EQ(got.str(), c.expect) << "NUMERIC decode mismatch for " << c.hex;
    }
}

TEST(TypeConverterNumericBinary, DecodesSpecialSignWords) {
    for (const auto &c : qb::pg::test::gt::numeric::specials) {
        const auto    bytes = hex_to_bytes(c.hex);
        const numeric got   = TypeConverter<numeric>::from_binary(bytes);
        EXPECT_EQ(got.str(), c.expect) << "NUMERIC special decode mismatch for " << c.hex;
    }
}

// Encode -> decode through the framed (length-prefixed) to_binary path: the from_binary
// length-prefix sniff must strip it and recover the canonical text.
TEST(TypeConverterNumericBinary, FramedToBinaryRoundTrips) {
    for (const char *text : {"123456789.0123456789", "-12.5", "0.10", "100.00"}) {
        std::vector<byte> buf;
        TypeConverter<numeric>::to_binary(numeric(text), buf); // emits [int32 len][value]
        EXPECT_EQ(TypeConverter<numeric>::from_binary(buf).str(), text);
    }
}

// ===========================================================================
// message framing.
// ===========================================================================

TEST(ProtocolMessageTags, FrontendAndBackendSets) {
    EXPECT_TRUE(message::frontend_tags().count(query_tag));
    EXPECT_TRUE(message::frontend_tags().count(sync_tag));
    EXPECT_TRUE(message::frontend_tags().count(copy_fail_tag));
    EXPECT_FALSE(message::frontend_tags().count(ready_for_query_tag));

    EXPECT_TRUE(message::backend_tags().count(ready_for_query_tag));
    EXPECT_TRUE(message::backend_tags().count(notification_resp_tag));
    EXPECT_TRUE(message::backend_tags().count(copy_in_response_tag));
    EXPECT_FALSE(message::backend_tags().count(query_tag));
}

TEST(ProtocolMessage, BufferEncodesLengthMatchingSize) {
    message m(query_tag);
    m.write(std::string("SELECT 1"));
    (void) m.buffer();
    EXPECT_EQ(static_cast<size_t>(m.length()), m.size());
}

// A text the protocol ends with a null byte cannot hold one: the refusal names the text and says where, and leaves the message
// as it was (Huly QB-1284).
TEST(ProtocolMessage, ATextThatHoldsANullByteIsRefusedByName) {
    message m(query_tag);
    for (std::size_t at : {0u, 3u, 7u}) {
        std::string text = "SELECT 1";
        text[at]         = '\0';
        try {
            m.write(text, "the query");
            FAIL() << "written, with a null byte at " << at;
        } catch (error::client_error const &e) {
            EXPECT_EQ(std::string{e.what()}, "the query holds a null byte, at offset " + std::to_string(at) + ": PostgreSQL ends a text there");
        }
        EXPECT_THROW(m.write(text), error::client_error);
        EXPECT_EQ(m.size(), 4u) << "nothing of it is written";
    }
    m.write("SELECT 1", "the query");
    m.write_sv(std::string_view("\0\1", 2)); // bytes, not a text
    EXPECT_EQ(m.size(), 4u + 9u + 2u);
}

// What a message's length cannot say is refused before a byte of it is read: these views claim more than their one byte.
TEST(ProtocolMessage, MoreBytesThanTheLengthCanSayAreRefusedByName) {
    static_assert(sizeof(std::size_t) == 8);
    constexpr std::size_t most = 0x7FFFFFFF;
    message               m(query_tag); // 4 bytes: the length itself
    const char            byte    = 'x';
    const auto            refusal = [&](auto &&write) -> std::string {
        try {
            write();
        } catch (error::client_error const &e) {
            return e.what();
        }
        return "written";
    };
    EXPECT_EQ(refusal([&] { m.write(std::string_view(&byte, most - 4), "the query"); }).rfind("the query: ", 0), 0u);
    EXPECT_EQ(refusal([&] { m.write(std::string_view(&byte, most * 3), "the query"); }).rfind("the query: ", 0), 0u);
    EXPECT_EQ(refusal([&] { m.write_sv(std::string_view(&byte, most - 3), "the parameters"); }).rfind("the parameters: ", 0), 0u);
    EXPECT_EQ(m.size(), 4u);
}

// The value no length field can say is named by the number its statement gives it, whatever comes before and after it.
TEST(ProtocolMessage, AParameterTooLongForItsLengthIsNamedByItsNumber) {
    const char             byte = 'x';
    const std::string_view endless(&byte, std::size_t{1} << 31);
    const auto             refusal = [](auto &&...values) -> std::string {
        try {
            QueryParams params{std::forward<decltype(values)>(values)...};
        } catch (std::length_error const &e) {
            return e.what();
        }
        return "bound";
    };
    EXPECT_NE(refusal(endless).find("parameter $1 "), std::string::npos) << refusal(endless);
    EXPECT_NE(refusal(1, std::string("two"), endless, 4).find("parameter $3 "), std::string::npos);
    EXPECT_NE(refusal(std::vector<std::string>{"a", "b"}, endless).find("parameter $3 "), std::string::npos)
        << "each text of the vector is one";
}

TEST(ProtocolMessage, DiscardRemainingSkipsRestOfPayload) {
    message m(query_tag);
    m.write(std::string("ab"));
    m.reset_read();
    char c{};
    ASSERT_TRUE(m.read(c));
    EXPECT_EQ(c, 'a');
    m.discard_remaining();
    EXPECT_FALSE(m.read(c));
}

TEST(ProtocolMessage, ReadStringThenDiscardRemaining) {
    message m(query_tag);
    m.write(std::string("hello"));
    m.reset_read();
    std::string prefix;
    ASSERT_TRUE(m.read(prefix, 2));
    EXPECT_EQ(prefix, "he");
    m.discard_remaining();
    std::string tail;
    EXPECT_FALSE(m.read(tail));
}

TEST(ProtocolMessage, SmallintRoundTrip) {
    message m(query_tag);
    m.write(static_cast<smallint>(-42));
    m.write(static_cast<smallint>(1000));
    m.reset_read();
    smallint a{};
    smallint b{};
    ASSERT_TRUE(m.read(a));
    ASSERT_TRUE(m.read(b));
    EXPECT_EQ(a, -42);
    EXPECT_EQ(b, 1000);
}

// A short read of a smallint must fail AND leave the destination untouched. The
// RowDescription handler relies on exactly this: it initializes the column count,
// checks the read result, and bails — otherwise a truncated RowDescription (whose
// length the server controls) would feed an indeterminate count into reserve()/the
// field loop.
TEST(ProtocolMessage, SmallintShortReadFailsAndLeavesTargetUntouched) {
    message m(query_tag);
    m.write(static_cast<char>(0x00)); // one byte only; smallint needs two
    m.reset_read();
    smallint col_cnt = -12345; // sentinel
    EXPECT_FALSE(m.read(col_cnt));
    EXPECT_EQ(col_cnt, -12345);
}

TEST(ProtocolMessage, IntegerRoundTrip) {
    message m(query_tag);
    m.write(static_cast<integer>(0x7FFFFFFFL));
    m.reset_read();
    integer v{};
    ASSERT_TRUE(m.read(v));
    EXPECT_EQ(v, 0x7FFFFFFFL);
}

// A DataRow whose declared field length exceeds the bytes remaining in the
// (fully-buffered) message body must be rejected, not over-read off the heap.
TEST(ProtocolMessage, DataRowRejectsOversizedFieldLength) {
    message m(data_row_tag);
    m.write(static_cast<smallint>(1));   // 1 column
    m.write(static_cast<integer>(1000)); // claims 1000 bytes...
    m.write('a');                        // ...but only 1 byte follows
    (void) m.buffer();
    m.reset_read();
    row_data row;
    EXPECT_FALSE(m.read(row)); // rejected, no OOB read / crash
}

// A DataRow with a negative column count must be rejected, not converted to a
// huge size_t in reserve()/resize() (which previously threw bad_alloc).
TEST(ProtocolMessage, DataRowRejectsNegativeColumnCount) {
    message m(data_row_tag);
    m.write(static_cast<smallint>(-1)); // negative column count
    (void) m.buffer();
    m.reset_read();
    row_data row;
    EXPECT_FALSE(m.read(row));
}

// ===========================================================================
// DataRow short-body guard — the 4-byte length field + 2-byte column count minimum.
// ===========================================================================

namespace {
/// Redirects `std::cerr` into a buffer for its lifetime, so a test can assert that a parse
/// wrote nothing to it. gtest reports its own failures on stdout, which stays untouched.
class cerr_capture {
    std::ostringstream _sink;
    std::streambuf    *_saved;

public:
    cerr_capture()
        : _saved(std::cerr.rdbuf(_sink.rdbuf())) {}
    ~cerr_capture() {
        std::cerr.rdbuf(_saved);
    }
    cerr_capture(cerr_capture const &)            = delete;
    cerr_capture &operator=(cerr_capture const &) = delete;

    /// Everything written to `std::cerr` since construction.
    [[nodiscard]] std::string
    str() const {
        return _sink.str();
    }
};
} // namespace

// A DataRow body that cannot even hold its own 4-byte length field plus the 2-byte column count
// is malformed and must be rejected — SILENTLY. Both bodies below are also caught downstream by
// the column-count read, so the stderr silence is what this test uniquely pins: the guard replaced
// an `assert` (compiled out of release builds) preceded by an unconditional `std::cerr` write, i.e.
// a synchronous unbuffered write from the I/O thread that a hostile or buggy server could drive at
// will, and which in release was the only trace a malformed row left.
TEST(ProtocolMessage, DataRowRejectsBodyShorterThanColumnCountSilently) {
    for (const std::size_t body : {std::size_t{4}, std::size_t{5}}) {
        message m(data_row_tag);
        if (body == 5)
            m.write(static_cast<char>(0x00)); // one stray byte: still one short of the column count
        (void) m.buffer();
        ASSERT_EQ(static_cast<std::size_t>(m.length()), body);
        ASSERT_EQ(m.size(), body); // fully-buffered message: declared length == bytes present
        m.reset_read();

        row_data    row;
        bool        accepted = true;
        std::string noise;
        {
            cerr_capture captured;
            accepted = m.read(row);
            noise    = captured.str();
        }
        EXPECT_FALSE(accepted) << "a " << body << "-byte DataRow body was accepted";
        EXPECT_TRUE(noise.empty()) << "parsing a " << body << "-byte DataRow wrote to stderr: " << noise;
        EXPECT_TRUE(row.empty());
    }
}

// The rejected parse must leave the caller's row untouched: `read()` swaps its temporary in only
// on success, so a malformed message cannot clobber the row already held.
TEST(ProtocolMessage, DataRowShortBodyLeavesDestinationRowUntouched) {
    message good(data_row_tag);
    good.write(static_cast<smallint>(1)); // 1 column
    good.write(static_cast<integer>(2));  // 2 bytes
    good.write('h');
    good.write('i');
    (void) good.buffer();
    good.reset_read();
    row_data row;
    ASSERT_TRUE(good.read(row));
    ASSERT_EQ(row.size(), 1u);

    message truncated(data_row_tag);
    truncated.write(static_cast<char>(0x00)); // 5-byte body, one short of the column count
    (void) truncated.buffer();
    truncated.reset_read();
    EXPECT_FALSE(truncated.read(row));
    EXPECT_EQ(row.size(), 1u) << "the rejected DataRow clobbered the row the caller already held";
    EXPECT_FALSE(row.is_null(0));
}

// Positive control for the guard's boundary. `len == 6` — the 4-byte length field plus an Int16
// column count of zero — is the SMALLEST LEGAL DataRow body and must be ACCEPTED: without this,
// the rejection test above cannot tell a correct bound from an off-by-one that eats valid rows.
TEST(ProtocolMessage, DataRowAcceptsMinimalZeroColumnBody) {
    message m(data_row_tag);
    m.write(static_cast<smallint>(0)); // zero columns
    (void) m.buffer();
    ASSERT_EQ(static_cast<std::size_t>(m.length()), sizeof(integer) + sizeof(smallint));
    m.reset_read();

    row_data row;
    EXPECT_TRUE(m.read(row));
    EXPECT_EQ(row.size(), 0u);
    EXPECT_TRUE(row.empty());
}

// A well-formed DataRow still round-trips: one NULL column and one value.
TEST(ProtocolMessage, DataRowValidRoundTrip) {
    message m(data_row_tag);
    m.write(static_cast<smallint>(2)); // 2 columns
    m.write(static_cast<integer>(-1)); // col 0 = NULL
    m.write(static_cast<integer>(3));  // col 1 = 3 bytes
    m.write('a');
    m.write('b');
    m.write('c');
    (void) m.buffer();
    m.reset_read();
    row_data row;
    ASSERT_TRUE(m.read(row));
    EXPECT_EQ(row.size(), 2u);
    EXPECT_TRUE(row.is_null(0));
    EXPECT_FALSE(row.is_null(1));
}

// A DataRow truncated mid-row (the per-field int32 length itself is cut short)
// must fail the field-length read, not over-read (distinct from the oversized and
// negative-count cases above, which fail earlier checks).
TEST(ProtocolMessage, DataRowRejectsTruncatedFieldLengthRead) {
    message m(data_row_tag);
    m.write(static_cast<smallint>(2)); // 2 columns
    m.write(static_cast<integer>(3));  // col0 length = 3
    m.write('a');
    m.write('b');
    m.write('c'); // col0 data
    m.write('x'); // only 1 of col1's 4 length bytes
    (void) m.buffer();
    m.reset_read();
    row_data row;
    EXPECT_FALSE(m.read(row));
}

// A field length below -1 is a protocol violation (only -1 == SQL NULL and >= 0
// are valid), rejected rather than treated as a huge size.
TEST(ProtocolMessage, DataRowRejectsInvalidNegativeFieldLength) {
    message m(data_row_tag);
    m.write(static_cast<smallint>(1)); // 1 column
    m.write(static_cast<integer>(-2)); // length < -1
    (void) m.buffer();
    m.reset_read();
    row_data row;
    EXPECT_FALSE(m.read(row));
}

// The move constructor transfers the framed payload (tag + body).
TEST(ProtocolMessage, MoveConstructorPreservesPayload) {
    message src(query_tag);
    src.write(std::string("SELECT 1"));
    (void) src.buffer();
    const auto len = src.length();

    message dst(std::move(src));
    EXPECT_EQ(dst.tag(), query_tag);
    EXPECT_EQ(dst.length(), len);
}

// A default-constructed (empty-payload) message reports the empty tag.
TEST(ProtocolMessage, DefaultMessageReportsEmptyTag) {
    message m;
    EXPECT_EQ(m.tag(), empty_tag);
}

// remaining() is empty once the read cursor has consumed the whole payload.
TEST(ProtocolMessage, RemainingIsEmptyAfterConsumingPayload) {
    message m(query_tag);
    m.write('a');
    m.reset_read();
    char c{};
    ASSERT_TRUE(m.read(c));
    EXPECT_TRUE(m.remaining().empty());
}

// A short read of an integer (fewer than 4 bytes) fails and leaves the target
// untouched (the integer analogue of the existing smallint short-read test).
TEST(ProtocolMessage, IntegerShortReadFailsAndLeavesTargetUntouched) {
    message m(query_tag);
    m.write(static_cast<char>(0x00)); // one byte; integer needs four
    m.reset_read();
    integer sentinel = -98765;
    EXPECT_FALSE(m.read(sentinel));
    EXPECT_EQ(sentinel, -98765);
}

// read(string, n) asking for more bytes than remain fails.
TEST(ProtocolMessage, ReadFixedStringInsufficientBytesFails) {
    message m(query_tag);
    m.write(std::string("ab"));
    m.reset_read();
    std::string s;
    EXPECT_FALSE(m.read(s, 5)); // only 2 bytes available
}

// row_data bounds: a default row is empty and any index is out of range.
TEST(ProtocolRowData, EmptyRowRejectsIndexAccess) {
    row_data a;
    EXPECT_TRUE(a.empty());
    EXPECT_EQ(a.size(), 0u);
    EXPECT_THROW(a.is_null(0), std::out_of_range);
}

// swap() exchanges row contents.
TEST(ProtocolRowData, SwapExchangesContents) {
    message m(data_row_tag);
    m.write(static_cast<smallint>(1));
    m.write(static_cast<integer>(2));
    m.write('h');
    m.write('i');
    (void) m.buffer();
    m.reset_read();
    row_data populated;
    ASSERT_TRUE(m.read(populated));
    ASSERT_EQ(populated.size(), 1u);

    row_data empty;
    populated.swap(empty);
    EXPECT_TRUE(populated.empty()); // contents moved out
    EXPECT_EQ(empty.size(), 1u);    // contents moved in
    EXPECT_FALSE(empty.is_null(0));
}

// notice_message::field() maps known single-byte codes to members and rejects
// an unknown code.
TEST(ProtocolNoticeMessage, FieldMapsKnownCodeAndRejectsUnknown) {
    notice_message n;
    n.field('S') = "ERROR"; // 'S' -> severity
    EXPECT_EQ(n.severity, "ERROR");
    EXPECT_THROW(n.field('Z'), std::runtime_error); // unknown code
}

// Every field code of an ErrorResponse decodes into the shared server_error_fields -- V, the
// non-localized severity, included -- and a db_error built from them keeps them all (Huly QB-108).
TEST(ProtocolNoticeMessage, DecodesEveryErrorFieldIntoTheSharedStruct) {
    const std::pair<char, std::string> fields[] = {
        {'S', "ERREUR"},
        {'V', "ERROR"},
        {'C', "23505"},
        {'M', "duplicate"},
        {'D', "Key (id)=(1) exists."},
        {'H', "the hint"},
        {'P', "8"},
        {'p', "3"},
        {'q', "SELECT 1"},
        {'W', "the context"},
        {'s', "public"},
        {'t', "t"},
        {'c', "id"},
        {'d', "int4"},
        {'n', "t_pkey"},
        {'F', "nbtinsert.c"},
        {'L', "666"},
        {'R', "_bt_check_unique"}
    };
    message m(execute_tag); // 'E': Execute out, ErrorResponse in
    for (auto const &[code, value] : fields) {
        m.write(code);
        m.write(value);
    }
    m.write('\0');
    (void) m.buffer();
    m.reset_read();
    notice_message n;
    ASSERT_TRUE(m.read(n));
    const server_error_fields &f = n;
    EXPECT_EQ(f.severity, "ERREUR");
    EXPECT_EQ(f.severity_nonlocalized, "ERROR");
    EXPECT_EQ(f.sqlstate, "23505");
    EXPECT_EQ(f.message, "duplicate");
    EXPECT_EQ(f.detail, "Key (id)=(1) exists.");
    EXPECT_EQ(f.hint, "the hint");
    EXPECT_EQ(f.position, "8");
    EXPECT_EQ(f.internal_position, "3");
    EXPECT_EQ(f.internal_query, "SELECT 1");
    EXPECT_EQ(f.where, "the context");
    EXPECT_EQ(f.schema_name, "public");
    EXPECT_EQ(f.table_name, "t");
    EXPECT_EQ(f.column_name, "id");
    EXPECT_EQ(f.data_type_name, "int4");
    EXPECT_EQ(f.constraint_name, "t_pkey");
    EXPECT_EQ(f.file_name, "nbtinsert.c");
    EXPECT_EQ(f.line, "666");
    EXPECT_EQ(f.routine, "_bt_check_unique");

    const error::query_error err(std::make_shared<const server_error_fields>(f));
    EXPECT_STREQ(err.what(), "duplicate");
    EXPECT_EQ(err.severity, "ERREUR");
    EXPECT_EQ(err.code, "23505");
    EXPECT_EQ(err.sqlstate, sqlstate::unique_violation);
    EXPECT_EQ(err.detail, "Key (id)=(1) exists.");
    EXPECT_EQ(err.severity_nonlocalized(), "ERROR");
    EXPECT_EQ(err.hint(), "the hint");
    EXPECT_EQ(err.position(), "8");
    EXPECT_EQ(err.internal_position(), "3");
    EXPECT_EQ(err.internal_query(), "SELECT 1");
    EXPECT_EQ(err.where(), "the context");
    EXPECT_EQ(err.schema_name(), "public");
    EXPECT_EQ(err.table_name(), "t");
    EXPECT_EQ(err.column_name(), "id");
    EXPECT_EQ(err.data_type_name(), "int4");
    EXPECT_EQ(err.constraint_name(), "t_pkey");
    EXPECT_EQ(err.file_name(), "nbtinsert.c");
    EXPECT_EQ(err.line(), "666");
    EXPECT_EQ(err.routine(), "_bt_check_unique");

    const error::db_error sliced = err; // the base keeps them: they live in the shared struct
    EXPECT_EQ(sliced.server_fields(), err.server_fields());
    EXPECT_EQ(sliced.constraint_name(), "t_pkey");
    // Its message too, which no copy asks memory for: MSVC's std::exception copies its own text, and drops it when that
    // memory is refused.
    EXPECT_EQ(static_cast<void const *>(sliced.what()), sliced.server_fields()->message.c_str());

    const error::client_error local{"local"};
    EXPECT_STREQ(local.what(), "local");
    EXPECT_EQ(local.server_fields(), nullptr);
    EXPECT_TRUE(local.hint().empty());
    EXPECT_TRUE(local.routine().empty());
}

namespace protocol_message_codec_test {
/// db_error's layout before Huly QB-108, plus the one member it gained.
struct db_error_layout : std::runtime_error {
    std::string                                severity;
    std::string                                code;
    std::string                                detail;
    sqlstate::code                             state;
    std::shared_ptr<const server_error_fields> fields;
};
} // namespace protocol_message_codec_test

// The rich error costs one shared_ptr per db_error (16 bytes on a 64-bit target), allocated only
// for a server error: the size every Reply<T> carries grows by exactly that (Huly QB-108).
static_assert(sizeof(error::db_error) == sizeof(protocol_message_codec_test::db_error_layout));
static_assert(sizeof(std::shared_ptr<const server_error_fields>) == 2 * sizeof(void *));

// pack() appends the SECOND message's full wire bytes (tag + length + body) after the
// first message's framed bytes. Was EXPECT_GE(n,10): now decode the embedded Sync
// header — verifying both messages are present, in order, with correct framing.
TEST(ProtocolMessage, PackAppendsSecondMessageWireBytes) {
    message fail(copy_fail_tag);
    fail.write(std::string("err")); // "err\0" -> 4 body bytes
    const auto first_length = static_cast<std::size_t>(([&] {
        (void) fail.buffer();
        return fail.length();
    })());

    message sync(sync_tag);
    fail.pack(sync);

    auto                      r = fail.buffer();
    std::vector<std::uint8_t> wire(r.first, r.second);

    // First message: tag at offset 0, then its int32 length (== body bytes, excl. tag).
    ASSERT_GE(wire.size(), 5u);
    EXPECT_EQ(wire[0], static_cast<std::uint8_t>(copy_fail_tag));
    std::uint32_t len0 = 0;
    std::memcpy(&len0, wire.data() + 1, sizeof(len0));
    EXPECT_EQ(ntohl(len0), static_cast<std::uint32_t>(first_length));

    // Embedded Sync begins right after the first message: 1 tag byte + first_length body.
    const std::size_t sync_off = 1 + first_length;
    ASSERT_GE(wire.size(), sync_off + 5);
    EXPECT_EQ(wire[sync_off], static_cast<std::uint8_t>(sync_tag));
    std::uint32_t sync_len = 0;
    std::memcpy(&sync_len, wire.data() + sync_off + 1, sizeof(sync_len));
    EXPECT_EQ(ntohl(sync_len), 4u); // Sync has no body: length field counts only itself (4).
    // The packed buffer ends exactly at the end of the Sync message.
    EXPECT_EQ(wire.size(), sync_off + 1 + 4);
}

TEST(ProtocolMessage, ResetReadOnHeaderOnlyMessage) {
    message m(query_tag);
    ASSERT_LE(m.buffer_size(), 5U);
    m.reset_read();
    char c{};
    EXPECT_FALSE(m.read(c));
}

// ===========================================================================
// parse_header_attributes (pgsql.cpp) — the key=value[,;] attribute parser used
// to decode SASL/SCRAM auth header fields. Global-namespace free function
// declared in pgsql.h. Drives the name/value/quoted/ignore state machine and
// the control-char + max-length guards.
// ===========================================================================

namespace {
qb::icase_unordered_map<std::string>
parse_attrs(const std::string &s) {
    return ::parse_header_attributes(s.c_str(), s.size());
}
} // namespace

TEST(ParseHeaderAttributes, SimpleKeyValuePairs) {
    auto d = parse_attrs("r=abc,s=def,i=4096");
    EXPECT_EQ(d.at("r"), "abc");
    EXPECT_EQ(d.at("s"), "def");
    EXPECT_EQ(d.at("i"), "4096");
}

TEST(ParseHeaderAttributes, SemicolonAndCommaSeparators) {
    // ';' as a separator in NAME state with a pending (value-less) name, and as a
    // value terminator. Drives the name-terminator emplace (line 48) and the
    // value ';'/',' end branch.
    auto d = parse_attrs("k1=v1;k2=v2");
    EXPECT_EQ(d.at("k1"), "v1");
    EXPECT_EQ(d.at("k2"), "v2");
}

TEST(ParseHeaderAttributes, EmptyValueAndEmptyNameTokens) {
    // "a=" -> key with empty value; a stray ";;" yields empty names that are skipped.
    auto d = parse_attrs("a=;;b=2");
    EXPECT_EQ(d.at("a"), "");
    EXPECT_EQ(d.at("b"), "2");
}

TEST(ParseHeaderAttributes, LeadingWhitespaceInNameAndValueIgnored) {
    // Spaces in NAME state are skipped; leading unquoted whitespace in VALUE is
    // ignored until the first non-space (the `*ptr != ' ' || !value.empty()` guard).
    auto d = parse_attrs(" key =  value ");
    EXPECT_EQ(d.at("key"), "value ");
}

TEST(ParseHeaderAttributes, QuotedValuePreservesDelimitersThenIgnoresTrailing) {
    // A quoted value keeps the embedded ',' and ';'; after the closing quote the
    // parser enters IGNORE state and drops everything until the next ',' / ';'
    // (lines 90-111). Then a fresh attribute resumes.
    auto d = parse_attrs("k='a,b;c' junk , n=2");
    EXPECT_EQ(d.at("k"), "a,b;c");
    EXPECT_EQ(d.at("n"), "2");
}

TEST(ParseHeaderAttributes, DoubleQuotedValue) {
    auto d = parse_attrs("k=\"hello world\"");
    EXPECT_EQ(d.at("k"), "hello world");
}

TEST(ParseHeaderAttributes, QuoteCharMidUnquotedValueIsLiteral) {
    // A quote that appears after value bytes already accumulated is treated as a
    // literal value character (the `attribute_value.empty()` else-branch, line 79).
    auto d = parse_attrs("k=ab'cd");
    EXPECT_EQ(d.at("k"), "ab'cd");
}

TEST(ParseHeaderAttributes, ControlCharInNameThrows) {
    // A control byte in the attribute name trips the guard (line 55-56).
    std::string s = "ke\x01y=v";
    EXPECT_THROW(::parse_header_attributes(s.c_str(), s.size()), std::runtime_error);
}

TEST(ParseHeaderAttributes, ControlCharInUnquotedValueThrows) {
    // A control byte in an unquoted value trips the value guard (line 85-86).
    std::string s = "k=va\x02lue";
    EXPECT_THROW(::parse_header_attributes(s.c_str(), s.size()), std::runtime_error);
}

TEST(ParseHeaderAttributes, LastAttributeFlushedAtEndOfString) {
    // No trailing separator: the final attribute is emplaced after the loop.
    auto d = parse_attrs("only=tail");
    EXPECT_EQ(d.at("only"), "tail");
}

int
main(int argc, char **argv) {
    testing::InitGoogleTest(&argc, argv);
    return qb::pg::test::run_all_tests();
}
