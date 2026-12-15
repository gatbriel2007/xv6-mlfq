#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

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

extern uint ticks;

#define YIELD_VOLUNTARY 0
#define YIELD_QUANTUM   1
#define YIELD_PREEMPT   2
#define YIELD_BOOST     3
#define YIELD_TIMER     4

static void
trace_event(int pid, const char *event, int from_q, int to_q, int used, const char *reason)
{
#if TRACE_ENABLED
  uint t = ticks;
#ifdef SCHEDULER_MLFQ
  char fbuf[8], tbuf[8];
  if (from_q >= 0 && from_q <= 2) {
    fbuf[0] = 'Q'; fbuf[1] = '0' + from_q; fbuf[2] = 0;
  } else if (from_q == -2) {
    safestrcpy(fbuf, "SLEEP", sizeof(fbuf));
  } else {
    safestrcpy(fbuf, "NA", sizeof(fbuf));
  }
  if (to_q >= 0 && to_q <= 2) {
    tbuf[0] = 'Q'; tbuf[1] = '0' + to_q; tbuf[2] = 0;
  } else if (to_q == -2) {
    safestrcpy(tbuf, "SLEEP", sizeof(tbuf));
  } else if (to_q == -3) {
    safestrcpy(tbuf, "ZOMBIE", sizeof(tbuf));
  } else {
    safestrcpy(tbuf, "NA", sizeof(tbuf));
  }
  printk("tick=%d policy=MLFQ pid=%d event=%s from=%s to=%s used=%d reason=%s\n",
         t, pid, event, fbuf, tbuf, used, reason);
#else
  (void)from_q;
  (void)to_q;
  (void)used;
  printk("tick=%d policy=RR pid=%d event=%s from=NA to=NA used=0 reason=%s\n",
         t, pid, event, reason);
#endif
#else
  (void)pid; (void)event; (void)from_q; (void)to_q; (void)used; (void)reason;
#endif
}

#ifdef SCHEDULER_MLFQ
static const char *
yield_reason_str(int r)
{
  switch (r) {
  case YIELD_QUANTUM: return "QUANTUM";
  case YIELD_PREEMPT: return "PREEMPT";
  case YIELD_BOOST:   return "BOOST";
  case YIELD_TIMER:   return "TIMER";
  default:            return "VOLUNTARY";
  }
}

struct spinlock mlfq_lock;
static struct proc *mlfq_q[3][NPROC];
static int mlfq_head[3];
static int mlfq_tail[3];
static int mlfq_count[3];

static int
mlfq_quantum(int q)
{
  if (q == 0) return 5;
  if (q == 1) return 10;
  return 15;
}

static void
mlfq_enqueue_tail(int q, struct proc *p)
{
  if (q < 0 || q > 2 || p->in_queue)
    return;
  mlfq_q[q][mlfq_tail[q]] = p;
  mlfq_tail[q] = (mlfq_tail[q] + 1) % NPROC;
  mlfq_count[q]++;
  p->qlevel = q;
  p->in_queue = 1;
}

static void
mlfq_enqueue_head(int q, struct proc *p)
{
  if (q < 0 || q > 2 || p->in_queue)
    return;
  mlfq_head[q] = (mlfq_head[q] - 1 + NPROC) % NPROC;
  mlfq_q[q][mlfq_head[q]] = p;
  mlfq_count[q]++;
  p->qlevel = q;
  p->in_queue = 1;
}

static struct proc *
mlfq_dequeue_head(int q)
{
  if (q < 0 || q > 2 || mlfq_count[q] == 0)
    return 0;
  struct proc *p = mlfq_q[q][mlfq_head[q]];
  mlfq_head[q] = (mlfq_head[q] + 1) % NPROC;
  mlfq_count[q]--;
  p->in_queue = 0;
  return p;
}

static int
mlfq_has_higher_prio(int q)
{
  for (int i = 0; i < q; i++) {
    if (mlfq_count[i] > 0)
      return 1;
  }
  return 0;
}

