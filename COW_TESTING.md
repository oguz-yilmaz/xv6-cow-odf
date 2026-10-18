# Comparing eager and copy-on-write fork

COW is the default. Fork shares physical pages and copies a writable page only
when a process writes to it. `COW=0` builds the original eager-copy fork path.

## Automatic performance comparison

Run from your host terminal:

```sh
make bench-fork
```

This builds both modes in temporary directories, runs their correctness tests,
and reports performance side by side. Each workload uses a resident 16 MiB heap,
32 forks per sample, three samples, one CPU, and 128 MiB RAM. The table shows
median microseconds per fork/child/wait cycle, COW speedup, and percentage of time
saved. Results and raw logs are saved in `cow-bench-results/`.

| Workload | What the child does | Expected COW benefit |
| --- | --- | --- |
| `no-write` | Exits without writing the heap | Avoids copying the heap |
| `write-1pct` | Writes one byte in about 1% of heap pages | Copies only those pages |
| `write-all` | Writes one byte in every heap page | May be slower due to page faults |
| `fork-exec` | Immediately execs a small program | Avoids copying a heap that exec discards |

**Speedup = eager time / COW time.** For example, `10x` means COW took one tenth
of the time; below `1x` or negative time saved means COW was slower.

Timing uses the QEMU clock in microseconds. Heap allocation, initialization,
one warm-up fork per workload, parent-heap validation, and printing are excluded. Child work
and `wait()` are included, so this measures the complete workload rather than
isolated fork latency. Results vary with host load.

For longer runs or a larger heap:

```sh
python3 compare-fork.py --samples 5 --rounds 64 --heap-mib 32
```

## Manual use

Switching modes manually rebuilds the kernel, test program, and `fs.img`
(resetting the xv6 filesystem); no `make clean` is needed.

From your host terminal:

```sh
make COW=0 CPUS=1 qemu
```

At the xv6 `$` prompt:

```text
cowtest
cowtest bench
```

Exit QEMU with **Ctrl-a**, then **x**, and repeat with:

```sh
make COW=1 CPUS=1 qemu
```

Use the same xv6 commands. Keep `CPUS=1` for comparable timing and use the
default 128 MiB RAM configuration with no other workloads running.

`cowtest` checks memory isolation, nested forks, kernel writes, lazy allocation,
read-only protection, and out-of-memory handling. Both modes should finish with
`cowtest: ALL TESTS PASSED`. The protection and out-of-memory checks deliberately
cause child faults, so `usertrap(): unexpected scause` messages are expected.

With an 80 MiB resident heap, eager fork should fail and COW fork should succeed,
repeated three times. Run `cowtest pressure` to see just this memory comparison.

`cowtest bench` runs the same four performance workloads for the current build.
Use `cowtest bench 64 32` for 64 forks per workload with a 32 MiB heap. Supported
ranges are 1–1000 forks and 1–48 MiB; the automatic runner calculates comparisons.

For broader regression coverage, run `usertests -q` and `forktest` inside xv6.
Repeat with `make COW=1 CPUS=3 qemu` to exercise multiple CPUs.
