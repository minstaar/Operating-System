#include "vm/page.h"
#include <stddef.h>
#include <debug.h>
#include <hash.h>
#include <string.h>
#include "threads/malloc.h"
#include "threads/vaddr.h"
#include "threads/thread.h"
#include "threads/synch.h"
#include "threads/palloc.h"
#include "userprog/pagedir.h"
#include "vm/frame.h"
#include "vm/swap.h"

static unsigned page_hash_func (const struct hash_elem *e, void *aux UNUSED);
static bool page_less (const struct hash_elem *a,
                       const struct hash_elem *b,
                       void *aux UNUSED);
static void page_free (struct hash_elem *e, void *aux UNUSED);
static struct page* page_alloc (struct supplemental_page_table *spt,
                              void *vaddr, enum page_type type);

extern struct lock filesys_lock;    /* Global filesystem lock. */

/* Auxiliary data for lazy file-backed page initialization. */
struct file_lazy_load_aux
  {
    struct file *file;        /* File to load from. */
    off_t offset;             /* Offset in the file. */
    size_t read_bytes;        /* Number of bytes to read from file. */
    size_t zero_bytes;        /* Number of bytes to be zeroed. */
    bool writable;            /* Whether can write on this page. */
    bool is_mmapped;          /* Whether this page is memory-mapped. */
    size_t swap_slot;         /* Swap slot index if paged out. */
  };

/* Hash fuction for supplemental page table entries.
   Returns a hash value for the page. */
static unsigned
page_hash_func (const struct hash_elem *e, void *aux UNUSED)
{
  const struct page *pg = hash_entry (e, struct page, hash_elem);
  return hash_bytes (&pg->vaddr, sizeof (pg->vaddr));
}

/* Comparison function supplemental page table entries. */
static bool
page_less (const struct hash_elem *a,
           const struct hash_elem *b,
           void *aux UNUSED)
{
  const struct page *pa = hash_entry (a, struct page, hash_elem);
  const struct page *pb = hash_entry (b, struct page, hash_elem);
  return pa->vaddr < pb->vaddr;
}

/* Initializes a supplemental page table SPT.
   Must be called once per process. */
void
spt_init (struct supplemental_page_table *spt)
{
  ASSERT (spt != NULL);
  hash_init (&spt->page_table, page_hash_func, page_less, NULL);
}

/* Callback function used in hash_destory() to free a single page entry. */
static void
page_free (struct hash_elem *e, void *aux UNUSED)
{
  struct page *pg = hash_entry (e, struct page, hash_elem);
  
  if (pg->frame != NULL)
    {
      pagedir_clear_page (thread_current ()->pagedir, pg->vaddr);
      frame_free (pg->frame->kvaddr);
      pg->frame = NULL;
    }
  
  if (pg->type == PAGE_UNINIT)
    {
      free (pg->page_data.uninit.aux);
    }
  
  if (pg->type == PAGE_ANON)
    {
      struct anon_page *anon = &pg->page_data.anon;
      if (anon->swap_slot != (size_t) -1)
        swap_free (anon->swap_slot);
    }

  if (pg->type == PAGE_FILE)
    {
      struct file_page *fp = &pg->page_data.file;
      if (fp->swap_slot != (size_t) -1)
        swap_free (fp->swap_slot);
    }

  free (pg);
}

/* Destroys a supplemental page table and frees all page entries. */
void
spt_destroy (struct supplemental_page_table *spt)
{
  ASSERT (spt != NULL);
  hash_destroy (&spt->page_table, page_free);
}

/* Finds the page whose user virtual address is VADDR
   in supplemental page table. */
struct page *
spt_find_page (struct supplemental_page_table *spt, void *vaddr)
{
  struct page pg;
  struct hash_elem *e;

  ASSERT (spt != NULL);
  if (vaddr == NULL)
    return NULL;
  
  pg.vaddr = pg_round_down (vaddr);
  e = hash_find (&spt->page_table, &pg.hash_elem);
  if (e == NULL)
    return NULL;

  return hash_entry (e, struct page, hash_elem);
}

