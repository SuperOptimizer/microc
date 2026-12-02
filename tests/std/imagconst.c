int main(void) { _Complex double z = 3.0 + 0.5i + 0.25fJ; return __imag__ z != 0.75; }
