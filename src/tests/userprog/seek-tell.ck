# -*- perl -*-
use strict; use warnings; use tests::tests;

check_expected ([
  <<'EOF1',
(seek-tell) begin
after write 8 tell=8
after seek 2 tell=2
read3="CDE" n=3
after read 3 tell=5
after seek 100 tell=100
after write 1 tell=101
reopen read 3 at 2 ="CDE" n=3
reopen read 1 at 100 ="X" n=1
(seek-tell) end
EOF1
  <<'EOF2',
(seek-tell) begin
after write 8 tell=8
after seek 2 tell=2
read3="CDE" n=3
after read 3 tell=5
after seek 100 tell=100
after write 1 tell=101
reopen read 3 at 2 ="CDE" n=3
reopen read 1 at 100 ="X" n=1
(seek-tell) end
seek-tell: exit(0)
EOF2
]);

pass;