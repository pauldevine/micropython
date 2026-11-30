// mphalport.c — console HAL for the 8086/8088 DOS port.
//
// Output goes to DOS handle 1 (stdout) via INT 21h AH=40h (write file).
// Under the medium-model far-call ABI the return address on the stack is
// 4 bytes, so the first arg sits at [bp+6] and the second at [bp+8] (the
// near .COM path in tinyprobe.c uses [bp+4]/[bp+6]).  minic's inline-asm
// operand substitution can't be resolved by nasm, so we read the args by
// their fixed stack offsets and push/pop everything we clobber (minic does
// not surface inline-asm clobbers to qbe's register allocator).

#include <stdint.h>
#include <string.h>

#include "py/mpconfig.h"

void mp_hal_stdout_tx_strn(const char *str, size_t len) {
    (void)str;
    (void)len;
    #if DOS_FAR_DATA
    // Far-data models (compact/large/huge): `str` is a 4-byte far pointer
    // (off at [bp+6], seg at [bp+8]); `len` (a 2-byte size_t) follows at
    // [bp+10].  The buffer lives OUTSIDE DGROUP, so point DS:DX at it for
    // INT 21h AH=40h and restore DS afterward.
    __asm__ volatile (
        "push ds\n\t"
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov cx, [bp+10]\n\t"  // len
        "mov dx, [bp+6]\n\t"   // str.off
        "mov ds, [bp+8]\n\t"   // str.seg  -> DS:DX = far buffer
        "mov bx, 1\n\t"        // stdout handle
        "mov ah, 0x40\n\t"
        "int 0x21\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx\n\t"
        "pop ds"
        );
    #else
    // Medium model (near data): `str` is a 2-byte near (DS-relative) ptr at
    // [bp+6], `len` at [bp+8].
    __asm__ volatile (
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov dx, [bp+6]\n\t"   // str (near, DS-relative)
        "mov cx, [bp+8]\n\t"   // len
        "mov bx, 1\n\t"        // stdout handle
        "mov ah, 0x40\n\t"
        "int 0x21\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx"
        );
    #endif
}

// Cooked path translates bare '\n' to '\r\n' for DOS; the milestone output is
// small so a straight char-walk is fine.
void mp_hal_stdout_tx_strn_cooked(const char *str, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (str[i] == '\n') {
            mp_hal_stdout_tx_strn("\r\n", 2);
        } else {
            mp_hal_stdout_tx_strn(&str[i], 1);
        }
    }
}

void mp_hal_stdout_tx_str(const char *str) {
    mp_hal_stdout_tx_strn_cooked(str, strlen(str));
}

// Read ONE byte from DOS standard input (handle 0) via INT 21h AH=3Fh and
// store it through `out`.  We deliberately read handle 0 (not the keyboard
// device via AH=08h) so the REPL honors DOS input redirection (`PROG.EXE <
// FILE`): interactively, handle 0 is CON (cooked, line-buffered with echo);
// under redirection it is the file, which is what lets the REPL be driven
// non-interactively from the DOSBox/Victor test harness.
//
// VOID with an out-pointer, same discipline as mp_dos_load_file: returning the
// byte via the asm result is fragile under minic.  On EOF (0 bytes read) or a
// read error we store 0x1A (Ctrl-Z / DOS EOF) so the caller can detect it.
void mp_dos_getchar(char *out) {
    (void)out;
    #if DOS_FAR_DATA
    // out = far ptr: off [bp+6], seg [bp+8].
    __asm__ volatile (
        "push ds\n\t"
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov dx, [bp+6]\n\t"   // out.off
        "mov ds, [bp+8]\n\t"   // out.seg -> DS:DX = dest byte
        "mov bx, 0\n\t"        // stdin handle
        "mov cx, 1\n\t"        // read 1 byte
        "mov ah, 0x3F\n\t"
        "int 0x21\n\t"
        "jc mpgc_eof\n\t"      // read error -> EOF
        "test ax, ax\n\t"
        "jnz mpgc_done\n\t"    // got a byte
        "mpgc_eof:\n\t"
        "mov bx, [bp+6]\n\t"   // DS still = out.seg
        "mov byte [bx], 0x1A\n\t"
        "mpgc_done:\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx\n\t"
        "pop ds"
        );
    #else
    // Medium (near data): out at [bp+6], DS = DGROUP throughout.
    __asm__ volatile (
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov dx, [bp+6]\n\t"   // out (near)
        "mov bx, 0\n\t"
        "mov cx, 1\n\t"
        "mov ah, 0x3F\n\t"
        "int 0x21\n\t"
        "jc mpgcn_eof\n\t"
        "test ax, ax\n\t"
        "jnz mpgcn_done\n\t"
        "mpgcn_eof:\n\t"
        "mov bx, [bp+6]\n\t"
        "mov byte [bx], 0x1A\n\t"
        "mpgcn_done:\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx"
        );
    #endif
}

