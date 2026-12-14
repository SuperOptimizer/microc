# kill (the applet: env kill; the shell has its own builtin), gzip -t, less and view without a terminal (rootfs/box/procs.c, rootfs/box/gzip.c, rootfs/box/less.c, rootfs/box/vi.c)
env kill -l 9; env kill -l 143
sleep 30 & p=$!
env kill -s TERM $p; wait $p; echo "TERM: $?"
sleep 30 & p=$!
env kill -9 $p; wait $p; echo "KILL: $?"
env kill 99999999; echo "no such process: $?"
env kill -FOO 1; echo "bad signal: $?"
printf 'one\ntwo\n' > a
gzip -k a && gzip -t a.gz && echo "test ok $?" && ls a a.gz
printf 'not gzip' > b.gz; gzip -t b.gz; echo "test bad: $?"
gzip -x a.gz; echo "unknown option: $?"; ls a.gz
printf 'x\ny\n' | less | wc -l
view a | wc -l
