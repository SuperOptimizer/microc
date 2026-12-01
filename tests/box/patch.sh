# patch: unified diffs made by our diff -u and written by hand: plain, moved (offset), with changed context (fuzz),
# a new file, a removed file, -R, -pN, a patch that is in already, one that does not fit, no newline at the end
seq 1 30 > a; sed 's/^7$/seven/; s/^20$/twenty/; /^25$/d' a > b
diff -u a b > ab.diff; echo "diff $?"
cp a w && patch w < ab.diff && cmp w b && echo plain
cp b w && patch -R w < ab.diff && cmp w a && echo reversed
(echo zero; echo zero2; cat a) > w && patch w < ab.diff && (echo zero; echo zero2; cat b) | cmp - w && echo moved
sed 's/^5$/five/' a > w && patch w < ab.diff; echo "fuzz $?"; sed -n 5,7p w
cp b w && patch -N w < ab.diff; echo "already $?"; cmp w b && echo untouched
seq 100 130 > w && patch w < ab.diff; echo "misfit $?"; ls w.rej && grep -c '^@@' w.rej
mkdir -p t/x/y && cp a t/x/y/f
cat > multi.diff <<'XEOF'
diff -u old/x/y/f new/x/y/f
--- old/x/y/f	2020-01-01 00:00:00
+++ new/x/y/f	2020-01-02 00:00:00
@@ -1,3 +1,4 @@
 1
+one and a half
 2
 3
@@ -28,3 +29,3 @@
 28
 29
-30
+thirty
\ No newline at end of file
diff -u /dev/null new/x/made
new file mode 100755
--- /dev/null
+++ new/x/made
@@ -0,0 +1,2 @@
+made
+here
diff -u old/x/gone /dev/null
--- old/x/gone
+++ /dev/null
@@ -1 +0,0 @@
-gone
XEOF
echo gone > t/x/gone
patch -d t -p1 -i ../multi.diff; echo "multi $?"
head -3 t/x/y/f; tail -c 10 t/x/y/f | od -c | head -2; cat t/x/made; stat -c %a t/x/made; ls t/x
patch -d t -p1 -R -s -i ../multi.diff; echo "back $?"; cmp t/x/y/f a && ls t/x && cat t/x/gone
cp a w && patch --dry-run w < ab.diff && cmp w a && echo dry
