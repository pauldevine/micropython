// mpconfigport.h — MicroPython port configuration for 8086/8088 real-mode DOS.
//
// Built with the minic → qbe (-t i8086) → nasm → omf_link toolchain.
// Target: medium memory model (near 16-bit data pointers, ≤64 KB DGROUP heap;
// far multi-segment code).  See MICROPYTHON_PORT.md §"Target configuration".
//
// NOTE: `int` is 16-bit and `long`/`long long` are 32-bit on this target.
// Nothing here may depend on a true 64-bit integer type.

#include <stdint.h>

// --- Feature level -------------------------------------------------------
// Start from the minimal ROM level (all optional features off) and turn on
// only what the interactive REPL needs.
#define MICROPY_CONFIG_ROM_LEVEL            (MICROPY_CONFIG_ROM_LEVEL_MINIMUM)

#define MICROPY_ENABLE_COMPILER             (1)
#define MICROPY_ENABLE_GC                   (1)
#define MICROPY_HELPER_REPL                 (1)

// Sequence slicing (s[a:b], lst[a:b:c]).  Defaults OFF at MINIMUM ROM level;
// enabling pulls in the subscript_3 grammar + objslice.c (already in the
// curated py/*.c build glob).  §3c (2026-06-03).
#define MICROPY_PY_BUILTINS_SLICE           (1)
#define MICROPY_PY_BUILTINS_MIN_MAX         (1)
#define MICROPY_PY_BUILTINS_ENUMERATE       (1)
// The last four documented MINIMUM-ROM language gaps (§4t feature pass):
// filter/reversed builtins, str.count, and str % formatting.  objfilter.c /
// objreversed.c are already in the curated build; their MP_QSTR_filter /
// MP_QSTR_reversed / MP_QSTR___reversed__ qstrs are QDEF0-appended to
// ports/minimal/build/genhdr/qstrdefs.generated.h (same recipe as the §4a
// float qstrs; pool 0 is unsorted+positional so appends are index-safe).
#define MICROPY_PY_BUILTINS_FILTER          (1)
#define MICROPY_PY_BUILTINS_REVERSED        (1)
#define MICROPY_PY_BUILTINS_STR_COUNT       (1)
#define MICROPY_PY_BUILTINS_STR_OP_MODULO   (1)
#define MICROPY_ENABLE_EXTERNAL_IMPORT      (0)
#define MICROPY_MODULE_FROZEN_MPY           (0)
// --- Object representation & integers ------------------------------------
// 16-bit mp_obj_t: small ints are ~15-bit, tagged into a machine word that is
// the size of a (near) data pointer == 16 bits on this target.
#define MICROPY_OBJ_REPR                    (MICROPY_OBJ_REPR_A)

// No long (arbitrary-precision) ints to start; small ints only.
#define MICROPY_LONGINT_IMPL                (MICROPY_LONGINT_IMPL_NONE)

// --- Floating point ------------------------------------------------------
// Single-precision software float (§4x, 2026-06-10).  The i8086 backend lowers
// Ks arithmetic to far calls into minic/dos/softfloat.c (_sf_* binary32 ops +
// algebraic/transcendental soft-libm); C `double` aliases to single on this
// target (no 8087, no 64-bit int).  The §4a "won't fit" verdict (body ~883 KB
// vs the ~824 KB Victor ceiling) died with §4t's per-function gc-sections: the
// integer image dropped to ~612 KB, leaving ~210 KB of headroom for float's
// ~60 KB of code.  COMPLEX stays off (defaults on with float); native _Float16
// off (minic/i8086 has none — MicroPython's uint32_t fallback path is used).
// The two float qstrs live as QDEF0 appends in
// ports/minimal/build/genhdr/qstrdefs.generated.h (pool 0 is unsorted +
// positional, so appends are index-safe).  See NEXT_SESSION.md (§4a/§4x).
#define MICROPY_FLOAT_IMPL                  (MICROPY_FLOAT_IMPL_FLOAT)
#define MICROPY_PY_BUILTINS_COMPLEX         (0)
#define MICROPY_FLOAT_USE_NATIVE_FLT16      (0)

