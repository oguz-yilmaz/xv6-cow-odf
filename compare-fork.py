#!/usr/bin/env python3

import argparse
import csv
import os
from pathlib import Path
import re
import selectors
import shutil
import statistics
import subprocess
import sys
import tempfile
import time


ROOT = Path(__file__).resolve().parent
WORKLOADS = ("no-write", "write-1pct", "write-all", "fork-exec")
RESULT = re.compile(
    r"^BENCH mode=(eager|cow) workload=(\S+) heap_mib=(\d+) "
    r"rounds=(\d+) elapsed_us=(\d+)\r?$", re.MULTILINE
)


def bounded(low, high):
    def parse(value):
        number = int(value)
        if not low <= number <= high:
            raise argparse.ArgumentTypeError(f"expected {low}..{high}")
        return number
    return parse


def build(mode, directory, output):
    ignore = shutil.ignore_patterns(
        "*.o", "*.d", "*.asm", "*.sym", "_*", "kernel", "mkfs",
        "forkmode.h", "forkmode.h.tmp", "usys.S"
    )
    directory.mkdir()
    for name in ("Makefile", "README", "kernel", "user", "mkfs"):
        source = ROOT / name
        if source.is_dir():
            shutil.copytree(source, directory / name, ignore=ignore)
        else:
            shutil.copy2(source, directory / name)
    log_path = output / f"{mode}-build.log"
    with log_path.open("w") as log:
        result = subprocess.run(
            ["make", "-j4", f"COW={int(mode == 'cow')}", "kernel/kernel", "fs.img"],
            cwd=directory, stdout=log, stderr=subprocess.STDOUT,
        )
    if result.returncode:
        raise RuntimeError(f"{mode} build failed; see {log_path}")


def read_prompt(proc, selector, log, timeout):
    output = ""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not selector.select(min(1, max(0, deadline - time.monotonic()))):
            continue
        data = os.read(proc.stdout.fileno(), 65536)
        if not data:
            raise RuntimeError(f"QEMU exited; see {log.name}")
        chunk = data.decode("utf-8", "replace")
        log.write(chunk)
        log.flush()
        output += chunk
        if "panic:" in output or "FAILED" in output:
            raise RuntimeError(f"xv6 test failed; see {log.name}")
        if output.endswith("$ "):
            return output
    raise RuntimeError(f"QEMU timed out; see {log.name}")


def command(proc, selector, log, text, timeout):
    proc.stdin.write((text + "\n").encode())
    proc.stdin.flush()
    output = read_prompt(proc, selector, log, timeout)
    if "cowtest: ALL TESTS PASSED" not in output:
        raise RuntimeError(f"{text!r} did not pass; see {log.name}")
    return output


def measure(mode, directory, args):
    rows = []
    with (args.output / f"{mode}-qemu.log").open("w") as log:
        proc = subprocess.Popen([
            args.qemu, "-machine", "virt", "-bios", "none",
            "-kernel", "kernel/kernel", "-m", "128M", "-smp", "1",
            "-nographic", "-global", "virtio-mmio.force-legacy=false",
            "-drive", "file=fs.img,if=none,format=raw,id=x0",
            "-device", "virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0",
        ], cwd=directory, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT)
        with selectors.DefaultSelector() as selector:
            selector.register(proc.stdout, selectors.EVENT_READ)
            try:
                read_prompt(proc, selector, log, args.timeout)
                output = command(proc, selector, log, "cowtest", args.timeout)
                expected = "succeeded" if mode == "cow" else "failed"
                if f"pressure: 80 MiB, fork {expected} as expected" not in output:
                    raise RuntimeError(f"wrong pressure result; see {log.name}")
                print(f"{mode}: correctness and memory-pressure tests passed", flush=True)
                for sample in range(1, args.samples + 1):
                    output = command(
                        proc, selector, log,
                        f"cowtest bench {args.rounds} {args.heap_mib}", args.timeout,
                    )
                    matches = RESULT.findall(output)
                    if tuple(match[1] for match in matches) != WORKLOADS:
                        raise RuntimeError(f"missing benchmark results; see {log.name}")
                    for reported_mode, workload, mib, rounds, elapsed in matches:
                        if (reported_mode != mode or int(mib) != args.heap_mib
                                or int(rounds) != args.rounds or int(elapsed) <= 0):
                            raise RuntimeError(f"invalid benchmark result; see {log.name}")
                        rows.append({
                            "mode": mode, "sample": sample, "workload": workload,
                            "heap_mib": int(mib), "rounds": int(rounds),
                            "elapsed_us": int(elapsed),
                            "us_per_fork": int(elapsed) / int(rounds),
                        })
                    print(f"{mode}: sample {sample}/{args.samples} complete", flush=True)
            finally:
                if proc.poll() is None:
                    try:
                        proc.stdin.write(b"\x01x")
                        proc.stdin.flush()
                    except BrokenPipeError:
                        pass
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
                proc.stdin.close()
                proc.stdout.close()
    return rows


