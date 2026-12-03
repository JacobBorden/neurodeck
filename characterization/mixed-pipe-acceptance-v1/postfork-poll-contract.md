# Parent poll error when the diagnostic sink throws

Proposed acceptance contract for the Linux executor in draft PR #12. The
baseline is task head `e20ede35efc970351a6be9307ff367aad333e42c` on
development `fef6996cae551092587ec0434d29f86138665bd6`.
[The diagnostic probe](README.md#parent-diagnostic-failure-after-fork)
shows that the existing throw path leaves two open readers and a waitable
child. Its finite child is cleaned up by the probe itself.

## Required behavior

- Snapshot the terminal poll errno immediately. EINTR still retries on the
  ordinary path. When diagnostic output succeeds, preserve the existing
  diagnostic bytes, retained capture, wait behavior and status reporting.
- If the diagnostic throws, preserve the operation and saved errno in
  invocation-owned state accessible to the shell's error boundary. Rethrow
  the original sink exception so existing callers can still identify it.
  A partial diagnostic prefix may already have reached the sink. The error
  boundary must be able to recover the poll failure without retrying writes to
  that sink or inferring errno from the exception or ambient state.
- Close each still-owned pipe reader exactly once before handing off the
  child. Readers already closed and unrelated descriptors are untouched.
  Cleanup must be noexcept and must use storage reserved before fork.
- After that close, one `waitpid(pid, ..., WNOHANG)` attempt may reap an
  exited child. A zero result, EINTR or another unresolved wait error leaves
  the exact child assigned to a prearranged shell-owned reaper. Handoff must
  complete on the unwind path without waiting for child exit, allocating,
  blocking on a queue or signaling the child. A positive exact-PID result is
  terminal. ECHILD is terminal as a wait outcome but only counts as a reap
  when separately accounted for. Unexpected ECHILD is an ownership error and
  the stale PID must never be retried. Cleanup outcomes remain secondary to
  the saved poll error and sink exception.
- The reaper owns only registered direct children. It must retry unresolved
  waits outside unwind, establish terminal accounting for each PID, and
  retire each record on exact reap or ECHILD. The launch path must reserve an
  ownership and failure-report slot before fork. Exhaustion must fail before
  launch. A shell that catches and continues must keep the reaper active even
  if it never receives another command. No process-wide signal-handler change,
  wait-any call, or authority to signal the user command is assumed. Closing
  the readers may still cause the child to observe a broken pipe.

The current void command API and shell dispatch provide no such error recovery
or child owner. Implementation needs an explicit in-process error boundary and
reaping owner with a reviewed lifetime. Establish how the owner survives the
command and how shutdown accounts for pending children before integration.
A permanently live child cannot be synchronously reaped within a deadline
under this policy. The bounded obligation is to transfer ownership; the
eventual reap applies after the child exits while the owner remains active.
Host exit and cancellation policy require separate qualification.

## Acceptance cases for a candidate

| Fixture | Required observation |
| --- | --- |
| Finite child, healthy sink | Exactly one terminal poll EIO report with the existing text, any previously captured bytes in the existing format, both reader ends closed, and the exact child reaped with its normal status. |
| Throwing sink that also changes errno | The original sink exception reaches the caller. The error boundary recovers the original EIO and poll operation. Both live readers close once, unrelated descriptors survive, and no second write is attempted on the failed sink. |
| Already exited child | The exact PID is reaped once, its record retires, and a second test-only exact-PID wait returns ECHILD. |
| Live child held on a separate test gate | Unwind returns under a supervisor timeout while the gate is still closed. Only the exact PID is handed off, with no signal or blocking wait. Release the gate, issue no further command, and observe the owner reap the child and retire the record. Include a sibling child and show that its original owner can still collect it. |
| EINTR or unexpected ECHILD | Inject EINTR on the unwind wait and observe handoff followed by exact-PID reap. In a separate fixture, make the child genuinely non-waitable before returning ECHILD and verify explicit ownership-error accounting with no further wait on that PID. |
| Reservation unavailable | Fail before fork. Neither a child nor an outstanding reservation remains. |

Use explicit gates and a supervisor timeout for liveness observations. Keep
test-only cleanup distinct from candidate cleanup. Check that losing the saved
errno, leaving a reader open, using a blocking wait, dropping the handoff or
waiting on an unrelated child fails the respective oracle. Run C++17 Debug,
C++17 Release with NDEBUG, ASan/UBSan and strict C++20. The standalone probe
does not link Lua. Integrated Lua-enabled checks, full Lua-disabled build,
platform and broader lifetime/shutdown qualification remain separate. Shell
commands and Lua/native plugins are trusted execution.

These cases describe a proposed repair. The existing probe is evidence for
the baseline behavior, and the cases for the new ownership and error boundary
await implementation.

## Linux candidate for idle reaping and later launches

This proposal addresses the steward review of 029b2071. The shell would own
one reaping worker for the session. It starts before the shell can reserve or
launch any child under this contract and runs independently of the input
loop, including while getline waits indefinitely for input.

- Reserve a fixed record before launch. The invoking thread has exclusive
  wait ownership until it retires the record itself or publishes the exact
  PID to the worker. Publish the PID and associated fields with a release
  operation on the record state. The worker acquires that state before
  reading the fields. Once published, only the worker waits on that PID.
  Return a terminal record to the free pool only after terminal accounting
  has been consumed. Require lock-free state operations on the target.
- The worker scans handed-off records on a bounded cadence using only
  waitpid(registered_pid, ..., WNOHANG). For the first candidate, use a
  50 ms interval with a monotonic deadline. A nonblocking wake channel
  may shorten the interval. The periodic scan covers lost or coalesced
  wakes. Scans skip foreground and unused records. EINTR, zero and unresolved
  errors keep the record pending for a later scan. An unexpected ECHILD
  retires it as an ownership error. Record secondary outcomes in reserved
  storage without invoking the throwing sink. The interval is a polling
  target under normal scheduling.
- For ordinary process exit, stop accepting launches, wake the worker, make
  a final nonblocking scan, and join the worker before destroying its table.
  The worker has no child-dependent blocking operation. Account for each
  remaining live or unresolved PID as pending at process exit. Those children
  then follow Linux reparenting. Exit may occur with children still alive.
  Using the same owner in a long-lived embedding process that destroys this
  shell session would require a separate ownership transfer contract.
  No child signaling or process-wide SIGCHLD changes are required.

Once the worker exists, the current fork branch is unsuitable. The GNU C
Library marks execvp as async-signal-unsafe, and the failure path uses
strerror and C++ stream operations. Use posix_spawn with a fixed image and
file actions to enter a small internal exec mode in a fresh executable image.
On Linux the candidate image is /proc/self/exe. Enter the internal mode
before the registry, plugins, banner or command loop are initialized. This
mode calls execvp with the original target argv and inherited environment.
On failure it snapshots errno, emits the existing command diagnostic on the
redirected stderr, and exits with EXIT_FAILURE. Calling execvp after the
image change retains libc's PATH search and shell fallback for executable
text without a shebang. The resulting target stays a direct child with the
spawned PID. The existing fork branch must be unreachable with this worker
enabled, including when spawn fails.

Set up capture actions and bookkeeping before spawn. Make internal
descriptors close-on-exec, and test descriptor relocation when 0, 1 or 2
are closed before launch. Distinguish failures to start or initialize the
internal image from failures of the requested command. Use an internal
startup acknowledgement that survives the first exec and closes on target
exec. Account for missing or malformed acknowledgement and posix_spawn
return errors, including an implementation that reports setup failure via
child exit 127. An ordinary target exit 127 must still report the target
status. Qualify the extra exec for locale, environment, working directory,
standard streams, signal state, loader behavior and argument-size limits.
Confirm that existing direct-path and Lua system calls retain their own
wait ownership. Missing or inaccessible procfs must prevent enabling this
launch mode and needs an explicit diagnostic. This candidate is limited to
the ordinary-user Linux workbench.

[GNU C Library exec safety and PATH semantics](https://snapshots.sourceware.org/glibc/trunk/2026-02-17_16-27_1771345621/manual/html_node/Executing-a-File.html)
and the [Linux procfs executable link](https://kernel.org/doc/html/v6.15/filesystems/proc.html)
describe the primitives used in this proposal.

### Later launch acceptance

With the earlier child gated and already registered, observe the worker
perform at least one nonblocking wait for it. Then run a later command that
fails with ENOENT. Assert the full shell diagnostic and status, both capture
descriptors closed, the later child collected by its foreground owner, and
the earlier record still pending. Repeat with a PATH hit, a PATH EACCES case,
and an executable shebang-free file. Check that an unrelated direct child
remains waitable by its original owner. Release the earlier child, issue no
more shell input, and prove exact-PID reaping and record retirement. For
shutdown, hold the child live across worker shutdown and verify that the
shell exits under a supervisor timeout with a pending-at-exit receipt.
Run with a blocked stdin pipe and a PTY, with Lua present and absent where
supported. Use a separate supervisor to clean up fixture children.

The standalone reaper_launch.cpp probe exercises the Linux launch primitive.
It checks the exact ENOENT bytes and EXIT_FAILURE, ENOEXEC shell fallback,
and an earlier gated child reaped by a worker with no subsequent launch.
Shell integration, the record table, startup failures and shutdown still
require testing. From the task worktree, using a private scratch directory
and an executable shebang-free fixture:

    scratch=$(mktemp -d)
    printf '%s\n' 'printf "shell fallback\n"' 'exit 23' > "$scratch/plain"
    chmod 700 "$scratch/plain"
    g++ -std=c++20 -O2 -DNDEBUG -Wall -Wextra -Werror -pedantic-errors -pthread \
        characterization/mixed-pipe-acceptance-v1/reaper_launch.cpp -o "$scratch/probe"
    LC_ALL=C timeout --kill-after=2s 10s "$scratch/probe" "$scratch/missing" "$scratch/plain"

The probe requires Linux procfs and open standard descriptors. It does not
link Lua. Review the startup acknowledgement, compatibility matrix and
shutdown behavior before integrating a worker into the shell.
