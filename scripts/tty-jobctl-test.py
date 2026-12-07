#!/usr/bin/env python3
"""
Interactive job-control smoke: boots RTMux under qemu, logs in over the serial
console, and drives the shell with the terminal's control bytes.

  - ^C ends a foreground `sleep 100` and the prompt returns promptly
  - ^Z stops it ("Stopped"), `jobs` lists it, `fg` resumes it, ^C then ends it
  - with `stty tostop`, a background writer is stopped by SIGTTOU
  - the shell itself survives ^C, ^\\ and ^Z typed at an idle prompt
  - a login gets a session of its own and the console with it: its user holds
    /dev/text, a process it leaves behind can do nothing with the console after
    logout, and the next login finds cooked settings
  - a login that cannot take the terminal ends without a shell
  - the shell init falls back to when getty ends has the console

Build first, then run:  make -j && python3 scripts/tty-jobctl-test.py
Exit status is nonzero if any check fails.
"""
import importlib.util
import os
import re
import sys
import time

TOP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
spec = importlib.util.spec_from_file_location(
    "vi_test", os.path.join(TOP, "scripts", "vi-test.py"))
vi = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vi)

PROMPT = b"# "


def say(q, data):
    """Send data, and only look at output that comes after it."""
    q.pos = q.mark()
    q.send(data)


def timed_prompt(q, secs):
    t0 = time.time()
    ok = q.expect(PROMPT, secs)
    return ok, time.time() - t0


def run(q, cmd):
    """Run cmd at the shell prompt and return what it printed."""
    say(q, cmd + "\r")
    start = q.pos
    if not q.expect(b"\n" + q.prompt, 20):
        return b""
    return q.slice(start, q.pos).replace(b"\r", b"")


def session_of(ps, name):
    """The SID ps shows for the process whose command ends in name."""
    for line in ps.splitlines():
        fields = line.split()
        if len(fields) >= 8 and fields[-1].endswith(name):
            return fields[2]
    return None


def log_in(q, c, user, password, prompt):
    say(q, user + b"\r")
    if not c.ok(q.expect(b"Password:", 20), "password prompt for " + user.decode()):
        return False
    say(q, password + b"\r")
    q.prompt = prompt
    return c.ok(q.expect(prompt, 20), "shell for " + user.decode())


def login_sessions(q, c):
    print("== each login has a session of its own and holds the console ==")
    say(q, "exit\r")
    if not c.ok(q.expect(b"login: ", 20), "logout returns to getty"):
        return
    if not log_in(q, c, b"rtmuxuser", b"rtmux", b"$ "):
        return
    out = run(q, "ls -l /dev/text")
    c.ok(re.search(rb"crw--w---- +1 +1000 +1000 ", out) is not None,
         "the console is the logged-in user's, mode 0620")
    out = run(q, "ps")
    getty, login = session_of(out, b"getty"), session_of(out, b"login")
    c.ok(getty is not None and login is not None and getty != login,
         "login's session (%s) is not getty's (%s)" % (login, getty))
    say(q, "syscall_testing --tty-console-left-over &\r")
    c.ok(q.expect(b"tty-left-over: waiting", 20), "a process is left behind")
    run(q, "stty -isig -echo -icanon")
    mark = q.mark()
    # What is typed ahead of the logout must not reach the next login prompt.
    say(q, "exit\rzzzz")
    c.ok(q.expect(b"login: ", 20), "logout returns to getty again")
    q.pos = mark
    c.ok(q.expect(b"tty-left-over: PASS", 20),
         "the left-over process cannot take or read the console")
    q.pos = mark
    # getty has the line back: an empty name draws a new prompt.
    time.sleep(1.0)
    say(q, "\r")
    if not c.ok(q.expect(b"login: ", 10) and
                b"Password" not in q.slice(mark),
                "getty reads the console, and nothing typed ahead of it"):
        return
    if not log_in(q, c, b"root", b"RTMux", PROMPT):
        return
    flags = run(q, "stty -a").split()
    c.ok(all(f in flags for f in (b"isig", b"echo", b"icanon")),
         "the next login finds isig, echo and icanon set")
    out = run(q, "ls -l /dev/text")
    c.ok(re.search(rb"crw--w---- +1 +0 +0 ", out) is not None,
         "the console is root's during a root login")

    print("== a login inside a session cannot change who holds the console ==")
    say(q, "/bin/login rtmuxuser\r")
    if not c.ok(q.expect(b"Password:", 20), "a nested login asks"):
        return
    say(q, "rtmux\r")
    c.ok(q.expect(b"belongs to another user's session", 20),
         "it refuses a user who could not read the console")
    c.ok(q.expect(PROMPT, 10), "and the root shell goes on")

    print("== a login that cannot take the terminal ends ==")
    say(q, "syscall_testing --tty-held-login\r")
    if not c.ok(q.expect(b"Password:", 20), "login in its own session asks"):
        return
    say(q, "RTMux\r")
    c.ok(q.expect(b"login: cannot take the terminal", 20),
         "it cannot take the terminal")
    c.ok(q.expect(b"tty-held-login: status 1", 20), "and ends without a shell")
    c.ok(q.expect(PROMPT, 10), "the first shell keeps the console")

    print("== a login waits for a line that is about to be free ==")
    say(q, "syscall_testing --tty-waiting-login\r")
    if not c.ok(q.expect(b"Password:", 20), "login asks while another holds"):
        return
    say(q, "RTMux\r")
    if not c.ok(q.expect(b"tty-waiting-login: the line is free", 20),
                "it is still there when the line is let go"):
        return
    time.sleep(2.0)
    say(q, "echo took-$((6*7))\r")
    c.ok(q.expect(b"took-42", 20), "its shell reads the console")
    say(q, "exit\r")
    c.ok(q.expect(b"tty-waiting-login: status 0", 20), "and ends as it was told")
    if not c.ok(q.expect(b"login: ", 30), "the first login ends with its line"):
        return
    log_in(q, c, b"root", b"RTMux", PROMPT)


