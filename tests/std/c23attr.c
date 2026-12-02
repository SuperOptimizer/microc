[[nodiscard]] int f(void) { return 0; }
int main(void) { [[maybe_unused]] int unused; return f(); }
