"""Linux characterization of real shell exit after a foreground wait error."""
import ctypes
import errno
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest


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


class ShellExitTest(unittest.TestCase):
    def check_exit(self, root, ending, variant, outcome):
        env = os.environ.copy()
        for key in ('FIXTURE_STEAL_WAIT', 'FIXTURE_SIGNAL'):
            env.pop(key, None)
        if variant:
            env[variant] = '1'
        # The tokenizer splits on whitespace, including inside path names.
        (root / 'python').symlink_to(sys.executable)
        (root / 'child.py').symlink_to(Path(__file__).resolve())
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

        self.assertEqual(shell.returncode, 0, stderr)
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
        self.assertEqual(stderr, f'fixture collected {completed}\n'
                         'Command exited with status 7\n'
                         f'fixture unresolved {pending}\n'
                         f'{failure}fixture scan {pending}\n'
                         f'fixture deferred {deferred}\n'
                         f'{failure}fixture scan {pending}\n'
                         f'fixture scan {deferred}\n'
                         f'exec: child {pending} pending at exit\n'
                         f'exec: child {deferred} {outcome}\n')
        self.assertFalse((root / 'must-not-run').exists())
        self.assertEqual(stdout.count('Exiting Neurodeck shell...'), int(bool(ending)))
        self.assertEqual(stdout.count('Exiting Neurodeck shell. Goodbye!'), 1)
        self.assertNotIn(str(pending), stdout)

    def test_live_child_at_exit(self):
        for ending in ('exit\nexec ./python -I child.py --child must-not-run 0\n', ''):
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
