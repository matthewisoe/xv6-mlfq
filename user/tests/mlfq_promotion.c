#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

static void busy(int loops) {
  volatile int i = 0;
  while (i < loops) i++;
}

// Long CPU job: should fall to Q2 and sit there.
void long_cpu(char *name, int loops) {
  int pid = getpid();
  printf("[%s] start pid=%d (long CPU)\n", name, pid);
  busy(loops);
  printf("[%s] end   pid=%d\n", name, pid);
  exit(0);
}

// Short CPU jobs created later; should still get CPU quickly,
// especially after periodic promotions.
void short_cpu(char *name, int loops) {
  int pid = getpid();
  printf("[%s] start pid=%d (short CPU)\n", name, pid);
  busy(loops);
  printf("[%s] end   pid=%d\n", name, pid);
  exit(0);
}

int main(int argc, char *argv[]) {
  printf("=== MLFQ Promotion Test (100-tick boost) ===\n");

  // One very long CPU-bound process.
  if (fork() == 0)
    long_cpu("LONG", 150 * 1000000);

  // Let LONG run and get pushed down.
  pause(80);   // tune to your tick rate/slices

  // Spawn a short job; promotions should pull LONG back up periodically.
  if (fork() == 0)
    short_cpu("SHORT-1", 5 * 1000000);

  pause(80);

  if (fork() == 0)
    short_cpu("SHORT-2", 5 * 1000000);

  int pid, status, cnt = 0;
  while ((pid = wait(&status)) > 0) {
    printf("[PARENT] child %d exit=%d\n", pid, status);
    cnt++;
  }

  printf("=== Promotion Test Complete: %d children ===\n", cnt);
  exit(0);
}
