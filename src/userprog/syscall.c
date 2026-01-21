#include "userprog/syscall.h"
#include <stdio.h>
#include <syscall-nr.h>
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "devices/shutdown.h"
#include "devices/input.h"
#include "userprog/process.h"
#include "threads/synch.h"
#include "threads/malloc.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "vm/page.h"
#include "vm/frame.h"

static void sys_halt (void);
static void sys_exit (int status) NO_RETURN;
static tid_t sys_exec (const char *cmd_line);
static int sys_wait (tid_t tid);

static int sys_fibonacci (int n);
static int sys_max_of_four_int (int a, int b, int c, int d);

static int sys_read (int fd, void *ubuf, unsigned size);
static int sys_write (int fd, const void *ubuf, unsigned size);
static int sys_create (const char *path, unsigned initial_size);
static int sys_remove (const char *path);
static int sys_open (const char *path);
static void sys_close (int fd);
static int sys_filesize (int fd);
static void sys_seek (int fd, unsigned position);
static unsigned sys_tell (int fd);
static int sys_mmap (int fd, void *addr);
static void sys_munmap (int mapid);

static void syscall_handler (struct intr_frame *);

static void validate_user_byte (const void *uaddr);
static void validate_user_buf (const void *uaddr, size_t size, bool writable);
static size_t validate_user_string (const char *ustr, size_t max_len);

static void claim_user_page (void *uaddr, size_t size, bool writable);
static void pin_user_page (const void *uaddr, unsigned size);
static void unpin_user_page (const void *uaddr, unsigned size);

static int fd_alloc (struct thread *t, struct file *f);
static struct file *fd_get (struct thread *t, int fd);
void fd_close (struct thread *t, int fd);

struct lock filesys_lock;  /* Global filesystem lock. */

void
syscall_init (void) 
{
  lock_init (&filesys_lock);
  intr_register_int (0x30, 3, INTR_ON, syscall_handler, "syscall");
}

/* syscall_handler - handles user system calls (int 0x30).
   Validates all user pointers, dispatches to the proper syscall handler.
   Stores the return value in f->eax. */
