#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

struct spinlock tickslock;
uint ticks;

extern char trampoline[], uservec[];
extern void rq_push_tail(int q, struct proc *p); // used elsewhere
extern void promote_all_procs(void);

// in kernelvec.S, calls kerneltrap().
void kernelvec();

extern int devintr();

#ifdef DEBUG_MLFQ
// Simple print de-duper for MLFQ logs inside this file.
// kind: 1 = demote from usertrap, 2 = demote from kerneltrap, 3 = global boost
static int  mlfq_last_pid  = -1;
static uint mlfq_last_tick = (uint)-1;
static int  mlfq_last_kind = -1;

static inline int mlfq_should_print(int pid, uint t, int kind) {
  if (mlfq_last_pid == pid && mlfq_last_tick == t && mlfq_last_kind == kind)
    return 0;
  mlfq_last_pid = pid;
  mlfq_last_tick = t;
  mlfq_last_kind = kind;
  return 1;
}
#endif

void
trapinit(void)
{
  initlock(&tickslock, "time");
}

// set up to take exceptions and traps while in the kernel.
void
trapinithart(void)
{
  w_stvec((uint64)kernelvec);
}

//
// handle an interrupt, exception, or system call from user space.
// return value is user satp for trampoline.S to switch to.
//
uint64
usertrap(void)
{
  int which_dev = 0;

  if ((r_sstatus() & SSTATUS_SPP) != 0)
    panic("usertrap: not from user mode");

  // while in kernel, send traps to kernel handler
  w_stvec((uint64)kernelvec);

  struct proc *p = myproc();

  // save user pc
  p->trapframe->epc = r_sepc();

  if (r_scause() == 8) {
    // system call
    if (killed(p))
      kexit(-1);
    p->trapframe->epc += 4; // skip ecall
    intr_on();
    syscall();

  } else if ((which_dev = devintr()) != 0) {
    // device interrupt

  } else if ((r_scause() == 15 || r_scause() == 13) &&
             vmfault(p->pagetable, r_stval(), (r_scause() == 13) ? 1 : 0) != 0) {
    // handled lazy allocation

  } else {
    printf("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
    printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
    setkilled(p);
  }

  if (killed(p))
    kexit(-1);

  // MLFQ: preempt only when the quantum ends.
  if (which_dev == 2) {
    // timer tick
    if (p && p->state == RUNNING) {
      if (p->remaining_ticks > 0)
        p->remaining_ticks--;

      if (p->remaining_ticks <= 0) {
#ifdef DEBUG_MLFQ
        int prev_q = p->q_level;
#endif
        if (p->q_level < NQUEUES - 1)
          p->q_level++; // demote Q0->Q1->Q2

        p->remaining_ticks = SLICE_FOR_Q(p->q_level);

#ifdef DEBUG_MLFQ
        if (mlfq_should_print(p->pid, ticks, 1)) {
          printf("[MLFQ] t=%u PID %d slice used: Q%d -> Q%d\n",
                 ticks, p->pid, prev_q, p->q_level);
        }
#endif
        // Hand off CPU; scheduler will re-queue as RUNNABLE.
        yield();
      }
    }
  }

  prepare_return();
  return MAKE_SATP(p->pagetable);
}

//
// set up trapframe and control registers for a return to user space
//
void
prepare_return(void)
{
  struct proc *p = myproc();

  intr_off(); // don't trap to usertrap from kernel

  // send user traps to uservec in trampoline.S
  uint64 trampoline_uservec = TRAMPOLINE + (uservec - trampoline);
  w_stvec(trampoline_uservec);

  // fill trapframe for next entry
  p->trapframe->kernel_satp = r_satp();
  p->trapframe->kernel_sp = p->kstack + PGSIZE;
  p->trapframe->kernel_trap = (uint64)usertrap;
  p->trapframe->kernel_hartid = r_tp();

  // set SPP=U, enable interrupts for sret
  unsigned long x = r_sstatus();
  x &= ~SSTATUS_SPP;
  x |= SSTATUS_SPIE;
  w_sstatus(x);

  // set user pc
  w_sepc(p->trapframe->epc);
}

// interrupts and exceptions from kernel code go here via kernelvec
void
kerneltrap(void)
{
  int which_dev = 0;
  uint64 sepc = r_sepc();
  uint64 sstatus = r_sstatus();
  uint64 scause = r_scause();

  if ((sstatus & SSTATUS_SPP) == 0)
    panic("kerneltrap: not from supervisor mode");
  if (intr_get() != 0)
    panic("kerneltrap: interrupts enabled");

  if ((which_dev = devintr()) == 0) {
    printf("scause=0x%lx sepc=0x%lx stval=0x%lx\n", scause, r_sepc(), r_stval());
    panic("kerneltrap");
  }

  // Timer preemption in kernel too, same rule: only at end of slice.
  if (which_dev == 2) {
    struct proc *p = myproc();
    if (p && p->state == RUNNING) {
      if (p->remaining_ticks > 0)
        p->remaining_ticks--;

      if (p->remaining_ticks <= 0) {
#ifdef DEBUG_MLFQ
        int prev_q = p->q_level;
#endif
        if (p->q_level < NQUEUES - 1)
          p->q_level++;

        p->remaining_ticks = SLICE_FOR_Q(p->q_level);

#ifdef DEBUG_MLFQ
        if (mlfq_should_print(p->pid, ticks, 2)) {
          printf("[MLFQ] t=%u PID %d slice used (kernel): Q%d -> Q%d\n",
                 ticks, p->pid, prev_q, p->q_level);
        }
#endif
        // yield() handles locks and RUNNABLE state
        yield();
      }
    }
  }

  // restore trap regs for kernelvec.S's sret path
  w_sepc(sepc);
  w_sstatus(sstatus);
}

void
clockintr(void)
{
  if (cpuid() == 0) {
    acquire(&tickslock);
    ticks++;
    wakeup(&ticks);     // wake sleepers on ticks
    uint t = ticks;
    release(&tickslock);

    // Single periodic global priority boost.
    if (t % PROMOTE_INTERVAL == 0) {
      promote_all_procs();
#ifdef DEBUG_MLFQ
      if (mlfq_should_print(-1, t, 3)) {
        printf("[MLFQ] t=%u global boost to Q0\n", t);
      }
#else
      // If not debugging, you can keep or drop this print; keeping is useful.
      printf("[MLFQ] t=%u global boost to Q0\n", t);
#endif
    }
  }

  // schedule next timer interrupt (1 Hz here; adjust as needed)
  w_stimecmp(r_time() + 1000000);
}

// returns 2 if timer interrupt, 1 if other device, 0 if unknown
int
devintr(void)
{
  uint64 scause = r_scause();

  if (scause == 0x8000000000000009L) {
    // supervisor external interrupt via PLIC
    int irq = plic_claim();

    if (irq == UART0_IRQ) {
      uartintr();
    } else if (irq == VIRTIO0_IRQ) {
      virtio_disk_intr();
    } else if (irq) {
      printf("unexpected interrupt irq=%d\n", irq);
    }

    if (irq)
      plic_complete(irq);

    return 1;

  } else if (scause == 0x8000000000000005L) {
    // timer interrupt
    clockintr();
    return 2;

  } else {
    return 0;
  }
}
