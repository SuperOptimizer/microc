# less.sh: mbox's less at a terminal: a pseudo-terminal made by this machine's python3 (tests/tools/term.py types the
# keys and prints what came to the screen). Without python3: skipped.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
is() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }
has() { if grep -q -e "$2" out; then ok $1; else bad "$1: no '$2' on the screen"; cat -v out | head -5; fi; }
hasnt() { if grep -q -e "$2" out; then bad "$1: '$2' on the screen"; else ok $1; fi; }
PY=/usr/bin/python3
[ -x $PY ] || { echo "skip: less (no $PY for a pseudo-terminal)"; exit 0; }
PATH=$B; export PATH
unset LESS
E=$(printf '\033')
# T ROWS COLS KEYS COMMAND...: the screen to `out`, a new line where the cursor went to the top
T() {
    r=$1; c=$2; k=$3; shift 3
    $PY $S/term.py $r $c "$k" "$@" 2>&1 | sed "s/$E\[H/\\
/g" > out
}
seq 1 200 > n200; printf 'one\ntwo\n' > short
printf 'plain\n\033[31mred\033[m and \033[1;32mgreen\033[m\nneedle in hay, Needle again\n' > colour
{ seq 1 30; echo "the needle is here"; seq 32 60; echo "another NEEDLE"; seq 62 90; } > hay
awk 'BEGIN { for (i = 0; i < 30; i++) { s = ""; for (j = 0; j < 30; j++) s = s "w" i "_" j " "; print s } }' > longl

# without a terminal: the input as it is
is not-a-terminal "$(less n200 | wc -l) $(seq 1 5 | less | tr '\n' ' ')" "200 1 2 3 4 5 "
# at one: the first screen, the name, q
T 10 40 'q' less n200
has first-screen "^9$E"; hasnt first-screen-only "^10$E"; has file-name "n200"; has alternate-screen "1049h"; is quit "$(tail -1 out)" "EXIT 0"
T 10 40 ' |q' less n200; has space-pages "^18$E"
T 10 40 ' | |b|q' less n200; is b-pages-back "$(grep -c "^10$E" out)" 2
T 10 40 'j|j|k|q' less n200; has j-one-line "^11$E"
T 10 40 'd|q' less n200; has d-half-screen "^13$E"; hasnt d-half-screen-only "^14$E"
T 10 40 'G|q' less n200; has G-end "^200$E"; has end-prompt "(END)"; has G-fills-screen "^192$E"
T 10 40 'G|g|q' less n200; is g-start "$(grep -c "^1$E" out)" 2
T 10 40 '50g|q' less n200; has line-number-g "^58$E"; hasnt line-number-g-top "^49$E"
T 10 40 'q' less +G n200; has plus-G "^200$E"
T 10 40 'q' less +100 n200; has plus-line "^108$E"
T 10 40 'q' less '+/^77' n200; has plus-pattern "^${E}\[7m77"
# a pipe: the keys are the terminal's
T 10 40 'G|q' sh -c 'seq 1 300 | less'; has pipe-end "^300$E"; is pipe-quit "$(tail -1 out)" "EXIT 0"
T 10 40 'q' sh -c 'seq 1 100000000 | less; echo left'; has pipe-not-read-whole "left"
# -F: what fits is printed and less is gone; what does not is paged
T 10 40 '' less -F short; is F-short "$(tr -d '\r' < out | tr '\n' ' ')" "one two  EXIT 0 "
T 10 40 'q' less -F n200; has F-long-pages "1049h"
T 10 40 '' sh -c 'LESS=FRX less short'; is LESS-env "$(tr -d '\r' < out | tr '\n' ' ')" "one two  EXIT 0 "
T 10 40 'q' sh -c 'LESS=FRX less n200'; hasnt X-no-alternate-screen "1049"; has X-pages "^9$E"
T 10 40 'q' less -FRX -x4 -j 5 --mouse --use-color n200; hasnt other-options-taken "usage"
# -R: colours go through; without it they are shown
T 10 40 'q' less -R colour; has R-colour "^${E}\[31mred"; hasnt R-not-shown '\^\['
T 10 40 'q' less colour; has no-R-shown '^\^\[\[31mred'
T 10 40 'q' less -N n200; has N-numbers "^      9 9$E"
# long lines fold, or with -S are cut and the arrows move sideways
T 10 40 'q' less longl; has fold "w0_29"; hasnt fold-screen "^w4_0 "
T 10 40 'q' less -S longl; hasnt S-cuts "w0_29"; has S-lines "^w8_0 "
T 10 40 '\x1b[C|q' less -S longl; has S-right "w0_6 "
T 10 40 '-S|q' less longl; has S-switched "^w8_0 "
# searching: forward, again, back, case, not there
T 10 40 '/needle\r|q' less hay; has search "^the ${E}\[7mneedle"; hasnt search-case "${E}\[7mNEEDLE"
T 10 40 '/needle\r|n|q' less hay; has search-again "Pattern not found"
T 10 40 '/needle\r|n|q' less -i hay; has search-i "^another ${E}\[7mNEEDLE"
T 10 40 '/Needle\r|q' less -i hay; has search-i-capital "Pattern not found"
T 10 40 '/needle\r|q' less -I colour; is search-I-all "$(grep -o "${E}\[7m[Nn]eedle" out | wc -l)" 2
T 10 40 'G|?needle\r|q' less hay; has search-back "^the ${E}\[7mneedle"
T 10 40 '/^8[0-9]$\r|n|N|q' less hay; has search-regex "^${E}\[7m81"
T 10 40 '/(\r|q' less hay; has bad-pattern "Bad pattern"
T 10 40 '/red\r|q' less -R colour; has search-in-colour "${E}\[7mred"
# several files; one that is not there
T 10 40 ':n|:p|q' less short n200; has next-file "^9$E"; has next-prompt "Next: n200"
T 10 40 'q' less nothing-here short; has missing-file "nothing-here"
T 10 40 '' less nothing-here; is missing-only "$(tail -1 out)" "EXIT 1"
# a file that grows
( sleep 2; echo grown >> grow ) & seq 1 5 > grow
T 10 40 'F|\x03|q' less grow; has follow "Waiting for data"
wait
# the terminal is as it was
if [ -x /usr/bin/stty ]; then
    T 10 40 'q' sh -c '/usr/bin/stty -a > before; less n200; /usr/bin/stty -a > after'; cmp -s before after && [ -s before ] && ok terminal-restored || bad terminal-restored
fi
exit 0
