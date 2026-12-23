#pragma once
// mayag/core/scope.hpp — helper threads for one call, from jaal.
//
//     auto [out, err] = mayag::scope([&](mayag::Nursery& n) {
//         auto a = n.spawn([](std::intptr_t h) { return drain(h); }, out_handle);
//         auto b = n.spawn([](std::intptr_t h) { return drain(h); }, err_handle);
//         return std::pair{a.join(), b.join()};
//     });
//
// Every helper is joined before scope() returns. A helper's body is
// captureless and its arguments are Sendable, so it can't reach a local;
// what it shares with the caller goes in a CoOwned<T> of a Sync T. Opening a
// scope while holding a lock aborts. Background work that outlives a call is
// a Cmd::task or a Sub, never this.

#include <jaal/core/co_owned.hpp>
#include <jaal/kernel/scope.hpp>

namespace mayag {

using Nursery = jaal::nursery;
using jaal::scope;
template <class T>
using CoOwned = jaal::co_owned<T>;

}  // namespace mayag