// The `math` module (§5b, 2026-06-11).  Backed by the soft-libm additions in
// minic/dos/softfloat.c: correctly-rounded sqrt (fdlibm bitwise), Cephes-style
// sin/cos/tan/asin/acos/atan/atan2 (few-ulp single precision; trig argument
// reduction exact for |x| < ~51471), frexp/ldexp/modf, isfinite.  modmath.c
// passes the bare libm names (sqrtf, sinf, ...) as FUNCTION POINTERS, which
// requires (a) real exported alias functions in softfloat.c — a function-like
// macro does not expand without a '(' — and (b) the minic §5b fpproto `rett`
// fix (a float-returning fn ptr used to decode as int-returning: the FLOAT
// type flag shifted onto the FAR bit, which DREF strips).  The 30 math qstrs
// are QDEF0 appends in ports/minimal/build/genhdr/qstrdefs.generated.h and
// the module is registered in .../genhdr/moduledefs.h (MODULE_DEF_MATH).
// SPECIAL_FUNCTIONS (erf/gamma/hyperbolics) stay off — no soft-libm backing.
#define MICROPY_PY_MATH                     (1)
// CONSTANTS stays OFF: it adds tau/inf/nan const objects whose static
// initializers minic cannot fold ((mp_float_t)(2.0 * M_PI) is a float
// const-expr; INFINITY/NAN expand to sf_inff()/sf_nan() runtime calls in
// minic's <math.h>).  math.e / math.pi are plain literals and work.
#define MICROPY_PY_MATH_CONSTANTS           (0)

// --- Control flow / codegen ----------------------------------------------
// Stackless VM: a Python-level call allocates its code_state (the callee's
// frame) on the GC heap and chains it, instead of recursing into the C
// function mp_execute_bytecode().  On this target the C stack is hard-capped
// (DGROUP + stack must fit one 64 KB segment), so the recursive VM burned the
// DOS stack and deep Python recursion corrupted (uncaught DE + (nil)) rather
// than raising cleanly.  STACKLESS_STRICT additionally raises a clean
// RuntimeError("maximum recursion depth exceeded") when the heap frame can't be
// allocated, instead of falling back to a C recursive call.  See
// NEXT_SESSION.md §4b.  mp_raise_recursion_depth() is provided by main.c (the
// py/runtime.c definition is guarded by MICROPY_STACK_CHECK, which we keep off).
#define MICROPY_STACKLESS                   (1)
#define MICROPY_STACKLESS_STRICT            (1)

// C-stack overflow check (§4v): generator RESUME still C-recurses (STACKLESS
// covers calls, not resumes) at ~5.6 KB of C stack per level, and the
// --separate-stack link hard-caps the stack at its segment size — overflow
// wraps the 16-bit SP and tramples the far-data segments laid after the
// stack.  (Under the old SS==DS layout the same overflow silently landed in
// libstub's unused _heap_buf below the stack — the §4c/§4u "frontier" was
// that accident.)  mp_cstack_check() raises a clean RuntimeError instead;
// the limit is set in main.c (sed-patched by build-micropython.sh from
// MP_STACK_LIMIT, default MP_STACK_SIZE - 8192 headroom).
#define MICROPY_STACK_CHECK                 (1)

// setjmp/longjmp-based non-local return (no inline-asm NLR for this target).
#define MICROPY_NLR_SETJMP                  (1)
// No GCC computed-goto in the VM dispatch loop (minic has no labels-as-values).
#define MICROPY_OPT_COMPUTED_GOTO           (0)

// --- Endianness ----------------------------------------------------------
// 8086 is little-endian; state it explicitly rather than relying on host
// preprocessor auto-detection (mpconfig.h:2296).
#define MP_ENDIANNESS_LITTLE                (1)

