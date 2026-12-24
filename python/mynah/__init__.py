"""Run Mynah scripts from Python. Each script runs as its own `mynah` process.

    run(script, ...)      -> Result               (blocking)
    stream(script, ...)   -> iterator of lines    (blocking)
    arun(script, ...)     -> awaitable Result     (asyncio)
    astream(script, ...)  -> async iterator of lines (asyncio)

A failure raises MynahError. A timeout, leaving a stream early, or cancelling the task stops
the script together with the agents it started.
"""

import asyncio
import atexit
import json
import os
import signal
import subprocess
import sys
import threading

__all__ = ["run", "stream", "arun", "astream", "Result", "MynahError"]
__version__ = "1.4.0"

WINDOWS = sys.platform == "win32"
STOP_GRACE = 2.0                    # seconds between asking to end and forcing it
LINE_LIMIT = 16 * 1024 * 1024       # longest output line astream accepts
EXIT_KINDS = {64: "usage", 65: "compile", 70: "runtime", 74: "file"}

_running = set()                    # process ids still running, stopped when Python exits
_running_lock = threading.Lock()


class MynahError(Exception):
    """kind: compile, runtime, file, usage, exit, spawn, timeout or output"""

    def __init__(self, message, *, kind, script, exit_code=None, stdout="", stderr=""):
        super().__init__(message)
        self.kind = kind
        self.script = script
        self.exit_code = exit_code
        self.stdout = stdout
        self.stderr = stderr


class Result:
    def __init__(self, script, stdout, stderr):
        self.script = script
        self.stdout = stdout
        self.stderr = stderr
        self.lines = stdout.splitlines()

    def json(self):
        """The last line that is not empty, parsed as JSON: the usual way for a script to return a value"""
        for line in reversed(self.lines):
            if line.strip():
                return json.loads(line)
        raise MynahError(f"mynah script printed nothing: {self.script}", kind="output", script=self.script,
                        stdout=self.stdout, stderr=self.stderr)

    def __repr__(self):
        return f"Result(script={self.script!r}, lines={len(self.lines)})"


# --- starting and stopping -------------------------------------------------------------------

def _command(script, args, log, bin):
    program = bin or os.environ.get("MYNAH_BIN") or "mynah"
    # a script path that starts with "-" gets "./" in front, so mynah does not read it as an option
    # (this works with every mynah version, unlike "--")
    path = os.fspath(script)
    if isinstance(path, bytes):
        path = os.fsdecode(path)
    if path.startswith("-"):
        path = "./" + path
    return [program, "--log", log or os.devnull, path, *map(str, args)]


def _encode_input(value):
    if value is None:
        return None
    if isinstance(value, bytes):
        return value
    if isinstance(value, str):
        return value.encode("utf-8")
    return (json.dumps(value, ensure_ascii=False) + "\n").encode("utf-8")


def _spawn_options():
    # Its own process group (POSIX), so the agents it starts can be stopped with it
    return {} if WINDOWS else {"start_new_session": True}


def _track(pid, add):
    with _running_lock:
        (_running.add if add else _running.discard)(pid)


def _stop_tree(pid):
    """Asks the process and its agents to end, and forces them STOP_GRACE seconds later"""
    if WINDOWS:
        subprocess.run(["taskkill", "/pid", str(pid), "/T", "/F"], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW)
        return

    # The group is signalled even after mynah itself has ended: an agent may still be running in it
    def kill(sig):
        try:
            os.killpg(pid, sig)
        except OSError:
            pass                    # the group is gone

    kill(signal.SIGTERM)
    timer = threading.Timer(STOP_GRACE, kill, (signal.SIGKILL,))
    timer.daemon = True
    timer.start()


@atexit.register
def _stop_all():
    with _running_lock:
        pids = list(_running)
    for pid in pids:
        _stop_tree(pid)


def _failure(script, code, stdout, stderr, stopped):
    """Turns how the process ended into an error, or None when it succeeded"""
    details = {"script": str(script), "exit_code": code, "stdout": stdout, "stderr": stderr}
    if stopped == "timeout":
        return MynahError(f"mynah script timed out: {script}", kind="timeout", **details)
    if code == 0:
        return None
    message = stderr.strip() or f"mynah exited with code {code}"
    return MynahError(message, kind=EXIT_KINDS.get(code, "exit"), **details)


def _spawn_error(script, err):
    return MynahError(f"cannot run mynah: {err}", kind="spawn", script=str(script))


def _decode(data):
    return data.decode("utf-8", errors="replace")


def _line(data):
    return _decode(data).rstrip("\r\n")


# --- blocking --------------------------------------------------------------------------------

def _popen(script, input, args, cwd, env, log, bin):
    try:
        proc = subprocess.Popen(_command(script, args, log, bin), cwd=cwd, env=env,
                                stdin=subprocess.DEVNULL if input is None else subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, **_spawn_options())
    except OSError as err:
        raise _spawn_error(script, err) from err
    _track(proc.pid, True)
    return proc


