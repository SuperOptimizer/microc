# pod.sh: the tools of a first hour on a machine just reached (rootfs/box/more.c, rootfs/box/sys.c): the terminal ones through a
# pseudo-terminal (this machine's python3, tests/tools/term.py), the others as they are.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
is() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }
PATH=$B; export PATH
E=$(printf '\033')
W=$(pwd)
# ---- file
printf '#!/bin/sh\necho hi\n' > script; printf 'plain text\n' > text; printf 'caf\303\251\n' > utf; printf 'a\r\nb\r\n' > crlf; : > empty
printf '{"a": 1}\n' > j.json; head -c 100 /dev/urandom > rnd; printf 'x\000y' > nul; mkdir dir; ln -s text link; ln -s nowhere dangling
echo data > d; gzip -k d; bzip2 -k d; xz -k d; zstd -qk d; zip -q d.zip d; tar -cf d.tar d
is file-kinds "$(file -b script text utf crlf empty dir link dangling d.gz d.bz2 d.xz d.zst d.zip d.tar nul | tr '\n' '|')" \
    "/bin/sh script, ASCII text executable|ASCII text|Unicode text, UTF-8 text|ASCII text, with CRLF line terminators|empty|directory|symbolic link to text|broken symbolic link to nowhere|gzip compressed data|bzip2 compressed data|XZ compressed data|Zstandard compressed data|Zip archive data|POSIX tar archive|data|"
