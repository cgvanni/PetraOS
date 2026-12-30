/* colors.c - the 16 foreground colours via SetConsoleTextAttribute, then restore the original. */
#include "mini.h"

static const char *const names[16] = {"black",     "blue",          "green",       "cyan",
                                      "red",       "magenta",       "brown",       "light gray",
                                      "dark gray", "light blue",    "light green", "light cyan",
                                      "light red", "light magenta", "yellow",      "white"};

void entry(void)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    WORD orig = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE; /* 0x07 */
    int i;

    if (GetConsoleScreenBufferInfo(h, &csbi)) {
        orig = csbi.wAttributes;
    }

    out("colors: 16 foreground colours\r\n");
    for (i = 0; i < 16; i++) {
        SetConsoleTextAttribute(h, (WORD)((orig & 0xF0) | i));
        outf("%2d %-14s ########", i, names[i]);
        SetConsoleTextAttribute(h, orig);
        out("\r\n");
    }
    out("colors: original attribute restored\r\n");
    ExitProcess(0);
}
