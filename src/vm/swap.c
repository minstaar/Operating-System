#include "vm/swap.h"
#include <debug.h>
#include <bitmap.h>
#include "threads/vaddr.h"
#include "devices/block.h"
#include "threads/synch.h"

static struct block *swap_block;    /* Block device for swap space. */
static struct bitmap *swap_table;   /* Bitmap of free/used swap slots. */
static struct lock swap_lock;       /* Lock for swap operations. */

/* Initialize the swap system. */
void
swap_init (void)
{
  swap_block = block_get_role (BLOCK_SWAP);

  ASSERT (swap_block != NULL);

  size_t sectors_size = block_size (swap_block);
  size_t sectors_per_page = PGSIZE / BLOCK_SECTOR_SIZE;

  swap_table = bitmap_create (sectors_size / sectors_per_page);

  ASSERT (swap_table != NULL);

  bitmap_set_all (swap_table, false);
  lock_init (&swap_lock);
}

/* Swaps out a single page to disk.
   Writes the page at kernel virtual address KVADDR
   to an unused swap slot and makrs the slot as used in swap_table.
   Returns the index of the swap slot. */
size_t
swap_out (void *kvaddr)
{
  ASSERT (swap_block != NULL);
  ASSERT (swap_table != NULL);
  ASSERT (is_kernel_vaddr (kvaddr));

  lock_acquire (&swap_lock);

  size_t slot = bitmap_scan_and_flip (swap_table, 0, 1, false);
  if (slot == BITMAP_ERROR)
    PANIC ("swap space is full");

  size_t sectors_per_page = PGSIZE / BLOCK_SECTOR_SIZE;
  for (size_t i = 0; i < sectors_per_page; i++)
    {
      block_write (swap_block, slot * sectors_per_page + i,
                   (uint8_t *) kvaddr + i * BLOCK_SECTOR_SIZE);
    }

    lock_release (&swap_lock);
    return slot;
}

/* Swaps in a single page from disk.
   Reads the page from swap slot SLOT
   into the frame at kernel virtual adress KVADDR.
   Marks the slot as free in swap_table. */
void
swap_in (size_t slot, void *kvaddr)
{
  ASSERT (swap_block != NULL);
  ASSERT (swap_table != NULL);
  ASSERT (is_kernel_vaddr (kvaddr));

  lock_acquire (&swap_lock);

  ASSERT (bitmap_test (swap_table, slot));

  size_t sectors_per_page = PGSIZE / BLOCK_SECTOR_SIZE;
  for (size_t i = 0; i < sectors_per_page; i++)
    {
      block_read (swap_block, slot * sectors_per_page + i,
                  (uint8_t *) kvaddr + i * BLOCK_SECTOR_SIZE);
    }

  bitmap_set (swap_table, slot, false);

  lock_release (&swap_lock);
}

/* Frees the swap slot SLOT
   by marking it as free in swap_table. */
void
swap_free (size_t slot)
{
  ASSERT (swap_block != NULL);
  ASSERT (swap_table != NULL);

  lock_acquire (&swap_lock);
  ASSERT (bitmap_test (swap_table, slot));
  bitmap_set (swap_table, slot, false);
  lock_release (&swap_lock);
}