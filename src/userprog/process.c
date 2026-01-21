#include "userprog/process.h"
#include <debug.h>
#include <inttypes.h>
#include <round.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "userprog/gdt.h"
#include "userprog/pagedir.h"
#include "userprog/tss.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "threads/flags.h"
#include "threads/init.h"
#include "threads/interrupt.h"
#include "threads/palloc.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "threads/synch.h"
#include "threads/malloc.h"
#include "vm/page.h"

extern struct lock filesys_lock;
extern void fd_close (struct thread *t, int fd);

static thread_func start_process NO_RETURN;
static bool load (const char *cmdline, void (**eip) (void), void **esp);

/* A child state node that owns by parents.
   Since a child's thread struct is destoryed by kernel after tremination,
   parent needs an independent node that can reference until the wait(). */
struct
child_process
{
  tid_t tid;                    /* Thread ID of the child. */
  int exit_status;              /* Exit status of the child. */
  bool exited;                  /* True if the child has already exited. */
  bool waited;                  /* True if the parent has already waited (prevent double-wait). */
  struct semaphore wait_sema;   /* Semaphore used to wake up the waiting parent. */
  struct list_elem elem;        /* List element for parent's child_list. */
  struct thread *t;             /* Points living child thread. */
};

/* Searches and returns a child process node
   corresponding to the given tid. */
static struct child_process *
find_child (struct thread *parent, tid_t child_tid)
{
  struct list_elem *e;
  for (e = list_begin (&parent->child_list);
       e != list_end (&parent->child_list);
       e = list_next (e))
    {
      struct child_process *cp = list_entry (e, struct child_process, elem);
      if (cp->tid == child_tid)
        return cp;
    }

  return NULL;
}

static struct mmap_region *
mmap_find_region (struct thread *t, int mapid)
{
  struct list_elem *e;

  for (e = list_begin (&t->mmap_list); e != list_end (&t->mmap_list);
       e = list_next (e))
    {
      struct mmap_region *mr = list_entry (e, struct mmap_region, elem);
      if (mr->id == mapid)
        return mr;
    }
  return NULL;
}

/* Unmaps a memory-mapped region.
   Assumes mr already detached from mmap_list. */
static void
munmap_region (struct thread *t, struct mmap_region *mr)
{
  ASSERT (t != NULL);
  ASSERT (mr != NULL);

  uint8_t *start = (uint8_t *) mr->addr;
  uint8_t *end = start + mr->length;

  for (uint8_t *p = pg_round_down (start); p < end; p += PGSIZE)
    {
      struct page *pg = spt_find_page (t->spt, p);
      if (pg == NULL)
        continue;

      if (pg->frame != NULL)
        {
          bool dirty = pagedir_is_dirty (t->pagedir, p);
          if (dirty)
            {
              struct file_page *fp = &pg->page_data.file;
              if (fp->writable)
                {
                  lock_acquire (&filesys_lock);
                  file_write_at (fp->file, pg->frame->kvaddr,
                                 fp->read_bytes, fp->offset);
                  lock_release (&filesys_lock);
                }
              pagedir_set_dirty (t->pagedir, p, false);
            }
        }
      pagedir_clear_page (t->pagedir, p);
      spt_remove_page (t->spt, pg);
    }
  
  lock_acquire (&filesys_lock);
  file_close (mr->file);
  lock_release (&filesys_lock);
  free (mr);
}

/* Exported (used by syscall handler).  */
void
process_munmap (int mapid)
{
  struct thread *t = thread_current ();
  struct mmap_region *mr = mmap_find_region (t, mapid);
  if (mr == NULL)
    return;

  list_remove (&mr->elem);
  munmap_region (t, mr);
}

/* Exec-specific auxiliary contatiner.
   
  -The parent creats it and passes it to the child's start_process().
  -The child sets load_success based on the result of load(),
   then performs sema_up(&load_sema) to wake up the parent.
  -The parent waits on sema_down(&load_sema) until the child finishes load(),
   guaranteeing that "exec() returns only after load() is complete".
  
   Lifetime: allocated by the parent before thread_create(),
             freed by the parent after load() is complete. */
