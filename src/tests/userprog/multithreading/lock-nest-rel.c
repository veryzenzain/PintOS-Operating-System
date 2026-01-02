/* Tests nested lock acquisition and proper release ordering */
#include "tests/lib.h"
#include "tests/main.h"
#include <syscall.h>

void test_main(void) {
  lock_t lock_a, lock_b, lock_c;

  lock_check_init(&lock_a);
  lock_check_init(&lock_b);
  lock_check_init(&lock_c);

  msg("Acquiring locks in order: A, B, C");
  lock_acquire(&lock_a);
  lock_acquire(&lock_b);
  lock_acquire(&lock_c);

  msg("All locks acquired successfully");

  msg("Releasing locks in reverse order: C, B, A");
  lock_release(&lock_c);
  lock_release(&lock_b);
  lock_release(&lock_a);

  msg("All locks released successfully");

  /* Now try to release a lock we don't hold */
  msg("Attempting to release lock_a again (should fail)");
  lock_release(&lock_a); // we just check that we don't crash
}