// Read ONE raw key from the console via INT 21h AH=07h (Direct Console Input
// without echo, and — unlike AH=08h — NOT checked for Ctrl-C, so Ctrl-C is
// delivered to us as a plain 0x03 byte instead of triggering INT 23h program
// termination).  Encode into *out (a 2-byte int): a normal key as its byte
// value (high byte 0); an extended key (arrows/Home/End/Del), which DOS
// delivers as a 0x00 lead byte followed by the BIOS scancode, as
// 0x0100 | scancode.  Same out-pointer / save-clobbers asm discipline as
// mp_dos_getchar (minic surfaces neither the asm result nor its clobbers).
void mp_dos_getch_raw(int *out) {
    (void)out;
    #if DOS_FAR_DATA
    // out = far ptr: off [bp+6], seg [bp+8].
    __asm__ volatile (
        "push ds\n\t"
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov ah, 0x07\n\t"
        "int 0x21\n\t"
        "test al, al\n\t"
        "jnz mpgr_norm\n\t"
        "mov ah, 0x07\n\t"     // extended key: read the scancode in AL
        "int 0x21\n\t"
        "mov ah, 1\n\t"        // high byte = extended flag -> 0x0100|scancode
        "jmp mpgr_store\n\t"
        "mpgr_norm:\n\t"
        "xor ah, ah\n\t"       // normal key: high byte 0
        "mpgr_store:\n\t"
        "mov bx, [bp+6]\n\t"   // out.off
        "mov ds, [bp+8]\n\t"   // out.seg -> DS:BX = dest word (AX preserved)
        "mov [bx], ax\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx\n\t"
        "pop ds"
        );
    #else
    // Medium (near data): out at [bp+6], DS = DGROUP throughout.
    __asm__ volatile (
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov ah, 0x07\n\t"
        "int 0x21\n\t"
        "test al, al\n\t"
        "jnz mpgrn_norm\n\t"
        "mov ah, 0x07\n\t"
        "int 0x21\n\t"
        "mov ah, 1\n\t"
        "jmp mpgrn_store\n\t"
        "mpgrn_norm:\n\t"
        "xor ah, ah\n\t"
        "mpgrn_store:\n\t"
        "mov bx, [bp+6]\n\t"
        "mov [bx], ax\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx"
        );
    #endif
}

// IOCTL get-device-info for handle 0 (stdin): INT 21h AH=44h AL=00h, BX=0,
// returns the device-info word in DX.  Store DX through *out; on CF (error)
// store 0 so the caller's bit-7 test reports "redirected" (the safe default —
// it keeps the testable AH=3Fh byte path instead of blocking on the keyboard).
void mp_dos_stdin_devinfo(int *out) {
    (void)out;
    #if DOS_FAR_DATA
    __asm__ volatile (
        "push ds\n\t"
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov ax, 0x4400\n\t"
        "mov bx, 0\n\t"        // handle 0 (stdin)
        "int 0x21\n\t"
        "jnc mpdi_ok\n\t"
        "xor dx, dx\n\t"       // error -> 0 (bit 7 clear -> "redirected")
        "mpdi_ok:\n\t"
        "mov bx, [bp+6]\n\t"   // out.off
        "mov ds, [bp+8]\n\t"   // out.seg -> DS:BX = dest word (DX preserved)
        "mov [bx], dx\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx\n\t"
        "pop ds"
        );
    #else
    __asm__ volatile (
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov ax, 0x4400\n\t"
        "mov bx, 0\n\t"
        "int 0x21\n\t"
        "jnc mpdin_ok\n\t"
        "xor dx, dx\n\t"
        "mpdin_ok:\n\t"
        "mov bx, [bp+6]\n\t"
        "mov [bx], dx\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx"
        );
    #endif
}

// Console input-status check: INT 21h AH=0Bh returns AL=0xFF if a character is
// waiting, 0x00 if not (without consuming it).  We clear AH and store AX so the
// caller reads a clean 0x00FF / 0x0000.  Used by the line editor to peek for the
// continuation bytes of a Victor cursor-key escape sequence after reading ESC.
void mp_dos_kbhit(int *out) {
    (void)out;
    #if DOS_FAR_DATA
    __asm__ volatile (
        "push ds\n\t"
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov ah, 0x0B\n\t"
        "int 0x21\n\t"
        "xor ah, ah\n\t"       // keep AL (0xFF/0x00), zero AH
        "mov bx, [bp+6]\n\t"   // out.off
        "mov ds, [bp+8]\n\t"   // out.seg -> DS:BX = dest word
        "mov [bx], ax\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx\n\t"
        "pop ds"
        );
    #else
    __asm__ volatile (
        "push bx\n\t"
        "push cx\n\t"
        "push dx\n\t"
        "mov ah, 0x0B\n\t"
        "int 0x21\n\t"
        "xor ah, ah\n\t"
        "mov bx, [bp+6]\n\t"
        "mov [bx], ax\n\t"
        "pop dx\n\t"
        "pop cx\n\t"
        "pop bx"
        );
    #endif
}

