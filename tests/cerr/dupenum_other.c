// error: redeclaration of 'X'
enum e1 { X };
enum e2 { Y, X };
int main(void) { return Y; }
