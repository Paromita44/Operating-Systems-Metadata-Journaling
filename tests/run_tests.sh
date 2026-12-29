#!/usr/bin/env bash
# Runs mkfs, journal and validator in a temporary folder. Usage: make test
bin="$(cd "$(dirname "$0")/.." && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cd "$work" || exit 1
failed=0

check() { # check <description> <command...>
    local what="$1"; shift
    if "$@" >/dev/null 2>&1; then echo "PASS  $what"; else echo "FAIL  $what"; failed=1; fi
}
fresh()  { rm -f vsfs.img; "$bin/mkfs" >/dev/null; }
create() { "$bin/journal" create "$1" >/dev/null 2>&1; }
install_journal() { "$bin/journal" install >/dev/null 2>&1; }
valid()  { "$bin/validator"; }
# Home blocks only: everything after the superblock and the 16 journal blocks.
home()   { tail -c +69633 vsfs.img; }
has()    { home | grep -qaF "$1"; }
lacks()  { ! has "$1"; }
refused() { ! create "$1"; }
# Overwrite the 4-byte nbytes_used field of the journal header.
set_used() { printf "$1" | dd of=vsfs.img bs=1 seek=4100 conv=notrunc 2>/dev/null; }

fresh
check "new image is valid" valid
no_journal() { ! install_journal; }
check "install fails when there is no journal" no_journal

home > before; create a.txt; home > after
check "create does not touch the home blocks" cmp before after
check "image is valid after create" valid
install_journal
check "file exists after install" has a.txt
check "image is valid after install" valid

fresh; create a.txt; create b.txt; create c.txt; install_journal
all_three() { has a.txt && has b.txt && has c.txt; }
check "three creates before one install keep all files" all_three
check "image is valid after three creates" valid

# Simulated crash: nbytes_used = 12320 cuts off the COMMIT record.
fresh; create lost.txt; set_used '\x20\x30\x00\x00'; install_journal
check "transaction without COMMIT is not applied" lacks lost.txt
check "image is valid after dropping it" valid

# nbytes_used = 24636 keeps transaction 1 and cuts the COMMIT of transaction 2.
fresh; create kept.txt; create lost.txt; set_used '\x3c\x60\x00\x00'; install_journal
only_first() { has kept.txt && lacks lost.txt; }
check "committed one is applied, unfinished one is not" only_first
check "image is valid after partial recovery" valid

fresh; create lost.txt; set_used '\x20\x30\x00\x00'; create next.txt; install_journal
only_next() { has next.txt && lacks lost.txt; }
check "create after a crash replaces the unfinished tail" only_next

fresh; for i in 1 2 3 4 5; do create "f$i"; done
check "sixth create is refused when the journal is full" refused f6
install_journal
check "create works again after install" create f6

fresh; create a.txt
check "duplicate name is refused" refused a.txt
check "28-character name is refused" refused abcdefghijklmnopqrstuvwxyz12
check "27-character name is accepted" create abcdefghijklmnopqrstuvwxyz1

fresh; ok=0
for i in $(seq 1 63); do create "file$i" || { install_journal; create "file$i"; } && ok=$((ok+1)); done
install_journal
filled() { [ "$ok" -eq 63 ] && has file63; }
check "all 63 free inodes can be used" filled
check "image is valid when full" valid
check "64th file is refused" refused file64

[ "$failed" -eq 0 ] && echo "All tests passed." || echo "Some tests failed."
exit "$failed"
