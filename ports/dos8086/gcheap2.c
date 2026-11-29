// Second GC heap area for MICROPY_GC_SPLIT_HEAP (dos8086 port).
//
// Deliberately its own translation unit: minic places each TU's far BSS in
// one shared "<tu>_BSS" segment, and a compact-model far segment is capped
// at 64 KB.  main_BSS already holds the primary heap[] plus the REPL history
// buffers (~53.8 KB), so a second full-size area must live in a different TU
// to get its own segment (gcheap2_BSS).  main.c's gc_add() call references
// the symbol, which keeps the segment reachable under omf_link --gc-sections.
#include "py/mpconfig.h"

#if MICROPY_ENABLE_GC && MICROPY_GC_SPLIT_HEAP
char mp_gc_heap2[MP_GC_HEAP2_SIZE];
#endif
