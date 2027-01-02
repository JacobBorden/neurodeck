"""Linux characterization of real shell exit after a foreground wait error."""
from contextlib import ExitStack
import ctypes
import errno
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
import termios
import time
import unittest


EXIT_AND_EOF = ('exit\nexec ./python -I child.py --child must-not-run 0\n', '')


def child(mode, gate):
    # Report identity independently of both the wait wrapper and shell output.
    Path(mode).write_text(f'{os.getpid()} {os.getppid()}')
    if mode == 'deferred':
        if os.environ.get('FIXTURE_SIGNAL'):
            signal.raise_signal(signal.SIGTERM)
        return 23
    if mode != 'pending':
        return 7
    # Let the executor finish draining before this child is allowed to exit.
    os.close(1)
    os.close(2)
    if os.read(gate, 1) != b'x':
        return 1
    Path('adopted').write_text(str(os.getppid()))
    return 19


def collect_adopted(pid, gate):
    # An exact-PID wait can succeed here only if Linux has made this
    # supervisor the parent. Leave the child waitable for cleanup.
    try:
        live = os.waitid(os.P_PID, pid, os.WNOHANG | os.WEXITED | os.WNOWAIT) is None
        if live:
            gate.write(b'x')
    finally:
        gate.close()
        waited, status = os.waitpid(pid, 0)
    return live, waited, status


def link_fixture(root):
    # The tokenizer splits on whitespace, including inside path names.
    (root / 'python').symlink_to(sys.executable)
    (root / 'child.py').symlink_to(Path(__file__).resolve())


def read_until(stream, deadline, suffix, count=1):
    data = bytearray()
    while not data.endswith(suffix) or data.count(suffix) < count:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([stream], [], [], remaining)[0]:
            raise TimeoutError(f'waiting for {suffix!r} after {data!r}')
        chunk = os.read(stream.fileno(), 4096)
        if not chunk:
            raise EOFError(f'shell closed before {suffix!r} after {data!r}')
        data.extend(chunk)
    return data


def read_prompt(stream, deadline):
    return read_until(stream, deadline, b'neurodeck> ')


def reap_leftovers():
    # Only the isolated test subreaper can inherit these children.
    deadline = time.monotonic() + 2
    adopted = []
    while time.monotonic() < deadline:
        try:
            pid, status = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            return adopted
        if pid:
            adopted.append((pid, status))
        else:
            time.sleep(0.005)
    raise TimeoutError('child still running after shell and gate closed')


def fixture_env():
    env = os.environ.copy()
    for key in ('FIXTURE_STEAL_WAIT', 'FIXTURE_SIGNAL', 'FIXTURE_READER_ERROR',
                'FIXTURE_POLL_THROW'):
        env.pop(key, None)
    return env