struct
exec_aux
{
  char *cmd;                    /* Command line to be loaded */
  struct child_process *child;  /* Child process node belonging to the parent */
  struct thread *parent;        /* Pointer to the parent thread (for reference) */
  struct semaphore load_sema;   /* Semaphore used to wake up the parent */
  bool load_success;            /* Result of load(): true if load was successful */
};

/* Starts a new thread running a user program loaded from
   FILENAME.  The new thread may be scheduled (and may even exit)
   before process_execute() returns.  Returns the new process's
   thread id, or TID_ERROR if the thread cannot be created. */
tid_t
process_execute (const char *file_name) 
{
  struct thread *cur = thread_current ();

  char *fn_copy, *prog_name, *prog_page, *save_ptr = NULL;
  tid_t tid;

  /* Make a copy of FILE_NAME.
     Otherwise there's a race between the caller and load(). */
  fn_copy = palloc_get_page (0);
  if (fn_copy == NULL)
    return TID_ERROR;
  strlcpy (fn_copy, file_name, PGSIZE);

  prog_name = palloc_get_page (0);
  if (prog_name == NULL)
    {
      palloc_free_page (fn_copy);
      return TID_ERROR;
    }
  strlcpy (prog_name, file_name, PGSIZE);
  prog_page = prog_name;
  prog_name = strtok_r (prog_name , " ", &save_ptr);

  /* Intialize child_process node and add to the child_list. */
  struct child_process *cp = malloc (sizeof (struct child_process));
  if (cp == NULL)
    {
      palloc_free_page (fn_copy);
      palloc_free_page (prog_page);
      return TID_ERROR;
    }
  cp->tid = TID_ERROR;
  cp->exit_status = -1;
  cp->exited = false;
  cp->waited = false;
  sema_init (&cp->wait_sema, 0);
  list_push_back (&cur->child_list, &cp->elem);

  /* Create exec_aux required for load() of child process. */
  struct exec_aux *aux = malloc (sizeof (struct exec_aux));
  if (aux == NULL)
    {
      list_remove (&cp->elem);
      free (cp);
      palloc_free_page (fn_copy);
      palloc_free_page (prog_page);
      return TID_ERROR;
    }
  aux->cmd = fn_copy;
  aux->child = cp;
  aux->parent = cur;
  sema_init (&aux->load_sema, 0);
  aux->load_success = false;

  /* Create a new thread to execute FILE_NAME. */
  tid = thread_create (prog_name, PRI_DEFAULT, start_process, aux);
  palloc_free_page (prog_page);
  
  if (tid == TID_ERROR)
    { /* Thread creation failure. */
      list_remove (&cp->elem);
      free (cp);
      free (aux);
      palloc_free_page (fn_copy);
      return TID_ERROR;
    }

  /* Wait until the child finishes load().
     When child finishes load(),
     child sets aux->load_success and sema_up (&aux->load_sema). */
  cp->tid = tid;
  sema_down (&aux->load_sema);
  bool success = aux->load_success;
  free (aux);

  if (!success)
    { /* Child failed to load and has already exited. */
      list_remove (&cp->elem);
      free(cp);
      return TID_ERROR;
    }

  return tid;
}

/* A thread function that loads a user process and starts it
   running. */
