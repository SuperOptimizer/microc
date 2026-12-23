/* mkfw.c DIR: firmware of the right shape for nvrm's made-up card, with noise in it (nvrm/tests/fakefw.h) */
#include "../../../nvrm/tests/fakefw.h"
int main(int argc, char **argv) { return argc != 2 || firmware(argv[1], "570.190"); }