int mp_hal_stdin_rx_chr(void) {
    char c = 0;
    mp_dos_getchar(&c);
    return (unsigned char)c;
}

// Load a whole file from the current DOS drive into `buf` (at most `maxlen`
// bytes) via INT 21h open(3Dh)/read(3Fh)/close(3Eh), then write a NUL at the
// end so the caller can treat `buf` as a C string.  VOID by design: returning a
// value from a pure-asm body is fragile under minic (it does not surface the
// asm result to qbe), so instead we NUL-terminate in-asm — on any failure
// (open or read) `buf[0]` is set to 0 (empty string).  Decouples the Python
// program size from the .EXE image size (the source no longer lives in DGROUP).
//
// Same fixed-stack-offset / save-clobbers discipline as mp_hal_stdout_tx_strn:
// minic does not resolve inline-asm operands or track clobbers, so we read args
// at their known [bp+N] slots (far-call => 4-byte ret addr => first arg at
// [bp+6]) and push/pop every callee-saved register we touch (bx, si, ds).
void mp_dos_load_file(const char *name, char *buf, int maxlen) {
    (void)name;
    (void)buf;
    (void)maxlen;
    #if DOS_FAR_DATA
    // name = far ptr (off [bp+6], seg [bp+8]); buf = far ptr (off [bp+10],
    // seg [bp+12]); maxlen = 2-byte int [bp+14].  bp-relative reads use SS, so
    // they stay valid after we repoint DS at the name/buffer segment.
    __asm__ volatile (
        "push ds\n\t"
        "push bx\n\t"
        "push si\n\t"
        "mov dx, [bp+6]\n\t"     // name.off
        "mov ds, [bp+8]\n\t"     // name.seg -> DS:DX = ASCIIZ path
        "mov ax, 0x3D00\n\t"     // open, access = read-only
        "int 0x21\n\t"
        "jc mpdlf_oerr\n\t"
        "mov bx, ax\n\t"         // file handle (callee-saved BX, pushed)
        "mov cx, [bp+14]\n\t"    // maxlen
        "mov dx, [bp+10]\n\t"    // buf.off
        "mov ds, [bp+12]\n\t"    // buf.seg -> DS:DX = far buffer
        "mov ah, 0x3F\n\t"       // read
        "int 0x21\n\t"           // AX = bytes read (DX preserved = buf.off)
        "jc mpdlf_rerr\n\t"
        "mov si, dx\n\t"
        "add si, ax\n\t"
        "mov byte [si], 0\n\t"   // buf[bytes_read] = 0  (DS = buf.seg)
        "mov ah, 0x3E\n\t"       // close (BX = handle)
        "int 0x21\n\t"
        "jmp mpdlf_done\n\t"
        "mpdlf_rerr:\n\t"        // read failed: DS=buf.seg, DX=buf.off
        "mov si, dx\n\t"
        "mov byte [si], 0\n\t"
        "mov ah, 0x3E\n\t"
        "int 0x21\n\t"
        "jmp mpdlf_done\n\t"
        "mpdlf_oerr:\n\t"        // open failed: repoint DS at the buffer
        "mov dx, [bp+10]\n\t"
        "mov ds, [bp+12]\n\t"
        "mov si, dx\n\t"
        "mov byte [si], 0\n\t"
        "mpdlf_done:\n\t"
        "pop si\n\t"
        "pop bx\n\t"
        "pop ds"
        );
    #else
    // Medium (near data): DS = DGROUP = SS throughout; name [bp+6], buf [bp+8],
    // maxlen [bp+10]; all pointers are near (DS-relative).
    __asm__ volatile (
        "push bx\n\t"
        "push si\n\t"
        "mov dx, [bp+6]\n\t"     // name (near)
        "mov ax, 0x3D00\n\t"
        "int 0x21\n\t"
        "jc mpdlfn_oerr\n\t"
        "mov bx, ax\n\t"
        "mov cx, [bp+10]\n\t"    // maxlen
        "mov dx, [bp+8]\n\t"     // buf (near)
        "mov ah, 0x3F\n\t"
        "int 0x21\n\t"
        "jc mpdlfn_rerr\n\t"
        "mov si, dx\n\t"
        "add si, ax\n\t"
        "mov byte [si], 0\n\t"
        "mov ah, 0x3E\n\t"
        "int 0x21\n\t"
        "jmp mpdlfn_done\n\t"
        "mpdlfn_rerr:\n\t"
        "mov si, dx\n\t"
        "mov byte [si], 0\n\t"
        "mov ah, 0x3E\n\t"
        "int 0x21\n\t"
        "jmp mpdlfn_done\n\t"
        "mpdlfn_oerr:\n\t"
        "mov dx, [bp+8]\n\t"
        "mov si, dx\n\t"
        "mov byte [si], 0\n\t"
        "mpdlfn_done:\n\t"
        "pop si\n\t"
        "pop bx"
        );
    #endif
}