// --- Allocation / sizing -------------------------------------------------
// No true alloca() on this target — minic has no stack-frame-extending builtin
// and a far-called libstub helper can't grow the caller's frame.  Route alloca
// through the GC heap (m_malloc) instead.  Slower, but correct.
#define MICROPY_NO_ALLOCA                   (1)
#define MICROPY_ALLOC_PATH_MAX              (128)
#define MICROPY_ALLOC_PARSE_CHUNK_INIT      (16)

// Trim sys module surface (no filesystem, argv, exit on bare DOS to start).
#define MICROPY_PY_SYS_MODULES              (0)
#define MICROPY_PY_SYS_EXIT                 (0)
#define MICROPY_PY_SYS_PATH                 (0)
#define MICROPY_PY_SYS_ARGV                 (0)

// --- Machine type definitions --------------------------------------------
typedef long mp_off_t;

#define MICROPY_HW_BOARD_NAME               "dos8086"
#define MICROPY_HW_MCU_NAME                 "i8086"

// Under the far-data (compact) model main.c's `heap[]` lands in main's OWN far
// segment (via --far-static-data), NOT DGROUP.  The Victor has ~896 KB RAM but
// MS-DOS + drivers (UKDOSFL.SYS etc.) leave the loaded image essentially no
// headroom over ~831 KB — a 56 KB heap pushed the image to 863 KB and DOS
// reported "Program too big to fit in memory".  So the heap can't grow; the
// real fix is a working gc_collect (a stack scan — see main.c) that reclaims
// the lex/parse/compile garbage so 24 KB is enough to compile+run print(1+2).
// Heap size is wedged between ~736KB of (already minimal-ROM-level) MicroPython
// CODE and the ~824KB Victor/DOS load ceiling — CODE is ~90% of the image, so
// there is no linker shrink lever (FAR_DATA padding is only ~272B) and no
// further config trim that keeps the verified REPL (dicts/exceptions/
// comprehensions).  ~19456 is the most that loads with margin once the PROG.PY
// reader path (+~640B) is included; the MP_SRC_MAX source buffer is carved from
// it at runtime.  Was 20480 pre-reader; trimmed to fit the reader code.
//
// §2w (2026-06-03): the i8086 dead-AX/DX-bracket codegen win cut the image
// body by ~51 KB (823584 → 772064), opening real headroom.  The heap is a
// single static array in main's own far segment, so it is bounded by the
// compact-model 64 KB single-segment limit (a >64 KB heap would break GC's
// in-segment pointer math), NOT only by the DOS load ceiling.  Bumped
// 19456 → 49152 (48 KB): adds ~29 KB to the body (still well under the
// ~823 KB body that previously loaded with margin) and leaves ~15 KB of
// segment headroom.  Verified loads + runs on the real Victor.
#define MICROPY_HEAP_SIZE                   (49152)

// §4z (2026-06-10): MICROPY_GC_SPLIT_HEAP lifts the 64 KB single-segment cap
// on TOTAL heap.  Each GC area is still one static array inside one far
// segment (so per-area pointer math — BLOCK_FROM_PTR subtraction, range
// compares — stays in-segment), but gc_add() chains extra areas and
// gc_get_ptr_area() range-checks each one with unsigned 32-bit far-pointer
// compares (correct cross-segment because every pool spans <64 KB: any
// pointer with a different segment word falls outside [start,end)).  The
// second area lives in gcheap2.c — its OWN translation unit — because minic
// puts a TU's far BSS in one shared "<tu>_BSS" segment and main_BSS already
// holds heap[] + the REPL history buffers.
#define MICROPY_GC_SPLIT_HEAP               (1)
// Size of the second GC area (gcheap2.c).  Full-segment minus alignment
// slack; build-micropython.sh can override with -DMP_GC_HEAP2_SIZE.
#ifndef MP_GC_HEAP2_SIZE
#define MP_GC_HEAP2_SIZE                    (65024)
#endif

#define MP_STATE_PORT MP_STATE_VM
