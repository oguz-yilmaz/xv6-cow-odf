// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
  int refs[(PHYSTOP - KERNBASE) / PGSIZE];
} kmem;

static int
pageindex(void *pa)
{
  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("pageindex");
  return ((uint64)pa - KERNBASE) / PGSIZE;
}

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  freerange(end, (void *)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE) {
    kmem.refs[pageindex(p)] = 1;
    kfree(p);
  }
}

// Release a reference, freeing the page after its last user.
void
kfree(void *pa)
{
  struct run *r;
  int index = pageindex(pa);

  acquire(&kmem.lock);
  if (kmem.refs[index] < 1)
    panic("kfree: reference");
  if (--kmem.refs[index] > 0) {
    release(&kmem.lock);
    return;
  }

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run *)pa;

  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

void
kaddref(void *pa)
{
  int index = pageindex(pa);

  acquire(&kmem.lock);
  if (kmem.refs[index] < 1)
    panic("kaddref");
  kmem.refs[index]++;
  release(&kmem.lock);
}

int
krefcnt(void *pa)
{
  int index = pageindex(pa);
  int refs;

  acquire(&kmem.lock);
  refs = kmem.refs[index];
  release(&kmem.lock);
  return refs;
}

// Drop a shared reference, or retain the last one for the caller to destroy.
int
ksharedrelease(void *pa)
{
  int index = pageindex(pa);
  int shared;

  acquire(&kmem.lock);
  if (kmem.refs[index] < 1)
    panic("ksharedrelease");
  shared = kmem.refs[index] > 1;
  if (shared)
    kmem.refs[index]--;
  release(&kmem.lock);
  return shared;
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if (r) {
    kmem.freelist = r->next;
    kmem.refs[pageindex(r)] = 1;
  }
  release(&kmem.lock);

  if (r)
    memset((char *)r, 5, PGSIZE); // fill with junk
  return (void *)r;
}
