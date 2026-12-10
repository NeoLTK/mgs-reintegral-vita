/* src/mgs_crash_win32.c writes a minidump on an unhandled exception. A Vita
 * homebrew has no equivalent in user mode: the system already writes a core
 * dump (a .psp2dmp file in ux0:data) and shows the crash dialog. So this only
 * records that the game got as far as installing it. */
#include <stdio.h>
#include "mgs_crash.h"

void MgsCrashInstall(void) {
    puts("[vita] crash reports: system core dumps in ux0:data");
}
