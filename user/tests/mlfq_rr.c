#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

static void busy(int loops) {
  volatile int i = 0;
  while (i < loops) i++;
}

void rr_worker(char *tag, int rounds, int cpu_loops) {
  int pid = getpid();
  for (int i = 0; i < rounds; i++) {
    printf("[%s] pid=%d round=%d start\n", tag, pid, i);
    busy(cpu_loops);
    printf("[%s] pid=%d round=%d end\n", tag, pid, i);
  }
  printf("[%s] pid=%d done\n", tag, pid);
  exit(0);
}

int
main(int argc, char *argv[])
{
  printf("=== MLFQ RR Test (Same Queue Fairness) ===\n");

  // 3 identical CPU-ish workers: should be RR'd inside Q0, then Q1, etc.
  for (int i = 0; i < 3; i++) {
    int pid = fork();
    if (pid == 0) {
      char tag[8];
      tag[0] = 'W';
      tag[1] = '0' + i;
      tag[2] = 0;
      rr_worker(tag, 6, 2 * 1000000);
    }
  }

  int pid, status, cnt = 0;
  while ((pid = wait(&status)) > 0) {
    printf("[PARENT] child %d exit=%d\n", pid, status);
    cnt++;
  }

  printf("=== RR Test Complete: %d workers ===\n", cnt);
  exit(0);
}
