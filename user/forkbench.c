#include "kernel/types.h"
#include "kernel/riscv.h"
#include "kernel/forkmode.h"
#include "user/user.h"

#define MAXROUNDS 1000

static uint64 times[MAXROUNDS];

static void
check(int ok, char *what)
{
  if (!ok) {
    printf("forkbench: FAILED (%s)\n", what);
    exit(1);
  }
}

static int
number(char *s, int max)
{
  int n = 0;
  check(*s != 0, "empty argument");
  for (; *s; s++) {
    check(*s >= '0' && *s <= '9', "invalid argument");
    n = n * 10 + *s - '0';
    check(n <= max, "argument too large");
  }
  check(n > 0, "argument must be positive");
  return n;
}

static uint64
forktime(void)
{
  uint64 start = uptimeus();
  int pid = fork();
  if (pid == 0)
    exit(0);
  uint64 elapsed = uptimeus() - start;
  check(pid > 0, "fork");
  int status;
  check(wait(&status) == pid && status == 0, "wait");
  return elapsed;
}

int
main(int argc, char *argv[])
{
  if (argc > 3) {
    fprintf(2, "usage: forkbench [rounds [heap-MiB]]\n");
    exit(1);
  }
  int rounds = argc >= 2 ? number(argv[1], MAXROUNDS) : 8;
  int mib = argc == 3 ? number(argv[2], RAM_MIB / 2 - 16) : 16;
  int bytes = mib * 1024 * 1024;
  char *p = sbrk(bytes);
  check(p != SBRK_ERROR, "heap allocation");
  memset(p, 'A', bytes);

  for (int fresh = 1; fresh >= 0; fresh--) {
    forktime();
    for (int round = 0; round < rounds; round++) {
      if (fresh)
        for (int i = 0; i < bytes; i += PGSIZE)
          p[i] = 'A';
      times[round] = forktime();
    }
    for (int i = 0; i < bytes; i += PGSIZE)
      check(p[i] == 'A', "parent heap changed");
    for (int round = 0; round < rounds; round++)
      printf(
        "LATENCY mode=%s workload=%s heap_mib=%d round=%d elapsed_us=%lu\n",
        FORK_NAME, fresh ? "fresh" : "repeated", mib, round + 1, times[round]);
  }
  check(sbrk(-bytes) != SBRK_ERROR, "heap shrink");
  printf("forkbench: ALL TESTS PASSED\n");
  exit(0);
}
