# Parent poll error when the diagnostic sink throws

Proposed acceptance contract for the Linux executor in draft PR #12. The
baseline is task head `e20ede35efc970351a6be9307ff367aad333e42c` on
development `fef6996cae551092587ec0434d29f86138665bd6`.
The original probe reproduced two open readers and a waitable child on
the throwing path, including at `7a4b547bccb911fb9764864773cee2d2fc68a81b`.

## Parent reader cleanup checkpoint

The [diagnostic regression](README.md#parent-diagnostic-failure-after-fork)
checks reader lifetime across a terminal poll error. The parent owns the
poll entries through a stack guard. Normal EOF clears each entry, a normal
poll failure closes remaining readers before the wait, and unwinding closes
only still-owned readers. The executor snapshots the poll error before
writing the message. At `c8a1d41` only the local snapshot existed.

If that write throws, the synchronous session now saves a typed
`PollFailure` with the child PID and original errno in preallocated
storage and rethrows the same exception. The caller can take the record
once with `session.take_poll_failure()` in its catch block. Taking the
record does no I/O and leaves wait ownership unchanged. The returned
value survives collection and slot reuse. The next session exec discards
any unread record on entry, including on refusal. Successful diagnostics
leave no record. Standalone callers still lack a session owner.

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

The original void command API and shell dispatch provided no such error recovery
or child owner. The session now covers ordinary shutdown and the specific
poll diagnostic exception below. Independent reaping and the lifetime of
the owner still require qualification before integration.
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

### Shell exit on a throwing poll diagnostic

When command dispatch throws with a saved session poll failure, the
interactive shell stops accepting work. It takes the record once and
performs the usual nonblocking shutdown scan before any further output.
It reports the failed poll with the PID and numeric errno, then the child
receipts, on stdout. This avoids retrying the failed diagnostic on stderr,
even if it accepted a prefix. The shell returns EXIT_FAILURE without a
new prompt or normal goodbye. Other exceptions propagate. Successful
diagnostics and ordinary shutdown retain their existing streams and status.

Run the Linux ShellExitReparenting test described below. Its test-only
poll wrapper observes the third child exit without collecting it while
the second stays gated. Inject EIO on a first-write failure and ENOMEM
when the sink accepts the prefix. In both cases the sink sets ERANGE and
throws. Require one scan per owned PID after the throw, one pending
receipt, one status 23 receipt, the original poll error and no queued
command. The supervisor verifies adoption and reaps the gated child.

This is a fail-stop policy for this exception only. The fallback assumes
working stdout. Delivery when both streams fail or share a broken
destination, arbitrary plugin teardown failures, cancellation and an
independent reaping service remain outside this test.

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
Run the Linux command cases with the following command.

    ctest --test-dir build -R '^LaunchHelper(Commands|Path)$' --output-on-failure

Each case holds an earlier child at a gate and starts an unrelated direct
child that exits with status 41. Before the worker starts, the parent uses
`waitid(P_PID, ..., WEXITED | WNOWAIT)` to verify that exact PID and exit
without consuming it. A wait for any child could steal this status even on
the first scan. Once the worker observes the gated child alive, the parent
runs two commands with separate stdout and stderr pipes.

`LaunchHelperCommands` uses absolute paths. The absent path must produce empty stdout,
the full ENOENT diagnostic on stderr and EXIT_FAILURE. The executable text
must fall back to the shell, print `shell fallback\n` on stdout and
`fallback pid=<spawned PID>\n` on stderr, then exit 23.

`LaunchHelperPath` uses two private PATH directories. Both command names
match non-executable files in the first. For `denied`, the second directory
has no match. Require empty stdout, the exact EACCES diagnostic naming
`denied` on stderr and EXIT_FAILURE, even though the final lookup failed
with ENOENT. For `hit`, search must continue to the second directory.
Its script must see `two words` as one argument, print
`argc=1 arg=two words\n` on stdout and `hit pid=<spawned PID>\n` on stderr,
then exit 29.

All four launches require the helper acknowledgement. A command may have
exited by the time the parent sees EOF on the acknowledgement pipe.

For each command, drain both streams concurrently through EOF, collect the
exact PID and verify ECHILD on a second wait. Close the readers before
continuing. Release the earlier child only after both launches and require
the worker to collect its exit 19 without further input. After joining the
worker, the original owner must still collect the unrelated PID and exit 41.
The timeout and cancellation fixtures exercise startup and record ownership together.
Integration with the production shell still requires testing.
From the task worktree, using a private scratch directory
and the two fixture scripts:

    scratch=$(mktemp -d)
    g++ -std=c++20 -O2 -DNDEBUG -Wall -Wextra -Werror -pedantic-errors -pthread \
        characterization/mixed-pipe-acceptance-v1/reaper_launch.cpp -o "$scratch/probe"
    LC_ALL=C timeout --kill-after=2s 10s /bin/sh tests/test_helper_commands.sh "$scratch/probe"
    LC_ALL=C timeout --kill-after=2s 10s /bin/sh tests/test_helper_path.sh "$scratch/probe"

Start the probe with Linux procfs and open standard descriptors. The
closed-stream cases close selected descriptors themselves. The probe
does not link Lua. Review the compatibility matrix and shutdown behavior before
integrating a worker into the shell.

### Linux helper startup acknowledgement

Run the standalone probe built above or the Linux CTest cases below.

    LC_ALL=C timeout --kill-after=2s 10s "$scratch/probe" --startup-fixture
    ctest --test-dir build -R '^LaunchHelper' --output-on-failure

The parent creates a close-on-exec pipe. A spawn action duplicates its
writer onto the reader's number in the child, so only this copy survives
the first exec. The fresh helper sets close-on-exec again, writes one
`+` byte and calls `execvp`. On target exec failure it saves errno and
closes the writer before reporting the command error. The original ENOENT
and executable-text fallback cases now require the same acknowledgement.

| Observation | How the probe accounts for it |
| --- | --- |
| Spawn returns ENOENT for an absent helper image | Preserve the return error. There is no PID to wait for. |
| EOF with no byte, including a helper setup exit of 127 | Report missing acknowledgement and collect the exact child. |
| A wrong byte or a second byte after a valid prefix | Reject the frame and collect the exact child, even if it exits 127. |
| Exactly one `+` followed by EOF | Helper initialization succeeded. Keep the command's diagnostic and wait status separate. |

The positive case requires EOF and a live nonblocking wait before releasing
`/bin/sh` over a socket pair. The shell replies with its own PID and exits
127. The reply must match the spawned PID. A leaked writer now causes a startup timeout.
This acknowledgement identifies helper readiness only. It cannot prove
that a target ran after the helper wrote its byte. The PID reply supplies
that independent evidence in the fixture.

### Linux helper startup with closed standard descriptors

    ctest --test-dir build -R '^LaunchHelperClosedStdio' --output-on-failure
    LC_ALL=C timeout --kill-after=2s 10s "$scratch/probe" --closed-stdio-fixture 012

Each test runs in its own process. The suffix lists the descriptors closed
before setup, from a single stream through all three. For each of the seven
sets, map a bidirectional socket to stdin, stdout and stderr in turn.
Move any socket or acknowledgement endpoint numbered 0, 1 or 2 above
stderr with `F_DUPFD_CLOEXEC`, then close the old number. This keeps the
stream action from overwriting an acknowledgement endpoint and keeps
the helper's private writer outside the standard streams.

Check the parent's open and closed streams after setup and launch. Require
the full acknowledgement and EOF while the target is live. The target
checks that only the mapped stream may differ from the original open and
closed set, reads a release byte on that stream and returns its PID over
the same socket. Match the spawned PID, collect exit 127 once and verify
ECHILD on a second wait. On a failed acknowledgement with a child PID,
shut down the socket's write side and collect the child before failing
the test. A target that inherited both socket ends could otherwise wait
indefinitely for input.

### Linux helper startup with simultaneous stdout and stderr capture

    ctest --test-dir build -R '^LaunchHelper(DualCapture|ClosedStdio)' --output-on-failure
    LC_ALL=C timeout --kill-after=2s 10s "$scratch/probe" --dual-capture-fixture

Run once with all streams open and once after each closed-stream case.
Map two distinct close-on-exec pipes to stdout and stderr in the same
spawn. Relocate both ends of each pipe above stderr before adding actions.
The parent's open and closed set must survive setup, capture and cleanup.
The target must retain the original stdin state.

The target writes stderr first, then stdout, keeping both open until exit.
Each payload contains its PID, a NUL, one pipe capacity of stream-specific
bytes (measured with `F_GETPIPE_SZ`) and a newline. Reading either stream to
EOF before starting the other would deadlock. After the acknowledgement
wait, observe the child without consuming its status. Drain both pipes
concurrently through EOF and collect the exact PID even if startup failed.
Require a live target at acknowledgement EOF, both exact binary payloads,
exit 23 and ECHILD on a second wait. No ordering across streams is implied.

This tests the standalone helper's mappings. The probe uses two readers.
The installed shell still uses its own fork path and single poll loop.

### Linux helper startup timeout

    LC_ALL=C timeout --kill-after=2s 10s "$scratch/probe" --startup-timeout-fixture

The probe polls a nonblocking acknowledgement pipe against one steady-clock
deadline. An interrupted poll or a partial frame leaves the deadline unchanged.
The ordinary probe cases allow three seconds after spawn for the full frame.
The timeout case starts a 100 ms budget after a separate socket confirms
the helper has reached its gate. The two-second upper bound allows for
scheduling delays. The ten-second supervisor covers the whole test, including
gate setup and cleanup. These are fixture thresholds only.

| Gate held | Required result after timeout and release |
| --- | --- |
| Before the first byte | The helper can still write a late `+` and exit 19. Its reader stays open through collection so the write cannot trigger SIGPIPE. |
| After `+`, before EOF | The reader consumed the byte but never reported readiness. No bytes remain when the helper exits 19. |

With both gates closed, a nonblocking scan must see both exact PIDs live.
A third request must fail before any setup or spawn. Release one gate at
a time and drive the same pool scan directly. Each PID must yield one exit
record, then ECHILD on an independent wait. Only its own slot can be
reserved again. A late byte cannot turn a timeout into a successful launch.

This fixture does not cancel a child or guarantee that a timed-out helper
will never run its target. The test controls both helpers and keeps their
readers alive. Production deadline policy, command cancellation and
shell integration remain open.

### Cancelling a Linux helper startup wait

    LC_ALL=C timeout --kill-after=2s 10s "$scratch/probe" --startup-cancel-fixture

The caller owns a separate one-shot pipe for each wait. The reader polls
its borrowed descriptor alongside the acknowledgement. A byte requests
cancellation and remains unread until the caller closes the pipe. Once
the deadline expires, timeout wins. Before then, if the same poll reports
both channels ready, cancellation wins and leaves the frame untouched.
The probe checks this with a complete frame and repeats the read on a
fresh frame with no request to verify ordinary readiness.

Hold the helpers at the same two gates as the timeout test. A separate
thread requests cancellation once the acknowledgement pipe is empty.
At the second gate this requires the reader to consume the buffered
`+` first. Each wait must return cancelled within two seconds, ahead of
its three-second deadline. Both helpers must remain live and occupy
their original slots. Apply the same refusal, late write, exact-PID
retirement and slot reuse checks as for timeout.

Only the acknowledgement wait ends. The fixture sends no signal and
keeps the reader open through retirement. A real helper could still run
its target. Stopping a command, handling terminal interrupts and wiring
cancellation into the shell remain open.

### Terminal consumption and full-pool refusal

Use a fixed-capacity table and a single foreground launch dispatcher for the
first candidate. Size the table at session startup. Fixtures use two slots.
A foreground invocation performs at most one scan of the table, with one
strong lock-free compare/exchange per free slot it observes. If it acquires
nothing, return a distinct launch refusal with the proposed diagnostic
`exec: child tracking capacity exhausted; retry later`. This message is an
ordinary launch error delivered by the shell boundary, subject to the
existing sink-failure policy. The reservation decision itself does no I/O.
It returns before taking a queue lock, sleeping, retrying the scan, calling
waitpid, setting up capture resources or spawning. A slot released just after it was inspected
may make the next explicit request succeed. Refused commands are never
queued or replayed automatically. A reservation for which spawn creates no
child returns to free on foreground cleanup.

The worker is the sole consumer of deferred terminal outcomes, including
while the input loop is blocked. A foreground exact reap or unexpected
ECHILD in the unwind path publishes a terminal outcome with the exact PID
and status or ownership error. Pending handoff instead gives the worker
the right to wait on that PID. The worker accounts for an exact reap or
unexpected ECHILD once, then releases the slot without another wait.
Ordinary foreground completion continues through its existing synchronous
status path and releases its own slot after reporting ownership outcomes.
Zero, EINTR and unresolved wait errors leave a handed-off slot pending.
A later command cannot take ownership of the old record.

The worker consumes a deferred outcome by incrementing its session counter
and storing the most recent exact PID and wait status or ownership error
for that outcome class in preallocated, worker-owned storage. Counters
saturate with an explicit overflow flag. The bounded summary deliberately
coalesces older per-child details. It is available after joining the worker,
and consumption requires neither a healthy diagnostic sink nor another
foreground request. Fixtures may observe each consumption through an
in-memory trace. The original invocation's saved poll error and exception
remain owned by its error boundary, so freeing the slot does not discard
that primary failure.

Each deferred record is charged before a release transition to free. A
foreground reservation acquires the free state before replacing record
fields. The worker never reads or waits on that record after publishing
free until a subsequent handoff is acquired. This documents the allowed
ownership transfer without relying on PID uniqueness across launches.
On ordinary shutdown, stop admissions and settle the foreground owner
before the worker's final pass. Consume terminal outcomes in that pass.
Account for a still-pending PID in its slot for the shutdown summary.
Those slots remain unavailable through table destruction after join.
The shutdown consumer reads the joined worker's summary and exact
pending-at-exit records without invoking the failed invocation sink.

| Fixture | Required observation |
| --- | --- |
| Two live handed-off children and a third launch | Hold both children on independent gates and observe the worker scan both. Under a supervisor timeout, the third launch returns the capacity refusal while both gates remain closed. No resource setup, spawn, foreground wait, queueing or signal occurs for that request. |
| Idle release and reuse | Open only the first gate, then keep shell input blocked until the worker consumes that child's exact PID and status. Observe one reclaimable slot, no second wait on the retired PID, and the other slot still pending. Admit one replacement child. With both remaining gates closed, the next launch is refused and the refused command has never run. |
| Interruption and ownership error | A zero, EINTR or unresolved wait error frees nothing. A genuinely non-waitable registered child produces one ownership-error record, increments only that counter and frees exactly one slot. Exercise an immediate terminal result from the foreground unwind and verify the worker consumes it without waiting again. |
| Shutdown with mixed records | Stop admission while one record is terminal and the other child is still gated. The final pass consumes the terminal record once, preserves the exact pending PID for the shutdown summary and joins without depending on child exit. The supervisor handles fixture cleanup. |

The same standalone Linux probe models the first two fixtures with
`--pool-fixture` and two independently gated direct children. Build it with
the command above, then run:

    LC_ALL=C timeout --kill-after=2s 10s "$scratch/probe" --pool-fixture

Both refusals return before pipe setup or spawn. The worker charges the
first child's exact PID and exit status while the foreground issues no
further launch, then publishes the slot as free. The probe checks the
other slot stays pending, that exactly one replacement is admitted, and
that all three admitted children are reaped and charged once. A fixed
in-memory trace provides the accounting oracle.

The same binary exercises interrupted waits and ownership loss:

    LC_ALL=C timeout --kill-after=2s 10s "$scratch/probe" --wait-errors-fixture

The worker observes a real zero from a gated child. The wait adapter then
injects EINTR and EIO on successive exact-PID scans. Each result leaves the
slot pending with no accounting. Between scans the fixture deliberately
collects that child on the foreground to reproduce a real kernel ECHILD.
The worker records the exact PID and error once and frees the slot. A
second slot receives a real foreground exit status and is charged without
a worker wait. An extra scan checks that neither record is consumed twice.

The standalone mixed-record shutdown fixture uses independently gated children
and a stop request that gates the worker's final scan.

    LC_ALL=C timeout --kill-after=2s 10s "$scratch/probe" --shutdown-fixture

The worker first observes the live child and skips the foreground-owned
record. The dispatcher stops admission, collects the second child's real
status and publishes it before requesting the final pass. The pass makes
one nonblocking exact-PID wait for the still-gated child, accounts for the
foreground result without waiting on it again, and records the exact pending
PID. The dispatcher joins the worker while the first child is still gated
and checks that admission stays closed despite a free slot. Only after
checking the receipt does the fixture release and collect the pending child.

The probe uses a fixed trace and links no Lua. The separate Linux shell
test below exercises process exit and reparenting without adding a worker.

### Linux shell shutdown after an unresolved foreground wait

At `d6d3d14`, the wait wrapper alone identified the pending child. The
shell now keeps two fixed PID slots for the lifetime of its single dispatch
loop. The session outlives the command registry. The standalone
`ExecCommand` and existing registry setup retain their original API and
do not supply a session to embedding callers.

The session command selects a free slot before pipe setup. A failed launch
leaves it free. The parent stores the PID before capture. An exact foreground
reap or ECHILD clears the slot before output, even if reporting throws.
Other wait failures keep the PID. The shell makes one nonblocking exact-PID
pass after each successful line read except explicit exit. This includes
empty and whitespace-only lines. If both records remain occupied, the
next launch is refused before setup. No child is signaled.

Explicit exit and EOF close admission before a final pass. The pass returns
one in-memory receipt per remaining PID before the shell writes any of them
to stderr. Successful waits carry the raw status. ECHILD denotes lost
ownership. Zero, EINTR and other unresolved results leave the slot occupied
with a pending receipt. Pending does not guarantee the child is alive.
Repeated shutdown returns no records and performs no waits.

From a Linux build with tests enabled, run

    cmake --build build --target neurodeck_shell_exit_probe neurodeck_exec_launch_tests
    ctest --test-dir build -R 'ShellExitReparenting|ExecSessionTest' --output-on-failure

The shell probe links the real entry point and command library with a
test-only waitpid wrapper. For both exit and pipe EOF, a first child exits
with status 7 and is collected once. A second closes the capture streams
and waits on a private gate. The wrapper confirms a zero nonblocking wait
before injecting EIO. A third child becomes waitable before another EIO.
Shutdown must identify the second PID as pending. The shell must account
for the third PID exactly once, either during a slow pipe read or in the
final scan. Separate cases cover status 23, SIGTERM and ECHILD
after another waiter consumes the child. No queued command runs after exit.

Each child records its own PID and original parent. A Python subreaper
verifies the pending PID is live and adopted after shell exit, opens the
gate and collects status 19 once. This cleanup belongs to the supervisor.
The installed shell never links the wrapper. The command tests also inject
throwing diagnostics, exercise refusal and reuse, and verify that repeated
shutdown never revisits a retired PID.

The session ownership test leaves a separate direct child waitable with
status 41. It observes that exit with `waitid` and `WNOWAIT` before running
two commands. Each foreground wait reports EIO and its diagnostic throws.
Normal collection handles the first command and shutdown handles the
second. Each pass must collect only its own PID with status 7. The original
owner then waits for the separate PID and receives status 41.

### Linux child exit at a terminal prompt

At `b972f25`, a child that exited after a foreground wait error could
remain a zombie until the next nonempty command or shutdown. The Linux
shell now checks for pending session children before reading a line from
a canonical terminal. While any remain, it flushes the prompt and polls
stdin with a 50 ms timeout. A timeout or interrupted poll triggers one
nonblocking exact-PID pass. Only terminal results produce diagnostics.
The last retirement ends polling. Input readiness, hangup or a permanent
poll error returns control to the usual `getline` path.

This is a single-threaded check at the prompt. It assumes the shell is
the only reader of a canonical terminal with normal line delimiters.
It does not run inside a blocked terminal read, command or diagnostic
write. Files and noncanonical terminals keep the previous behavior.
The terminal path creates no thread and changes no signal handler.

`ShellExitReparenting` uses a private Linux pseudo-terminal and separate
stdout and stderr pipes. After the second foreground wait reports EIO,
the supervisor waits for a real nonblocking scan while the child is
gated. Each interaction has a five-second deadline.

- Release the child without sending input. Before terminal EOF, require
  one status 19 receipt, disappearance of the PID from procfs and a
  running shell. Shutdown must not repeat the receipt.
- Send a blank line while the child is live and begin typing `open res`.
  Release the child and require the same receipt before completing
  `umed` and a newline. The shell must dispatch `open resumed` normally.
- Send terminal EOF while the gate is still closed. Shutdown must report
  the pending PID once and exit. The supervisor verifies adoption of the
  live child, opens the gate and collects its status 19.

The fixture leaves the proposed worker and launch path unchanged. Apart
from the poll diagnostic path above, shell capture and output exceptions
remain open, as do reliable delivery when output fails, startup
acknowledgement, terminal job control, cancellation and other platforms.
Shell commands and plugins remain trusted execution.

### Linux child exit while reading a pipe

At `a139980`, a partial command on a pipe could keep the shell blocked in
`getline` with a waitable child until the writer sent more bytes or closed.
Polling stdin before reading can also strand a complete command already
buffered by the stream.

When a Linux pipe or FIFO supplies stdin and a session PID is pending,
the dispatcher starts one asynchronous `getline` into its line buffer.
The reader has exclusive use of that buffer and never touches the session.
The dispatcher waits on the future in 50 ms intervals and makes one
nonblocking exact-PID pass per timeout. When no PID remains, it waits
for the same read without further scans. Getting the result joins the
reader before tokenization, any later fork, or shutdown. There is no
concurrent launcher or change to inherited stdin flags or buffering.

If the reader cannot start due to a system or allocation error, the
dispatcher falls back to synchronous input. With that fallback, or if
stdin cannot be identified, a blocked pipe read can still delay collection.
The interval is a scheduling target. A blocked diagnostic can also delay
progress. This does not implement the proposed session reaper or command
cancellation.

The pipe cases in `ShellExitReparenting` send the gated command, a complete
`open buffered` and a partial `open res` in one write. Keep the writer open.
Require the complete command once and a live scan beyond the command's
own scan. In two cases release the child and require one status 19 and
PID retirement before any more input. Complete the line as `open resumed`
or close the pipe and require the unterminated `open res` once. In a third
case close the pipe with the child still gated. Require the partial line,
one pending receipt, adoption and exact collection by the supervisor.

### Linux pipe reader startup failure

Run `ctest --test-dir build -R '^ShellExitReparenting$' --output-on-failure`.
Only the Linux exit probe injects exceptions immediately before
`std::async`. The installed shell has no fault selector. These cases
model a thread startup error (`std::system_error` with EAGAIN) and
`std::bad_alloc` before the reader owns the input. They do not exhaust
system resources or cover an exception inside an already running reader.

For each error, send three commands in one batch followed by explicit
`exit` and a forbidden fourth command, or by EOF. Require two fault
markers, one before reading the third command and one before reading
the exit command or EOF. Synchronous input must preserve the third
command and the termination mode. Expect one dispatch scan before that
command and one shutdown scan per owned PID. The completed child exits
with status 7, the deferred child has one status 23 receipt, and the
live child has one pending receipt. The supervisor must adopt the live
child and collect status 19 once. This fallback can still postpone
collection while waiting for more input.

### Blank input during synchronous fallback

At `f412a43`, a blank line could send the shell back into a blocking
read while a completed child still occupied a session slot. A blank
line now triggers the same collection pass as an ordinary command,
without dispatching a command. Explicit exit and EOF still use the
shutdown pass. A stalled synchronous read can still delay collection
until input resumes or the pipe closes.

For each startup error above, keep the pipe open and release the gated
child after the probe reports the failure. Wait for Linux procfs to
show the child as a zombie before sending an empty line or a line of
spaces and tabs. At the next prompt the PID must be gone. Require one
exact-PID scan and one status 19 receipt before closing stdin. EOF must
produce no further scan or receipt.