static void
start_process (void *aux_)
{
  struct exec_aux *aux = aux_;
  struct intr_frame if_;
  bool success;

  /* Linking parent and child process. */
  thread_current ()->parent = aux->parent;
  thread_current ()->self = aux->child;
  aux->child->t = thread_current ();

  /* Initialize interrupt frame and load executable. */
  memset (&if_, 0, sizeof if_);
  if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
  if_.cs = SEL_UCSEG;
  if_.eflags = FLAG_IF | FLAG_MBS;

  /* Initialize supplemental page table. */
  thread_current ()->spt = malloc (sizeof *(thread_current ()->spt));
  spt_init (thread_current ()->spt);

  success = load (aux->cmd, &if_.eip, &if_.esp);

  /* Wake up the parent process that is waiting for child's load. */
  aux->load_success = success;
  palloc_free_page (aux->cmd);
  sema_up (&aux->load_sema);

  if (!success)
    { /* Load failed.
         Update my exit status in the parent's child_list and
         wake up the parent process that is waiting for child's exit. */
      if (thread_current ()->self)
        {
          thread_current ()->self->exit_status = -1;
          thread_current ()->self->exited = true;
          sema_up (&thread_current ()->self->wait_sema);
        }
      thread_exit ();
    }

  /* Start the user process by simulating a return from an
     interrupt, implemented by intr_exit (in
     threads/intr-stubs.S).  Because intr_exit takes all of its
     arguments on the stack in the form of a `struct intr_frame',
     we just point the stack pointer (%esp) to our stack frame
     and jump to it. */
  asm volatile ("movl %0, %%esp; jmp intr_exit" : : "g" (&if_) : "memory");
  NOT_REACHED ();
}

/* Waits for thread TID to die and returns its exit status.  If
   it was terminated by the kernel (i.e. killed due to an
   exception), returns -1.  If TID is invalid or if it was not a
   child of the calling process, or if process_wait() has already
   been successfully called for the given TID, returns -1
   immediately, without waiting. */
int
process_wait (tid_t child_tid) 
{
  struct thread *cur = thread_current ();
  /* Find the child node waiting for termination in child_list. */
  struct child_process *cp = find_child (cur, child_tid);
  if (cp == NULL || cp->waited)
    return -1;

  cp->waited = true;

  /* If the child has not exited yet, wait until the child signals. */
  if (!cp->exited)
    sema_down (&cp->wait_sema);

  int status = cp->exit_status;
  list_remove (&cp->elem);
  free (cp);

  return status;
}

/* Free the current process's resources. */
void
process_exit (void)
{
  struct thread *cur = thread_current ();
  uint32_t *pd;


  /* Close all file discreptor exept STDIN(0), STDOUT(1) */
  for (int i = 2; i < FD_MAX; i++)
    fd_close (cur, i);

  if (cur->exec_file != NULL)
    { /* Closes the used file and changes its status to writable. */
      lock_acquire (&filesys_lock);
      file_allow_write (cur->exec_file);
      file_close (cur->exec_file);
      lock_release (&filesys_lock);

      cur->exec_file = NULL;
    }

  printf ("%s: exit(%d)\n", cur->name, cur->exit_status);

  struct list_elem *e = list_begin (&cur->child_list);
  while (e != list_end (&cur->child_list))
    { /* Iterate over child_list and remove all connected nodes. */
      struct child_process *cp = list_entry (e, struct child_process, elem);
      e = list_next (e);

      list_remove (&cp->elem);
      /* If the child is still alive, block the child's access to the parent. */
      if (!cp->exited && cp->t)
        cp->t->self = NULL;
      free (cp);
    }

  if (cur->self)
    { /* If parent waiting for my termination, wake up the parent. */
      cur->self->exit_status = cur->exit_status;
      cur->self->exited = true;
      sema_up (&cur->self->wait_sema);
    }

  while (!list_empty (&cur->mmap_list))
    {
      struct mmap_region *mr = list_entry (list_pop_front (&cur->mmap_list),
                                           struct mmap_region, elem);
      munmap_region (cur, mr);
    }
  
  /* Destroy supplemental page table. */
  spt_destroy (cur->spt);
  free (cur->spt);
  cur->spt = NULL;

  /* Destroy the current process's page directory and switch back
     to the kernel-only page directory. */
  pd = cur->pagedir;
  if (pd != NULL) 
    {
      /* Correct ordering here is crucial.  We must set
         cur->pagedir to NULL before switching page directories,
         so that a timer interrupt can't switch back to the
         process page directory.  We must activate the base page
         directory before destroying the process's page
         directory, or our active page directory will be one
         that's been freed (and cleared). */
      cur->pagedir = NULL;
      pagedir_activate (NULL);
      pagedir_destroy (pd);
    }
}

