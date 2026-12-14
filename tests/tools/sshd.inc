# sshd.inc: for the tests that need an ssh server: sshd_start PORT starts a Dropbear server of ours (rootfs/mkssh.sh) on this
# machine's loopback, with a host key and an authorized key made on the spot, and puts `ssh` (Dropbear's client, with
# that key as $HOME/.ssh/id_dropbear) first on PATH; the far side's commands see the PATH of the test (-e). $me is the
# user to log in as. Dropbear takes authorized keys only from a directory that, with every directory above it, nobody
# else can write: one made under XDG_RUNTIME_DIR, removed by sshd_stop. Without the server or such a place: skipped.
sshd_start() {
    DB=$D/linux-x64/ssh/dropbearmulti
    [ -x $DB ] && [ -z "$NOSSH" ] || { echo "skip: ssh (no $DB: rootfs/mkssh.sh)"; return 1; }
    [ -n "$XDG_RUNTIME_DIR" ] && [ -d "$XDG_RUNTIME_DIR" ] || { echo "skip: ssh (no XDG_RUNTIME_DIR for the server's keys)"; return 1; }
    SSHD_PORT=$1; SSHD_W=$(pwd)
    SSHD_DIR=$(mktemp -d $XDG_RUNTIME_DIR/mcc-sshd-XXXXXX) || return 1
    mkdir -p sshbin $HOME/.ssh
    for n in ssh dbclient dropbear dropbearkey; do ln -s $DB sshbin/$n; done
    PATH=$SSHD_W/sshbin:$PATH
    dropbearkey -t ed25519 -f $SSHD_DIR/host > /dev/null 2>&1
    dropbearkey -t ed25519 -f $HOME/.ssh/id_dropbear 2>/dev/null | grep '^ssh-ed25519 ' > $SSHD_DIR/authorized_keys
    chmod 700 $HOME/.ssh; chmod 600 $SSHD_DIR/authorized_keys
    dropbear -e -s -E -F -r $SSHD_DIR/host -D $SSHD_DIR -p 127.0.0.1:$SSHD_PORT -P $SSHD_DIR/pid 2> sshd.log &
    SSHD_PID=$!
    trap sshd_stop 0
    sleep 1
    me=$(id -un)
    return 0
}
sshd_stop() {
    [ -n "$SSHD_PID" ] || return 0
    kill $SSHD_PID 2>/dev/null
    rm -f $SSHD_DIR/host $SSHD_DIR/host.pub $SSHD_DIR/authorized_keys $SSHD_DIR/pid
    rmdir $SSHD_DIR
    SSHD_PID=
}
