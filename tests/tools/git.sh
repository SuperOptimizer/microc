# git.sh: the git of rootfs/mkgit.sh, run from where it was built (GIT_EXEC_PATH), with only mbox's tools beside it: a
# repository's daily work, a clone and push between two of them, the ssh transport through Dropbear's client against
# a Dropbear server on this machine's loopback (rootfs/mkssh.sh; skipped without it), and with NET=1 HTTPS to a public server.
G=$D/linux-x64/git
[ -x $G/usr/bin/git ] || { echo "skip: no $G (rootfs/mkgit.sh)"; exit 0; }
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
is() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }
W=$(pwd)
mkdir home; HOME=$W/home
GIT_EXEC_PATH=$G/usr/libexec/git-core; GIT_TEMPLATE_DIR=$G/usr/share/git-core/templates; GIT_CONFIG_SYSTEM=$G/etc/gitconfig
PATH=$G/usr/bin:$D/bin
export HOME GIT_EXEC_PATH GIT_TEMPLATE_DIR GIT_CONFIG_SYSTEM PATH
is version "$(git --version)" "git version ${GIT_VERSION:-2.56.1}"
git config --global user.name Tester && git config --global user.email tester@example.com && git config --global init.defaultBranch main
is system-config "$(git config --system ssh.variant) $(git config --system core.sshCommand)" "ssh /usr/libexec/git-core/git-ssh"
git init -q a && cd a || { bad init; exit 0; }
seq 1 200 > nums; echo one > f; mkdir d; echo two > d/g; ln -s f link
git add . && git commit -q -m first && ok commit || bad commit
is log "$(git log --format=%s)" first
is ls-files "$(git ls-files | tr '\n' ' ')" "d/g f link nums "
sed 's/^100$/hundred/' nums > n2 && mv n2 nums; echo three >> f; echo new > untracked
is status "$(git status --porcelain | tr '\n' ,)" " M f, M nums,?? untracked,"
is diff "$(git diff --stat | tail -1)" " 2 files changed, 2 insertions(+), 1 deletion(-)"
is diff-text "$(git diff nums | grep '^[-+][^-+]' | tr '\n' ,)" "-100,+hundred,"
git commit -q -a -m second && is log2 "$(git rev-list --count HEAD)" 2
git checkout -q -b side HEAD~1 && echo side > s && git add s && git commit -q -m side && git checkout -q main &&
    git merge -q -m merged side && is merge "$(git log --format=%p -1 | wc -w | tr -d ' ') $(cat s)" "2 side"
# at a terminal git pages through mbox's less, in colour (this machine's python3 makes the terminal)
if [ -x /usr/bin/python3 ]; then
    unset LESS
    /usr/bin/python3 $S/term.py 10 60 'q' git log > ../paged 2>&1
    is pager-colour "$(grep "$(printf '\033')\[33mcommit" ../paged | wc -l | tr -dc 1-9 | cut -c1 | tr 1-9 yyyyyyyyy) $(tail -1 ../paged)" "y EXIT 0"
    /usr/bin/python3 $S/term.py 30 60 '' git log --oneline > ../paged 2>&1
    is pager-short-not-paged "$(grep -c 1049 ../paged) $(grep -c merged ../paged) $(tail -1 ../paged)" "0 1 EXIT 0"
fi
git tag -a -m v1 v1 && is tag "$(git describe)" v1
git stash list > /dev/null && echo dirty >> f && git stash -q && is stash "$(git status --porcelain | grep -c ' M')" 0
git stash pop -q && git checkout -q f
is fsck "$(git fsck 2>&1 | grep -c -i 'error\|missing')" 0
git gc -q && is gc "$(git count-objects | cut -d' ' -f1)" 0
is blame "$(git blame -s nums | sed -n 100p | cut -d' ' -f2-)" "100) hundred"
is grep "$(git grep -c hundred)" nums:1
is archive "$(git archive --format=tar HEAD | tar -tf - | grep -c .)" 6
is show "$(git show --format=%s --stat HEAD~1 | head -1)" second
cd $W
# a bare repository, a clone of it over file://, a fetch and a push
git clone -q --bare a b.git && git clone -q file://$W/b.git c && is clone "$(git -C c rev-list --count HEAD)" 4
(cd a && echo more >> f && git commit -q -a -m third && git push -q $W/b.git main) && ok push || bad push
(cd c && git fetch -q && is fetch "$(git rev-list --count origin/main)" 5 && git pull -q --ff-only && is pull "$(tail -1 f)" more)
(cd c && git format-patch -q -1 -o $W/p && cd $W/a && git reset -q --hard HEAD~1 && git am -q $W/p/*.patch && is am "$(git log --format=%s -1)" third)
# a submodule (git-submodule is a shell script: run by this shell)
(cd c && git -c protocol.file.allow=always submodule --quiet add $W/b.git sub && git commit -q -m sub && is submodule "$(git submodule status | cut -c42-45)" " sub")
# ssh: a Dropbear server of ours on the loopback, with a host key and an authorized key made here; the far side finds
# git-upload-pack and git-receive-pack on the PATH the server passes on (-e)
DB=$D/linux-x64/ssh/dropbearmulti
. $S/sshd.inc
if sshd_start 28522; then
    # (git-ssh is what /etc/gitconfig names in the image; here it is named by its place in the build, with -y for the new host)
    GIT_SSH_COMMAND="$GIT_EXEC_PATH/git-ssh -y"; export GIT_SSH_COMMAND
    git clone -q ssh://$me@127.0.0.1:$SSHD_PORT$W/b.git viassh < /dev/null 2> ssh.err && is ssh-clone "$(git -C viassh rev-list --count HEAD)" 5 || { bad ssh-clone; head -5 ssh.err sshd/log; }
    is ssh-no-sendenv-noise "$(grep -c SendEnv ssh.err)" 0
    (cd viassh && echo ssh >> f && git commit -q -a -m viassh && git push -q origin main < /dev/null 2> ../push.err) &&
        is ssh-push "$(git -C b.git log --format=%s -1)" viassh || { bad ssh-push; head -5 push.err; }
    (cd c && git fetch -q $me@127.0.0.1:$W/b.git 2> ../noport.err < /dev/null; :)   # (scp-like address, port 22: only that it is refused or served, not hung)
    sshd_stop
fi
if [ -n "$NET" ]; then
    git clone -q https://github.com/octocat/Hello-World.git hw 2> net.err && is net-https-clone "$(git -C hw rev-list --count HEAD)" 3 || { bad net-https-clone; head -3 net.err; }
    git -C hw fetch -q origin && ok net-https-fetch || bad net-https-fetch
    is net-ls-remote "$(git ls-remote https://github.com/octocat/Hello-World.git HEAD | cut -c1-7)" 7fd1a60
    git clone -q --depth 1 https://github.com/git/git.git gitsrc 2> net2.err && [ -f gitsrc/git.c ] && is net-shallow "$(git -C gitsrc rev-list --count HEAD)" 1 || { bad net-shallow; head -3 net2.err; }
    git -c http.sslCAInfo=$U/data/tls-other-ca.pem ls-remote https://github.com/octocat/Hello-World.git > /dev/null 2> ca.err; is net-wrong-ca $? 128
fi
exit 0
