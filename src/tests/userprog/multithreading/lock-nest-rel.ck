# -*- perl -*-
use strict;
use warnings;
use tests::tests;

check_expected ([<<'EOF']);
(lock-nest-rel) begin
(lock-nest-rel) Acquiring locks in order: A, B, C
(lock-nest-rel) All locks acquired successfully
(lock-nest-rel) Releasing locks in reverse order: C, B, A
(lock-nest-rel) All locks released successfully
(lock-nest-rel) Attempting to release lock_a again (should fail)
lock-nest-rel: exit(1)
EOF

pass;
