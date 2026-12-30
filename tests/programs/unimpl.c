/* unimpl.c - imports kernel32!GetTapeStatus, which PetraOS does not implement: killed only when it
 * is called. */
#include "mini.h"

void entry(void)
{
    out("unimpl: calling GetTapeStatus(NULL)...\r\n");
    GetTapeStatus(NULL);
    out("unimpl: GetTapeStatus returned (Windows only)\r\n");
    ExitProcess(0);
}
