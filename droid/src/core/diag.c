/* DroidNew - short status lines for the settings menu (helps bug reports). */
#include <stdarg.h>
#include <stdio.h>

#include "droid/runtime.h"

static char sDiag[DIAG_COUNT][128];

void droid_diag(int slot, const char *fmt, ...) {
    va_list ap;
    if (slot < 0 || slot >= DIAG_COUNT) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(sDiag[slot], sizeof(sDiag[slot]), fmt, ap);
    va_end(ap);
}

const char *droid_diag_get(int slot) {
    return (slot >= 0 && slot < DIAG_COUNT) ? sDiag[slot] : "";
}