static void
syscall_handler (struct intr_frame *f) 
{
  thread_current ()->esp = f->esp;

  validate_user_buf (f->esp, sizeof (int), false);
  int syscall_num = *(int *) f->esp;
  uint8_t *uarg = (uint8_t *) f->esp + sizeof (int);

  switch (syscall_num)
    {
      case SYS_HALT:
        {
          /* HALT: power off the pintOS. Never returns. */
          sys_halt ();
          break;
        }

      case SYS_EXIT:
        {
          /* EXIT (int status): terminate the current process. Never returns. */
          validate_user_buf (uarg, sizeof (int), false);

          sys_exit (*(const int *) uarg);
          break;
        }

      case SYS_EXEC:
        {
          /* EXEC (const char *cmd): create new process. */
          validate_user_buf (uarg, sizeof (char *), false);
          const char *ucmd = *(const char **) uarg;
          validate_user_string (ucmd, PGSIZE - 1);
          
          f->eax = sys_exec (ucmd);
          break;
        }

      case SYS_WAIT:
        {
          /* WAIT (tid_t tid): wait for a specific child to exit. */
          validate_user_buf (uarg, sizeof (tid_t), false);
          tid_t tid = *(const tid_t *) uarg;

          f->eax = sys_wait (tid);
          break;
        } 
      
      case SYS_FIBONACCI:
        {
          /* FIBONACCI (int n): return nth Fibonacci number. */
          validate_user_buf (uarg, sizeof (int), false);
          int n = *(const int *) uarg;

          f->eax = sys_fibonacci (n);
          break;
        }
        
      case SYS_MAX_OF_FOUR_INT:
        {
          /* MAX_OF_FOUR_INT (int a, int b, int c, int d):
             return max of four integers. */
          validate_user_buf (uarg, 4 * sizeof (int), false);
          int a = *(const int *) uarg;
          int b = *(const int *) (uarg + sizeof (int));
          int c = *(const int *) (uarg + 2 * sizeof (int));
          int d = *(const int *) (uarg + 3 * sizeof (int));

          f->eax = sys_max_of_four_int (a, b, c, d);
          break;
        }

      /* Filesystem syscalls. */
      case SYS_READ:
        {
          /* READ (int fd, void *buf, unsigned size):
             read size-length bytes into user buffer. */
          validate_user_buf (uarg, 3 * sizeof (int), false);
          int fd = *(const int *) uarg;
          void *ubuf = *(void **) (uarg + sizeof (int));
          unsigned size = *(const unsigned *) (uarg + 2 * sizeof (int));
          validate_user_buf (ubuf, size, true);

          f->eax = sys_read (fd, ubuf, size);
          break;
        }

      case SYS_WRITE:
        {
          /* WRITE (int fd, const void *buf, unsigned size):
             write size-length bytes from user buffer. */
          validate_user_buf (uarg, 3 * sizeof (int), false);
          int fd = *(const int *) uarg;
          const void *ubuf = *(const void **) (uarg + sizeof (int));
          unsigned size = *(const unsigned *) (uarg + 2 * sizeof (int));
          validate_user_buf (ubuf, size, false);

          f->eax = sys_write (fd, ubuf, size);
          break;
        }
      
      case SYS_CREATE:
        {
          /* CREATE (const char *file, unsigned initial_size):
             create a new file. */
          validate_user_buf (uarg, sizeof (char *) + sizeof (unsigned), false);
          const char *path = *(const char **) uarg;
          unsigned initial_size = *(const unsigned *) (uarg + sizeof (char *));
          validate_user_string (path, PGSIZE - 1);

          f->eax = sys_create (path, initial_size);
          break;
        }
      
      case SYS_REMOVE:
        {
          /* REMOVE (const char *file): delete a file. */
          validate_user_buf (uarg, sizeof (char *), false);
          const char *path = *(const char **) uarg;
          validate_user_string (path, PGSIZE - 1);

          f->eax = sys_remove (path);
          break;
        }
      
      case SYS_OPEN:
        {
          /* OPEN (const char *file):
             open a file and return a file descriptor. */
          validate_user_buf (uarg, sizeof (char *), false);
          const char *path = *(const char **) uarg;
          validate_user_string (path, PGSIZE - 1);

          f->eax = sys_open (path);
          break;
        }
      
      case SYS_CLOSE:
        {
          /* CLOSE (int fd): close a file descriptor. */
          validate_user_buf (uarg, sizeof (int), false);
          int fd = *(const int *) uarg;

          sys_close (fd);
          break;
        }
      
      case SYS_FILESIZE:
        {
          /* FILESIZE (int fd): return the size of the file. */
          validate_user_buf (uarg, sizeof (int), false);
          int fd = *(const int *) uarg;

          f->eax = sys_filesize (fd);
          break;
        }

      case SYS_SEEK:
        {
          /* SEEK (int fd, unsigned position):
             change the next byte to be read or written in open file. */
          validate_user_buf (uarg, sizeof (int) + sizeof (unsigned), false);
          int fd = *(const int *) uarg;
          unsigned pos = *(const unsigned *) (uarg + sizeof (int));

          sys_seek (fd, pos);
          break;
        }
      
      case SYS_TELL:
        {
          /* TELL (int fd): return the position of the next byte to be read or written. */
          validate_user_buf (uarg, sizeof (int), false);
          int fd = *(const int *) uarg;

          f->eax = sys_tell (fd);
          break;
        }
      
      case SYS_MMAP:
        {
          /* MMAP (int fd, void *addr): map a file to memory. */
          validate_user_buf (uarg, sizeof (int) + sizeof (void *), false);
          int fd = *(const int *) uarg;
          void *addr = *(void **) (uarg + sizeof (int));
          
          f->eax = sys_mmap (fd, addr);
          break;
        }
      
      case SYS_MUNMAP:
        {
          /* MUNMAP (int mapid): unmap a mapped file from memory. */
          validate_user_buf (uarg, sizeof (int), false);
          int mapid = *(const int *) uarg;

          sys_munmap (mapid);
          break;
        }

        default:
          sys_exit (-1);
    }
}

