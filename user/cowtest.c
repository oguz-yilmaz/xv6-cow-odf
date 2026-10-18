#include "kernel/types.h"
#include "kernel/riscv.h"
#include "kernel/memlayout.h"
#include "kernel/forkmode.h"
#include "user/user.h"

#define PTSPAN (512 * PGSIZE)

static char *
nexttable(char *p)
{
  return (char *)(((uint64)p + PTSPAN - 1) & ~(PTSPAN - 1L));
}

static void
check(int ok, char *what)
{
  if (!ok) {
    printf("cowtest: FAILED (%s)\n", what);
    exit(1);
  }
}

static char *
alloc(int bytes)
{
  char *p = sbrk(bytes);
  check(p != SBRK_ERROR, "sbrk");
  return p;
}

static void
waitok(int pid)
{
  int status;
  check(wait(&status) == pid && status == 0, "child exit");
}

static void
isolation(void)
{
  int gate[2];
  char token;
  int bytes = 2 * PTSPAN;
  char *p = nexttable(alloc(bytes));
  memset(p, 'A', 4 * PGSIZE);
  check(pipe(gate) == 0, "pipe");

  int pid = fork();
  check(pid >= 0, "isolation fork");
  if (pid == 0) {
    close(gate[1]);
    check(read(gate[0], &token, 1) == 1, "child gate");
    close(gate[0]);
    for (int i = 0; i < 4 * PGSIZE; i += PGSIZE) {
      check(p[i] == 'A', "parent write visible to child");
      if (i < 2 * PGSIZE)
        p[i] = 'C';
    }

    int grandchild = fork();
    check(grandchild >= 0, "nested fork");
    if (grandchild == 0) {
      for (int i = 0; i < 4 * PGSIZE; i += PGSIZE) {
        check(p[i] == (i < 2 * PGSIZE ? 'C' : 'A'), "grandchild contents");
        p[i] = 'G';
      }
      exit(0);
    }
    waitok(grandchild);
    for (int i = 0; i < 4 * PGSIZE; i += PGSIZE) {
      check(p[i] == (i < 2 * PGSIZE ? 'C' : 'A'),
            "grandchild write visible to child");
      p[i] = 'C';
    }
    exit(0);
  }

  close(gate[0]);
  p[0] = p[PGSIZE] = 'P';
  check(write(gate[1], "x", 1) == 1, "parent gate");
  close(gate[1]);
  waitok(pid);
  for (int i = 0; i < 4 * PGSIZE; i += PGSIZE)
    check(p[i] == (i < 2 * PGSIZE ? 'P' : 'A'),
          "child write visible to parent");
  check(sbrk(-bytes) != SBRK_ERROR, "isolation shrink");
  printf("isolation and nested forks: OK\n");
}

static void
copyouttest(void)
{
  int fd[2];
  int bytes = 3 * PTSPAN;
  char *p = nexttable(alloc(bytes)) + PTSPAN - PGSIZE;
  memset(p, 'A', 2 * PGSIZE);
  check(pipe(fd) == 0, "copyout pipe");
  check(write(fd[1], "cow!", 4) == 4, "copyout write");

  int pid = fork();
  check(pid >= 0, "copyout fork");
  if (pid == 0) {
    close(fd[1]);
    check(read(fd[0], p + PGSIZE - 2, 4) == 4, "cross-page read");
    check(memcmp(p + PGSIZE - 2, "cow!", 4) == 0, "copyout contents");
    close(fd[0]);
    exit(0);
  }
  close(fd[0]);
  close(fd[1]);
  waitok(pid);
  for (int i = 0; i < 2 * PGSIZE; i++)
    check(p[i] == 'A', "copyout changed parent");
  check(sbrk(-bytes) != SBRK_ERROR, "copyout shrink");
  printf("copyout across shared pages: OK\n");
}

static void
lazytest(void)
{
  int bytes = 2 * PTSPAN;
  char *base = sbrklazy(bytes);
  check(base != SBRK_ERROR, "lazy allocation");
  char *p = nexttable(base);
  p[0] = 'A';
  int pid = fork();
  check(pid >= 0, "lazy fork");
  if (pid == 0) {
    check(p[0] == 'A' && p[PGSIZE] == 0, "lazy child contents");
    p[0] = p[PGSIZE] = 'C';
    exit(0);
  }
  waitok(pid);
  check(p[0] == 'A' && p[PGSIZE] == 0, "lazy parent contents");
  p[2 * PGSIZE] = 'P';
  check(sbrk(-bytes) != SBRK_ERROR, "lazy shrink");
  printf("lazy allocation with fork: OK\n");
}

