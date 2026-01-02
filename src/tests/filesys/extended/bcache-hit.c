#include <syscall.h>
#include "tests/lib.h"
#include "tests/main.h"

#define FN "bhit"
#define SZ (16 * 1024)

static char a[SZ];

void test_main(void) {
  int x;
  int y;
  int64_t h1 = 0, t1 = 0;
  int64_t d1 = 0, u1 = 0;
  int64_t h2 = 0, t2 = 0;
  int64_t d2 = 0, u2 = 0;
  int64_t c = 0, w = 0;

  for (x = 0; x < SZ; x++) {
    a[x] = (char)(x % 137);
  }

  CHECK(create(FN, SZ), "c1");
  y = open(FN);
  CHECK(y > 1, "o1");
  CHECK(write(y, a, SZ) == SZ, "w1");
  close(y);

  cache_reset();
  block_reset_stats();

  y = open(FN);
  CHECK(y > 1, "o2");
  CHECK(read(y, a, SZ) == SZ, "r1");
  close(y);

  cache_stats(&h1, &t1);
  block_stats(&d1, &u1);

  msg("r1: h=%lld t=%lld d=%lld", h1, t1, d1);

  y = open(FN);
  CHECK(y > 1, "o3");
  CHECK(read(y, a, SZ) == SZ, "r2");
  close(y);

  cache_stats(&h2, &t2);
  block_stats(&d2, &u2);

  c = d1;
  w = d2 - d1;

  if (c <= 0) {
    fail("no cold");
  }

  if (w >= c) {
    fail("no warm gain");
  }

  msg("r2: d=%lld < %lld", w, c);
}
