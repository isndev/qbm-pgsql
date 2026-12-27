/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 */

/** @file callable-ownership.cpp
 * @brief Unit: what a statement of the callback API keeps of the callable it is given (Huly QB-1284).
 *
 * A statement calls back when its answer comes, after the call that queued it has returned -- in an actor, after the
 * handler that queued it has returned. The statement owns a copy of a name or refuses it. A temporary moves in
 * and `std::ref` shares the caller's object. The three subscription success callbacks still copy any copyable name.
 * Every function of the callback API is a case here, once for each callable it takes. Each statement is queued
 * on a root that has no server, its caller's object destroyed once the statement is seen to hold one of its own -- a
 * count the callable keeps outside itself, asserted before the original ends --, then answered by hand. The caller's
 * object is declared before the root: a root that goes may call what its statements hold -- a `then` does, a block
 * that rolls back does --, and should a statement hold a reference, the assertion says so and the root goes first.
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include <gtest/gtest.h>
#include <qbm/pgsql/pgsql.h>

namespace callable_ownership_test {

using qb::detail::callable_refusal;
using qb::detail::ownable_callable;
using qb::detail::owned_callable_t;
using qb::detail::refusal_of_callable;
using qb::pg::discard_error;
using qb::pg::discard_prepare;
using qb::pg::discard_query;
using qb::pg::detail::PreparedQuery;
using qb::pg::detail::PreparedStorage;
using qb::pg::detail::QueryParams;
using qb::pg::detail::Transaction;

/// A connection with no server: what is queued on it stays queued until a case answers it.
class Root final : public Transaction {
public:
    explicit Root(PreparedStorage &storage)
        : Transaction(storage) {}
};

/// A connection whose handle is down: a statement is refused inside the call that would queue it.
class DownRoot final : public Transaction {
public:
    explicit DownRoot(PreparedStorage &storage)
        : Transaction(storage) {}

    [[nodiscard]] bool
    is_connection_usable() const noexcept override {
        return false;
    }
};

/// The storage of a root, with the statement `p` prepared: what the cases of a prepared statement execute.
struct Prepared {
    PreparedStorage storage;

    Prepared() {
        (void) storage.push(PreparedQuery{"p", "SELECT 1", {}, {}});
    }
};

/// What happened to the objects of one callable, written by them as it happens and read by the case alone: its
/// copies, its moves, how many are alive, their calls together. No case reads a callable to learn whether it is alive.
struct Counts {
    int              copies = 0;
    int              moves  = 0;
    int              alive  = 0;
    int              calls  = 0;
    int              made   = 0; ///< the serial of the last Counted made
    std::vector<int> called;     ///< serials of the objects called
    std::vector<int> ended;      ///< the serials of the Counted destroyed, in the order of their ends
};

/// A callable called with `Args`, with calls recorded by object in the external log.
template <typename... Args>
class Counted {
    Counts *_counts;
    int     _serial;

public:
    explicit Counted(Counts &counts)
        : _counts(&counts)
        , _serial(++counts.made) {
        ++_counts->alive;
    }
    Counted(Counted const &other)
        : _counts(other._counts)
        , _serial(++other._counts->made) {
        ++_counts->alive;
        ++_counts->copies;
    }
    Counted(Counted &&other) noexcept
        : _counts(other._counts)
        , _serial(++other._counts->made) {
        ++_counts->alive;
        ++_counts->moves;
    }
    Counted &operator=(Counted const &) = delete;
    Counted &operator=(Counted &&)      = delete;
    ~Counted() {
        --_counts->alive;
        _counts->ended.push_back(_serial);
    }

    void
    operator()(Args...) const {
        _counts->called.push_back(_serial);
        ++_counts->calls;
    }
    [[nodiscard]] int
    own_calls() const noexcept {
        return static_cast<int>(std::count(_counts->called.begin(), _counts->called.end(), _serial));
    }
};

/// A success callable that throws, counted as any other.
struct Throwing : Counted<Transaction &> {
    using Counted<Transaction &>::Counted;

    void
    operator()(Transaction &tr) const {
        Counted<Transaction &>::operator()(tr);
        throw std::runtime_error("the callable threw");
    }
};

/// A callable that can be moved, never copied: what a lambda that captures a std::unique_ptr is.
template <typename... Args>
class Movable {
    Counts *_counts;
    int     _own_calls = 0;

public:
    explicit Movable(Counts &counts)
        : _counts(&counts) {}
    Movable(Movable const &) = delete;
    Movable(Movable &&other) noexcept
        : _counts(other._counts) {
        ++_counts->moves;
    }
    Movable &operator=(Movable const &) = delete;
    Movable &operator=(Movable &&)      = delete;

    void
    operator()(Args...) {
        ++_own_calls;
        ++_counts->calls;
    }
    [[nodiscard]] int
    own_calls() const noexcept {
        return _own_calls;
    }
};

/// A callable that can be neither copied nor moved.
template <typename... Args>
struct Pinned {
    int calls = 0;

    Pinned()                          = default;
    Pinned(Pinned const &)            = delete;
    Pinned &operator=(Pinned const &) = delete;

    void
    operator()(Args...) {
        ++calls;
    }
};

/// A callable that copies and cannot be moved.
template <typename... Args>
class CopiedOnly {
    Counts *_counts;

public:
    explicit CopiedOnly(Counts &counts)
        : _counts(&counts) {
        ++_counts->alive;
    }
    // A non-const name must use the const copy selected by to_own.
    CopiedOnly(CopiedOnly &) = delete;
    CopiedOnly(CopiedOnly const &other)
        : _counts(other._counts) {
        ++_counts->alive;
        ++_counts->copies;
    }
    CopiedOnly(CopiedOnly &&)                 = delete;
    CopiedOnly &operator=(CopiedOnly const &) = delete;
    ~CopiedOnly() {
        --_counts->alive;
    }

    void
    operator()(Args...) const {
        ++_counts->calls;
    }
};

/// A callable whose call is const: what a constant name has to be -- a function reads the shape of the name it is given.
template <typename... Args>
class Steady {
    Counts *_counts;

public:
    explicit Steady(Counts &counts)
        : _counts(&counts) {
        ++_counts->alive;
    }
    Steady(Steady const &other)
        : _counts(other._counts) {
        ++_counts->alive;
        ++_counts->copies;
    }
    Steady(Steady &&other) noexcept
        : _counts(other._counts) {
        ++_counts->alive;
        ++_counts->moves;
    }
    Steady &operator=(Steady const &) = delete;
    Steady &operator=(Steady &&)      = delete;
    ~Steady() {
        --_counts->alive;
    }

    void
    operator()(Args...) const {
        ++_counts->calls;
    }
};

/// Which of a callable's two calls answered: the one of a plain object, or the one of a const object.
struct Called {
    int plain    = 0;
    int constant = 0;
};

/// A callable whose call differs with the object it is made on.
template <typename... Args>
class Qualified {
    Called *_called;

public:
    explicit Qualified(Called &called)
        : _called(&called) {}

    void
    operator()(Args...) & {
        ++_called->plain;
    }
    void
    operator()(Args...) const & {
        ++_called->constant;
    }
};

/// A callable only a const object can call: through 3.3.0 a const name of it compiled, and so did `std::move` of one.
template <typename... Args>
struct ConstOnly {
    void
         operator()(Args...) const      &{}
    void operator()(Args...) & = delete;
};

/// A callable whose destructor may throw, by its declaration; it never does. It copies and declares no move.
template <typename... Args>
class Risky {
    Counts *_counts;

public:
    explicit Risky(Counts &counts)
        : _counts(&counts) {
        ++_counts->alive;
    }
    Risky(Risky const &other)
        : _counts(other._counts) {
        ++_counts->alive;
        ++_counts->copies;
    }
    ~Risky() noexcept(false) {
        --_counts->alive;
    }

    void
    operator()(Args...) const {
        ++_counts->calls;
    }
};

/// Who answered a call made through a base class, and the copies made of it.
struct Answers {
    int base    = 0;
    int derived = 0;
    int copies  = 0;
};

/// A callable that is a polymorphic class: a copy of it made through a reference to it may be a slice.
template <typename... Args>
class Base {
protected:
    Answers *_answers;

public:
    explicit Base(Answers &answers)
        : _answers(&answers) {}
    Base(Base const &other)
        : _answers(other._answers) {
        ++_answers->copies;
    }
    Base(Base &&other) noexcept
        : _answers(other._answers) {}
    Base &operator=(Base const &) = delete;
    virtual ~Base()               = default;

    virtual void
    operator()(Args...) const {
        ++_answers->base;
    }
};

/// The class a base reference really names.
template <typename... Args>
class Derived : public Base<Args...> {
public:
    using Base<Args...>::Base;

    void
    operator()(Args...) const override {
        ++this->_answers->derived;
    }
};

/// A polymorphic class that is final: no reference to it names anything else, a copy of it is whole.
template <typename... Args>
class Sealed final : public Base<Args...> {
public:
    using Base<Args...>::Base;

    void
    operator()(Args...) const override {
        ++this->_answers->derived;
    }
};

/// An abstract class: no copy of it can be made.
template <typename... Args>
struct Abstract {
    virtual ~Abstract()              = default;
    virtual void operator()(Args...) = 0;
};

/// A callable that copies from a name that is not const, and from no other.
template <typename... Args>
struct FromMutable {
    FromMutable() = default;
    FromMutable(FromMutable &) {}

    void
    operator()(Args...) {}
};

/// A callable whose copy throws.
template <typename... Args>
struct Fragile {
    Fragile() = default;
    Fragile(Fragile const &) {
        throw std::runtime_error("the callable's copy threw");
    }
    Fragile(Fragile &&) noexcept = default;

    void
    operator()(Args...) {}
};

/// What the copy of a Brittle throws.
enum class Throws { runtime_error, db_error };

/// A callable whose copy throws what it is told to, and that counts the calls made on it: none is expected.
template <typename... Args>
class Brittle {
    Counts *_counts;
    Throws  _throws;

public:
    Brittle(Counts &counts, Throws throws)
        : _counts(&counts)
        , _throws(throws) {}
    Brittle(Brittle const &other)
        : _counts(other._counts)
        , _throws(other._throws) {
        if (_throws == Throws::db_error)
            throw qb::pg::error::db_error{"the callable's copy threw"};
        throw std::runtime_error("the callable's copy threw");
    }
    Brittle(Brittle &&) noexcept = default;

    void
    operator()(Args...) const {
        ++_counts->calls;
    }
};

/// What a call threw: whether anything, whether an error of the module and which, and its text.
struct Thrown {
    bool        anything    = false;
    bool        db_error    = false;
    bool        query_error = false;
    std::string what;
};
template <typename Call>
[[nodiscard]] Thrown
thrown_by(Call &&call) {
    try {
        call();
    } catch (qb::pg::error::query_error const &e) {
        return {true, true, true, e.what()};
    } catch (qb::pg::error::db_error const &e) {
        return {true, true, false, e.what()};
    } catch (std::exception const &e) {
        return {true, false, false, e.what()};
    }
    return {};
}

// The four shapes a callable of the callback API has.
template <template <typename...> class Kind>
using on_done = Kind<Transaction &>;
template <template <typename...> class Kind>
using on_rows = Kind<Transaction &, qb::pg::results>;
template <template <typename...> class Kind>
using on_prepared = Kind<Transaction &, PreparedQuery const &>;
template <template <typename...> class Kind>
using on_error = Kind<qb::pg::error::db_error const &>;

// Check acceptance and storage together. A refusal has no storage fallback.
template <typename F, typename Stored, typename... Args>
constexpr bool owned_as = ownable_callable<F, Args...> && std::is_same_v<owned_callable_t<F>, Stored>;

using Done     = on_done<Counted>;
using Wrapped  = std::reference_wrapper<on_done<Pinned>>;
using Function = void(Transaction &);
static_assert(owned_as<Done, Done, Transaction &>);
static_assert(owned_as<Done &, Done, Transaction &>);
static_assert(owned_as<Done const &, Done const, Transaction &>);
static_assert(owned_as<Done const, Done const, Transaction &>);
static_assert(owned_as<on_rows<Counted> &, on_rows<Counted>, Transaction &, qb::pg::results>);
static_assert(owned_as<on_prepared<Counted> &, on_prepared<Counted>, Transaction &, PreparedQuery const &>);
static_assert(owned_as<on_error<Counted> &, on_error<Counted>, qb::pg::error::db_error const &>);
static_assert(owned_as<on_done<Movable>, on_done<Movable>, Transaction &>);
static_assert(owned_as<on_done<CopiedOnly> &, on_done<CopiedOnly>, Transaction &>);
static_assert(owned_as<on_done<FromMutable> &, on_done<FromMutable>, Transaction &>);
static_assert(owned_as<on_done<Base>, on_done<Base>, Transaction &>);
static_assert(owned_as<on_done<Sealed> &, on_done<Sealed>, Transaction &>);
static_assert(owned_as<Wrapped, Wrapped, Transaction &>);
static_assert(owned_as<Wrapped const &, Wrapped const, Transaction &>);
static_assert(owned_as<Function &, Function &, Transaction &>);
static_assert(owned_as<Function *&, Function *, Transaction &>);
static_assert(owned_as<Function *, Function *, Transaction &>);
static_assert(qb::pg::detail::ends_quietly_v<owned_callable_t<Function &>>);
static_assert(qb::pg::detail::ends_quietly_v<owned_callable_t<Wrapped &>>);
static_assert(!qb::pg::detail::ends_quietly_v<owned_callable_t<Done &>>);

template <typename Derived>
struct Crtp {
    void
    operator()(Transaction &) const {}
};
struct Concrete : Crtp<Concrete> {};
struct Shared : std::enable_shared_from_this<Shared> {
    void
    operator()(Transaction &) const {}
};
struct Changing {
    int calls = 0;
    template <typename... Args>
    void
    operator()(Args &&...) {
        ++calls;
    }
};
using Counter = decltype([n = 0](Transaction &) mutable { return ++n; });
static_assert(refusal_of_callable<Done volatile &, Transaction &> == callable_refusal::does_not_copy);
static_assert(refusal_of_callable<on_done<Movable> &, Transaction &> == callable_refusal::does_not_copy);
static_assert(refusal_of_callable<on_done<Pinned> &, Transaction &> == callable_refusal::does_not_copy);
static_assert(refusal_of_callable<on_done<FromMutable> const &, Transaction &> == callable_refusal::does_not_copy);
static_assert(refusal_of_callable<on_done<Base> &, Transaction &> == callable_refusal::of_a_polymorphic_class);
static_assert(refusal_of_callable<on_done<Derived> const &, Transaction &> == callable_refusal::of_a_polymorphic_class);
static_assert(refusal_of_callable<on_done<Abstract> &, Transaction &> == callable_refusal::of_a_polymorphic_class);
static_assert(refusal_of_callable<Crtp<Concrete> &, Transaction &> == callable_refusal::is_a_crtp_base);
static_assert(refusal_of_callable<Shared &, Transaction &> == callable_refusal::shares_itself);
static_assert(refusal_of_callable<Counter &, Transaction &> == callable_refusal::changed_by_its_call);
static_assert(refusal_of_callable<std::function<Function> &, Transaction &> == callable_refusal::changed_by_its_call);
static_assert(refusal_of_callable<Changing &, Transaction &> == callable_refusal::changed_by_its_call);
static_assert(refusal_of_callable<Changing &, Transaction &, qb::pg::results> == callable_refusal::changed_by_its_call);
static_assert(refusal_of_callable<Changing &, Transaction &, PreparedQuery const &> == callable_refusal::changed_by_its_call);
static_assert(refusal_of_callable<Changing &, qb::pg::error::db_error const &> == callable_refusal::changed_by_its_call);
static_assert(owned_as<Counter, Counter, Transaction &>);
static_assert(owned_as<std::reference_wrapper<Counter>, std::reference_wrapper<Counter>, Transaction &>);

/// A file that holds one statement, for the file forms; removed with the case.
class SqlFile {
    std::filesystem::path _path;

public:
    SqlFile()
        : _path(std::filesystem::temp_directory_path() / ("qbm-pgsql-callable-ownership-" + std::to_string(std::random_device{}()) + ".sql")) {
        std::ofstream(_path) << "SELECT 1";
    }
    SqlFile(SqlFile const &)            = delete;
    SqlFile &operator=(SqlFile const &) = delete;
    ~SqlFile() {
        std::error_code ignored;
        std::filesystem::remove(_path, ignored);
    }
    [[nodiscard]] std::filesystem::path const &
    path() const noexcept {
        return _path;
    }
};

/// What the connection does with the statement at the head of its queue, by hand: the server's answer -- success, or
/// an error --, then the statement's node leaves. A fluent node has nothing to send: it reads its parent's result as
/// it leaves, and calls back from there.
void
answer_head(Transaction &root, bool ok) {
    Transaction *const node = root.next_transaction();
    ASSERT_NE(node, nullptr) << "nothing is queued";
    if (node->next_query() != nullptr) {
        const auto query = node->pop_query();
        if (ok)
            query->on_success();
        else
            query->on_error(qb::pg::error::query_error{"refused by the server"});
    } else if (!ok) {
        root.result(false);
    }
    (void) root.pop_transaction();
}

/// One function of the callback API and one of the callables it takes -- the one a case counts, `given`; the other,
/// where there is one, is a temporary. `Ok`: the answer that calls it. `Moves`: the moves of a temporary on its way in.
template <template <template <typename...> class> class Shape, bool Ok, int Moves = 1>
struct door {
    template <template <typename...> class Kind>
    using callable              = Shape<Kind>;
    static constexpr bool ok    = Ok;
    static constexpr int  moves = Moves;
};

/// The file the file forms read: one statement, written at its first use, removed when the binary ends.
[[nodiscard]] std::filesystem::path const &
sql_file() {
    static const SqlFile file;
    return file.path();
}

struct execute_ok : door<on_done, true> {
    static constexpr char const *name = "execute_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("SELECT 1", std::forward<decltype(given)>(given), discard_error);
    }
};
struct execute_rows : door<on_rows, true> {
    static constexpr char const *name = "execute_rows";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("SELECT 1", std::forward<decltype(given)>(given), discard_error);
    }
};
struct execute_error : door<on_error, false> {
    static constexpr char const *name = "execute_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("SELECT 1", [](Transaction &) {}, std::forward<decltype(given)>(given));
    }
};
struct execute_rows_error : door<on_error, false> {
    static constexpr char const *name = "execute_rows_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("SELECT 1", discard_query, std::forward<decltype(given)>(given));
    }
};
struct execute_alone : door<on_done, true> {
    static constexpr char const *name = "execute_alone";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("SELECT 1", std::forward<decltype(given)>(given));
    }
};
struct prepare_ok : door<on_prepared, true> {
    static constexpr char const *name = "prepare_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.prepare("q", "SELECT 1", {}, std::forward<decltype(given)>(given), discard_error);
    }
};
struct prepare_error : door<on_error, false> {
    static constexpr char const *name = "prepare_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.prepare("q", "SELECT 1", {}, discard_prepare, std::forward<decltype(given)>(given));
    }
};
struct prepare_alone : door<on_prepared, true> {
    static constexpr char const *name = "prepare_alone";
    static void
    submit(Transaction &root, auto &&given) {
        root.prepare("q", "SELECT 1", {}, std::forward<decltype(given)>(given));
    }
};
struct prepared_ok : door<on_done, true> {
    static constexpr char const *name = "prepared_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("p", QueryParams{}, std::forward<decltype(given)>(given), discard_error);
    }
};
struct prepared_rows : door<on_rows, true> {
    static constexpr char const *name = "prepared_rows";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("p", QueryParams{}, std::forward<decltype(given)>(given), discard_error);
    }
};
struct prepared_error : door<on_error, false> {
    static constexpr char const *name = "prepared_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("p", QueryParams{}, [](Transaction &) {}, std::forward<decltype(given)>(given));
    }
};
struct prepared_rows_error : door<on_error, false> {
    static constexpr char const *name = "prepared_rows_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("p", QueryParams{}, discard_query, std::forward<decltype(given)>(given));
    }
};
struct prepared_alone : door<on_done, true> {
    static constexpr char const *name = "prepared_alone";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("p", QueryParams{}, std::forward<decltype(given)>(given));
    }
};
struct prepared_alone_reversed : door<on_done, true> {
    static constexpr char const *name = "prepared_alone_reversed";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute("p", std::forward<decltype(given)>(given), QueryParams{});
    }
};
struct execute_file_ok : door<on_done, true> {
    static constexpr char const *name = "execute_file_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute_file(sql_file(), std::forward<decltype(given)>(given), discard_error);
    }
};
struct execute_file_error : door<on_error, false> {
    static constexpr char const *name = "execute_file_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute_file(sql_file(), discard_query, std::forward<decltype(given)>(given));
    }
};
struct execute_file_alone : door<on_rows, true> {
    static constexpr char const *name = "execute_file_alone";
    static void
    submit(Transaction &root, auto &&given) {
        root.execute_file(sql_file(), std::forward<decltype(given)>(given));
    }
};
struct prepare_file_ok : door<on_prepared, true> {
    static constexpr char const *name = "prepare_file_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.prepare_file("q", sql_file(), {}, std::forward<decltype(given)>(given), discard_error);
    }
};
struct prepare_file_error : door<on_error, false> {
    static constexpr char const *name = "prepare_file_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.prepare_file("q", sql_file(), {}, discard_prepare, std::forward<decltype(given)>(given));
    }
};
struct prepare_file_alone : door<on_prepared, true> {
    static constexpr char const *name = "prepare_file_alone";
    static void
    submit(Transaction &root, auto &&given) {
        root.prepare_file("q", sql_file(), {}, std::forward<decltype(given)>(given));
    }
};
struct notify_ok : door<on_done, true> {
    static constexpr char const *name = "notify_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.notify("channel", "payload", std::forward<decltype(given)>(given), discard_error);
    }
};
struct notify_error : door<on_error, false> {
    static constexpr char const *name = "notify_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.notify("channel", "payload", discard_query, std::forward<decltype(given)>(given));
    }
};
struct notify_bare_ok : door<on_done, true> {
    static constexpr char const *name = "notify_bare_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.notify("channel", std::forward<decltype(given)>(given), discard_error);
    }
};
struct notify_bare_error : door<on_error, false> {
    static constexpr char const *name = "notify_bare_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.notify("channel", discard_query, std::forward<decltype(given)>(given));
    }
};
struct begin_ok : door<on_done, true> {
    static constexpr char const *name = "begin_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.begin(std::forward<decltype(given)>(given), discard_error);
    }
};
struct begin_error : door<on_error, false> {
    static constexpr char const *name = "begin_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.begin([](Transaction &) {}, std::forward<decltype(given)>(given));
    }
};
struct begin_alone : door<on_done, true> {
    static constexpr char const *name = "begin_alone";
    static void
    submit(Transaction &root, auto &&given) {
        root.begin(std::forward<decltype(given)>(given));
    }
};
struct savepoint_ok : door<on_done, true> {
    static constexpr char const *name = "savepoint_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.savepoint("s", std::forward<decltype(given)>(given), discard_error);
    }
};
struct savepoint_error : door<on_error, false> {
    static constexpr char const *name = "savepoint_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.savepoint("s", [](Transaction &) {}, std::forward<decltype(given)>(given));
    }
};
struct savepoint_alone : door<on_done, true> {
    static constexpr char const *name = "savepoint_alone";
    static void
    submit(Transaction &root, auto &&given) {
        root.savepoint("s", std::forward<decltype(given)>(given));
    }
};
struct then : door<on_done, true> {
    static constexpr char const *name = "then";
    static void
    submit(Transaction &root, auto &&given) {
        root.then(std::forward<decltype(given)>(given));
    }
};
struct success : door<on_done, true> {
    static constexpr char const *name = "success";
    static void
    submit(Transaction &root, auto &&given) {
        root.success(std::forward<decltype(given)>(given));
    }
};
struct error : door<on_error, false> {
    static constexpr char const *name = "error";
    static void
    submit(Transaction &root, auto &&given) {
        root.error(std::forward<decltype(given)>(given));
    }
};
struct listen_error : door<on_error, false> {
    static constexpr char const *name = "listen_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.listen("channel", discard_query, std::forward<decltype(given)>(given));
    }
};
struct unlisten_error : door<on_error, false> {
    static constexpr char const *name = "unlisten_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.unlisten("channel", discard_query, std::forward<decltype(given)>(given));
    }
};
struct unlisten_all_error : door<on_error, false> {
    static constexpr char const *name = "unlisten_all_error";
    static void
    submit(Transaction &root, auto &&given) {
        root.unlisten_all(discard_query, std::forward<decltype(given)>(given));
    }
};
// The success callable of a subscription is wrapped in the statement's own, which records the change on the connection:
// one move into the wrapper, one with it. Through 3.3.0 that wrapper copied a name whatever its type, and refused at
// compile time one that cannot be copied: these three are the functions that copied, and they keep `std::decay_t`.
struct listen_ok : door<on_done, true, 2> {
    static constexpr char const *name = "listen_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.listen("channel", std::forward<decltype(given)>(given), discard_error);
    }
};
struct unlisten_ok : door<on_rows, true, 2> {
    static constexpr char const *name = "unlisten_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.unlisten("channel", std::forward<decltype(given)>(given), discard_error);
    }
};
struct unlisten_all_ok : door<on_done, true, 2> {
    static constexpr char const *name = "unlisten_all_ok";
    static void
    submit(Transaction &root, auto &&given) {
        root.unlisten_all(std::forward<decltype(given)>(given), discard_error);
    }
};

struct DoorNames {
    template <typename Door>
    static std::string
    GetName(int) {
        return Door::name;
    }
};

template <typename Door>
class CallbackStatement : public ::testing::Test {};
template <typename Door>
class CallbackStatementThatBorrowed : public ::testing::Test {};
template <typename Door>
class CallbackStatementThatCopied : public ::testing::Test {};

// In 3.3.0 these kept a reference to every name. Now their node owns the callback or refuses it.
using every_door_that_borrowed =
    ::testing::Types<execute_ok, execute_rows, execute_error, execute_rows_error, execute_alone, prepare_ok, prepare_error, prepare_alone,
                     prepared_ok, prepared_rows, prepared_error, prepared_rows_error, prepared_alone, prepared_alone_reversed, execute_file_ok,
                     execute_file_error, execute_file_alone, prepare_file_ok, prepare_file_error, prepare_file_alone, notify_ok, notify_error,
                     notify_bare_ok, notify_bare_error, begin_ok, begin_error, begin_alone, savepoint_ok, savepoint_error, savepoint_alone,
                     then, success, error, listen_error, unlisten_error, unlisten_all_error>;
// Subscription success callbacks already copied every name in 3.3.0.
using every_door_that_copied = ::testing::Types<listen_ok, unlisten_ok, unlisten_all_ok>;
using every_door =
    ::testing::Types<execute_ok, execute_rows, execute_error, execute_rows_error, execute_alone, prepare_ok, prepare_error, prepare_alone,
                     prepared_ok, prepared_rows, prepared_error, prepared_rows_error, prepared_alone, prepared_alone_reversed, execute_file_ok,
                     execute_file_error, execute_file_alone, prepare_file_ok, prepare_file_error, prepare_file_alone, notify_ok, notify_error,
                     notify_bare_ok, notify_bare_error, begin_ok, begin_error, begin_alone, savepoint_ok, savepoint_error, savepoint_alone,
                     then, success, error, listen_error, unlisten_error, unlisten_all_error, listen_ok, unlisten_ok, unlisten_all_ok>;
TYPED_TEST_SUITE(CallbackStatement, every_door, DoorNames);
TYPED_TEST_SUITE(CallbackStatementThatBorrowed, every_door_that_borrowed, DoorNames);
TYPED_TEST_SUITE(CallbackStatementThatCopied, every_door_that_copied, DoorNames);

// The defect of 3.3.0, on every function: the scope that queued the statement has ended when its answer comes.
TYPED_TEST(CallbackStatement, GivenByNameIsCopiedAndCalledAfterTheCallersObjectIsGone) {
    using Given = typename TypeParam::template callable<Counted>;
    Counts counts;
    {
        auto     named = std::make_unique<Given>(counts);
        Prepared prepared;
        Root     root(prepared.storage);
        TypeParam::submit(root, *named);
        ASSERT_EQ(counts.copies, 1) << "the statement keeps the caller's object, not one of its own";
        EXPECT_EQ(counts.moves, TypeParam::moves - 1);
        named.reset();
        ASSERT_EQ(counts.alive, 1) << "the statement's callable ended with the caller's";
        answer_head(root, TypeParam::ok);
        EXPECT_EQ(counts.calls, 1);
    }
    EXPECT_EQ(counts.calls, 1) << "called again when what was left of the statement went";
    EXPECT_EQ(counts.alive, 0) << "the statement's callable outlived the statement, or was destroyed twice";
}

TYPED_TEST(CallbackStatement, GivenAsATemporaryOrMovedIsMovedInNeverCopied) {
    using Given = typename TypeParam::template callable<Counted>;
    Counts temporary;
    {
        Prepared prepared;
        Root     root(prepared.storage);
        TypeParam::submit(root, Given(temporary));
        EXPECT_EQ(temporary.copies, 0);
        EXPECT_EQ(temporary.moves, TypeParam::moves) << "as through 3.3.0: not one move more";
        EXPECT_EQ(temporary.alive, 1);
        answer_head(root, TypeParam::ok);
        EXPECT_EQ(temporary.calls, 1);
    }
    EXPECT_EQ(temporary.alive, 0);

    Counts moved;
    {
        Prepared prepared;
        Root     root(prepared.storage);
        Given    named(moved);
        TypeParam::submit(root, std::move(named));
        EXPECT_EQ(moved.copies, 0);
        EXPECT_EQ(moved.moves, TypeParam::moves);
        answer_head(root, TypeParam::ok);
        EXPECT_EQ(moved.calls, 1);
        EXPECT_EQ(named.own_calls(), 0) << "the statement called the object it was given to keep";
    }
    EXPECT_EQ(moved.alive, 0);
}

// The way back to one shared object, for a callable with state of its own.
TYPED_TEST(CallbackStatement, GivenThroughStdRefSharesTheCallersObject) {
    using Given = typename TypeParam::template callable<Counted>;
    Counts counts;
    Given  named(counts);
    {
        Prepared prepared;
        Root     root(prepared.storage);
        TypeParam::submit(root, std::ref(named));
        EXPECT_EQ(counts.copies, 0);
        EXPECT_EQ(counts.moves, 0);
        EXPECT_EQ(counts.alive, 1);
        answer_head(root, TypeParam::ok);
    }
    EXPECT_EQ(named.own_calls(), 1) << "the caller's own object was not the one called";
    EXPECT_EQ(counts.alive, 1);
}

TYPED_TEST(CallbackStatementThatBorrowed, ANameThatCannotBeCopiedIsSharedThroughStdRef) {
    typename TypeParam::template callable<Pinned> pinned;
    {
        Prepared prepared;
        Root     root(prepared.storage);
        TypeParam::submit(root, std::ref(pinned));
        answer_head(root, TypeParam::ok);
    }
    EXPECT_EQ(pinned.calls, 1);

    using Given = typename TypeParam::template callable<Movable>;
    Counts counts;
    Given  named(counts);
    {
        Prepared prepared;
        Root     root(prepared.storage);
        TypeParam::submit(root, std::ref(named));
        EXPECT_EQ(counts.moves, 0) << "a name is never moved from";
        answer_head(root, TypeParam::ok);
    }
    EXPECT_EQ(named.own_calls(), 1);
}

// A reference to a base class names an object of another: a copy made through it would be the base alone, and the
// base's operator would answer, silently. std::ref preserves virtual dispatch.
TYPED_TEST(CallbackStatementThatBorrowed, ABaseClassGivenByStdRefIsAnsweredByTheDerivedClass) {
    using Given  = typename TypeParam::template callable<Derived>;
    using AsBase = typename TypeParam::template callable<Base>;
    Answers answers;
    Given   derived(answers);
    AsBase &base = derived;
    {
        Prepared prepared;
        Root     root(prepared.storage);
        TypeParam::submit(root, std::ref(base));
        EXPECT_EQ(answers.copies, 0) << "a copy made through the base class is a slice";
        answer_head(root, TypeParam::ok);
    }
    EXPECT_EQ(answers.derived, 1);
    EXPECT_EQ(answers.base, 0) << "the base class answered for the derived one";
}

// Each subscription owns a fresh copy even when the call changes the named success callback.
TYPED_TEST(CallbackStatementThatCopied, ANameThatChangesIsStillCopied) {
    std::vector<int> calls;
    auto             counter = [&calls, n = 0](auto &&...) mutable {
        calls.push_back(++n);
    };
    Prepared prepared;
    Root     root(prepared.storage);
    TypeParam::submit(root, counter);
    TypeParam::submit(root, counter);
    answer_head(root, true);
    answer_head(root, true);
    EXPECT_EQ(calls, (std::vector<int>{1, 1}));
}

// The subscription recorder still copies a polymorphic name, so it outlives the original.
TYPED_TEST(CallbackStatementThatCopied, APolymorphicCallableGivenByNameIsAliveAfterTheCallersObject) {
    using Given = typename TypeParam::template callable<Derived>;
    Answers  answers;
    auto     named = std::make_unique<Given>(answers);
    Prepared prepared;
    Root     root(prepared.storage);
    TypeParam::submit(root, *named);
    ASSERT_EQ(answers.copies, 1) << "the statement keeps the caller's object, not one of its own";
    named.reset();
    answer_head(root, TypeParam::ok);
    EXPECT_EQ(answers.derived, 1);
    EXPECT_EQ(answers.base, 0);
}

// The copy is of the type named, as through 3.3.0: a base reference gives the base alone, and the base answers.
TYPED_TEST(CallbackStatementThatCopied, ABaseReferenceGivenByNameIsCopiedAsTheTypeNamed) {
    using Given  = typename TypeParam::template callable<Derived>;
    using AsBase = typename TypeParam::template callable<Base>;
    Answers  answers;
    auto     derived = std::make_unique<Given>(answers);
    AsBase  &base    = *derived;
    Prepared prepared;
    Root     root(prepared.storage);
    TypeParam::submit(root, base);
    ASSERT_EQ(answers.copies, 1);
    derived.reset();
    answer_head(root, TypeParam::ok);
    EXPECT_EQ(answers.base, 1);
    EXPECT_EQ(answers.derived, 0);
}

// A final class is the whole object whatever names it: copied, as any name.
TYPED_TEST(CallbackStatement, AFinalPolymorphicClassGivenByNameIsCopied) {
    using Given = typename TypeParam::template callable<Sealed>;
    Answers  answers;
    auto     named = std::make_unique<Given>(answers);
    Prepared prepared;
    Root     root(prepared.storage);
    TypeParam::submit(root, *named);
    ASSERT_EQ(answers.copies, 1);
    named.reset();
    answer_head(root, TypeParam::ok);
    EXPECT_EQ(answers.derived, 1);
}

/// One statement on a root of its own, given `given`, then answered.
template <typename Door, typename Given>
void
submit_and_answer(Given &&given) {
    Prepared prepared;
    Root     root(prepared.storage);
    Door::submit(root, std::forward<Given>(given));
    answer_head(root, Door::ok);
}

// What is kept has the type that was given, less its reference: a const name is kept const and called as a const
// object, `std::move` of a const name likewise; a name that is not const and a temporary are called as plain objects.
// As through 3.3.0, which kept `const C &` and `const C`: a callable with both calls ran the same one there.
TYPED_TEST(CallbackStatementThatBorrowed, IsCalledWithTheQualificationItWasGivenIn) {
    using Given = typename TypeParam::template callable<Qualified>;
    Called      by_const_name;
    const Given const_name(by_const_name);
    submit_and_answer<TypeParam>(const_name);
    EXPECT_EQ(by_const_name.constant, 1);
    EXPECT_EQ(by_const_name.plain, 0) << "a const name was called as a plain object";

    Called      by_moved_const;
    const Given moved_const(by_moved_const);
    submit_and_answer<TypeParam>(std::move(moved_const));
    EXPECT_EQ(by_moved_const.constant, 1);
    EXPECT_EQ(by_moved_const.plain, 0) << "a const object given by std::move was called as a plain object";

    Called by_name;
    Given  name(by_name);
    submit_and_answer<TypeParam>(name);
    EXPECT_EQ(by_name.plain, 1);
    EXPECT_EQ(by_name.constant, 0);

    Called by_temporary;
    submit_and_answer<TypeParam>(Given(by_temporary));
    EXPECT_EQ(by_temporary.plain, 1);
    EXPECT_EQ(by_temporary.constant, 0);

    // What compiled against 3.3.0 compiles: a callable that only a const object can call, by const name and moved.
    const typename TypeParam::template callable<ConstOnly> only{};
    submit_and_answer<TypeParam>(only);
    submit_and_answer<TypeParam>(std::move(only));
}

// The closure that records a subscription holds its copy as a plain object and is itself `mutable`: a const name is
// called as a plain object there, as through 3.3.0.
TYPED_TEST(CallbackStatementThatCopied, AConstNameIsCalledAsAPlainObjectAsThrough330) {
    using Given = typename TypeParam::template callable<Qualified>;
    Called      called;
    const Given named(called);
    submit_and_answer<TypeParam>(named);
    EXPECT_EQ(called.plain, 1);
    EXPECT_EQ(called.constant, 0);
}

// A function is given by its name, as through 3.3.0, which kept the reference to it.
void
free_callback(Transaction &) {}
TEST(CallbackStatementPaths, AFunctionIsGivenByItsNameAndKeptAsTheReferenceItWas) {
    Prepared prepared;
    Root     root(prepared.storage);
    root.execute("SELECT 1", free_callback);
    root.then(free_callback);
    answer_head(root, true);
    answer_head(root, true);
    EXPECT_EQ(root.next_transaction(), nullptr);
}

// A const name is copied once, and kept const: no holder copies again what it could move.
TYPED_TEST(CallbackStatement, AConstantNameCostsOneCopy) {
    using Given = typename TypeParam::template callable<Steady>;
    Counts counts;
    {
        const Given named(counts);
        Prepared    prepared;
        Root        root(prepared.storage);
        TypeParam::submit(root, named);
        EXPECT_EQ(counts.copies, 1);
        EXPECT_EQ(counts.moves, TypeParam::moves - 1);
        answer_head(root, TypeParam::ok);
        EXPECT_EQ(counts.calls, 1);
        EXPECT_EQ(counts.copies, 1) << "copied again on its way to its call";
    }
    EXPECT_EQ(counts.alive, 0);
}

// A type that copies and does not move is copied all the same: the node is built once, from the name, and never moves.
TYPED_TEST(CallbackStatementThatBorrowed, ANameThatCopiesAndCannotMoveIsCopied) {
    using Given = typename TypeParam::template callable<CopiedOnly>;
    Counts counts;
    {
        auto     named = std::make_unique<Given>(counts);
        Prepared prepared;
        Root     root(prepared.storage);
        TypeParam::submit(root, *named);
        ASSERT_EQ(counts.copies, 1) << "the statement keeps the caller's object, not one of its own";
        named.reset();
        ASSERT_EQ(counts.alive, 1) << "the statement's callable ended with the caller's";
        answer_head(root, TypeParam::ok);
        EXPECT_EQ(counts.calls, 1);
    }
    EXPECT_EQ(counts.alive, 0);
}

// What compiled against 3.3.0 compiles: a node's destructor is noexcept by its declaration, as ~Transaction is,
// whatever the destructor of the callable it keeps says. (3.3.0 kept a reference to such a name and refused a temporary
// of it; the functions that copied refused both.) Each copy stands for a move: the type declares none.
TYPED_TEST(CallbackStatement, ACallableWhoseDestructorMayThrowIsKeptByName) {
    using Given = typename TypeParam::template callable<Risky>;
    Counts counts;
    {
        auto     named = std::make_unique<Given>(counts);
        Prepared prepared;
        Root     root(prepared.storage);
        TypeParam::submit(root, *named);
        ASSERT_EQ(counts.copies, TypeParam::moves) << "the statement keeps the caller's object, not one of its own";
        named.reset();
        ASSERT_EQ(counts.alive, 1) << "the statement's callable ended with the caller's";
        answer_head(root, TypeParam::ok);
        EXPECT_EQ(counts.calls, 1);
    }
    EXPECT_EQ(counts.alive, 0);
}

// It is moved in when its caller says so.
TYPED_TEST(CallbackStatement, ACallableThatCannotBeCopiedIsMovedInWhenMoved) {
    using Given = typename TypeParam::template callable<Movable>;
    Counts   counts;
    Prepared prepared;
    Root     root(prepared.storage);
    {
        Given named(counts);
        TypeParam::submit(root, std::move(named));
        ASSERT_EQ(counts.moves, TypeParam::moves) << "the statement holds the caller's object, about to end";
    }
    answer_head(root, TypeParam::ok);
    EXPECT_EQ(counts.calls, 1);
}

// A statement refused inside the call that would queue it -- the handle is down -- tells its own callable there, and
// leaves with it before the call returns.
TEST(CallbackStatementPaths, ARefusalInsideTheCallTellsTheStatementsOwnCallable) {
    Counts            counts;
    on_error<Counted> named(counts);
    Prepared          prepared;
    DownRoot          root(prepared.storage);
    root.execute("SELECT 1", discard_query, named);
    EXPECT_EQ(counts.copies, 1);
    EXPECT_EQ(counts.calls, 1);
    EXPECT_EQ(named.own_calls(), 0) << "state of its own is no longer shared with the caller's object: std::ref shares it";
    EXPECT_EQ(counts.alive, 1) << "the refused statement did not leave inside the call";

    root.execute("SELECT 1", discard_query, std::ref(named));
    EXPECT_EQ(named.own_calls(), 1);
}

// The session's end tells every queued statement: each one's own callable, its caller's long gone.
TEST(CallbackStatementPaths, TheSessionsEndTellsTheStatementsOwnCallable) {
    Counts   counts;
    auto     named = std::make_unique<on_error<Counted>>(counts);
    Prepared prepared;
    Root     root(prepared.storage);
    root.execute("SELECT 1", discard_query, *named);
    root.begin([](Transaction &) {}, *named);
    ASSERT_EQ(counts.copies, 2) << "a statement keeps the caller's object, about to end";
    named.reset();
    EXPECT_EQ(counts.alive, 2);
    root.fail_all_pending(qb::pg::error::connection_error{"the link is lost"});
    EXPECT_EQ(counts.calls, 2);
    EXPECT_EQ(counts.alive, 0) << "a drained statement kept its callable";
}

// A success callable that throws is answered through the statement's error callable: its own.
TEST(CallbackStatementPaths, ACallableThatThrowsReachesTheStatementsOwnErrorCallable) {
    Counts   thrown;
    Counts   counts;
    auto     throwing = std::make_unique<Throwing>(thrown);
    auto     named    = std::make_unique<on_error<Counted>>(counts);
    Prepared prepared;
    Root     root(prepared.storage);
    root.execute("SELECT 1", *throwing, *named);
    ASSERT_EQ(thrown.copies, 1) << "the statement keeps the caller's success callable, about to end";
    ASSERT_EQ(counts.copies, 1) << "the statement keeps the caller's error callable, about to end";
    throwing.reset();
    named.reset();
    answer_head(root, true);
    EXPECT_EQ(thrown.calls, 1);
    EXPECT_EQ(counts.calls, 1);
}

// A block whose statement failed rolls back, and its closing node -- which outlives the node that opened it -- tells
// the block's error callable once the ROLLBACK is answered.
TEST(CallbackStatementPaths, ARolledBackBlockTellsItsOwnErrorCallable) {
    Counts   counts;
    auto     named = std::make_unique<on_error<Counted>>(counts);
    Prepared prepared;
    Root     root(prepared.storage);
    root.begin([](Transaction &) {}, *named);
    ASSERT_EQ(counts.copies, 1) << "the block keeps the caller's error callable, about to end";
    named.reset();
    Transaction *const opening = root.next_transaction();
    ASSERT_NE(opening, nullptr);
    opening->pop_query()->on_success(); // BEGIN
    opening->result(false);             // a statement of the block failed
    (void) root.pop_transaction();      // the block's node leaves: its closing node queues ROLLBACK
    EXPECT_EQ(counts.calls, 0);
    answer_head(root, true); // ROLLBACK
    EXPECT_EQ(counts.calls, 1);
    EXPECT_EQ(counts.alive, 0);
}

// A statement never answered -- its connection goes -- destroys its callable once, and calls nothing.
TEST(CallbackStatementPaths, AStatementDroppedUnansweredDestroysItsCallableOnce) {
    Counts counts;
    {
        on_rows<Counted>  rows(counts);
        on_error<Counted> failed(counts);
        Prepared          prepared;
        Root              root(prepared.storage);
        root.execute("SELECT 1", rows, failed);
        root.begin([](Transaction &) {}, failed);
        root.savepoint("s", [](Transaction &) {}, failed);
        ASSERT_EQ(counts.copies, 4);
        ASSERT_EQ(counts.alive, 6);
    }
    EXPECT_EQ(counts.calls, 0);
    EXPECT_EQ(counts.alive, 0);
    for (int serial = 1; serial <= counts.made; ++serial)
        EXPECT_EQ(std::count(counts.ended.begin(), counts.ended.end(), serial), 1) << "callable " << serial << " did not end once";
}

// A copy may throw, where a reference never did: the call that would queue the statement throws it, and leaves nothing
// behind -- no statement queued, and of a block or a savepoint no closing node, built first, with its callable in it.
TEST(CallbackStatementPaths, ACopyThatThrowsLeavesNothingBehind) {
    Counts            counts;
    Prepared          prepared;
    Root              root(prepared.storage);
    on_error<Counted> failed(counts);
    on_done<Fragile>  fragile;

    EXPECT_THROW(root.begin(fragile, failed), std::runtime_error);
    EXPECT_EQ(counts.alive, 1) << "the block's closing node outlived the call that threw";
    EXPECT_THROW(root.savepoint("s", fragile, failed), std::runtime_error);
    EXPECT_EQ(counts.alive, 1) << "the savepoint's closing node outlived the call that threw";
    EXPECT_THROW(root.execute("SELECT 1", fragile, failed), std::runtime_error);
    EXPECT_EQ(counts.alive, 1);
    EXPECT_EQ(root.next_transaction(), nullptr) << "a statement whose callable could not be copied was queued";
    EXPECT_EQ(counts.calls, 0);
}

// "Error reading SQL file" is said of the file, and of nothing else. A callable whose copy throws as the statement
// takes it -- its error callable's own copy may be the one -- is not the file's failure: it propagates as it is, and
// no callable is called for it.
TEST(CallbackStatementPaths, ACopyThatThrowsInAFileFormIsNotAFileError) {
    Counts               counts;
    Prepared             prepared;
    Root                 root(prepared.storage);
    on_done<Brittle>     done(counts, Throws::runtime_error);
    on_prepared<Brittle> ready(counts, Throws::runtime_error);
    on_error<Brittle>    brittle(counts, Throws::runtime_error);
    on_error<Counted>    failed(counts);

    const Thrown thrown[] = {
        thrown_by([&] { root.execute_file(sql_file(), done, failed); }),
        thrown_by([&] { root.execute_file(sql_file(), done); }),
        thrown_by([&] { root.execute_file(sql_file(), [](Transaction &) {}, brittle); }),
        thrown_by([&] { root.prepare_file("q", sql_file(), {}, ready, failed); }),
        thrown_by([&] { root.prepare_file("q", sql_file(), {}, ready); }),
        thrown_by([&] { root.prepare_file("q", sql_file(), {}, discard_prepare, brittle); }),
    };
    for (Thrown const &one : thrown) {
        EXPECT_TRUE(one.anything);
        EXPECT_FALSE(one.db_error) << "the copy's exception was replaced by an error of the module";
        EXPECT_EQ(one.what, "the callable's copy threw");
    }
    EXPECT_EQ(counts.calls, 0) << "a callable was called for a copy that threw";
    EXPECT_EQ(root.next_transaction(), nullptr);

    // The control: the file's own failure is still told to the error callable, then thrown as the module's error.
    Counts            told;
    on_error<Counted> tell(told);
    const Thrown      missing = thrown_by([&] { root.execute_file(sql_file().string() + ".missing", [](Transaction &) {}, std::ref(tell)); });
    EXPECT_TRUE(missing.query_error);
    EXPECT_EQ(missing.what.rfind("Error reading SQL file: ", 0), 0u) << missing.what;
    EXPECT_EQ(told.calls, 1);
}

// The same of a notification and of a subscription: what is told to the error callable is a refused channel, and
// nothing else -- not a callable's copy that throws an error of the module's own class.
TEST(CallbackStatementPaths, ACopyThatThrowsInANotificationFormIsNotARefusedChannel) {
    Counts            counts;
    Prepared          prepared;
    Root              root(prepared.storage);
    on_done<Brittle>  done(counts, Throws::db_error);
    on_error<Brittle> brittle(counts, Throws::db_error);
    on_error<Counted> failed(counts);
    const auto        nothing = [](Transaction &) {
    };

    const Thrown thrown[] = {
        thrown_by([&] { root.notify("channel", "payload", done, failed); }),
        thrown_by([&] { root.notify("channel", "payload", nothing, brittle); }),
        thrown_by([&] { root.notify("channel", done, failed); }),
        thrown_by([&] { root.notify("channel", nothing, brittle); }),
        thrown_by([&] { root.listen("channel", done, failed); }),
        thrown_by([&] { root.listen("channel", nothing, brittle); }),
        thrown_by([&] { root.unlisten("channel", done, failed); }),
        thrown_by([&] { root.unlisten("channel", nothing, brittle); }),
    };
    for (Thrown const &one : thrown) {
        EXPECT_TRUE(one.db_error);
        EXPECT_EQ(one.what, "the callable's copy threw");
    }
    EXPECT_EQ(counts.calls, 0) << "the error callable was called for a copy that threw";
    EXPECT_EQ(root.next_transaction(), nullptr);

    // The control: a refused channel is still told to the error callable, then thrown.
    Counts            told;
    on_error<Counted> tell(told);
    EXPECT_TRUE(thrown_by([&] { root.notify("", "payload", nothing, std::ref(tell)); }).db_error);
    EXPECT_TRUE(thrown_by([&] { root.notify("", nothing, std::ref(tell)); }).db_error);
    EXPECT_TRUE(thrown_by([&] { root.listen("", nothing, std::ref(tell)); }).db_error);
    EXPECT_TRUE(thrown_by([&] { root.unlisten("", nothing, std::ref(tell)); }).db_error);
    EXPECT_EQ(told.calls, 4);
}

// Give each statement its own counter explicitly, then share a single counter with std::ref.
TEST(CallbackStatementPaths, StateOfItsOwnIsSharedThroughStdRefOnly) {
    Prepared prepared;
    Root     root(prepared.storage);
    int      last    = 0;
    auto     counter = [n = 0, &last](Transaction &) mutable {
        last = ++n;
    };
    auto first  = counter;
    auto second = counter;
    root.execute("SELECT 1", std::move(first));
    root.execute("SELECT 1", std::move(second));
    answer_head(root, true);
    EXPECT_EQ(last, 1);
    answer_head(root, true);
    EXPECT_EQ(last, 1) << "the second statement counted on from the first: one object for both";

    root.execute("SELECT 1", std::ref(counter));
    root.execute("SELECT 1", std::ref(counter));
    answer_head(root, true);
    EXPECT_EQ(last, 1);
    answer_head(root, true);
    EXPECT_EQ(last, 2);
}

} // namespace callable_ownership_test
