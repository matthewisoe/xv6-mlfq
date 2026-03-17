# xv6-mlfq — Multi-Level Feedback Queue Scheduler in xv6 (RISC-V)

> **CSC3150 Operating Systems — Assignment 3**
> CUHK-Shenzhen · Fall 2025

Replaces xv6's default round-robin scheduler with a 3-level Multi-Level Feedback Queue (MLFQ) scheduler supporting priority demotion, I/O-aware queue preservation, per-queue round-robin fairness, and periodic anti-starvation promotion.

---

## Features

| Feature | Status |
|---|---|
| 3-level priority queue (Q0 → Q1 → Q2) | ✅ |
| Per-level time slices (3 / 6 / 12 ticks) | ✅ |
| CPU-bound process demotion on slice exhaustion | ✅ |
| I/O-bound process queue preservation on wakeup | ✅ |
| Round-robin within same queue level | ✅ |
| Anti-starvation global boost every 100 ticks | ✅ |
| Intrusive doubly-linked run queues per level | ✅ |
| `DEBUG_MLFQ` instrumentation with dedup logging | ✅ |

---

## Design

### Data Structures

**Per-process MLFQ fields (added to `struct proc`):**
```c
int   q_level;          // current queue level: 0 (highest) to 2 (lowest)
int   remaining_ticks;  // ticks left in current time slice
struct proc *rq_next;   // intrusive linked list: next in run queue
struct proc *rq_prev;   // intrusive linked list: prev in run queue
```

**Per-queue run queue (`kernel/proc.c`):**
```c
struct runq {
    struct spinlock lock;
    struct proc *head;
    struct proc *tail;
} mlfq[NQUEUES];   // NQUEUES = 3
```

Each queue is an intrusive doubly-linked list protected by its own spinlock, enabling O(1) enqueue/dequeue and safe concurrent access.

**Key constants (defined in `kernel/param.h` or `kernel/proc.h`):**
```c
#define NQUEUES          3
#define Q0_SLICE         3    // ticks
#define Q1_SLICE         6
#define Q2_SLICE         12
#define PROMOTE_INTERVAL 100  // ticks between global boosts
#define SLICE_FOR_Q(q)   ((q)==0 ? Q0_SLICE : (q)==1 ? Q1_SLICE : Q2_SLICE)
```

---

### Scheduler Logic (`kernel/proc.c`)

`scheduler()` scans queues in strict priority order Q0 → Q1 → Q2, picking the head of the highest non-empty queue. Within each queue, processes are served FIFO (which produces round-robin behaviour when combined with time-slice preemption and tail re-insertion).

```
for q in [0, 1, 2]:
    p = dequeue head of mlfq[q]
    if p is RUNNABLE:
        run p
        break   // restart scan from Q0 after each dispatch
```

### Demotion (`kernel/trap.c`)

On every timer interrupt (`which_dev == 2`) inside `usertrap()` and `kerneltrap()`:
1. Decrement `p->remaining_ticks`
2. If `remaining_ticks <= 0`:
   - Increment `p->q_level` (capped at `NQUEUES - 1`)
   - Reset `remaining_ticks = SLICE_FOR_Q(p->q_level)`
   - Call `yield()` — scheduler re-inserts at tail of new queue

This means a CPU-bound process naturally sinks: Q0 (3 ticks) → Q1 (6 ticks) → Q2 (12 ticks).

### I/O Queue Preservation (`kernel/proc.c` — `sleep` / `wakeup`)

When a process calls `sleep()`:
- It is removed from its current run queue via `rq_remove()`
- Its `q_level` and `remaining_ticks` are **preserved**

When `wakeup()` fires:
- The process is re-inserted at Q0 with a fresh `Q0_SLICE`
- This reflects correct MLFQ semantics: I/O-bound processes are rewarded for blocking by returning to the highest-priority queue

### Anti-Starvation Global Boost (`kernel/trap.c` — `clockintr`)

Every `PROMOTE_INTERVAL` (100) ticks, `promote_all_procs()` is called from `clockintr()` on CPU 0:
- Iterates all `proc[]` entries
- For any `RUNNABLE` or `SLEEPING` process in Q1 or Q2:
  - Calls `rq_remove()` from current queue
  - Sets `q_level = 0`, `remaining_ticks = Q0_SLICE`
  - Re-inserts at tail of Q0

This prevents indefinite starvation of long-running low-priority processes.

---

## Modified Files

