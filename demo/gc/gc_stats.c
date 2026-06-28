/**
 * GC Statistics
 */

#include "gc_internal.h"
#include <string.h>

void gc_get_stats(GC_Instance* gc, GC_Stats* out) {
    if (!gc || !out) return;
    memcpy(out, &gc->stats, sizeof(GC_Stats));
}
