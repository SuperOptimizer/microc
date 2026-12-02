/* error: a read outside the constexpr object 'tab' */
constexpr int tab[3] = {1, 2, 3};
int b[tab[3]];
