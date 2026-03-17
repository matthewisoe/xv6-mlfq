#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

static void busy(int loops) {
  volatile int i = 0;
  while (i < loops) i++;
}

/**
 * CPU-bound worker:
 * burns CPU continuously, no blocking.
 */
void cpu_worker(char *name, int loops) {
  int pid = getpid();
  printf("[%s] start pid=%d\n", name, pid);
  busy(loops);
  printf("[%s] end   pid=%d\n", name, pid);
  exit(0);
}

/**
 * IO-bound worker:
 * repeatedly pauses (your custom syscall), should stay in higher queues.
 */
void io_worker(char *name, int rounds, int slp) {
  int pid = getpid();
  printf("[%s] start pid=%d\n", name, pid);
  for (int i = 0; i < rounds; i++) {
    printf("[%s] pid=%d before pause %d\n", name, pid, i);
    pause(slp);  // <-- replaced sleep(slp)
    printf("[%s] pid=%d after  pause %d\n", name, pid, i);
  }
  printf("[%s] end   pid=%d\n", name, pid);
  exit(0);
}

/**
 * Mixed worker:
 * short CPU burst + pause (blocks).
 */
void mixed_worker(char *name, int cycles, int cpu_loops, int slp) {
  int pid = getpid();
  printf("[%s] start pid=%d\n", name, pid);
  for (int i = 0; i < cycles; i++) {
    busy(cpu_loops);
    pause(slp);  // <-- replaced sleep(slp)
  }
  printf("[%s] end   pid=%d\n", name, pid);
  exit(0);
}

int main(int argc, char *argv[]) {
  printf("=== MLFQ Mixed Load Test ===\n");

  if (fork() == 0) cpu_worker("CPU-1", 40 * 1000000);      // heavy
  if (fork() == 0) cpu_worker("CPU-2", 20 * 1000000);      // medium
  if (fork() == 0) io_worker("IO-1", 8, 15);               // frequent blocking
  if (fork() == 0) mixed_worker("MIX-1", 8, 5 * 100000, 10);

  int status, pid, cnt = 0;
  while ((pid = wait(&status)) > 0) {
    printf("[PARENT] child %d exited status=%d\n", pid, status);
    cnt++;
  }

  printf("=== Mixed Load Test Complete: %d children ===\n", cnt);
  exit(0);
}
