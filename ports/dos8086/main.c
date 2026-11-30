// main.c — dos8086 port entry point.
//
// First-link bring-up: drive the lexer→parse→compile→run path directly via
// do_str() with a hardcoded program, the Phase-4 milestone (`print(1+2)` → 3),
// rather than pulling in the full pyexec/readline REPL.  That keeps the link
// subset to py/*.c core only (plus this file, mphalport.c, crt0 and libstub).

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "py/compile.h"
#include "py/runtime.h"
#include "py/repl.h"
#include "py/mphal.h"
#include "py/gc.h"
#include "py/stackctrl.h"
#include "py/mperrno.h"

// Max Python source size read from PROG.PY (one heap buffer, freed by GC after
// compile).  Keep modest so it does not crowd the program's runtime heap.
#define MP_SRC_MAX 2048

#if MICROPY_ENABLE_COMPILER
// LEXER-ONLY debug driver (token-2 far-data bug hunt).  Runs JUST the lexer
// over `src`, printing each token via the lxk_tok/probe instrumentation in
// lexer.c, then stops.  Skipping mp_parse/mp_compile/mp_call_function_0 lets
// --gc-sections dead-strip the entire parser/compiler/VM/runtime, so the
// image fits well under the Victor ceiling.  Restore the full pipeline once
// the lexer is sound.
static void do_str(const char *src, mp_parse_input_kind_t input_kind) {
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_hal_stdout_tx_strn_cooked("D0\n", 3);
        mp_lexer_t *lex = mp_lexer_new_from_str_len(MP_QSTR__lt_stdin_gt_, src, strlen(src), 0);
        qstr source_name = lex->source_name;
        mp_hal_stdout_tx_strn_cooked("D1\n", 3);
        mp_parse_tree_t parse_tree = mp_parse(lex, input_kind);
        mp_hal_stdout_tx_strn_cooked("D2\n", 3);
        mp_obj_t module_fun = mp_compile(&parse_tree, source_name, true);
        mp_hal_stdout_tx_strn_cooked("D3\n", 3);
        mp_call_function_0(module_fun);
        mp_hal_stdout_tx_strn_cooked("D4\n", 3);
        nlr_pop();
    } else {
        // Uncaught exception — print a real traceback.  §2h's "exception object
        // far ptr loses its segment" gap was diagnosed BEFORE the §2i/§2o/§2r
        // arg-coercion fixes; §2r proved a caught exception propagates the
        // object correctly through nlr, so try the real printer here.
        mp_hal_stdout_tx_strn_cooked("DE\n", 3);
        mp_obj_print_exception(&mp_plat_print, MP_OBJ_FROM_PTR(nlr.ret_val));
    }
}

// --- Interactive REPL ------------------------------------------------------
//
// A line-oriented friendly REPL: read a statement (continuing across lines for
// compound blocks / open brackets), compile it as a FILE_INPUT with is_repl=1
// so bare expressions auto-print their repr (the __repl_print__ path), run it,
// and recover from exceptions instead of exiting.  Reuses py/repl.c's
// mp_repl_continue_with_input for the continuation heuristics, so multi-line
// `def`/`if`/`for`/... and unbalanced brackets behave like CPython's REPL.
//
// The input source is chosen ONCE at repl() entry via an IOCTL on handle 0:
//   * redirected `PROG.EXE < FILE` (handle 0 is a disk file): the cooked
//     byte path (repl_readline_redirected, INT 21h AH=3Fh) reads whole lines —
//     this is how the test harness drives the REPL non-interactively;
//   * interactive console (handle 0 is CON): a DOS-native line editor
//     (repl_edit_line) reads RAW keys (INT 21h AH=07h) and provides backspace,
//     left/right/Home/End cursor movement, forward Delete, and Up/Down command
//     history — none of which DOS CON's cooked line discipline offers.
// The mode switch is mandatory: AH=07h reads the keyboard via CON regardless of
// redirection, so using the editor on a redirected handle would block forever.