def fallback_shell(q, c):
    print("== init's fallback shell takes the console again ==")
    out = run(q, "ps")
    getty = None
    for line in out.splitlines():
        fields = line.split()
        if len(fields) >= 8 and fields[-1].endswith(b"getty"):
            getty = fields[0].decode()
    if not c.ok(getty is not None, "ps shows getty"):
        return
    # getty dies under a login that still holds the console, and that left it
    # without signal keys.
    mine = re.search(rb"shell-(\d+)", run(q, "echo shell-$$"))
    run(q, "stty -isig")
    say(q, "kill -9 %s\r" % getty)
    if not c.ok(q.expect(b"Use 'shutdown' to power off.", 30),
                "init falls back to a shell"):
        return
    # The login's shell may answer until init has taken the console from it.
    theirs = None
    end = time.time() + 60
    while mine and time.time() < end:
        time.sleep(3.0)
        theirs = re.search(rb"alive-42-(\d+)",
                           run(q, "echo alive-$((6*7))-$$"))
        if theirs and theirs.group(1) != mine.group(1):
            break
    c.ok(theirs is not None, "a shell reads the console")
    c.ok(bool(mine and theirs and mine.group(1) != theirs.group(1)),
         "it is not the login's shell")
    say(q, "sleep 100\r")
    time.sleep(1.0)
    say(q, b"\x03")
    ok, dt = timed_prompt(q, 10)
    c.ok(ok, "and has it as its terminal: ^C ends its foreground job")


def main():
    q = vi.Qemu()
    c = vi.Checks()
    try:
        if not vi.login(q, c):
            return 1

        print("== ^C ends a foreground job ==")
        say(q, "sleep 100\r")
        time.sleep(1.0)
        say(q, b"\x03")
        ok, dt = timed_prompt(q, 10)
        c.ok(ok and dt < 2.5, "^C returns to the prompt promptly (%.1fs)" % dt)

        print("== ^Z stops, jobs lists, fg resumes ==")
        say(q, "sleep 100\r")
        time.sleep(1.0)
        say(q, b"\x1a")
        c.ok(q.expect("Stopped", 10), "^Z reports the job Stopped")
        c.ok(q.expect(PROMPT, 10), "prompt after ^Z")
        say(q, "jobs\r")
        c.ok(q.expect("Stopped", 10), "jobs lists the stopped job")
        c.ok(q.expect(PROMPT, 10), "prompt after jobs")
        say(q, "fg\r")
        time.sleep(1.0)
        say(q, b"\x03")
        ok, dt = timed_prompt(q, 10)
        c.ok(ok, "fg resumed the job and ^C ended it")

        print("== the shell survives the terminal's signal keys ==")
        say(q, b"\x03\x1c\x1a")
        time.sleep(0.5)
        say(q, "echo alive-$((1+1))\r")
        c.ok(q.expect("alive-", 10), "shell still answers after ^C ^\\ ^Z")
        q.expect(PROMPT, 10)

        print("== TOSTOP: a background writer stops with SIGTTOU ==")
        say(q, "stty tostop\r")
        q.expect(PROMPT, 10)
        say(q, "cat /etc/passwd &\r")
        q.expect(PROMPT, 10)
        time.sleep(1.5)
        say(q, "jobs\r")
        c.ok(q.expect("Stopped", 10), "background cat is Stopped under tostop")
        q.expect(PROMPT, 10)
        say(q, "stty -tostop\r")
        q.expect(PROMPT, 10)

        q.prompt = PROMPT
        login_sessions(q, c)
        fallback_shell(q, c)
    finally:
        if os.environ.get("TTY_DEBUG"):
            print(q.slice(0).decode(errors="replace")[-200000:])
        q.close()
    print("passed %d, failed %d" % (c.passed, c.failed))
    return 1 if c.failed else 0


if __name__ == "__main__":
    sys.exit(main())