is file-elf "$(file -b $D/mbox | cut -d, -f1-2)" "ELF 64-bit LSB executable, x86-64"
is file-elf-static "$(file -b $D/mbox | grep -c 'statically linked')" 1
is file-names "$(file text dir | tr -s ' ' | tr '\n' '|')" "text: ASCII text|dir: directory|"
is file-mime "$(file -bi text d.gz dir j.json | tr '\n' '|')" "text/plain|application/gzip|inode/directory|application/json|"
is file-follow "$(file -bL link)" "ASCII text"
is file-missing "$(file nothing-here 2>&1)" "nothing-here: cannot open (No such file or directory)"
# ---- time, mkfifo, sync, chown (to oneself: the numbers), tree counts
time -p sleep 0.2 2> err; is time "$? $(grep -c '^real 0\.[2-9]' err) $(grep -c '^user \|^sys ' err)" "0 1 2"
time sh -c 'exit 3' 2> err; is time-status $? 3
time -v true 2> err; is time-verbose "$(grep -c 'maximum resident' err)" 1
time nothing-such-program 2> err; is time-not-found $? 127
mkfifo ff && [ -p ff ] && ok mkfifo || bad mkfifo; mkfifo -m 600 ff2 && is mkfifo-mode "$(stat -c %a ff2)" 600
( echo through > ff & ) ; is fifo-works "$(cat ff)" through
sync && sync text && ok sync || bad sync
u=$(id -u); g=$(id -g); chown $u:$g text && chown $u text && chgrp $g text && chown -R $u:$g dir && chown :$g text && ok chown-self || bad chown-self
chown nobody-such-user text 2> err; is chown-unknown "$? $(grep -c 'no such user' err)" "1 1"
chown $u nothing-here 2> err; is chown-missing $? 1
chown -h $u:$g dangling && ok chown-link || bad chown-link
[ "$(id -un)" != "$u" ] && chown "$(id -un)" text && ok chown-by-name || echo "skip: chown by name"
# ---- processes (a program under a name nobody else on this machine has: killall must find these and no others)
Z=zzsleeper$$; cp $D/mbox $Z
./$Z sleep 300 & p=$!; sleep 0.2
is pidof "$(pidof $Z)" $p
pidof no-such-program-here; is pidof-none $? 1
is uptime "$(uptime | grep -c 'up .*load average: [0-9.]*, [0-9.]*, [0-9.]*')" 1
is uptime-since "$(uptime -s | grep -c '^20[0-9][0-9]-[01][0-9]-[0-3][0-9] ')" 1
is lscpu "$(lscpu | grep -c '^Architecture: *x86_64\|^CPU(s): *[1-9]\|^Model name: ')" 3
top -b -n 1 > top.out; is top-batch "$(grep -c '^top - \|^Tasks: \|^MiB Mem \| PID USER ' top.out) $(grep -c "^ *$p .* sleep 300" top.out)" "4 1"
is top-two-looks "$(top -b -n 2 -d 0.2 | grep -c '^top - ')" 2
is top-by-memory "$(top -b -n 1 -o %MEM | sed -n '7,9p' | awk '{print $5}' | sort -rn -c 2>&1 | wc -l | tr -d ' ')" 0
kill $p 2> /dev/null; wait 2> /dev/null
./$Z sleep 300 & ./$Z sleep 300 & sleep 0.2
killall $Z 2> err; r=$?; wait 2> /dev/null; is killall "$r $(pidof $Z | wc -w | tr -d ' ')" "0 0"
# (a name longer than the 15 characters the kernel keeps, and one of just 15)
for L in zzlongsleeper-name-$$ zz$$; do
    L=$(printf '%s' "${L}xxxxxxxxxxxxxxx" | cut -c1-$([ ${#L} -gt 15 ] && echo 24 || echo 15)); cp $D/mbox $L
    ./$L sleep 300 & p=$!; ./$L sleep 300 & sleep 0.2
    is "pidof-${#L}-characters" "$(pidof $L | wc -w | tr -d ' ') $(pgrep -x $L | wc -l | tr -d ' ') $(pgrep -x $(printf '%s' $L | cut -c1-14) | wc -l | tr -d ' ')" "2 2 0"
    killall $L 2> err; r=$?; wait 2> /dev/null; is "killall-${#L}-characters" "$r $(pidof $L | wc -w | tr -d ' ')" "0 0"
done
killall no-such-program-here 2> err; is killall-none "$? $(grep -c 'no process found' err)" "1 1"
./$Z sleep 300 & p=$!; sleep 0.2; killall -9 $Z; wait $p 2> /dev/null; is killall-signal $? 137
# ---- ps and free in the layouts of procps (what `ps aux | awk`, `ps -ef | grep`, `free -m | awk '/Mem:/'` are written for)
./$Z sleep 300 & p=$!; sleep 0.2; me=$(id -un)
is ps-aux-head "$(ps aux | head -1 | tr -s ' ')" "USER PID %CPU %MEM VSZ RSS TTY STAT START TIME COMMAND"
# (the state without the priority letters: a suite started at another niceness, zsh's `&` runs at 5, sleeps as SN)
is ps-aux-row "$(ps aux | awk -v p=$p '$2 == p { gsub(/[N<]/, "", $8); print $1, $8, $11, $12, $13 }')" "$me S ./$Z sleep 300"
is ps-ef-head "$(ps -ef | head -1 | tr -s ' ')" "UID PID PPID C STIME TTY TIME CMD"
is ps-ef-row "$(ps -ef | awk -v p=$p '$2 == p { print $1, $3, $8, $9, $10 }')" "$me $$ ./$Z sleep 300"
is ps-plain-head "$(ps | head -1 | tr -s ' ')" " PID TTY TIME CMD"
is ps-o "$(ps -p $p -o pid= -o ppid= -o comm= -o args= | tr -s ' ' | sed 's/^ //')" "$p $$ $(printf '%s' $Z | cut -c1-15) ./$Z sleep 300"
is ps-o-heads "$(ps -p $p -o pid,user:20=WHO -o etimes,stat | head -1 | tr -s ' ')" " PID WHO ELAPSED STAT"
is ps-no-headers "$(ps -e --no-headers -o pid,ppid | awk -v p=$p '$1 == p { print $2 }') $(ps -e --no-headers -o pid | head -1 | tr -d ' ')" "$$ 1"
is ps-user "$(ps -u $me -o pid= | grep -c "^ *$p\$") $(ps -U $(id -u) -o pid= | grep -c "^ *$p\$")" "1 1"
is ps-ppid "$(ps --ppid $$ -o pid= | grep -c "^ *$p\$")" 1
is ps-C "$(ps -C $(printf '%s' $Z | cut -c1-15) -o pid= | tr -d ' ')" $p
is ps-sort "$(ps -eo pid= --sort=-pid | sort -rn -c 2>&1 | wc -l | tr -d ' ') $(ps -eo rss=,pid= --sort=-rss | awk 'NR > 1 && $1 > last { bad = 1 } { last = $1 } END { print bad + 0 }')" "0 0"
ps -p 2147483600 > out 2>&1; is ps-nobody "$? $(wc -l < out | tr -d ' ')" "1 1"
ps -o nothing > out 2>&1; is ps-bad-field "$? $(grep -c 'unknown field' out)" "2 1"
# (/usr/bin/NAME is the applet NAME to mbox's shell: the machine's own goes by another name)
mkdir -p ref; ln -sf /usr/bin/ps ref/ps; ln -sf /usr/bin/free ref/free
if ref/ps --version 2>/dev/null | grep -q procps; then
    for o in "-p $p -o pid,ppid,pgid,sid,user,uid,vsz,tty,stat,s,stime,lstart,nlwp,ni,pri,comm,args" "-fp $p" "-p $p" "-p $p -o user:12,pid:9 -o comm:20=NAME -o args" "-p $p -o pid=,comm= -o args=" "-o pid,comm,tty,stat -p $p,$$ --sort=-pid" \
        "h -p $p -o pid,args"; do
        ps $o > our.ps 2>&1; ref/ps $o > ref.ps 2>&1; cmp -s our.ps ref.ps && ok "ps-as-procps $o" || { bad "ps-as-procps $o"; diff our.ps ref.ps | head -4; }
    done
    for o in "" -m -g -h "-h --si" -b -w -t "-m -t"; do
        # (the numbers move between two looks: the rows, the columns and the totals must be the same)
        free $o > our.free; ref/free $o > ref.free
        is "free-as-procps $o" "$(awk '{ print NF, $1, (NR == 1 ? $0 : ""), ($1 ~ /Mem|Swap/ ? $2 : "") }' our.free)" "$(awk '{ print NF, $1, (NR == 1 ? $0 : ""), ($1 ~ /Mem|Swap/ ? $2 : "") }' ref.free)"
    done
else
    echo "skip: ps and free beside procps (none on this machine)"
fi
is free-mem "$(free -m | awk '/^Mem:/ { print NF, ($2 > 0 && $2 >= $7 && $3 >= 0) }')" "7 1"
is free-human "$(free -h | awk '/^Mem:/ { print ($2 ~ /^[0-9.]+[KMGT]i$/) }')" 1
kill $p 2> /dev/null; wait 2> /dev/null
# ---- wget (curl under its name) and rsync (what is said)
rsync -a x y 2> err; is rsync-says "$? $(grep -c 'msync' err)" "127 2"
if [ -x $D/linux-x64/curl/curl ]; then
    PATH=$D/linux-x64/curl:$PATH
    mkdir www; seq 1 1000 > www/file.txt; echo index > www/index.html
    # (nc is the server: one answer on one port)
    serve() { ( { printf 'HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n' $(wc -c < $1); cat $1; } | nc -l -p $2 > /dev/null & ); sleep 0.4; }
    serve www/file.txt 28751; wget -q http://127.0.0.1:28751/file.txt && cmp -s file.txt www/file.txt && ok wget || bad wget
    serve www/file.txt 28752; wget -q -O out.txt http://127.0.0.1:28752/file.txt && cmp -s out.txt www/file.txt && ok wget-O || bad wget-O
    serve www/index.html 28753; is wget-stdout "$(wget -qO- http://127.0.0.1:28753/)" index
    serve www/file.txt 28754; wget -q -P dl "http://127.0.0.1:28754/file.txt?x=1" && cmp -s dl/file.txt www/file.txt && ok wget-P || bad wget-P
    serve www/index.html 28755; (mkdir ix && cd ix && wget -q http://127.0.0.1:28755/) && cmp -s ix/index.html www/index.html && ok wget-index-name || bad wget-index-name
    wget -q http://127.0.0.1:28756/nothing 2> err; [ $? != 0 ] && ok wget-nobody-there || bad wget-nobody-there
    wget --mirror http://127.0.0.1:28756/ 2> err; is wget-not-all "$? $(grep -c 'curl' err)" "1 1"
    if [ "$NET" = 1 ]; then
        wget -q -O page https://example.com/ && grep -q -i 'example domain' page && ok wget-https || bad wget-https
    fi
else
    echo "skip: wget (no curl: rootfs/mkcurl.sh)"
fi
PATH=$B; wget -q http://127.0.0.1:1/x 2> err; is wget-no-curl "$? $(grep -c 'curl is not on' err)" "127 1"
# ---- the network and the kernel
is ip-addr "$(ip addr show dev lo | grep -c '^[0-9]*: lo: <LOOPBACK.*UP.*> mtu [0-9]* state\|^    inet 127\.0\.0\.1/8 scope host lo\|^    link/loopback 00:00:00:00:00:00')" 3
is ip-short "$(ip a | grep -c '^[0-9]*: ')" "$(ls /sys/class/net | wc -l | tr -d ' ')"
is ip-brief "$(ip -br addr show lo | tr -s ' ' | cut -d' ' -f1-3)" "lo UNKNOWN 127.0.0.1/8"
is ip-4 "$(ip -4 addr show lo | grep -c inet6)" 0
is ip-link "$(ip link show lo | grep -c 'inet')" 0
ip addr show dev no-such-if0 2> err; is ip-no-device "$? $(grep -c 'does not exist' err)" "1 1"
ip addr add 10.9.9.9/24 dev lo 2> err; is ip-read-only "$? $(grep -c 'changes nothing' err)" "2 1"
if [ -x /usr/sbin/ip ] || [ -x /usr/bin/ip ]; then
    REFIP=$( [ -x /usr/sbin/ip ] && echo /usr/sbin/ip || echo /usr/bin/ip)
    is ip-route-as-iproute "$(ip route | sed 's/ proto [a-z]*//; s/ src [0-9.]*//; s/ *$//' | sort)" "$($REFIP -4 route | sed 's/ proto [a-z]*//; s/ src [0-9.]*//; s/ linkdown//; s/ *$//' | sort)"
    is ip-addresses-as-iproute "$(ip -4 -br addr | awk '{print $1, $3}' | sort)" "$($REFIP -4 -br addr | awk '{print $1, $3}' | sed 's/@[^ ]*//' | sort)"
fi
is ifconfig "$(ifconfig lo | grep -c '^lo: flags=.*LOOPBACK\|inet 127.0.0.1  netmask 255.0.0.0\|RX packets')" 3
is getent-passwd "$(getent passwd root | cut -d: -f1,3,4)" "root:0:0"
is getent-uid "$(getent passwd 0 | cut -d: -f1)" root
is getent-group "$(getent group 0 | cut -d: -f1,3)" "root:0"
getent passwd no-such-user-here; is getent-missing $? 2
is getent-hosts "$(getent hosts localhost | awk '{print $2}')" localhost
is getent-all "$([ $(getent passwd | wc -l) -ge 1 ] && echo some)" some
is mount-list "$(mount | grep -c ' on / type \| on /proc type proc ')" 2
mount /dev/nothing /nowhere 2> err; is mount-no-type "$? $(grep -c 'of what type' err)" "2 1"
umount /nowhere/at/all 2> err; is umount-missing $? 1
dmesg > dm.out 2> err; s=$?; { [ $s = 0 ] && [ -s dm.out ]; } || { [ $s = 1 ] && grep -q 'cannot be read' err; } && ok dmesg || bad "dmesg: status $s"
# nc: a listener and a caller on the loopback, both ways; a port where nobody listens
( echo "from the listener" | nc -l -p 28731 > heard ) & sleep 0.5
echo "from the caller" | nc -w 2 127.0.0.1 28731 > answer; wait
is nc "$(cat heard) / $(cat answer)" "from the caller / from the listener"
nc -z -w 2 127.0.0.1 28732; is nc-nobody $? 1
( nc -l 28733 > /dev/null & ) ; sleep 0.5; nc -zv 127.0.0.1 28733 2> err; is nc-scan "$? $(grep -c connected err)" "0 1"
( nc -u -l -p 28734 > heard.udp & echo $! > udp.pid ) ; sleep 0.5; echo datagram | nc -u -w 1 127.0.0.1 28734; sleep 0.3; kill $(cat udp.pid) 2> /dev/null
is nc-udp "$(cat heard.udp)" datagram
head -c 3000000 /dev/urandom > blob; ( nc -l -p 28735 > blob.got & ) ; sleep 0.5; nc -w 2 127.0.0.1 28735 < blob; sleep 0.5; cmp -s blob blob.got && ok nc-binary || bad nc-binary
# ping: the loopback answers (when this user may open an ICMP socket: said when not)
ping -c 2 -i 0.2 127.0.0.1 > ping.out 2> err; s=$?
if grep -q 'no socket for ICMP' err; then echo "skip: ping (this user may not open an ICMP socket)"; else
    is ping "$s $(grep -c 'bytes from 127.0.0.1: icmp_seq=[12] time=' ping.out) $(grep -c '2 packets transmitted, 2 received, 0% packet loss' ping.out)" "0 2 1"
    ping -c 1 -W 1 192.0.2.1 > ping.out 2>&1; is ping-no-answer "$? $(grep -c '1 packets transmitted, 0 received, 100% packet loss' ping.out)" "1 1"
    ping -c 1 localhost > ping.out 2>&1; is ping-by-name "$? $(grep -c '^PING localhost (' ping.out)" "0 1"
fi
ping -c 1 no-such-host.invalid > ping.out 2>&1; is ping-unknown-name $? 2
# ---- the terminal
PY=/usr/bin/python3
[ -x $PY ] || { echo "skip: the terminal tools (no $PY for a pseudo-terminal)"; exit 0; }
T() { r=$1; c=$2; k=$3; shift 3; $PY $S/term.py $r $c "$k" "$@" > out 2>&1; }
T 30 100 '' sh -c 'stty size; stty -a | head -1; tty; tput cols; tput lines'
is stty-size "$(tr -d '\r' < out | sed -n '1p;4p;5p' | tr '\n' ' ')" "30 100 100 30 "
is stty-all "$(grep -c 'rows 30; columns 100;' out) $(grep -c '^/dev/pts/[0-9]' out)" "1 1"
T 30 100 '' sh -c 'stty -echo; stty -a | grep -c -e "-echo "; stty echo; stty -a | grep -c " echo "; stty raw; stty -a | grep -c -e "-icanon"; stty sane; stty -a | grep -c "[^-]icanon"'
is stty-flags "$(tr -d '\r' < out | head -4 | tr '\n' ' ')" "1 1 1 1 "
T 30 100 '' sh -c 's=$(stty -g); stty -echo -icanon min 5; stty $s; stty -a | grep -c "[^-]icanon"; stty rows 40 cols 120; stty size; stty intr ^X; stty -a | grep -c "intr = ^X"'
is stty-save-restore "$(tr -d '\r' < out | head -3 | tr '\n' ' ')" "1 40 120 1 "
T 30 100 '' sh -c 'stty bogus-setting; echo "st $?"'; is stty-unknown "$(grep -c 'st 1' out)" 1
is stty-not-a-terminal "$(stty < /dev/null 2>&1 | grep -c 'not a terminal')" 1
is tty-not "$(tty < /dev/null | tr '\n' ' '; tty -s < /dev/null; echo $?)" "not a tty 1"
T 10 40 '' sh -c 'clear; printf "[%s|%s|%s|%s]" "$(tput bold)" "$(tput setaf 1)" "$(tput sgr0)" "$(tput cup 2 5)"'
is clear-tput "$(grep -c "${E}\[H${E}\[2J" out) $(grep -c "\[${E}\[1m|${E}\[31m|${E}\[m|${E}\[3;6H\]" out)" "1 1"
is tput-numbers "$(TERM=xterm-256color tput colors) $(TERM=dumb tput colors) $(tput nothing-such 2>/dev/null; echo $?)" "256 -1 4"
T 10 60 '' watch -n 0.3 -t sh -c 'date +%s%N > /dev/null; echo tick'
is watch "$([ $(grep -c tick out) -ge 3 ] && echo ticks) $(tail -1 out)" "ticks EXIT killed"
T 12 80 'M|q' top -d 0.3; is top-screen "$(grep -c 'PID USER' out | tr 2-9 yyyyyyyy) $(tail -1 out)" "y EXIT 0"
T 12 80 '' sh -c 'top -n 1 > /dev/null; stty -a | grep -c "[^-]icanon"'; is top-leaves-terminal "$(tr -d '\r' < out | head -1)" 1
T 10 40 'q' sh -c 'seq 1 100 | more'; is more-is-less "$(grep -c "^9${E}" out) $(tail -1 out)" "1 EXIT 0"
T 10 40 '' reset; is reset "$(grep -c "${E}c" out) $(tail -1 out)" "1 EXIT 0"

# ---- tail -f and -F: what is added is shown; -F goes on with the file that takes the name; --pid ends it
mkdir tf; seq 1 3 > tf/log
(timeout 6 tail -f tf/log > tf/f.out 2>/dev/null &); (timeout 6 tail -F tf/log > tf/F.out 2> tf/F.err &); (timeout 6 tail -n 0 -f tf/log > tf/f0.out &)
sleep 1; echo four >> tf/log; sleep 1.2; mv tf/log tf/log.1; echo fresh > tf/log; sleep 1.5; echo old-goes-on >> tf/log.1; echo five >> tf/log; sleep 1.5
is tail-f "$(tr '\n' ' ' < tf/f.out)" "1 2 3 four old-goes-on "
is tail-F "$(tr '\n' ' ' < tf/F.out) $(grep -c 'replaced' tf/F.err)" "1 2 3 four fresh five  1"
is tail-f-from-now "$(head -1 tf/f0.out)" "four"
p=$(sh -c 'sleep 1 > /dev/null 2>&1 & echo $!'); s0=$(date +%s); timeout 8 tail -f --pid=$p tf/log > /dev/null; is tail-pid "$? $([ $(($(date +%s) - s0)) -le 4 ] && echo soon)" "0 soon"
(sleep 0.5; echo late > tf/later) & is tail-F-waits-for-the-file "$(timeout 3 tail -F tf/later 2>/dev/null)" late
is tail-f-two "$( (sleep 0.6; echo x >> tf/a; sleep 0.3; echo y >> tf/b) & : > tf/a; : > tf/b; timeout 2.5 tail -f tf/a tf/b | tr '\n' ' ')" "==> tf/a <==  ==> tf/b <==  ==> tf/a <== x  ==> tf/b <== y "
exit 0