/* Sets up the CPU for running user code in the current
   thread.
   This function is called on every context switch. */
void
process_activate (void)
{
  struct thread *t = thread_current ();

  /* Activate thread's page tables. */
  pagedir_activate (t->pagedir);

  /* Set thread's kernel stack for use in processing
     interrupts. */
  tss_update ();
}

/* We load ELF binaries.  The following definitions are taken
   from the ELF specification, [ELF1], more-or-less verbatim.  */

/* ELF types.  See [ELF1] 1-2. */
typedef uint32_t Elf32_Word, Elf32_Addr, Elf32_Off;
typedef uint16_t Elf32_Half;

/* For use with ELF types in printf(). */
#define PE32Wx PRIx32   /* Print Elf32_Word in hexadecimal. */
#define PE32Ax PRIx32   /* Print Elf32_Addr in hexadecimal. */
#define PE32Ox PRIx32   /* Print Elf32_Off in hexadecimal. */
#define PE32Hx PRIx16   /* Print Elf32_Half in hexadecimal. */

/* Executable header.  See [ELF1] 1-4 to 1-8.
   This appears at the very beginning of an ELF binary. */
struct Elf32_Ehdr
  {
    unsigned char e_ident[16];
    Elf32_Half    e_type;
    Elf32_Half    e_machine;
    Elf32_Word    e_version;
    Elf32_Addr    e_entry;
    Elf32_Off     e_phoff;
    Elf32_Off     e_shoff;
    Elf32_Word    e_flags;
    Elf32_Half    e_ehsize;
    Elf32_Half    e_phentsize;
    Elf32_Half    e_phnum;
    Elf32_Half    e_shentsize;
    Elf32_Half    e_shnum;
    Elf32_Half    e_shstrndx;
  };

/* Program header.  See [ELF1] 2-2 to 2-4.
   There are e_phnum of these, starting at file offset e_phoff
   (see [ELF1] 1-6). */
struct Elf32_Phdr
  {
    Elf32_Word p_type;
    Elf32_Off  p_offset;
    Elf32_Addr p_vaddr;
    Elf32_Addr p_paddr;
    Elf32_Word p_filesz;
    Elf32_Word p_memsz;
    Elf32_Word p_flags;
    Elf32_Word p_align;
  };

/* Values for p_type.  See [ELF1] 2-3. */
#define PT_NULL    0            /* Ignore. */
#define PT_LOAD    1            /* Loadable segment. */
#define PT_DYNAMIC 2            /* Dynamic linking info. */
#define PT_INTERP  3            /* Name of dynamic loader. */
#define PT_NOTE    4            /* Auxiliary info. */
#define PT_SHLIB   5            /* Reserved. */
#define PT_PHDR    6            /* Program header table. */
#define PT_STACK   0x6474e551   /* Stack segment. */

/* Flags for p_flags.  See [ELF3] 2-3 and 2-4. */
#define PF_X 1          /* Executable. */
#define PF_W 2          /* Writable. */
#define PF_R 4          /* Readable. */

#define ARG_MAX 32  /* Maximum number of arguments. */

static bool setup_stack (void **esp);
static bool validate_segment (const struct Elf32_Phdr *, struct file *);
static bool load_segment (struct file *file, off_t ofs, uint8_t *upage,
                          uint32_t read_bytes, uint32_t zero_bytes,
                          bool writable);

/* Loads an ELF executable from FILE_NAME into the current thread.
   Stores the executable's entry point into *EIP
   and its initial stack pointer into *ESP.
   Returns true if successful, false otherwise. */
