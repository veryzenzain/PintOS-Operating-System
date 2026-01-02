#include <syscall.h>
#include <stdio.h>
#include "tests/lib.h"
#include "tests/main.h"

//use program
//verify  that syscall corecctly does on cases where it is non-seekable
//0 and 1
void test_main(void) {

  printf("stdin tell=%u\n", tell(0));
  printf("stdout tell=%u\n", tell(1));
  //should no do anyting, and dont change anyting inside the kernel
  seek(0, 123);
  seek(1, 456);
  //ignore the previous nonseeable fds, does not change internal
  printf("stdin-after-seek tell=%u\n", tell(0));
  printf("stdout-after-seek tell=%u\n", tell(1));
}