#include <syscall.h>
#include <stdio.h>
#include <string.h>
#include "tests/lib.h"
#include "tests/main.h"

void test_main(void) {
  const char* fname = "stc.txt";

  remove(fname);
  if (!create(fname, 128))
    fail("create(%s, 128) failed", fname);

  int fd = open(fname);
  if (fd < 0)
    fail("open(%s) failed", fname);

  //write 8 bytes tell should advance 8
  write(fd, "ABCDEFGH", 8);
  printf("after write 8 tell=%u\n", tell(fd));

  //seek to 2, read 3 = "CDE", tell = 5
  seek(fd, 2);
  printf("after seek 2 tell=%u\n", tell(fd));

  char buf[8] = {0};
  int n = read(fd, buf, 3);

  printf("read3=\"%.*s\" n=%d\n", n, buf, n);
  printf("after read 3 tell=%u\n", tell(fd));

  //seek to 100, write 1 byte and tell 101
  seek(fd, 100);
  printf("after seek 100 tell=%u\n", tell(fd));
  write(fd, "X", 1);
  printf("after write 1 tell=%u\n", tell(fd));
  close(fd);

  //reopen and  contents at expected offsets should match
  fd = open(fname);
  if (fd < 0)
    fail("reopen(%s) failed", fname);

  seek(fd, 2);
  memset(buf, 0, sizeof buf);
  n = read(fd, buf, 3);
  printf("reopen read 3 at 2 =\"%.*s\" n=%d\n", n, buf, n);

  seek(fd, 100);
  memset(buf, 0, sizeof buf);
  n = read(fd, buf, 1);
  printf("reopen read 1 at 100 =\"%.*s\" n=%d\n", n, buf, n);

  close(fd);
}
