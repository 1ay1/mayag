#pragma once
// mayag/core/os.hpp — other programs, and waiting on them, from jaal.
//
// The ONE door from an app to jaal's platform layer. An app that runs a
// program, reads what it says and waits for its end does it with these names,
// so there is one fork, one reaper and one wait in the whole stack, on every
// OS, and the app has none of its own:
//
//     mayag::os::process_spec spec;
//     spec.argv = {"git", "status"};
//     auto git  = mayag::os::Process::spawn(spec);      // result<Process>
//     auto loop = mayag::os::Reactor::create();
//     auto out  = loop->watch(git->stdout_handle()->get(), mayag::os::interest::read, 1);
//     while (auto r = loop->wait(deadline - now)) { ... read_some_from(...) ... }
//
//   Process          a child: its exit is a handle a Reactor waits on, never a
//                    signal handler; dropped, it is stopped and reaped
//   start_detached   a program that is nobody's child (a link's browser)
//   Pty              a program on a pseudo-terminal
//   start_child      a child known by its id alone, for a program that execs in
//                    place and keeps its children: start_copy, reap_child,
//                    wait_child, end_child, signal_child
//   exec_keeping     become another program, some handles kept open
//   Reactor          waits on handles until one is ready or the time is up
//   wait_once        the same for a set made anew each time; a signal ends it
//   local_stream     a socket between this user's programs, by a path; handles
//   local_listener   travel on it (POSIX), and it says who the peer is
//   read_some_from   what is there now, without waiting
//   write_some_to    what fits now; broken_pipe when the reader is gone, never
//                    a SIGPIPE
//
// For a worker (a Cmd::task, a Sub's stream) or a program with no window. The
// app's own loop is mayag's: nothing here runs on it.

#include <jaal/platform/select.hpp>

namespace mayag::os {

using jaal::error;
using jaal::result;

using jaal::platform::borrowed_handle;
using jaal::platform::native_handle;
using jaal::platform::owned_handle;

using Process = jaal::platform::native_process;
using jaal::platform::exit_status;
using jaal::platform::process_spec;
using jaal::platform::start_detached;
using jaal::platform::stop_mode;
using jaal::platform::stop_scope;
using jaal::platform::stream_to;

using Pty = jaal::platform::native_pty;
using jaal::platform::pty_spec;

using jaal::platform::child_signal;
using jaal::platform::end_child;
using jaal::platform::exec_keeping;
using jaal::platform::given_streams;
using jaal::platform::reap_child;
using jaal::platform::signal_child;
using jaal::platform::start_child;
using jaal::platform::start_copy;
using jaal::platform::wait_child;

using Reactor = jaal::platform::native_reactor;
using jaal::platform::interest;
using jaal::platform::readiness;
using jaal::platform::wait_result;
using jaal::platform::wait_timeout;

using jaal::platform::wait_item;
using jaal::platform::wait_once;

using jaal::platform::local_listener;
using jaal::platform::local_stream;
using jaal::platform::max_socket_path;
using jaal::platform::peer_identity;
using jaal::platform::remove_socket_path;

using jaal::platform::read_some_from;
using jaal::platform::write_some_to;

}  // namespace mayag::os