/* $Begin system call helpers. */
static void
sys_halt (void)
{
  shutdown_power_off ();
  NOT_REACHED ();
}

static void
sys_exit (int status)
{
  struct thread *t = thread_current ();
  t->exit_status = status;
  thread_exit ();
  NOT_REACHED ();
}

static tid_t
sys_exec (const char *cmd_line)
{
  tid_t tid = process_execute (cmd_line);
  return (tid == TID_ERROR) ? -1 : tid;
}

static int
sys_wait (tid_t tid)
{
  return process_wait (tid);
}

static int
sys_fibonacci (int n)
{
  if (n <= 0)
    return 0;
  else if (n == 1)
    return 1;

  int a = 0, b = 1, t = 0, i;
  for (i = 2; i <= n; i++)
    {
      t = a + b;
      a = b;
      b = t;
    }
  return b;
}

static int
sys_max_of_four_int (int a, int b, int c, int d)
{
  int max = a;
  if (b > max) max = b;
  if (c > max) max = c;
  if (d > max) max = d;
  return max;
}

static int
sys_read (int fd, void *ubuf, unsigned size)
{
  if (size == 0)
    return 0;

  claim_user_page (ubuf, size, true);
  pin_user_page (ubuf, size);

  if (fd == 0)  /* STDIN */
    {
      unsigned i = 0;
      for (i = 0; i < size; i++)
        ((char *)ubuf)[i] = input_getc ();
      unpin_user_page (ubuf, size);
      return (int) i;
    }
  
  if (fd == 1)  /* Not allow STDOUT to read */
    {
      unpin_user_page (ubuf, size);
      return -1;
    }

  struct file *fp = fd_get (thread_current (), fd);
  if (fp == NULL)
    {
      unpin_user_page (ubuf, size);
      return -1;
    } 

  lock_acquire (&filesys_lock);
  int n = file_read (fp, ubuf, size);
  lock_release (&filesys_lock);

  unpin_user_page (ubuf, size);
  return n;
}

static int
sys_write (int fd, const void *ubuf, unsigned size)
{
  if (size == 0)
    return 0;

  claim_user_page (ubuf, size, false);
  pin_user_page (ubuf, size);

  if (fd == 1)  /* STDOUT */
    {
      putbuf (ubuf, size);
      unpin_user_page (ubuf, size);
      return (int) size;
    }

  if (fd == 0)  /* Not allow STDIN to write */
    {
      unpin_user_page (ubuf, size);  
      return -1;
    }  
  
  struct file *fp = fd_get (thread_current (), fd);
  if (fp == NULL)
    {
      unpin_user_page (ubuf, size);
      return -1;
    } 

  lock_acquire (&filesys_lock);
  int n = file_write (fp, ubuf, size);
  lock_release (&filesys_lock);

  unpin_user_page (ubuf, size);
  return n;
}

static int
sys_create (const char *path, unsigned initial_size)
{
  lock_acquire (&filesys_lock);
  bool success = filesys_create (path, initial_size);
  lock_release (&filesys_lock);

  return success ? 1 : 0;
}

static int
sys_remove (const char *path)
{
  lock_acquire (&filesys_lock);
  bool success = filesys_remove (path);
  lock_release (&filesys_lock);

  return success ? 1 : 0;
}

static int
sys_open (const char *path)
{
  lock_acquire (&filesys_lock);
  struct file *fp = filesys_open (path);
  lock_release (&filesys_lock);

  if (fp == NULL)
    return -1;

  int fd = fd_alloc (thread_current (), fp);
  if (fd < 0)
    {
      lock_acquire (&filesys_lock);
      file_close (fp);
      lock_release (&filesys_lock);
      return -1;
    }
  
  return fd;
}

static void
sys_close (int fd)
{
  fd_close (thread_current (), fd);
}

static int
sys_filesize (int fd)
{
  struct file *fp = fd_get (thread_current (), fd);
  if (fp == NULL)
    return -1;

  lock_acquire (&filesys_lock);
  int size = file_length (fp);
  lock_release (&filesys_lock);

  return size;
}