bool
load (const char *file_name, void (**eip) (void), void **esp) 
{
  struct thread *t = thread_current ();
  struct Elf32_Ehdr ehdr;
  struct file *file = NULL;
  off_t file_ofs;
  bool success = false;
  int i;
  char *fn_copy;
  char *prog_name;
  char *save_ptr = NULL;
  char *token;
  char *argv[ARG_MAX], *arg_addrs[ARG_MAX];
  int argc = 0;

  /* Allocate and activate page directory. */
  t->pagedir = pagedir_create ();
  if (t->pagedir == NULL) 
    goto done;
  process_activate ();

  /* Parse file name. */
  fn_copy = palloc_get_page (0);
  if (fn_copy == NULL)
    goto done;
  strlcpy (fn_copy, file_name, PGSIZE);
  prog_name = strtok_r (fn_copy , " ", &save_ptr);
  for (token = prog_name;
       token != NULL && argc < 32;
       token = strtok_r (NULL, " ", &save_ptr)) {
    argv[argc++] = token;
  }

  /* Open executable file. */
  lock_acquire (&filesys_lock);
  file = filesys_open (prog_name);

  if (file == NULL) 
    {
      printf ("load: %s: open failed\n", prog_name);   
      lock_release (&filesys_lock);
      goto done; 
    }
  
  /* Deny writes executing file. */
  t->exec_file = file;
  file_deny_write (file);
  lock_release (&filesys_lock);

  /* Read and verify executable header. */
  lock_acquire (&filesys_lock);
  int ehdr_read = file_read (file, &ehdr, sizeof ehdr);
  lock_release (&filesys_lock);

  if (ehdr_read != sizeof ehdr
      || memcmp (ehdr.e_ident, "\177ELF\1\1\1", 7)
      || ehdr.e_type != 2
      || ehdr.e_machine != 3
      || ehdr.e_version != 1
      || ehdr.e_phentsize != sizeof (struct Elf32_Phdr)
      || ehdr.e_phnum > 1024) 
    {
      printf ("load: %s: error loading executable\n", prog_name);
      goto done; 
    }

  /* Read program headers. */
  file_ofs = ehdr.e_phoff;
  for (i = 0; i < ehdr.e_phnum; i++) 
    {
      struct Elf32_Phdr phdr;

      lock_acquire (&filesys_lock);
      off_t flen = file_length (file);
      lock_release (&filesys_lock);

      if (file_ofs < 0 || file_ofs > flen)
        goto done;

      lock_acquire (&filesys_lock);
      file_seek (file, file_ofs);
      int phdr_read = file_read (file, &phdr, sizeof phdr);
      lock_release (&filesys_lock);

      if (phdr_read != sizeof phdr)
        goto done;
      file_ofs += sizeof phdr;
      switch (phdr.p_type) 
        {
        case PT_NULL:
        case PT_NOTE:
        case PT_PHDR:
        case PT_STACK:
        default:
          /* Ignore this segment. */
          break;
        case PT_DYNAMIC:
        case PT_INTERP:
        case PT_SHLIB:
          goto done;
        case PT_LOAD:
          if (validate_segment (&phdr, file)) 
            {
              bool writable = (phdr.p_flags & PF_W) != 0;
              uint32_t file_page = phdr.p_offset & ~PGMASK;
              uint32_t mem_page = phdr.p_vaddr & ~PGMASK;
              uint32_t page_offset = phdr.p_vaddr & PGMASK;
              uint32_t read_bytes, zero_bytes;
              if (phdr.p_filesz > 0)
                {
                  /* Normal segment.
                     Read initial part from disk and zero the rest. */
                  read_bytes = page_offset + phdr.p_filesz;
                  zero_bytes = (ROUND_UP (page_offset + phdr.p_memsz, PGSIZE)
                                - read_bytes);
                }
              else 
                {
                  /* Entirely zero.
                     Don't read anything from disk. */
                  read_bytes = 0;
                  zero_bytes = ROUND_UP (page_offset + phdr.p_memsz, PGSIZE);
                }
              if (!load_segment (file, file_page, (void *) mem_page,
                                 read_bytes, zero_bytes, writable))
                goto done;
            }
          else
            goto done;
          break;
        }
    }

  /* Set up stack. */
  if (!setup_stack (esp))
    goto done;

  /* Push arguments. */
  for (i = argc - 1; i >= 0; i--)
    {
      size_t len = strlen (argv[i]) + 1;
      *esp = (uint8_t *) (*esp) - len;
      memcpy (*esp, argv[i], len);
      arg_addrs[i] = (char *) (*esp);
    }

  /* Word-alignment */ 
  while ((uintptr_t) (*esp) % 4 != 0)
    {
      *esp = (uint8_t *) (*esp) - 1;
      *(uint8_t *) (*esp) = 0;
    }

  /* Push null sentinel. */
  *esp = (uint8_t *) (*esp) - sizeof (char *);
  *(char **) (*esp) = NULL;

  /* Push addresses of arguments. */
  for (i = argc - 1; i >= 0; i--)
    {
      *esp = (uint8_t *) (*esp) - sizeof (char *);
      *(char **) (*esp) = arg_addrs[i];
    }
  
  /* Push argv. */
  char **argv_ptr = (char **) (*esp);
  *esp = (uint8_t *) (*esp) - sizeof (char **);
  *(char ***) (*esp) = argv_ptr;

  /* Push argc. */
  *esp = (uint8_t *) (*esp) - sizeof (int);
  *(int *) (*esp) = argc;

  /* Push fake return address. */
  *esp = (uint8_t *) (*esp) - sizeof (void *);
  *(void **) (*esp) = NULL;

  /* Start address. */
  *eip = (void (*) (void)) ehdr.e_entry;

  success = true;

 done:
  /* We arrive here whether the load is successful or not. */
  if (!success)
    { /* Closes the file and changes its status to writable. */
      if (t->exec_file != NULL)
        {
          lock_acquire (&filesys_lock);
          file_allow_write (t->exec_file);
          file_close (t->exec_file);
          lock_release (&filesys_lock);
          t->exec_file = NULL;
        }
    }
  if (fn_copy)
    palloc_free_page (fn_copy);
  return success;
}