#define REPL_BUF_MAX 512
#define REPL_HIST_N  8                   // command-history ring depth

// IBM-PC extended-key encoding from mp_dos_getch_raw: 0x100 | BIOS scancode.
// (Never produced on the Victor — kept for medium-model runs on a real PC.)
#define K_EXT    0x100
#define SC_UP    0x48
#define SC_DOWN  0x50
#define SC_LEFT  0x4B
#define SC_RIGHT 0x4D
#define SC_HOME  0x47
#define SC_END   0x4F
#define SC_DEL   0x53

// Cursor keys on the Victor 9000 / Sirius 1 console are NOT IBM 0x00+scancode.
// Its MS-DOS keyboard driver (Z19/VT-52 family) delivers a 3-byte sequence read
// one byte at a time via INT 21h AH=07h: ESC (0x1B), then a mode-select byte
// 'x' (0x78) or 'y' (0x79), then a VT-52 direction letter 'A'/'B'/'C'.  We also
// accept the plain 2-byte VT-52 form (ESC + letter) and the ANSI/VT-100 form
// (ESC '[' / 'O' + letter) so the editor works on a generic terminal too.  The
// forward-Delete key is a single 0x7F; Backspace is 0x08.  (Confirmed from the
// Victor MS-DOS 3.1 KEYS.ASM `multitable` / CI.PLM.)  Decoded keystrokes are
// normalized to these action codes for a single shared handler.
#define ACT_NONE  0
#define ACT_LEFT  1
#define ACT_RIGHT 2
#define ACT_HOME  3
#define ACT_END   4
#define ACT_DEL   5
#define ACT_UP    6
#define ACT_DOWN  7

// Set once per repl() entry: 1 when stdin is the interactive console (use the
// raw line editor); 0 when it is a redirected file (use the cooked byte path,
// which is how the test harness drives the REPL non-interactively).
static int g_repl_interactive;

// Command-history ring + the scratch slot that stashes the live line while the
// user browses history.  Under the far-data model these static variables land in main's
// own far segment, not the 64 KB DGROUP.  The ring is a FLAT array indexed with
// an explicit REPL_BUF_MAX stride (repl_hist_slot) rather than a 2D array — the
// curated py/*.c core never exercises 2D-array stride in minic, so keep to the
// simple, proven pointer arithmetic.
static char repl_hist[REPL_HIST_N * REPL_BUF_MAX];
static int repl_hist_count;              // stored lines, capped at REPL_HIST_N
static int repl_hist_head;               // ring index of the next write slot
static char repl_edit_saved[REPL_BUF_MAX];

static char *repl_hist_slot(int i) {
    return &repl_hist[i * REPL_BUF_MAX];
}

// Bit 7 of the IOCTL device-info word: set => stdin is a character device
// (interactive CON); clear => a disk file (redirected `< file`).
static int mp_dos_stdin_is_redirected(void) {
    int info = 0;
    mp_dos_stdin_devinfo(&info);
    return (info & 0x0080) == 0;
}

