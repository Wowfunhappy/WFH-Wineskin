#!/usr/bin/env python
"""Inspect or control one explicitly identified Penny process on macOS.

Examples (each requires the live Penny PID):
  penny-window.py --pid 123 list
  penny-window.py --pid 123 capture --window-id 456 --output /tmp/penny.png
  penny-window.py --pid 123 key --key-code 36
  penny-window.py --pid 123 key --key-code 36 --duration-ms 50
  penny-window.py --pid 123 key --key-code 36 --release-only

Capture uses only screencapture's single-window option. Keys use PostToPid,
never the session event tap, and never activate an application. A normal key
press requires the exact process to remain frontmost before BOTH events. If
focus changes after key-down, no release is sent while the game is off-front.
The action reports a pending release; --release-only can recover after that
same game process is frontmost again. Default taps have no intentional hold.
Posting has no delivery acknowledgment, and focus checking/posting cannot be
atomic. SIGKILL or system failure cannot guarantee that cleanup runs.

Python 2.7 compatible. Importing this module performs no GUI operations.
"""
from __future__ import print_function
import argparse
import ctypes
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import time

GAME = 'PennysBigBreakaway.exe'
GAME_TOKEN = re.compile(r'(?:^|[\\/\s\"\'])PennysBigBreakaway\.exe(?=$|[\s\"\'])')
WINE_LOADERS = ('wine', 'wine64', 'wine-preloader', 'wine64-preloader')
# Ordinary game keys only: no modifiers, system/media keys, or chord syntax.
KEYS = {
    0: 'A', 1: 'S', 2: 'D', 3: 'F', 4: 'H', 5: 'G', 6: 'Z',
    7: 'X', 8: 'C', 9: 'V', 11: 'B', 12: 'Q', 13: 'W', 14: 'E',
    15: 'R', 16: 'Y', 17: 'T', 31: 'O', 32: 'U', 34: 'I', 35: 'P',
    36: 'Return', 37: 'L', 38: 'J', 40: 'K', 45: 'N', 46: 'M',
    48: 'Tab', 49: 'Space', 51: 'Delete', 53: 'Escape',
    123: 'Left', 124: 'Right', 125: 'Down', 126: 'Up',
}


class GuardError(Exception):
    pass


def positive_int(value):
    number = int(value, 10)
    if number <= 0:
        raise argparse.ArgumentTypeError('must be a positive integer')
    return number


def process_identity(pid):
    """Read identity without launching or messaging the target application."""
    libproc = ctypes.CDLL('/usr/lib/libproc.dylib')
    libproc.proc_pidpath.argtypes = (ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32)
    libproc.proc_pidpath.restype = ctypes.c_int
    path = ctypes.create_string_buffer(4096)
    if libproc.proc_pidpath(pid, path, len(path)) <= 0:
        raise GuardError('cannot inspect PID %d executable' % pid)
    native_path = path.value.decode('utf-8', 'replace')
    if os.path.basename(native_path) not in WINE_LOADERS:
        raise GuardError('PID %d is not a Wine loader/preloader' % pid)
    environment = os.environ.copy()
    environment['LC_ALL'] = 'C'
    process = subprocess.Popen(['/bin/ps', '-p', str(pid), '-o', 'lstart=', '-o', 'command='],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=environment)
    output, error = process.communicate()
    if process.returncode or not output.strip():
        raise GuardError('PID %d no longer exists or cannot be inspected' % pid)
    text = output.decode('utf-8', 'replace').strip()
    # lstart is five whitespace-separated fields; retain it to detect PID reuse.
    fields = text.split(None, 5)
    if len(fields) != 6:
        raise GuardError('cannot parse PID %d creation time and command' % pid)
    start = ' '.join(fields[:5])
    command = fields[5]
    if not GAME_TOKEN.search(command):
        raise GuardError('PID %d command does not contain the exact %s filename' % (pid, GAME))
    return (native_path, start, command)


