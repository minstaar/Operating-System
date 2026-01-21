#ifndef USERPROG_PROCESS_H
#define USERPROG_PROCESS_H

#include "threads/thread.h"

tid_t process_execute (const char *file_name);
int process_wait (tid_t);
void process_exit (void);
void process_activate (void);

struct mmap_region
  {
      int id;                        /* Mmap id */
      void *addr;                    /* Starting address */
      size_t length;                 /* File length */
      struct file *file;             /* File */
      struct list_elem elem;         /* List element */
  };
void process_munmap (int mapid);

#endif /* userprog/process.h */
