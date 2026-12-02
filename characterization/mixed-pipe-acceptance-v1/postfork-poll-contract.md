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
