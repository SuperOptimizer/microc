# curl.sh: the curl tool of rootfs/mkcurl.sh against tests/ulibs/tls_server.c (HTTP and HTTPS with the test's own certificate
# authority) on this machine's loopback, and with NET=1 against public servers with the machine's authorities.
C=$D/linux-x64/curl/curl
[ -x $C ] || { echo "skip: no $C (rootfs/mkcurl.sh)"; exit 0; }
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
is() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }
X=$D/linux-x64/ext
$M --target=x86_64-linux-gnu -mno-glibc -I$X/include -o tls_server $U/tls_server.c -L$X/lib -lbearssl || { bad build-server; exit 0; }
mkdir -p www/dir; cp $U/data/plain.bin www/; echo index > www/dir/index.html
head -c 3000000 /dev/urandom > www/big.bin
HP=28481; SP=28443
./tls_server $HP - - www; ./tls_server $SP $U/data/tls-key.der $U/data/tls-cert.der www
# (at the end: the servers this run started, known by the file they run, and no others)
ME=$(pwd)/tls_server
stop_servers() { for d in /proc/[0-9]*; do [ "$(readlink $d/exe 2>/dev/null)" = "$ME" ] && kill ${d#/proc/}; done; }
trap stop_servers 0
sleep 1
CA=$U/data/tls-ca.pem
$C --version | grep -q 'x86_64-linux-mcc.*BearSSL' && ok version || bad version
$C -sS -o a.bin http://127.0.0.1:$HP/plain.bin && cmp -s a.bin www/plain.bin && ok http-get || bad http-get
$C -sS --cacert $CA -o b.bin https://localhost:$SP/big.bin && cmp -s b.bin www/big.bin && ok https-get || bad https-get
# verification: the wrong authority, the wrong name, and none at all (the default file is not this server's)
$C -sS --cacert $U/data/tls-other-ca.pem -o x https://localhost:$SP/plain.bin 2>err; is https-wrong-ca $? 60
$C -sS --cacert $CA -o x https://127.0.0.1:$SP/plain.bin 2>err; is https-wrong-name $? 60
$C -sS -o x https://localhost:$SP/plain.bin 2>err; case $? in 60|77) ok https-default-ca;; *) bad https-default-ca;; esac
$C -sSk -o k.bin https://localhost:$SP/plain.bin && cmp -s k.bin www/plain.bin && ok https-insecure || bad https-insecure
# a redirect: not followed without -L, followed with it
is redirect-code "$($C -sS --cacert $CA -o /dev/null -w '%{http_code}' https://localhost:$SP/dir)" 302
is redirect-follow "$($C -sSL --cacert $CA -w ' %{http_code} %{num_redirects}' https://localhost:$SP/dir | tr '\n' ' ')" "index  200 1"
# resume: the first megabyte by a range, the rest with -C -
$C -sS --cacert $CA -r 0-999999 -o r.bin https://localhost:$SP/big.bin && is range-size "$(wc -c < r.bin | tr -d ' ')" 1000000
$C -sS --cacert $CA -C - -o r.bin https://localhost:$SP/big.bin && cmp -s r.bin www/big.bin && ok resume || bad resume
is head "$($C -sSI http://127.0.0.1:$HP/plain.bin | grep -ci '^content-length')" 1
$C -sS -o x http://127.0.0.1:$HP/nothing -f 2>err; is fail-404 $? 22
$C -sS -O --output-dir . http://127.0.0.1:$HP/plain.bin && cmp -s plain.bin www/plain.bin && ok remote-name || bad remote-name
if [ -n "$NET" ]; then
    # the machine's authorities, as the image's /etc/ssl/certs/ca-certificates.crt is a copy of them
    $C -sSfL --max-time 120 -o z.tgz https://zlib.net/zlib-1.4.tar.gz &&
        is net-https "$(sha256sum < z.tgz | cut -c1-64)" 02dd159783677a749c04adbdd02b55b8a2bcc7e054f51b76b549199a916ad584
    $C -sSfL --max-time 120 -w '%{num_redirects}\n' -o zs.tgz https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz > nr &&
        is net-redirect "$(sha256sum < zs.tgz | cut -c1-64) $([ $(cat nr) -ge 1 ] && echo redirected)" "eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3 redirected"
    head -c 500000 zs.tgz > part.tgz
    $C -sSfL --max-time 120 -C - -o part.tgz https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz && cmp -s part.tgz zs.tgz && ok net-resume || bad net-resume
    $C -sS --max-time 60 -o x https://self-signed.badssl.com/ 2>err; is net-self-signed $? 60
    $C -sS --max-time 60 -o x https://wrong.host.badssl.com/ 2>err; is net-wrong-host $? 60
    $C -sS --max-time 60 -o x https://expired.badssl.com/ 2>err; is net-expired $? 60
fi
exit 0
