cd "$W"
# md5sum (RFC 1321 test vectors), du, df, timeout, flock, nice, ps, pgrep, and the shell's signal traps
printf '' > e; printf 'abc' > a; printf 'message digest' > m; printf '12345678901234567890123456789012345678901234567890123456789012345678901234567890' > l
md5sum e a m l
printf abc | md5sum
mkdir -p d/s; printf 'hello\n' > d/f; printf '0123456789' > d/s/g; ln d/f d/h
du -sb d; du -b d | sort; du -b --apparent-size d/f; du -bc d/f d/s/g
du -s d | awk '{ print ($1 > 0), $2 }'; du -sh d | awk '{ print ($1 ~ /^[0-9.]+[KMG]?$/), $2 }'
df -B1G --output=avail . | awk 'NR == 1 { print $1 } NR == 2 { print ($1 ~ /^[0-9]+$/) }'
df -h . | awk 'NR == 1 { print $1, $2, $6, $7 } NR == 2 { print NF }'
df -P . | awk 'NR == 1 { print $2, $5 }'
timeout 0.2 sleep 5; echo "timeout $?"
timeout -k 0.2 0.2 sh -c 'trap "" TERM; sleep 5'; echo "timeout -k $?"
timeout -s KILL 0.2 sleep 5; echo "timeout -s KILL $?"
timeout 5 sh -c 'exit 7'; echo "timeout pass $?"
timeout 1m true; echo "timeout 1m $?"
flock -x lk sh -c 'echo in lock'; echo "flock $?"
flock lk -c 'echo c form'; echo "flock -c $?"
flock -s . true; echo "flock dir $?"
flock lk sleep 1 &
sleep 0.3
flock -x -w 0.2 -E 75 lk true; echo "flock -w busy $?"
flock -n -E 76 lk true; echo "flock -n busy $?"
flock -s -w 5 lk true; echo "flock -w waited $?"
(exec 9> lk2; flock -x 9; echo "fd locked $?"; flock -n -E 77 lk2 true; echo "fd held $?"; flock -u 9; flock -n lk2 true; echo "fd unlocked $?")
# (relative to the niceness the test itself is run with: under "nice make" or a job scheduler it is not 0)
b=$(nice); echo $((b - b)); echo $(($(nice -n 5 nice) - b)); nice -n 3 sh -c 'exit 4'; echo "nice $?"
sleep 30 &
p=$!
sleep 0.3
ps -o pid= -p $p | awk -v p=$p '{ print ($1 == p) }'
ps -o pid,etime,comm -p $p | awk -v p=$p 'NR == 1 { print } NR == 2 { print ($1 == p), ($2 ~ /^[0-9][0-9]:[0-9][0-9]$/), $3 }'
ps -eo pid,etime,comm | awk -v p=$p '$1 == p { print "in -e:", $3 }'
ps -eo pid= -o comm= | awk -v p=$p '$1 == p { print "no header:", $2 }'
pgrep -x sleep | awk -v p=$p '$1 == p { print "pgrep -x" }'
pgrep -x slee; echo "pgrep -x part $?"
pgrep -f 'rootfs/tests/box/sys[.]sh' | awk -v p=$$ '$1 == p { print "pgrep -f" }'
pgrep -l -x sleep | awk -v p=$p '$1 == p { print "pgrep -l:", $2 }'
pgrep -f 'pgrep -f nomatch'; echo "pgrep self $?"
kill $p
wait $p; echo "wait $?"
sh -c 'trap "" TERM; kill -TERM $$; echo ignored'
sh -c 'trap "echo caught; exit 3" TERM; kill $$; echo no'; echo "trap $?"
sh -c 'trap "echo bye" EXIT; trap "exit 5" INT; kill -s INT $$; echo no'; echo "trap exit $?"
sh -c 'trap "echo usr1" USR1; sleep 5 & q=$!; (sleep 0.2; kill -USR1 $$) & wait $q; echo "wait $?"; kill $q'
sh -c 'trap "echo parent" TERM; (trap; kill -TERM $$; sleep 0.1); echo after'
sh -c 'trap "echo t" HUP; trap HUP; kill -HUP $$; echo no'; echo "trap reset $?"
printf 'echo ran\ntouch nx\n' > n1; sh -n n1; echo "sh -n $? $(ls nx 2>/dev/null)"
printf 'if true; then echo x\n' > n2; sh -n n2 2>/dev/null; echo "sh -n bad $?"
# setsid / nohup: a new session (its id is its own pid), SIGHUP ignored, no terminal here so no nohup.out
setsid -w sh -c 'ps -o pid= -o sid= -p $$' | awk '{ print "setsid own session", ($1 == $2) }'
setsid -w sh -c 'exit 6'; echo "setsid -w $?"
setsid sh -c 'echo $$ > ss.pid; sleep 0.2'; echo "setsid $?"; sleep 0.5; [ -s ss.pid ] && echo "setsid ran"
nohup sh -c 'kill -HUP $$; echo "nohup survived"'; echo "nohup $?"; ls nohup.out 2>/dev/null
setsid -f nohup sh -c 'sleep 0.2; echo detached > det.out' > /dev/null 2>&1; sleep 0.6; cat det.out
# pkill / pgrep -P alone (run_suite's lock cleanup: pkill -P $LP), lslocks, od -t f/d/u/x
sh -c 'sleep 30 & sleep 30 & wait' &
lp=$!
sleep 0.3
pgrep -P $lp | wc -l
pkill -P $lp; echo "pkill -P $?"
wait $lp; echo "parent after $?"
pgrep -P $lp; echo "pgrep none $?"
sleep 30 &
q=$!
sleep 0.2
pkill -KILL -x sleep -P $$; echo "pkill -KILL $?"
wait $q; echo "killed $?"
pkill -x no-such-proc; echo "pkill none $?"
flock -x lk3 sleep 2 &
sleep 0.3
lslocks -n -o PID,MODE,PATH | awk -v f="$W/lk3" '$3 == f { print "lslocks", $2 }'
lslocks -o pid,type | head -1
wait
printf '\000\000\240\077\315\314\314\075\000\000\200\177' | od -An -tf4
printf '\377\001\200\000' | od -An -td1 -tu1 -tx1
printf 'abcdefgh' | od -t d2 -t x4 -A d
printf 'abcdefghabcdefghabcdefghabcdefgh' | od -tx1; printf 'ab\n\001 ' | od -a -b; printf 'hello' | od -c -N 3 -j 1 -Ax
