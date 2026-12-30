/* mandel.c - ASCII Mandelbrot with double arithmetic (SSE state in ring 3). */
#include "mini.h"

int _fltused = 1;

#define W     72
#define H     24
#define MAXIT 200

void entry(void)
{
    /* escape-time buckets: it <= limit[k] -> shade[k]; never escaped -> '@' */
    static const char shade[] = " .:-=+*#%";
    static const int limit[] = {1, 2, 3, 5, 8, 12, 20, 40, MAXIT - 1};
    char line[W + 2];
    DWORD total = 0;
    int row, col;

    for (row = 0; row < H; row++) {
        double ci = -1.2 + row * (2.4 / (H - 1));
        for (col = 0; col < W; col++) {
            double cr = -2.2 + col * (3.0 / (W - 1));
            double zr = 0.0, zi = 0.0;
            int it = 0, k = 0;
            while (it < MAXIT && zr * zr + zi * zi <= 4.0) {
                double t = zr * zr - zi * zi + cr;
                zi = 2.0 * zr * zi + ci;
                zr = t;
                it++;
            }
            total += (DWORD)it;
            while (k < 8 && it > limit[k]) {
                k++;
            }
            line[col] = (it == MAXIT) ? '@' : shade[k];
        }
        line[W] = '\r';
        line[W + 1] = '\n';
        outn(line, W + 2);
    }
    outf("mandel: total iterations = %lu\r\n", total);
    ExitProcess(0);
}
