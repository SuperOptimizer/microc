// ok
// flags: -std=c23 -Wextra
int f(int s, unsigned u, unsigned char c, long l) { return (u > 0) + (s < c) + (l < u) + (u == 3) + ((s & 0xff) < u); }