def report(rows, args):
    with (args.output / "samples.csv").open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)

    lines = [
        "# Eager vs COW fork performance", "",
        f"Median of {args.samples} samples, {args.rounds} forks per workload, "
        f"{args.heap_mib} MiB resident heap; 1 CPU, 128 MiB RAM.", "",
        "Times are microseconds per fork + child work + wait cycle; lower is better.", "",
        "| Workload | Eager (us/fork) | COW (us/fork) | COW speedup | Time saved |",
        "| --- | ---: | ---: | ---: | ---: |",
    ]
    for workload in WORKLOADS:
        medians = {
            mode: statistics.median(
                row["us_per_fork"] for row in rows
                if row["mode"] == mode and row["workload"] == workload
            ) for mode in ("eager", "cow")
        }
        eager, cow = medians["eager"], medians["cow"]
        lines.append(
            f"| {workload} | {eager:.1f} | {cow:.1f} | {eager / cow:.2f}x "
            f"| {(1 - cow / eager) * 100:.1f}% |"
        )
    lines += [
        "", "Speedup = eager time / COW time. Below 1x or negative time saved means COW is slower.",
        "", "80 MiB pressure test: eager fork failed; COW fork succeeded (three attempts each).",
        "Both modes passed the correctness tests.",
        "", "Heap setup, one warm-up fork per workload, parent-heap validation, and printing are outside timing.",
        "QEMU timings depend on host load; these are not hardware performance claims.",
    ]
    summary = "\n".join(lines) + "\n"
    (args.output / "summary.md").write_text(summary)
    print("\n" + summary)
    print(f"Raw samples and logs: {args.output}")


def main():
    parser = argparse.ArgumentParser(description="Build and benchmark eager and COW fork.")
    parser.add_argument("--samples", type=bounded(1, 20), default=3)
    parser.add_argument("--rounds", type=bounded(1, 1000), default=32)
    parser.add_argument("--heap-mib", type=bounded(1, 48), default=16)
    parser.add_argument("--timeout", type=bounded(1, 3600), default=300,
                        help="seconds allowed per xv6 command (default: 300)")
    parser.add_argument("--qemu", default="qemu-system-riscv64")
    parser.add_argument("--output", type=Path, default=ROOT / "cow-bench-results")
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    rows = []
    with tempfile.TemporaryDirectory(prefix="xv6-fork-bench-", dir="/tmp") as temporary:
        for mode in ("eager", "cow"):
            print(f"Building {mode} fork...", flush=True)
            directory = Path(temporary) / mode
            build(mode, directory, args.output)
            rows.extend(measure(mode, directory, args))
    report(rows, args)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError) as error:
        sys.exit(str(error))
    except KeyboardInterrupt:
        sys.exit("Benchmark interrupted.")