static void
readonlytest(void)
{
  int fd[2], status;
  check(pipe(fd) == 0, "read-only pipe");
  check(write(fd[1], "x", 1) == 1, "read-only write");
  int pid = fork();
  check(pid >= 0, "read-only fork");
  if (pid == 0) {
    volatile char *text = (volatile char *)readonlytest;
    close(fd[1]);
    check(read(fd[0], (void *)text, 1) == -1, "copyout to read-only text");
    close(fd[0]);
    *text = *text;
    exit(1);
  }
  close(fd[0]);
  close(fd[1]);
  check(wait(&status) == pid && status == -1, "text write was not killed");
  printf("read-only protection: OK\n");
}

static void
oomtest(void)
{
  int bytes = 2 * PTSPAN;
  char *p = nexttable(alloc(bytes));
  p[0] = 'A';
  int pid = fork();
  check(pid >= 0, "out-of-memory fork");
  if (pid == 0) {
    while (sbrk(PGSIZE) != SBRK_ERROR)
      ;
    p[0] = 'C';
    exit(0);
  }
  int status;
  check(wait(&status) == pid, "out-of-memory wait");
  check(status == (FORK_MODE != FORK_EAGER ? -1 : 0), "out-of-memory write");
  check(p[0] == 'A', "out-of-memory isolation");

  int pages = 0;
  while (sbrk(PGSIZE) != SBRK_ERROR)
    pages++;
  p[0] = 'P';
  check(p[0] == 'P', "sole-owner write");
  check(sbrk(-pages * PGSIZE) != SBRK_ERROR, "out-of-memory shrink");
  check(sbrk(-bytes) != SBRK_ERROR, "sole-owner shrink");
  printf("out-of-memory handling and sole-owner reuse: OK\n");
}

static void
pressure(void)
{
  int mib = RAM_MIB * 5 / 8;
  int bytes = mib * 1024 * 1024;

  for (int round = 0; round < 3; round++) {
    char *p = alloc(bytes);
    for (int i = 0; i < bytes; i += PGSIZE)
      p[i] = 'A';
    int pid = fork();
    if (pid == 0) {
      for (int i = 0; i < bytes; i += PGSIZE)
        check(p[i] == 'A', "pressure child contents");
      p[0] = p[bytes - PGSIZE] = 'C';
      exit(0);
    }
    if (pid > 0)
      waitok(pid);
    check(FORK_MODE != FORK_EAGER ? pid > 0 : pid < 0,
          "unexpected pressure fork result");
    for (int i = 0; i < bytes; i += PGSIZE)
      check(p[i] == 'A', "pressure parent contents");
    check(sbrk(-bytes) != SBRK_ERROR, "pressure shrink");
  }
  printf("pressure: %d MiB, fork %s as expected (3 rounds)\n", mib,
         FORK_MODE != FORK_EAGER ? "succeeded" : "failed");
}

static void
shrinktest(void)
{
  int bytes = 3 * PTSPAN;
  char *p = alloc(bytes);
  memset(p, 'A', bytes);
  int pid = fork();
  check(pid >= 0, "shrink fork");
  if (pid == 0) {
    check(sbrk(-PGSIZE) != SBRK_ERROR, "partial table shrink");
    check(sbrk(PGSIZE) != SBRK_ERROR, "partial table regrow");
    for (int i = bytes - PGSIZE; i < bytes; i++)
      check(p[i] == 0, "regrown page not zero");
    check(sbrk(-2 * PTSPAN) != SBRK_ERROR, "whole table shrink");
    for (int i = 0; i < PTSPAN; i += PGSIZE)
      check(p[i] == 'A', "shrink changed retained pages");
    char *q = alloc(2 * PTSPAN);
    for (int i = 0; i < 2 * PTSPAN; i += PGSIZE)
      check(q[i] == 0, "regrown tables not zero");
    exit(0);
  }
  waitok(pid);
  for (int i = 0; i < bytes; i += PGSIZE)
    check(p[i] == 'A', "child unmap changed parent");
  check(sbrk(-bytes) != SBRK_ERROR, "parent shrink");
  printf("partial/whole table unmap and regrow: OK\n");
}