class ShellExitTest(unittest.TestCase):
    def check_exit(self, root, ending, variant, outcome, *, reader_error=None, poll_error=None):
        env = fixture_env()
        if reader_error:
            env['FIXTURE_READER_ERROR'] = reader_error
        if poll_error:
            env['FIXTURE_POLL_THROW'] = errno.errorcode[poll_error]
        if variant:
            env[variant] = '1'
        link_fixture(root)
        read_fd, write_fd = os.pipe()
        with os.fdopen(read_fd, 'rb') as reader, os.fdopen(write_fd, 'wb', 0) as gate:
            commands = (f'exec ./python -I child.py --child completed {read_fd}\n'
                        f'exec ./python -I child.py --child pending {read_fd}\n'
                        f'exec ./python -I child.py --child deferred {read_fd}\n'
                        + ending)
            with subprocess.Popen([SHELL], cwd=root, env=env, pass_fds=(read_fd,), text=True,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as shell:
                reader.close()
                try:
                    stdout, stderr = shell.communicate(commands, timeout=5)
                except subprocess.TimeoutExpired:
                    shell.kill()
                    shell.wait()
                    raise
                finally:
                    # Even a failed assertion must leave no gated child behind.
                    if (root / 'pending').exists():
                        pending, parent = map(int, (root / 'pending').read_text().split())
                        live, waited, status = collect_adopted(pending, gate)

        self.assertEqual(shell.returncode, 1 if poll_error else 0, stderr)
        self.assertTrue((root / 'pending').exists(), stderr)
        completed, first_parent = map(int, (root / 'completed').read_text().split())
        deferred, last_parent = map(int, (root / 'deferred').read_text().split())
        self.assertEqual((first_parent, parent, last_parent), (shell.pid,) * 3)
        with self.assertRaises(ChildProcessError):
            os.waitpid(deferred, os.WNOHANG)
        self.assertTrue(live, 'child must be alive and waitable after shell exit')
        self.assertEqual(int((root / 'adopted').read_text()), os.getpid())
        self.assertEqual(waited, pending)
        self.assertTrue(os.WIFEXITED(status))
        self.assertEqual(os.WEXITSTATUS(status), 19)
        with self.assertRaises(ChildProcessError):
            os.waitpid(pending, os.WNOHANG)

        # Compare the shell's own receipts with independent child records.
        failure = f'Failed to wait for child process: {os.strerror(errno.EIO)}\n'
        # A slow pipe read can add live scans, or retire the third child
        # before shutdown. In either order each final receipt is unique.
        scan = f'fixture scan {pending}\n'
        before, marker, after = stderr.partition(f'fixture deferred {deferred}\n')
        self.assertTrue(marker, stderr)
        # With synchronous fallback there is exactly one dispatch scan
        # before the third command and no idle scans before shutdown.
        fault = f'fixture reader {reader_error}\n' if reader_error else ''
        if reader_error:
            self.assertEqual(before.count(scan), 1)
        else:
            self.assertGreaterEqual(before.count(scan), 1)
        self.assertEqual(before, f'fixture collected {completed}\n'
                         'Command exited with status 7\n'
                         f'fixture unresolved {pending}\n{failure}{fault}' + scan * before.count(scan))
        both = f'{failure}{fault}{scan}fixture scan {deferred}\n'
        pending_exit = f'exec: child {pending} pending at exit\n'
        result = f'exec: child {deferred} {outcome}\n'
        self.assertFalse((root / 'must-not-run').exists())
        if poll_error:
            prefix = 'fixture accepted prefix\n' if poll_error == errno.ENOMEM else ''
            self.assertEqual(after, f'{prefix}fixture sink threw\n{scan}fixture scan {deferred}\n')
            diagnostic = f'exec: child {deferred} poll failed (errno {poll_error}), diagnostic failed\n'
            self.assertIn(diagnostic + pending_exit + result, stdout)
            self.assertEqual(stdout.count('exec: child '), 3)
            self.assertEqual(stdout.count('neurodeck> '), 3)
            self.assertNotIn('Exiting Neurodeck shell', stdout)
            return

        if not reader_error and after.startswith(both + result):
            self.assertGreaterEqual(after.count(scan), 2)
            self.assertEqual(after, both + result + scan * (after.count(scan) - 1) + pending_exit)
        else:
            self.assertEqual(after, both + pending_exit + result)
        self.assertEqual(stdout.count('Exiting Neurodeck shell...'), int(bool(ending)))
        self.assertEqual(stdout.count('Exiting Neurodeck shell. Goodbye!'), 1)
        self.assertNotIn(str(pending), stdout)

    def check_prompt(self, root, ending, *, pipe=False):
        link_fixture(root)
        with ExitStack() as stack:
            if pipe:
                source, writer = os.pipe()
                feed = stack.enter_context(os.fdopen(writer, 'wb', 0))
                send = feed.write
                finish = feed.close
            else:
                master, source = os.openpty()
                stack.callback(os.close, master)
                attrs = termios.tcgetattr(source)
                self.assertTrue(attrs[3] & termios.ICANON)

                def send(data):
                    return os.write(master, data)

                def finish():
                    send(attrs[6][termios.VEOF])

            stack.callback(os.close, source)
            reader, writer = os.pipe()
            stack.callback(os.close, reader)
            gate = stack.enter_context(os.fdopen(writer, 'wb', 0))
            shell = stack.enter_context(subprocess.Popen(
                [SHELL], cwd=root, env=fixture_env(), stdin=source, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, pass_fds=(reader,), bufsize=0))
            deadline = time.monotonic() + 5
            try:
                read_prompt(shell.stdout, deadline)
                for mode in ('completed', 'pending'):
                    line = f'exec ./python -I child.py --child {mode} {reader}\n'
                    if pipe and mode == 'pending':
                        # One write gives getline a chance to read ahead. Keep the
                        # pipe open without sending more until the child exits.
                        batch = line.encode() + b'open buffered\nopen res'
                        self.assertEqual(send(batch), len(batch))
                        response = read_until(shell.stdout, deadline, b'neurodeck> ', count=2)
                        self.assertEqual(response.count(b"Attempting to open 'buffered'"), 1)
                        self.assertEqual(response.count(b'neurodeck> '), 2)
                    else:
                        send(line.encode())
                        read_prompt(shell.stdout, deadline)
                completed, first = map(int, (root / 'completed').read_text().split())
                pending, parent = map(int, (root / 'pending').read_text().split())
                self.assertEqual((first, parent), (shell.pid, shell.pid))

                failure = os.strerror(errno.EIO)
                expected = (f'fixture collected {completed}\n'
                            'Command exited with status 7\n'
                            f'fixture unresolved {pending}\n'
                            f'Failed to wait for child process: {failure}\n').encode()
                scan = f'fixture scan {pending}\n'.encode()
                receipt = f'exec: child {pending} exited with status 19\n'.encode()

                # A buffered command also causes one dispatch scan. Require
                # another scan while waiting for the rest of the line.
                before = read_until(shell.stderr, deadline, scan, count=2 if pipe else 1)
                self.assertEqual(before, expected + scan * before.count(scan))
                if not pipe and ending == 'command':
                    send(b'\n')
                    self.assertEqual(read_prompt(shell.stdout, deadline), b'neurodeck> ')
                    send(b'open res')

                if ending != 'live-eof':
                    # No further input, including EOF, until the shell reaps this PID.
                    gate.write(b'x')
                    after = read_until(shell.stderr, deadline, receipt)
                    self.assertGreaterEqual(after.count(scan), 1)
                    self.assertEqual(after, scan * after.count(scan) + receipt)
                    self.assertFalse(Path(f'/proc/{pending}').exists())
                    self.assertIsNone(shell.poll())
                    if ending == 'command':
                        send(b'umed\n')
                        response = read_prompt(shell.stdout, deadline)
                        self.assertEqual(response.count(b"Attempting to open 'resumed'"), 1)
                finish()
                out, err = shell.communicate(timeout=max(0, deadline - time.monotonic()))
                if ending == 'live-eof':
                    live, waited, status = collect_adopted(pending, gate)
                    self.assertTrue(live)
                    self.assertEqual(waited, pending)
                    self.assertTrue(os.WIFEXITED(status))
                    self.assertEqual(os.WEXITSTATUS(status), 19)
                    self.assertGreaterEqual(err.count(scan), 1)
                    self.assertEqual(err, scan * err.count(scan)
                                     + f'exec: child {pending} pending at exit\n'.encode())
                else:
                    self.assertEqual(err, b'')
            finally:
                gate.close()
                if shell.poll() is None:
                    shell.kill()
                    shell.wait()
                adopted = reap_leftovers()

        self.assertEqual(adopted, [])
        self.assertEqual(shell.returncode, 0, err)
        if pipe and ending != 'command':
            # EOF dispatches the unterminated final line exactly once.
            self.assertEqual(out.count(b"Attempting to open 'res'"), 1)
            self.assertIn(b'neurodeck> \nExiting Neurodeck shell. Goodbye!\n', out)
        else:
            self.assertTrue(out.startswith(b'\nExiting Neurodeck shell. Goodbye!\n'), out)

    def test_child_exits_at_terminal_prompt(self):
        for ending in ('command', 'eof', 'live-eof'):
            with self.subTest(ending=ending), tempfile.TemporaryDirectory() as directory:
                self.check_prompt(Path(directory), ending)

    def test_child_exits_during_pipe_read(self):
        for ending in ('command', 'eof', 'live-eof'):
            with self.subTest(ending=ending), tempfile.TemporaryDirectory() as directory:
                self.check_prompt(Path(directory), ending, pipe=True)

    def test_pipe_reader_startup_failure(self):
        for error in ('EAGAIN', 'bad_alloc'):
            for ending in EXIT_AND_EOF:
                with self.subTest(error=error, ending=ending), tempfile.TemporaryDirectory() as directory:
                    self.check_exit(Path(directory), ending, None, 'exited with status 23',
                                    reader_error=error)

    def check_blank_fallback(self, root, error, blank):
        link_fixture(root)
        reader, writer = os.pipe()
        env = dict(fixture_env(), FIXTURE_READER_ERROR=error)
        with os.fdopen(reader, 'rb'), os.fdopen(writer, 'wb', 0) as gate, \
                subprocess.Popen([SHELL], cwd=root, env=env, pass_fds=(reader,),
                                 stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, bufsize=0) as shell:
            deadline = time.monotonic() + 5
            try:
                read_prompt(shell.stdout, deadline)
                for mode in ('completed', 'pending'):
                    shell.stdin.write(f'exec ./python -I child.py --child {mode} {reader}\n'.encode())
                    read_prompt(shell.stdout, deadline)
                pending, parent = map(int, (root / 'pending').read_text().split())
                self.assertEqual(parent, shell.pid)
                fault = f'fixture reader {error}\n'.encode()
                before = read_until(shell.stderr, deadline, fault)
                self.assertIn(f'fixture unresolved {pending}\n'.encode(), before)
                self.assertNotIn(b'fixture scan', before)

                # Ensure the child exited during the synchronous read. Only
                # the shell can wait for it, so observe its state via procfs.
                gate.write(b'x')
                status = Path(f'/proc/{pending}/status')
                while 'State:\tZ' not in status.read_text():
                    if time.monotonic() >= deadline:
                        self.fail('gated child did not become waitable')
                    time.sleep(0.005)

                shell.stdin.write(blank)
                self.assertEqual(read_prompt(shell.stdout, deadline), b'neurodeck> ')
                self.assertFalse(status.exists(), 'child still waitable at the next prompt')
                receipt = f'exec: child {pending} exited with status 19\n'.encode()
                self.assertEqual(read_until(shell.stderr, deadline, receipt),
                                 f'fixture scan {pending}\n'.encode() + receipt)
                self.assertIsNone(shell.poll())
                out, err = shell.communicate(timeout=max(0, deadline - time.monotonic()))
                self.assertEqual(shell.returncode, 0, err)
                self.assertEqual(err, b'')
                self.assertTrue(out.startswith(b'\nExiting Neurodeck shell. Goodbye!\n'), out)
            finally:
                gate.close()
                if shell.poll() is None:
                    shell.kill()
                    shell.wait()
                adopted = reap_leftovers()
        self.assertEqual(adopted, [])

    def test_blank_line_after_reader_failure(self):
        for error in ('EAGAIN', 'bad_alloc'):
            for blank in (b'\n', b' \t\n'):
                with self.subTest(error=error, blank=blank), tempfile.TemporaryDirectory() as directory:
                    self.check_blank_fallback(Path(directory), error, blank)

    def test_poll_diagnostic_failure(self):
        ending = 'exec ./python -I child.py --child must-not-run 0\nexit\n'
        for error in (errno.EIO, errno.ENOMEM):
            with self.subTest(error=error), tempfile.TemporaryDirectory() as directory:
                self.check_exit(Path(directory), ending, None, 'exited with status 23',
                                poll_error=error)

    def test_live_child_at_exit(self):
        for ending in EXIT_AND_EOF:
            for variant, outcome in (
                (None, 'exited with status 23'),
                ('FIXTURE_SIGNAL', f'killed by signal {signal.SIGTERM}'),
                ('FIXTURE_STEAL_WAIT', 'no longer waitable'),
            ):
                with self.subTest(ending=ending, variant=variant), tempfile.TemporaryDirectory() as directory:
                    self.check_exit(Path(directory), ending, variant, outcome)


if __name__ == '__main__':
    if sys.argv[1:2] == ['--child']:
        sys.exit(child(sys.argv[2], int(sys.argv[3])))
    SHELL = Path(sys.argv.pop(1)).resolve()
    # Only this test process adopts orphaned descendants. No host changes.
    PR_SET_CHILD_SUBREAPER = 36
    if ctypes.CDLL(None, use_errno=True).prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0):
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error))
    unittest.main()