/* load() helpers. */

static bool install_page (void *upage, void *kpage, bool writable);

/* Checks whether PHDR describes a valid, loadable segment in
   FILE and returns true if so, false otherwise. */
static bool
validate_segment (const struct Elf32_Phdr *phdr, struct file *file) 
{
  /* p_offset and p_vaddr must have the same page offset. */
  if ((phdr->p_offset & PGMASK) != (phdr->p_vaddr & PGMASK)) 
    return false; 

  /* p_offset must point within FILE. */
  lock_acquire (&filesys_lock);
  off_t flen = file_length (file);
  lock_release (&filesys_lock);
  if (phdr->p_offset > (Elf32_Off) flen) 
    return false;

  /* p_memsz must be at least as big as p_filesz. */
  if (phdr->p_memsz < phdr->p_filesz) 
    return false; 

  /* The segment must not be empty. */
  if (phdr->p_memsz == 0)
    return false;
  
  /* The virtual memory region must both start and end within the
     user address space range. */
  if (!is_user_vaddr ((void *) phdr->p_vaddr))
    return false;
  if (!is_user_vaddr ((void *) (phdr->p_vaddr + phdr->p_memsz)))
    return false;

  /* The region cannot "wrap around" across the kernel virtual
     address space. */
  if (phdr->p_vaddr + phdr->p_memsz < phdr->p_vaddr)
    return false;

  /* Disallow mapping page 0.
     Not only is it a bad idea to map page 0, but if we allowed
     it then user code that passed a null pointer to system calls
     could quite likely panic the kernel by way of null pointer
     assertions in memcpy(), etc. */
  if (phdr->p_vaddr < PGSIZE)
    return false;

  /* It's okay. */
  return true;
}