/* Inserts page PG into SPT. */
bool
spt_insert_page (struct supplemental_page_table *spt, struct page *pg)
{
  struct hash_elem *e;

  ASSERT (spt != NULL);
  ASSERT (pg != NULL);

  e = hash_insert (&spt->page_table, &pg->hash_elem);
  return e == NULL;
}

/* Removes page PG form SPT and frees its page struct. */
bool
spt_remove_page (struct supplemental_page_table *spt, struct page *pg)
{
  struct hash_elem *e;

  ASSERT (spt != NULL);
  ASSERT (pg != NULL);

  e = hash_delete (&spt->page_table, &pg->hash_elem);

  if (e == NULL)
    return false;

  if (pg->frame != NULL)
    {
      pagedir_clear_page (thread_current ()->pagedir, pg->vaddr);
      frame_free (pg->frame->kvaddr);
      pg->frame = NULL;
    }
  
  switch (pg->type)
    {
      case PAGE_ANON:
        {
          struct anon_page *anon = &pg->page_data.anon;
          if (anon->swap_slot != (size_t) -1)
            swap_free (anon->swap_slot);
          break;
        }
      case PAGE_FILE:
        {
          struct file_page *fp = &pg->page_data.file;
          if (fp->swap_slot != (size_t) -1)
            swap_free (fp->swap_slot);
          break;
        }
      case PAGE_UNINIT:
        {
          free (pg->page_data.uninit.aux);
          break;
        }
      default:
        {
          NOT_REACHED ();
        }
    }

  free(pg);
  return true;
}

/* Allocates a struct page for user virtual address VADDR. */
static struct page *
page_alloc (struct supplemental_page_table *spt,
            void *vaddr, enum page_type type)
{
  struct page *pg;

  ASSERT (spt != NULL);
  ASSERT (vaddr != NULL);

  pg = malloc (sizeof (struct page));
  if (pg == NULL)
    return NULL;

  pg->vaddr = pg_round_down (vaddr);
  pg->frame = NULL;
  pg->type = type;

  return pg;
}

/* Creates an uninitialized(lazy) page entry for VADDR.
   INIT, TYPE, and AUX are stored in the UNINIT page.
   When a page fault occurs, INIT(page, TYPE, AUX) called
   to convert this entry into a actual ANON or FILE page. */
struct page *
page_create_uninit (struct supplemental_page_table *spt, void *vaddr,
                    void (*init) (struct page *page,
                                  enum page_type type,
                                  void *aux),
                    void *aux, enum page_type type)
{
  struct page *pg;

  ASSERT (init != NULL);
  ASSERT (type == PAGE_ANON || type == PAGE_FILE);

  pg = page_alloc (spt, vaddr, PAGE_UNINIT);
  if (pg == NULL)
    return NULL;

  pg->page_data.uninit.init = init;
  pg->page_data.uninit.aux = aux;
  pg->page_data.uninit.type = type;

  if (!spt_insert_page (spt, pg))
    {
      free (pg);
      return NULL;
    }

  return pg;
}

/* Creates an anonymous page entry for VADDR and inserts it into SPT.
   ANON page starts without a frame.
   SWAP_SLOT is initialized to an invalid value ((size_t) - 1). */
struct page *
page_create_anon (struct supplemental_page_table *spt, void *vaddr)
{
  struct page *pg = page_alloc (spt, vaddr, PAGE_ANON);

  if (pg == NULL)
    return NULL;
  
  pg->page_data.anon.swap_slot = (size_t) -1;

  if (!spt_insert_page (spt, pg))
    {
      free (pg);
      return NULL;
    }

  return pg;
}

/* Called on first page fault.
   Convert uninit page to file page and store metadata. */