def run(script, *, input=None, args=(), cwd=None, env=None, log=None, bin=None, timeout=None):
    """Runs the script to the end and returns its output. Raises MynahError if it fails.

    input: written to standard input; str or bytes as is, any other value as one line of JSON.
    args: the script's arguments, args(). log: log file path; by default nothing is logged.
    bin: the mynah program; by default MYNAH_BIN, then mynah on the PATH.
    timeout: seconds before the script and its agents are stopped.
    """
    data = _encode_input(input)
    proc = _popen(script, data, args, cwd, env, log, bin)
    stopped = None
    try:
        try:
            out, err = proc.communicate(data, timeout=timeout)
        except subprocess.TimeoutExpired:
            stopped = "timeout"
            _stop_tree(proc.pid)
            out, err = proc.communicate()
        except BaseException:           # KeyboardInterrupt and the like: do not leave it running
            _stop_tree(proc.pid)
            proc.wait()
            raise
    finally:
        _track(proc.pid, False)
    stdout, stderr = _decode(out), _decode(err)
    error = _failure(script, proc.returncode, stdout, stderr, stopped)
    if error:
        raise error
    return Result(str(script), stdout, stderr)


def stream(script, *, input=None, args=(), cwd=None, env=None, log=None, bin=None, timeout=None):
    """Yields each line the script prints, as soon as mynah writes it out. Raises MynahError at the end if it failed.
    Leaving the loop early (break, an exception, closing the generator) stops the script and its agents."""
    data = _encode_input(input)
    proc = _popen(script, data, args, cwd, env, log, bin)
    errors = []
    stopped = []

    def read_stderr():
        errors.append(proc.stderr.read())

    def write_stdin():
        try:
            proc.stdin.write(data)
            proc.stdin.close()
        except OSError:
            pass                        # the script ended without reading its input

    threads = [threading.Thread(target=read_stderr, daemon=True)]
    if data is not None:
        threads.append(threading.Thread(target=write_stdin, daemon=True))
    for t in threads:
        t.start()

    def on_timeout():
        stopped.append("timeout")
        _stop_tree(proc.pid)

    timer = None
    if timeout is not None:
        timer = threading.Timer(timeout, on_timeout)
        timer.daemon = True
        timer.start()

    finished = False
    try:
        for raw in proc.stdout:
            yield _line(raw)
        proc.wait()
        finished = True
    finally:
        if timer:
            timer.cancel()
        if not finished:
            _stop_tree(proc.pid)
            proc.wait()
        for t in threads:
            t.join()
        for pipe in (proc.stdout, proc.stderr, proc.stdin):
            if pipe:
                pipe.close()
        _track(proc.pid, False)
    error = _failure(script, proc.returncode, "", _decode(errors[0] if errors else b""),
                     stopped[0] if stopped else None)
    if error:
        raise error


# --- asyncio ---------------------------------------------------------------------------------

async def _aspawn(script, input, args, cwd, env, log, bin):
    try:
        proc = await asyncio.create_subprocess_exec(
            *_command(script, args, log, bin), cwd=cwd, env=env,
            stdin=subprocess.DEVNULL if input is None else subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, limit=LINE_LIMIT, **_spawn_options())
    except OSError as err:
        raise _spawn_error(script, err) from err
    _track(proc.pid, True)
    return proc


async def _write_stdin(proc, data):
    try:
        proc.stdin.write(data)
        await proc.stdin.drain()
        proc.stdin.close()
    except (BrokenPipeError, ConnectionResetError):
        pass                            # the script ended without reading its input


async def arun(script, *, input=None, args=(), cwd=None, env=None, log=None, bin=None, timeout=None):
    """run() for asyncio. Cancelling the task stops the script and its agents."""
    data = _encode_input(input)
    proc = await _aspawn(script, data, args, cwd, env, log, bin)
    stopped = None
    try:
        try:
            out, err = await asyncio.wait_for(proc.communicate(data), timeout)
        except asyncio.TimeoutError:
            stopped = "timeout"
            _stop_tree(proc.pid)
            out, err = await proc.communicate()
        except BaseException:           # cancelled
            _stop_tree(proc.pid)
            raise
    finally:
        _track(proc.pid, False)
    stdout, stderr = _decode(out), _decode(err)
    error = _failure(script, proc.returncode, stdout, stderr, stopped)
    if error:
        raise error
    return Result(str(script), stdout, stderr)


async def astream(script, *, input=None, args=(), cwd=None, env=None, log=None, bin=None, timeout=None):
    """stream() for asyncio. Leaving the loop early or cancelling the task stops the script and its agents."""
    data = _encode_input(input)
    proc = await _aspawn(script, data, args, cwd, env, log, bin)
    loop = asyncio.get_running_loop()
    stderr_task = loop.create_task(proc.stderr.read())
    stdin_task = loop.create_task(_write_stdin(proc, data)) if data is not None else None
    stopped = []

    def on_timeout():
        stopped.append("timeout")
        _stop_tree(proc.pid)

    timer = loop.call_later(timeout, on_timeout) if timeout is not None else None
    finished = False
    try:
        while True:
            raw = await proc.stdout.readline()
            if not raw:
                break
            yield _line(raw)
        await proc.wait()
        finished = True
    finally:
        if timer:
            timer.cancel()
        if not finished:
            _stop_tree(proc.pid)
            stderr_task.cancel()
            if stdin_task:
                stdin_task.cancel()
            try:
                await proc.wait()       # do not leave the ended process unreaped
            except BaseException:
                pass
        _track(proc.pid, False)
    if stdin_task:
        await stdin_task
    error = _failure(script, proc.returncode, "", _decode(await stderr_task), stopped[0] if stopped else None)
    if error:
        raise error