/* Loads a segment starting at offset OFS in FILE at address
   UPAGE.  In total, READ_BYTES + ZERO_BYTES bytes of virtual
   memory are initialized, as follows:

        - READ_BYTES bytes at UPAGE must be read from FILE
          starting at offset OFS.

        - ZERO_BYTES bytes at UPAGE + READ_BYTES must be zeroed.

   The pages initialized by this function must be writable by the
   user process if WRITABLE is true, read-only otherwise.

   Return true if successful, false if a memory allocation error
   or disk read error occurs. */
static bool
load_segment (struct file *file, off_t ofs, uint8_t *upage,
              uint32_t read_bytes, uint32_t zero_bytes, bool writable) 
{
  ASSERT ((read_bytes + zero_bytes) % PGSIZE == 0);
  ASSERT (pg_ofs (upage) == 0);
  ASSERT (ofs % PGSIZE == 0);

  /*
  lock_acquire (&filesys_lock);
  file_seek (file, ofs);
  lock_release (&filesys_lock);
  */
  struct thread *cur = thread_current ();
  struct supplemental_page_table *spt = cur->spt;

  while (read_bytes > 0 || zero_bytes > 0) 
    {
      /* Calculate how to fill this page.
         We will read PAGE_READ_BYTES bytes from FILE
         and zero the final PAGE_ZERO_BYTES bytes. */
      size_t page_read_bytes = read_bytes < PGSIZE ? read_bytes : PGSIZE;
      size_t page_zero_bytes = PGSIZE - page_read_bytes;

      /* 
      uint8_t *kpage = palloc_get_page (PAL_USER);
      if (kpage == NULL)
        return false;

      lock_acquire (&filesys_lock);
      int page_read = file_read (file, kpage, page_read_bytes);
      lock_release (&filesys_lock);
      if (page_read != (int) page_read_bytes)
        {
          palloc_free_page (kpage);
          return false; 
        }
      memset (kpage + page_read_bytes, 0, page_zero_bytes);

      if (!install_page (upage, kpage, writable)) 
        {
          palloc_free_page (kpage);
          return false; 
        }
      */

      /* Add the page to the supplemental page table. */
      if (page_create_file (spt, upage, file, ofs,
                             page_read_bytes, page_zero_bytes,
                             writable, false) == NULL)
        return false;

      /* Advance. */
      read_bytes -= page_read_bytes;
      zero_bytes -= page_zero_bytes;
      upage += PGSIZE;
      ofs += page_read_bytes; /* Separate offset for each page. */
    }
  return true;
}

/* Create a minimal stack by mapping a zeroed page at the top of
   user virtual memory. */
static bool
setup_stack (void **esp) 
{
  /*
  uint8_t *kpage;
  bool success = false;

  kpage = palloc_get_page (PAL_USER | PAL_ZERO);
  if (kpage != NULL) 
    {
      success = install_page (((uint8_t *) PHYS_BASE) - PGSIZE, kpage, true);
      if (success)
        *esp = PHYS_BASE;
      else
        palloc_free_page (kpage);
    }
  return success;
  */
  struct thread *cur = thread_current ();
  void *stack_page = ((uint8_t *) PHYS_BASE - PGSIZE);

  struct page *pg = page_create_anon (cur->spt, stack_page);
  if (pg == NULL)
    return false;

  if (!handle_mm_fault (pg))
    {
      spt_remove_page (cur->spt, pg);
      return false;
    }
  
  *esp = PHYS_BASE;
  return true;
}

/* Adds a mapping from user virtual address UPAGE to kernel
   virtual address KPAGE to the page table.
   If WRITABLE is true, the user process may modify the page;
   otherwise, it is read-only.
   UPAGE must not already be mapped.
   KPAGE should probably be a page obtained from the user pool
   with palloc_get_page().
   Returns true on success, false if UPAGE is already mapped or
   if memory allocation fails. */
static bool
install_page (void *upage, void *kpage, bool writable)
{
  struct thread *t = thread_current ();

  /* Verify that there's not already a page at that virtual
     address, then map our page there. */
  return (pagedir_get_page (t->pagedir, upage) == NULL
          && pagedir_set_page (t->pagedir, upage, kpage, writable));
}
