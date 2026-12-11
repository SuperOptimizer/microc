// ok
// flags: -std=c23 -Wconversion
float f(long a, unsigned long b) { int x = 5L, y = (int)a, z = (int)(b >> 40 & 0xff); float g = 0.5; return (float)(x + y + z) + g; }
