/* linked -Bsymbolic: its own hook is meant */
int hook(void) { return 3; }
int sym_call_hook(void) { return hook(); }
