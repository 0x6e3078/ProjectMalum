"""Compiled text filter for serial data; the bytecode version in main.py is far slower per byte."""
import micropython


@micropython.viper
def replace_unprintable(buf, n: int):
    # Viper does not check bounds: the caller keeps n within len(buf).
    p = ptr8(buf)  # noqa: F821 (Viper cast)
    i = 0
    while i < n:
        b = p[i]
        if b < 32:
            if b != 10 and b != 13 and b != 9:
                p[i] = 63
        elif b > 126:
            p[i] = 63
        i += 1