static void
siblingtest(void)
{
  int gate[2];
  int bytes = 3 * PTSPAN;
  char *base = alloc(bytes);
  char *p = nexttable(base);
  memset(p, 'A', PTSPAN);
  check(pipe(gate) == 0, "sibling pipe");
  for (int child = 0; child < 4; child++) {
    int pid = fork();
    check(pid >= 0, "sibling fork");
    if (pid == 0) {
      char token;
      close(gate[1]);
      check(read(gate[0], &token, 1) == 1, "sibling gate");
      close(gate[0]);
      for (int i = 0; i < PTSPAN; i += PGSIZE) {
        check(p[i] == 'A', "sibling original data");
        p[i] = '0' + child;
      }
      for (int i = 0; i < PTSPAN; i += PGSIZE)
        check(p[i] == '0' + child, "sibling write isolation");
      if (child & 1) {
        char *args[] = {"cowtest", "exec-child", 0};
        exec(args[0], args);
        check(0, "sibling exec");
      }
      exit(0);
    }
  }
  close(gate[0]);
  p[0] = 'P';
  check(write(gate[1], "xxxx", 4) == 4, "sibling release");
  close(gate[1]);
  for (int i = 0; i < 4; i++) {
    int status;
    check(wait(&status) > 0 && status == 0, "sibling exit");
  }
  for (int i = 0; i < PTSPAN; i += PGSIZE)
    check(p[i] == (i == 0 ? 'P' : 'A'), "sibling changed parent");
  check(sbrk(-bytes) != SBRK_ERROR, "sibling shrink");
  printf("concurrent siblings, exec, and table release: OK\n");
}

static void
shrinkoomtest(void)
{
  int ready[2], gate[2];
  char *start = sbrk(0);
  int bytes = nexttable(start + 2 * PTSPAN) - start;
  char *p = alloc(bytes - PGSIZE);
  check(sbrklazy(PGSIZE) != SBRK_ERROR, "shrink OOM lazy page");
  p[bytes - 2 * PGSIZE] = 'A';
  check(pipe(ready) == 0 && pipe(gate) == 0, "shrink OOM pipes");
  int pid = fork();
  check(pid >= 0, "shrink OOM fork");
  if (pid == 0) {
    char token;
    char *top = sbrk(0);
    close(ready[0]);
    close(gate[1]);
    check(write(ready[1], "x", 1) == 1, "shrink OOM ready");
    check(read(gate[0], &token, 1) == 1, "shrink OOM gate");
    check(sbrk(-PGSIZE) == top, "shrink unallocated page without memory");
    top -= PGSIZE;
    char *result = sbrk(-PGSIZE);
    if (FORK_MODE == FORK_ODF) {
      check(result == SBRK_ERROR && sbrk(0) == top, "shrink OOM rollback");
      check(p[bytes - 2 * PGSIZE] == 'A', "shrink OOM lost mapping");
    } else {
      check(result == top, "shrink without table copy");
    }
    exit(0);
  }
  close(ready[1]);
  close(gate[0]);
  char token;
  check(read(ready[0], &token, 1) == 1, "shrink OOM parent ready");
  int pages = 0;
  while (sbrk(PGSIZE) != SBRK_ERROR)
    pages++;
  int spare[4][2], pipes = 0;
  while (pipes < 4 && pipe(spare[pipes]) == 0)
    pipes++;
  check(pipes < 4, "shrink OOM still has free memory");
  check(write(gate[1], "x", 1) == 1, "shrink OOM release");
  waitok(pid);
  for (int i = 0; i < pipes; i++) {
    close(spare[i][0]);
    close(spare[i][1]);
  }
  close(ready[0]);
  close(gate[1]);
  check(sbrk(-pages * PGSIZE) != SBRK_ERROR, "shrink OOM cleanup");
  check(p[bytes - 2 * PGSIZE] == 'A', "shrink OOM changed parent");
  check(sbrk(-bytes) != SBRK_ERROR, "shrink OOM heap cleanup");
  printf("partial unmap under memory pressure: OK\n");
}