static void repl_str_copy(char *dst, const char *src, int cap) {
    int i = 0;
    while (src[i] != 0 && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static void repl_hist_add(const char *line) {
    if (line[0] == 0) {
        return;                          // never store a blank line
    }
    if (repl_hist_count > 0) {           // skip a consecutive duplicate
        int last = (repl_hist_head - 1 + REPL_HIST_N) % REPL_HIST_N;
        char *lastslot = repl_hist_slot(last);
        int i = 0;
        while (line[i] != 0 && lastslot[i] == line[i]) {
            i++;
        }
        if (line[i] == 0 && lastslot[i] == 0) {
            return;
        }
    }
    repl_str_copy(repl_hist_slot(repl_hist_head), line, REPL_BUF_MAX);
    repl_hist_head = (repl_hist_head + 1) % REPL_HIST_N;
    if (repl_hist_count < REPL_HIST_N) {
        repl_hist_count++;
    }
}

// Repaint buf[pos..len-1] after a deletion at `pos` (the line is now one char
// shorter), then a space to wipe the vacated last column, then back the cursor
// up to `pos`.
static void repl_redraw_tail(const char *buf, int len, int pos) {
    if (pos < len) {
        mp_hal_stdout_tx_strn(&buf[pos], (size_t)(len - pos));
    }
    mp_hal_stdout_tx_strn(" ", 1);
    for (int i = 0; i <= len - pos; i++) {
        mp_hal_stdout_tx_strn("\b", 1);
    }
}

// Replace the on-screen line (and buf) with `newline`: park the cursor at the
// start of input, blank the old text, then print the replacement.
static void repl_replace_line(char *buf, int *len, int *pos, int maxlen,
    const char *newline) {
    while (*pos > 0) {
        mp_hal_stdout_tx_strn("\b", 1);
        (*pos)--;
    }
    for (int i = 0; i < *len; i++) {
        mp_hal_stdout_tx_strn(" ", 1);
    }
    for (int i = 0; i < *len; i++) {
        mp_hal_stdout_tx_strn("\b", 1);
    }
    repl_str_copy(buf, newline, maxlen);
    int n = (int)strlen(buf);
    if (n > 0) {
        mp_hal_stdout_tx_strn(buf, (size_t)n);
    }
    *len = n;
    *pos = n;
}

// An ESC (0x1B) was just read.  Decode a Victor / VT-52 / ANSI cursor-key
// sequence and return its ACT_* code, or ACT_NONE for a bare ESC or an
// unrecognized sequence.  The Victor delivers `ESC (0x78|0x79) letter`, plain
// VT-52 is `ESC letter`, ANSI is `ESC '[' letter` (or `ESC 'O' letter`); the
// trailing direction letter is the same in all three (A=up B=down C=right
// D=left H=home).  We peek with mp_dos_kbhit before each continuation read so a
// lone ESC keypress does NOT block — the Victor queues a real arrow sequence
// atomically, so its continuation byte is already waiting.
static int repl_decode_esc(void) {
    int ready = 0;
    mp_dos_kbhit(&ready);
    if (ready == 0) {
        return ACT_NONE;                 // bare ESC, nothing queued behind it
    }
    int b = 0;
    mp_dos_getch_raw(&b);
    int f = b & 0xFF;
    if (f == 0x78 || f == 0x79 || f == '[' || f == 'O') {  // mode/CSI/SS3 prefix
        int ready2 = 0;
        mp_dos_kbhit(&ready2);
        if (ready2 == 0) {
            return ACT_NONE;
        }
        int b2 = 0;
        mp_dos_getch_raw(&b2);
        f = b2 & 0xFF;
    }
    if (f == 'A') {
        return ACT_UP;
    }
    if (f == 'B') {
        return ACT_DOWN;
    }
    if (f == 'C') {
        return ACT_RIGHT;
    }
    if (f == 'D') {
        return ACT_LEFT;
    }
    if (f == 'H') {
        return ACT_HOME;
    }
    return ACT_NONE;
}

// Interactive single-line editor (raw keys via mp_dos_getch_raw).  Returns the
// line length (>= 0), -1 on EOF (Ctrl-Z/Ctrl-D at an empty line), or -2 if the
// line was cancelled with Ctrl-C.  `add_hist` records a completed non-empty
// line in the history ring.  Cursor/history keys arrive in three forms — IBM
// 0x00+scancode (a real PC), a Victor/VT-52/ANSI ESC sequence, and the lone
// 0x7F Delete — all normalized to an ACT_* code dispatched by one shared block.
static int repl_edit_line(char *buf, int maxlen, int add_hist) {
    int len = 0, pos = 0;
    int hpos = 0;                        // 0 = live line, 1..count = history depth
    buf[0] = 0;
    for (;;) {
        int k = 0;
        mp_dos_getch_raw(&k);
        int act = ACT_NONE;
        if (k & K_EXT) {                 // IBM-PC 0x00+scancode (not the Victor)
            int sc = k & 0xFF;
            if (sc == SC_LEFT) {
                act = ACT_LEFT;
            } else if (sc == SC_RIGHT) {
                act = ACT_RIGHT;
            } else if (sc == SC_HOME) {
                act = ACT_HOME;
            } else if (sc == SC_END) {
                act = ACT_END;
            } else if (sc == SC_DEL) {
                act = ACT_DEL;
            } else if (sc == SC_UP) {
                act = ACT_UP;
            } else if (sc == SC_DOWN) {
                act = ACT_DOWN;
            }
        } else if (k == 0x1B) {          // Victor/VT-52/ANSI cursor escape
            act = repl_decode_esc();
        } else if (k == 0x7F) {          // Victor forward-Delete key
            act = ACT_DEL;
        } else {
            // ---- plain byte: line terminator / editing controls / text ----
            if (k == '\r' || k == '\n') {
                mp_hal_stdout_tx_strn("\r\n", 2);
                buf[len] = 0;
                if (add_hist && len > 0) {
                    repl_hist_add(buf);
                }
                return len;
            }
            if (k == 0x08) {                     // Backspace: delete before cursor
                if (pos > 0) {
                    for (int i = pos - 1; i < len - 1; i++) {
                        buf[i] = buf[i + 1];
                    }
                    len--;
                    pos--;
                    buf[len] = 0;
                    mp_hal_stdout_tx_strn("\b", 1);
                    repl_redraw_tail(buf, len, pos);
                }
                continue;
            }
            if (k == 0x03) {                     // Ctrl-C: cancel the line
                mp_hal_stdout_tx_strn("\r\n", 2);
                buf[0] = 0;
                return -2;
            }
            if (k == 0x1A || k == 0x04) {        // Ctrl-Z / Ctrl-D: EOF
                if (len == 0) {
                    return -1;
                }
                continue;                        // ignore mid-line
            }
            if (k == 0x09) {
                k = ' ';                         // Tab -> space (no completion)
            }
            if (k < 0x20 || k > 0x7E) {
                continue;                        // ignore other control keys
            }
            if (len < maxlen - 1) {              // insert printable char at pos
                for (int i = len; i > pos; i--) {
                    buf[i] = buf[i - 1];
                }
                buf[pos] = (char)k;
                len++;
                buf[len] = 0;
                mp_hal_stdout_tx_strn(&buf[pos], (size_t)(len - pos));
                for (int i = 0; i < len - pos - 1; i++) {
                    mp_hal_stdout_tx_strn("\b", 1);  // re-park cursor after the char
                }
                pos++;
            }
            continue;
        }
        // ---- shared cursor-movement / history handler (ACT_* from any form) ----
        if (act == ACT_LEFT) {
            if (pos > 0) {
                pos--;
                mp_hal_stdout_tx_strn("\b", 1);
            }
        } else if (act == ACT_RIGHT) {
            if (pos < len) {
                mp_hal_stdout_tx_strn(&buf[pos], 1);
                pos++;
            }
        } else if (act == ACT_HOME) {
            while (pos > 0) {
                pos--;
                mp_hal_stdout_tx_strn("\b", 1);
            }
        } else if (act == ACT_END) {
            while (pos < len) {
                mp_hal_stdout_tx_strn(&buf[pos], 1);
                pos++;
            }
        } else if (act == ACT_DEL) {
            if (pos < len) {
                for (int i = pos; i < len - 1; i++) {
                    buf[i] = buf[i + 1];
                }
                len--;
                buf[len] = 0;
                repl_redraw_tail(buf, len, pos);
            }
        } else if (act == ACT_UP) {
            if (hpos < repl_hist_count) {
                if (hpos == 0) {
                    repl_str_copy(repl_edit_saved, buf, REPL_BUF_MAX);
                }
                hpos++;
                int idx = (repl_hist_head - hpos + REPL_HIST_N) % REPL_HIST_N;
                repl_replace_line(buf, &len, &pos, maxlen, repl_hist_slot(idx));
            }
        } else if (act == ACT_DOWN) {
            if (hpos > 0) {
                hpos--;
                if (hpos == 0) {
                    repl_replace_line(buf, &len, &pos, maxlen, repl_edit_saved);
                } else {
                    int idx = (repl_hist_head - hpos + REPL_HIST_N) % REPL_HIST_N;
                    repl_replace_line(buf, &len, &pos, maxlen, repl_hist_slot(idx));
                }
            }
        }
        // ACT_NONE (bare ESC, unknown scancode/sequence) falls through harmlessly
    }
}

// Cooked byte-path line reader for the REDIRECTED (`< file`) case — INT 21h
// AH=3Fh on handle 0.  Returns the line length, or -1 at EOF with no pending
// chars.  This is the harness-testable path; no on-screen editing.
static int repl_readline_redirected(char *buf, int maxlen) {
    int len = 0;
    for (;;) {
        int c = mp_hal_stdin_rx_chr();
        if (c == 0x1A || c < 0) {        // Ctrl-Z / EOF / read error
            if (len == 0) {
                return -1;
            }
            break;                       // hand back the partial last line first
        }
        if (c == '\n') {
            break;                       // end of line
        }
        if (c == '\r') {
            continue;                    // DOS CR: ignore, the LF ends the line
        }
        if (len < maxlen - 1) {
            buf[len++] = (char)c;
        }
    }
    buf[len] = 0;
    return len;
}

// Read one REPL line, dispatching to the interactive editor or the cooked byte
// path per g_repl_interactive.  -1 = EOF, -2 = cancelled (Ctrl-C, interactive
// only).  `add_hist` is honored only by the interactive editor.
static int repl_readline(char *buf, int maxlen, int add_hist) {
    if (g_repl_interactive) {
        return repl_edit_line(buf, maxlen, add_hist);
    }
    return repl_readline_redirected(buf, maxlen);
}

// Compile+run one (possibly multi-line) REPL input.  is_repl=1 makes bare
// expression statements print their value.  An uncaught exception (incl.
// SyntaxError from mp_parse) is printed and the REPL continues.
static void repl_exec(const char *src) {
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_lexer_t *lex = mp_lexer_new_from_str_len(MP_QSTR__lt_stdin_gt_, src, strlen(src), 0);
        qstr source_name = lex->source_name;
        mp_parse_tree_t parse_tree = mp_parse(lex, MP_PARSE_FILE_INPUT);
        mp_obj_t module_fun = mp_compile(&parse_tree, source_name, true);
        mp_call_function_0(module_fun);
        nlr_pop();
    } else {
        mp_obj_print_exception(&mp_plat_print, MP_OBJ_FROM_PTR(nlr.ret_val));
    }
}

static void repl(void) {
    char buf[REPL_BUF_MAX];
    g_repl_interactive = !mp_dos_stdin_is_redirected();
    mp_hal_stdout_tx_str("MicroPython on dos8086\n");
    for (;;) {
        mp_hal_stdout_tx_str(">>> ");
        int n = repl_readline(buf, REPL_BUF_MAX, 1);
        if (n == -1) {
            break;                       // EOF: leave the REPL
        }
        if (n == -2) {
            continue;                    // Ctrl-C: discard the line, re-prompt
        }
        // Accumulate continuation lines for compound statements / unbalanced
        // brackets.  A blank continuation line leaves buf ending in '\n', which
        // makes mp_repl_continue_with_input return false (block complete).
        int cancelled = 0;
        while (mp_repl_continue_with_input(buf)) {
            mp_hal_stdout_tx_str("... ");
            int used = (int)strlen(buf);
            if (used >= REPL_BUF_MAX - 1) {
                break;                   // out of room: run what we have
            }
            buf[used] = '\n';
            buf[used + 1] = 0;
            int m = repl_readline(buf + used + 1, REPL_BUF_MAX - used - 1, 0);
            if (m == -1) {
                break;                   // EOF mid-block: run what we have
            }
            if (m == -2) {
                cancelled = 1;           // Ctrl-C: abandon the whole block
                break;
            }
        }
        if (cancelled) {
            continue;
        }
        repl_exec(buf);
    }
    mp_hal_stdout_tx_str("\n");
}
#endif

static char *stack_top;
#if MICROPY_ENABLE_GC
static char heap[MICROPY_HEAP_SIZE];
#if MICROPY_GC_SPLIT_HEAP
// Second GC area; defined in gcheap2.c so it gets its own far segment
// (main_BSS is capped at 64 KB and already holds heap[] + REPL buffers).
extern char mp_gc_heap2[MP_GC_HEAP2_SIZE];
#endif
#endif

int main(int argc, char **argv) {
    int stack_dummy;
    mp_hal_stdout_tx_strn_cooked("C1\n", 3);
    stack_top = (char *)&stack_dummy;

    mp_stack_set_top(stack_top);
    mp_stack_set_limit(8192);
    mp_hal_stdout_tx_strn_cooked("C2\n", 3);

    #if MICROPY_ENABLE_GC
    gc_init(heap, heap + sizeof(heap));
    #if MICROPY_GC_SPLIT_HEAP
    gc_add(mp_gc_heap2, mp_gc_heap2 + MP_GC_HEAP2_SIZE);
    #endif
    #endif
    mp_hal_stdout_tx_strn_cooked("C3\n", 3);
    mp_init();
    mp_hal_stdout_tx_strn_cooked("C4\n", 3);

    #if MICROPY_ENABLE_COMPILER
    // Read the program from PROG.PY on the boot drive (injected alongside
    // PROG.EXE) rather than embedding it as a string literal — this keeps the
    // .EXE image small (it was bumping the ~824KB DOS load ceiling) and lets the
    // program grow independently of image size, bounded only by the heap.
    {
        char *src = m_new(char, MP_SRC_MAX + 1);
        src[0] = 0;
        mp_dos_load_file("PROG.PY", src, MP_SRC_MAX);
        if (src[0] == 0) {
            // No PROG.PY found (or read error): drop into the interactive REPL,
            // reading statements from DOS handle 0 (keyboard, or a redirected
            // file).  Returns when input reaches EOF.
            repl();
        } else {
            do_str(src, MP_PARSE_FILE_INPUT);
        }
    }
    #endif
    mp_hal_stdout_tx_strn_cooked("C5\n", 3);

    mp_deinit();
    return 0;
}

// --- Stubs the core references on bare DOS ---------------------------------

MP_NORETURN void nlr_jump_fail(void *val) {
    (void)val;
    // Unrecoverable: no exception handler was in place.  Just halt.
    for (;;) {
    }
}

// mp_raise_recursion_depth — referenced by the STACKLESS_STRICT VM path
// (py/vm.c) when a Python call can't allocate its code_state frame on the heap.
// py/runtime.c defines this under MICROPY_STACK_CHECK (ON since §4v); the
// port supplies it only when the check is configured off.
#if !(MICROPY_STACK_CHECK || MICROPY_ENABLE_PYSTACK)
MP_NORETURN void mp_raise_recursion_depth(void) {
    mp_raise_type_arg(&mp_type_RuntimeError,
        MP_OBJ_NEW_QSTR(MP_QSTR_maximum_space_recursion_space_depth_space_exceeded));
}
#endif

// gc_collect — the GC's root-scanning callback.  gc_collect_start() traces the
// persistent roots in mp_state_ctx; here we add the live roots held on the C
// stack.
//
// (§4g: gc_collect_start's mp_state root scan — ptrs + root_start/sizeof(void*)
// with root_start = offsetof(thread.dict_locals) — used to be silently
// misaligned because minic PACKED struct members, so the pointer landed at a
// 2-mod-4 offset and the void**-stride scan rounded the start down 2 bytes.
// minic now 4-byte-aligns 4-byte struct members under far-data, so dict_locals
// (and every other root pointer) sits at a 4-aligned offset and the upstream
// scan finds them all.  The old port-side dual-aligned mp_state rescan is gone.)
//
// On this target (compact far-data) every live 4-byte far pointer / mp_obj_t is
// forced into a STACK SLOT by the Kl-slot-resident invariant (qbe never keeps a
// 4-byte value in a 16-bit register), so a conservative scan of [sp, stack_top)
// captures all of them — no register spill (setjmp) is required.
//
// Stack SLOTS, unlike struct members, are still only 2-byte aligned (the
// backend places them; §4g aligns struct member offsets, not frame slots), so a
// far pointer can sit at an offset a 4-byte-stride scan from one alignment
// skips.  Scan BOTH even alignments (X and X+2) so no live pointer is missed (a
// missed live root would be a use-after-free; false positives only retain
// garbage, which is harmless for a conservative collector).
#if MP_DBG_GLOBALS
// --- §4p globals-dict corruption probe (non-perturbing read-only dump) -------
// Dump mp_state_ctx.thread.dict_globals at each gc_collect entry/exit over the
// serial line.  The churn(120) NameError is a global lookup (churn/n) that
// misses, so the wild write must hit dict_globals->map (table entries or the
// alloc/used/table structure).  Comparing consecutive dumps localizes WHICH
// collection window the corruption falls in, and prints the runtime far-data
// SEGMENTS (high 16 bits of each 32-bit far value) so the load base is known
// for a follow-up MAME watchpoint.  Read-only: walks the table, never writes
// the heap, so it does not perturb the wild write itself.
static int dbg_gc_n;

static void dbg_s(const char *s) {
    mp_hal_stdout_tx_strn(s, strlen(s));
}
static void dbg_h32(unsigned long v) {
    char buf[8];
    int i;
    for (i = 7; i >= 0; i--) {
        int d = (int)(v & 0xF);
        buf[i] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
        v >>= 4;
    }
    mp_hal_stdout_tx_strn(buf, 8);
}
static void dbg_h16(unsigned v) {
    char buf[4];
    int i;
    for (i = 3; i >= 0; i--) {
        int d = (int)(v & 0xF);
        buf[i] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
        v >>= 4;
    }
    mp_hal_stdout_tx_strn(buf, 4);
}
static void dbg_dump_globals(const char *tag) {
    mp_obj_dict_t *d = mp_state_ctx.thread.dict_globals;
    dbg_s("GG ");
    dbg_s(tag);
    dbg_s(" gp=");
    dbg_h32((unsigned long)(uintptr_t)mp_state_ctx.mem.area.gc_pool_start);
    dbg_s(" ge=");
    dbg_h32((unsigned long)(uintptr_t)mp_state_ctx.mem.area.gc_pool_end);
    dbg_s(" d=");
    dbg_h32((unsigned long)(uintptr_t)d);
    if (d == ((void *)0)) {
        dbg_s("\n");
        return;
    }
    dbg_s(" t=");
    dbg_h32((unsigned long)(uintptr_t)d->map.table);
    dbg_s(" a=");
    dbg_h16((unsigned)d->map.alloc);
    dbg_s(" u=");
    dbg_h16((unsigned)d->map.used);
    dbg_s("\n");
    {
        size_t cap = d->map.alloc;
        size_t i;
        if (cap > 64) {
            cap = 64;                 // guard against a corrupted alloc
        }
        for (i = 0; i < cap; i++) {
            mp_obj_t k = d->map.table[i].key;
            if (k == ((void *)0)) {
                continue;
            }
            dbg_s("  ");
            dbg_h16((unsigned)i);
            dbg_s(" k=");
            dbg_h32((unsigned long)(uintptr_t)k);
            dbg_s(" v=");
            dbg_h32((unsigned long)(uintptr_t)d->map.table[i].value);
            dbg_s("\n");
        }
    }
}

// §4p: print the ATB kind (0=FREE 1=HEAD 2=TAIL 3=MARK) of the "churn" qstr
// string block (qstr 219 in this program).  If it is HEAD/MARK before a
// collection but FREE after, the GC swept a LIVE object — the freed-while-live
// bug.  Block index and ATB read mirror gc.c's BLOCK_FROM_PTR / ATB_GET_KIND.
static void dbg_churn_atb(const char *tag) {
    const char *cs = qstr_str(219);
    long d = (long)((const char *)cs - (const char *)mp_state_ctx.mem.area.gc_pool_start);
    unsigned long blk = (unsigned long)(d / 16);
    unsigned char atb = mp_state_ctx.mem.area.gc_alloc_table_start[blk / 4];
    int kind = (atb >> ((int)(blk % 4) * 2)) & 3;
    dbg_s("CB");
    dbg_s(tag);
    dbg_s(" cs=");
    dbg_h32((unsigned long)(uintptr_t)cs);
    dbg_s(" blk=");
    dbg_h32(blk);
    dbg_s(" k=");
    dbg_h16((unsigned)kind);
    dbg_s("\n");
}
#endif

#if MP_DBG_SWEEP
extern void gc_dbg_update_watch(void);
#endif

void gc_collect(void) {
    #if MP_DBG_SWEEP
    // §4q: record (as an INTEGER block) the chunk holding the "churn" qstr.
    // The lookup is done entirely inside gc_dbg_update_watch so NO chunk pointer
    // lands in gc_collect's frame (which the conservative scan below covers) —
    // otherwise the observer pointer would itself root the chunk and mask the
    // freed-while-live bug.  gc.c then reports whether the MARK phase marked it.
    gc_dbg_update_watch();
    #endif
    #if MP_DBG_GLOBALS
    dbg_churn_atb("b");               // before mark/sweep
    #endif
    #if MP_DBG_GC
    {
        char t[6];
        int n = dbg_gc_n++;
        t[0] = 'E';                   // entry
        t[1] = (char)('0' + (n / 10) % 10);
        t[2] = (char)('0' + n % 10);
        t[3] = 0;
        dbg_dump_globals(t);
    }
    #endif
    gc_collect_start();

    volatile int stack_dummy;
    char *lo = (char *)&stack_dummy;
    char *hi = stack_top;
    size_t nbytes = (size_t)(hi - lo);
    gc_collect_root((void **)lo,       nbytes / sizeof(void *));
    gc_collect_root((void **)(lo + 2), (nbytes - 2) / sizeof(void *));
    gc_collect_end();
    #if MP_DBG_GLOBALS
    dbg_churn_atb("a");               // after mark/sweep — FREE here = swept-while-live
    #endif
    #if MP_DBG_GC
    {
        char t[6];
        int n = dbg_gc_n - 1;         // the collection we just finished
        t[0] = 'X';                   // exit
        t[1] = (char)('0' + (n / 10) % 10);
        t[2] = (char)('0' + n % 10);
        t[3] = 0;
        dbg_dump_globals(t);
    }
    #endif
}

#if MP_DBG_VM
// §4v: print the far address of a VM-entry stack probe ("Vssssoooo\n") so the
// per-resume stack descent and the death point are directly observable.
void mp_dbg_vm_enter(volatile void *p) {
    unsigned long v = (unsigned long)p;
    char b[10];
    int i;
    for (i = 7; i >= 0; i--) {
        int d = (int)(v & 15);
        b[i] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
        v >>= 4;
    }
    b[8] = '\n';
    mp_hal_stdout_tx_strn("V", 1);
    mp_hal_stdout_tx_strn(b, 9);
}
#endif
