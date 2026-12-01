# install, comm, cd by the logical path, awk's \ddd in an expression, diff -r over empty directories
mkdir -p src && echo one > src/a && echo two > src/b
install -d -m 750 d1/d2/d3 && stat -c '%a' d1/d2/d3
install -m 644 src/a src/b d1 && stat -c '%a %n' d1/a d1/b
install -D -m 600 src/a x/y/z && stat -c '%a' x/y/z && cat x/y/z
install src/a prog && stat -c '%a' prog
install -t d1/d2 src/b && cat d1/d2/b
printf 'a\nb\nd\n' > c1; printf 'b\nc\nd\n' > c2
comm c1 c2 | tr '\t' '>'
comm -23 c1 c2; comm -12 c1 c2; comm -3 c1 c2 | tr '\t' '>'
mkdir -p real/sub && ln -s real link
(cd link/sub && echo "${PWD#$W/}" && pwd | sed "s|$W/||" && pwd -P | sed "s|$W/||" && cd .. && echo "${PWD#$W/}" && cd -P sub && echo "${PWD#$W/}")
(cd link && cd ../real/sub && echo "${PWD#$W/}" && cd - > /dev/null && echo "${PWD#$W/} ${OLDPWD#$W/}")
printf 'x\033[31my.z\n' | awk '{ print match($0, /\033\[[0-9;]*m/), RSTART, RLENGTH; print match($0, /y\056z/) }'
mkdir -p t1/e t1/f/g t2/e t2/f/g && echo s > t1/f/g/h && echo s > t2/f/g/h
diff -r t1 t2; echo "diff $?"
mkdir t2/only; diff -r t1 t2 > o; echo "diff $?"; cat o
