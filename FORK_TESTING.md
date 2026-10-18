# Testing eager, COW, and RISC-V ODF fork

| Build mode | Data pages at fork | Bottom-level page tables at fork |
| --- | --- | --- |
| `FORK=eager` | Copied | Copied |
| `FORK=cow` (default) | Shared, writable mappings become COW | Copied |
| `FORK=odf` | Shared, writable mappings become COW | Shared |

ODF follows the page-table sharing idea in the
[On-demand-fork paper](https://dl.acm.org/doi/pdf/10.1145/3447786.3456258).
This RISC-V version clears **individual leaf write bits** before sharing tables;
[Sv39](https://docs.riscv.org/reference/isa/priv/supervisor.html) does not provide
the paper's x86 hierarchical write protection. Preparing a private table still
requires visiting its entries, so this is not the paper's constant-cost protection
step. It avoids allocating/copying bottom-level tables and incrementing every
data-page reference at fork time.

Each shared table covers 2 MiB. Before a write fault or another mapping change,
the kernel makes that table private; a write then copies only the affected data
page if it is still shared. Data references count entries in distinct tables,
while table references count processes. Upper-level tables and the table
containing each process's trapframe stay private. Reads need no software checks.

## Automatic performance comparison

From the host terminal:

```sh
make bench-fork
```

This builds all three modes in temporary directories and runs their correctness
tests. Your working build and `fs.img` are preserved. Defaults are **1, 16, 64,
128, and 256 MiB resident heaps**, 1 GiB RAM, one CPU, three samples, and eight
forks per sample. Allow a few minutes, particularly for eager copying.

The report shows median **fork return latency in microseconds**, with speedups
for COW vs eager, ODF vs eager, and ODF vs COW. It times from immediately before
`fork()` until the parent returns, stopping before `wait()` and child teardown.
It includes syscall/timer overhead and any scheduling delay.

- **fresh:** the parent writes every heap page before each timed fork, resetting
  write permissions. This represents a parent that modifies its working set.
- **repeated:** the parent does not write the heap between forks; existing COW
  protections can remain. Both cases start with fully allocated, touched pages.

Allocation, initialization, parent writes, warm-up forks, validation, and printing
are outside timing. Raw individual latencies are in `fork-bench-results/samples.csv`;
the comparison is in `fork-bench-results/summary.md`, alongside build/QEMU logs.
Speedup is baseline time divided by the compared time: **above 1x is faster**.
These QEMU measurements vary with host load and are not native hardware results.

For a smaller run, also measuring complete workloads:

```sh
python3 compare-fork.py --ram-mib 128 --heap-mib 1 16 32 48 --rounds 8 --samples 3 --cycles
```

`--cycles` additionally times fork + child work + wait for `no-write`,
`write-1pct`, `write-all`, and `fork-exec`. These appear in separate tables:
they measure overall cost, not fork latency. COW/ODF should help most when few
pages are written; writing every page can be slower because copying is deferred
and faults add overhead. ODF's table copying also adds work to the first write
in a shared 2 MiB region. The report shows slowdowns as well as improvements.

## Manual testing

Boot each mode in turn; exit QEMU with **Ctrl-a**, then **x**:

```sh
make FORK=eager RAM=1024 CPUS=1 qemu
make FORK=cow RAM=1024 CPUS=1 qemu
make FORK=odf RAM=1024 CPUS=1 qemu
```

At each xv6 `$` prompt:

```text
cowtest
forkbench 16 256
cowtest bench 8 64
```

`forkbench [rounds [heap-MiB]]` measures latency (defaults: 8, 16).
`cowtest bench [rounds [heap-MiB]]` measures the four complete workloads
(defaults: 32, 16). Both accept 1–1000 rounds and heaps up to `RAM / 2 - 16`
MiB, leaving room for eager fork. Use identical RAM/CPU settings across modes.
`RAM` defaults to 128 MiB; at that setting use heaps up to 48 MiB.

`cowtest` checks isolation, nested/concurrent forks, kernel writes across table
boundaries, lazy pages, text protection, shrinking/regrowing, exec/exit cleanup,
and memory exhaustion. Expect `cowtest: ALL TESTS PASSED`; deliberate illegal
writes print `usertrap()` messages. ODF also tests a sparse address space next
to the trapframe and failed partial unmaps without losing mappings.

`cowtest pressure` allocates 5/8 of RAM (80 MiB with the default RAM). Eager fork
should fail; COW and ODF should succeed, three times. For regression coverage,
run `usertests` and `forktest` with `RAM=128`, then repeat with `CPUS=3`.

Switching `FORK` or `RAM` rebuilds the kernel and `fs.img`, resetting the xv6
filesystem; `make clean` is unnecessary. The old `COW=0`/`COW=1` switches still
select eager/COW when `FORK` is not specified.
