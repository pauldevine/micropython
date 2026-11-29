// mphalport.h — HAL surface for the 8086/8088 DOS port.
//
// Minimal to start: enough for the core to preprocess and link.  The real
// console I/O (mp_hal_stdin_rx_chr / mp_hal_stdout_tx_strn) lives in
// mphalport.c and maps onto DOS INT 21h; declared here, defined there.

#ifndef MICROPY_INCLUDED_DOS8086_MPHALPORT_H
#define MICROPY_INCLUDED_DOS8086_MPHALPORT_H

#include "py/mpconfig.h"

// No real tick timer yet on bare DOS; REPL doesn't require one.
static inline mp_uint_t mp_hal_ticks_ms(void) {
    return 0;
}

static inline void mp_hal_set_interrupt_char(char c) {
    (void)c;
}

// Read a whole DOS file into `buf` (<= maxlen bytes) and NUL-terminate it.
// On failure buf[0] = 0.  Defined in mphalport.c (INT 21h).
void mp_dos_load_file(const char *name, char *buf, int maxlen);

// Read ONE byte from DOS standard input (handle 0) into *out; stores 0x1A on
// EOF/error.  Honors `< file` redirection.  Defined in mphalport.c (INT 21h).
void mp_dos_getchar(char *out);

// Read ONE raw key from the console (INT 21h AH=07h: unchecked, no echo) into
// *out.  A normal key is stored as its 0x01..0xFF byte value (high byte 0); an
// extended key (arrows / Home / End / Delete, which DOS delivers as a 0x00
// prefix followed by a scancode) is stored as 0x0100 | scancode.  Used ONLY on
// the interactive (non-redirected) path — it reads the keyboard via CON and so
// would block under `< file` redirection.  Defined in mphalport.c.
void mp_dos_getch_raw(int *out);

// Fetch the DOS device-information word for handle 0 (stdin) via INT 21h
// AH=44h AL=00h (IOCTL get-device-info) into *out (DX); 0 on error.  Bit 7
// (0x80) set => stdin is a character device (interactive CON); clear => stdin
// is a disk file (redirected `< file`).  Defined in mphalport.c.
void mp_dos_stdin_devinfo(int *out);

// Console input-status check via INT 21h AH=0Bh: store nonzero (0x00FF) into
// *out if a key is waiting, 0 if not.  Used to disambiguate a bare ESC from the
// start of a Victor cursor-key escape sequence WITHOUT blocking — the Victor
// keyboard driver queues the whole `ESC x A` arrow sequence atomically, so the
// continuation byte is already waiting when the ESC is read.  Defined in
// mphalport.c.
void mp_dos_kbhit(int *out);

#endif // MICROPY_INCLUDED_DOS8086_MPHALPORT_H
