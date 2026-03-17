#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

#ifdef DEBUG_MLFQ
static int  mlfq_last_pid = -1;
static uint mlfq_last_tick = (uint)-1;
static int  mlfq_last_kind = -1; // 0 = wake, 1 = demote, etc.
#endif

extern uchar initcode[];
extern int initcode_size;

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

struct runq
{
  struct spinlock lock;
  struct proc *head;
  struct proc *tail;
} mlfq[NQUEUES];

static void
runq_init(void)
{
  initlock(&mlfq[0].lock, "q0");
  initlock(&mlfq[1].lock, "q1");
  initlock(&mlfq[2].lock, "q2");
  for (int i = 0; i < NQUEUES; i++)
  {
    mlfq[i].head = mlfq[i].tail = 0;
  }
}

void rq_push_tail(int q, struct proc *p)
{
  acquire(&mlfq[q].lock);
  // If p is already linked in THIS queue, unlink first
  if (p->rq_prev || p->rq_next || mlfq[q].head == p)
  {
    // unlink from this queue
    if (p->rq_prev)
      p->rq_prev->rq_next = p->rq_next;
    else if (mlfq[q].head == p)
      mlfq[q].head = p->rq_next;
    if (p->rq_next)
      p->rq_next->rq_prev = p->rq_prev;
    else if (mlfq[q].tail == p)
      mlfq[q].tail = p->rq_prev;
    p->rq_prev = p->rq_next = 0;
  }
  // push tail
  p->rq_next = 0;
  p->rq_prev = mlfq[q].tail;
  if (mlfq[q].tail)
    mlfq[q].tail->rq_next = p;
  mlfq[q].tail = p;
  if (!mlfq[q].head)
    mlfq[q].head = p;
  release(&mlfq[q].lock);
}

struct proc *
rq_pop_head(int q)
{
  acquire(&mlfq[q].lock);
  struct proc *p = mlfq[q].head;
  if (p)
  {
    struct proc *n = p->rq_next;
    mlfq[q].head = n;
    if (n)
      n->rq_prev = 0;
    else
      mlfq[q].tail = 0;
    p->rq_next = p->rq_prev = 0;
  }
  release(&mlfq[q].lock);
  return p;
}

