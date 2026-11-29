"""Scripted max-RAM policy for the QNX program src/memory-AM/memory-am.cpp.

It runs on the development PC, outside the real-time path, and writes the policy file that
memory-am reads every 200 ms (/tmp/qnx-policy.conf in QNX) over SSH:

    version=1
    seq=<n>
    max_ram_mib=<MiB, or off>

memory-am then allocates min(AM wave, max_ram_mib), so every cap clips the peaks of its
100..700 MiB AM wave.

Schedule, repeated: no cap, 550 MiB, 400 MiB, 250 MiB, for 30 s each (one envelope period of
memory-am each).

Commands on stdin (press Tab in the dashboard to type them):
    cap <MiB>   set a cap now and pause the schedule
    off         remove the cap and pause the schedule
    auto        resume the schedule
    invalid     write an invalid policy: memory-am must reject it and keep the current one
    quit        remove the policy file and exit (also on Ctrl+C or when stdin is closed)

When it stops it removes the policy file, so memory-am goes back to no cap.

The dashboard passes the connection in QNX_HOST, QNX_PORT, QNX_USER, QNX_SSH_OPTIONS and
QNX_POLICY_FILE. Outside the dashboard use --host, --port, --user and --file.
"""
import argparse
import os
import queue
import re
import shlex
import subprocess
import sys
import threading
import time

STEP_SECONDS = 30
SCHEDULE = [None, 550, 400, 250]   # max_ram_mib of each step; None = no cap
MAX_CAP_MIB = 1048576              # same limit as memory-am
RETRY_SECONDS = 3


def log(message):
    print(message, flush=True)


def cap_text(cap):
    return "off" if cap is None else str(cap)


class Target:
    """The QNX side: one SSH command per policy change."""

    def __init__(self, args):
        if not re.fullmatch(r"[A-Za-z0-9.:-]+", args.host or ""):
            raise SystemExit("error: no QNX address. Set it in the dashboard (C) or pass --host.")
        if not re.fullmatch(r"[A-Za-z0-9_.-]+", args.user):
            raise SystemExit(f"error: invalid SSH user {args.user!r}")
        if not re.fullmatch(r"/[A-Za-z0-9._/-]+", args.file):
            raise SystemExit(f"error: invalid policy file path {args.file!r}")
        self.file = args.file
        self.address = f"{args.user}@{args.host}:{args.port}"
        self.ssh = ["ssh", *shlex.split(args.ssh_options), "-p", str(args.port), f"{args.user}@{args.host}"]

    def run(self, remote, data=b""):
        """Runs one shell command in QNX. Returns (ok, seconds, error text)."""
        began = time.monotonic()
        try:
            done = subprocess.run(self.ssh + [remote], input=data, capture_output=True, timeout=15)
        except (OSError, subprocess.TimeoutExpired) as error:
            return False, time.monotonic() - began, str(error)
        detail = done.stderr.decode(errors="replace").strip() or f"exit {done.returncode}"
        return done.returncode == 0, time.monotonic() - began, detail

    def write(self, text):
        # Write a temporary file and rename it, so memory-am never reads a half-written policy.
        temporary = self.file + ".tmp"
        return self.run(f"cat > {temporary} && mv -f {temporary} {self.file}", text.encode("ascii"))

    def remove(self):
        return self.run(f"rm -f {self.file}")


def read_stdin(commands):
    try:
        for line in sys.stdin:
            commands.put(line.strip())
    except (OSError, ValueError):
        pass
    commands.put("quit")   # stdin closed: the dashboard asks the policy to stop


def main():
    parser = argparse.ArgumentParser(description="Scripted max-RAM policy for memory-am (runs on the host).")
    parser.add_argument("--host", default=os.environ.get("QNX_HOST", ""))
    parser.add_argument("--port", type=int, default=int(os.environ.get("QNX_PORT") or 22))
    parser.add_argument("--user", default=os.environ.get("QNX_USER") or "qnxuser")
    parser.add_argument("--file", default=os.environ.get("QNX_POLICY_FILE") or "/tmp/qnx-policy.conf")
    parser.add_argument("--ssh-options", default=os.environ.get("QNX_SSH_OPTIONS") or "-o BatchMode=yes -o ConnectTimeout=3 -o LogLevel=ERROR")
    args = parser.parse_args()
    target = Target(args)

    commands = queue.Queue()
    threading.Thread(target=read_stdin, args=(commands,), daemon=True).start()
    log(f"policy-am: writing {target.file} on {target.address}")
    log(f"schedule: max_ram_mib {' -> '.join(cap_text(c) for c in SCHEDULE)}, {STEP_SECONDS} s each, repeated")
    log("commands: cap <MiB> | off | auto | invalid | quit")

    seq = 0
    automatic = True
    started = time.monotonic()
    step = -1
    wanted = None      # (cap, reason) not written yet
    next_try = 0.0
    try:
        while True:
            try:
                command = commands.get(timeout=0.1)
            except queue.Empty:
                command = None
            if command:
                words = command.split()
                verb = words[0].lower()
                if verb == "quit":
                    break
                if verb == "auto":
                    automatic, step = True, -1   # step -1: write the step in force now
                    log("schedule resumed")
                elif verb == "off" and len(words) == 1:
                    automatic, wanted, next_try = False, (None, "manual"), 0.0
                elif verb == "cap" and len(words) == 2 and words[1].isdigit() and int(words[1]) <= MAX_CAP_MIB:
                    automatic, wanted, next_try = False, (int(words[1]), "manual"), 0.0
                elif verb == "invalid":
                    seq += 1
                    ok, took, detail = target.write(f"version=1\nseq={seq}\nmax_ram_mib=lots\n")
                    log(f"seq {seq}: invalid policy written (max_ram_mib=lots) in {took:.2f} s; memory-am must reject it"
                        if ok else f"error: could not write the policy ({detail})")
                else:
                    log(f"unknown command {command!r}; use cap <MiB> | off | auto | invalid | quit")
            if automatic:
                elapsed = time.monotonic() - started
                current = int(elapsed // STEP_SECONDS) % len(SCHEDULE)
                if current != step:
                    step = current
                    wanted, next_try = (SCHEDULE[step], f"schedule step {step + 1}/{len(SCHEDULE)}, t={elapsed:.0f} s"), 0.0
            if wanted and time.monotonic() >= next_try:
                cap, reason = wanted
                seq += 1
                ok, took, detail = target.write(f"version=1\nseq={seq}\nmax_ram_mib={cap_text(cap)}\n")
                if ok:
                    log(f"seq {seq}: max_ram_mib={cap_text(cap)} ({reason}), written in {took:.2f} s")
                    wanted = None
                else:
                    log(f"error: could not write the policy ({detail}); retrying in {RETRY_SECONDS} s")
                    next_try = time.monotonic() + RETRY_SECONDS
    except KeyboardInterrupt:
        pass
    ok, took, detail = target.remove()
    log(f"policy file removed in {took:.2f} s: memory-am goes back to no cap"
        if ok else f"error: could not remove the policy file ({detail})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
