#include <syscall.h>
#include "tests/lib.h"
#include "tests/main.h"

#define FN "bfull"
#define BS 512
#define N 100
#define SZ (BS * N)

static char b[BS];

void test_main(void) {
  int f;
  int i, j;
  int64_t r0 = 0, w0 = 0;
  int64_t r1 = 0, w1 = 0;
  int64_t dr = 0, dw = 0;

  CHECK(create(FN, SZ), "c1");
  f = open(FN);
  CHECK(f > 1, "o1");

  cache_reset();
  block_reset_stats();

  block_stats(&r0, &w0);

  for (i = 0; i < N; i++) {
    for (j = 0; j < BS; j++) {
      b[j] = (char)(i + j);
    }
    if (write(f, b, BS) != BS) {
      fail("w");
    }
  }

  block_stats(&r1, &w1);

  close(f);

  dr = r1 - r0;
  dw = w1 - w0;

  msg("wb: r=%lld w=%lld", dr, dw);

  if (dr != 0) {
    fail("bad reads");
  }

  if (dw < (N - 64)) {
    fail("few writes");
  }
}
