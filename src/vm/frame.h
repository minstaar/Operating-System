#ifndef VM_FRAME_H
#define VM_FRAME_H

#include "threads/thread.h"
#include "threads/palloc.h"
#include "lib/kernel/list.h"
#include "vm/page.h"

/* A frame represents a single user physical frame. 
   Each frame is tracked in the global frame table list
   so that we can run a swapping algorithm. */
struct frame
  {
    void *kvaddr;             /* Kernel virtual address. */
    struct page *page;        /* Supplemental page mapped to this frame. */
    struct thread *owner;     /* Thread owning this frame. */
    struct list_elem elem;    /* List element for frame table list. */
    bool pinned;              /* If true, evict prohibited. */
  };

void frame_table_init (void);
void *frame_alloc (enum palloc_flags flags, struct page *pg);
void frame_free (void *kvaddr);
void frame_pin (struct frame *fr);
void frame_unpin (struct frame *fr);

#endif /* VM_FRAME_H */