void
mlfq_tick(void)
{
  struct proc *p = myproc();
  uint cur_ticks = ticks;

  if (p != 0) {
    acquire(&p->lock);
    if (p->state == RUNNING) {
      p->ticks_used++;
    } else {
      p = 0;
    }
    release(&p->lock);
  }

  // Regla 3.5: Priority boost cada 100 ticks del sistema
  if (cur_ticks > 0 && (cur_ticks % 100) == 0) {
    struct proc *old_q[3][NPROC];
    int old_cnt[3];

    acquire(&mlfq_lock);
    for (int q = 0; q < 3; q++) {
      old_cnt[q] = mlfq_count[q];
      for (int i = 0; i < old_cnt[q]; i++) {
        int idx = (mlfq_head[q] + i) % NPROC;
        old_q[q][i] = mlfq_q[q][idx];
      }
      mlfq_head[q] = 0;
      mlfq_tail[q] = 0;
      mlfq_count[q] = 0;
    }

    // Reconstruir Q0: antiguos listos de Q0, luego Q1, luego Q2
    for (int q = 0; q < 3; q++) {
      for (int i = 0; i < old_cnt[q]; i++) {
        struct proc *rp = old_q[q][i];
        rp->in_queue = 0;
        if (rp->state == RUNNABLE) {
          int prev_q = rp->qlevel;
          int prev_used = rp->ticks_used;
          rp->qlevel = 0;
          rp->ticks_used = 0;
          mlfq_enqueue_tail(0, rp);
          trace_event(rp->pid, "BOOST", prev_q, 0, prev_used, "BOOST_100");
        }
      }
    }
    release(&mlfq_lock);

    // Proceso en ejecucion pasa a Q0 y al final de Q0 al ceder CPU (sin descenso adicional)
    if (p != 0) {
      acquire(&p->lock);
      if (p->state == RUNNING) {
        int prev_q = p->qlevel;
        int prev_used = p->ticks_used;
        p->qlevel = 0;
        p->ticks_used = 0;
        p->need_resched = 1;
        p->yield_reason = YIELD_BOOST;
        trace_event(p->pid, "BOOST", prev_q, 0, prev_used, "BOOST_100");
      }
      release(&p->lock);
    }
    return;
  }

  // Verificar vencimiento de quantum o desalojo por mayor prioridad
  if (p != 0) {
    acquire(&p->lock);
    if (p->state == RUNNING) {
      int qmax = mlfq_quantum(p->qlevel);
      if (p->ticks_used >= qmax) {
        int old_q = p->qlevel;
        int new_q = (old_q < 2) ? (old_q + 1) : 2;
        int used_before = p->ticks_used;
        p->qlevel = new_q;
        p->ticks_used = 0;
        p->need_resched = 1;
        p->yield_reason = YIELD_QUANTUM;
        trace_event(p->pid, "DEMOTE", old_q, new_q, used_before, "QUANTUM");
      } else {
        acquire(&mlfq_lock);
        int preempt = mlfq_has_higher_prio(p->qlevel);
        release(&mlfq_lock);
        if (preempt) {
          p->need_resched = 1;
          p->yield_reason = YIELD_PREEMPT;
        }
      }
    }
    release(&p->lock);
  }
}
#endif


// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
#ifdef SCHEDULER_MLFQ
  initlock(&mlfq_lock, "mlfq_lock");
#endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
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

int
allocpid()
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
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  p->qlevel = 0;
  p->ticks_used = 0;
  p->in_queue = 0;
  p->need_resched = 0;
  p->yield_reason = YIELD_VOLUNTARY;
  p->t_creacion = 0;
  p->t_terminacion = 0;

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
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->qlevel = 0;
  p->ticks_used = 0;
  p->in_queue = 0;
  p->need_resched = 0;
  p->yield_reason = YIELD_VOLUNTARY;
  p->t_creacion = 0;
  p->t_terminacion = 0;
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
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  p->t_creacion = ticks;
  p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
  acquire(&mlfq_lock);
  mlfq_enqueue_tail(0, p);
  release(&mlfq_lock);
