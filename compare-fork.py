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
MODES = ("eager", "cow", "odf")
LATENCY_WORKLOADS = ("fresh", "repeated")
WORKLOADS = ("no-write", "write-1pct", "write-all", "fork-exec")
RESULT = re.compile(
    r"^BENCH mode=(eager|cow|odf) workload=(\S+) heap_mib=(\d+) "
    r"rounds=(\d+) elapsed_us=(\d+)\r?$", re.MULTILINE
)
LATENCY_RESULT = re.compile(
    r"^LATENCY mode=(eager|cow|odf) workload=(fresh|repeated) heap_mib=(\d+) "
    r"round=(\d+) elapsed_us=(\d+)\r?$", re.MULTILINE
)


def bounded(low, high):
    def parse(value):
        number = int(value)
        if not low <= number <= high:
            raise argparse.ArgumentTypeError(f"expected {low}..{high}")
        return number
    return parse


def build(mode, directory, args):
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
    log_path = args.output / f"{mode}-build.log"
    with log_path.open("w") as log:
        result = subprocess.run(
            ["make", "-j4", f"FORK={mode}", f"RAM={args.ram_mib}",
             "kernel/kernel", "fs.img"],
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
    if f"{text.split()[0]}: ALL TESTS PASSED" not in output:
        raise RuntimeError(f"{text!r} did not pass; see {log.name}")
    return output


def measure(mode, directory, args):
    rows = []
    with (args.output / f"{mode}-qemu.log").open("w") as log:
        proc = subprocess.Popen([
            args.qemu, "-machine", "virt", "-bios", "none",
            "-kernel", "kernel/kernel", "-m", f"{args.ram_mib}M", "-smp", "1",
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
                expected = "failed" if mode == "eager" else "succeeded"
                pressure_mib = args.ram_mib * 5 // 8
                if f"pressure: {pressure_mib} MiB, fork {expected} as expected" not in output:
                    raise RuntimeError(f"wrong pressure result; see {log.name}")
                print(f"{mode}: correctness and memory-pressure tests passed", flush=True)
                for mib in args.heap_mib:
                    for sample in range(1, args.samples + 1):
                        output = command(
                            proc, selector, log, f"forkbench {args.rounds} {mib}",
                            args.timeout,
                        )
                        matches = LATENCY_RESULT.findall(output)
                        expected_order = [
                            (workload, str(round)) for workload in LATENCY_WORKLOADS
                            for round in range(1, args.rounds + 1)
                        ]
                        if [(m[1], m[3]) for m in matches] != expected_order:
                            raise RuntimeError(f"missing latency results; see {log.name}")
                        for reported_mode, workload, heap, round, elapsed in matches:
                            if reported_mode != mode or int(heap) != mib or int(elapsed) <= 0:
                                raise RuntimeError(f"invalid latency result; see {log.name}")
                            rows.append({
                                "metric": "latency", "mode": mode, "sample": sample,
                                "workload": workload, "heap_mib": mib, "round": int(round),
                                "iterations": 1, "elapsed_us": int(elapsed),
                                "us_per_fork": int(elapsed),
                            })
                        if args.cycles:
                            output = command(
                                proc, selector, log, f"cowtest bench {args.rounds} {mib}",
                                args.timeout,
                            )
                            matches = RESULT.findall(output)
                            if tuple(m[1] for m in matches) != WORKLOADS:
                                raise RuntimeError(f"missing cycle results; see {log.name}")
                            for reported_mode, workload, heap, rounds, elapsed in matches:
                                if (reported_mode != mode or int(heap) != mib
                                        or int(rounds) != args.rounds or int(elapsed) <= 0):
                                    raise RuntimeError(f"invalid cycle result; see {log.name}")
                                rows.append({
                                    "metric": "cycle", "mode": mode, "sample": sample,
                                    "workload": workload, "heap_mib": mib, "round": 0,
                                    "iterations": int(rounds), "elapsed_us": int(elapsed),
                                    "us_per_fork": int(elapsed) / int(rounds),
                                })
                        print(f"{mode}: {mib} MiB, sample {sample}/{args.samples} complete",
                              flush=True)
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
                try:
                    proc.stdin.close()
                except BrokenPipeError:
                    pass
                proc.stdout.close()
    return rows


def report(rows, args):
    with (args.output / "samples.csv").open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)

    lines = [
        "# Eager, COW, and RISC-V ODF fork performance", "",
        f"{args.samples} samples x {args.rounds} forks per workload and heap size; "
        f"1 CPU, {args.ram_mib} MiB RAM. All heap pages are resident.", "",
        "Fork latency runs from just before fork() to its return in the parent; "
        "wait() and child teardown are outside timing. Scheduling can affect this wall-clock latency.",
        "Tables show median microseconds per call across all individual measured forks.", "",
        "Fresh: the parent writes every heap page before each timed fork. "
        "Repeated: no parent heap writes between forks, so COW protections can remain in place.", "",
    ]
    sections = [("latency", workload) for workload in LATENCY_WORKLOADS]
    if args.cycles:
        lines += ["Cycle tables separately include child work and wait(), and show the "
                  "median of per-sample average times.", ""]
        sections += [("cycle", workload) for workload in WORKLOADS]
    for metric, workload in sections:
        lines += [
            f"## {metric}: {workload}", "",
            "| Heap (MiB) | Eager (us) | COW (us) | ODF (us) | COW vs eager | ODF vs eager | ODF vs COW |",
            "| ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        ]
        for mib in args.heap_mib:
            medians = {
                mode: statistics.median(
                    row["us_per_fork"] for row in rows
                    if row["mode"] == mode and row["metric"] == metric
                    and row["workload"] == workload and row["heap_mib"] == mib
                ) for mode in MODES
            }
            eager, cow, odf = (medians[mode] for mode in MODES)
            lines.append(
                f"| {mib} | {eager:.1f} | {cow:.1f} | {odf:.1f} | {eager / cow:.2f}x "
                f"| {eager / odf:.2f}x | {cow / odf:.2f}x |"
            )
        lines.append("")
    lines += [
        "Speedup = baseline time / compared mode time; below 1x means the compared mode is slower.",
        "", f"{args.ram_mib * 5 // 8} MiB pressure test: eager fork failed; COW and ODF "
        "succeeded (three attempts each). All modes passed the correctness tests.",
        "", "Heap setup, parent writes that reset protections, warm-up forks, parent-heap "
        "validation, and printing are outside timing.",
        "RISC-V ODF still visits leaf entries to protect writable mappings; it does not "
        "have the paper's x86 hierarchical write protection.",
        "QEMU timings depend on host load and do not predict native hardware performance.",
    ]
    summary = "\n".join(lines) + "\n"
    (args.output / "summary.md").write_text(summary)
    print("\n" + summary)
    print(f"Raw samples and logs: {args.output}")


def main():
    parser = argparse.ArgumentParser(description="Compare eager, COW, and RISC-V ODF fork latency.")
    parser.add_argument("--samples", type=bounded(1, 20), default=3)
    parser.add_argument("--rounds", type=bounded(1, 1000), default=8)
    parser.add_argument("--heap-mib", type=bounded(1, 1008), nargs="+",
                        default=[1, 16, 64, 128, 256], help="resident heap sizes in MiB")
    parser.add_argument("--ram-mib", type=bounded(64, 2048), default=1024)
    parser.add_argument("--cycles", action="store_true",
                        help="also compare complete fork/child/wait workloads")
    parser.add_argument("--timeout", type=bounded(1, 3600), default=300,
                        help="seconds allowed per xv6 command (default: 300)")
    parser.add_argument("--qemu", default="qemu-system-riscv64")
    parser.add_argument("--output", type=Path, default=ROOT / "fork-bench-results")
    args = parser.parse_args()
    if max(args.heap_mib) > args.ram_mib // 2 - 16:
        parser.error("each heap must be at most RAM / 2 - 16 MiB to leave room for eager fork")
    if len(set(args.heap_mib)) != len(args.heap_mib):
        parser.error("heap sizes must be distinct")
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    rows = []
    with tempfile.TemporaryDirectory(prefix="xv6-fork-bench-", dir="/tmp") as temporary:
        for mode in MODES:
            print(f"Building {mode} fork...", flush=True)
            directory = Path(temporary) / mode
            build(mode, directory, args)
            rows.extend(measure(mode, directory, args))
    report(rows, args)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError) as error:
        sys.exit(str(error))
    except KeyboardInterrupt:
        sys.exit("Benchmark interrupted.")
