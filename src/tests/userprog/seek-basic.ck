# -*- perl -*-
use strict; use warnings; use tests::tests;

check_expected ([
  <<'EOF1',
(seek-basic) begin
stdin tell=0
stdout tell=0
stdin-after-seek tell=0
stdout-after-seek tell=0
(seek-basic) end
EOF1
  <<'EOF2',
(seek-basic) begin
stdin tell=0
stdout tell=0
stdin-after-seek tell=0
stdout-after-seek tell=0
(seek-basic) end
seek-basic: exit(0)
EOF2
]);

pass;
