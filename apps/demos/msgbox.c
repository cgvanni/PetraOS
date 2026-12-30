/* msgbox.c - GUI-subsystem program: MessageBoxA yes/no, then an MB_OK box; exit code = answer
 * (6=IDYES, 7=IDNO). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void entry(void)
{
    int answer =
        MessageBoxA(NULL, "Do you like PetraOS?", "PetraOS msgbox", MB_YESNO | MB_ICONQUESTION);
    MessageBoxA(NULL, answer == IDYES ? "You answered Yes." : "You answered No.", "PetraOS msgbox",
                MB_OK);
    ExitProcess((UINT)answer);
}