| File | What changed |
|---|---|
| `kernel/proc.h` | Added `q_level`, `remaining_ticks`, `rq_next`, `rq_prev` to `struct proc`; added MLFQ constants |
| `kernel/proc.c` | Added `struct runq mlfq[NQUEUES]`; replaced `scheduler()` with MLFQ priority scan; added `rq_push_tail()`, `rq_remove()`, `promote_all_procs()`; updated `allocproc()`, `fork()`, `sleep()`, `wakeup()` |
| `kernel/trap.c` | Added per-tick `remaining_ticks` decrement + demotion logic in `usertrap()` and `kerneltrap()`; added `promote_all_procs()` call in `clockintr()` |

---

## Test Programs

Three custom test programs in `user/tests/` verify different aspects of the scheduler:

### `mlfq_rr.c` — Round-Robin Fairness Within Queue
Spawns 3 identical CPU-bound workers in Q0. Verifies all get scheduled fairly in round-robin order before any is demoted.

### `mlfq_mix.c` — Mixed CPU + I/O Workload
Spawns a heavy CPU worker, a medium CPU worker, an I/O-bound worker (repeated `pause()` calls), and a mixed worker. Verifies:
- I/O-bound process returns to Q0 on every wakeup (confirmed in output)
- Global boost fires at `t % 100 == 0` (`[MLFQ] t=1200 global boost to Q0`)

### `mlfq_promotion.c` — Anti-Starvation Promotion
Spawns a long CPU-bound process (should sink to Q2), waits for it to demote, then spawns short jobs. Verifies that the periodic global boost brings the long job back to Q0 and gives short jobs CPU access.

### `Q3_test` — Comprehensive Test
Full integration test with 5 child processes (2 CPU workers, 2 I/O workers, 1 mixed). Verifies:
- CPU-bound PIDs demote through Q0 → Q1 → Q2 as expected
- I/O-bound PIDs return to Q0 on every wakeup
- Global boost fires at 100-tick intervals and resets demoted processes

---

## Test Results

All test outputs are in `results/`:

```
results/
├── mlfq_rr_result.txt        # RR fairness verified
├── mlfq_mix_result.txt       # I/O stays Q0, boost at t=1200, t=1300
├── mlfq_promotion_result.txt # Demotion Q0→Q1 confirmed, boost at t=1600, t=1700
└── Q3_test_result.txt        # Full pass: all 5 children exit status=0
```

Key evidence from logs:
- `[MLFQ] t=2103 PID 21 slice used: Q0 -> Q1` — demotion working
- `[MLFQ] t=2109 PID 21 slice used: Q1 -> Q2` — demotion to lowest queue
- `[MLFQ] t=2200 global boost to Q0` — anti-starvation at 100-tick interval
- `[MLFQ] t=2202 PID 21 slice used: Q0 -> Q1` — process re-demotes after boost (correct)
- I/O workers consistently show `wake -> Q0 (slice=3)` — queue preservation working

---

## Running

This repo contains only the **modified kernel files** and test programs. To run:

1. Clone xv6-riscv and apply the modified files:
```bash
git clone https://github.com/mit-pdos/xv6-riscv.git
cp kernel/proc.c   xv6-riscv/kernel/proc.c
cp kernel/trap.c   xv6-riscv/kernel/trap.c
# also apply proc.h changes (q_level, remaining_ticks, rq_next/rq_prev fields)
```

2. Copy test programs to the user directory:
```bash
cp user/tests/*.c xv6-riscv/user/
# add entries to Makefile UPROGS
```

3. Build with debug logging enabled:
```bash
cd xv6-riscv
make qemu CFLAGS="-DDEBUG_MLFQ"
```

4. Inside xv6 shell:
```
$ Q3_test
$ mlfq_rr
$ mlfq_mix
$ mlfq_promotion
```

> **Requirements:** QEMU ≥ 7.2.0, RISC-V cross-compiler toolchain (`riscv64-unknown-elf-gcc`)

---

## Key Design Decisions

**Intrusive linked lists over array scan** — the original xv6 `scheduler()` does an O(N) linear scan of the `proc[]` array. Replacing this with per-queue intrusive doubly-linked lists makes enqueue/dequeue O(1) and avoids scanning UNUSED slots on every tick.

**Separate spinlock per queue** — using one lock per queue rather than a global scheduler lock reduces contention on multi-core xv6 (`-smp 3`).

**Demotion in both `usertrap` and `kerneltrap`** — a process that exhausts its slice while executing a system call (in kernel mode) must also be preempted; handling the timer in both trap handlers ensures no process can avoid demotion by staying in the kernel.

**`DEBUG_MLFQ` deduplication** — the log deduper (`mlfq_should_print`) prevents the same PID/tick/event from printing multiple times when multiple CPUs process the same timer tick simultaneously.