#endif
  trace_event(p->pid, "CREATE", -1, 0, 0, "INIT");

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  np->qlevel = 0;
  np->ticks_used = 0;
  np->need_resched = 0;
  np->yield_reason = YIELD_VOLUNTARY;
  np->t_creacion = ticks;
  np->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
  acquire(&mlfq_lock);
  mlfq_enqueue_tail(0, np);
  release(&mlfq_lock);
#endif
  trace_event(np->pid, "CREATE", -1, 0, 0, "FORK");
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  p->t_terminacion = ticks;
  uint tiempo_sistema = p->t_terminacion - p->t_creacion;
#ifdef SCHEDULER_MLFQ
  printk("[TIME] policy=MLFQ pid=%d name=%s t_creacion=%d t_terminacion=%d tiempo_sistema=%d\n",
         p->pid, p->name, p->t_creacion, p->t_terminacion, tiempo_sistema);
  trace_event(p->pid, "EXIT", p->qlevel, -3, p->ticks_used, "EXIT");
#else
  printk("[TIME] policy=RR pid=%d name=%s t_creacion=%d t_terminacion=%d tiempo_sistema=%d\n",
         p->pid, p->name, p->t_creacion, p->t_terminacion, tiempo_sistema);
  trace_event(p->pid, "EXIT", -1, -3, 0, "EXIT");
#endif

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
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
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

    int found = 0;
#ifdef SCHEDULER_MLFQ
    p = 0;
    acquire(&mlfq_lock);
    for (int q = 0; q < 3; q++) {
      if (mlfq_count[q] > 0) {
        p = mlfq_dequeue_head(q);
        break;
      }
    }
    release(&mlfq_lock);

    if (p != 0) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        p->state = RUNNING;
        p->need_resched = 0;
        p->yield_reason = YIELD_VOLUNTARY;
        c->proc = p;
        trace_event(p->pid, "DISPATCH", p->qlevel, p->qlevel, p->ticks_used, "SCHEDULE");
        swtch(&c->context, &p->context);
        mycpu()->intena = 0;
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
#else
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        p->state = RUNNING;
        c->proc = p;
        trace_event(p->pid, "DISPATCH", -1, -1, 0, "SCHEDULE");
        swtch(&c->context, &p->context);
        mycpu()->intena = 0;
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
#endif
    if (found == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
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
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
  int r = p->yield_reason;
  p->need_resched = 0;
  p->yield_reason = YIELD_VOLUNTARY;
  trace_event(p->pid, "YIELD", p->qlevel, p->qlevel, p->ticks_used, yield_reason_str(r));
  acquire(&mlfq_lock);
  if (r == YIELD_PREEMPT) {
    mlfq_enqueue_head(p->qlevel, p);
  } else {
    mlfq_enqueue_tail(p->qlevel, p);
  }
  release(&mlfq_lock);
#else
  trace_event(p->pid, "YIELD", -1, -1, 0, "TIMER");
#endif
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    p->state = SLEEPING;
#ifdef SCHEDULER_MLFQ
    trace_event(p->pid, "SLEEP", p->qlevel, -2, p->ticks_used, "BLOCK");
#else
    trace_event(p->pid, "SLEEP", -1, -2, 0, "BLOCK");
#endif
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNING.
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
        acquire(&mlfq_lock);
        mlfq_enqueue_tail(p->qlevel, p);
        release(&mlfq_lock);
        trace_event(p->pid, "WAKEUP", -2, p->qlevel, p->ticks_used, "WAKEUP");
#else
        trace_event(p->pid, "WAKEUP", -2, -1, 0, "WAKEUP");
#endif
      }
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
        acquire(&mlfq_lock);
        mlfq_enqueue_tail(p->qlevel, p);
        release(&mlfq_lock);
        trace_event(p->pid, "WAKEUP", -2, p->qlevel, p->ticks_used, "KILL");
#else
        trace_event(p->pid, "WAKEUP", -2, -1, 0, "KILL");
#endif
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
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
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printk("%d %s %s", p->pid, state, p->name);
    printk("\n");
  }
}
