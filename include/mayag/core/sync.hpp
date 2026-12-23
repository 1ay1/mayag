#pragma once
// mayag/core/sync.hpp — mayag's thread-safety vocabulary, from jaal.
//
// The ONE door from mayag's lower layers (font, render, style, ...) to jaal's
// concurrency types. Everything below app/ that shares data between threads
// spells it with these names; nothing else below app/ includes jaal.
//
//   Cell<T>        a LEAF lock (jaal::cell): the body is captureless, its
//                  arguments and result are Sendable, and taking a second lock
//                  from inside it aborts on the first attempt. So caches
//                  behind an interface (a measurer, a glyph renderer) can
//                  neither race nor deadlock.
//   Frozen<T>      a value built once, then immutable and shared by any number
//                  of threads (jaal::shared): never null, only const access.
//   Flag           one bit threads (or a signal handler) share (jaal::flag).
//   IdSource       numbers never handed out twice (jaal::id_source).
//   shm::          words in memory another process maps too (jaal::shm).
//   pause_for(d)   a pause; aborts if this thread holds a lock.
//   delay_for(cap, st, d)   the one for tasks and streams: a stop ends it, and
//                  it returns true then (cap: the body's `const Unlocked&`).
// Helper threads joined before a call returns: core/scope.hpp.
//
// Opt-ins are claims a human made; each one sits beside its type, with why:
//   MAYAG_FROZEN(T)     T is immutable once built
//   MAYAG_SENDABLE(T)   T owns everything it holds, so it may change threads
//   MAYAG_SYNC(T)       every member function may be called from any thread

#include "color.hpp"
#include "geometry.hpp"

#include <jaal/core/audit.hpp>
#include <jaal/core/flag.hpp>
#include <jaal/core/frozen.hpp>
#include <jaal/core/sendable.hpp>
#include <jaal/core/shared.hpp>
#include <jaal/core/sync.hpp>
#include <jaal/kernel/cell.hpp>
#include <jaal/kernel/delay.hpp>

namespace mayag {

template <class T>
using Cell = jaal::cell<T>;

template <class T>
using Frozen = jaal::shared<T>;

using Flag     = jaal::flag;
using IdSource = jaal::id_source;
namespace shm  = jaal::shm;
using jaal::kernel::delay_for;
using jaal::kernel::pause_for;

/// A trust claim checked field by field (C++26 reflection; true unchecked
/// without it). See jaal/core/audit.hpp and tests/claims_audited.cpp:
///     static_assert(mayag::audit::claim<Face, mayag::audit::rule::shareable,
///                   mayag::audit::fields_t<>, mayag::audit::types_t<"std::span">>);
namespace audit = jaal::audit;

/// May a T move to another thread? (it holds nothing the sender can still
/// reach). Every message, task argument and stream argument must be.
template <class T>
concept Sendable = jaal::Sendable<T>;
/// May T be a program's message? Sendable, plus loop-only alternatives
/// (Edit), which the Sink keeps on the loop.
template <class T>
concept Postable = jaal::Postable<T>;
/// May threads share ONE T for reading? (`Frozen<T>`)
template <class T>
concept Shareable = jaal::Shareable<T>;
/// May threads share ONE T and call it concurrently? (`CoOwned<T>`)
template <class T>
concept Sync = jaal::Sync<T>;

}  // namespace mayag

/// Declare that a type of YOURS may travel between threads in a Msg or a
/// task argument (it owns everything it holds), at global scope:
///     MAYAG_SENDABLE(my::Handle);
/// Every use is a claim a human made; keep them rare and say why beside it.
#define MAYAG_SENDABLE(...) \
    template <> inline constexpr bool jaal::sendable_opt_in<__VA_ARGS__> = true
/// Declare a type of yours immutable once built, so it may be shared without
/// a copy (`Shared<T>`):  MAYAG_FROZEN(my::Glyphs);
#define MAYAG_FROZEN(...) \
    template <> inline constexpr bool jaal::frozen_opt_in<__VA_ARGS__> = true
/// Declare that every member function of a type of yours is safe to call from
/// several threads at once, so threads may share ONE of it (`CoOwned<T>`):
///     MAYAG_SYNC(my::Wakeup);   // signal() is one syscall; only its owner waits
/// The strongest claim of the three: say beside it why it holds.
#define MAYAG_SYNC(...) \
    template <> inline constexpr bool jaal::sync_opt_in<__VA_ARGS__> = true

// mayag's geometry and colour need no claim: their fields are public, so jaal
// proves them Sendable and Frozen field by field. Checked here, at the door:
static_assert(jaal::Sendable<mayag::Vec2> && jaal::Frozen<mayag::Vec2>);
static_assert(jaal::Sendable<mayag::Rect> && jaal::Frozen<mayag::Rect>);
static_assert(jaal::Sendable<mayag::Color<mayag::Srgb>> && jaal::Frozen<mayag::Color<mayag::Srgb>>);
