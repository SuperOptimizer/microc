/* error: call of 'deref' is not a constant expression */
/* note: a read through a null pointer; in deref */
constexpr int deref(const int *p) { return *p; }
static_assert(deref(nullptr));
