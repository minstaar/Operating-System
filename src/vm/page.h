#ifndef VM_PAGE_H
#define VM_PAGE_H

#include <hash.h>
#include <stdbool.h>
#include "filesys/file.h"
#include "vm/frame.h"

struct page;

/* Type of a user page.
   Used to distinguish how the page is backed
   in the supplemental page table. */
enum page_type
  {
    PAGE_UNINIT,  /* Not yet initialized. Lazily turn into ANON or FILE. */
    PAGE_ANON,    /* Anonymous page on the stack or heap. */
    PAGE_FILE     /* File-backed page. */
  };

/* Metadata for an uninitialized page.
   When the page fault occurs, INIT is called and
   changes to a actual ANON or FILE page. */
struct uninit_page
  {
    void (*init) (struct page *page, enum page_type type, void *aux);
    void *aux;
    enum page_type type;
  };

/* Metadata for an anonymous page.
   Anonymous pages do not have backing file and
   is backed on the swap disk when evicted. */
struct anon_page
  {
    size_t swap_slot;       /* Swap slot index if paged out. */
  };

/* Metadata for a file-backed page.
   Indicates the page contents in the file. */
struct file_page
  {
    struct file *file;      /* File that backs this page. */
    off_t offset;           /* Offset in the file. */
    size_t read_bytes;      /* Number of bytes to read from file. */
    size_t zero_bytes;      /* Number of bytes to be zeroed. */
    bool writable;          /* Whether can write on this page. */
    bool is_mmapped;        /* Whether this page is memory-mapped. */
    size_t swap_slot;       /* Swap slot index if paged out. */
  };

/* Supplemental page table entry.
   One struct page indicates one user virtual page in a process.
   Store additional information to load, evict, and reload pages. */
struct page
  {
    void *vaddr;              /* User virtual address. */
    struct frame *frame;      /* Frame that holds the page (NULL if not loaded). */

    enum page_type type;      /* Current page type. */

    union
      {
        struct uninit_page uninit;
        struct anon_page anon;
        struct file_page file;
      } page_data;
    
    struct hash_elem hash_elem; /* Hash table element for supplemental page table. */
  };

/* Supplemental hash table
   where the key is the page=aligned user virtual address.*/
struct supplemental_page_table
  {
    struct hash page_table;
  };

void spt_init (struct supplemental_page_table *spt);
void spt_destroy (struct supplemental_page_table *spt);

struct page *spt_find_page (struct supplemental_page_table *spt, void *vaddr);
bool spt_insert_page (struct supplemental_page_table *spt, struct page *pg);
bool spt_remove_page (struct supplemental_page_table *spt, struct page *pg);

struct page *page_create_uninit (struct supplemental_page_table *spt, void *vaddr,
                                 void (*init) (struct page *page,
                                               enum page_type type,
                                               void *aux),
                                 void *aux, enum page_type type);
struct page *page_create_anon (struct supplemental_page_table *spt, void *vaddr);
struct page *page_create_file (struct supplemental_page_table *spt, void *vaddr,
                               struct file *file, off_t offset,
                               size_t read_bytes, size_t zero_bytes,
                               bool writable, bool is_mmapped);

bool handle_mm_fault (struct page *pg);
#endif /* VM_PAGE_H */