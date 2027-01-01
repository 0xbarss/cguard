/* Incremental-regression fixture header: shared by units a and b only.
   Changing this file must invalidate exactly its includers and leave the
   non-includer's cache hot. */
#ifndef INCR_SHARED_H
#define INCR_SHARED_H

#define INCR_SHARED_SIZE 16

int incr_b_value(void);

#endif /* INCR_SHARED_H */