static void
sys_seek (int fd, unsigned position)
{
  struct file *fp = fd_get (thread_current (), fd);
  if (fp == NULL)
    return;

  lock_acquire (&filesys_lock);
  file_seek (fp, position);
  lock_release (&filesys_lock);
}

static unsigned
sys_tell (int fd)
{
  struct file *fp = fd_get (thread_current (), fd);
  if (fp == NULL)
    return (unsigned) -1;

  lock_acquire (&filesys_lock);
  unsigned pos = file_tell (fp);
  lock_release (&filesys_lock);
  return pos;
}

static int
sys_mmap (int fd, void *addr)
{
  struct thread *t = thread_current ();

  if (addr == NULL || pg_ofs (addr) != 0 || !is_user_vaddr (addr))
    return -1;

  struct file *fp = fd_get (t, fd);
  if (fp == NULL)
    return -1;

  lock_acquire (&filesys_lock);
  int length = file_length (fp);
  lock_release (&filesys_lock);
  if (length == 0)
    return -1;

  lock_acquire (&filesys_lock);
  struct file *file_copy = file_reopen (fp);
  lock_release (&filesys_lock);
  if (file_copy == NULL)
    return -1;

  uint8_t *start = (uint8_t *) addr;
  uint8_t *end = start + length;
  for (uint8_t *p = pg_round_down(start); p < end; p += PGSIZE)
    {
      if (spt_find_page (t->spt, p) != NULL)
        {
          lock_acquire (&filesys_lock);
          file_close (file_copy);
          lock_release (&filesys_lock);
          return -1;
        }
    }
  
  struct mmap_region *mr = malloc (sizeof (struct mmap_region));
  if (mr == NULL)
    {
      lock_acquire (&filesys_lock);
      file_close (file_copy);
      lock_release (&filesys_lock);
      return -1;
    }
  
  mr->id = t->next_mapid++;
  mr->addr = addr;
  mr->length = (size_t) length;
  mr->file = file_copy;
  list_push_back (&t->mmap_list, &mr->elem);

  off_t ofs = 0;
  for (uint8_t *p = start; ofs < length; p += PGSIZE)
    {
      size_t read_bytes = (length - ofs) < PGSIZE ? (length - ofs) : PGSIZE;
      size_t zero_bytes = PGSIZE - read_bytes;

      struct page *pg = page_create_file (t->spt, p, file_copy, ofs,
                                          read_bytes, zero_bytes,
                                          true, true);
      
      if (pg == NULL)
        {
          sys_munmap (mr->id);
          return -1;
        }
      ofs += read_bytes;
    }
  
  return mr->id;
}

static void
sys_munmap (int mapid)
{
  process_munmap (mapid);
}
/* $End system call helpers. */

/* $Begin User memory validator. */
/* User pointer validator.
   Checks the point is non-NULL, in user address space,
   and mapped in the current page directory. */
static void
validate_user_byte (const void *uaddr)
{
  if (uaddr == NULL || !is_user_vaddr (uaddr))
    sys_exit (-1);
}

/* User buffer validator. [uaddr, uaddr + size)
   Checks first and last byte and every page boundaries. */
static void
validate_user_buf (const void *uaddr, size_t size, bool writable)
{
  if (size == 0)
    return;
  if (uaddr == NULL)
    sys_exit (-1);

  const uint8_t *start = (const uint8_t *) uaddr;
  const uint8_t *end = start + size;

  /* Prevent overflow */
  if (end < start)
    sys_exit (-1);

  validate_user_byte (start);
  validate_user_byte (end - 1);

  claim_user_page ((void *) start, size, writable);
}

/* User C-string validator.
   Returns length of the string
   Exits with -1 when if not NULL-terminated within max_len */
static size_t
validate_user_string (const char *ustr, size_t max_len)
{
  if (ustr == NULL)
    sys_exit (-1);

  for (size_t i = 0; i < max_len; i++)
    {
      claim_user_page ((void *) (ustr + i), 1, false);
      if (ustr[i] == '\0')
        return i;
    }

  sys_exit (-1);
}

