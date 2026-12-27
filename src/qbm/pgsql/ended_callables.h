/**
 * @file qbm/pgsql/ended_callables.h
 * @brief The callables a connection was given that end while a call of the connection is on the stack: they end once it is
 *        over.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Pgsql
 */
#ifndef QBM_PGSQL_ENDED_CALLABLES_H
#define QBM_PGSQL_ENDED_CALLABLES_H

#include <functional>
#include <memory>
#include <type_traits>
#include <utility>
#include <qb/io/async/listener.h>
#include <qb/io/reconnect.h>

namespace qb::pg::detail {

/// Whether the end of a kept callable releases nothing of the application's: known for a type that does nothing as it ends
/// -- no capture, or `this`, pointers, integers --, for a std::reference_wrapper or a function reference, and for the module's own that say so.
template <typename F>
inline constexpr bool ends_quietly_v = std::is_trivially_destructible_v<F>;

/// A callable of the module's own, which holds nothing of the application's.
template <typename F>
struct own_callable : F {
    using F::operator();
};
template <typename F>
own_callable(F) -> own_callable<F>;
template <typename F>
inline constexpr bool ends_quietly_v<own_callable<F>> = true;

/// What kept a callable, and the list below links: called for the last time, not ended yet.
class ended_callable {
    friend class ended_callables;
    ended_callable *_next = nullptr;

    /// Ends it, and what kept it.
    virtual void hook_end_() noexcept = 0;

protected:
    ended_callable()  = default;
    ~ended_callable() = default;
};

/// The same for what is held by shares: its last share is let go.
class shared_callable : public ended_callable {
    friend class ended_callables;
    std::shared_ptr<shared_callable> _self;

    void
    hook_end_() noexcept final {
        const auto last = std::move(_self);
    }
};

/// A hook the connection holds: by shares, for a call that runs one may hold it too.
template <typename Hook>
struct kept_hook final : shared_callable {
    Hook value;

    explicit kept_hook(Hook &&hook)
        : value(std::move(hook)) {}
};

/// What the connection holds a hook by; null: none.
template <typename Hook>
using hook_of = std::shared_ptr<kept_hook<Hook>>;

/**
 * @class ended_callables
 * @brief The callables that end while a call of their connection is on the stack, kept until it is over.
 * @details A callable may hold the last reference to the connection it was given to -- `[keep = std::move(db)](auto &&...) {}`
 *          -- and its end then destroys the connection. A result is told from inside the connection's read, or from the call
 *          that queued the statement, and both go on with the connection once the callback has returned. So nothing the
 *          connection was given ends there. It is linked here, and ends once the last of those calls is over: as the last
 *          thing the application's own does (`call`), left by an exception too; under a read (`frame`), at the tail of the
 *          same pass of the loop, after the pass's other handlers and before what `async::defer()` queued; or with the
 *          connection, when that goes first.
 *
 *          Nothing is allocated: the link is in what kept the callable, and the loop is asked by a watcher that is never
 *          started, only fed, as `listener` does for its own deferred calls. A callable that `ends_quietly_v` never comes
 *          here.
 */
class ended_callables {
public:
    class frame;
    class call;

private:
    using retry_hook = decltype(qb::io::reconnect_policy::on_retry);

    frame          *_frames = nullptr; ///< the last one entered
    ended_callable *_first  = nullptr;
    ended_callable *_last   = nullptr;
    retry_hook      _retry;                       ///< of a policy replaced: its setter is `noexcept`, and asks for no memory
    ev::timer       _turn{ev::loop_ref{nullptr}}; ///< on no loop until it is first fed

    [[nodiscard]] bool
    waits_() const noexcept {
        return _first != nullptr || _retry;
    }

    /// Last: what ends may destroy the connection, and this with it.
    void
    end_all_() noexcept {
        retry_hook retry;
        retry.swap(_retry);
        auto *first = std::exchange(_first, nullptr);
        while (first) {
            auto &ended = *first;
            first       = std::exchange(ended._next, nullptr); // one that is shared may come here again
            ended.hook_end_();
        }
    }

    void
    on_turn_(ev::timer &, int) noexcept {
        if (!in_frame()) // else a callback under one of them runs the loop: that frame's end asks again
            end_all_();
    }