def verify_identity(pid, expected):
    if process_identity(pid) != expected:
        raise GuardError('PID %d identity changed; refusing action' % pid)


def load_gui():
    import Quartz
    from AppKit import NSWorkspace
    return Quartz, NSWorkspace


def front_pid(workspace):
    try:
        application = workspace.sharedWorkspace().frontmostApplication()
        if application is None:
            raise GuardError('cannot determine the frontmost application')
        return int(application.processIdentifier())
    except Exception as error:
        raise GuardError('cannot determine frontmost PID: %s' % error)


def require_front(pid, workspace):
    actual = front_pid(workspace)
    if actual != pid:
        raise GuardError('PID %d is not frontmost (front PID %d)' % (pid, actual))


def game_windows(pid, quartz):
    options = quartz.kCGWindowListOptionOnScreenOnly | quartz.kCGWindowListExcludeDesktopElements
    windows = quartz.CGWindowListCopyWindowInfo(options, quartz.kCGNullWindowID)
    if windows is None:
        raise GuardError('cannot enumerate windows in this GUI session')
    result = []
    for window in windows:
        if int(window.get('kCGWindowOwnerPID', -1)) != pid or int(window.get('kCGWindowLayer', -1)) != 0:
            continue
        bounds = window.get('kCGWindowBounds') or {}
        width, height = float(bounds.get('Width', 0)), float(bounds.get('Height', 0))
        if width <= 0 or height <= 0:
            continue
        result.append({'window_id': int(window['kCGWindowNumber']), 'pid': pid,
                       'title': window.get('kCGWindowName') or '',
                       'bounds': {'x': float(bounds.get('X', 0)), 'y': float(bounds.get('Y', 0)),
                                  'width': width, 'height': height}})
    return sorted(result, key=lambda item: item['window_id'])


def selected_window(pid, window_id, quartz):
    for window in game_windows(pid, quartz):
        if window['window_id'] == window_id:
            return window
    raise GuardError('window %d is not a visible layer-0 window of PID %d' % (window_id, pid))


def capture_window(args, identity, quartz):
    destination = os.path.abspath(args.output)
    if not destination.lower().endswith('.png'):
        raise GuardError('capture output must have a .png extension')
    if os.path.lexists(destination):
        raise GuardError('refusing to overwrite existing output: %s' % destination)
    verify_identity(args.pid, identity)
    selected_window(args.pid, args.window_id, quartz)
    fd, temporary = tempfile.mkstemp(prefix='.penny-window-', suffix='.png', dir=os.path.dirname(destination))
    os.close(fd)
    try:
        # This command has no desktop, region, interactive, or fallback path.
        subprocess.check_call(['/usr/sbin/screencapture', '-x', '-o', '-t', 'png',
                               '-l', str(args.window_id), temporary])
        verify_identity(args.pid, identity)
        selected_window(args.pid, args.window_id, quartz)
        with open(temporary, 'rb') as image:
            if image.read(8) != b'\x89PNG\r\n\x1a\n':
                raise GuardError('window capture did not produce a PNG image')
        # Publish without replacing a file created concurrently by somebody else.
        os.link(temporary, destination)
        print(json.dumps({'captured_window_id': args.window_id, 'pid': args.pid,
                          'output': destination}, sort_keys=True))
    finally:
        os.unlink(temporary)


