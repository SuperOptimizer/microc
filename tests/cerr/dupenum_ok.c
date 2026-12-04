// ok
/* an enumerator may hide an outer name in an inner scope; a loop condition read again keeps its enumerators */
int X;
int main(void)
{
    enum { X = 2 };
    int n = 0;
    while (sizeof(enum { Q = 1 }) + n < 8)
        n += Q;
    return X + n;
}
