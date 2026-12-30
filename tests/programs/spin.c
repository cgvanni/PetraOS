/* spin.c - prints a line, then busy-loops forever (for testing Ctrl+C / preemption). */
#include "mini.h"

void entry(void)
{
    volatile unsigned long long n = 0;
    out("spin: looping forever, press Ctrl+C to stop\r\n");
    for (;;) {
        n++;
    }
}