void rq_remove(int q, struct proc *p)
{
  acquire(&mlfq[q].lock);
  if (p->rq_prev)
    p->rq_prev->rq_next = p->rq_next;
  else if (mlfq[q].head == p)
    mlfq[q].head = p->rq_next;
  if (p->rq_next)
    p->rq_next->rq_prev = p->rq_prev;
  else if (mlfq[q].tail == p)
    mlfq[q].tail = p->rq_prev;
  p->rq_next = p->rq_prev = 0;
  release(&mlfq[q].lock);
}

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++)
  {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void procinit(void)
{
  struct proc *p;
  runq_init();

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
  for (p = proc; p < &proc[NPROC]; p++)
  {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
extern uint ticks; // at top of proc.c if you use last_promote_tick

static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++)
  {
    acquire(&p->lock);
    if (p->state == UNUSED)
    {
      goto found;
    }
    release(&p->lock);
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0)
  {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0)
  {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  // --- MLFQ init ---
  p->q_level = 0;
  p->remaining_ticks = Q0_SLICE; // or SLICE_FOR_Q(0)
  p->last_promote_tick = 0;
  p->rq_next = 0;
  p->rq_prev = 0;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->parent = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE,
               (uint64)trampoline, PTE_R | PTE_X) < 0)
  {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE,
               (uint64)(p->trapframe), PTE_R | PTE_W) < 0)
  {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

void userinit(void)
{
  struct proc *p = allocproc();
  initproc = p;

  // No uvminit(), no user blob. Start with empty address space.
  // pagetable already has trampoline + trapframe from proc_pagetable().
  p->sz = 0;

  // We don’t set epc/sp here; exec in forkret() will do it.
  safestrcpy(p->name, "init", sizeof(p->name));
  p->cwd = namei("/");

  // MLFQ placement
  p->q_level = 0;
  p->remaining_ticks = Q0_SLICE;
  p->last_promote_tick = 0;
  p->rq_next = 0;
  p->rq_prev = 0;

  p->state = RUNNABLE;
  rq_push_tail(p->q_level, p);

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0)
  {
    if (sz + n > TRAPFRAME)
    {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0)
    {
      return -1;
    }
  }
  else if (n < 0)
  {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0)
  {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0)
  {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // Copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // Increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  // np is still locked here from allocproc().
  // MLFQ fields (q_level, remaining_ticks, rq_next/prev, etc.)
  // were already initialized in allocproc(), so we DON’T redo them here.

  release(&np->lock);

  // Set parent under wait_lock.
  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  // Now make child runnable + enqueue into MLFQ.
  acquire(&np->lock);
  np->state = RUNNABLE;
  rq_push_tail(np->q_level, np); // <-- IMPORTANT: put into Q0
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++)
  {
    if (pp->parent == p)
    {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++)
  {
    if (p->ofile[fd])
    {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;)
  {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++)
    {
      if (pp->parent == p)
      {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE)
        {
          // Found one.
          pid = pp->pid;
          if (addr != 0 && copyout(p->pagetable, addr, (char *)&pp->xstate,
                                   sizeof(pp->xstate)) < 0)
          {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p))
    {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep(p, &wait_lock); // DOC: wait-sleep
  }
}

// Per-CPU process scheduler.
void scheduler(void)
{
  struct cpu *c = mycpu();
  c->proc = 0;

  for (;;)
  {
    intr_on();

    // Try queues from highest (0) to lowest (NQUEUES-1)
    for (int q = 0; q < NQUEUES; q++)
    {
      struct proc *p;

      // Pull from this queue until we either run one proc or it's empty
      while ((p = rq_pop_head(q)) != 0)
      {
        acquire(&p->lock);

        // Ignore stale / wrong-state / moved procs
        if (p->state != RUNNABLE || p->q_level != q)
        {
          release(&p->lock);
          continue;
        }

        // Run this process
        p->state = RUNNING;
        c->proc = p;

        if (p->remaining_ticks <= 0)
          p->remaining_ticks = SLICE_FOR_Q(q);

        swtch(&c->context, &p->context);
        // swtch returns here with p->lock still held

        c->proc = 0;

        // If it’s still runnable after yielding/being preempted,
        // push it back on the appropriate queue (may have changed level)
        if (p->state == RUNNABLE)
        {
          rq_push_tail(p->q_level, p);
        }

        release(&p->lock);

        // After running one process, restart from top priority queue
        goto sched_again;
      }

      // no runnable proc left in this queue, try next q
    }

    // No RUNNABLE process in any queue: just loop, CPU idles with interrupts on.

  sched_again:;
  }
}

// Switch to scheduler.  Must hold only p->lock
void sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Give up the CPU for one scheduling round.
void yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);

  if (p->state == RUNNING)
  {
    p->state = RUNNABLE;
  }

  sched();
  release(&p->lock);
}

// MLFQ global promotion
void
promote_all_procs(void)
{
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);

    // If RUNNABLE, take it out of its current queue before we change the level,
    // to avoid leaving a stale node behind.
    if (p->state == RUNNABLE) {
      rq_remove(p->q_level, p);
    }

    // Normalize everyone to Q0 and reset slice.
    p->q_level = 0;
    p->remaining_ticks = Q0_SLICE;

    if (p->state == RUNNABLE) {
      // Place RUNNABLE procs at the tail of Q0 now.
      rq_push_tail(0, p);
    }
    // RUNNING will resume and re-enqueue on yield/preemption as Q0;
    // SLEEPING will be enqueued to Q0 on wakeup().

    release(&p->lock);
  }
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  release(&p->lock);

  if (first)
  {
    fsinit(ROOTDEV);
    first = 0;
    __sync_synchronize();

    // Boot into /init once, in-process.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1)
      panic("exec");
  }

  // return to user space
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Sleep on channel chan, releasing condition lock lk.
// Re-acquires lk when awakened.
void sleep(void *chan, struct spinlock *lk)
{
  struct proc *p = myproc();

  // Acquire p->lock to change state and call sched() safely.
  acquire(&p->lock); // DOC: sleeplock1
  release(lk);

  // --- MLFQ: ensure the proc is not enqueued anywhere ---
  // rq_remove() should be idempotent: safe even if p isn't linked.
  rq_remove(p->q_level, p);

  // Go to sleep.
  p->chan = chan;
  p->state = SLEEPING;

  // Yield the CPU. Caller holds p->lock as required by sched().
  sched();

  // Waking up: clear channel; queueing happens in wakeup().
  p->chan = 0;

  // Restore original lock ordering.
  release(&p->lock);
  acquire(lk);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    if (p == myproc())
      continue;

    acquire(&p->lock);
    if (p->state == SLEEPING && p->chan == chan) {
      // real transition: SLEEPING -> RUNNABLE
      p->chan = 0;
      p->state = RUNNABLE;

      // I/O-bound policy: always return to top queue.
      p->q_level = 0;
      p->remaining_ticks = Q0_SLICE;

      // enqueue into Q0
      rq_push_tail(0, p);

#ifdef DEBUG_MLFQ
      // de-dupe: only print once per (tick, pid, kind)
      if (!(mlfq_last_pid == p->pid && mlfq_last_tick == ticks && mlfq_last_kind == 0)) {
        mlfq_last_pid = p->pid; mlfq_last_tick = ticks; mlfq_last_kind = 0;
        printf("[MLFQ] t=%u PID %d wake -> Q0 (slice=%d)\n", ticks, p->pid, p->remaining_ticks);
      }
#endif
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
int kkill(int pid)
{
  for (struct proc *p = proc; p < &proc[NPROC]; p++)
  {
    acquire(&p->lock);
    if (p->pid == pid)
    {
      p->killed = 1;
      if (p->state == SLEEPING)
      {
        p->chan = 0; // mirror wakeup() behavior
        p->state = RUNNABLE;
        p->remaining_ticks = SLICE_FOR_Q(p->q_level);
        rq_push_tail(p->q_level, p);
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst)
  {
    return copyout(p->pagetable, dst, src, len);
  }
  else
  {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src)
  {
    return copyin(p->pagetable, dst, src, len);
  }
  else
  {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
void procdump(void)
{
  static char *states[] = {
      [UNUSED] "unused",
      [USED] "used",
      [SLEEPING] "sleep ",
      [RUNNABLE] "runble",
      [RUNNING] "run   ",
      [ZOMBIE] "zombie"};
  struct proc *p;
  char *state;

  printf("\n");
  for (p = proc; p < &proc[NPROC]; p++)
  {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printf("%d %s %s", p->pid, state, p->name);
    printf("\n");
  }
}
