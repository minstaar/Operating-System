#include "vm/frame.h"
#include <stddef.h>
#include <debug.h>
#include <stdbool.h>
#include <list.h>
#include "threads/thread.h"
#include "threads/palloc.h"
#include "threads/malloc.h"
#include "threads/synch.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "filesys/file.h"
#include "vm/swap.h"

static struct list frame_table;       /* Global frame table list. */
static struct lock frame_lock;        /* Lock for frame table operations. */
static struct list_elem *clock_hand;  /* Clock hand for the second-chance algorithm. */
extern struct lock filesys_lock;    /* Global filesystem lock. */

static struct frame *frame_init (enum palloc_flags flags);
static struct frame *select_victim (void);

/* Initializes global frame data structures. */
void
frame_table_init (void)
{
  list_init (&frame_table);
  lock_init (&frame_lock);
  clock_hand = NULL;
}

/* Allocates and initializes a new frame structure and
   underlying physical frame for the user page.
   The new frame is inserted into the FRAME_TABLE
   but not yet associated with a supplemental page or owner thread.
   Returns NULL on failure. */
static struct frame *
frame_init (enum palloc_flags flags)
{
  void *kvaddr = palloc_get_page (flags | PAL_USER);
  struct frame *fr;

  if (kvaddr == NULL)
    return NULL;

  fr = malloc (sizeof (struct frame));
  if (fr == NULL)
    {
      palloc_free_page (kvaddr);
      return NULL;
    }

  fr->kvaddr = kvaddr;
  fr->page = NULL;
  fr->owner = NULL;
  fr->pinned = false;
  list_push_back (&frame_table, &fr->elem);

  return fr;
}

/* Allocates a frame for supplemental page PG.
   If no free frame is available, evicts a victim page,
   swapping out to disk. */
void *
frame_alloc (enum palloc_flags flags, struct page *pg)
{
  struct frame *fr;

  ASSERT (pg != NULL);

  lock_acquire (&frame_lock);

  fr = frame_init (flags);
  if (fr == NULL)
    { /* No free frame in the user pool. */
      fr = select_victim ();
        
      struct page *victim_page = fr->page;
      struct thread *victim_thread = fr->owner;

      ASSERT (victim_page != NULL);
      ASSERT (victim_thread != NULL);

      if (victim_page->type == PAGE_ANON)
        {
          size_t slot = swap_out (fr->kvaddr);
          victim_page->page_data.anon.swap_slot = slot;
        }
      
      else if (victim_page->type == PAGE_FILE)
        {
          struct file_page *fp = &victim_page->page_data.file;
          bool pte_dirty = pagedir_is_dirty (victim_thread->pagedir, victim_page->vaddr);
          
          if (fp->is_mmapped)
            {
              if (pte_dirty && fp->writable)
                {
                  lock_acquire (&filesys_lock);
                  int written = file_write_at (fp->file, fr->kvaddr, fp->read_bytes, fp->offset);
                  lock_release (&filesys_lock);

                  ASSERT (written == (int) fp->read_bytes);
                  pagedir_set_dirty (victim_thread->pagedir, victim_page->vaddr, false);
                }
            }
          else
            {
              if (pte_dirty || fp->writable)
                {
                  fp->swap_slot = swap_out (fr->kvaddr);
                  pagedir_set_dirty (victim_thread->pagedir, victim_page->vaddr, false);
                }
              else
                {
                  fp->swap_slot = (size_t) -1;
                }
            }
        }
      
      else
        {
          NOT_REACHED ();
        }

      /* Remove mapping from the victim process's page table and
         detach the frame from the supplemental page. */
      pagedir_clear_page (victim_thread->pagedir, victim_page->vaddr);
      victim_page->frame = NULL;
      fr->page = NULL;
      fr->owner = NULL;
    }

  /* Attach the frame to the new page and current thread. */
  fr->page = pg;
  fr->owner = thread_current ();
  pg->frame = fr;
  fr->pinned = true;

  lock_release (&frame_lock);
  return fr->kvaddr;
}

/* Frees the frame whose kernel virtual address is kvaddr. */
void
frame_free (void *kvaddr)
{
  struct list_elem *e;
  bool found = false;

  if (kvaddr == NULL)
    return;

  ASSERT (pg_ofs (kvaddr) == 0);

  lock_acquire (&frame_lock);

  for (e = list_begin (&frame_table); e != list_end (&frame_table);
       e = list_next (e))
    {
      struct frame *fr = list_entry (e, struct frame, elem);
      if (fr->kvaddr == kvaddr)
        {
          found = true;
          if (fr->page != NULL)
            fr->page->frame = NULL;
          list_remove (&fr->elem);
          palloc_free_page (kvaddr);
          free (fr);
          break;
        }
    }

  lock_release (&frame_lock);

  ASSERT (found);
}

/* Selects a victim frame using the second-chance algorithm.
   Caller must hold frame_lock condition. */
static struct frame *
select_victim (void)
{
  ASSERT (!list_empty (&frame_table));

  if (clock_hand == NULL || clock_hand == list_end (&frame_table))
    clock_hand = list_begin (&frame_table);

  while (true)
    {
      struct frame *fr = list_entry (clock_hand, struct frame, elem);
      struct page *pg = fr->page;
      struct thread *owner = fr->owner;

      ASSERT (pg != NULL);
      ASSERT (owner != NULL);

      clock_hand = list_next (clock_hand);
      if (clock_hand == list_end (&frame_table))
        clock_hand = list_begin (&frame_table);

      if (fr->pinned)
        continue;

      bool referenced = pagedir_is_accessed (owner->pagedir, pg->vaddr);
      if (referenced)
        { /* Give this page a second chance. */
          pagedir_set_accessed (owner->pagedir, pg->vaddr, false);
          continue;
        }
      else
        { /* Found an unreferenced page: evict this frame. */
          return fr;
        }
    }
}

void frame_pin (struct frame *fr)
{
  if (fr == NULL)
    return;

  lock_acquire (&frame_lock);
  fr->pinned = true;
  lock_release (&frame_lock);
}

void frame_unpin (struct frame *fr)
{
  if (fr == NULL)
    return;

  lock_acquire (&frame_lock);
  fr->pinned = false;
  lock_release (&frame_lock);
}