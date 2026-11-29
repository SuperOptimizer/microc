cd "$W"
# make: old-fashioned suffix rules (.a.b: is %.b: %.a, .a: is %: %.a), .SUFFIXES appends / clears (src/make.c)
printf 'one\n' > x.in; printf 'two\n' > y.in; printf 'three\n' > z.src
cat > Makefile <<'M'
.SUFFIXES: .in .out .src
all: x.out y.out z
.in.out:
	@echo "suffix $< -> $@"; tr a-z A-Z < $< > $@
.src:
	@echo "single $< -> $@"; cp $< $@
M
make; echo "make $?"; cat x.out y.out z
make x.out
cat > M2 <<'M'
.SUFFIXES:
.in.out:
	cp $< $@
M
rm -f x.out; make -f M2 x.out 2>&1 | sed 's/^make: //'; echo "cleared $?"
cat > M3 <<'M'
.c.o:
	@echo "default .c.o $<"
M
printf 'int x;\n' > k.c; make -f M3 k.o