static void
file_lazy_init (struct page *pg, enum page_type type, void *aux_)
{
  ASSERT (pg != NULL);
  ASSERT (type == PAGE_FILE);
  ASSERT (aux_ != NULL);

  struct file_lazy_load_aux *aux = aux_;

  pg->type = PAGE_FILE;
  pg->page_data.file.file = aux->file;
  pg->page_data.file.offset = aux->offset;
  pg->page_data.file.read_bytes = aux->read_bytes;
  pg->page_data.file.zero_bytes = aux->zero_bytes;
  pg->page_data.file.writable = aux->writable;
  pg->page_data.file.is_mmapped = aux->is_mmapped;
  pg->page_data.file.swap_slot = (size_t) -1;

  free (aux);
}

/* Creates a file-backed page entry for VADDR and inserts it into SPT.
   FILE page starts without a frame.
   Actual I/O is deferred until a page fault occurs. */
struct page *
page_create_file (struct supplemental_page_table *spt, void *vaddr,
                  struct file *file, off_t offset,
                  size_t read_bytes, size_t zero_bytes,
                  bool writable, bool is_mmapped)
{
  ASSERT (spt != NULL);
  ASSERT (vaddr != NULL);
  ASSERT (file != NULL);
  ASSERT (pg_ofs (vaddr) == 0);
  ASSERT (read_bytes + zero_bytes == PGSIZE);

  struct file_lazy_load_aux *aux = malloc (sizeof (*aux));
  if (aux == NULL)
    return NULL;

  aux->file = file;
  aux->offset = offset;
  aux->read_bytes = read_bytes;
  aux->zero_bytes = zero_bytes;
  aux->writable = writable;
  aux->is_mmapped = is_mmapped;

  struct page *pg = page_create_uninit (spt, vaddr, file_lazy_init, aux, PAGE_FILE);
  if (pg == NULL)
    {
      free (aux);
      return NULL;
    }

  return pg;
}

/* Handles a page fault for supplemental page PG.
   Loads the page into a frame and installs the mapping
   into the current thread's page table. */
bool
handle_mm_fault (struct page *pg)
{
  ASSERT (pg != NULL);

  struct thread *cur = thread_current ();
  void *kvaddr;
  bool writable = true;

  if (pg->type == PAGE_UNINIT)
    {
      struct uninit_page *uninit = &pg->page_data.uninit;
      uninit->init (pg, uninit->type, uninit->aux);
      if (pg->type == PAGE_UNINIT)
        return false;
    }
  
  kvaddr = frame_alloc (PAL_USER, pg);
  if (kvaddr == NULL)
    return false;

  bool success = true;

  switch (pg->type)
    {
      case PAGE_ANON:
        {
          struct anon_page *anon = &pg->page_data.anon;

        if (anon->swap_slot != (size_t) - 1)
          {
            swap_in (anon->swap_slot, kvaddr);
            anon->swap_slot = (size_t) - 1;
          }
          else
          {
            memset (kvaddr, 0, PGSIZE);
          }

          writable = true;
          break;
        }
      
      case PAGE_FILE:
        {
          struct file_page *fp = &pg->page_data.file;
          
          if (!fp->is_mmapped && fp->swap_slot != (size_t) -1)
            {
              swap_in (fp->swap_slot, kvaddr);
              fp->swap_slot = (size_t) -1;
            }
          
          else
            {
              lock_acquire (&filesys_lock);
              int n = file_read_at (fp->file, kvaddr, fp->read_bytes, fp->offset);
              lock_release (&filesys_lock);

              if (n != (int) fp->read_bytes)
                {
                  success = false;
                  break;
                }
              
              if (fp->zero_bytes > 0)
                memset ((uint8_t *) kvaddr + fp->read_bytes, 0, fp->zero_bytes);
            }

          writable = fp->writable;
          break;
        }
      
      default:
        success = false;
        break;
    }

  if (success)
    {
      if (!pagedir_set_page (cur->pagedir, pg->vaddr, kvaddr, writable))
        success = false;
    }

  if (!success)
    {
      frame_unpin (pg->frame);
      frame_free (kvaddr);
      pg->frame = NULL;
      return false;
    }

  frame_unpin (pg->frame);

  return true;
}