    void
    ask_loop_() noexcept {
        if (_turn.is_pending() || qb::io::async::detail::thread_loop_gone()) // gone: they end with the connection
            return;
        _turn.set(qb::io::async::listener::current.loop());
        _turn.set<ended_callables, &ended_callables::on_turn_>(this);
        ev_set_priority(static_cast<ev_timer *>(&_turn), EV_MINPRI); // behind every handler of the pass
        _turn.feed_event(EV_CUSTOM);
    }

public:
    ended_callables()                                   = default;
    ended_callables(ended_callables const &)            = delete;
    ended_callables &operator=(ended_callables const &) = delete;

    ~ended_callables();

    [[nodiscard]] bool
    in_frame() const noexcept {
        return _frames != nullptr;
    }

    /// The calls of the connection on the stack.
    [[nodiscard]] unsigned calls() const noexcept;

    /// `callable` was called for the last time.
    void
    take(ended_callable &callable) noexcept {
        (_first ? _last->_next : _first) = &callable;
        _last                            = &callable;
        if (!in_frame()) [[unlikely]]
            ask_loop_();
    }

    /// take(), for what is held by shares: the caller lets go of its own, which may be the last.
    void
    let_go(std::shared_ptr<shared_callable> callable) noexcept {
        if (!callable || callable->_self)
            return;
        auto &kept = *callable;
        kept._self = std::move(callable);
        take(kept);
    }

    /// The same for one no node keeps: it asks for memory, and ends with the call that lets it go where that is refused --
    /// but the `on_retry` of a policy, which asks for none unless another one waits here.
    template <typename Hook>
    void
    let_go(std::function<Hook> hook) noexcept {
        if (!hook)
            return;
        if constexpr (std::is_same_v<std::function<Hook>, retry_hook>)
            if (!_retry) {
                _retry.swap(hook);
                if (!in_frame()) [[unlikely]]
                    ask_loop_();
                return;
            }
        try {
            let_go(std::shared_ptr<shared_callable>{std::make_shared<kept_hook<std::function<Hook>>>(std::move(hook))});
        } catch (...) { // std::bad_alloc
        }
    }
};

/// A call of the connection on the stack: it goes on with the connection once the application's code has returned. One whose
/// connection was destroyed under it -- by a hook that may -- does nothing more. What waits ends in the loop.
class ended_callables::frame {
    friend class ended_callables;

protected:
    ended_callables *_of;
    frame           *_below;

public:
    explicit frame(ended_callables &of) noexcept
        : _of(&of)
        , _below(of._frames) {
        // The address of a frame on the stack, stored in the connection: g++ 12 and later (-Wdangling-pointer, in -Wall)
        // cannot see that the frame takes it back at its end -- or that the connection is gone when it does not. A false
        // positive, silenced at this one store, as qb/io/async/destructible.h does for its own frames.
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 12
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-pointer"
#endif
        of._frames = this;
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 12
#pragma GCC diagnostic pop
#endif
    }
    frame(frame const &)            = delete;
    frame &operator=(frame const &) = delete;

    ~frame() {
        if (!_of)
            return;
        _of->_frames = _below;
        if (!_below && _of->waits_()) [[unlikely]]
            _of->ask_loop_();
    }
};

/// The application's own call: what waits ends as it returns, or as an exception leaves it, unless a frame is below, or the
/// loop was asked before. The first thing of its scope: nothing of the connection may be read once this one ends.
class ended_callables::call : public frame {
public:
    explicit call(ended_callables &of) noexcept
        : frame(of) {}

    /// An exception leaves it for the call above, which goes on with the connection: what waits ends with that one.
    void
    leave() noexcept {
        if (auto *const of = std::exchange(_of, nullptr))
            of->_frames = _below;
    }

    ~call() {
        auto *const of = std::exchange(_of, nullptr);
        if (!of)
            return;
        of->_frames = _below;
        if (!_below && of->waits_() && !of->_turn.is_pending()) [[unlikely]]
            of->end_all_();
    }
};

inline unsigned
ended_callables::calls() const noexcept {
    unsigned count = 0;
    for (auto const *on_stack = _frames; on_stack; on_stack = on_stack->_below)
        ++count;
    return count;
}

inline ended_callables::~ended_callables() {
    for (auto *left = _frames; left; left = left->_below)
        left->_of = nullptr;
    end_all_();
}

} // namespace qb::pg::detail

#endif // QBM_PGSQL_ENDED_CALLABLES_H