def post_key(args, identity, quartz, workspace):
    if not 0 <= args.duration_ms <= 250:
        raise GuardError('key duration must be between 0 and 250 milliseconds')
    if args.release_only and args.duration_ms:
        raise GuardError('--release-only cannot hold a key')
    if not hasattr(quartz, 'CGEventPostToPid'):
        raise GuardError('targeted keyboard posting is unavailable; no global fallback is permitted')
    verify_identity(args.pid, identity)
    require_front(args.pid, workspace)
    down = quartz.CGEventCreateKeyboardEvent(None, args.key_code, True)
    up = quartz.CGEventCreateKeyboardEvent(None, args.key_code, False)
    if down is None or up is None:
        raise GuardError('could not create keyboard events')
    quartz.CGEventSetFlags(down, 0)
    quartz.CGEventSetFlags(up, 0)
    quartz.CGEventSetIntegerValueField(down, quartz.kCGKeyboardEventAutorepeat, 0)
    quartz.CGEventSetIntegerValueField(up, quartz.kCGKeyboardEventAutorepeat, 0)
    if args.release_only:
        verify_identity(args.pid, identity)
        require_front(args.pid, workspace)
        quartz.CGEventPostToPid(args.pid, up)
        print(json.dumps({'posted_release_only': args.key_code, 'pid': args.pid}, sort_keys=True))
        return
    previous_handlers = {}
    down_posted = False
    failure = None

    def interrupted(signum, frame):
        raise GuardError('key action interrupted by signal %d' % signum)

    for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        previous_handlers[signum] = signal.signal(signum, interrupted)
    try:
        verify_identity(args.pid, identity)
        require_front(args.pid, workspace)
        down_posted = True  # Also attempt guarded cleanup if posting is interrupted.
        quartz.CGEventPostToPid(args.pid, down)
        remaining = args.duration_ms / 1000.0
        while remaining > 0:
            step = min(0.01, remaining)
            time.sleep(step)
            remaining -= step
            require_front(args.pid, workspace)
    except (Exception, KeyboardInterrupt) as error:
        failure = str(error)
    finally:
        # Attempt only a front-guarded release, even after an interrupt.
        for signum in previous_handlers:
            signal.signal(signum, signal.SIG_IGN)
        try:
            if down_posted:
                verify_identity(args.pid, identity)
                require_front(args.pid, workspace)
                quartz.CGEventPostToPid(args.pid, up)
                time.sleep(0.01)  # Posting is asynchronous; no further key action.
        except (Exception, KeyboardInterrupt) as error:
            pending = ('release not posted; key %d may remain down in PID %d. '
                       'Use key --key-code %d --release-only only after that Penny process '
                       'is frontmost again. Reason: %s' % (args.key_code, args.pid, args.key_code, error))
            failure = (failure + '; ' if failure else '') + pending
        finally:
            for signum, previous in previous_handlers.items():
                signal.signal(signum, previous)
    if failure:
        raise GuardError(failure)
    print(json.dumps({'posted_key_code': args.key_code, 'key': KEYS[args.key_code],
                      'duration_ms': args.duration_ms, 'pid': args.pid}, sort_keys=True))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--pid', type=positive_int, required=True, help='exact live Penny game process ID')
    commands = parser.add_subparsers(dest='command')
    commands.add_parser('list', help='list only this game process\'s visible windows')
    capture = commands.add_parser('capture', help='capture one explicitly selected game window to a new PNG')
    capture.add_argument('--window-id', type=positive_int, required=True)
    capture.add_argument('--output', required=True)
    key = commands.add_parser('key', help='post one short, targeted, frontmost-only game key press')
    key.add_argument('--key-code', type=int, choices=sorted(KEYS), required=True)
    key.add_argument('--duration-ms', type=int, default=0, help='hold 0..250 ms; default is an immediate tap')
    key.add_argument('--release-only', action='store_true', help='front-guarded recovery for a previously unreleased key')
    args = parser.parse_args(argv)
    if not args.command:
        parser.error('choose list, capture, or key')
    try:
        identity = process_identity(args.pid)
        quartz, workspace = load_gui()
        if args.command == 'list':
            windows = game_windows(args.pid, quartz)
            verify_identity(args.pid, identity)
            print(json.dumps({'pid': args.pid, 'windows': windows}, sort_keys=True))
        elif args.command == 'capture':
            capture_window(args, identity, quartz)
        else:
            post_key(args, identity, quartz, workspace)
        return 0
    except (GuardError, OSError, subprocess.CalledProcessError, ImportError) as error:
        print('Refused/failed: %s' % error, file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
