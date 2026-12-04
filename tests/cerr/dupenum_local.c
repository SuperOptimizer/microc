// error: redeclaration of 'X'
int main(void)
{
    int X = 1;
    enum { X };
    return 0;
}