static void
highvatest(void)
{
#if FORK_MODE == FORK_ODF
  int pid = fork();
  check(pid >= 0, "high address fork");
  if (pid == 0) {
    uint64 top = (uint64)sbrk(0);
    while (TRAPFRAME - top > (1L << 30)) {
      check(sbrklazy(1 << 30) != SBRK_ERROR, "high address lazy growth");
      top += 1L << 30;
    }
    check(sbrklazy(TRAPFRAME - top) != SBRK_ERROR, "high address last table");
    volatile char *p = (char *)(TRAPFRAME - PGSIZE);
    *p = 'A';
    int child = fork();
    check(child >= 0, "high address nested fork");
    if (child == 0) {
      check(*p == 'A', "high address child data");
      *p = 'C';
      exit(0);
    }
    waitok(child);
    check(*p == 'A', "high address isolation");
    exit(0);
  }
  waitok(pid);
  printf("sparse address space and private trapframe table: OK\n");
#endif
}

static void
benchfork(char *p, int bytes, int workload)
{
  int pid = fork();
  check(pid >= 0, "benchmark fork");
  if (pid == 0) {
    if (workload == 3) {
      char *args[] = {"cowtest", "exec-child", 0};
      exec(args[0], args);
      check(0, "benchmark exec");
    }
    if (workload == 1 || workload == 2) {
      int stride = workload == 1 ? 100 * PGSIZE : PGSIZE;
      for (int i = 0; i < bytes; i += stride)
        p[i] = 'C';
    }
    exit(0);
  }
  waitok(pid);
}

static int
bencharg(char *s, int max)
{
  int n = 0;
  check(*s != 0, "empty benchmark argument");
  for (; *s; s++) {
    check(*s >= '0' && *s <= '9', "invalid benchmark argument");
    n = n * 10 + *s - '0';
    check(n <= max, "benchmark argument too large");
  }
  check(n > 0, "benchmark arguments must be positive");
  return n;
}

static void
benchmark(int rounds, int mib)
{
  char *names[] = {"no-write", "write-1pct", "write-all", "fork-exec"};
  int bytes = mib * 1024 * 1024;
  char *p = alloc(bytes);
  memset(p, 'A', bytes);

  for (int workload = 0; workload < 4; workload++) {
    benchfork(p, bytes, workload);
    uint64 start = uptimeus();
    for (int round = 0; round < rounds; round++)
      benchfork(p, bytes, workload);
    uint64 elapsed = uptimeus() - start;
    check(elapsed > 0, "benchmark timer");
    for (int i = 0; i < bytes; i += PGSIZE)
      check(p[i] == 'A', "benchmark isolation");
    printf("BENCH mode=%s workload=%s heap_mib=%d rounds=%d elapsed_us=%lu\n",
           FORK_NAME, names[workload], mib, rounds, elapsed);
    printf("  average: %lu us per fork + child work + wait\n",
           elapsed / rounds);
  }
  check(sbrk(-bytes) != SBRK_ERROR, "benchmark shrink");
}

int
main(int argc, char *argv[])
{
  if (argc == 2 && strcmp(argv[1], "exec-child") == 0)
    exit(0);
  printf("cowtest: %s fork\n", FORK_NAME);
  if (argc >= 2 && argc <= 4 && strcmp(argv[1], "bench") == 0) {
    int rounds = argc >= 3 ? bencharg(argv[2], 1000) : 32;
    int mib = argc == 4 ? bencharg(argv[3], RAM_MIB / 2 - 16) : 16;
    benchmark(rounds, mib);
  } else if (argc == 2 && strcmp(argv[1], "pressure") == 0) {
    pressure();
  } else if (argc == 1) {
    isolation();
    copyouttest();
    lazytest();
    readonlytest();
    shrinktest();
    siblingtest();
    shrinkoomtest();
    highvatest();
    oomtest();
    pressure();
  } else {
    fprintf(2, "usage: cowtest [bench [rounds [heap-MiB]]|pressure]\n");
    exit(1);
  }
  printf("cowtest: ALL TESTS PASSED\n");
  exit(0);
}