static void
claim_user_page (void *uaddr, size_t size, bool writable)
{
  struct thread *cur = thread_current ();
  uint8_t *start = (uint8_t *) uaddr;
  uint8_t *end = start + size;

  if (size == 0)
    return;

  if (start == NULL || !is_user_vaddr (start) || end < start)
    sys_exit (-1);
  
  if (!is_user_vaddr (end - 1))
    sys_exit (-1);

  for (uint8_t *p = pg_round_down (start); p < end; p += PGSIZE)
    {
      if (!is_user_vaddr (p))
        sys_exit (-1);
      if (pagedir_get_page (cur->pagedir, p) != NULL)
        {
          if (writable)
            {
              struct page *pg = spt_find_page (cur->spt, p);
              if (pg != NULL && 
                  pg->type == PAGE_FILE &&
                  !pg->page_data.file.writable)
                sys_exit (-1);
            }
          continue;
        }

      struct page *pg = spt_find_page (cur->spt, p);
      if (pg != NULL)
        {
          if (writable && pg->type == PAGE_FILE && !pg->page_data.file.writable)
            sys_exit (-1);
          if (!handle_mm_fault (pg))
            sys_exit (-1);
          continue;
        }
      void *esp = cur->esp;
      if (p >= (uint8_t *) PHYS_BASE - (1 << 23) &&
          p >= (uint8_t *)esp - 32)
        {
          pg = page_create_anon (cur->spt, p);
          if (pg == NULL || !handle_mm_fault (pg))
            sys_exit (-1);
          continue;
        }

      sys_exit (-1);
    }

}

static void
pin_user_page (const void *uaddr, unsigned size)
{
  if (size == 0)
    return;

  struct thread *cur = thread_current ();
  uint8_t *start = pg_round_down ((uint8_t *) uaddr);
  uint8_t *end = pg_round_down ((uint8_t *) uaddr + size - 1);

  for (uint8_t *p = start; p <= end; p += PGSIZE)
    {
      struct page *pg = spt_find_page (cur->spt, p);
      if (pg == NULL)
        sys_exit (-1);
      if (pg->frame == NULL)
        {
          if (!handle_mm_fault (pg))
            sys_exit (-1);
        }
      frame_pin (pg->frame);
    }
}

static void
unpin_user_page (const void *uaddr, unsigned size)
{
  if (size == 0)
    return;

  struct thread *cur = thread_current ();
  uint8_t *start = pg_round_down ((uint8_t *) uaddr);
  uint8_t *end = pg_round_down ((uint8_t *) uaddr + size - 1);

  for (uint8_t *p = start; p <= end; p += PGSIZE)
    {
      struct page *pg = spt_find_page (cur->spt, p);
      if (pg != NULL && pg->frame != NULL)
        frame_unpin (pg->frame);
    }
}
/* $End user memory validator. */

/* $Begin FD helpers. */
/* Assigns the lowest available file descriptor fd for thread 't'
   and stores file *f in t->fd_table[fd].
   On close(fd), if fd < next_fd, rewind next_fd to fd
   always makes next_fd lowest available file descriptor. */
static int
fd_alloc (struct thread *t, struct file *f)
{
  if (f == NULL)
    return -1;

  for (int i = t -> next_fd; i < FD_MAX; i++)
    {
      if (t->fd_table[i] == NULL)
        {
          t->fd_table[i] = f;
          t->next_fd = i + 1;
          return i;
        }
    }
  
  return -1;
}

/* Returns the struct file *f
   bound to a given file descriptor in thread 't'. */
static struct file*
fd_get (struct thread *t, int fd)
{
  if (fd < 2 || fd >= FD_MAX)
    return NULL;

  return t->fd_table[fd];
}

/* Closes a file descriptor 'fd' in thread 't'. */
void
fd_close (struct thread *t, int fd)
{
  if (fd < 2 || fd >= FD_MAX)
    return;

  if(t->fd_table[fd] != NULL)
    {
      lock_acquire (&filesys_lock);
      file_close (t->fd_table[fd]);
      lock_release (&filesys_lock);

      t->fd_table[fd] = NULL;
      if (fd < t->next_fd)
        t->next_fd = fd;
    }
}
/* $End FD helpers. */