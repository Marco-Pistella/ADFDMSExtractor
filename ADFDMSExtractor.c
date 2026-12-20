/*
 * ADFDMSExtractor - command-line extractor for Amiga ADF disk images and DMS (DiskMasher) archives.
 *
 *   ADFDMSExtractor x <archive_dms|image_adf> [-o <dir>] [-r] [-l <logfile>]                        extract every file
 *   ADFDMSExtractor e <archive_dms|image_adf> <path_in_the_archive> [-o <dir>] [-r] [-l <logfile>]  extract one item
 *   ADFDMSExtractor l <archive_dms|image_adf> [-r] [-l <logfile>]                                   list the content
 *   ADFDMSExtractor t <archive_dms|image_adf> [-r] [-l <logfile>]                                   test the content
 *
 * Structure of this file:
 *   1. Portability layer: headers, fixed-width types, bounded printf.
 *   2. Engine: the resilient DMS unpacker (all the DMS modes, repair of damaged tracks, encryption keys) and the
 *      resilient Amiga file system reader (OFS and FFS, damaged root, recovery of files without a directory), with the
 *      rescue of deleted, damaged or partial files from the blocks that the file system does not use (option -r).
 *   3. Program: portable file names, item lists, extraction, listing, test and the command line.
 *
 * The source is written in C89 style (it compiles without warnings with gcc -std=c89 -pedantic) with the extensions
 * that every supported compiler has: a 64-bit integer type (__int64 or long long) and vsnprintf, and with the file
 * functions of the platform (stat, mkdir, open, write, utime; on Windows also <windows.h>, to recognize the reparse
 * points) behind small wrappers. It builds with Open Watcom (DOS32, OS/2, Win32), GCC and Clang (Windows, Linux,
 * macOS, AmigaOS) and MSVC. Build options:
 *   ADX_NO_FILETIME   do not set the Amiga date and time on the files that are written.
 *   ADX_NO_WINLINKS   on Windows, do not include <windows.h> (symbolic links and junctions are then not recognized).
 *
 * Project: https://github.com/Marco-Pistella/ADFDMSExtractor
 *
 * SPDX-License-Identifier: MIT
 *
 * MIT License
 *
 * Copyright (c) 2026 Marco Pistella
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#if defined(__unix__) || defined(__APPLE__) || defined(__linux__)
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200112L
#  endif
#endif
#if defined(_MSC_VER)
#  ifndef _CRT_SECURE_NO_WARNINGS
#    define _CRT_SECURE_NO_WARNINGS 1
#  endif
#  ifndef _CRT_NONSTDC_NO_WARNINGS
#    define _CRT_NONSTDC_NO_WARNINGS 1
#  endif
#endif

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <setjmp.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>

#if defined(__AMIGA__) || defined(__amigaos__) || defined(__amigaos4__) || defined(__MORPHOS__) || defined(AMIGA)
#  define ADX_AMIGA 1
#endif

#if defined(ADX_NO_FILETIME)
   /* no header: file dates are not set */
#elif defined(ADX_AMIGA)
#  if defined(__amigaos4__) && !defined(__USE_INLINE__)
#    define __USE_INLINE__
#  endif
#  include <proto/dos.h>
#  include <dos/dos.h>
#elif defined(_MSC_VER) || defined(__MINGW32__)
#  include <sys/utime.h>
#else
#  include <utime.h>
#endif

#include <fcntl.h>
#if defined(_WIN32) && !defined(ADX_NO_WINLINKS)
#  define ADX_WIN_LINKS 1                       /* reparse points (symbolic links, junctions) are recognized with the Windows API */
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  ifndef INVALID_FILE_ATTRIBUTES
#    define INVALID_FILE_ATTRIBUTES ((DWORD)0xFFFFFFFF)
#  endif
#  ifndef FILE_ATTRIBUTE_REPARSE_POINT
#    define FILE_ATTRIBUTE_REPARSE_POINT 0x00000400
#  endif
#endif
#if defined(_MSC_VER) || defined(__MINGW32__) || defined(__WATCOMC__)
#  include <direct.h>
#  include <io.h>
#else
#  include <unistd.h>
#endif

/* Fixed-width types without <stdint.h> */
typedef unsigned char  u8;
typedef unsigned short u16;
typedef short          i16;
typedef unsigned int   u32;
typedef int            i32;
#if defined(_MSC_VER) || defined(__WATCOMC__)
typedef unsigned __int64 u64;
#elif defined(__GNUC__)
__extension__ typedef unsigned long long u64;
#else
typedef unsigned long long u64;
#endif
typedef char adx_check_char[(CHAR_BIT == 8) ? 1 : -1];
typedef char adx_check_u8[(sizeof(u8) == 1) ? 1 : -1];
typedef char adx_check_u16[(sizeof(u16) == 2 && sizeof(i16) == 2) ? 1 : -1];
typedef char adx_check_u32[(sizeof(u32) == 4 && sizeof(i32) == 4) ? 1 : -1];
typedef char adx_check_u64[(sizeof(u64) == 8) ? 1 : -1];

#define ADX_U32_MAX 0xFFFFFFFFu

typedef int Bool;
#define B_TRUE  1
#define B_FALSE 0

#if defined(_MSC_VER) && _MSC_VER < 1900
#  define ADX_VSNPRINTF _vsnprintf
#else
#  define ADX_VSNPRINTF vsnprintf
#endif

#if defined(__GNUC__)
#  define PRINTF_LIKE(a, b) __attribute__((format(printf, a, b)))
#else
#  define PRINTF_LIKE(a, b)
#endif

/* vsnprintf / snprintf that always end the text with a zero byte, also where the C runtime does not */
static int adx_vsnprintf(char *buf, size_t n, const char *fmt, va_list ap) PRINTF_LIKE(3, 0);
static int adx_vsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    int r;
    if (n == 0) return 0;
    r = ADX_VSNPRINTF(buf, n, fmt, ap);
    buf[n - 1] = 0;
    return r;
}

static int adx_snprintf(char *buf, size_t n, const char *fmt, ...) PRINTF_LIKE(3, 4);
static int adx_snprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    int r;
    if (n == 0) return 0;
    va_start(ap, fmt);
    r = adx_vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= n) r = (int)strlen(buf);
    return r;
}

/* ====================================================================================================== */
/* ENGINE: the resilient DMS unpacker and the resilient ADF file system reader (no operating system calls).   */
/* ====================================================================================================== */

/* Memory: an allocation that fails jumps back to the guard of the operation that is running (the program goes on
 * with the next item); the memory of that operation is leaked, which is the lesser evil. */
static jmp_buf *g_oom_jmp;

static void *core_nomem(void)
{
    if (g_oom_jmp) longjmp(*g_oom_jmp, 1);
    abort();
    return NULL;
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    return p ? p : core_nomem();
}

static void *xcalloc(size_t a, size_t b)
{
    void *p = calloc(a ? a : 1, b ? b : 1);
    return p ? p : core_nomem();
}

static void *xrealloc(void *old, size_t n)
{
    void *p = realloc(old, n ? n : 1);
    return p ? p : core_nomem();
}

static u32 rd32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* Report of what was found and repaired: text lines, kept for _RECOVERY_REPORT.txt and also passed to a hook */
typedef struct {
    char    *text;
    size_t   len, cap;
    unsigned lines;
    Bool     full;
} CoreLog;

#define CORE_LOG_MAX (256u * 1024u)

static CoreLog *g_clog;                                 /* the report that the running operation fills */
static void (*g_log_hook)(int level, const char *text); /* called with every line that is added to the report */
static void adx_progress(void);                         /* called by the long loops; defined by the program */

static void core_log_line(int level, const char *fmt, ...) PRINTF_LIKE(2, 3);
static void core_log_line(int level, const char *fmt, ...)
{
    char buf[640];
    const char *prefix = level == 1 ? "ERROR: " : (level == 2 ? "note: " : "");
    size_t n;
    va_list ap;
    if (!g_clog) return;
    va_start(ap, fmt);
    adx_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    n = strlen(prefix) + strlen(buf) + 2;
    if (g_clog->len + n >= CORE_LOG_MAX) {
        if (!g_clog->full) {
            static const char tail[] = "... (report truncated)\n";
            g_clog->full = B_TRUE;
            if (g_clog->len + sizeof(tail) + 1 > g_clog->cap) {
                g_clog->cap = g_clog->len + sizeof(tail) + 1;
                g_clog->text = (char *)xrealloc(g_clog->text, g_clog->cap);
            }
            memcpy(g_clog->text + g_clog->len, tail, sizeof(tail));
            g_clog->len += sizeof(tail) - 1;
            if (g_log_hook) g_log_hook(0, "... (report truncated)");
        }
        return;
    }
    if (g_clog->len + n + 1 > g_clog->cap) {
        g_clog->cap = (g_clog->len + n + 1) * 2;
        g_clog->text = (char *)xrealloc(g_clog->text, g_clog->cap);
    }
    g_clog->len += (size_t)sprintf(g_clog->text + g_clog->len, "%s%s\n", prefix, buf);
    g_clog->lines++;
    if (g_log_hook) g_log_hook(level, buf);
}

#define DMS_HEADLEN        56
#define DMS_THLEN          20
#define DMS_TRACK_MAX      32000          /* maximum packed / unpacked track size */
#define DMS_SLACK          1024           /* a match may run past the end of the output */
#define DMS_STD_TRACKS     80             /* tracks 0..79 are disk data */
#define DMS_MAX_TRACKS     160            /* also 160 half-cylinder tracks of 5632 bytes */
#define DMS_TRACK_HALF     5632
#define DMS_REPAIR_BUDGET  400000         /* Candidate decodes allowed for archive repair: the only limit of the repairs, so that the result does not depend on the speed of the machine. */
#define DMS_BITS_TRIALS    40000          /* Candidate decodes allowed for bit repairs in one track. */
#define DMS_QUIET_WEIGHT   4              /* most wrong bits of a burst when the damage does not put the stream out of step */
#define DMS_TAIL_BITS      128            /* a right decode ends at most this many bits before the end of the packed data */
#define DMS_TEXT_SIZE      0x4000         /* largest dictionary (mask 0x3FFF) */
#define DMS_TRACK_DD       11264          /* one cylinder, DD: 2 x 11 x 512 */
#define DMS_TRACK_HD       22528
#define DMS_MAX_LOGGED     20             /* detailed error lines per archive */

/* True if the packed data are used up to a few bits before their end: what a right decode of a right stream does */
static Bool dms_tail_ok(long unread)
{
    return unread >= 0 && unread <= DMS_TAIL_BITS;
}

/* heavy */
#define DMS_NC             510
#define DMS_NPT            20
#define DMS_N1             510
#define DMS_OFFSET         253
/* deep */
#define DMS_F              60
#define DMS_THRESHOLD      2
#define DMS_N_CHAR         (256 - DMS_THRESHOLD + DMS_F)
#define DMS_T              (DMS_N_CHAR * 2 - 1)
#define DMS_R              (DMS_T - 1)
#define DMS_MAX_FREQ       0x8000

typedef struct {
    u8  text[DMS_TEXT_SIZE];                 /* dictionary shared by all the modes */
    u16 quick_loc, medium_loc, heavy_loc, deep_loc;
    int      deep_init;
    /* deep */
    u16 freq[DMS_T + 1], prnt[DMS_T + DMS_N_CHAR], son[DMS_T];
    /* heavy */
    u16 left[2 * DMS_NC - 1], right[2 * DMS_NC - 1 + 9];
    u8  c_len[DMS_NC], pt_len[DMS_NPT];
    u16 c_table[4096], pt_table[256];
    u16 lastlen, np;
    Bool     noclip, ptab_alt;                    /* the reading of the data of the attempt that is running (DMS_V_*) */
} dms_ctx_t;

/* bit reader: reads past the end give zero bits and are counted; a request for more bits than
 * are available is flagged: the decoders stop as soon as `bad` or too much `over` is seen */
typedef struct {
    const u8 *p, *end;
    u32 buf;
    unsigned cnt, over;
    Bool     bad;
} dms_bits_t;

static void dms_fill(dms_bits_t *b)
{
    while (b->cnt < 16) {
        u32 v = 0;
        if (b->p < b->end) v = *b->p++;
        else b->over++;
        b->buf = (b->buf << 8) | v;
        b->cnt += 8;
    }
}

static void dms_bits_init(dms_bits_t *b, const u8 *in, size_t len)
{
    b->p = in;
    b->end = in + len;
    b->buf = 0;
    b->cnt = 0;
    b->over = 0;
    b->bad = B_FALSE;
    dms_fill(b);
}

#define DMS_GETBITS(b, n) ((u16)((b)->buf >> ((b)->cnt - (unsigned)(n))))

static void dms_drop(dms_bits_t *b, unsigned n)
{
    if (n > b->cnt) { b->bad = B_TRUE; n = b->cnt; }
    b->cnt -= n;
    b->buf &= (1u << b->cnt) - 1u;
    dms_fill(b);
}

/* a legitimate stream asks for at most 3 bytes past its end (the refill) */
static Bool dms_bits_fail(const dms_bits_t *b) { return b->bad || b->over > 8; }

/* ---------- checksum and CRC16 ---------- */
static u16 dms_checksum(const u8 *m, size_t n)
{
    u16 u = 0;
    while (n--) u = (u16)(u + *m++);
    return u;
}


/* CRC-16/ARC (polynomial 0xA001 reflected, initial value 0). Table 0 is the classic one; tables 1 to 7 let eight bytes
 * go through at once. The tables are shared by the checks and by the repairs. */
static u16 g_dms_crc[8][256];

static void dms_crc_init(void)
{
    static Bool init = B_FALSE;
    unsigned i, k;
    if (init) return;
    for (i = 0; i < 256; i++) {
        unsigned c = i;
        for (k = 0; k < 8; k++) c = (c & 1u) ? (c >> 1) ^ 0xA001u : (c >> 1);
        g_dms_crc[0][i] = (u16)c;
    }
    for (k = 1; k < 8; k++)
        for (i = 0; i < 256; i++)
            g_dms_crc[k][i] = (u16)((g_dms_crc[k - 1][i] >> 8) ^ g_dms_crc[0][g_dms_crc[k - 1][i] & 0xFF]);
    init = B_TRUE;
}

static u16 dms_crc16(const u8 *m, size_t n)
{
    u16 c = 0;
    dms_crc_init();
    while (n >= 8) {                            /* eight bytes at once; the 16-bit state meets the first two only */
        c = (u16)(g_dms_crc[7][(m[0] ^ c) & 0xFF] ^ g_dms_crc[6][(m[1] ^ (c >> 8)) & 0xFF] ^ g_dms_crc[5][m[2]] ^
                  g_dms_crc[4][m[3]] ^ g_dms_crc[3][m[4]] ^ g_dms_crc[2][m[5]] ^ g_dms_crc[1][m[6]] ^
                  g_dms_crc[0][m[7]]);
        m += 8;
        n -= 8;
    }
    while (n--) c = (u16)((c >> 8) ^ g_dms_crc[0][(c ^ *m++) & 0xFF]);
    return c;
}


/* ---------- tables of MEDIUM and DEEP ---------- */
static const u8 dms_d_code[256] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
    0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
    0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
    0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
    0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09,
    0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B,
    0x0C, 0x0C, 0x0C, 0x0C, 0x0D, 0x0D, 0x0D, 0x0D, 0x0E, 0x0E, 0x0E, 0x0E, 0x0F, 0x0F, 0x0F, 0x0F,
    0x10, 0x10, 0x10, 0x10, 0x11, 0x11, 0x11, 0x11, 0x12, 0x12, 0x12, 0x12, 0x13, 0x13, 0x13, 0x13,
    0x14, 0x14, 0x14, 0x14, 0x15, 0x15, 0x15, 0x15, 0x16, 0x16, 0x16, 0x16, 0x17, 0x17, 0x17, 0x17,
    0x18, 0x18, 0x19, 0x19, 0x1A, 0x1A, 0x1B, 0x1B, 0x1C, 0x1C, 0x1D, 0x1D, 0x1E, 0x1E, 0x1F, 0x1F,
    0x20, 0x20, 0x21, 0x21, 0x22, 0x22, 0x23, 0x23, 0x24, 0x24, 0x25, 0x25, 0x26, 0x26, 0x27, 0x27,
    0x28, 0x28, 0x29, 0x29, 0x2A, 0x2A, 0x2B, 0x2B, 0x2C, 0x2C, 0x2D, 0x2D, 0x2E, 0x2E, 0x2F, 0x2F,
    0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F
};

static const u8 dms_d_len[256] = {
    0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
    0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
    0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
    0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
    0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
    0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
    0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
    0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
    0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
    0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06,
    0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06,
    0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06,
    0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
    0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
    0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
    0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08
};


/* ---------- decompressor state ---------- */
/* What a decoder reports besides its status: the bytes it wrote (a damaged track is still used as far as it could be
 * decoded), the anomalies it tolerated and how much of the packed data it left unread. */
#define DMS_Q_RLE_CLIP    1u    /* the last run of the RLE data was longer than the track: clipped */
#define DMS_Q_MATCH_CLIP  2u    /* the last match of HEAVY went past the end of the data: clipped */
#define DMS_Q_PTAB        4u    /* HEAVY: incomplete table of distances, every distance is "repeat the last one" */
#define DMS_Q_PTAB_ALT    8u    /* HEAVY: incomplete table of distances, read as a Huffman code (what is not assigned is symbol 0) */
#define DMS_Q_MATCH_PAST  16u   /* HEAVY: the last match went past the end of the data and was not clipped */

/* The readings of a HEAVY track. The default one clips the last match and reads an incomplete table of distances as
 * "repeat the last distance"; when its checksum is wrong the others are tried, in this order. */
#define DMS_V_NOCLIP      1u    /* the last match is completed: the dictionary advances by all of it */
#define DMS_V_PTAB_ALT    2u    /* an incomplete table of distances is read as a Huffman code */
typedef struct {
    size_t   got;               /* bytes written to the output (never more than the size asked for) */
    unsigned quirks;            /* DMS_Q_* */
    long     unread;            /* bits of the packed data not consumed (negative: read past its end); a right
                                 * decode of a right stream ends within a few bits of the end of the data */
} dms_out_t;

/* The state of every mode: the dictionaries and the tables are cleared (a track whose flags do not ask to keep them
 * starts from this state) */

static void dms_init_decrunchers(dms_ctx_t *x)
{
    x->quick_loc = 251;
    x->medium_loc = 0x3fbe;
    x->heavy_loc = 0;
    x->deep_loc = 0x3fc4;
    x->deep_init = 1;
    x->lastlen = 0;
    x->np = 0;
    x->noclip = x->ptab_alt = B_FALSE;
    memset(x->text, 0, 0x3fc8);
}


/* ---------- RLE (used by every mode but NOCOMP) ---------- */
/* A run longer than the room left in the output is clipped: some encoders write the last run of a track past its end,
 * and the checksum of the track decides. Returns 1 if the input ended before the output was full. */

static int dms_unpack_rle(const u8 *in, size_t inlen, u8 *out, size_t origsize, dms_out_t *o)
{
    const u8 *ie = in + inlen;
    u8 *start = out, *outend = out + origsize;
    int rc = 0;

    while (out < outend) {
        u8 a, b;
        unsigned n;
        if (in >= ie) { rc = 1; break; }
        a = *in++;
        if (a != 0x90) { *out++ = a; continue; }
        if (in >= ie) { rc = 1; break; }
        b = *in++;
        if (b == 0) { *out++ = a; continue; }
        if (in >= ie) { rc = 1; break; }
        a = *in++;
        if (b == 0xff) {
            if (ie - in < 2) { rc = 1; break; }
            n = ((unsigned)in[0] << 8) | in[1];
            in += 2;
        } else {
            n = b;
        }
        if ((size_t)(outend - out) < n) {
            n = (unsigned)(outend - out);
            o->quirks |= DMS_Q_RLE_CLIP;
        }
        memset(out, a, n);
        out += n;
    }
    o->got = (size_t)(out - start);
    o->unread = 8 * (long)(ie - in);
    return rc;
}


/* bits of the input that a bit-reader decoder did not consume (negative: it read past the end) */

static long dms_unread_bits(const dms_bits_t *b, const u8 *in, size_t inlen)
{
    return 8 * (long)inlen - (8 * ((long)(b->p - in) + (long)b->over) - (long)b->cnt);
}


/* bytes written by a dictionary decoder: a final match may run a few bytes past the end (DMS_SLACK) */

static size_t dms_written(const u8 *start, const u8 *out, size_t origsize)
{
    size_t n = (size_t)(out - start);
    return n < origsize ? n : origsize;
}


/* ---------- QUICK ---------- */

static int dms_unpack_quick(dms_ctx_t *x, const u8 *in, size_t inlen, u8 *out,
                            u16 origsize, dms_out_t *o)
{
    dms_bits_t b;
    u8 *start = out, *outend = out + origsize;
    u16 i, j;

    dms_bits_init(&b, in, inlen);
    while (out < outend && !dms_bits_fail(&b)) {
        if (DMS_GETBITS(&b, 1) != 0) {
            dms_drop(&b, 1);
            *out++ = x->text[x->quick_loc++ & 0xff] = (u8)DMS_GETBITS(&b, 8);
            dms_drop(&b, 8);
        } else {
            dms_drop(&b, 1);
            j = (u16)(DMS_GETBITS(&b, 2) + 2);
            dms_drop(&b, 2);
            i = (u16)(x->quick_loc - DMS_GETBITS(&b, 8) - 1);
            dms_drop(&b, 8);
            while (j--) *out++ = x->text[x->quick_loc++ & 0xff] = x->text[i++ & 0xff];
        }
    }
    o->got = dms_written(start, out, origsize);
    o->unread = dms_unread_bits(&b, in, inlen);
    if (out < outend) return 1;                    /* a failed read: the position in the dictionary stays */
    x->quick_loc = (u16)((x->quick_loc + 5) & 0xff);
    return dms_bits_fail(&b) ? 1 : 0;
}


/* ---------- MEDIUM ---------- */

static int dms_unpack_medium(dms_ctx_t *x, const u8 *in, size_t inlen, u8 *out,
                             u16 origsize, dms_out_t *o)
{
    dms_bits_t b;
    u8 *start = out, *outend = out + origsize;
    u16 i, j, c;
    u8 u;

    dms_bits_init(&b, in, inlen);
    while (out < outend && !dms_bits_fail(&b)) {
        if (DMS_GETBITS(&b, 1) != 0) {
            dms_drop(&b, 1);
            *out++ = x->text[x->medium_loc++ & 0x3fff] = (u8)DMS_GETBITS(&b, 8);
            dms_drop(&b, 8);
        } else {
            dms_drop(&b, 1);
            c = DMS_GETBITS(&b, 8);
            dms_drop(&b, 8);
            j = (u16)(dms_d_code[c] + 3);
            u = dms_d_len[c];
            c = (u16)(((c << u) | DMS_GETBITS(&b, u)) & 0xff);
            dms_drop(&b, u);
            u = dms_d_len[c];
            c = (u16)((dms_d_code[c] << 8) | (((c << u) | DMS_GETBITS(&b, u)) & 0xff));
            dms_drop(&b, u);
            i = (u16)(x->medium_loc - c - 1);
            while (j--) *out++ = x->text[x->medium_loc++ & 0x3fff] = x->text[i++ & 0x3fff];
        }
    }
    o->got = dms_written(start, out, origsize);
    o->unread = dms_unread_bits(&b, in, inlen);
    if (out < outend) return 1;
    x->medium_loc = (u16)((x->medium_loc + 66) & 0x3fff);
    return dms_bits_fail(&b) ? 1 : 0;
}


/* ---------- DEEP (LZ + dynamic Huffman) ---------- */
static void dms_deep_init_tabs(dms_ctx_t *x)
{
    u16 i, j;
    for (i = 0; i < DMS_N_CHAR; i++) {
        x->freq[i] = 1;
        x->son[i] = (u16)(i + DMS_T);
        x->prnt[i + DMS_T] = i;
    }
    i = 0;
    j = DMS_N_CHAR;
    while (j <= DMS_R) {
        x->freq[j] = (u16)(x->freq[i] + x->freq[i + 1]);
        x->son[j] = i;
        x->prnt[i] = x->prnt[i + 1] = j;
        i = (u16)(i + 2);
        j++;
    }
    x->freq[DMS_T] = 0xffff;
    x->prnt[DMS_R] = 0;
    x->deep_init = 0;
}

static void dms_deep_reconst(dms_ctx_t *x)
{
    u16 i, j, k, f, l;

    j = 0;
    for (i = 0; i < DMS_T; i++) {
        if (x->son[i] >= DMS_T) {
            x->freq[j] = (u16)((x->freq[i] + 1) / 2);
            x->son[j] = x->son[i];
            j++;
        }
    }
    for (i = 0, j = DMS_N_CHAR; j < DMS_T; i = (u16)(i + 2), j++) {
        k = (u16)(i + 1);
        f = x->freq[j] = (u16)(x->freq[i] + x->freq[k]);
        for (k = (u16)(j - 1); f < x->freq[k]; k--) { }
        k++;
        l = (u16)((j - k) * 2);
        memmove(&x->freq[k + 1], &x->freq[k], (size_t)l);
        x->freq[k] = f;
        memmove(&x->son[k + 1], &x->son[k], (size_t)l);
        x->son[k] = i;
    }
    for (i = 0; i < DMS_T; i++) {
        if ((k = x->son[i]) >= DMS_T) {
            x->prnt[k] = i;
        } else {
            x->prnt[k] = x->prnt[k + 1] = i;
        }
    }
}

static void dms_deep_update(dms_ctx_t *x, u16 c)
{
    u16 i, j, k, l;

    if (x->freq[DMS_R] == DMS_MAX_FREQ) dms_deep_reconst(x);
    c = x->prnt[c + DMS_T];
    do {
        k = ++x->freq[c];
        if (k > x->freq[l = (u16)(c + 1)]) {
            while (k > x->freq[++l]) { }
            l--;
            x->freq[c] = x->freq[l];
            x->freq[l] = k;
            i = x->son[c];
            x->prnt[i] = l;
            if (i < DMS_T) x->prnt[i + 1] = l;
            j = x->son[l];
            x->son[l] = i;
            x->prnt[j] = c;
            if (j < DMS_T) x->prnt[j + 1] = c;
            x->son[c] = j;
            c = l;
        }
    } while ((c = x->prnt[c]) != 0);
}

static u16 dms_deep_decode_char(dms_ctx_t *x, dms_bits_t *b)
{
    u16 c = x->son[DMS_R];
    while (c < DMS_T) {
        c = x->son[c + DMS_GETBITS(b, 1)];
        dms_drop(b, 1);
    }
    c = (u16)(c - DMS_T);
    dms_deep_update(x, c);
    return c;
}

static u16 dms_deep_decode_pos(dms_bits_t *b)
{
    u16 i, j, c;
    i = DMS_GETBITS(b, 8);
    dms_drop(b, 8);
    c = (u16)(dms_d_code[i] << 8);
    j = dms_d_len[i];
    i = (u16)(((i << j) | DMS_GETBITS(b, j)) & 0xff);
    dms_drop(b, j);
    return (u16)(c | i);
}



static int dms_unpack_deep(dms_ctx_t *x, const u8 *in, size_t inlen, u8 *out,
                           u16 origsize, dms_out_t *o)
{
    dms_bits_t b;
    u8 *start = out, *outend = out + origsize;
    u16 i, j, c;

    dms_bits_init(&b, in, inlen);
    if (x->deep_init) dms_deep_init_tabs(x);
    while (out < outend && !dms_bits_fail(&b)) {
        c = dms_deep_decode_char(x, &b);
        if (c < 256) {
            *out++ = x->text[x->deep_loc++ & 0x3fff] = (u8)c;
        } else {
            j = (u16)(c - 255 + DMS_THRESHOLD);
            i = (u16)(x->deep_loc - dms_deep_decode_pos(&b) - 1);
            while (j--) *out++ = x->text[x->deep_loc++ & 0x3fff] = x->text[i++ & 0x3fff];
        }
    }
    o->got = dms_written(start, out, origsize);
    o->unread = dms_unread_bits(&b, in, inlen);
    if (out < outend) return 1;
    x->deep_loc = (u16)((x->deep_loc + 60) & 0x3fff);
    return dms_bits_fail(&b) ? 1 : 0;
}


/* ---------- HEAVY 1 / 2 (LZ + static Huffman, from UNIX LHA) ---------- */
typedef struct {
    i16             c;
    u16        n, tblsiz, len, depth, maxdepth, avail, codeword, bit, taberr;
    u16       *tbl, *left, *right;
    const u8  *blen;
} dms_mk_t;

/* Builds the decoding table of a canonical Huffman code, walking the tree of the code lengths: the first `tablebits`
 * bits of the stream index the table; a longer code goes on in the nodes left[] / right[] (indices from the number of
 * symbols up). Sets taberr for an over-subscribed code, a code that is too deep or too many nodes. */

static u16 dms_mktbl(dms_mk_t *m)
{
    u16 i = 0;

    if (m->taberr) return 0;
    if (m->len == m->depth) {
        while (++m->c < (int)m->n)
            if (m->blen[m->c] == m->len) {
                i = m->codeword;
                m->codeword = (u16)(m->codeword + m->bit);
                if (m->codeword > m->tblsiz) {
                    m->taberr = 1;
                    return 0;
                }
                while (i < m->codeword) m->tbl[i++] = (u16)m->c;
                return (u16)m->c;
            }
        m->c = -1;
        m->len++;
        m->bit = (u16)(m->bit >> 1);
    }
    m->depth++;
    if (m->depth < m->maxdepth) {
        dms_mktbl(m);
        dms_mktbl(m);
    } else if (m->depth > 32) {
        m->taberr = 2;
        return 0;
    } else {
        if ((i = m->avail++) >= 2 * m->n - 1) {
            m->taberr = 3;
            return 0;
        }
        m->left[i] = dms_mktbl(m);
        m->right[i] = dms_mktbl(m);
        if (m->codeword >= m->tblsiz) {
            m->taberr = 4;
            return 0;
        }
        if (m->depth == m->maxdepth) m->tbl[m->codeword++] = i;
    }
    m->depth--;
    return i;
}


/* The table of nchar symbols with lengths bitlen[]: returns 0, or an error number if the code is not complete or cannot
 * be built */

static u16 dms_make_table(dms_ctx_t *x, u16 nchar, const u8 *bitlen,
                               u16 tablebits, u16 *table)
{
    dms_mk_t m;
    memset(&m, 0, sizeof(m));
    m.n = m.avail = nchar;
    m.blen = bitlen;
    m.tbl = table;
    m.left = x->left;
    m.right = x->right;
    m.tblsiz = (u16)(1U << tablebits);
    m.bit = (u16)(m.tblsiz / 2);
    m.maxdepth = (u16)(tablebits + 1);
    m.depth = m.len = 1;
    m.c = -1;
    dms_mktbl(&m);                                 /* left subtree */
    if (m.taberr) return m.taberr;
    dms_mktbl(&m);                                 /* right subtree */
    if (m.taberr) return m.taberr;
    if (m.codeword != m.tblsiz) return 5;
    return 0;
}



static int dms_heavy_read_tree_c(dms_ctx_t *x, dms_bits_t *b)
{
    u16 i, n;
    n = DMS_GETBITS(b, 9);
    dms_drop(b, 9);
    if (n > 0) {
        if (n > DMS_NC) return 1;                  /* more lengths than c_len holds */
        for (i = 0; i < n; i++) {
            x->c_len[i] = (u8)DMS_GETBITS(b, 5);
            dms_drop(b, 5);
        }
        for (i = n; i < DMS_NC; i++) x->c_len[i] = 0;
        if (dms_make_table(x, DMS_NC, x->c_len, 12, x->c_table)) return 1;
    } else {
        n = DMS_GETBITS(b, 9);
        dms_drop(b, 9);
        if (n >= DMS_NC) return 1;                 /* the one symbol of the table is not a symbol */
        for (i = 0; i < DMS_NC; i++) x->c_len[i] = 0;
        for (i = 0; i < 4096; i++) x->c_table[i] = n;
    }
    return 0;
}


/* Decoding table of a canonical Huffman code (lengths in bitlen[0..nchar-1]) that may leave part of the code space
 * unassigned: what is not assigned decodes as symbol 0. The first `tablebits` bits of the stream index `table`; a longer
 * code goes on in the nodes left[] / right[] (indices from nchar up). Returns 0, or an error number for an
 * over-subscribed code, a length the decoders cannot read or too many nodes. */
static int dms_make_table_inc(dms_ctx_t *x, u16 nchar, const u8 *bitlen,
                          u16 tablebits, u16 *table)
{
    u32 count[32], next[32], code;
    u64 kraft = 0;
    u16 tblsiz = (u16)(1U << tablebits), avail = nchar, s, k, i;
    const u16 NONE = 0xFFFF;
    const unsigned maxlen = tablebits + 16u;                   /* the decoders read 16 bits after the table bits */

    memset(count, 0, sizeof(count));
    for (s = 0; s < nchar; s++) {
        if (bitlen[s] > maxlen) return 1;
        count[bitlen[s]]++;
    }
    count[0] = 0;
    for (i = 1; i <= maxlen; i++) kraft += (u64)count[i] << (maxlen - i);
    if (kraft > ((u64)1 << maxlen)) return 2;             /* more codes than the code space holds */
    code = 0;
    for (i = 1; i <= maxlen; i++) {
        next[i] = code;
        code = (code + count[i]) << 1;
    }
    for (k = 0; k < tblsiz; k++) table[k] = NONE;
    for (s = 0; s < nchar; s++) {
        unsigned len = bitlen[s];
        u32 c;
        if (len == 0) continue;
        c = next[len]++;
        if (len <= tablebits) {
            u32 from = c << (tablebits - len), to = (c + 1) << (tablebits - len);
            for (; from < to; from++) table[from] = s;
        } else {
            u16 node = table[c >> (len - tablebits)];
            int pos;
            if (node == NONE) {
                if (avail >= 2 * nchar - 1) return 3;
                node = avail++;
                x->left[node] = x->right[node] = NONE;
                table[c >> (len - tablebits)] = node;
            } else if (node < nchar) {
                return 4;                                      /* a shorter code is the prefix of this one */
            }
            for (pos = (int)(len - tablebits) - 1; pos >= 0; pos--) {
                u16 *slot = ((c >> pos) & 1u) ? &x->right[node] : &x->left[node];
                if (pos == 0) {
                    *slot = s;
                } else {
                    if (*slot == NONE) {
                        if (avail >= 2 * nchar - 1) return 3;
                        *slot = avail;
                        x->left[avail] = x->right[avail] = NONE;
                        avail++;
                    } else if (*slot < nchar) {
                        return 4;
                    }
                    node = *slot;
                }
            }
        }
    }
    for (k = 0; k < tblsiz; k++) if (table[k] == NONE) table[k] = 0;
    for (i = nchar; i < avail; i++) {
        if (x->left[i] == NONE) x->left[i] = 0;
        if (x->right[i] == NONE) x->right[i] = 0;
    }
    return 0;
}

/* The table of distances. An incomplete table (its lengths do not fill the code space) cannot be built: it is read as
 * "repeat the last distance, no bits" (DMS_Q_PTAB), which gives the right data for a fill made of one long match always at
 * the same distance; the checksum of the track tells whether that was the right reading; if it was not, the table is read as a Huffman code in
 * which what is not assigned is symbol 0 (ptab_alt). */

static int dms_heavy_read_tree_p(dms_ctx_t *x, dms_bits_t *b, dms_out_t *o)
{
    u16 i, n;
    unsigned kraft = 0;
    n = DMS_GETBITS(b, 5);
    dms_drop(b, 5);
    if (n > 0) {
        if (n > DMS_NPT) return 1;                 /* more lengths than pt_len holds */
        for (i = 0; i < n; i++) {
            x->pt_len[i] = (u8)DMS_GETBITS(b, 4);
            dms_drop(b, 4);
        }
        for (i = n; i < x->np; i++) x->pt_len[i] = 0;
        for (i = 0; i < x->np; i++)
            if (x->pt_len[i]) kraft += 1u << (16 - x->pt_len[i]);
        if (kraft < 0x10000u && x->ptab_alt) {
            /* an incomplete table: the other reading (see above) */
            o->quirks |= DMS_Q_PTAB_ALT;
            if (dms_make_table_inc(x, x->np, x->pt_len, 8, x->pt_table)) return 1;
        } else if (kraft < 0x10000u) {
            /* an incomplete table: see above */
            for (i = 0; i < x->np; i++) x->pt_len[i] = 0;
            for (i = 0; i < 256; i++) x->pt_table[i] = (u16)(x->np - 1);
            o->quirks |= DMS_Q_PTAB;
        } else if (dms_make_table(x, x->np, x->pt_len, 8, x->pt_table)) {
            return 1;
        }
    } else {
        n = DMS_GETBITS(b, 5);
        dms_drop(b, 5);
        if (n >= x->np) return 1;                  /* the one symbol of the table is not a distance symbol */
        for (i = 0; i < x->np; i++) x->pt_len[i] = 0;
        for (i = 0; i < 256; i++) x->pt_table[i] = n;
    }
    return 0;
}



/* returns the symbol, or 0xFFFF on a corrupt tree */
static u16 dms_heavy_decode_c(dms_ctx_t *x, dms_bits_t *b)
{
    u16 i, j, m;

    j = x->c_table[DMS_GETBITS(b, 12)];
    if (j < DMS_N1) {
        dms_drop(b, x->c_len[j]);
    } else {
        dms_drop(b, 12);
        i = DMS_GETBITS(b, 16);
        m = 0x8000;
        do {
            if (m == 0) return 0xFFFF;
            j = (i & m) ? x->right[j] : x->left[j];
            m = (u16)(m >> 1);
        } while (j >= DMS_N1);
        if (x->c_len[j] < 12) return 0xFFFF;
        dms_drop(b, (unsigned)x->c_len[j] - 12u);
    }
    return j;
}

static u16 dms_heavy_decode_p(dms_ctx_t *x, dms_bits_t *b)
{
    u16 i, j, m;

    j = x->pt_table[DMS_GETBITS(b, 8)];
    if (j < x->np) {
        dms_drop(b, x->pt_len[j]);
    } else {
        dms_drop(b, 8);
        i = DMS_GETBITS(b, 16);
        m = 0x8000;
        do {
            if (m == 0) return 0xFFFF;
            j = (i & m) ? x->right[j] : x->left[j];
            m = (u16)(m >> 1);
        } while (j >= x->np);
        if (x->pt_len[j] < 8) return 0xFFFF;
        dms_drop(b, (unsigned)x->pt_len[j] - 8u);
    }
    if (j != x->np - 1) {
        if (j > 0) {
            i = (u16)(j - 1);
            j = (u16)(DMS_GETBITS(b, i) | (1U << (j - 1)));
            dms_drop(b, i);
        }
        x->lastlen = j;
    }
    return x->lastlen;
}


/* A match that would go past the end of the data is clipped, and the dictionary advances only by the bytes really
 * written (with x->noclip the match is completed instead, into the slack of the buffer, and the dictionary advances by all
 * of it). Returns 1 on damaged data (the tables, a code, the end of the input). */

static int dms_unpack_heavy(dms_ctx_t *x, const u8 *in, size_t inlen, u8 *out,
                            u8 flags, u16 origsize, dms_out_t *o)
{
    dms_bits_t b;
    u8 *start = out, *outend = out + origsize;
    u16 j, i, c, bitmask;
    Bool bad = B_FALSE;

    if (flags & 8) { x->np = 15; bitmask = 0x1fff; }   /* Heavy 2: 8 KiB dictionary */
    else           { x->np = 14; bitmask = 0x0fff; }   /* Heavy 1: 4 KiB dictionary */
    dms_bits_init(&b, in, inlen);
    if ((flags & 2) && (dms_heavy_read_tree_c(x, &b) || dms_heavy_read_tree_p(x, &b, o))) {
        o->got = 0;
        o->unread = dms_unread_bits(&b, in, inlen);
        return 1;
    }
    while (out < outend) {
        if (dms_bits_fail(&b)) { bad = B_TRUE; break; }
        c = dms_heavy_decode_c(x, &b);
        if (c == 0xFFFF) { bad = B_TRUE; break; }
        if (c < 256) {
            *out++ = x->text[x->heavy_loc++ & bitmask] = (u8)c;
        } else {
            u16 p = dms_heavy_decode_p(x, &b);
            if (p == 0xFFFF) { bad = B_TRUE; break; }
            j = (u16)(c - DMS_OFFSET);
            i = (u16)(x->heavy_loc - p - 1);
            if (j > (size_t)(outend - out)) {
                if (x->noclip) {
                    o->quirks |= DMS_Q_MATCH_PAST;                 /* completed, into the slack of the buffer */
                } else {
                    j = (u16)(outend - out);
                    o->quirks |= DMS_Q_MATCH_CLIP;
                }
            }
            while (j--) *out++ = x->text[x->heavy_loc++ & bitmask] = x->text[i++ & bitmask];
        }
    }
    o->got = (size_t)(out - start);
    o->unread = dms_unread_bits(&b, in, inlen);
    return bad || dms_bits_fail(&b) ? 1 : 0;
}


/* ---------- one track ---------- */
/* The first stage of the modes with a dictionary (QUICK, MEDIUM, DEEP, HEAVY1/2). */

static int dms_stage1(dms_ctx_t *x, unsigned cmode, const u8 *b1, size_t pklen1, u8 *b2,
                      u16 pklen2, u8 flags, dms_out_t *m)
{
    switch (cmode) {
    case 2:  return dms_unpack_quick(x, b1, pklen1, b2, pklen2, m);
    case 3:  return dms_unpack_medium(x, b1, pklen1, b2, pklen2, m);
    case 4:  return dms_unpack_deep(x, b1, pklen1, b2, pklen2, m);
    default: return dms_unpack_heavy(x, b1, pklen1, b2, cmode == 5 ? (u8)(flags & 7) : (u8)(flags | 8),
                                     pklen2, m);
    }
}


/* b1: packed track (pklen1 bytes); the unpacked track is returned in b2 (unpklen bytes). Both buffers have
 * DMS_TRACK_MAX + DMS_SLACK bytes. Returns 0 (decoded), 1 (damaged or too short data: b2 holds what could be decoded,
 * the rest is zero) or 2 (unknown mode: b2 not valid). With 1 and 2 the state of the decompressor is not reset. *o:
 * bytes of b2 really decoded, anomalies tolerated, packed bits left unread. The RLE stage reads all that the first
 * stage produced, also what a last match put past pklen2. */

static int dms_unpack_track(dms_ctx_t *x, u8 *b1, size_t pklen1, u8 *b2,
                            u16 pklen2, u16 unpklen, u8 cmode, u8 flags, dms_out_t *o)
{
    dms_out_t m = { 0, 0, 0 };                     /* first stage */
    int rc = 0;

    o->got = 0;
    o->quirks = 0;
    o->unread = 0;
    switch (cmode) {
    case 0:                                        /* NOCOMP */
        o->got = pklen1 < unpklen ? pklen1 : unpklen;
        memcpy(b2, b1, o->got);
        rc = pklen1 < unpklen;
        o->unread = 8 * ((long)pklen1 - (long)o->got);
        break;
    case 1:                                        /* SIMPLE */
        rc = dms_unpack_rle(b1, pklen1, b2, unpklen, o);
        break;
    case 2: case 3: case 4: case 5: case 6:        /* QUICK, MEDIUM, DEEP, HEAVY 1, HEAVY 2 */
        rc = dms_stage1(x, cmode, b1, pklen1, b2, pklen2, flags, &m);
        o->quirks = m.quirks;
        o->unread = m.unread;
        if (cmode >= 5 && !(flags & 4)) {          /* HEAVY: RLE only if this flag is set */
            o->got = m.got < unpklen ? m.got : unpklen;
            if (m.got < unpklen) rc = 1;
        } else {                                   /* RLE over the bytes the first stage wrote */
            dms_out_t r2 = { 0, 0, 0 };
            rc |= dms_unpack_rle(b2, m.got, b1, unpklen, &r2);
            o->got = r2.got;
            o->quirks |= r2.quirks;
            memcpy(b2, b1, o->got);
        }
        break;
    default:
        return 2;                                  /* unknown mode */
    }
    if (o->got < unpklen) memset(b2 + o->got, 0, unpklen - o->got);
    if (rc) return 1;
    if (!(flags & 1)) dms_init_decrunchers(x);
    return 0;
}



static const char *dms_mode_name(unsigned m)
{
    static const char *n[7] = { "NOCOMP", "SIMPLE", "QUICK", "MEDIUM", "DEEP", "HEAVY1", "HEAVY2" };
    return m < 7 ? n[m] : "unknown";
}

/* ---------- archive ---------- */
/* "DMS!", the 56-byte archive header and the header of a first track ("TR"): a file that is only a header
 * (56 bytes: valid header CRC, no track) has no disk in it and is not a DMS */
/* "TR" and sane sizes: the structural checks of a track header that do not need the CRC. */
static Bool dms_hdr_sane(const u8 *t)
{
    return t[0] == 'T' && t[1] == 'R' && (((unsigned)t[6] << 8) | t[7]) <= DMS_TRACK_MAX &&
           (((unsigned)t[8] << 8) | t[9]) <= DMS_TRACK_MAX && (((unsigned)t[10] << 8) | t[11]) <= DMS_TRACK_MAX;
}

static Bool dms_is_signature(const u8 *d, size_t avail, u64 fsize)
{
    Bool sig, tr;
    if (avail < DMS_HEADLEN + 2 || fsize < DMS_HEADLEN + DMS_THLEN) return B_FALSE;
    sig = d[0] == 'D' && d[1] == 'M' && d[2] == 'S' && d[3] == '!';
    tr = d[DMS_HEADLEN] == 'T' && d[DMS_HEADLEN + 1] == 'R';
    if (sig && tr) return B_TRUE;
    /* a damaged archive: the signature and the CRC of the archive header are right (the first track header is
     * damaged), or the first track header is right (the signature or the archive header is damaged) */
    if (sig)
        return dms_crc16(d + 4, DMS_HEADLEN - 6) == (u16)(((unsigned)d[DMS_HEADLEN - 2] << 8) | d[DMS_HEADLEN - 1]);
    if (tr && avail >= DMS_HEADLEN + DMS_THLEN)
        return dms_crc16(d + DMS_HEADLEN, DMS_THLEN - 2) ==
                   (u16)(((unsigned)d[DMS_HEADLEN + 18] << 8) | d[DMS_HEADLEN + 19]) &&
               dms_hdr_sane(d + DMS_HEADLEN);
    return B_FALSE;
}

/* error line, limited to DMS_MAX_LOGGED per archive (a damaged track spoils the following ones) */
static void dms_log_error(unsigned *shown, const char *fmt, ...) PRINTF_LIKE(2, 3);
static void dms_log_error(unsigned *shown, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    if (*shown >= DMS_MAX_LOGGED) { (*shown)++; return; }
    (*shown)++;
    va_start(ap, fmt);
    adx_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    core_log_line(1, "%s", buf);
}




/* First valid track header ("TR", header CRC, sane sizes) at or after `from`: where a damaged archive goes on */
/* a valid track header at t (20 bytes): "TR", sane sizes and the right CRC of its first 18 bytes */
static Bool dms_header_ok(const u8 *t)
{
    return dms_hdr_sane(t) && dms_crc16(t, DMS_THLEN - 2) == (u16)(((unsigned)t[18] << 8) | t[19]);
}

/* Whether d[pos] contains a valid track header; used by dms_resync at each offset. */
static Bool dms_header_at(const u8 *d, u64 size, u64 pos)
{
    return pos + DMS_THLEN <= size && dms_header_ok(d + pos);
}

static Bool dms_resync(const u8 *data, u64 size, u64 from, u64 *found)
{
    u64 i;
    for (i = from; i + DMS_THLEN <= size; i++) {
        const u8 *t = (const u8 *)memchr(data + i, 'T', (size_t)(size - DMS_THLEN + 1 - i));
        if (!t) return B_FALSE;
        i = (u64)(t - data);
        if (dms_header_at(data, size, i)) { *found = i; return B_TRUE; }
    }
    return B_FALSE;
}

/*
 * A track header (20 bytes) that does not start with "TR" or whose CRC is wrong: one damaged byte (or only
 * the CRC field) is searched. A candidate must have the right CRC and sane sizes, and is accepted if the track
 * number is the expected one or if the data it announces end at a valid track header (or at the end of the
 * archive). Among several candidates the one that satisfies both is taken; with one that satisfies only the
 * consistency check, only if it is the only candidate.
 */

/* CRC-16 is linear: dms_hz[p][e] is the CRC of the 18 header bytes that are all zero but e at position p, and
 * dms_hrev inverts it (injective for a position: CRC-16 detects every burst of 16 bits or less) */
static u16 dms_hz[DMS_THLEN - 2][256];
/* inverse of dms_hz, as a small open-addressing hash table (a full 18 x 65536 table would be 2.3 MB).
 * An entry packs z in bits 0-15, p in bits 16-20 and e in bits 24-31; 0 means a free slot (e is never 0) */
#define DMS_HREV_SIZE 8192u
static u32 dms_hrev_tab[DMS_HREV_SIZE];

static unsigned dms_hrev_slot(unsigned p, unsigned z)
{
    return ((z * 2654435761u) ^ (p * 40503u)) >> 7 & (DMS_HREV_SIZE - 1);
}

/* the byte e (1..255) that put at position p changes the CRC of the zero header by z, or 0 if there is none */
static unsigned dms_hrev(unsigned p, u16 z)
{
    unsigned h = dms_hrev_slot(p, z);
    while (dms_hrev_tab[h]) {
        u32 v = dms_hrev_tab[h];
        if ((v & 0xFFFFu) == z && ((v >> 16) & 31u) == p) return v >> 24;
        h = (h + 1) & (DMS_HREV_SIZE - 1);
    }
    return 0;
}

static void dms_hz_init(void)
{
    static Bool done = B_FALSE;
    unsigned p, e;
    if (done) return;
    for (p = 0; p < DMS_THLEN - 2; p++)
        for (e = 1; e < 256; e++) {
            u8 v[DMS_THLEN - 2];
            u16 z;
            unsigned h;
            memset(v, 0, sizeof(v));
            v[p] = (u8)e;
            z = dms_crc16(v, sizeof(v));
            dms_hz[p][e] = z;
            if (dms_hrev(p, z)) continue;                 /* cannot happen: CRC-16 detects every burst of 16 bits */
            h = dms_hrev_slot(p, z);
            while (dms_hrev_tab[h]) h = (h + 1) & (DMS_HREV_SIZE - 1);
            dms_hrev_tab[h] = ((u32)e << 24) | (p << 16) | z;
        }
    done = B_TRUE;
}

typedef struct { u8 best[DMS_THLEN]; int score; unsigned nbest; } dms_hfix_t;

/*
 * Scores a candidate header c (its CRC is right): the track number must be the expected one (else the candidate is
 * dropped); then +1 if the data it announces end at a valid track header (or at the end of the archive), +4 if the
 * CRC of those data is the one in the candidate (the strongest validation condition: it rejects candidates that alter the
 * length or the CRC field). The best candidate is taken only if it is the only one with that score.
 */
static void dms_hfix_consider(dms_hfix_t *f, const u8 *c, const u8 *data, u64 size, u64 pos,
                              unsigned expect)
{
    u64 end;
    unsigned pk1;
    int score = 2;
    if (!dms_hdr_sane(c) || c[13] > 6 || (((unsigned)c[2] << 8) | c[3]) != expect) return;
    pk1 = ((unsigned)c[6] << 8) | c[7];
    end = pos + DMS_THLEN + pk1;
    if (end == size || (end < size && dms_header_at(data, size, end))) score += 1;
    if (end <= size && dms_crc16(data + pos + DMS_THLEN, pk1) == (u16)(((unsigned)c[16] << 8) | c[17])) score += 4;
    if (score > f->score) { f->score = score; f->nbest = 1; memcpy(f->best, c, DMS_THLEN); }
    else if (score == f->score && memcmp(f->best, c, DMS_THLEN) != 0) f->nbest++;
}

static Bool dms_fix_header(const u8 *data, u64 size, u64 pos, unsigned expect, u8 out[DMS_THLEN])
{
    u8 h[DMS_THLEN], c[DMS_THLEN];
    dms_hfix_t fc, fa;                                    /* only the CRC field damaged / bytes of the content damaged */
    const dms_hfix_t *pick = NULL;
    unsigned p, q, v, stored;
    u16 delta, cr;

    dms_hz_init();
    memcpy(h, data + pos, DMS_THLEN);
    stored = ((unsigned)h[18] << 8) | h[19];
    delta = (u16)(dms_crc16(h, DMS_THLEN - 2) ^ stored);
    memset(&fc, 0, sizeof(fc));
    memset(&fa, 0, sizeof(fa));

    memcpy(c, h, DMS_THLEN);
    cr = dms_crc16(c, DMS_THLEN - 2);
    c[18] = (u8)(cr >> 8);
    c[19] = (u8)cr;
    dms_hfix_consider(&fc, c, data, size, pos, expect);
    if (delta != 0) {
        for (p = 0; p < DMS_THLEN - 2; p++) {             /* one damaged byte: the value that satisfies the CRC */
            unsigned e = dms_hrev(p, delta);
            if (!e) continue;
            memcpy(c, h, DMS_THLEN);
            c[p] ^= (u8)e;
            dms_hfix_consider(&fa, c, data, size, pos, expect);
        }
        if (fa.score < 3 && fc.score < 3) {               /* two damaged bytes (the "TR" included) */
            for (p = 0; p < DMS_THLEN - 2; p++)
                for (q = p + 1; q < DMS_THLEN - 2; q++)
                    for (v = 1; v < 256; v++) {
                        unsigned e2 = dms_hrev(q, (u16)(delta ^ dms_hz[p][v]));
                        if (!e2) continue;
                        memcpy(c, h, DMS_THLEN);
                        c[p] ^= (u8)v;
                        c[q] ^= (u8)e2;
                        dms_hfix_consider(&fa, c, data, size, pos, expect);
                    }
        }
    }
    /* a damaged byte of the content that the stored CRC points at is far more likely than a damaged CRC field that
     * happens to leave every other check satisfied; if the content candidates are ambiguous, the one that changes
     * the least (the CRC field alone) is taken */
    if (fa.score && fa.score >= fc.score && fa.nbest == 1) pick = &fa;
    else if (fc.score && fc.score >= fa.score) pick = &fc;
    if (!pick) return B_FALSE;
    memcpy(out, pick->best, DMS_THLEN);
    return B_TRUE;
}


/* ---------- decoding of one track with verification ---------- */
typedef struct {
    dms_ctx_t *x;                  /* decompressor state (in/out) */
    dms_ctx_t *xs, *xp, *xr;       /* snapshots: before the track, after the first attempt, before a repair */
    u8   *b1, *b2, *cand;     /* work buffers of DMS_TRACK_MAX + DMS_SLACK bytes */
    u8   *keep;               /* the output of the first attempt while the second one runs */
    Bool       unsure;             /* the dictionary may differ from the encoder's */
    unsigned   pklen2, unpklen, cmode, flags, usum;
    size_t     got;                /* result: bytes of b2 really decoded (the rest is zero) */
    unsigned   quirks;             /* result: DMS_Q_* anomalies tolerated by the attempt kept in b2 */
    long       unread;             /* result: bits of the packed data not consumed (see dms_out_t) */
    Bool       enc;                /* the packed data is encrypted; k0 is the key at the start of the track */
    u16   k0;
    Bool       ambiguous;          /* result of dms_find_key: another key gives the right checksum too */
    Bool       weakkey;            /* result of dms_find_key: the key gives the right checksum, but the packed data do not end
                                    * where the unpacked data end (the stream must be fully consumed) */
    Bool       rep_skipped;        /* result of dms_repair_multi: a class of candidates with fewer wrong bits than the one that
                                    * gave the correction exceeded the per-track candidate-decode budget and was skipped */
    Bool       loud;               /* unpacked as it is, the data lose the end of the packed data (the stream is out of step) */
    unsigned   rep_ambig;          /* result of the repairs of one byte in NOCOMP and SIMPLE: how many different repairs fit the CRC
                                    * and the checksum when more than one did (none is applied) */
    struct {                       /* the repairs of one lost, extra or wrong byte that fit, while NOCOMP and SIMPLE are searched */
        unsigned n;                /* how many fit so far */
        int      what;             /* the first one that fit: 1 an extra byte removed, 2 a run lengthened, 3 a byte inserted */
        size_t   at;
        unsigned val;
    } amb;
} dms_trk_t;

/* the anomalies tolerated while decoding (DMS_Q_*), as text for the report */

static void dms_quirk_text(unsigned q, char *buf, size_t n)
{
    static const struct { unsigned bit; const char *text; } tab[] = {
        { DMS_Q_RLE_CLIP,   "the last RLE run is longer than the track: clipped" },
        { DMS_Q_MATCH_CLIP, "the last match goes past the end of the data: clipped" },
        { DMS_Q_PTAB,       "incomplete table of distances: read as \"repeat the last distance\"" },
        { DMS_Q_PTAB_ALT,   "incomplete table of distances: read as a Huffman code, what is not assigned is symbol 0" },
        { DMS_Q_MATCH_PAST, "the last match goes past the end of the data: not clipped" },
    };
    size_t i, len = 0;
    buf[0] = '\0';
    for (i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        if (!(q & tab[i].bit)) continue;
        len += (size_t)adx_snprintf(buf + len, n - len, "%s%s", len ? "; " : "", tab[i].text);
        if (len >= n) { buf[n - 1] = '\0'; return; }
    }
}


/* ---------- encrypted archives ----------
 * The DMS "encryption": plain = cipher ^ (uint8_t)k; k = (uint16_t)((k >> 1) + cipher). The key k runs through the packed
 * data of every track of the archive in file order, track 80 (the file description) excepted; the CRC of the packed data
 * is the one of the encrypted bytes, the checksum the one of the unpacked data. The initial k (a 16-bit hash of the
 * password) only changes the first ~20 bytes decrypted: after them k depends only on the last bytes of cipher text. So a
 * banner, or any block before the first disk track, synchronizes the key, and an archive that begins with disk data needs
 * the 65536 keys tried for its first track only. */

static u16 dms_key_advance(u16 k, const u8 *in, size_t n)
{
    while (n--) k = (u16)((k >> 1) + *in++);
    return k;
}



static void dms_decrypt(u8 *out, const u8 *in, size_t n, u16 k)
{
    while (n--) {
        u8 c = *in++;
        *out++ = (u8)(c ^ (u8)k);
        k = (u16)((k >> 1) + c);
    }
}


/* One attempt, in the reading `var` (DMS_V_*): the packed data (decrypted if the archive is encrypted) is unpacked into b2. */

static int dms_attempt(dms_trk_t *t, const u8 *packed, size_t len, unsigned var, dms_out_t *o)
{
    if (t->enc) dms_decrypt(t->b1, packed, len, t->k0);
    else memcpy(t->b1, packed, len);
    t->x->noclip = (var & DMS_V_NOCLIP) != 0;
    t->x->ptab_alt = (var & DMS_V_PTAB_ALT) != 0;
    return dms_unpack_track(t->x, t->b1, len, t->b2, (u16)t->pklen2, (u16)t->unpklen, (u8)t->cmode,
                            (u8)t->flags, o);
}


/* Unpacks `packed` (len bytes) and compares the checksum. The attempts, in this order, stop at the first whose checksum is
 * right: the dictionary as it is, in the default reading of the data and, for a HEAVY track that had to tolerate a last
 * match past the end or an incomplete table of distances, in the other readings (DMS_V_*); then, with an uncertain
 * dictionary, the same from an empty dictionary. *r_out: result of the attempt whose output is left in b2 (0 decoded, 1
 * damaged data: b2 holds what could be decoded, 2 unknown method). *retry_ok: the right attempt started from an empty
 * dictionary. When none is right b2 and the state are those of the first attempt (unless only a later one decoded
 * cleanly) and the state is the one left by that attempt. */

static Bool dms_decode_verify(dms_trk_t *t, const u8 *packed, size_t len, int *r_out, Bool *retry_ok)
{
    const Bool stateful = t->cmode >= 2, heavy = t->cmode >= 5;
    const unsigned nplan = (stateful && t->unsure) ? 2 : 1;
    const Bool snap = stateful && (nplan > 1 || heavy);        /* the attempts start from the same state */
    Bool ok = B_FALSE, have = B_FALSE;
    int r = 0, best_r = 0;
    size_t best_got = 0;
    unsigned best_q = 0, pi;
    long best_unread = 0;

    *retry_ok = B_FALSE;
    if (snap) memcpy(t->xs, t->x, sizeof(*t->x));
    for (pi = 0; pi < nplan && !ok && r != 2; pi++) {
        unsigned list[4] = { 0, 0, 0, 0 }, n = 1, i;
        for (i = 0; i < n && !ok; i++) {
            dms_out_t o;
            if (snap && (pi > 0 || i > 0)) {
                memcpy(t->x, t->xs, sizeof(*t->x));
                if (pi > 0) dms_init_decrunchers(t->x);        /* the encoder may have reset the dictionary */
            }
            r = dms_attempt(t, packed, len, list[i], &o);
            if (r == 0 && dms_checksum(t->b2, t->unpklen) == t->usum) {
                ok = B_TRUE;
                *retry_ok = pi > 0;
                t->got = o.got;
                t->quirks = o.quirks;
                t->unread = o.unread;
                break;
            }
            if (!have || (best_r != 0 && r == 0)) {            /* what is kept if no attempt is right */
                have = B_TRUE;
                best_r = r;
                best_got = o.got;
                best_q = o.quirks;
                best_unread = o.unread;
                if (snap) {
                    memcpy(t->keep, t->b2, t->unpklen);
                    memcpy(t->xp, t->x, sizeof(*t->x));
                }
            }
            if (r == 2) break;                                 /* unknown method: no other reading helps */
            if (heavy && list[i] == 0) {                       /* the other readings that the tolerance of this one calls for */
                unsigned want = 0;
                if (o.quirks & DMS_Q_MATCH_CLIP) want |= DMS_V_NOCLIP;
                if (o.quirks & DMS_Q_PTAB) want |= DMS_V_PTAB_ALT;
                if (want & DMS_V_NOCLIP) list[n++] = DMS_V_NOCLIP;
                if (want & DMS_V_PTAB_ALT) list[n++] = DMS_V_PTAB_ALT;
                if (want == (DMS_V_NOCLIP | DMS_V_PTAB_ALT)) list[n++] = want;
            }
        }
    }
    if (!ok) {
        if (snap && have) {
            memcpy(t->b2, t->keep, t->unpklen);
            memcpy(t->x, t->xp, sizeof(*t->x));
        }
        t->got = best_got;
        t->quirks = best_q;
        t->unread = best_unread;
        r = best_r;
    } else {
        r = 0;
    }
    *r_out = r;
    return ok;
}


/* A DOS boot block names its root block (880 on a DD disk, 1760 on an HD one) in bytes 8 to 11 */
static Bool dms_boot_plausible(const u8 *b, size_t n)
{
    u32 root;
    if (n < 12) return B_FALSE;
    root = ((u32)b[8] << 24) | ((u32)b[9] << 16) | ((u32)b[10] << 8) | b[11];
    return root == 880 || root == 1760;
}

/* The key of the first disk track of an encrypted archive (decoded from an empty dictionary, so the state of the
 * decompressor is reset for every key): the one that makes the checksum of the unpacked data right. Phase 1, for track 0:
 * a cheap probe decodes just the first bytes of every candidate and only the keys whose boot block starts with "DOS" are
 * decoded completely. Phase 2: every key, completely. The search ends with the 65536 keys. Returns true if found
 * (t->k0 = the key; b2, the state and *r, *retry_ok are those of the right decode).
 * A key changes only the first ~20 bytes of the track, and NOCOMP and SIMPLE accept any stream, so for them the checksum
 * is a weak validation criterion: the search goes on through all the keys and counts those that fit. If more than one fits, the one whose
 * boot block names a root block (dms_boot_plausible) is taken when it is the only one; otherwise the first is taken and
 * t->ambiguous says that the key is not certain. The other modes reject nearly every wrong key: the first that fits is
 * taken. A key that gives the right checksum but not the end of the packed data is kept only if no other key fits
 * ("better than none": the data may be damaged at their end), and t->weakkey says that it is not verified: a search
 * through 65536 keys finds about one such key by chance even when the right one is not among them. */


static Bool dms_find_key(dms_trk_t *t, const u8 *stored, size_t len, unsigned number, int *r, Bool *retry_ok)
{
    const size_t probe_len = len < 512 ? len : 512;
    const Bool unsure = t->unsure;
    const Bool weakmode = t->cmode <= 1;
    unsigned key, n_match = 0, n_plaus = 0;
    long first = -1, first_plaus = -1;             /* the first key that fits, the first one that fits and names a root */
    long weak = -1;                                /* first key with the right checksum that does not end with the data */
    Bool found = B_FALSE;

    t->enc = B_TRUE;
    t->unsure = B_FALSE;
    t->ambiguous = B_FALSE;
    t->weakkey = B_FALSE;
    if (number == 0 && t->cmode <= 6) {
        for (key = 0; key < 65536 && !found; key++) {
            dms_out_t o;
            if ((key & 15) == 0) adx_progress();
            dms_decrypt(t->b1, stored, probe_len, (u16)key);
            dms_init_decrunchers(t->x);
            if (dms_unpack_track(t->x, t->b1, probe_len, t->b2, 16, 3, (u8)t->cmode, (u8)t->flags, &o) == 2)
                break;
            if (o.got < 3 || t->b2[0] != 'D' || t->b2[1] != 'O' || t->b2[2] != 'S') continue;
            dms_init_decrunchers(t->x);
            t->k0 = (u16)key;
            if (!dms_decode_verify(t, stored, len, r, retry_ok)) continue;
            if (!weakmode) { found = B_TRUE; continue; }
            n_match++;
            if (first < 0) first = (long)key;
            if (dms_boot_plausible(t->b2, t->unpklen)) {
                n_plaus++;
                if (first_plaus < 0) first_plaus = (long)key;
            }
        }
    }
    if (!found && n_match == 0) {
        for (key = 0; key < 65536 && !found; key++) {
            if ((key & 15) == 0) adx_progress();
            dms_init_decrunchers(t->x);
            t->k0 = (u16)key;
            if (dms_decode_verify(t, stored, len, r, retry_ok)) {
                /* a wrong key matches the 16-bit checksum with probability 2^-16, i.e. about once in a search; the
                 * data decoded with the right key also ends where the packed data ends */
                if (t->cmode == 0 || dms_tail_ok(t->unread)) {
                    if (!weakmode) { found = B_TRUE; continue; }
                    n_match++;
                    if (first < 0) first = (long)key;
                    if (dms_boot_plausible(t->b2, t->unpklen)) {
                        n_plaus++;
                        if (first_plaus < 0) first_plaus = (long)key;
                    }
                } else if (weak < 0) {
                    weak = (long)key;
                }
            }
            if (*r == 2) break;                    /* unknown method: no key can help */
        }
    }
    if (!found && n_match > 0) {                   /* NOCOMP, SIMPLE: choose among the keys that fit */
        const long pick = (n_plaus == 1 || (n_match > 1 && first_plaus >= 0)) ? first_plaus : first;
        t->ambiguous = n_match > 1 && n_plaus != 1;
        dms_init_decrunchers(t->x);                /* decode again with the key: the scan went on past it */
        t->k0 = (u16)pick;
        found = dms_decode_verify(t, stored, len, r, retry_ok);
    }
    if (!found && weak >= 0) {                     /* only a key that does not end with the data: better than none */
        dms_init_decrunchers(t->x);
        t->k0 = (u16)weak;
        found = dms_decode_verify(t, stored, len, r, retry_ok);
        t->weakkey = found;
    }
    t->unsure = unsure;
    return found;
}


/* ---------- repair of the packed data of a track ----------
 * The search for repairs is bounded by a number of candidate decodes, so that opening a damaged archive does not
 * take for ever and does not depend on the speed of the machine. The long loops call adx_progress, which the program
 * uses to show that the work goes on. */
static long g_dms_budget;                              /* Remaining candidate decodes allowed for this archive. */
static unsigned g_dms_ticks;                           /* calls of dms_budget_over: the progress mark is given every 64th */
static Bool g_dms_budget_hit;                          /* a search was stopped by the limit */

static Bool dms_budget_over(void)
{
    if (g_dms_budget_hit) return B_TRUE;
    if ((++g_dms_ticks & 63u) == 0) adx_progress();
    if (g_dms_budget <= 0) {
        g_dms_budget_hit = B_TRUE;
        return B_TRUE;
    }
    return B_FALSE;
}

/* Decode a repair candidate (counted against the budget); return true if the unpacked track has the expected checksum. */
static Bool dms_trial(dms_trk_t *t, const u8 *cand, size_t len, Bool *retry_ok)
{
    int r;
    g_dms_budget--;
    return dms_decode_verify(t, cand, len, &r, retry_ok);
}

#define DMS_REPAIR_INS_MAX 16384     /* longest track for the search of a missing byte of any value */

/* CRC16 is linear: with M = "process a zero byte", crc(P v S) from state 0 is
 *   M^(|S|+1) crc(P)  ^  M^(|S|) tab[v]  ^  crc(S)
 * so the CRC of all the (position, value) insertions is found without reprocessing the data. */
static u16 dms_crc_m(u16 s) { return (u16)(g_dms_crc[0][s & 255] ^ (s >> 8)); }

/* B x, where the columns of B are B[i] = B (1 << i) */
static u16 dms_crc_apply(const u16 *B, u16 x)
{
    u16 r = 0;
    int i;
    for (i = 0; i < 16; i++) if (x & (1u << i)) r ^= B[i];
    return r;
}

/* The data with the repair that dms_amb_add recorded: the extra byte removed (1), the byte at k doubled (2), v inserted at k (3) */
static void dms_build_cand(u8 *cand, const u8 *src, size_t L, int what, size_t k, unsigned v)
{
    if (what == 1) {
        memcpy(cand, src, k);
        memcpy(cand + k, src + k + 1, L - k - 1);
    } else {
        memcpy(cand, src, k);
        cand[k] = what == 2 ? src[k] : (u8)v;
        memcpy(cand + k + 1, src + k, L - k);
    }
}

/* NOCOMP and SIMPLE: a repair that fits is counted, not applied; the search goes on, since the checksum of these modes does
 * not tell the repairs apart. All the repairs of one lost byte (a run lengthened, a value inserted) are counted together. */
static void dms_amb_add(dms_trk_t *t, int what, size_t k, unsigned v)
{
    if (t->amb.n++ == 0) {
        t->amb.what = what;
        t->amb.at = k;
        t->amb.val = v;
    }
}

/* The end of that search: the repair is applied only if it is the only one that fit (it is unpacked again, the search went
 * on past it); with several, none is applied and rep_ambig says how many fit. A search cut short by the limit proves nothing. */
static Bool dms_amb_resolve(dms_trk_t *t, const u8 *src, size_t L, size_t pklen1, Bool *retry_ok, int *what, size_t *at,
                            u8 *val)
{
    if (t->amb.n > 1) t->rep_ambig += t->amb.n;
    if (t->amb.n != 1 || g_dms_budget_hit) return B_FALSE;
    dms_build_cand(t->cand, src, L, t->amb.what, t->amb.at, t->amb.val);
    if (!dms_trial(t, t->cand, pklen1, retry_ok)) return B_FALSE;
    *what = t->amb.what;
    *at = t->amb.at;
    *val = (u8)t->amb.val;
    return B_TRUE;
}

/* One byte lost: every insertion whose CRC equals dcrc is unpacked and accepted only if the checksum of the unpacked
 * data is right too. Values equal to a neighbour (a run made longer) were tried by dms_repair_track already. In NOCOMP and
 * SIMPLE the checksum is a sum of bytes and several insertions can fit: all are tried, and the repair is accepted only
 * if exactly one fits (t->rep_ambig says how many did otherwise). */
static Bool dms_repair_insert_any(dms_trk_t *t, const u8 *src, size_t L, size_t pklen1, u16 dcrc,
                                  Bool *retry_ok, size_t *at, u8 *val)
{
    u16 *pre, B[16], G = 0;
    size_t k;
    int i;
    Bool found = B_FALSE;
    const Bool weak = t->cmode <= 1;

    pre = (u16 *)xmalloc((L + 1) * sizeof(u16));
    pre[0] = 0;
    for (k = 0; k < L; k++) pre[k + 1] = (u16)(g_dms_crc[0][(pre[k] ^ src[k]) & 255] ^ (pre[k] >> 8));
    for (i = 0; i < 16; i++) B[i] = (u16)(1u << i);                  /* B = M^(L-k) for k = L */
    for (k = L + 1; k-- > 0;) {                                         /* k = L ... 0; G = crc(src[k..L)) */
        u16 A;
        unsigned v;
        if (dms_budget_over()) break;
        A = (u16)(dms_crc_m(dms_crc_apply(B, pre[k])) ^ G);
        for (v = 0; v < 256; v++) {
            if ((u16)(A ^ dms_crc_apply(B, g_dms_crc[0][v])) != dcrc) continue;
            if (k < L && v == src[k]) continue;                           /* run made longer: tried before */
            if (k > 0 && v == src[k - 1]) continue;
            if (dms_budget_over()) break;
            memcpy(t->cand, src, k);
            t->cand[k] = (u8)v;
            memcpy(t->cand + k + 1, src + k, L - k);
            if (dms_trial(t, t->cand, pklen1, retry_ok)) {
                if (weak) {
                    dms_amb_add(t, 3, k, v);
                } else {
                    *at = k;
                    *val = (u8)v;
                    found = B_TRUE;
                    break;
                }
            }
            memcpy(t->x, t->xr, sizeof(*t->x));
        }
        if (found || k == 0) break;
        G = (u16)(dms_crc_apply(B, g_dms_crc[0][src[k - 1]]) ^ G);     /* crc(src[k-1..L)) */
        for (i = 0; i < 16; i++) B[i] = dms_crc_m(B[i]);                 /* M^(L-k+1) */
    }
    free(pre);
    return found;
}

/* One byte of the right length replaced by another value (the length of the track is as declared): same linear
 * computation. For the byte at k the CRC of the data with the value v is
 *   M^(L-k) crc(src[0..k))  ^  M^(L-k-1) tab[v]  ^  crc(src[k+1..L))
 * As in dms_repair_insert_any, NOCOMP and SIMPLE accept the repair only if exactly one candidate fits. */
static Bool dms_repair_subst(dms_trk_t *t, const u8 *src, size_t L, u16 dcrc, Bool *retry_ok, size_t *at,
                             u8 *val)
{
    u16 *pre, B[16], G = 0;
    size_t k, first_k = 0;
    int i;
    Bool found = B_FALSE;
    const Bool weak = t->cmode <= 1;
    unsigned ncand = 0, first_v = 0;

    pre = (u16 *)xmalloc((L + 1) * sizeof(u16));
    pre[0] = 0;
    for (k = 0; k < L; k++) pre[k + 1] = (u16)(g_dms_crc[0][(pre[k] ^ src[k]) & 255] ^ (pre[k] >> 8));
    for (i = 0; i < 16; i++) B[i] = (u16)(1u << i);                  /* B = M^(L-k-1), k = L-1: M^0 */
    for (k = L; k-- > 0;) {                                             /* G = crc(src[k+1..L)) */
        u16 A;
        unsigned v;
        if (dms_budget_over()) break;
        A = (u16)(dms_crc_m(dms_crc_apply(B, pre[k])) ^ G);
        for (v = 0; v < 256; v++) {
            if (v == src[k]) continue;
            if ((u16)(A ^ dms_crc_apply(B, g_dms_crc[0][v])) != dcrc) continue;
            if (dms_budget_over()) break;
            memcpy(t->cand, src, L);
            t->cand[k] = (u8)v;
            if (dms_trial(t, t->cand, L, retry_ok)) {
                if (!weak) {
                    *at = k;
                    *val = (u8)v;
                    found = B_TRUE;
                    break;
                }
                if (ncand++ == 0) {
                    first_k = k;
                    first_v = v;
                }
            }
            memcpy(t->x, t->xr, sizeof(*t->x));
        }
        if (found) break;
        G = (u16)(dms_crc_apply(B, g_dms_crc[0][src[k]]) ^ G);         /* crc(src[k..L)) */
        for (i = 0; i < 16; i++) B[i] = dms_crc_m(B[i]);
    }
    free(pre);
    if (weak && ncand == 1 && !g_dms_budget_hit) {          /* the only one: unpack it again, the scan went on past it */
        memcpy(t->cand, src, L);
        t->cand[first_k] = (u8)first_v;
        if (dms_trial(t, t->cand, L, retry_ok)) {
            *at = first_k;
            *val = (u8)first_v;
            found = B_TRUE;
        }
    } else if (weak && ncand > 1) {
        t->rep_ambig += ncand;
    }
    return found;
}

/* ---------- repair of several wrong bits ----------
 * The packed data have the declared length and no single wrong byte explains the CRC: the damage may be a few wrong
 * bits. The CRC16 is linear, so the difference between the CRC of the data and the one in the track header (the
 * syndrome) is the CRC of the pattern of wrong bits, and the pattern can be solved for instead of searched:
 *   - a burst of at most 16 bits: for every bit where it can start there is exactly one 16-bit pattern with that
 *     syndrome (moving the start one bit on multiplies the pattern by x, one bit of the CRC register); a pattern
 *     begins with a wrong bit, so every burst is found once;
 *   - two wrong bits more than 15 bits apart: the syndromes of all the bits go into hash chains, and the partner of
 *     a bit is the bit whose syndrome completes the difference.
 * Every candidate has the right CRC by construction and is unpacked. It passes if the checksum of the unpacked track is
 * right and, in the modes with a dictionary, the unpacked data end where the packed data end (a stream that went out
 * of step does not). The checksum is a sum of bytes, so several candidates can pass (the changes of two literals that
 * cancel, a copy of the same bytes from another place); therefore the candidates are tried in classes, the ones that
 * flip the fewest bits first (bursts of 2 to 8 wrong bits, pairs of far bits, bursts of 9 to 16), and a class gives a
 * correction only if exactly one of its candidates passes. NOCOMP and SIMPLE accept any stream and keep the weak
 * checksum alone: there a correction is taken only if it is the only one of all the candidates that passes.
 * When the track unpacked as it is still ends where the packed data end (the damage is in the bits of literals and
 * does not put the stream out of step) the checksum cannot choose between many candidates, and only bursts of up to
 * DMS_QUIET_WEIGHT wrong bits are tried.
 * The search is bounded: a track gets DMS_BITS_TRIALS candidate decodes (a class that exceeds the budget is skipped) and
 * the whole-archive search gets half of the candidate-decode budget, so that a track that cannot be repaired does not
 * take all of it and the repairs of one byte are never starved. */
static Bool g_dms_bits_hit;                            /* the search of wrong bits was stopped by the limit of the archive */
static Bool g_dms_bits_cut;                            /* a class of candidates exceeded the per-track decode limit */

static Bool dms_bits_over(void)
{
    if (g_dms_bits_hit || dms_budget_over()) return B_TRUE;
    if (g_dms_budget <= DMS_REPAIR_BUDGET / 2) {
        g_dms_bits_hit = B_TRUE;
        return B_TRUE;
    }
    return B_FALSE;
}

typedef struct { size_t pos[3]; u8 mask[3]; unsigned n; int kind; } dms_flips_t;

static u16 dms_crc_x(u16 c)              /* times x: one bit of zero data through the CRC register */
{
    return (u16)((c >> 1) ^ ((c & 1u) ? 0xA001u : 0u));
}

static u16 dms_crc_xinv(u16 c)           /* the inverse of dms_crc_x */
{
    return (c & 0x8000u) ? (u16)(((c ^ 0xA001u) << 1) | 1u) : (u16)(c << 1);
}

static unsigned dms_popcount16(unsigned v)
{
    unsigned n = 0;
    for (; v; v &= v - 1u) n++;
    return n;
}

static void dms_flip(u8 *buf, const dms_flips_t *f)
{
    unsigned i;
    for (i = 0; i < f->n; i++) buf[f->pos[i]] ^= f->mask[i];
}

static unsigned dms_flips_bits(const dms_flips_t *f)
{
    unsigned i, n = 0;
    for (i = 0; i < f->n; i++) n += dms_popcount16(f->mask[i]);
    return n;
}

/* The bits of the burst that starts at bit i0 with the 16-bit pattern r (bit j of r is bit i0 + j of the data) */
static void dms_burst_flips(dms_flips_t *f, size_t i0, u16 r)
{
    u8 m[3] = { 0, 0, 0 };
    unsigned j;
    memset(f, 0, sizeof(*f));
    f->kind = 5;
    for (j = 0; j < 16; j++)
        if ((r >> j) & 1u) {
            const unsigned b = (unsigned)(i0 & 7u) + j;
            m[b >> 3] = (u8)(m[b >> 3] | (1u << (b & 7u)));
        }
    for (j = 0; j < 3; j++)
        if (m[j]) { f->pos[f->n] = (i0 >> 3) + j; f->mask[f->n] = m[j]; f->n++; }
}

/* The search in one track */
typedef struct {
    dms_trk_t   *t;
    size_t       L;
    Bool        *retry_ok;
    Bool         weak;                 /* NOCOMP, SIMPLE: one correction among all the candidates */
    unsigned     trials;               /* Remaining candidate decodes allowed for this track. */
    unsigned     passed;               /* candidates that passed in the class (weak modes: in all of them) */
    Bool         skipped;              /* a class exceeded the per-track candidate-decode budget and was skipped */
    dms_flips_t  hit;                  /* the first that passed */
} dms_multi_t;

/* Tries one candidate; the candidate and the decompressor are put back afterwards. False when the search must stop: a
 * limit, or a second candidate that passes in a weak mode */
static Bool dms_multi_try(dms_multi_t *m, const dms_flips_t *f)
{
    dms_trk_t *t = m->t;
    Bool pass;
    if (dms_bits_over()) return B_FALSE;
    m->trials--;
    dms_flip(t->cand, f);
    pass = dms_trial(t, t->cand, m->L, m->retry_ok) && (m->weak || dms_tail_ok(t->unread));
    dms_flip(t->cand, f);
    if (t->cmode >= 2) memcpy(t->x, t->xr, sizeof(*t->x));
    if (!pass) return B_TRUE;
    if (m->passed++ == 0) m->hit = *f;
    return !m->weak || m->passed < 2;
}

/* The bursts of w wrong bits that touch two bytes or more (the ones inside a byte were tried by the search for a wrong
 * byte): counted when `count` is set, otherwise evaluated. Returns their number; *go is cleared when a candidate decode hits the limit */
static size_t dms_multi_burst_pass(dms_multi_t *m, u16 syn, unsigned w, Bool count, Bool *go)
{
    const size_t nbits = m->L * 8;
    size_t i0, n = 0;
    u16 r = syn;
    for (i0 = 0; i0 < nbits; i0++) r = dms_crc_xinv(r);              /* the pattern of the burst that starts at bit 0 */
    for (i0 = 0; i0 + 1 < nbits; i0++, r = dms_crc_x(r)) {
        unsigned hi;
        dms_flips_t f;
        if (!(r & 1u) || dms_popcount16(r) != w) continue;
        if (nbits - i0 < 16 && (r >> (nbits - i0)) != 0) continue;         /* the pattern goes past the end */
        for (hi = 15; !((r >> hi) & 1u); hi--) { }
        if ((unsigned)(i0 & 7u) + hi < 8u) continue;                        /* inside one byte */
        n++;
        if (count) continue;
        dms_burst_flips(&f, i0, r);
        if (!dms_multi_try(m, &f)) { *go = B_FALSE; return n; }
    }
    return n;
}

/* The bursts of wlo..whi wrong bits, one weight at a time. 1: a correction, 0: none, -1: ambiguous or stopped. A class
 * that exceeds the remaining per-track candidate-decode budget is skipped (m->skipped): a correction found after that
 * has not been compared with all the candidates that flip fewer bits, and the caller says so */
static int dms_multi_bursts(dms_multi_t *m, u16 syn, unsigned wlo, unsigned whi)
{
    unsigned w;
    for (w = wlo; w <= whi; w++) {
        Bool go = B_TRUE;
        if (!m->weak) m->passed = 0;
        if (dms_multi_burst_pass(m, syn, w, B_TRUE, &go) > m->trials) {
            g_dms_bits_cut = B_TRUE;
            m->skipped = B_TRUE;
            if (m->weak) return -1;
            continue;
        }
        dms_multi_burst_pass(m, syn, w, B_FALSE, &go);
        if (!go) return -1;
        if (!m->weak && m->passed) return m->passed == 1 ? 1 : -1;
    }
    return 0;
}

/* The pairs of wrong bits more than 15 bits apart: same results as dms_multi_bursts */
static int dms_multi_pairs(dms_multi_t *m, u16 syn)
{
    const size_t nbits = m->L * 8;
    u16 c = 0xA001u;                          /* the syndrome of the last bit of the data */
    u16 *syd = (u16 *)xmalloc(nbits * sizeof(u16));
    i32 *next = (i32 *)xmalloc(nbits * sizeof(i32)), *head = (i32 *)xmalloc(65536 * sizeof(i32));
    size_t i, n = 0;
    int rc = 0;

    for (i = 0; i < 65536; i++) head[i] = -1;
    for (i = nbits; i-- > 0;) {
        syd[i] = c;
        next[i] = head[c];
        head[c] = (i32)i;
        c = dms_crc_x(c);
    }
    for (i = 0; i < nbits; i++) {
        i32 q;
        for (q = head[(u16)(syn ^ syd[i])]; q >= 0; q = next[q])
            if ((size_t)q >= i + 16) n++;
    }
    if (n > m->trials) {
        g_dms_bits_cut = B_TRUE;
        m->skipped = B_TRUE;
        rc = m->weak ? -1 : 0;
    } else {
        if (!m->weak) m->passed = 0;
        for (i = 0; i < nbits && rc == 0; i++) {
            i32 q;
            for (q = head[(u16)(syn ^ syd[i])]; q >= 0; q = next[q]) {
                dms_flips_t f;
                if ((size_t)q < i + 16) continue;      /* closer than that: a burst */
                memset(&f, 0, sizeof(f));
                f.n = 2;
                f.kind = 6;
                f.pos[0] = i >> 3;           f.mask[0] = (u8)(1u << (i & 7u));
                f.pos[1] = (size_t)q >> 3;   f.mask[1] = (u8)(1u << ((size_t)q & 7u));
                if (!dms_multi_try(m, &f)) { rc = -1; break; }
            }
        }
        if (rc == 0 && !m->weak && m->passed) rc = m->passed == 1 ? 1 : -1;
    }
    free(syd);
    free(next);
    free(head);
    return rc;
}

/* Returns true on success: t->cand holds the repaired data, b2 and the state are those of the right decode; *what = 5
 * a burst, 6 two bits; *at the byte of the first wrong bit; *val the number of wrong bits. t->loud says whether the
 * data unpacked as they are lost the end of the packed data. t->rep_skipped tells that the correction was found after a
 * class of candidates with fewer wrong bits had been skipped: it is then a correction that nothing contradicts, not
 * the one that the order of the classes would have given. */
static Bool dms_repair_multi(dms_trk_t *t, const u8 *src, size_t L, u16 dcrc, Bool *retry_ok, int *what,
                             size_t *at, u8 *val)
{
    const u16 syn = (u16)(dms_crc16(src, L) ^ dcrc);
    const Bool all = t->loud || t->cmode <= 1;
    dms_multi_t m;
    int rc;

    t->rep_skipped = B_FALSE;
    if (syn == 0 || L < 3 || L > DMS_REPAIR_INS_MAX) return B_FALSE;
    memcpy(t->cand, src, L);
    memset(&m, 0, sizeof(m));
    m.t = t;
    m.L = L;
    m.retry_ok = retry_ok;
    m.weak = t->cmode <= 1;
    m.trials = DMS_BITS_TRIALS;
    rc = dms_multi_bursts(&m, syn, 2, all ? 8 : DMS_QUIET_WEIGHT);
    if (rc == 0 && all) rc = dms_multi_pairs(&m, syn);
    if (rc == 0 && all) rc = dms_multi_bursts(&m, syn, 9, 16);
    if (rc == 0 && m.weak && m.passed == 1) rc = 1;
    if (rc != 1) return B_FALSE;
    /* the one correction that passed: apply it and unpack again, for the data and the state of the right decode */
    dms_flip(t->cand, &m.hit);
    if (!dms_trial(t, t->cand, L, retry_ok) || (t->cmode >= 2 && !dms_tail_ok(t->unread))) {
        dms_flip(t->cand, &m.hit);
        if (t->cmode >= 2) memcpy(t->x, t->xr, sizeof(*t->x));
        return B_FALSE;
    }
    *what = m.hit.kind;
    *at = m.hit.pos[0];
    *val = (u8)dms_flips_bits(&m.hit);
    t->rep_skipped = m.skipped;
    return B_TRUE;
}

/*
 * Repair of the packed data of a track. `src` holds the L bytes between the end of the track header and the next valid
 * track header (or the end of the file); pklen1 is the length declared by the header and dcrc its data CRC. The length
 * says which damage to look for: L = pklen1 + 1 an extra byte (every distinct deletion is tried), L = pklen1 - 1 a
 * missing byte (first the runs made longer by one byte, then, for tracks up to DMS_REPAIR_INS_MAX bytes, every value at
 * every position), L = pklen1 one byte with a wrong value and, if none explains the CRC, a few wrong bits (see
 * dms_repair_multi). A candidate whose CRC16 equals dcrc is unpacked and accepted only if the checksum of the unpacked
 * data is right too: in the modes with a dictionary, this gives an independent 16-bit check (about 2^-16 chance of
 * accepting an incorrect candidate); in NOCOMP and SIMPLE
 * the checksum is the sum of the bytes of data that any stream gives, and a wrong byte can be replaced by another one
 * that makes the same sum (the report names the byte that was replaced).
 * Returns true on success (state and b2 valid); *what = 1 extra byte removed, 2 missing byte restored in a run, 3 missing
 * byte restored, 4 one byte with a wrong value corrected, 5 a burst of wrong bits corrected, 6 two wrong bits corrected;
 * *at, *val describe the change.
 */
static Bool dms_repair_track_work(dms_trk_t *t, const u8 *src, size_t L, size_t pklen1, u16 dcrc,
                                  Bool *retry_ok, int *what, size_t *at, u8 *val)
{
    size_t k;

    memcpy(t->xr, t->x, sizeof(*t->x));
    if (L == pklen1) {                                         /* same length: a wrong byte, or a few wrong bits */
        if (pklen1 <= DMS_REPAIR_INS_MAX && dms_repair_subst(t, src, L, dcrc, retry_ok, at, val)) {
            *what = 4;
            return B_TRUE;
        }
        return pklen1 <= DMS_REPAIR_INS_MAX && dms_repair_multi(t, src, L, dcrc, retry_ok, what, at, val);
    }
    {
        const Bool weak = t->cmode <= 1;
        t->amb.n = 0;
        for (k = 0; k < L; k++) {
            if (k > 0 && src[k] == src[k - 1]) continue;          /* one candidate per run */
            if (dms_budget_over()) return B_FALSE;
            if (L == pklen1 + 1) {                                 /* an extra byte: remove it from the run */
                memcpy(t->cand, src, k);
                memcpy(t->cand + k, src + k + 1, L - k - 1);
            } else {                                               /* a byte is missing: lengthen the run */
                memcpy(t->cand, src, k);
                t->cand[k] = src[k];
                memcpy(t->cand + k + 1, src + k, L - k);
            }
            if (dms_crc16(t->cand, pklen1) != dcrc) continue;
            if (dms_trial(t, t->cand, pklen1, retry_ok)) {
                if (!weak) {
                    *what = (L == pklen1 + 1) ? 1 : 2;
                    *at = k;
                    *val = src[k];
                    return B_TRUE;
                }
                dms_amb_add(t, (L == pklen1 + 1) ? 1 : 2, k, src[k]);
            }
            memcpy(t->x, t->xr, sizeof(*t->x));
        }
        if (L + 1 == pklen1 && pklen1 <= DMS_REPAIR_INS_MAX &&
            dms_repair_insert_any(t, src, L, pklen1, dcrc, retry_ok, at, val)) {
            *what = 3;
            return B_TRUE;
        }
        if (weak) return dms_amb_resolve(t, src, L, pklen1, retry_ok, what, at, val);
    }
    return B_FALSE;
}

static Bool dms_repair_track(dms_trk_t *t, const u8 *src, size_t L, size_t pklen1, u16 dcrc,
                             Bool *retry_ok, int *what, size_t *at, u8 *val)
{
    return dms_repair_track_work(t, src, L, pklen1, dcrc, retry_ok, what, at, val);
}

/* ---------------------------------------------------------------------------------------------------- */
/* DMS archive -> disk image, in memory                                                                     */
/* ---------------------------------------------------------------------------------------------------- */

/* what became of each track (cylinder) of the disk */
enum {
    DMT_ABSENT = 0,      /* not in the archive: zeros */
    DMT_OK,              /* CRC of the packed data and checksum of the unpacked track are both right */
    DMT_REPAIRED,        /* the header or the packed data were damaged and repaired: CRC and checksum are right */
    DMT_UNVERIFIED,      /* kept, not verified: the checksum of the track is not the expected one (the packed data are intact),
                          * or the checksum is right but the CRC of the packed data is wrong (or the file ends inside the
                          * track), or the key (several keys fit, or one fits weakly) or the repair (a class of candidates
                          * was skipped) is not completely verified */
    DMT_BEST,            /* kept as unpacked, not verified: damaged data, or copies from a damaged track */
    DMT_LOST             /* in the archive, not recovered: zeros */
};

/* why a file is not opened: set by the readers */
enum {
    REFUSE_NONE = 0,
    REFUSE_READ,                           /* the file cannot be read, or its size is not valid */
    REFUSE_MEMORY,                         /* not enough memory */
    REFUSE_NODISK,                         /* a DMS archive without a disk that can be read */
    REFUSE_DISKTYPE,                       /* disk type 7: the archive does not hold a disk image */
    REFUSE_ENCRYPTED                       /* an encrypted DMS archive that cannot be decrypted */
};

typedef struct {
    u8 *image;                        /* malloc'ed disk image (zeros where there is no data) */
    size_t   image_size;
    unsigned tsize;                        /* bytes per track */
    unsigned maxnum;                       /* highest track found */
    u8  st[DMS_MAX_TRACKS];           /* DMT_* per track */
    unsigned n_ok, n_repaired, n_unverified, n_best, n_lost, n_absent;
    unsigned hdr_repaired;                 /* track headers repaired */
    Bool     hdr_ok;                       /* the archive header was right */
    Bool     sig_ok;                       /* the signature "DMS!" was right */
    Bool     budget_hit;                   /* the search for repairs was stopped by the effort limit */
    Bool     encrypted;                    /* the archive is encrypted (and decrypted, if the key was found) */
    Bool     any_error;
    unsigned from, to, version;
    const char *mode;
    int      refuse;                       /* REFUSE_*: why dms_unpack_image returned -1 */
} DmsOut;

static void dms_out_free(DmsOut *o)
{
    free(o->image);
    memset(o, 0, sizeof(*o));
}

/* Number of disk tracks that a track size can hold: 160 half-cylinder tracks, else 80 cylinders */
static unsigned dms_tracks_for(unsigned tsize)
{
    return tsize == DMS_TRACK_HALF ? DMS_MAX_TRACKS : DMS_STD_TRACKS;
}

/* a note of the report, limited like the errors of dms_log_error (a damaged track spoils the following ones) */
static void dms_log_note(unsigned *shown, const char *fmt, ...) PRINTF_LIKE(2, 3);
static void dms_log_note(unsigned *shown, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    if (*shown >= DMS_MAX_LOGGED) { (*shown)++; return; }
    (*shown)++;
    va_start(ap, fmt);
    adx_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    core_log_line(2, "%s", buf);
}

/* How far a stored track can be trusted: 0 nothing (absent or lost), 1 kept with errors, 2 verified */
static unsigned dms_rank(unsigned st)
{
    if (st == DMT_OK || st == DMT_REPAIRED) return 2;
    return (st == DMT_UNVERIFIED || st == DMT_BEST) ? 1 : 0;
}

/*
 * Unpacks a DMS archive held in memory. Returns 0 if a disk image was produced (o->image, also when tracks are
 * missing or damaged: see o->st), -1 if the archive cannot be used (the report says why).
 *   - A track header is repaired when it is damaged in one or two bytes or only in its CRC field; a header that cannot
 *     be repaired is skipped by searching the next valid one (the dictionary of the following tracks is then uncertain).
 *   - The packed data of a track end at the next valid track header, so a lost or an added byte is seen from the length;
 *     the file may end inside the last track, which is then unpacked as far as it goes.
 *   - Every track is decoded and judged by its own checksum. The modes that keep a dictionary from one track to the next
 *     continue from the dictionary left by the previous tracks; when that dictionary is uncertain (a track was lost or
 *     damaged, a header was skipped) a track that fails is decoded again from an empty one. A
 *     HEAVY track that fails after tolerating a last match past its end or an incomplete table of distances is also decoded
 *     in the other readings of those two points.
 *   - A track whose packed data have a wrong CRC is first unpacked as it is (the damage may be in bytes that the decoder
 *     does not need) and kept if the checksum of the unpacked track is right. If not, it is repaired when the length and
 *     the CRC point at one lost, added or wrong byte, or at a few wrong bits (see dms_repair_multi), and the checksum
 *     of the unpacked track is then right. The last track has no next header to give its length: the end of the file
 *     does, when it is one byte off. A track that cannot be verified is kept as decoded (the part before the damage is
 *     right); a track that decodes to nothing is lost.
 *   - An encrypted archive is decrypted: the key is found from the checksum of the first disk track (a first track
 *     that more than one key fits, or that only a weak key fits, is shown as not verified). If no track can be
 *     decrypted the archive is refused.
 *   - A track that appears twice is stored once: the one that is verified, or else the first.
 */
static int dms_unpack_image(const u8 *data, u64 size, DmsOut *o)
{
    u8 *b1 = NULL, *b2 = NULL, *img = NULL, *cand = NULL, *keep = NULL;
    dms_ctx_t *x = NULL, *xs = NULL, *xp = NULL, *xr = NULL;
    u64 pos;
    unsigned geninfo, from, to, disktype, cmode_hdr, n_err = 0, n_stored = 0;
    unsigned tsize = 0, tmax = DMS_STD_TRACKS, maxnum = 0, last_num = 0, exp_num;
    unsigned n_shown = 0, n_ver = 0, n_kept = 0, t;
    u8 hfix[DMS_THLEN];
    Bool enc, key_search = B_TRUE, any_error = B_FALSE, hdr_ok = B_TRUE, state_unsure = B_FALSE;
    u16 kcur = 0;                         /* the running key: the key at the start of the next track */
    size_t enc_bytes = 0;                      /* encrypted bytes that the key has gone through */
    dms_trk_t trk;
    int rc = 0;

    memset(o, 0, sizeof(*o));
    dms_crc_init();
    g_dms_budget = DMS_REPAIR_BUDGET;
    g_dms_bits_hit = B_FALSE;
    g_dms_bits_cut = B_FALSE;
    g_dms_ticks = 0;
    g_dms_budget_hit = B_FALSE;
    if (!dms_is_signature(data, size < 512 ? (size_t)size : 512, size)) {
        core_log_line(1, "DMS: invalid signature");
        o->refuse = REFUSE_NODISK;
        return -1;
    }

    /* archive header (56 bytes): CRC over bytes 4..53 */
    if (dms_crc16(data + 4, DMS_HEADLEN - 6) != (u16)(((unsigned)data[DMS_HEADLEN - 2] << 8) | data[DMS_HEADLEN - 1])) {
        dms_log_error(&n_shown, "DMS: INVALID HEADER: archive header CRC mismatch (disk information ignored, the flag of encryption is kept)");
        any_error = B_TRUE;
        n_err++;
        hdr_ok = B_FALSE;
    }
    o->sig_ok = memcmp(data, "DMS!", 4) == 0;
    if (!o->sig_ok) {                          /* accepted by the first track header */
        dms_log_error(&n_shown, "DMS: INVALID HEADER: signature \"DMS!\" damaged");
        any_error = B_TRUE;
        n_err++;
    }
    geninfo   = ((unsigned)data[10] << 8) | data[11];
    from      = ((unsigned)data[16] << 8) | data[17];
    to        = ((unsigned)data[18] << 8) | data[19];
    disktype  = ((unsigned)data[50] << 8) | data[51];
    cmode_hdr = ((unsigned)data[52] << 8) | data[53];
    if (!hdr_ok) { geninfo &= 2; disktype = 0; to = 0xFFFF; from = 0; }     /* the flag of encryption stays: the first track decides */
    exp_num = from;
    o->hdr_ok = hdr_ok;
    o->from = from;
    o->to = to;
    o->mode = dms_mode_name(cmode_hdr);
    o->version = ((unsigned)data[46] << 8) | data[47];
    if (hdr_ok)
        core_log_line(0, "  DMS: tracks %u-%u, main mode %s, created with DMS %u.%02u%s", from, to,
                dms_mode_name(cmode_hdr), o->version / 100, o->version % 100, (geninfo & 2) ? ", encrypted" : "");

    if (disktype == 7) {
        /* disk type 7: the archive holds files, not a disk image */
        core_log_line(1, "DMS: UNSUPPORTED METHOD (disk type 7, not a disk image)");
        o->refuse = REFUSE_DISKTYPE;
        return -1;
    }
    enc = (geninfo & 2) != 0;
    o->encrypted = enc;

    x = (dms_ctx_t *)xcalloc(1, sizeof(*x));
    xs = (dms_ctx_t *)xmalloc(sizeof(*x));
    xp = (dms_ctx_t *)xmalloc(sizeof(*x));
    xr = (dms_ctx_t *)xmalloc(sizeof(*x));
    b1 = (u8 *)xcalloc(1, DMS_TRACK_MAX + DMS_SLACK);
    b2 = (u8 *)xcalloc(1, DMS_TRACK_MAX + DMS_SLACK);
    cand = (u8 *)xmalloc(DMS_TRACK_MAX + DMS_SLACK);
    keep = (u8 *)xmalloc(DMS_TRACK_MAX + DMS_SLACK);
    dms_init_decrunchers(x);
    memset(&trk, 0, sizeof(trk));
    trk.x = x; trk.xs = xs; trk.xp = xp; trk.xr = xr; trk.b1 = b1; trk.b2 = b2; trk.cand = cand; trk.keep = keep;

    pos = DMS_HEADLEN;
    for (;;) {
        unsigned dcrc, usum, number, pklen1, pklen2, unpklen, cmode, flags, use_len, stat_new, rank_new;
        const u8 *th;
        u64 data_start, next_pos;
        Bool crc_ok, ok, retry_ok = B_FALSE, stateful, repaired = B_FALSE, trunc, decoded = B_FALSE, hdr_fixed = B_FALSE;
        Bool key_unsure = B_FALSE;               /* the key of this track is one of several that match its checksum, or fits weakly */
        Bool rep_unsure = B_FALSE;               /* the repair of this track skipped a class of candidates with fewer wrong bits */
        Bool crc_unsure = B_FALSE;               /* the checksum of the unpacked data is right, the CRC of the packed data is not (or the
                                                  * file ends inside the track) */
        int r = 0;
        size_t rep_L = 0;                      /* the length of the track data when it is one byte off the declared one */
        size_t rep_L2 = 0;                     /* a second length to try when the first repair fails */
        u16 k_start;
        size_t enc_before;
        /* the highest track that the archive header announces (or, if more tracks were found, the last track of a
         * standard disk) was found: what follows is not a track */
        const Bool all_found = n_stored > 0 && last_num >= (maxnum > to ? tmax - 1 : to);

        if (pos >= size) break;                /* clean end of the data */
        th = data + pos;
        if (size - pos >= DMS_THLEN && !dms_header_at(data, size, pos) && !all_found &&
            dms_fix_header(data, size, pos, exp_num, hfix)) {
            /* a damaged byte in the header: the track is not lost */
            dms_log_note(&n_shown, "DMS: track header at offset %lu damaged and repaired (track %u)",
                         (unsigned long)pos, ((unsigned)hfix[2] << 8) | hfix[3]);
            th = hfix;
            hdr_fixed = B_TRUE;
            o->hdr_repaired++;
        }
        if (size - pos < DMS_THLEN || !dms_header_ok(th)) {
            u64 q;
            if (size - pos < DMS_THLEN || th[0] != 'T' || th[1] != 'R') {
                /* whatever follows the last track (text, zeros) is not an error: the highest track number of the
                 * archive header decides, if it was reached the rest is ignored */
                if (all_found) break;
                dms_log_error(&n_shown, "DMS: INVALID HEADER: track header expected at offset %lu (%lu bytes left)",
                              (unsigned long)pos, (unsigned long)(size - pos));
            } else if (dms_crc16(th, DMS_THLEN - 2) != (u16)(((unsigned)th[18] << 8) | th[19])) {
                dms_log_error(&n_shown, "DMS: INVALID HEADER: track header CRC mismatch at offset %lu",
                              (unsigned long)pos);
            } else {
                dms_log_error(&n_shown, "DMS: INVALID HEADER: track %u too big at offset %lu",
                              ((unsigned)th[2] << 8) | th[3], (unsigned long)pos);
            }
            any_error = B_TRUE;
            n_err++;
            /* not the end of the archive: go on at the next valid track header */
            if (size - pos < DMS_THLEN || !dms_resync(data, size, pos + 1, &q)) break;
            core_log_line(0, "  DMS: next track header found at offset %lu (%lu bytes skipped)", (unsigned long)q,
                    (unsigned long)(q - pos));
            pos = q;
            state_unsure = B_TRUE;               /* the skipped bytes may hold tracks */
            continue;
        }
        number  = ((unsigned)th[2] << 8) | th[3];
        exp_num = number + 1;
        pklen1  = ((unsigned)th[6] << 8) | th[7];
        pklen2  = ((unsigned)th[8] << 8) | th[9];
        unpklen = ((unsigned)th[10] << 8) | th[11];
        flags   = th[12];
        cmode   = th[13];
        usum    = ((unsigned)th[14] << 8) | th[15];
        dcrc    = ((unsigned)th[16] << 8) | th[17];

        data_start = pos + DMS_THLEN;
        trunc = size - data_start < pklen1;    /* the file ends inside the track: decode what is there */
        if (trunc) {
            next_pos = size;
            use_len = (unsigned)(size - data_start);
            crc_ok = B_FALSE;
            if (use_len + 1 == pklen1) rep_L = use_len;      /* the file ends one byte early: a byte lost, or a cut */
        } else {
            next_pos = data_start + pklen1;
            use_len = pklen1;
            crc_ok = dms_crc16(data + data_start, pklen1) == dcrc;
        }
        if (!crc_ok && !trunc) {
            /* the length in the header cannot be trusted (a byte lost or added): the next valid track header,
             * searched from the start of the data, tells where the track ends */
            u64 q = 0, lq = pklen1;       /* no later header: as declared */
            Bool found_q = dms_resync(data, size, data_start, &q);
            if (found_q) lq = q - data_start;
            if (!found_q && size - next_pos == 1) {
                rep_L = pklen1 + 1;            /* the file ends one byte late: a byte added in the data, or a stray byte */
                rep_L2 = pklen1;
            } else if (!found_q || q > next_pos + 1) rep_L = pklen1;    /* nothing says that the length is not the declared one */
            else if (lq == (u64)pklen1 + 1 || lq + 1 == (u64)pklen1 || lq == (u64)pklen1) rep_L = (size_t)lq;
            /* The data end at the next header when it is earlier than declared (bytes lost) or one byte later (a byte
             * added). A header found farther on is not a longer track: the header at the declared end is damaged, and
             * the next track is repaired or skipped when the loop gets there. */
            if (found_q && q != next_pos && (q < next_pos || q == next_pos + 1)) {
                if (q < next_pos) use_len = (unsigned)(q - data_start);
                core_log_line(0, "  DMS: track %u: the next track header is at offset %lu instead of %lu", number,
                        (unsigned long)q, (unsigned long)next_pos);
                next_pos = q;
            }
        }
        pos = next_pos;

        /* the key at the start of this track; the running key goes through its packed data */
        k_start = kcur;
        enc_before = enc_bytes;
        if (enc && (number != 80 || unpklen == DMS_TRACK_HALF)) {      /* 80 is the file description, unless the tracks are the 160 halves */
            kcur = dms_key_advance(kcur, data + data_start, (size_t)(next_pos - data_start));
            enc_bytes += (size_t)(next_pos - data_start);
        }

        /* tracks 80 (the file description), 0xFFFF (the banner) and the 1 KiB fake boot block are not disk data; the
         * 160 tracks of 5632 bytes are. They leave an empty dictionary. */
        if (unpklen <= 2048 || number >= DMS_MAX_TRACKS || (number >= DMS_STD_TRACKS && unpklen != DMS_TRACK_HALF)) {
            dms_init_decrunchers(x);
            continue;
        }

        stateful = cmode >= 2;
        trk.rep_ambig = 0;
        trk.unsure = state_unsure;
        trk.loud = B_FALSE;
        trk.pklen2 = pklen2; trk.unpklen = unpklen; trk.cmode = cmode; trk.flags = flags; trk.usum = usum;
        trk.enc = enc;
        trk.k0 = k_start;
        if (enc && key_search) {
            /* the first disk track of an encrypted archive: (1) the key that the data before it gave (a banner),
             * (2) not encrypted after all (the flag set by mistake), (3) the 65536 keys. The later tracks just follow
             * the running key, which synchronizes itself after a few bytes. */
            key_search = B_FALSE;
            decoded = B_TRUE;
            dms_init_decrunchers(x);
            ok = dms_decode_verify(&trk, data + data_start, use_len, &r, &retry_ok);
            if (!ok) {
                dms_init_decrunchers(x);
                trk.enc = B_FALSE;
                ok = dms_decode_verify(&trk, data + data_start, use_len, &r, &retry_ok);
                if (ok) {
                    enc = B_FALSE;
                    o->encrypted = B_FALSE;
                    dms_log_note(&n_shown, "DMS: the archive is marked as encrypted but its data is not: no decryption");
                } else {
                    trk.enc = B_TRUE;
                }
            }
            if (!ok && enc_before < 64) {
                core_log_line(0, "  DMS: encrypted archive: searching the decryption key of track %u (65536 candidates)", number);
                if (dms_find_key(&trk, data + data_start, use_len, number, &r, &retry_ok)) {
                    ok = B_TRUE;
                    kcur = dms_key_advance(trk.k0, data + data_start, use_len);
                    dms_log_note(&n_shown, "DMS: encrypted archive: decryption key 0x%04X found (the checksum of track %u is right)",
                                 (unsigned)trk.k0, number);
                    if (trk.ambiguous) {
                        key_unsure = B_TRUE;
                        dms_log_note(&n_shown, "DMS: encrypted archive: another key gives the right checksum for track %u too: "
                                     "its first bytes (up to about 20) are not certain", number);
                    }
                    if (trk.weakkey) {
                        key_unsure = B_TRUE;
                        dms_log_note(&n_shown, "DMS: encrypted archive: the key gives the right checksum for track %u but the "
                                     "unpacked data do not end where the packed data end: the key is not verified (a key that "
                                     "fits by chance is found about once in a search), the track is shown as not verified",
                                     number);
                    }
                } else {
                    dms_init_decrunchers(x);
                    trk.k0 = k_start;
                    ok = dms_decode_verify(&trk, data + data_start, use_len, &r, &retry_ok);
                    dms_log_error(&n_shown, "DMS: encrypted archive: no decryption key gives the right checksum for track %u", number);
                }
            }
        }
        if (!decoded && !crc_ok && !(enc && key_search && enc_before < 64)) {
            /* the CRC of the packed data is wrong: unpack them as they are first, the damage may be in bytes that the
             * decoder does not need. If the checksum of the unpacked track is right the track is kept; else the
             * decompressor goes back to its state and the repairs are tried */
            memcpy(trk.xr, x, sizeof(*x));
            ok = dms_decode_verify(&trk, data + data_start, use_len, &r, &retry_ok);
            decoded = B_TRUE;
            trk.loud = r != 0 || !dms_tail_ok(trk.unread);
            if (!ok && rep_L != 0) {
                memcpy(x, trk.xr, sizeof(*x));
                decoded = B_FALSE;
            }
        }
        if (!decoded && !crc_ok && rep_L != 0 && !(enc && key_search && enc_before < 64)) {   /* a lost, added or wrong byte or bit? */
            int what = 0;
            size_t at = 0;
            u8 val = 0;
            size_t used_L = rep_L;
            Bool done = dms_repair_track(&trk, data + data_start, rep_L, pklen1, (u16)dcrc, &retry_ok, &what, &at, &val);
            if (!done && rep_L2 != 0) {
                used_L = rep_L2;
                done = dms_repair_track(&trk, data + data_start, rep_L2, pklen1, (u16)dcrc, &retry_ok, &what, &at, &val);
            }
            if (!done && trk.rep_ambig)
                dms_log_note(&n_shown, "DMS: track %u: %u different repairs of one byte give the right CRC and the right checksum: "
                             "none is applied (the checksum of this mode cannot tell which is right)", number, trk.rep_ambig);
            if (done) {
                repaired = B_TRUE;
                if (used_L > pklen1 && next_pos < size && data_start + used_L == size) pos = size;   /* the byte that ended the file was part of the track */
                if (what >= 5) {
                    dms_log_note(&n_shown, "DMS: track %u repaired: %s (%u bit%s) at offset %lu of the track data (the CRC of the "
                                 "packed data and the checksum of the unpacked data are both right)", number,
                                 what == 5 ? "a burst of wrong bits corrected" : "two wrong bits corrected", (unsigned)val,
                                 val == 1 ? "" : "s", (unsigned long)at);
                    if (trk.rep_ambig) {
                        rep_unsure = B_TRUE;
                        dms_log_note(&n_shown, "DMS: track %u: %u repairs of one byte fit the CRC and the checksum too, and none of them "
                                     "was the only one: this correction was chosen by the search of wrong bits (fewest bits first) "
                                     "and is not completely verified, the track is shown as not verified", number, trk.rep_ambig);
                    }
                    if (trk.rep_skipped) {
                        rep_unsure = B_TRUE;
                        dms_log_note(&n_shown, "DMS: track %u: a class of candidates with fewer wrong bits was too large to be "
                                     "tried before this correction was found: the correction is not completely verified, the "
                                     "track is shown as not verified", number);
                    }
                } else
                    dms_log_note(&n_shown, "DMS: track %u repaired: %s 0x%02X at offset %lu of the track data (the CRC of the "
                                 "packed data and the checksum of the unpacked data are both right)", number,
                                 what == 1 ? "one extra byte removed from a run of" : what == 2 ? "one missing byte restored in a run of"
                                           : what == 3 ? "one missing byte restored, value" : "one wrong byte replaced, new value",
                                 (unsigned)val, (unsigned long)at);
            }
        }
        if (repaired) {
            ok = B_TRUE;
            if (enc) kcur = dms_key_advance(k_start, cand, pklen1);   /* the key goes through the repaired data */
        } else if (!decoded) ok = dms_decode_verify(&trk, data + data_start, use_len, &r, &retry_ok);
        if (!ok) {
            /* what could be decoded of a damaged track is kept (it is better than a hole in the disk) and the report
             * says so; nothing is kept when there is nothing to keep (an unknown method, no byte decoded) */
            Bool keep_it = r != 2 && trk.got > 0;
            char fate[112] = "discarded";
            if (keep_it) {
                if (trk.got < unpklen)
                    adx_snprintf(fate, sizeof(fate), "kept with errors (%lu of %u bytes decoded, the rest is zero)",
                             (unsigned long)trk.got, unpklen);
                else
                    adx_snprintf(fate, sizeof(fate), "kept with errors");
            }
            if (trunc)
                dms_log_error(&n_shown, "DMS: TRUNCATED, track %u %s", number, fate);
            else if (!crc_ok)
                dms_log_error(&n_shown, "DMS: CRC mismatch, track %u %s", number, fate);
            else if (r == 2)
                dms_log_error(&n_shown, "DMS: UNSUPPORTED METHOD %u, track %u %s", cmode, number, fate);
            else if (r != 0)
                dms_log_error(&n_shown, "DMS: CRC (decompression failed, mode %s), track %u %s", dms_mode_name(cmode),
                              number, fate);
            else
                dms_log_error(&n_shown, "DMS: CRC mismatch (track checksum, mode %s), track %u %s", dms_mode_name(cmode),
                              number, fate);
            any_error = B_TRUE;
            if (stateful) {
                if (flags & 1) state_unsure = B_TRUE;
                else { dms_init_decrunchers(x); state_unsure = B_FALSE; }   /* the encoder reset it after this track */
            }
            if (!keep_it) {
                n_err++;
                if (o->st[number] == DMT_ABSENT) o->st[number] = DMT_LOST;
                continue;
            }
            stat_new = (crc_ok && r == 0) ? DMT_UNVERIFIED : DMT_BEST;
            rank_new = 1;
        } else {
            if (trunc) {
                if (!repaired)
                    dms_log_note(&n_shown, "DMS: TRUNCATED, track %u: the file ends %u bytes early but the checksum of the unpacked "
                                 "data is right: track kept, shown as not verified", number, pklen1 - use_len);
            } else if (!crc_ok && !repaired)
                dms_log_note(&n_shown, "DMS: the packed data CRC of track %u does not match but the checksum of the unpacked "
                             "data does: track kept, shown as not verified", number);
            if (retry_ok)
                core_log_line(0, "  DMS: track %u unpacked from an empty dictionary (the previous tracks are damaged or missing)",
                        number);
            if (trk.quirks) {
                char qt[160];
                dms_quirk_text(trk.quirks, qt, sizeof(qt));
                dms_log_note(&n_shown, "DMS: track %u decoded with tolerance (%s): the checksum of the unpacked data is right",
                             number, qt);
            }
            if (state_unsure && (!(flags & 1) || (cmode >= 5 && pklen2 >= 8192))) state_unsure = B_FALSE;
            /* a right checksum with a wrong CRC of the packed data (or a file that ends inside the track) is not the
             * verification that a right pair gives: the track is kept, and says so */
            if (!repaired && (trunc || !crc_ok)) crc_unsure = B_TRUE;
            stat_new = (key_unsure || rep_unsure || crc_unsure) ? DMT_UNVERIFIED
                       : (repaired || hdr_fixed) ? DMT_REPAIRED : DMT_OK;
            rank_new = (key_unsure || rep_unsure || crc_unsure) ? 1 : 2;
        }
        if (tsize == 0) {
            tsize = unpklen;
            tmax = dms_tracks_for(tsize);
            img = (u8 *)xcalloc(tmax, tsize);
        } else if (unpklen != tsize) {
            dms_log_error(&n_shown, "DMS: track %u has size %u instead of %u, discarded", number, unpklen, tsize);
            any_error = B_TRUE;
            n_err++;
            if (o->st[number] == DMT_ABSENT) o->st[number] = DMT_LOST;
            continue;
        }
        if (number >= tmax) continue;          /* a track the image cannot hold (160-track numbers in a 80-track disk) */
        if (dms_rank(o->st[number]) > 0) {     /* a second copy of the track: only a better one replaces the first */
            if (dms_rank(o->st[number]) >= rank_new) {
                core_log_line(0, "  DMS: track %u appears twice: the first copy is kept", number);
                continue;
            }
            n_stored--;
        }
        memcpy(img + (size_t)number * tsize, b2, tsize);
        o->st[number] = (u8)stat_new;
        n_stored++;
        if (number > maxnum) maxnum = number;
        last_num = number;
    }

    for (t = 0; t < DMS_MAX_TRACKS; t++) {
        unsigned rk = dms_rank(o->st[t]);
        if (rk == 2) n_ver++;
        else if (rk == 1) n_kept++;
    }
    if (n_stored == 0 || (enc && n_ver == 0)) {
        /* nothing to show: no track, or an encrypted archive of which no track could be verified (decoded with a
         * wrong key it gives noise) */
        core_log_line(1, n_stored == 0 ? "DMS: no disk track found in the archive"
                                : "DMS: encrypted archive: no track could be decrypted");
        any_error = B_TRUE;
        o->refuse = enc ? REFUSE_ENCRYPTED : REFUSE_NODISK;
        rc = -1;
    } else {
        /* a standard DD or HD disk is always written at its full size (80 cylinders), missing tracks are zero; any
         * other geometry is written up to its highest track */
        size_t imgsize = (tsize == DMS_TRACK_DD || tsize == DMS_TRACK_HD || tsize == DMS_TRACK_HALF)
                             ? (size_t)tmax * tsize
                             : (size_t)(maxnum + 1) * tsize;
        unsigned missing = 0;

        if (tsize == DMS_TRACK_DD || tsize == DMS_TRACK_HD) imgsize = (size_t)DMS_STD_TRACKS * tsize;
        for (t = 0; t <= maxnum; t++) if (dms_rank(o->st[t]) == 0) missing++;
        if (missing > 0)
            core_log_line(0, "  DMS: %u tracks of the disk are missing (written as zeros)", missing);
        o->image = img;
        img = NULL;
        o->image_size = imgsize;
        o->tsize = tsize;
        o->maxnum = maxnum;
        for (t = 0; t < tmax; t++) {
            switch (o->st[t]) {
            case DMT_OK:         o->n_ok++; break;
            case DMT_REPAIRED:   o->n_repaired++; break;
            case DMT_UNVERIFIED: o->n_unverified++; break;
            case DMT_BEST:       o->n_best++; break;
            case DMT_LOST:       o->n_lost++; break;
            default:            o->n_absent++; break;
            }
        }
    }
    if (n_shown > DMS_MAX_LOGGED)
        core_log_line(0, "  DMS: %u further messages not shown (only the first %d are listed)", n_shown - DMS_MAX_LOGGED,
                DMS_MAX_LOGGED);
    if (g_dms_budget_hit) {
        o->budget_hit = B_TRUE;
        core_log_line(0, "  DMS: the search for repairs was stopped by the effort limit (%d trial unpacks)",
                DMS_REPAIR_BUDGET);
    }
    if (g_dms_bits_hit)
        core_log_line(0, "  DMS: the search for repairs of wrong bits was stopped by the limit of the archive (half of the "
                "trials of the repairs)");
    if (g_dms_bits_cut)
        core_log_line(0, "  DMS: in some track the search for repairs of wrong bits did not try every candidate: a class was too large "
                "for the limit of a track (%d trial unpacks)", DMS_BITS_TRIALS);
    o->any_error = any_error;
    if (n_kept)
        core_log_line(0, "  DMS: %u tracks extracted (%u of them not verified or with errors, kept as decoded), %u in error",
                n_ver + n_kept, n_kept, n_err);
    else
        core_log_line(0, "  DMS: %u tracks extracted, %u in error", n_ver, n_err);
    free(img);
    free(b1);
    free(b2);
    free(cand);
    free(keep);
    free(x);
    free(xs);
    free(xp);
    free(xr);
    return rc;
}

/* ---------------------------------------------------------------------------------------------------- */
/* ADF file system reader (OFS/FFS) with the recovery of damaged disks                                    */
/* ---------------------------------------------------------------------------------------------------- */

#define ADF_BLOCK_SIZE  512
#define RQ_UNSURE       1               /* per block (DMS): the track is not verified, or best effort: its data may be wrong */
#define RQ_LOST         2               /* per block (DMS): the track is lost or not in the archive: its blocks hold zeros */
#define T_HEADER   2
#define T_DATA     8
#define T_LIST     16
#define T_DIRC     33                         /* directory cache block (DC-OFS / DC-FFS) */
#define ST_ROOT    1
#define ST_USERDIR 2
#define ST_FILE    (-3)
#define HT_SIZE    72
#define ADF_MAX_DEPTH 256
#define ADF_PATH_MAX  48                      /* levels of a path rebuilt for a recovered file */
#define read_be32 rd32

typedef struct { u64 key; u32 blk; } adf_oent_t;    /* OFS data block: key = header_key << 32 | seq_num */
typedef struct { u32 blk; Bool strict; } adf_hdr_t;      /* header block found by the scan (strict: checksum right) */
typedef struct { u32 blk; u8 name[32]; size_t nlen; } adf_ent_t;

/* Recovery: the files and the data blocks that the directory tree does not reach (folder _RECOVERED) */
/* node 0: _RECOVERED. The children of a node (directories) and its files are lists in the order in which they were made: child and
 * lastchild, file and lastfile are numbers + 1 (0: none), sib is the next directory of the same parent and next the next file */
typedef struct { u32 dirblk; i32 parent; u8 name[32]; size_t nlen; u32 child, lastchild, file, lastfile, sib; } adf_rnode_t;
typedef struct { u32 blk; i32 node; Bool strict; u32 next; } adf_rfile_t;
typedef struct { u32 hk; u32 maxseq; unsigned missing; u64 total; } adf_rdata_t;

typedef struct {
    u8  *data;                 /* the image (owned by the caller) */
    u64  size;
    u32  nblk;
    u32  root_blk;
    int       is_ffs;
    u8  *visited;              /* header blocks reached by the walk of the whole disk */
    u8  *used;                 /* the blocks that the file system uses: the tree, its structures and what _RECOVERED holds */
    u8  *claim;                /* where adf_file_data marks the blocks that it reads (the walk and the recovery set it) */
    const u8 *qual;            /* NULL, or per block RQ_* (DMS): how far the track of the block can be trusted (not owned) */
    int  unsure_hit;           /* set by adf_file_data: it used a block of a track that is not verified (or best effort) */
    u32 *seen;                 /* cycle detection of one directory listing (stamp = gen) */
    u32  gen;
    int       has_error;            /* block or chain error */
    int       quiet;                /* > 0: errors are noted but not written to the report (a repeated read) */
    Bool      boot_ok;              /* the bootblock is "DOS" + flags 0-7 */
    Bool      root_damaged;         /* root block with a wrong checksum, accepted */
    Bool      rootless;             /* no usable root block: only the recovery can show files */
    adf_oent_t *oidx;               /* OFS data blocks sorted by (header, sequence): built when first needed */
    size_t    noidx;
    Bool      oidx_done;
    adf_hdr_t *hf, *hd;             /* file headers and user directory headers found by the scan */
    size_t    nhf, nhd;
    Bool      hscan_done;
    Bool      strict_oidx;          /* index only the OFS data blocks whose checksum is right (no root block, no file header) */
    Bool      headerless;           /* no root block and no file header: the files are rebuilt from the OFS data blocks */
    u32  n_dup;                /* OFS data blocks left out of the index: same (header, sequence) as another block */
    /* statistics of the walk of the whole disk */
    u32  n_files, n_dirs, n_part, n_lost;
    /* damaged blocks, by track (a track = a cylinder: 22 blocks of a DD disk, 44 of an HD disk) */
    u32  per_cyl, ntracks;
    u8  *badtrk;
    u8  *badmap;               /* the damaged blocks reported so far, one byte per block */
    u32  nbad;                 /* the number of different damaged blocks reported */
    /* recovery */
    adf_rnode_t *rnode;  size_t nrnode;
    u32  *rhash;  size_t rhash_cap;      /* the nodes by (parent, directory block): open addressing, a node number + 1 (0: empty) */
    adf_rfile_t *rfile;  size_t nrfile;
    adf_rdata_t *rdata;  size_t nrdata;
} adf_img_t;

static void adf_free(adf_img_t *img)
{
    free(img->visited);
    free(img->used);
    free(img->seen);
    free(img->oidx);
    free(img->hf);
    free(img->hd);
    free(img->badtrk);
    free(img->badmap);
    free(img->rnode);
    free(img->rhash);
    free(img->rfile);
    free(img->rdata);
    memset(img, 0, sizeof(*img));
}

/* A structural error of the image: flags it and, unless the read is a repeat, writes it to the report */
static void adf_vfail(adf_img_t *img, const char *fmt, va_list ap) PRINTF_LIKE(2, 0);
static void adf_vfail(adf_img_t *img, const char *fmt, va_list ap)
{
    char msg[512];
    adx_vsnprintf(msg, sizeof(msg), fmt, ap);
    msg[sizeof(msg) - 1] = 0;
    img->has_error = 1;
    if (!img->quiet) core_log_line(1, "ADF: %s", msg);
}

static void adf_fail(adf_img_t *img, const char *fmt, ...) PRINTF_LIKE(2, 3);
static void adf_fail(adf_img_t *img, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    adf_vfail(img, fmt, ap);
    va_end(ap);
}

/* The first problem found in a file is written to the report; the next ones only flag the error */
static void adf_note(adf_img_t *img, Bool *noted, const char *fmt, ...) PRINTF_LIKE(3, 4);
static void adf_note(adf_img_t *img, Bool *noted, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (!*noted) adf_vfail(img, fmt, ap);
    else img->has_error = 1;
    va_end(ap);
    *noted = B_TRUE;
}

/* Marks the track of a damaged block and counts the block once, however many pointers lead to it */
static void adf_note_bad(adf_img_t *img, u32 blk)
{
    if (!img->badtrk || !img->badmap || blk >= img->nblk) return;
    if (!img->badmap[blk]) {
        img->badmap[blk] = 1;
        img->nbad++;
    }
    if (blk / img->per_cyl < img->ntracks) img->badtrk[blk / img->per_cyl] = 1;
}

/* Name of a header for a message: Latin-1 turned into printable ASCII */
static void adf_log_name(const u8 *n, size_t len, char *out, size_t cap)
{
    size_t i, k = 0;
    for (i = 0; i < len && k + 1 < cap; i++) out[k++] = (n[i] >= 32 && n[i] < 127) ? (char)n[i] : '?';
    out[k] = 0;
}


static const u8 *adf_block(const adf_img_t *img, u32 b)
{
    if (b == 0 || b >= img->nblk) return NULL;
    return img->data + (size_t)b * ADF_BLOCK_SIZE;
}

static u32 adf_sum(const u8 *blk)
{
    u32 sum = 0;
    int i;
    for (i = 0; i < 128; i++) sum += read_be32(blk + i * 4);
    return sum;
}

/* Valid root block: type 2, sec_type 1, sum of the 128 longs = 0 */
static Bool adf_is_root_block(const u8 *blk)
{
    return read_be32(blk) == T_HEADER && read_be32(blk + 508) == ST_ROOT && adf_sum(blk) == 0;
}

/* Root block with a wrong checksum: type 2, sec_type 1 and at least one hash table entry that points
 * at a header block of the image (a damaged root of a disk that still has its files) */
static Bool adf_root_plausible(const adf_img_t *img, u32 b)
{
    const u8 *blk = img->data + (size_t)b * ADF_BLOCK_SIZE;
    int h;
    if (read_be32(blk) != T_HEADER || read_be32(blk + 508) != ST_ROOT) return B_FALSE;
    for (h = 0; h < HT_SIZE; h++) {
        u32 p = read_be32(blk + 24 + h * 4);
        if (p >= 2 && p < img->nblk && p != b && read_be32(img->data + (size_t)p * ADF_BLOCK_SIZE) == T_HEADER)
            return B_TRUE;
    }
    return B_FALSE;
}

/*
 * Finds the root block. A size that is not a multiple of 512 is accepted (the whole blocks are used), a
 * bootblock that is not "DOS" is accepted when the root block is valid (custom bootblocks of games and demos on
 * a disk that has a normal file system), and a root block whose checksum is wrong is accepted when its hash table
 * still points at header blocks. Returns 0 if the image is
 * handled as DOS; otherwise -1 and *why gives the reason (img->nblk is set whenever the image has 8 blocks).
 */
static int adf_find_geometry(adf_img_t *img, const char **why)
{
    u32 cand, best = ADX_U32_MAX, best_dist = ADX_U32_MAX, center, b, k;
    static const u32 std_root[2] = { 880, 1760 };      /* DD and HD: the root of a truncated image stays here */

    if (img->size < 8 * ADF_BLOCK_SIZE) { *why = "image below 8 blocks"; return -1; }
    if (img->size / ADF_BLOCK_SIZE > 0x7FFFFFFFu) { *why = "image too large"; return -1; }
    img->nblk = (u32)(img->size / ADF_BLOCK_SIZE);
    img->boot_ok = img->data[0] == 'D' && img->data[1] == 'O' && img->data[2] == 'S' && img->data[3] <= 7;
    img->is_ffs = img->boot_ok ? (img->data[3] & 1) != 0 : 0;
    cand = (img->nblk + 1) / 2;
    if (adf_is_root_block(img->data + (size_t)cand * ADF_BLOCK_SIZE)) { img->root_blk = cand; return 0; }

    center = img->nblk / 2;
    for (b = 0; b < img->nblk; b++) {
        u32 dist;
        if (!adf_is_root_block(img->data + (size_t)b * ADF_BLOCK_SIZE)) continue;
        dist = b > center ? b - center : center - b;
        if (dist < best_dist) { best_dist = dist; best = b; }   /* on ties: lower block */
    }
    if (best != ADX_U32_MAX) { img->root_blk = best; return 0; }

    /* damaged root: the usual places first, then the nearest to the center */
    if (cand < img->nblk && adf_root_plausible(img, cand)) { img->root_blk = cand; img->root_damaged = B_TRUE; return 0; }
    for (k = 0; k < 2; k++)
        if (std_root[k] < img->nblk && adf_root_plausible(img, std_root[k])) {
            img->root_blk = std_root[k];
            img->root_damaged = B_TRUE;
            return 0;
        }
    for (b = 2; b < img->nblk; b++) {
        u32 dist;
        if (!adf_root_plausible(img, b)) continue;
        dist = b > center ? b - center : center - b;
        if (dist < best_dist) { best_dist = dist; best = b; }
    }
    if (best != ADX_U32_MAX) { img->root_blk = best; img->root_damaged = B_TRUE; return 0; }
    *why = img->boot_ok ? "no valid root block" : "bootblock not recognized and no valid root block";
    return -1;
}

/* A header block (type 2) that points at itself: a file header (ST_FILE) or a user directory
 * (ST_USERDIR). Returns the sec_type, 0 if the block is neither. *strict: the checksum is right. */
static int adf_self_header(const adf_img_t *img, u32 b, Bool *strict)
{
    const u8 *blk;
    i32 st;
    if (b < 2 || b >= img->nblk) return 0;
    blk = img->data + (size_t)b * ADF_BLOCK_SIZE;
    if (read_be32(blk) != T_HEADER || read_be32(blk + 4) != b) return 0;
    st = (i32)read_be32(blk + 508);
    if (st != ST_FILE && st != ST_USERDIR) return 0;
    if (blk[432] == 0 || blk[432] > 30) return 0;
    if (st == ST_FILE && (read_be32(blk + 8) > HT_SIZE || read_be32(blk + 324) > img->size)) return 0;
    if (strict) *strict = adf_sum(blk) == 0;
    return st;
}

static void adf_hdr_push(adf_hdr_t **v, size_t *n, size_t *cap, u32 blk, Bool strict)
{
    if (*n >= *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *v = (adf_hdr_t *)xrealloc(*v, *cap * sizeof(**v));
    }
    (*v)[*n].blk = blk;
    (*v)[*n].strict = strict;
    (*n)++;
}

/* One pass over the image: every file header and user directory header block (strict or not) */
static void adf_scan_headers(adf_img_t *img)
{
    u32 b;
    size_t capf = 0, capd = 0;
    if (img->hscan_done) return;
    img->hscan_done = B_TRUE;
    for (b = 2; b < img->nblk; b++) {
        Bool strict = B_FALSE;
        int st;
        if (read_be32(img->data + (size_t)b * ADF_BLOCK_SIZE) != T_HEADER) continue;
        st = adf_self_header(img, b, &strict);
        if (st == ST_FILE) adf_hdr_push(&img->hf, &img->nhf, &capf, b, strict);
        else if (st == ST_USERDIR) adf_hdr_push(&img->hd, &img->nhd, &capd, b, strict);
    }
}

/*
 * One file header block, for the decision between OFS and FFS: of the files whose first data block can be looked at (*seen), how
 * many have there a T_DATA block that names this header and has sequence number 1 (*hits). The first data block of an OFS file
 * is such a block; a block of FFS file data does not look like that.
 */
static void adf_flavor_file(const adf_img_t *img, u32 hb, unsigned *seen, unsigned *hits)
{
    const u8 *h = img->data + (size_t)hb * ADF_BLOCK_SIZE, *d;
    if (read_be32(h + 324) == 0) return;
    d = adf_block(img, read_be32(h + 24 + (HT_SIZE - 1) * 4));
    if (!d) return;
    (*seen)++;
    if (read_be32(d) == T_DATA && read_be32(d + 4) == hb && read_be32(d + 8) == 1) (*hits)++;
}

/*
 * What the files that the tree of directories reaches say of the format (adf_flavor_file for each of them). The tree is followed
 * from the root block through the hash tables and the hash chains, with marks of its own and without a message: the walk that reads
 * the disk comes later and needs the format. The headers that the tree does not reach are left out on purpose: a disk that was
 * formatted over another one keeps the headers and the blocks of the old files in its free blocks, and they say nothing of the file
 * system that is alive.
 */
static void adf_flavor_tree(const adf_img_t *img, unsigned *seen, unsigned *hits)
{
    u8 *mark = (u8 *)xcalloc(img->nblk, 1);
    u32 *stack = NULL;
    size_t nst = 0, cst = 0;

    cst = 16;
    stack = (u32 *)xmalloc(cst * sizeof(u32));
    mark[img->root_blk] = 1;
    stack[nst++] = img->root_blk;
    while (nst > 0) {
        const u8 *dir = img->data + (size_t)stack[--nst] * ADF_BLOCK_SIZE;
        int h;
        for (h = 0; h < HT_SIZE; h++) {
            u32 p = read_be32(dir + 24 + h * 4);
            while (p >= 2 && p < img->nblk && !mark[p]) {
                const u8 *eh = img->data + (size_t)p * ADF_BLOCK_SIZE;
                Bool strict = B_FALSE;
                int st;
                mark[p] = 1;
                if (read_be32(eh) != T_HEADER) break;
                st = adf_self_header(img, p, &strict);
                if (st == ST_USERDIR) {
                    if (nst >= cst) {
                        cst *= 2;
                        stack = (u32 *)xrealloc(stack, cst * sizeof(u32));
                    }
                    stack[nst++] = p;
                } else if (st == ST_FILE && strict) {
                    adf_flavor_file(img, p, seen, hits);
                }
                p = read_be32(eh + 496);                        /* the hash chain */
            }
        }
    }
    free(stack);
    free(mark);
}

/*
 * OFS or FFS from the data, which the bootblock may say wrong: a bootblock that says FFS on a disk whose files have OFS blocks
 * is read as OFS; without a DOS bootblock, no OFS block at all means FFS. What decides is the file system that is alive:
 *   - with a root block, the files that the tree reaches (adf_flavor_tree). Old OFS headers and blocks that a format to FFS left
 *     in the free blocks do not count. With a DOS bootblock and no file to look at, the bootblock decides.
 *   - without a root block, or without a DOS bootblock and no file in the tree, the headers that are left: here the old and the
 *     new files cannot be told apart, so the majority decides (a bootblock that says FFS needs more than half of the headers to
 *     show OFS blocks to be overruled; a bootblock that says OFS is not overruled).
 */
static void adf_detect_flavor(adf_img_t *img, Bool rootless)
{
    size_t i;
    unsigned hits = 0, seen = 0;
    Bool boot_ffs = img->is_ffs ? B_TRUE : B_FALSE;

    if (!rootless) {
        adf_flavor_tree(img, &seen, &hits);
        if (seen > 0) {
            if (hits > 0) {
                if (boot_ffs) core_log_line(0, "  ADF: the bootblock says FFS but %u file(s) have OFS data blocks: read as OFS", hits);
                img->is_ffs = 0;
            } else if (!img->boot_ok) {
                img->is_ffs = 1;
            }
            return;
        }
        if (img->boot_ok) return;
    }
    adf_scan_headers(img);
    hits = 0;
    seen = 0;
    for (i = 0; i < img->nhf; i++)
        if (img->hf[i].strict) adf_flavor_file(img, img->hf[i].blk, &seen, &hits);
    if (img->boot_ok) {
        if (boot_ffs && (u64)hits * 2 > seen) {
            core_log_line(0, "  ADF: the bootblock says FFS but %u of %u file header(s) have OFS data blocks: read as OFS", hits, seen);
            img->is_ffs = 0;
        }
    } else if (hits > 0 && (u64)hits * 2 >= seen) {
        img->is_ffs = 0;
    } else if (seen > 0) {
        img->is_ffs = 1;
    }
}

static int adf_oent_cmp(const void *pa, const void *pb)
{
    const adf_oent_t *a = (const adf_oent_t *)pa, *b = (const adf_oent_t *)pb;
    if (a->key != b->key) return a->key < b->key ? -1 : 1;
    return (a->blk > b->blk) - (a->blk < b->blk);
}

/* Index of the OFS data blocks by (file header block, sequence number) */
static void adf_oidx_build(adf_img_t *img)
{
    u32 b;
    size_t cap = 0;
    if (img->oidx_done) return;
    img->oidx_done = B_TRUE;
    for (b = 2; b < img->nblk; b++) {
        const u8 *blk = img->data + (size_t)b * ADF_BLOCK_SIZE;
        u32 hk, seq;
        if (read_be32(blk) != T_DATA) continue;
        if (img->strict_oidx && adf_sum(blk) != 0) continue;
        hk = read_be32(blk + 4);
        seq = read_be32(blk + 8);
        if (hk < 2 || hk >= img->nblk || seq == 0 || read_be32(blk + 12) > ADF_BLOCK_SIZE - 24) continue;
        if (img->noidx >= cap) {
            cap = cap ? cap * 2 : 256;
            img->oidx = (adf_oent_t *)xrealloc(img->oidx, cap * sizeof(*img->oidx));
        }
        img->oidx[img->noidx].key = ((u64)hk << 32) | seq;
        img->oidx[img->noidx].blk = b;
        img->noidx++;
    }
    if (img->noidx > 1) {
        size_t i, j, k = 0;
        qsort(img->oidx, img->noidx, sizeof(*img->oidx), adf_oent_cmp);
        /* The same (header, sequence) in more than one block (an old copy that was never cleared, a copy of a block):
         * one entry stays, so that every lookup gives the same block. A block with a right checksum goes before one
         * with a wrong checksum; among equals the lowest block number wins (the blocks of a key are in that order). */
        for (i = 0; i < img->noidx; i = j) {
            size_t best = i;
            j = i + 1;
            while (j < img->noidx && img->oidx[j].key == img->oidx[i].key) j++;
            if (j - i > 1) {
                size_t m;
                for (m = i; m < j; m++)
                    if (adf_sum(img->data + (size_t)img->oidx[m].blk * ADF_BLOCK_SIZE) == 0) {
                        best = m;
                        break;
                    }
                img->n_dup += (u32)(j - i - 1);
            }
            img->oidx[k++] = img->oidx[best];
        }
        img->noidx = k;
    }
}

/* OFS data blocks with a right checksum and a plausible (file header, sequence number). A disk that has neither a root
 * block nor any file header block but still has them holds files that can be rebuilt from their data blocks */
static unsigned adf_valid_data_blocks(const adf_img_t *img)
{
    u32 b;
    unsigned n = 0;
    for (b = 2; b < img->nblk; b++) {
        const u8 *blk = img->data + (size_t)b * ADF_BLOCK_SIZE;
        u32 hk, seq;
        if (read_be32(blk) != T_DATA || adf_sum(blk) != 0) continue;
        hk = read_be32(blk + 4);
        seq = read_be32(blk + 8);
        if (hk < 2 || hk >= img->nblk || seq == 0 || seq > img->nblk || read_be32(blk + 12) > ADF_BLOCK_SIZE - 24) continue;
        n++;
    }
    return n;
}

/* first entry with key >= `key` (index in oidx), noidx if none */
static size_t adf_oidx_lower(const adf_img_t *img, u64 key)
{
    size_t lo = 0, hi = img->noidx;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (img->oidx[mid].key < key) lo = mid + 1; else hi = mid;
    }
    return lo;
}

/* The data block number `seq` (from 1) of the OFS file whose header is `hk`, or 0 */
static u32 adf_oidx_find(adf_img_t *img, u32 hk, u32 seq)
{
    u64 key = ((u64)hk << 32) | seq;
    size_t i;
    if (img->is_ffs) return 0;
    adf_oidx_build(img);
    i = adf_oidx_lower(img, key);
    return (i < img->noidx && img->oidx[i].key == key) ? img->oidx[i].blk : 0;
}

/* Size of an OFS file from its data blocks: (highest sequence - 1) * 488 + the size of that block; 0 if none */
static u64 adf_oidx_size(adf_img_t *img, u32 hk)
{
    size_t i;
    const adf_oent_t *last = NULL;
    if (img->is_ffs) return 0;
    adf_oidx_build(img);
    for (i = adf_oidx_lower(img, ((u64)hk << 32) | 1); i < img->noidx && (img->oidx[i].key >> 32) == hk; i++)
        last = &img->oidx[i];
    if (!last) return 0;
    return ((u64)(last->key & 0xFFFFFFFFu) - 1) * (ADF_BLOCK_SIZE - 24) +
           read_be32(img->data + (size_t)last->blk * ADF_BLOCK_SIZE + 12);
}

/* How a data block of an OFS file turned out (adf_ofs_pick) */
#define OB_INDEX    0x01u   /* not the block that the table names: found through the index (header, sequence) */
#define OB_SUMBAD   0x02u   /* wrong checksum: the data are used, but nothing says that they are right */
#define OB_SHORT    0x04u   /* the block holds fewer bytes than the file needs at this position: the rest is zero */
#define OB_HDRBAD   0x08u   /* damaged header: the body is used as it is */
#define OB_FOREIGN  0x10u   /* (not used) a right data block of another file or of another position */
#define OB_UNSURE   (OB_SUMBAD | OB_SHORT | OB_HDRBAD)   /* kept, but the file cannot be called right */

/*
 * How well block `d` can stand for data block number `seq` (from 1) of the OFS file whose header is `hdr_blk`, which
 * needs `expect` bytes there. 4: verified (it names this file and this position, its checksum is right and it holds all
 * the bytes); 3: right but too short; 2: the checksum is wrong; 1: the header is damaged, the body is used as it is;
 * 0: not usable. *len is how many bytes to copy and *st the OB_* flag that goes with the grade.
 * A data block that names another file or position is used only if its checksum is wrong, which is how a damaged
 * header looks. With a right checksum it is a right block of something else, and it is never copied into this file.
 */
static int adf_ofs_grade(const u8 *d, u32 hdr_blk, u32 seq, size_t expect, size_t *len, unsigned *st)
{
    u32 t = read_be32(d);
    size_t i;

    *len = 0;
    *st = 0;
    if (t == T_DATA) {
        u32 dsz = read_be32(d + 12);
        Bool sum_ok = adf_sum(d) == 0;
        if (read_be32(d + 4) != hdr_blk || read_be32(d + 8) != seq) {
            if (sum_ok) {
                *st = OB_FOREIGN;
                return 0;
            }
            *st = OB_HDRBAD;
            *len = expect;
            return 1;
        }
        if (dsz > ADF_BLOCK_SIZE - 24) {
            *st = OB_HDRBAD;
            *len = expect;
            return 1;
        }
        *len = dsz < expect ? dsz : expect;
        if (!sum_ok) {
            *st = OB_SUMBAD;
            return 2;
        }
        if (dsz < expect) {
            *st = OB_SHORT;
            return 3;
        }
        return 4;
    }
    if (t == T_HEADER || t == T_LIST || t == T_DIRC) return 0;
    for (i = 24; i < ADF_BLOCK_SIZE; i++)
        if (d[i]) {                      /* no structure of the file system, but data: only its header is damaged */
            *st = OB_HDRBAD;
            *len = expect;
            return 1;
        }
    return 0;
}

/*
 * One data block of an OFS file: `db` is what the block table says (0 if the table is lost), `seq` the position (from 1)
 * in the file, `expect` the bytes that the file needs there. The block of the table is used if it is verified. Else the
 * block that names this file and this position (adf_oidx_find) is used if it is better. Else the table's block is used
 * as well as it can be (OB_SUMBAD, OB_SHORT, OB_HDRBAD in *st: the file is then "incomplete or unverified"), unless it is
 * a right block of another file (OB_FOREIGN) or no data block at all.
 * Returns 0 (src and len are set, *blk is the block used, *st how it turned out) or -1 (nothing can be used).
 */
static int adf_ofs_pick(adf_img_t *img, u32 hdr_blk, u32 seq, u32 db, size_t expect,
                        const u8 **src, size_t *len, unsigned *st, u32 *blk)
{
    const u8 *d = adf_block(img, db), *c = NULL;
    u32 ib;
    size_t dlen = 0, clen = 0;
    unsigned dst = 0, cst = 0;
    int dq = 0, cq = 0;

    *src = NULL;
    *len = 0;
    *st = 0;
    *blk = db;
    if (d) {
        dq = adf_ofs_grade(d, hdr_blk, seq, expect, &dlen, &dst);
        if (dq == 4) {                                   /* the usual case */
            *src = d + 24;
            *len = dlen;
            return 0;
        }
    }
    ib = adf_oidx_find(img, hdr_blk, seq);
    if (ib != 0 && ib != db && (c = adf_block(img, ib)) != NULL) cq = adf_ofs_grade(c, hdr_blk, seq, expect, &clen, &cst);
    if (cq > dq) {
        *src = c + 24;
        *len = clen;
        *st = cst | OB_INDEX;
        *blk = ib;
        return 0;
    }
    if (dq > 0) {
        *src = d + 24;
        *len = dlen;
        *st = dst;
        return 0;
    }
    *st = dst;
    return -1;
}

/*
 * Contents of a file. The data block table is stored backwards: the i-th
 * block (from 0) of the header/extension block sits in slot (71 - i), i.e.
 * at offset 24 + (71 - i) * 4; extension blocks (T_LIST) are chained from
 * offset 504. Every block is placed at its position (i * block size, as the
 * file system does). A block that cannot be read is replaced by zeros of the
 * length it should have had, and the file is reported as incomplete; the file
 * is deleted only if no block is readable. In an OFS file every data block is
 * verified (adf_ofs_pick): the blocks that the table cannot give or that fail the
 * checks (broken chain, damaged block header, block of another file, wrong checksum,
 * too few bytes) are looked up by (header, sequence number), and a size field
 * that makes no sense is taken from the data blocks.
 * What is kept although it is not verified (a data block with a wrong checksum, a
 * damaged header or too few bytes; a header or an extension block with a wrong
 * checksum) makes the file incomplete too: *bad_out counts those blocks.
 * Returns 0 (with *out malloc'ed, also for an empty file), 1 (incomplete or
 * unverified) or -1. out == NULL: a dry run that only reports the state of the file.
 */
static int adf_file_data(adf_img_t *img, u32 hdr_blk, const char *nm,
                         u8 **out, size_t *out_size, unsigned *bad_out)
{
    const u8 *hdr = adf_block(img, hdr_blk), *cur;
    u32 byte_size, per_blk, need, limit, i, got = 0, cptr = 0, *ptr = NULL, stamp;
    size_t n, tk = 0, tn = 0;
    u8 *buf;
    unsigned bad = 0, good = 0, found = 0;
    Bool noted = B_FALSE;

    if (out) *out = NULL;
    if (out_size) *out_size = 0;
    *bad_out = 0;
    if (img->claim) img->claim[hdr_blk] = 1;
    img->unsure_hit = 0;
    if (img->qual && (img->qual[hdr_blk] & RQ_UNSURE)) img->unsure_hit = 1;
    if (adf_sum(hdr) != 0) {                            /* kept (best effort), but the table and the size are not verified */
        adf_fail(img, "file '%s': header block %u has a wrong checksum: its data are used but not verified", nm,
                 hdr_blk);
        adf_note_bad(img, hdr_blk);
        noted = B_TRUE;
        bad++;
    }
    byte_size = read_be32(hdr + 324);
    if ((u64)byte_size > img->size) {
        u64 sz = adf_oidx_size(img, hdr_blk);
        if (sz == 0 || sz > img->size) {
            adf_fail(img, "file '%s': size %u inconsistent with the image", nm, byte_size);
            return -1;
        }
        adf_fail(img, "file '%s': size %u inconsistent with the image: %lu bytes from the data blocks", nm,
                 byte_size, (unsigned long)sz);
        noted = B_TRUE;
        byte_size = (u32)sz;
        bad++;
    }
    per_blk = img->is_ffs ? ADF_BLOCK_SIZE : ADF_BLOCK_SIZE - 24;
    need = (u32)(((u64)byte_size + per_blk - 1) / per_blk);
    if (need == 0) {
        if (read_be32(hdr + 8) != 0) {
            adf_fail(img, "file '%s': size 0 but data blocks present", nm);
            return -1;
        }
        if (out) *out = (u8 *)xmalloc(1);
        *bad_out = bad;
        return bad ? 1 : 0;
    }
    /* ptr: the block numbers that the table gives (0: unknown). It grows with the pointers that the header and its extension
     * blocks really hold, not with the size that the header says (a damaged or forged header can say any size) */
    stamp = ++img->gen;                             /* the blocks of the chain that were reached: a block twice is a cycle */
    img->seen[hdr_blk] = stamp;
    cur = hdr;
    for (;;) {
        u32 high_seq = read_be32(cur + 8), take, ext;
        if (high_seq > HT_SIZE) {
            adf_note(img, &noted, "file '%s': high_seq %u out of range", nm, high_seq);
            break;
        }
        take = need - got < high_seq ? need - got : high_seq;
        if (got + take > cptr) {
            cptr = cptr ? cptr * 2 : HT_SIZE;
            if (cptr < got + take) cptr = got + take;
            if (cptr > need) cptr = need;
            ptr = (u32 *)xrealloc(ptr, (size_t)cptr * sizeof(u32));
        }
        for (i = 0; i < take; i++) ptr[got++] = read_be32(cur + 24 + (HT_SIZE - 1 - i) * 4);
        if (got >= need) break;
        ext = read_be32(cur + 504);
        if (ext == 0) {
            adf_note(img, &noted, "file '%s': block chain too short (%u of %u)", nm, got, need);
            break;
        }
        cur = adf_block(img, ext);
        if (!cur) {
            adf_note(img, &noted, "file '%s': extension block %u outside the image", nm, ext);
            break;
        }
        if (read_be32(cur) != T_LIST) {
            adf_note(img, &noted, "file '%s': block %u is not an extension block", nm, ext);
            break;
        }
        if (img->seen[ext] == stamp) {
            adf_note(img, &noted, "file '%s': extension block %u is reached twice: cycle in the block chain", nm, ext);
            break;
        }
        img->seen[ext] = stamp;
        {
            /* an extension block names its owner (the header of the file) and has the secondary type of a file; a block of
             * another file has a right checksum too, and its table must not be taken for this file's. A block with a
             * wrong checksum is kept (best effort) if it still names its owner or itself. */
            const Bool sum_ok = adf_sum(cur) == 0;
            const u32 owner = read_be32(cur + 500);
            const Bool foreign = sum_ok ? (owner != hdr_blk || (i32)read_be32(cur + 508) != ST_FILE)
                                        : (owner != hdr_blk && read_be32(cur + 4) != ext);
            if (foreign) {
                adf_note(img, &noted, "file '%s': extension block %u belongs to another file (owner %u): it is not used", nm,
                         ext, owner);
                adf_note_bad(img, ext);
                break;
            }
            if (!sum_ok) {
                adf_note(img, &noted, "file '%s': extension block %u has a wrong checksum: its data are used but not verified", nm, ext);
                adf_note_bad(img, ext);
                bad++;
            }
        }
        if (img->claim) img->claim[ext] = 1;
        if (img->qual && (img->qual[ext] & RQ_UNSURE)) img->unsure_hit = 1;
    }
    buf = out ? (u8 *)xcalloc(byte_size, 1) : NULL;        /* out == NULL: only check the file (dry run) */
    /*
     * The positions of the file are 0 .. need-1. The table gives the first `got`. For the others only an OFS data block that names
     * this file and the position can still stand in (the index, sorted by header and sequence): the ones that the index has for
     * this header after the table are tn entries from tk on, and they are the only positions that are looked at. All the other
     * positions are missing and are counted at once, whatever size the header claims.
     */
    limit = need;
    if (got < need) {
        limit = got;
        if (!img->is_ffs) {
            adf_oidx_build(img);
            tk = adf_oidx_lower(img, ((u64)hdr_blk << 32) | ((u64)got + 1));
            while (tk + tn < img->noidx && (u32)(img->oidx[tk + tn].key >> 32) == hdr_blk &&
                   (u32)(img->oidx[tk + tn].key & 0xFFFFFFFFu) <= need) tn++;
        }
        bad += need - got - (u32)tn;                    /* missing: the table gives no more and nothing else can */
    }
    for (n = 0; n < (size_t)limit + tn; n++) {
        size_t off, left, expect, len = 0;
        u32 db;
        const u8 *d, *src = NULL;
        unsigned st = 0;
        u32 ub;

        i = n < limit ? (u32)n : (u32)(img->oidx[tk + (n - limit)].key & 0xFFFFFFFFu) - 1;
        off = (size_t)i * per_blk;
        left = (size_t)byte_size - off;
        expect = left < per_blk ? left : per_blk;
        db = i < got ? ptr[i] : 0;
        d = adf_block(img, db);
        ub = db;

        if (img->is_ffs) {
            if (d && img->qual && (img->qual[db] & RQ_LOST)) {     /* a track that is missing: zeros, not data of the file */
                adf_note(img, &noted, "file '%s': data block %u is in a DMS track that is lost or not in the archive: it holds no data", nm, db);
                adf_note_bad(img, db);
                if (img->claim) img->claim[db] = 1;
                bad++;
                continue;
            }
            if (d) {
                if (buf) memcpy(buf + off, d, expect);
                if (img->claim) img->claim[db] = 1;
                if (img->qual && (img->qual[db] & RQ_UNSURE)) img->unsure_hit = 1;
                good++;
            } else {
                if (i < got) adf_note(img, &noted, "file '%s': data block pointer %u outside the image", nm, db);
                bad++;                                  /* i >= got: the chain error is already reported */
            }
            continue;
        }
        if (adf_ofs_pick(img, hdr_blk, i + 1, db, expect, &src, &len, &st, &ub) < 0) {
            if (i < got) {
                if (!d) {
                    adf_note(img, &noted, "file '%s': data block pointer %u outside the image", nm, db);
                } else {
                    if (st & OB_FOREIGN)
                        adf_note(img, &noted, "file '%s': block %u belongs to another file or position: it is not used", nm, db);
                    else
                        adf_note(img, &noted, "file '%s': block %u is not a data block", nm, db);
                    adf_note_bad(img, db);
                }
            }
            bad++;
            continue;
        }
        if (buf) memcpy(buf + off, src, len);
        if (img->claim) img->claim[ub] = 1;
        if (img->qual && (img->qual[ub] & RQ_UNSURE)) img->unsure_hit = 1;
        good++;
        if (st & OB_INDEX) found++;
        if (st & OB_UNSURE) {                           /* kept, but not verified: the file is not "right" */
            if (st & OB_SUMBAD)
                adf_note(img, &noted, "file '%s': block %u has a wrong checksum: its data are used but not verified", nm, ub);
            else if (st & OB_SHORT)
                adf_note(img, &noted, "file '%s': block %u holds %u of the %u bytes that the file needs there: the rest is zero", nm,
                         ub, (unsigned)len, (unsigned)expect);
            else
                adf_note(img, &noted, "file '%s': block %u has a damaged header: its data are used as they are", nm, ub);
            adf_note_bad(img, ub);
            bad++;
        }
    }
    if (found) {
        img->has_error = 1;
        if (!img->quiet)
            core_log_line(0, "  ADF: file '%s': %u block(s) found through the data block index (header and sequence number)",
                    nm, found);
    }
    free(ptr);
    if (good == 0) {                                    /* nothing readable: the file is lost */
        free(buf);
        return -1;
    }
    if (out) *out = buf;
    if (out_size) *out_size = byte_size;
    *bad_out = bad;
    return bad ? 1 : 0;
}

/* ---- directories ---------------------------------------------------------------------------------- */

/*
 * The entries of directory dir_blk: block and name, from the hash table and its chains. A pointer outside the
 * image, a block that is not a header and a cycle end that chain and are noted; the other chains go on.
 * mark: the header blocks are also marked as reached (the walk of the whole disk, which later tells what the tree
 * did not reach); otherwise a cycle is detected within this listing only.
 */
static void adf_dir_read(adf_img_t *img, u32 dir_blk, Bool mark, adf_ent_t **out, size_t *count)
{
    const u8 *hdr = adf_block(img, dir_blk);
    adf_ent_t *list = NULL;
    size_t n = 0, cap = 0;
    u32 stamp = ++img->gen;
    int h;

    *out = NULL;
    *count = 0;
    if (!hdr) return;
    for (h = 0; h < HT_SIZE; h++) {
        u32 b = read_be32(hdr + 24 + h * 4);
        while (b != 0) {
            const u8 *eh = adf_block(img, b);
            size_t nlen;
            if (!eh) {
                adf_fail(img, "block pointer %u outside the image", b);
                break;
            }
            if (mark ? img->visited[b] != 0 : img->seen[b] == stamp) {
                adf_fail(img, "cycle in the block chains (block %u)", b);
                adf_note_bad(img, b);
                break;
            }
            if (mark) img->visited[b] = 1; else img->seen[b] = stamp;
            if (read_be32(eh) != T_HEADER) {
                adf_fail(img, "block %u is not a header block (type %u)", b, read_be32(eh));
                adf_note_bad(img, b);
                break;
            }
            /* a header with a wrong checksum is kept (best effort) but flagged; a file says so itself (adf_file_data) */
            if ((i32)read_be32(eh + 508) != ST_FILE && adf_sum(eh) != 0) {
                adf_fail(img, "header block %u has a wrong checksum", b);
                adf_note_bad(img, b);
            }
            if (n >= cap) {
                cap = cap ? cap * 2 : 32;
                list = (adf_ent_t *)xrealloc(list, cap * sizeof(*list));
            }
            list[n].blk = b;
            nlen = eh[432];
            if (nlen > 30) nlen = 30;
            memcpy(list[n].name, eh + 433, nlen);
            list[n].nlen = nlen;
            n++;
            b = read_be32(eh + 496);                 /* hash chain */
        }
    }
    *out = list;
    *count = n;
}

/* The walk of the whole disk: reaches every header, reads every file in a dry run (nothing is copied) and so finds
 * out whether the disk has errors; the headers that it marked are the ones that the tree reaches. */
static void adf_walk_dir(adf_img_t *img, u32 dir_blk, int depth)
{
    adf_ent_t *list;
    size_t n, a;

    if (depth > ADF_MAX_DEPTH) {
        adf_fail(img, "directories nested too deeply");
        return;
    }
    adf_dir_read(img, dir_blk, B_TRUE, &list, &n);
    for (a = 0; a < n; a++) {
        const u8 *eh = adf_block(img, list[a].blk);
        i32 st = (i32)read_be32(eh + 508);
        char nm[48];

        if (st != ST_USERDIR && st != ST_FILE) continue;    /* links: not shown */
        adf_log_name(list[a].name, list[a].nlen, nm, sizeof(nm));
        if (st == ST_USERDIR) {
            img->n_dirs++;
            adf_walk_dir(img, list[a].blk, depth + 1);
        } else {
            unsigned bad = 0;
            int rc = adf_file_data(img, list[a].blk, nm, NULL, NULL, &bad);
            if (rc < 0) img->n_lost++;
            else if (rc == 1) img->n_part++;
            else img->n_files++;
        }
    }
    free(list);
}

/* An entry of a directory of the disk: kind, size, state and date. */
typedef struct {
    u32 blk;
    Bool     is_dir;
    u8  name[32];
    size_t   nlen;
    u32 size;
    unsigned flags;                 /* AI_* */
    u32 days, mins, ticks;     /* date of the header block: days since 1978-01-01, minutes since midnight, 1/50 s */
    Bool     has_date;              /* the three fields above are plausible */
} adf_item_t;

/* The date of a file or directory header block (the last modification, at BSIZE-92: days, minutes, ticks).
 * Plausible: minutes < 1440, ticks < 3000, days within 400 years of 1978 (a damaged header gives no date). */
static Bool adf_header_date(const u8 *h, u32 *days, u32 *mins, u32 *ticks)
{
    *days  = read_be32(h + 420);
    *mins  = read_be32(h + 424);
    *ticks = read_be32(h + 428);
    return *days < 146000u && *mins < 1440u && *ticks < 3000u;
}
#define AI_PARTIAL  1               /* incomplete: some blocks cannot be read */
#define AI_LOST     2               /* nothing of the file can be read */
#define AI_SIZEFIX  4               /* the size field was wrong: the size comes from the data blocks */
#define AI_UNSURE   8               /* data from DMS tracks that are not verified (or best effort): they may be wrong */

static void adf_list_dir(adf_img_t *img, u32 dir_blk, adf_item_t **out, size_t *count)
{
    adf_ent_t *list;
    adf_item_t *it = NULL;
    size_t n, a, k = 0;

    img->quiet++;
    adf_dir_read(img, dir_blk, B_FALSE, &list, &n);
    if (n) it = (adf_item_t *)xcalloc(n, sizeof(*it));
    for (a = 0; a < n; a++) {
        const u8 *eh = adf_block(img, list[a].blk);
        i32 st = (i32)read_be32(eh + 508);
        char nm[48];
        adf_item_t *p;

        if (st != ST_USERDIR && st != ST_FILE) continue;
        p = &it[k++];
        p->blk = list[a].blk;
        p->is_dir = st == ST_USERDIR;
        memcpy(p->name, list[a].name, list[a].nlen);
        p->nlen = list[a].nlen;
        p->has_date = adf_header_date(eh, &p->days, &p->mins, &p->ticks);
        if (!p->is_dir) {
            unsigned bad = 0;
            u32 bs = read_be32(eh + 324);
            int rc;
            adf_log_name(list[a].name, list[a].nlen, nm, sizeof(nm));
            if ((u64)bs > img->size) {
                u64 sz = adf_oidx_size(img, list[a].blk);
                p->size = sz && sz <= img->size ? (u32)sz : 0;
                p->flags |= AI_SIZEFIX;
            } else {
                p->size = bs;
            }
            rc = adf_file_data(img, list[a].blk, nm, NULL, NULL, &bad);
            if (rc < 0) p->flags |= AI_LOST;
            else if (rc == 1) p->flags |= AI_PARTIAL;
            if (img->unsure_hit) p->flags |= AI_UNSURE;
        }
    }
    free(list);
    img->quiet--;
    *out = it;
    *count = k;
}

/* Does a group of OFS data blocks (the header block hk) use a block of a DMS track that is not verified? */
static Bool adf_group_unsure(const adf_img_t *img, u32 hk)
{
    size_t j;
    if (!img->qual) return B_FALSE;
    for (j = adf_oidx_lower(img, (u64)hk << 32); j < img->noidx && (u32)(img->oidx[j].key >> 32) == hk; j++)
        if (img->qual[img->oidx[j].blk] & RQ_UNSURE) return B_TRUE;
    return B_FALSE;
}

/* ---- recovery of what the tree does not reach ---------------------------------------------------- */

static size_t adf_rnode_slot(const adf_img_t *img, i32 parent, u32 dirblk)
{
    u32 h = ((u32)parent * 2654435761u) ^ (dirblk * 2246822519u);
    h ^= h >> 15;
    h *= 2246822519u;
    h ^= h >> 13;
    return (size_t)h & (img->rhash_cap - 1);
}

/* The node (parent, directory block), made if it is not there. The lookup is by a hash table: a damaged disk can have tens of
 * thousands of directory headers, and a search through all the nodes for every level of every path would be too slow. */
static i32 adf_rnode_find(adf_img_t *img, size_t *cap, i32 parent, u32 dirblk)
{
    size_t k;
    if (img->nrnode * 2 >= img->rhash_cap) {                    /* the table is at most half full */
        size_t i, ncap = img->rhash_cap ? img->rhash_cap * 2 : 64;
        free(img->rhash);
        img->rhash = (u32 *)xcalloc(ncap, sizeof(u32));
        img->rhash_cap = ncap;
        for (i = 0; i < img->nrnode; i++) {
            k = adf_rnode_slot(img, img->rnode[i].parent, img->rnode[i].dirblk);
            while (img->rhash[k]) k = (k + 1) & (img->rhash_cap - 1);
            img->rhash[k] = (u32)(i + 1);
        }
    }
    k = adf_rnode_slot(img, parent, dirblk);
    while (img->rhash[k]) {
        size_t i = (size_t)img->rhash[k] - 1;
        if (img->rnode[i].parent == parent && img->rnode[i].dirblk == dirblk) return (i32)i;
        k = (k + 1) & (img->rhash_cap - 1);
    }
    img->rhash[k] = (u32)(img->nrnode + 1);
    if (img->nrnode >= *cap) {
        *cap = *cap ? *cap * 2 : 16;
        img->rnode = (adf_rnode_t *)xrealloc(img->rnode, *cap * sizeof(*img->rnode));
    }
    memset(&img->rnode[img->nrnode], 0, sizeof(img->rnode[0]));
    img->rnode[img->nrnode].parent = parent;
    img->rnode[img->nrnode].dirblk = dirblk;
    if (parent >= 0 && (size_t)parent < img->nrnode) {          /* at the end of the list of the directories of its parent */
        adf_rnode_t *pn = &img->rnode[parent];
        if (pn->lastchild) img->rnode[pn->lastchild - 1].sib = (u32)(img->nrnode + 1);
        else pn->child = (u32)(img->nrnode + 1);
        pn->lastchild = (u32)(img->nrnode + 1);
    }
    if (dirblk) {
        const u8 *dh = img->data + (size_t)dirblk * ADF_BLOCK_SIZE;
        size_t nl = dh[432] > 30 ? 30 : dh[432];
        memcpy(img->rnode[img->nrnode].name, dh + 433, nl);
        img->rnode[img->nrnode].nlen = nl;
    }
    return (i32)img->nrnode++;
}

/*
 * Recovery of what the tree does not reach. Run after a walk with errors, or when there is no usable root block:
 *   - every file header (self-pointing header block, plausible fields) that the walk did not reach is a file; its
 *     path is rebuilt from the parent pointers through the directory headers that are still there;
 *   - in an OFS disk, the data blocks of a file whose header is lost, grouped by header_key and ordered by sequence
 *     number, are a file (DATA_<block>.bin); missing sequence numbers are zeros.
 * A disk where a file was deleted gives such files back too: a lost file cannot be told from a deleted one.
 */
static void adf_recovery_build(adf_img_t *img)
{
    size_t i, capn = 0, capf = 0, capd = 0;

    adf_scan_headers(img);
    adf_rnode_find(img, &capn, -1, 0);                     /* node 0 */
    for (i = 0; i < img->nhf; i++) {
        u32 blk = img->hf[i].blk, p, guard;
        const u8 *h = img->data + (size_t)blk * ADF_BLOCK_SIZE;
        u32 chain[ADF_PATH_MAX];
        size_t nd = 0, k;
        i32 node = 0;

        if (img->visited && img->visited[blk]) continue;
        if (img->visited) img->visited[blk] = 1;
        p = read_be32(h + 500);
        for (guard = 0; p != 0 && p != img->root_blk && nd < ADF_PATH_MAX && guard < ADF_PATH_MAX; guard++) {
            if (adf_self_header(img, p, NULL) != ST_USERDIR) break;
            chain[nd++] = p;
            p = read_be32(img->data + (size_t)p * ADF_BLOCK_SIZE + 500);
        }
        for (k = nd; k-- > 0; ) node = adf_rnode_find(img, &capn, node, chain[k]);
        if (img->nrfile >= capf) {
            capf = capf ? capf * 2 : 32;
            img->rfile = (adf_rfile_t *)xrealloc(img->rfile, capf * sizeof(*img->rfile));
        }
        img->rfile[img->nrfile].blk = blk;
        img->rfile[img->nrfile].node = node;
        img->rfile[img->nrfile].strict = img->hf[i].strict;
        img->rfile[img->nrfile].next = 0;
        {                                                       /* at the end of the list of the files of its directory */
            adf_rnode_t *rn = &img->rnode[node];
            if (rn->lastfile) img->rfile[rn->lastfile - 1].next = (u32)(img->nrfile + 1);
            else rn->file = (u32)(img->nrfile + 1);
            rn->lastfile = (u32)(img->nrfile + 1);
        }
        img->nrfile++;
    }
    if (!img->is_ffs) {
        size_t a, e, j;
        adf_oidx_build(img);
        for (a = 0; a < img->noidx; a = e) {
            u32 hk = (u32)(img->oidx[a].key >> 32), seq, maxseq = 0, last = 0, want = 1;
            unsigned missing = 0;
            u64 total;
            for (e = a; e < img->noidx && (u32)(img->oidx[e].key >> 32) == hk; e++) {
                seq = (u32)(img->oidx[e].key & 0xFFFFFFFFu);
                if (seq >= maxseq) { maxseq = seq; last = img->oidx[e].blk; }
            }
            if (adf_self_header(img, hk, NULL) == ST_FILE) continue;        /* its header is there: handled above */
            if (maxseq > img->nblk) continue;
            total = (u64)(maxseq - 1) * (ADF_BLOCK_SIZE - 24) +
                    read_be32(img->data + (size_t)last * ADF_BLOCK_SIZE + 12);
            if (total == 0 || total > img->size) continue;
            for (j = a; j < e; j++) {
                u32 sq = (u32)(img->oidx[j].key & 0xFFFFFFFFu);
                if (sq > want) missing += sq - want;
                if (sq >= want) want = sq + 1;
                /* a block that is not the last holds a full 488 bytes: with less, the bytes before the next block are zeros */
                if (sq < maxseq && read_be32(img->data + (size_t)img->oidx[j].blk * ADF_BLOCK_SIZE + 12) < ADF_BLOCK_SIZE - 24)
                    missing++;
            }
            if (img->nrdata >= capd) {
                capd = capd ? capd * 2 : 16;
                img->rdata = (adf_rdata_t *)xrealloc(img->rdata, capd * sizeof(*img->rdata));
            }
            img->rdata[img->nrdata].hk = hk;
            img->rdata[img->nrdata].maxseq = maxseq;
            img->rdata[img->nrdata].missing = missing;
            img->rdata[img->nrdata].total = total;
            img->nrdata++;
        }
    }
    if (img->nrfile || img->nrdata)
        core_log_line(0, "  ADF: %lu file(s) and %lu group(s) of data blocks recovered outside the directory tree "
                "(folder _RECOVERED)", (unsigned long)img->nrfile, (unsigned long)img->nrdata);
}

/* The data of a headerless group of OFS data blocks: the blocks in sequence order, missing ones are zeros */
static u8 *adf_group_data(adf_img_t *img, const adf_rdata_t *g, size_t *size)
{
    u8 *buf = (u8 *)xcalloc((size_t)g->total, 1);
    size_t j = adf_oidx_lower(img, ((u64)g->hk << 32) | 1);
    for (; j < img->noidx && (u32)(img->oidx[j].key >> 32) == g->hk; j++) {
        u32 sq = (u32)(img->oidx[j].key & 0xFFFFFFFFu);
        const u8 *d = img->data + (size_t)img->oidx[j].blk * ADF_BLOCK_SIZE;
        size_t off = (size_t)(sq - 1) * (ADF_BLOCK_SIZE - 24), nn = read_be32(d + 12);
        if (off >= g->total) continue;
        if (off + nn > g->total) nn = (size_t)g->total - off;
        memcpy(buf + off, d + 24, nn);
    }
    *size = (size_t)g->total;
    return buf;
}

/*
 * The blocks that the file system uses, for the search of what it does not use (option -r): the bootblock, the root block,
 * the bitmap blocks (and the blocks of the bitmap extension), the header blocks that the walk reached (directories, files,
 * links) and the directories that _RECOVERED builds its paths from. The extension and data blocks of the files were marked by
 * adf_file_data while img->claim was set.
 */
static void adf_mark_used(adf_img_t *img)
{
    u32 b, p, e, guard;
    size_t i;
    const u8 *r;

    img->used[0] = 1;
    img->used[1] = 1;
    for (b = 2; b < img->nblk; b++)
        if (img->visited[b]) img->used[b] = 1;
    for (i = 0; i < img->nrnode; i++)
        if (img->rnode[i].dirblk < img->nblk) img->used[img->rnode[i].dirblk] = 1;
    if (img->rootless) return;
    r = adf_block(img, img->root_blk);
    if (!r) return;
    img->used[img->root_blk] = 1;
    for (i = 0; i < 25; i++) {                              /* the bitmap blocks that the root names */
        p = read_be32(r + 316 + i * 4);
        if (p >= 2 && p < img->nblk) img->used[p] = 1;
    }
    e = read_be32(r + 416);                                 /* the chain of bitmap extension blocks (a disk needs a few hundred at most) */
    for (guard = 0; e >= 2 && e < img->nblk && guard < 1024; guard++) {
        const u8 *x = img->data + (size_t)e * ADF_BLOCK_SIZE;
        img->used[e] = 1;
        for (i = 0; i < 127; i++) {
            p = read_be32(x + i * 4);
            if (p >= 2 && p < img->nblk) img->used[p] = 1;
        }
        e = read_be32(x + 508);
    }
}

/* ---- opening ---------------------------------------------------------------------------------------- */

static Bool g_adf_lnfs;                                /* the last adf_open refused a disk with long file names (DOS\6, DOS\7) */

/*
 * The file systems DOS\6 and DOS\7 (long file names, up to 107 characters) keep the name, the comment and the date
 * of a header elsewhere than the other ones, and this reader does not know that layout. A bootblock that says 6 or 7
 * is taken for it only when the root block is right and the entries of its hash table are right headers (checksum,
 * type, own number, file or directory) whose name length, where the other layouts have it, cannot be one: the
 * headers of every disk that this reader can read have a length of 1 to 30 there, so such a disk is never refused.
 */
static Bool adf_looks_lnfs(const adf_img_t *img)
{
    const u8 *root = adf_block(img, img->root_blk);
    unsigned lnfs = 0, classic = 0;
    int h;

    if (!root || !img->boot_ok || img->data[3] < 6 || img->root_damaged) return B_FALSE;
    for (h = 0; h < HT_SIZE && lnfs + classic < 8; h++) {
        u32 b = read_be32(root + 24 + h * 4);
        const u8 *e;
        i32 st;
        if (b < 2 || b >= img->nblk) continue;
        e = img->data + (size_t)b * ADF_BLOCK_SIZE;
        st = (i32)read_be32(e + 508);
        if (read_be32(e) != T_HEADER || read_be32(e + 4) != b || (st != ST_FILE && st != ST_USERDIR) || adf_sum(e) != 0)
            continue;
        if (e[432] >= 1 && e[432] <= 30) classic++;
        else lnfs++;
    }
    return lnfs > 0 && classic == 0;
}

/*
 * Opens the image: geometry (a size that is not a multiple of 512, a bootblock that is not DOS with a valid root, a
 * root with a wrong checksum, no root at all), the OFS/FFS flavor read from the data, the walk of the whole disk
 * and, if it had errors or there is no root, the recovery. A disk with neither a root block nor a file header is
 * still opened when it has OFS data blocks with a right checksum: the recovery rebuilds its files from them.
 * Returns 0 if the image can be shown, -1 if it is not a DOS disk at all (img is then freed).
 */
static int adf_open(adf_img_t *img, u8 *data, u64 size, const u8 *qual)
{
    const char *why = "";
    Bool rootless;

    memset(img, 0, sizeof(*img));
    img->data = data;
    img->size = size;
    img->qual = qual;
    rootless = adf_find_geometry(img, &why) != 0;
    g_adf_lnfs = B_FALSE;
    if (!rootless && adf_looks_lnfs(img)) {
        core_log_line(1, "ADF: the bootblock says DOS\\%u (long file names): this file system is not supported", (unsigned)img->data[3]);
        g_adf_lnfs = B_TRUE;
        adf_free(img);
        return -1;
    }
    if (rootless && img->nblk >= 8) adf_scan_headers(img);
    if (rootless && img->nhf == 0 && img->nblk >= 8 && adf_valid_data_blocks(img) >= 2) {
        img->is_ffs = 0;
        img->strict_oidx = B_TRUE;
        img->headerless = B_TRUE;
    }
    if (rootless && img->nhf == 0 && !img->headerless) {
        core_log_line(1, "ADF: not a DOS disk: %s", why);
        adf_free(img);
        return -1;
    }
    adf_detect_flavor(img, rootless);
    img->rootless = rootless;
    img->per_cyl = img->nblk >= 2900 ? 44 : 22;
    img->ntracks = (img->nblk + img->per_cyl - 1) / img->per_cyl;
    img->badtrk = (u8 *)xcalloc(img->ntracks ? img->ntracks : 1, 1);
    img->badmap = (u8 *)xcalloc(img->nblk, 1);
    img->visited = (u8 *)xcalloc(img->nblk, 1);
    img->seen = (u32 *)xcalloc(img->nblk, sizeof(u32));
    img->used = (u8 *)xcalloc(img->nblk, 1);
    img->claim = img->used;
    if (img->headerless)
        core_log_line(0, "  ADF without a usable root block and without file headers (%s): files rebuilt from the OFS data blocks",
                why);
    else if (rootless)
        core_log_line(0, "  ADF without a usable root block (%s): %lu file header block(s) found, %s", why, (unsigned long)img->nhf,
                img->is_ffs ? "FFS" : "OFS");
    else
        core_log_line(0, "  ADF DOS recognized: %u blocks, root %u, %s%s%s", img->nblk, img->root_blk,
                img->is_ffs ? "FFS" : "OFS", img->boot_ok ? "" : " (bootblock not DOS)",
                img->root_damaged ? " (root block checksum wrong)" : "");
    if (!rootless) {
        img->visited[img->root_blk] = 1;
        if (img->root_damaged) {
            img->has_error = 1;
            adf_note_bad(img, img->root_blk);
        }
        adf_walk_dir(img, img->root_blk, 0);
    }
    if (rootless || img->has_error) adf_recovery_build(img);
    img->claim = NULL;
    adf_mark_used(img);
    if (img->headerless && img->nrdata == 0) {         /* nothing could be rebuilt */
        core_log_line(1, "ADF: not a DOS disk: %s", why);
        adf_free(img);
        return -1;
    }
    if (img->n_dup)
        core_log_line(0, "  ADF: %u OFS data block(s) name the same file and position as another block: the one with a right "
                "checksum is used, else the one with the lowest block number", img->n_dup);
    return 0;
}

static u32 crc32_update(u32 crc, const u8 *p, size_t n);     /* defined with the program, below */

/* ====================================================================================================== */
/* RESCUE: files in the blocks that nothing uses (option -r)                                                */
/* ====================================================================================================== */

/*
 * What the file system does not use (what the walk of the tree and the recovery did not reach) is not always empty: a
 * deleted file leaves its blocks as they were, and so does a file that was overwritten in part. This search looks at
 * those blocks only, never at a block that a file or a structure of the file system uses, and finds three kinds of
 * file, in this order; each kind takes the blocks that it uses, so that the next one does not find them again:
 *   RS_FILE  a deleted file whose header block is still there: the name, the date, the size and the list of blocks are
 *            the header's. The newest header takes its blocks first, so that an older file whose blocks were reused does
 *            not get the data of the newer one. A data block is used only if nothing else uses it and, in OFS, if it
 *            names this file and this position with a right checksum; a block that cannot be used is written as zeros
 *            and the file is incomplete.
 *   RS_OFS   OFS data blocks (type, checksum, header block and sequence number right) of a file whose header is not
 *            there: the blocks that name the same header block, in the order of their sequence numbers.
 *   RS_RAW   a file that its content shows (IFF, Amiga executable, LHA archive, ProTracker module, PNG image, text):
 *            it starts at the beginning of a block, its length is what the content says as far as the blocks that follow
 *            are free, and the blocks must follow each other (a file in scattered blocks is found cut).
 * The map of the blocks has four sources. What the file system uses (the walk of the tree, its structures, _RECOVERED)
 * decides which blocks are searched. The allocation bitmap, if it is valid and agrees with the structures, only informs:
 * it tells a deleted file (its blocks are free) from a lost one (they are allocated), and never takes a block out of the
 * search. For a DMS archive, a track that is lost or not in the archive holds zeros that are missing data, not free
 * blocks: they are not searched and a file that crosses them is incomplete; a track that is not verified, or best effort,
 * makes the files that use it unverified. The search never writes to the image, and a probe of the content gets
 * exactly the bytes that it may look at.
 */

#define RS_FILE   1
#define RS_OFS    2
#define RS_RAW    3
#define RESC_MAX_ENTRIES  65536u                    /* more files than this are not looked for */
#define RESC_MAX_PARSE    (64u * 1024u * 1024u)     /* the most bytes that one probe looks at */
#define RESC_SNIFF        2048                      /* the bytes of the start of a file that decide its extension */

typedef struct { u32 pos; u32 blk; } resc_pb_t;     /* a block of a file: its position (from 0) and its number */

typedef struct {
    int        type;           /* RS_FILE, RS_OFS or RS_RAW */
    u32        blk;            /* RS_FILE: the header block; RS_OFS: the first block of the file; RS_RAW: the first block */
    u32        size;           /* bytes */
    unsigned   flags;          /* AI_PARTIAL: cut, or with holes that are written as zeros; AI_UNSURE: DMS data not verified */
    int        ofs;            /* the blocks are OFS data blocks (up to 488 bytes after 24 of header); else 512 bytes each */
    size_t     first;          /* RS_FILE, RS_OFS: the first of count (position, block) pairs in the pool; RS_RAW: not used */
    u32        count;          /* RS_FILE, RS_OFS: the pairs; RS_RAW: the blocks */
    u8         bm;             /* what the bitmap says of its blocks: 0 not known, 1 free, 2 allocated, 3 both */
    char       ext[8];         /* the extension that goes with the content ("" if there is none) */
    char       what[40];       /* what the content was recognized as ("" if nothing) */
} resc_ent_t;

typedef struct {
    resc_ent_t *ent;
    size_t      n, cap;
    resc_pb_t  *pool;
    size_t      npool, cappool;
    u32         nblk;          /* all the blocks (T) */
    u32         n_used;        /* the blocks that the file system uses (N) */
    u32         n_missing;     /* of the others, the ones in DMS tracks that are lost or not in the archive (not searched) */
    u32         n_free_data;   /* of the others that are searched, the ones that are not empty */
    u32         n_bm_free;     /* of the others that are searched: free in the bitmap (if bm_known) ... */
    u32         n_bm_alloc;    /* ... and allocated in it */
    u32         n_taken;       /* the blocks that the files found use */
    u32         namew;         /* digits of the block number in the name of a file found */
    Bool        bm_known;      /* the bitmap is valid and agrees with the structures */
    Bool        capped;        /* the search stopped before the end (too many files, too much work) */
} resc_t;

/* What a probe of the content finds */
typedef struct {
    size_t      len;           /* the bytes of the file, as far as the content says (it can be more than there are) */
    Bool        cut;           /* the content breaks before its end, or the bytes that it needs are not there */
    Bool        unsure;        /* the content is there, but a check of its own (a CRC) failed: it may be wrong */
    size_t      work;          /* the bytes that the probe looked at (the effort is limited) */
    const char *ext;
    const char *what;
} resc_sig_t;

/* What the phases of the search work on */
typedef struct {
    resc_t     *rs;
    const u8   *data;          /* the image */
    u32         nblk;
    adf_img_t  *img;           /* the file system that was read (NULL: there is none) */
    u8         *taken;         /* per block: 1 if the file system uses it, or a file found does */
    const u8   *qual;          /* NULL, or per block RQ_* (DMS) */
    const u8   *bmfree;        /* NULL, or per block: 1 if the valid bitmap says that it is free, 0 if allocated */
} resc_ctx_t;

static void resc_free(resc_t *rs)
{
    free(rs->ent);
    free(rs->pool);
    memset(rs, 0, sizeof(*rs));
}

static unsigned resc_be16(const u8 *p)
{
    return ((unsigned)p[0] << 8) | p[1];
}

static unsigned resc_le16(const u8 *p)
{
    return ((unsigned)p[1] << 8) | p[0];
}

static u32 resc_le32(const u8 *p)
{
    return ((u32)p[3] << 24) | ((u32)p[2] << 16) | ((u32)p[1] << 8) | p[0];
}

/* A block that holds one byte value only: nothing was ever written there, or it was wiped */
static Bool resc_blank(const u8 *b)
{
    size_t i;
    for (i = 1; i < ADF_BLOCK_SIZE; i++)
        if (b[i] != b[0]) return B_FALSE;
    return B_TRUE;
}

/* A block of a structure of the file system (header, extension, OFS data, directory cache) with a right checksum */
static Bool resc_structure(const u8 *b)
{
    u32 t = read_be32(b);
    return (t == T_HEADER || t == T_DATA || t == T_LIST || t == T_DIRC) && adf_sum(b) == 0;
}

/* ---- the probes: each looks at p[0 .. avail-1] and nothing else ----------------------------------------- */

/* The identifier of an IFF form or chunk: four characters of the set that the IFF files use */
static Bool resc_id4(const u8 *p)
{
    int i;
    for (i = 0; i < 4; i++) {
        u8 c = p[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '(' || c == ')' || c == '-')) return B_FALSE;
    }
    return p[0] != ' ';
}

/* A chunk identifier after the first one: four printable characters, the first not a space */
static Bool resc_id4_loose(const u8 *p)
{
    int i;
    for (i = 0; i < 4; i++)
        if (p[i] < 0x20 || p[i] > 0x7E) return B_FALSE;
    return p[0] != ' ';
}

/*
 * IFF: FORM, LIST or CAT, its size, its type and a first chunk that fits in it; then the chunks, which must follow each other
 * (an identifier, a size that fits in what is left of the form, a pad byte if the size is odd) and end where the form ends.
 * The length is the size and 8 bytes. A form whose chunks break before its end (a damaged chunk, a size that is wrong) is
 * cut where they break; a form that the bytes that there are do not cover is incomplete.
 */
static Bool resc_iff(const u8 *p, size_t avail, resc_sig_t *s)
{
    u32 size, csz;
    size_t end, pos;

    s->work = 0;
    if (avail < 20) return B_FALSE;
    if (memcmp(p, "FORM", 4) != 0 && memcmp(p, "LIST", 4) != 0 && memcmp(p, "CAT ", 4) != 0) return B_FALSE;
    size = rd32(p + 4);
    if (size < 12 || size > 0x7FFFFFF0u || (size & 1) != 0) return B_FALSE;
    if (!resc_id4(p + 8) || !resc_id4(p + 12)) return B_FALSE;
    csz = rd32(p + 16);
    if ((u64)csz + 8 + (csz & 1) > (u64)size - 4) return B_FALSE;
    end = (size_t)size + 8;
    pos = 12;
    while (pos < end) {                                         /* the chunks of the form */
        s->work = pos;
        if (pos + 8 > avail) {                                  /* the bytes run out */
            if (avail >= end) break;                            /* but the form is all there: what is left in it is not a chunk */
            pos = end;                                          /* else the end of the bytes cuts the form: the rest cannot be seen */
            break;
        }
        if (pos > 12 && !resc_id4_loose(p + pos)) break;
        csz = rd32(p + pos + 4);
        if ((u64)csz + 8 + (csz & 1) > (u64)(end - pos)) break;
        pos += 8 + (size_t)csz + (csz & 1);
    }
    s->len = pos;
    s->cut = pos < end ? B_TRUE : B_FALSE;
    s->ext = "iff";
    s->what = "IFF file";
    if (memcmp(p, "FORM", 4) == 0) {
        const u8 *t = p + 8;
        if (memcmp(t, "ILBM", 4) == 0 || memcmp(t, "PBM ", 4) == 0 || memcmp(t, "ACBM", 4) == 0) {
            s->what = "IFF picture";
        } else if (memcmp(t, "ANIM", 4) == 0) {
            s->ext = "anim";
            s->what = "IFF animation";
        } else if (memcmp(t, "8SVX", 4) == 0 || memcmp(t, "16SV", 4) == 0) {
            s->ext = "8svx";
            s->what = "IFF sound";
        } else if (memcmp(t, "SMUS", 4) == 0) {
            s->ext = "smus";
            s->what = "IFF music";
        }
    }
    return B_TRUE;
}

/*
 * Amiga executable (hunk format): HUNK_HEADER, no resident libraries, the table of the hunk sizes, then the hunks (code, data
 * or bss, followed by its relocations, symbols and debug data, up to HUNK_END). The hunks that the file holds are numbered
 * first to last in a table of table_size hunks, so last must be inside the table; a hunk holds no more than the size that the
 * table gives it; a relocation names a hunk of the table and a place inside the hunk that it relocates. The length is where
 * the last hunk ends. A file that breaks after at least one whole hunk is cut there.
 */
static Bool resc_hunk(const u8 *p, size_t avail, resc_sig_t *s)
{
    size_t pos = 20, tpos = 20, good = 0;
    u32 table, first, last, nh, h, typ, c, v, size, k, hn, width;

    s->work = 0;
    if (avail < 32 || rd32(p) != 0x3F3u || rd32(p + 4) != 0) return B_FALSE;
    table = rd32(p + 8);
    first = rd32(p + 12);
    last = rd32(p + 16);
    if (table == 0 || table > 0x10000u || first > last || last >= table || last - first >= 4096u) return B_FALSE;
    nh = last - first + 1;
    for (h = 0; h < nh; h++) {                                  /* where the table of the sizes ends (both top bits: a long of flags follows) */
        if (pos + 4 > avail) goto cut;
        v = rd32(p + pos);
        pos += 4;
        if ((v & 0xC0000000u) == 0xC0000000u) pos += 4;
    }
    for (h = 0; h < nh; h++) {
        if (tpos + 4 > avail) goto cut;
        v = rd32(p + tpos);                                     /* the size that the table gives this hunk, in longs */
        tpos += (v & 0xC0000000u) == 0xC0000000u ? 8 : 4;
        size = v & 0x3FFFFFFFu;
        if (pos + 4 > avail) goto cut;
        typ = rd32(p + pos) & 0x3FFFFFFFu;
        pos += 4;
        if (typ == 0x3E9u || typ == 0x3EAu) {                   /* HUNK_CODE, HUNK_DATA: a count of longs and the longs */
            if (pos + 4 > avail) goto cut;
            c = rd32(p + pos) & 0x3FFFFFFFu;
            pos += 4;
            if (c > size) goto bad;                             /* more than the table gives */
            if ((u64)c * 4 > (u64)(avail - pos)) goto cut;
            pos += (size_t)c * 4;
        } else if (typ == 0x3EBu) {                             /* HUNK_BSS: the size only */
            if (pos + 4 > avail) goto cut;
            c = rd32(p + pos) & 0x3FFFFFFFu;
            pos += 4;
            if (c > size) goto bad;
        } else {
            goto bad;
        }
        for (;;) {                                              /* what follows the hunk, up to HUNK_END */
            if (pos + 4 > avail) goto cut;
            typ = rd32(p + pos) & 0x3FFFFFFFu;
            pos += 4;
            if (typ == 0x3F2u) break;
            if (typ == 0x3ECu || typ == 0x3EDu || typ == 0x3EEu || typ == 0x3F7u || typ == 0x3F8u || typ == 0x3F9u ||
                typ == 0x3FDu || typ == 0x3FEu) {               /* relocations: { count, hunk, count offsets } up to a count of 0 */
                width = (typ == 0x3EDu || typ == 0x3F8u || typ == 0x3FEu) ? 2u : ((typ == 0x3EEu || typ == 0x3F9u) ? 1u : 4u);
                for (;;) {
                    if (pos + 4 > avail) goto cut;
                    c = rd32(p + pos);
                    pos += 4;
                    if (c == 0) break;
                    if (pos + 4 > avail) goto cut;
                    hn = rd32(p + pos);
                    pos += 4;
                    if (hn >= table) goto bad;                  /* a hunk that the table does not have */
                    if ((u64)c * 4 > (u64)(avail - pos)) goto cut;
                    for (k = 0; k < c; k++, pos += 4)           /* a place inside this hunk */
                        if ((u64)rd32(p + pos) + width > (u64)size * 4) goto bad;
                }
            } else if (typ == 0x3FCu) {                         /* HUNK_RELOC32SHORT: the same in 16 bits, padded to a long */
                for (;;) {
                    unsigned cw, hw;
                    if (pos + 2 > avail) goto cut;
                    cw = resc_be16(p + pos);
                    pos += 2;
                    if (cw == 0) break;
                    if (pos + 2 > avail) goto cut;
                    hw = resc_be16(p + pos);
                    pos += 2;
                    if (hw >= table) goto bad;
                    if ((u64)cw * 2 > (u64)(avail - pos)) goto cut;
                    for (k = 0; k < cw; k++, pos += 2)
                        if ((u64)resc_be16(p + pos) + 4 > (u64)size * 4) goto bad;
                }
                pos = (pos + 3) & ~(size_t)3;
            } else if (typ == 0x3F0u) {                         /* HUNK_SYMBOL: { length in longs, name, value } up to a length of 0 */
                for (;;) {
                    if (pos + 4 > avail) goto cut;
                    c = rd32(p + pos) & 0x00FFFFFFu;
                    pos += 4;
                    if (c == 0) break;
                    if ((u64)c * 4 + 4 > (u64)(avail - pos)) goto cut;
                    pos += (size_t)c * 4 + 4;
                }
            } else if (typ == 0x3F1u) {                         /* HUNK_DEBUG: a count of longs and the longs */
                if (pos + 4 > avail) goto cut;
                c = rd32(p + pos);
                pos += 4;
                if ((u64)c * 4 > (u64)(avail - pos)) goto cut;
                pos += (size_t)c * 4;
            } else {
                goto bad;
            }
        }
        good = pos;
    }
    s->work = pos;
    s->len = pos;
    s->ext = "hunk";
    s->what = "Amiga executable";
    return B_TRUE;
cut:                                                            /* the bytes ran out: the file is cut (what is there is kept) */
    s->work = avail;
    s->len = avail;
    s->cut = B_TRUE;
    s->ext = "hunk";
    s->what = "Amiga executable";
    return B_TRUE;
bad:                                                            /* the structure breaks: the file ends where the last whole hunk ends */
    s->work = pos < avail ? pos : avail;
    if (good == 0) return B_FALSE;
    s->len = good;
    s->cut = B_TRUE;
    s->ext = "hunk";
    s->what = "Amiga executable";
    return B_TRUE;
}

/* The method of an LHA entry: "-lh0-" ... "-lh7-", "-lhd-", "-lzs-", "-lz4-", "-lz5-", "-lz8-" */
static Bool resc_lha_method(const u8 *m)
{
    if (m[0] != '-' || m[4] != '-' || m[1] != 'l') return B_FALSE;
    if (m[2] == 'h') return (m[3] >= '0' && m[3] <= '7') || m[3] == 'd';
    if (m[2] == 'z') return m[3] == 's' || m[3] == '4' || m[3] == '5' || m[3] == '8';
    return B_FALSE;
}

/*
 * LHA archive: entries of header level 0, 1 or 2, each with its header and its packed data, ended by a byte of 0. The length is
 * the end of the last entry and the byte after it. The checksum of the header of level 0 and 1 is checked.
 */
static Bool resc_lha(const u8 *p, size_t avail, resc_sig_t *s)
{
    size_t pos = 0;
    unsigned entries = 0;

    s->work = 0;
    if (avail < 24 || !resc_lha_method(p + 2) || p[20] > 2) return B_FALSE;
    for (;;) {
        size_t hdr, k;
        u32 packed;
        unsigned sum, lvl;

        s->work = pos;
        if (pos >= avail) goto cut;
        if (p[pos] == 0 && (pos + 7 > avail || !resc_lha_method(p + pos + 2))) {     /* the end of the archive */
            s->len = pos + 1;
            s->work = pos + 1;
            s->ext = "lha";
            s->what = "LHA archive";
            return B_TRUE;
        }
        if (pos + 24 > avail) goto cut;
        if (!resc_lha_method(p + pos + 2) || p[pos + 20] > 2) goto bad;
        lvl = p[pos + 20];
        packed = resc_le32(p + pos + 7);
        hdr = lvl == 2 ? (size_t)resc_le16(p + pos) : (size_t)p[pos] + 2;
        if (hdr < 22 || hdr > 4096 || (u64)hdr + packed > 0x7FFFFFFFu) goto bad;
        if (lvl != 2) {
            if (pos + hdr > avail) goto cut;
            for (sum = 0, k = 2; k < hdr; k++) sum += p[pos + k];
            if ((sum & 0xFFu) != p[pos + 1]) goto bad;
        }
        pos += hdr + (size_t)packed;
        entries++;
        if (entries > 1000000u) goto bad;
    }
cut:                                                            /* the archive goes on beyond the bytes that there are */
    s->len = pos > 0 ? pos : avail;
    s->cut = B_TRUE;
    s->ext = "lha";
    s->what = "LHA archive";
    return B_TRUE;
bad:
    if (entries == 0) return B_FALSE;
    s->len = pos;
    s->cut = B_TRUE;
    s->ext = "lha";
    s->what = "LHA archive";
    return B_TRUE;
}

/*
 * ProTracker module (and its relatives of 4, 6 or 8 channels): the tag at 1080, the song length, the table of patterns and 31
 * samples whose fine tune and volume are in range. The length is the header, the patterns (the highest number in the table, plus
 * one) and the samples.
 */
static Bool resc_mod(const u8 *p, size_t avail, resc_sig_t *s)
{
    static const struct { const char *tag; u32 patsize; } tags[] = {
        { "M.K.", 1024 }, { "M!K!", 1024 }, { "FLT4", 1024 }, { "4CHN", 1024 }, { "6CHN", 1536 }, { "8CHN", 2048 },
        { "OCTA", 2048 }, { "CD81", 2048 }
    };
    size_t i;
    u32 patsize = 0, maxpat = 0, smp = 0;

    if (avail < 1084) return B_FALSE;
    for (i = 0; i < sizeof(tags) / sizeof(tags[0]); i++)
        if (memcmp(p + 1080, tags[i].tag, 4) == 0) { patsize = tags[i].patsize; break; }
    if (patsize == 0) return B_FALSE;
    if (p[950] < 1 || p[950] > 128 || p[951] > 127) return B_FALSE;
    for (i = 0; i < 128; i++) {
        if (p[952 + i] > 127) return B_FALSE;
        if (p[952 + i] > maxpat) maxpat = p[952 + i];
    }
    for (i = 0; i < 31; i++) {
        const u8 *e = p + 20 + i * 30;                          /* name (22), length in words (2), fine tune, volume, repeat (4) */
        if (e[24] > 15 || e[25] > 64) return B_FALSE;
        smp += (u32)resc_be16(e + 22) * 2;
    }
    s->len = (size_t)1084 + (size_t)(maxpat + 1) * patsize + smp;
    s->work = 1084;
    s->ext = "mod";
    s->what = "ProTracker module";
    return B_TRUE;
}

/*
 * The image data of a PNG are one zlib stream (RFC 1950) of deflate blocks (RFC 1951), cut into IDAT chunks. This is a small
 * inflater (the method of puff.c) that follows the IDAT chunks and keeps nothing of what it unpacks but the last 32 KiB, which the
 * references back need, and the Adler-32 sum: it only says whether the stream is whole and right and whether it gives exactly the
 * bytes that the image needs (a height of rows, each with its filter byte). A stream that is not right is not a reason to leave the
 * file out: the picture is kept and called unverified.
 */
#define RESC_ZL_BAD      1                          /* what the stream says is not right */
#define RESC_ZL_CUT      2                          /* the bytes run out before the stream ends: nothing can be said */
#define RESC_ZL_SKIP     3                          /* the image needs more than the check unpacks: not checked */
#define RESC_ZL_MAXOUT   (128u * 1024u * 1024u)     /* the most bytes that the check unpacks */

typedef struct {
    short count[16];                                /* codes of each length */
    short symbol[288];                              /* symbols, in the order of their codes */
} resc_huff_t;

typedef struct {
    const u8 *p;
    size_t    avail;
    u64       cpos;                                 /* where the chunk after the current IDAT starts */
    size_t    cur, cend;                            /* the data of the current IDAT that are left: p[cur .. cend) */
    Bool      trunc;                                /* the current IDAT goes beyond the bytes that there are */
    u32       bits;
    unsigned  nbits;
    int       state;                                /* 0, or RESC_ZL_BAD, RESC_ZL_CUT: once it is set every call returns at once */
    u64       out, want;                            /* the bytes unpacked so far, and the bytes that the image needs */
    u32       a, b;                                 /* Adler-32 of what was unpacked */
    u8        win[32768];
} resc_zl_t;

/* The next byte of the image data: the IDAT chunks follow each other; -1 if there are none (state says why) */
static int resc_zl_byte(resc_zl_t *z)
{
    while (z->cur >= z->cend) {
        u32 len;
        if (z->trunc || z->cpos + 8 > z->avail) {
            z->state = RESC_ZL_CUT;
            return -1;
        }
        if (memcmp(z->p + (size_t)z->cpos + 4, "IDAT", 4) != 0) {      /* the image data end before the stream does */
            z->state = RESC_ZL_BAD;
            return -1;
        }
        len = rd32(z->p + (size_t)z->cpos);
        if (len > 0x7FFFFFFFu) {
            z->state = RESC_ZL_BAD;
            return -1;
        }
        z->cur = (size_t)z->cpos + 8;
        if ((u64)z->cur + len > z->avail) {
            z->cend = z->avail;
            z->trunc = B_TRUE;
        } else {
            z->cend = z->cur + (size_t)len;
        }
        z->cpos = (u64)z->cur + len + 4;
    }
    return z->p[z->cur++];
}

/* n bits (at most 16), the first one in the least significant place; -1 if the bytes run out or the stream is wrong */
static int resc_zl_bits(resc_zl_t *z, unsigned n)
{
    u32 v = z->bits;
    while (z->nbits < n) {
        int c = resc_zl_byte(z);
        if (c < 0) return -1;
        v |= (u32)c << z->nbits;
        z->nbits += 8;
    }
    z->bits = v >> n;
    z->nbits -= n;
    return (int)(v & (((u32)1 << n) - 1));
}

/* A byte that the stream gives: it goes to the window and to the sum, and there must be room for it in what the image needs */
static int resc_zl_put(resc_zl_t *z, u8 c)
{
    if (z->out >= z->want) {                        /* more data than the image has */
        z->state = RESC_ZL_BAD;
        return -1;
    }
    z->win[(size_t)(z->out & 32767u)] = c;
    z->out++;
    z->a += c;
    if (z->a >= 65521u) z->a -= 65521u;
    z->b += z->a;
    if (z->b >= 65521u) z->b -= 65521u;
    return 0;
}

/* The table of a Huffman code from the lengths of its codes (as puff.c does). 0: complete; > 0: incomplete; < 0: over-subscribed */
static int resc_zl_construct(resc_huff_t *h, const short *length, int n)
{
    int symbol, len, left;
    short offs[16];

    for (len = 0; len <= 15; len++) h->count[len] = 0;
    for (symbol = 0; symbol < n; symbol++) h->count[length[symbol]]++;
    if (h->count[0] == n) return 0;                 /* no codes at all: the decoder fails if it is asked for one */
    left = 1;
    for (len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (len = 1; len < 15; len++) offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (symbol = 0; symbol < n; symbol++)
        if (length[symbol] != 0) h->symbol[offs[length[symbol]]++] = (short)symbol;
    return left;
}

/* The next symbol of a code: the bits come one at a time and the code is found by its length; -1 if the bytes run out or no code fits */
static int resc_zl_decode(resc_zl_t *z, const resc_huff_t *h)
{
    int len, code = 0, first = 0, index = 0;

    for (len = 1; len <= 15; len++) {
        int count;
        if (z->nbits == 0) {
            int c = resc_zl_byte(z);
            if (c < 0) return -1;
            z->bits = (u32)c;
            z->nbits = 8;
        }
        code |= (int)(z->bits & 1u);
        z->bits >>= 1;
        z->nbits--;
        count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    z->state = RESC_ZL_BAD;
    return -1;
}

/* The literals and the length and distance pairs of one block with its two codes, up to the end of the block */
static int resc_zl_codes(resc_zl_t *z, const resc_huff_t *lc, const resc_huff_t *dc)
{
    static const short lens[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195,
                                    227, 258 };
    static const short lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const short dists[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                                     4097, 6145, 8193, 12289, 16385, 24577 };
    static const short dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
    int symbol;

    do {
        symbol = resc_zl_decode(z, lc);
        if (symbol < 0) return -1;
        if (symbol < 256) {
            if (resc_zl_put(z, (u8)symbol) < 0) return -1;
        } else if (symbol > 256) {
            int len, e;
            u32 dist;
            symbol -= 257;
            if (symbol >= 29) {
                z->state = RESC_ZL_BAD;
                return -1;
            }
            e = resc_zl_bits(z, (unsigned)lext[symbol]);
            if (e < 0) return -1;
            len = lens[symbol] + e;
            symbol = resc_zl_decode(z, dc);
            if (symbol < 0) return -1;
            if (symbol >= 30) {
                z->state = RESC_ZL_BAD;
                return -1;
            }
            e = resc_zl_bits(z, (unsigned)dext[symbol]);
            if (e < 0) return -1;
            dist = (u32)dists[symbol] + (u32)e;
            if (dist > z->out) {                    /* a reference to before the start */
                z->state = RESC_ZL_BAD;
                return -1;
            }
            while (len-- > 0)
                if (resc_zl_put(z, z->win[(size_t)((z->out - dist) & 32767u)]) < 0) return -1;
        }
    } while (symbol != 256);
    return 0;
}

/* A block with the codes that deflate fixes (type 1) */
static int resc_zl_fixed(resc_zl_t *z)
{
    short lengths[288];
    resc_huff_t lc, dc;
    int i;

    for (i = 0; i < 144; i++) lengths[i] = 8;
    for (; i < 256; i++) lengths[i] = 9;
    for (; i < 280; i++) lengths[i] = 7;
    for (; i < 288; i++) lengths[i] = 8;
    resc_zl_construct(&lc, lengths, 288);
    for (i = 0; i < 30; i++) lengths[i] = 5;
    resc_zl_construct(&dc, lengths, 30);
    return resc_zl_codes(z, &lc, &dc);
}

/* A block with the codes that it carries (type 2) */
static int resc_zl_dynamic(resc_zl_t *z)
{
    static const short order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    short lengths[320];
    resc_huff_t lc, dc;
    int nlen, ndist, ncode, index, err, e;

    e = resc_zl_bits(z, 5);
    if (e < 0) return -1;
    nlen = e + 257;
    e = resc_zl_bits(z, 5);
    if (e < 0) return -1;
    ndist = e + 1;
    e = resc_zl_bits(z, 4);
    if (e < 0) return -1;
    ncode = e + 4;
    if (nlen > 286 || ndist > 30) {
        z->state = RESC_ZL_BAD;
        return -1;
    }
    for (index = 0; index < 19; index++) lengths[order[index]] = 0;
    for (index = 0; index < ncode; index++) {
        e = resc_zl_bits(z, 3);
        if (e < 0) return -1;
        lengths[order[index]] = (short)e;
    }
    if (resc_zl_construct(&lc, lengths, 19) != 0) {  /* the code of the lengths must be complete */
        z->state = RESC_ZL_BAD;
        return -1;
    }
    index = 0;
    while (index < nlen + ndist) {
        int symbol = resc_zl_decode(z, &lc), len, rep;
        if (symbol < 0) return -1;
        if (symbol < 16) {
            lengths[index++] = (short)symbol;
            continue;
        }
        len = 0;
        if (symbol == 16) {                         /* the last length, 3 to 6 times */
            if (index == 0) {
                z->state = RESC_ZL_BAD;
                return -1;
            }
            len = lengths[index - 1];
            e = resc_zl_bits(z, 2);
            rep = 3 + e;
        } else if (symbol == 17) {                  /* zero, 3 to 10 times */
            e = resc_zl_bits(z, 3);
            rep = 3 + e;
        } else {                                    /* zero, 11 to 138 times */
            e = resc_zl_bits(z, 7);
            rep = 11 + e;
        }
        if (e < 0) return -1;
        if (index + rep > nlen + ndist) {
            z->state = RESC_ZL_BAD;
            return -1;
        }
        while (rep-- > 0) lengths[index++] = (short)len;
    }
    if (lengths[256] == 0) {                        /* no end of block */
        z->state = RESC_ZL_BAD;
        return -1;
    }
    err = resc_zl_construct(&lc, lengths, nlen);
    if (err < 0 || (err > 0 && nlen != lc.count[0] + lc.count[1])) {    /* incomplete only for a single code of length 1 */
        z->state = RESC_ZL_BAD;
        return -1;
    }
    err = resc_zl_construct(&dc, lengths + nlen, ndist);
    if (err < 0 || (err > 0 && ndist != dc.count[0] + dc.count[1])) {
        z->state = RESC_ZL_BAD;
        return -1;
    }
    return resc_zl_codes(z, &lc, &dc);
}

/* A block that is stored as it is (type 0) */
static int resc_zl_stored(resc_zl_t *z)
{
    int c0, c1, c2, c3;
    unsigned len;

    z->bits = 0;                                    /* to the next byte */
    z->nbits = 0;
    c0 = resc_zl_byte(z);
    c1 = c0 < 0 ? -1 : resc_zl_byte(z);
    c2 = c1 < 0 ? -1 : resc_zl_byte(z);
    c3 = c2 < 0 ? -1 : resc_zl_byte(z);
    if (c3 < 0) return -1;
    len = (unsigned)c0 | ((unsigned)c1 << 8);
    if (len != (~((unsigned)c2 | ((unsigned)c3 << 8)) & 0xFFFFu)) {
        z->state = RESC_ZL_BAD;
        return -1;
    }
    while (len-- > 0) {
        int c = resc_zl_byte(z);
        if (c < 0) return -1;
        if (resc_zl_put(z, (u8)c) < 0) return -1;
    }
    return 0;
}

/*
 * The zlib stream that the IDAT chunks from p[first] on hold: the header, the blocks, the Adler-32. It must be whole and right and
 * unpack to exactly `want` bytes. 0 if it is; RESC_ZL_BAD if it is not; RESC_ZL_CUT if the bytes run out before it ends (the
 * file is cut: nothing can be said); RESC_ZL_SKIP if `want` is more than the check goes through.
 */
static int resc_png_zlib(const u8 *p, size_t avail, size_t first, u64 want)
{
    resc_zl_t *z;
    int r, c0, c1, last = 0, type;
    u32 sum = 0, i;

    if (want == 0 || want > RESC_ZL_MAXOUT) return RESC_ZL_SKIP;
    z = (resc_zl_t *)xcalloc(1, sizeof(*z));
    z->p = p;
    z->avail = avail;
    z->cpos = first;
    z->a = 1;
    z->want = want;
    c0 = resc_zl_byte(z);
    c1 = c0 < 0 ? -1 : resc_zl_byte(z);
    if (c1 >= 0 && ((c0 & 15) != 8 || (c0 >> 4) > 7 || ((c0 << 8) | c1) % 31 != 0 || (c1 & 32) != 0)) z->state = RESC_ZL_BAD;
    while (z->state == 0 && c1 >= 0 && !last) {
        last = resc_zl_bits(z, 1);
        type = last < 0 ? -1 : resc_zl_bits(z, 2);
        if (type < 0) break;
        if (type == 0) resc_zl_stored(z);
        else if (type == 1) resc_zl_fixed(z);
        else if (type == 2) resc_zl_dynamic(z);
        else z->state = RESC_ZL_BAD;
    }
    if (z->state == 0 && last) {                    /* the sum that closes the stream */
        z->bits = 0;
        z->nbits = 0;
        for (i = 0; i < 4 && z->state == 0; i++) {
            int c = resc_zl_byte(z);
            if (c >= 0) sum = (sum << 8) | (u32)c;
        }
        if (z->state == 0 && (sum != ((z->b << 16) | z->a) || z->out != z->want)) z->state = RESC_ZL_BAD;
    }
    r = z->state;
    free(z);
    return r;
}

/* The bytes that the image data of a PNG unpack to: the rows with their filter byte (the passes of Adam7 if it is interlaced) */
static u64 resc_png_rawsize(u32 w, u32 h, u32 depth, u32 ctype, u32 interlace)
{
    static const unsigned xs[7] = { 0, 4, 0, 2, 0, 1, 0 }, ys[7] = { 0, 0, 4, 0, 2, 0, 1 };
    static const unsigned dx[7] = { 8, 8, 4, 4, 2, 2, 1 }, dy[7] = { 8, 8, 8, 4, 4, 2, 2 };
    u32 channels = ctype == 2 ? 3u : (ctype == 4 ? 2u : (ctype == 6 ? 4u : 1u));
    u64 bpp = (u64)channels * depth, total = 0;
    int k;

    if (!interlace) return (u64)h * (1 + (((u64)w * bpp + 7) / 8));
    for (k = 0; k < 7; k++) {
        u64 pw, ph;
        if (w <= xs[k] || h <= ys[k]) continue;
        pw = ((u64)w - xs[k] + dx[k] - 1) / dx[k];
        ph = ((u64)h - ys[k] + dy[k] - 1) / dy[k];
        total += ph * (1 + ((pw * bpp + 7) / 8));
    }
    return total;
}

/*
 * PNG: the signature and the chunks: IHDR first (13 bytes: width and height that are not 0, and a depth, colour type, compression,
 * filter and interlace that PNG has), one or more IDAT, and IEND, which has no data. The length is the end of IEND. A file without a
 * chunk of image data is not a picture; one whose chunks break after that is cut. What is checked besides the structure, and what
 * a failed check makes of the file: the CRC of every chunk that is all there is, the palette of a palette image (it must come
 * before the image data, with a right number of entries), and the image data themselves (resc_png_zlib: a whole zlib stream that
 * unpacks to the rows that IHDR says). A check that fails keeps the file and makes it unverified, since a damaged picture is worth
 * saving; a stream that the file is too short to hold is not a failure, the file is cut.
 */
#define RESC_PNG_CUT     0                          /* the chunks end where the bytes do */
#define RESC_PNG_IEND    1
#define RESC_PNG_BEYOND  2                          /* a chunk goes on beyond the bytes */
#define RESC_PNG_BAD     3                          /* something that no chunk can be */

static Bool resc_png(const u8 *p, size_t avail, resc_sig_t *s)
{
    static const u8 sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    size_t pos = 8, first_idat = 0, end = 0;
    unsigned guard, idat = 0;
    int how = RESC_PNG_BAD;
    Bool unsure = B_FALSE, plte = B_FALSE;
    u32 w, ht, depth, ctype;

    s->work = 0;
    if (avail < 33 || memcmp(p, sig, 8) != 0) return B_FALSE;
    if (rd32(p + 8) != 13 || memcmp(p + 12, "IHDR", 4) != 0) return B_FALSE;
    w = rd32(p + 16);
    ht = rd32(p + 20);
    depth = p[24];
    ctype = p[25];
    if (w == 0 || ht == 0 || w > 0x7FFFFFFFu || ht > 0x7FFFFFFFu) return B_FALSE;
    if (p[26] != 0 || p[27] != 0 || p[28] > 1) return B_FALSE;  /* the only compression and filter methods, and the two interlace methods */
    if (!((ctype == 0 && (depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16)) ||
          (ctype == 2 && (depth == 8 || depth == 16)) ||
          (ctype == 3 && (depth == 1 || depth == 2 || depth == 4 || depth == 8)) ||
          ((ctype == 4 || ctype == 6) && (depth == 8 || depth == 16)))) return B_FALSE;
    for (guard = 0; guard < 4000000u; guard++) {
        u32 len;
        size_t next;
        int i;
        Bool is_idat;

        s->work = pos;
        if (pos + 12 > avail) {
            how = RESC_PNG_CUT;
            break;
        }
        len = rd32(p + pos);
        for (i = 4; i < 8; i++) {
            u8 c = p[pos + (size_t)i];
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) break;
        }
        if (i < 8 || len > 0x7FFFFFFFu) break;                              /* how stays RESC_PNG_BAD */
        next = pos + 12 + (size_t)len;
        if (pos > 8 && memcmp(p + pos + 4, "IHDR", 4) == 0) break;         /* IHDR is the first chunk and the only one */
        is_idat = memcmp(p + pos + 4, "IDAT", 4) == 0;
        if (is_idat) {
            if (idat == 0) first_idat = pos;
            if (ctype == 3 && !plte) unsure = B_TRUE;                       /* a palette image needs its palette before the data */
            idat++;
        } else if (ctype == 3 && memcmp(p + pos + 4, "PLTE", 4) == 0) {
            if (plte || idat > 0 || len == 0 || len % 3 != 0 || len / 3 > ((u32)1 << depth)) unsure = B_TRUE;
            plte = B_TRUE;
        }
        if (next <= avail && crc32_update(0, p + pos + 4, (size_t)len + 4) != rd32(p + next - 4)) unsure = B_TRUE;
        if (memcmp(p + pos + 4, "IEND", 4) == 0) {
            if (len != 0) break;                                            /* IEND has no data */
            if (idat == 0) return B_FALSE;                                  /* no image data: not a picture */
            end = next;
            how = RESC_PNG_IEND;
            break;
        }
        if (next > avail) {
            end = next;
            how = RESC_PNG_BEYOND;
            break;
        }
        pos = next;
    }
    if (how == RESC_PNG_BAD && idat == 0) return B_FALSE;
    if (idat > 0 && !unsure && resc_png_zlib(p, avail, first_idat, resc_png_rawsize(w, ht, depth, ctype, p[28])) == RESC_ZL_BAD)
        unsure = B_TRUE;
    s->len = how == RESC_PNG_IEND || how == RESC_PNG_BEYOND ? end : pos;
    s->cut = how == RESC_PNG_IEND ? (end > avail ? B_TRUE : B_FALSE) : B_TRUE;
    s->unsure = unsure;
    s->ext = "png";
    s->what = "PNG image";
    return B_TRUE;
}

/*
 * Text: at least 128 bytes of printable ASCII, tabs and line ends (a few characters of the Latin-1 letters are fine), from the
 * start of a block, with some variety in them and mostly letters. The length is the run of such bytes.
 */
static Bool resc_text(const u8 *p, size_t avail, resc_sig_t *s)
{
    size_t i, hi = 0, alpha = 0;
    unsigned distinct = 0;
    u32 seen[8];

    memset(seen, 0, sizeof(seen));
    s->work = 0;
    for (i = 0; i < avail; i++) {
        u8 c = p[i];
        if (c >= 0x20 && c <= 0x7E) {
            if (i < 128 && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) alpha++;
        } else if (c == 0x09 || c == 0x0A || c == 0x0D || c == 0x0C || c == 0x1B) {
            /* control characters of a text */
        } else if (c >= 0xA0 || c == 0x9B) {
            hi++;
        } else {
            break;
        }
        if (i < 128 && (seen[c >> 5] & ((u32)1 << (c & 31))) == 0) {
            seen[c >> 5] |= (u32)1 << (c & 31);
            distinct++;
        }
    }
    s->work = i;
    if (i < 128 || distinct < 12 || alpha < 32 || hi * 20 > i) return B_FALSE;
    s->len = i;
    s->ext = "txt";
    s->what = "text";
    return B_TRUE;
}

/* The kinds of file that the content can show, in the order in which they are tried: to add one, write its probe and put it here */
typedef struct {
    const char *name;
    Bool (*probe)(const u8 *p, size_t avail, resc_sig_t *s);
} resc_fmt_t;

static const resc_fmt_t resc_formats[] = {
    { "IFF", resc_iff },
    { "Amiga executable", resc_hunk },
    { "PNG image", resc_png },
    { "LHA archive", resc_lha },
    { "ProTracker module", resc_mod },
    { "text", resc_text }
};

/* What the bytes at p are, if they are the start of a file that one of the probes knows */
static Bool resc_probe(const u8 *p, size_t avail, resc_sig_t *s)
{
    resc_sig_t t;
    size_t work = 0, k;

    memset(s, 0, sizeof(*s));
    if (avail == 0) return B_FALSE;
    for (k = 0; k < sizeof(resc_formats) / sizeof(resc_formats[0]); k++) {
        Bool hit;
        memset(&t, 0, sizeof(t));
        hit = resc_formats[k].probe(p, avail, &t);
        work += t.work < avail ? t.work : avail;                /* what a probe looked at is never more than it was given */
        if (hit) {
            *s = t;
            s->work = work;
            return B_TRUE;
        }
    }
    s->work = work;
    return B_FALSE;
}

/* ---- the entries ---------------------------------------------------------------------------------------- */

static resc_ent_t *resc_add(resc_t *rs)
{
    if (rs->n >= rs->cap) {
        rs->cap = rs->cap ? rs->cap * 2 : 32;
        rs->ent = (resc_ent_t *)xrealloc(rs->ent, rs->cap * sizeof(*rs->ent));
    }
    memset(&rs->ent[rs->n], 0, sizeof(rs->ent[0]));
    return &rs->ent[rs->n++];
}

static void resc_pool_add(resc_t *rs, u32 pos, u32 blk)
{
    if (rs->npool >= rs->cappool) {
        rs->cappool = rs->cappool ? rs->cappool * 2 : 256;
        rs->pool = (resc_pb_t *)xrealloc(rs->pool, rs->cappool * sizeof(*rs->pool));
    }
    rs->pool[rs->npool].pos = pos;
    rs->pool[rs->npool].blk = blk;
    rs->npool++;
}

/* The first `want` bytes of the file of an entry into buf (which is zero): the blocks that are not there stay zero */
static void resc_fill(const resc_t *rs, const resc_ent_t *e, const u8 *data, u8 *buf, size_t want)
{
    size_t per = e->ofs ? ADF_BLOCK_SIZE - 24 : ADF_BLOCK_SIZE, k;

    if (e->type == RS_RAW) {
        size_t n = e->size < want ? e->size : want;
        memcpy(buf, data + (size_t)e->blk * ADF_BLOCK_SIZE, n);
        return;
    }
    for (k = 0; k < e->count; k++) {
        const resc_pb_t *pb = &rs->pool[e->first + k];
        const u8 *d = data + (size_t)pb->blk * ADF_BLOCK_SIZE;
        size_t off = (size_t)pb->pos * per, n = per, from = 0;
        if (off >= e->size || off >= want) break;
        if (e->ofs) {
            size_t dsz = rd32(d + 12);
            if (dsz < n) n = dsz;
            from = 24;
        }
        if (n > e->size - off) n = e->size - off;
        if (n > want - off) n = want - off;
        memcpy(buf + off, d + from, n);
    }
}

/* The content of an entry: *buf points into the image (RS_RAW) or is a new buffer (*owned). 0, or 1 if it is incomplete */
static int resc_data(const resc_t *rs, const resc_ent_t *e, const u8 *data, const u8 **buf, size_t *size, int *owned)
{
    u8 *b;

    *buf = NULL;
    *size = 0;
    *owned = 0;
    if (e->type == RS_RAW) {
        *buf = data + (size_t)e->blk * ADF_BLOCK_SIZE;
        *size = e->size;
        return (e->flags & AI_PARTIAL) ? 1 : 0;
    }
    b = (u8 *)xcalloc(e->size ? e->size : 1, 1);
    resc_fill(rs, e, data, b, e->size);
    *buf = b;
    *size = e->size;
    *owned = 1;
    return (e->flags & AI_PARTIAL) ? 1 : 0;
}

/* What an entry's block tells: how the bitmap sees it, and how far its DMS track can be trusted */
static void resc_see(const resc_ctx_t *c, u32 b, u32 *nfree, u32 *nalloc, u32 *lost, u32 *unsure)
{
    if (c->qual) {
        if (c->qual[b] & RQ_LOST) (*lost)++;
        else if (c->qual[b] & RQ_UNSURE) (*unsure)++;
    }
    if (c->bmfree) {
        if (c->bmfree[b]) (*nfree)++;
        else (*nalloc)++;
    }
}

/*
 * What the blocks of an entry say about it: free or allocated in the bitmap, lost or unverified in a DMS archive. aux are the
 * blocks that helped to make the file (the extension blocks of a file whose header was found) and are not in its list of blocks.
 */
static void resc_classify(const resc_ctx_t *c, resc_ent_t *e, const u32 *aux, u32 naux)
{
    u32 nfree = 0, nalloc = 0, lost = 0, unsure = 0, i;
    size_t k;

    if (e->type == RS_RAW) {
        for (i = 0; i < e->count; i++) resc_see(c, e->blk + i, &nfree, &nalloc, &lost, &unsure);
    } else {
        for (k = 0; k < e->count; k++) resc_see(c, c->rs->pool[e->first + k].blk, &nfree, &nalloc, &lost, &unsure);
        if (e->type == RS_FILE) resc_see(c, e->blk, &nfree, &nalloc, &lost, &unsure);
    }
    for (i = 0; i < naux; i++) resc_see(c, aux[i], &nfree, &nalloc, &lost, &unsure);
    e->bm = !c->bmfree ? 0 : (nalloc == 0 ? 1 : (nfree == 0 ? 2 : 3));
    if (lost) e->flags |= AI_PARTIAL;
    if (unsure) e->flags |= AI_UNSURE;
}

/*
 * The allocation bitmap, as information and never as a rule: what a structure uses is used, whatever the bitmap says, and a
 * block that is allocated in it but that nothing uses is searched (it is a lost file, not a deleted one). It is known only if
 * it is valid: the root block says so, every bitmap block that the disk needs is there with a right checksum, and the blocks
 * that the file system uses are allocated in it (all of them on a disk that uses few blocks, nine in ten on a bigger one: a
 * bitmap that does not agree with the structures is not trusted).
 * bmfree[b] is 1 if block b is free. The bit of a block is bit (b-2) mod 32 of long (b-2)/32 + 1 of its bitmap block.
 */
static Bool resc_bitmap(const adf_img_t *img, u8 *bmfree)
{
    const u8 *r;
    u32 nbm, got = 0, i, e, guard, b, nused = 0, agree = 0, *pg;

    if (img->rootless || !img->used) return B_FALSE;
    r = adf_block(img, img->root_blk);
    if (!r || read_be32(r + 312) != 0xFFFFFFFFu) return B_FALSE;
    nbm = (img->nblk - 2 + 4063) / 4064;
    pg = (u32 *)xcalloc(nbm, sizeof(u32));
    for (i = 0; i < 25 && got < nbm; i++) pg[got++] = read_be32(r + 316 + i * 4);
    e = read_be32(r + 416);
    for (guard = 0; got < nbm && e >= 2 && e < img->nblk && guard < 1024; guard++) {
        const u8 *x = img->data + (size_t)e * ADF_BLOCK_SIZE;
        for (i = 0; i < 127 && got < nbm; i++) pg[got++] = read_be32(x + i * 4);
        e = read_be32(x + 508);
    }
    if (got < nbm) {
        free(pg);
        return B_FALSE;
    }
    memset(bmfree, 0, img->nblk);
    for (i = 0; i < nbm; i++) {
        const u8 *x = adf_block(img, pg[i]);
        u32 j;
        if (!x || pg[i] < 2 || adf_sum(x) != 0) {
            free(pg);
            return B_FALSE;
        }
        for (j = 0; j < 127u * 32u; j++) {
            b = 2 + i * 4064u + j;
            if (b >= img->nblk) break;
            if ((read_be32(x + 4 + (j / 32) * 4) >> (j % 32)) & 1u) bmfree[b] = 1;
        }
    }
    free(pg);
    for (b = 2; b < img->nblk; b++)
        if (img->used[b]) {
            nused++;
            if (!bmfree[b]) agree++;
        }
    return (agree == nused || (nused >= 8 && (u64)agree * 10 >= (u64)nused * 9)) ? B_TRUE : B_FALSE;
}

/* The date of a header block as numbers to sort by (0 if it has none that can be right) */
typedef struct { u32 blk; u32 days, mins, ticks; } resc_hd_t;

/* Newest first; the same date: the lower block first (a total order: the result does not depend on the sort) */
static int resc_hd_cmp(const void *pa, const void *pb)
{
    const resc_hd_t *a = (const resc_hd_t *)pa, *b = (const resc_hd_t *)pb;
    if (a->days != b->days) return a->days > b->days ? -1 : 1;
    if (a->mins != b->mins) return a->mins > b->mins ? -1 : 1;
    if (a->ticks != b->ticks) return a->ticks > b->ticks ? -1 : 1;
    return a->blk < b->blk ? -1 : (a->blk > b->blk ? 1 : 0);
}

/* A deleted file whose header block is hb. 1 if it was added (and its blocks taken), 0 if there is nothing to rescue. */
static int resc_file(resc_ctx_t *c, u32 hb)
{
    adf_img_t *img = c->img;
    u8 *taken = c->taken;
    const u8 *h = img->data + (size_t)hb * ADF_BLOCK_SIZE, *cur;
    u32 bsize = rd32(h + 324), nptr = 0, cptr = 0, *ptr = NULL, nxb = 0, cxb = 0, *xb = NULL, *sel;
    u32 stamp, i, need, scan, found = 0, usable = 0, nhit = 0;
    int ofs;
    size_t per;
    Bool partial = B_FALSE;
    resc_ent_t *e;

    if (bsize == 0) return 0;
    stamp = ++img->gen;
    img->seen[hb] = stamp;
    cur = h;
    for (;;) {                                                  /* the table of the header and of its extension blocks */
        u32 hs = rd32(cur + 8), k, ext;
        if (hs > HT_SIZE) break;
        for (k = 0; k < hs; k++) {
            if (nptr >= cptr) {
                cptr = cptr ? cptr * 2 : 128;
                ptr = (u32 *)xrealloc(ptr, (size_t)cptr * sizeof(u32));
            }
            ptr[nptr++] = rd32(cur + 24 + (HT_SIZE - 1 - k) * 4);
        }
        ext = rd32(cur + 504);
        if (ext < 2 || ext >= img->nblk || taken[ext] || img->seen[ext] == stamp || nptr > img->nblk) break;
        cur = img->data + (size_t)ext * ADF_BLOCK_SIZE;
        if (rd32(cur) != T_LIST || adf_sum(cur) != 0 || rd32(cur + 500) != hb || (i32)rd32(cur + 508) != ST_FILE) break;
        img->seen[ext] = stamp;
        if (nxb >= cxb) {
            cxb = cxb ? cxb * 2 : 8;
            xb = (u32 *)xrealloc(xb, (size_t)cxb * sizeof(u32));
        }
        xb[nxb++] = ext;
    }
    for (i = 0; i < nptr; i++) {                                /* OFS blocks that name this file and this position? */
        const u8 *d = adf_block(img, ptr[i]);
        if (d && !taken[ptr[i]] && rd32(d) == T_DATA && rd32(d + 4) == hb && rd32(d + 8) == i + 1 && adf_sum(d) == 0) nhit++;
    }
    ofs = nhit > 0;
    if (!ofs && !img->is_ffs) {                                 /* an OFS disk: a block that cannot be verified is not used */
        free(ptr);
        free(xb);
        return 0;
    }
    per = ofs ? ADF_BLOCK_SIZE - 24 : ADF_BLOCK_SIZE;
    need = (u32)(((u64)bsize + per - 1) / per);
    scan = need < nptr ? need : nptr;                           /* the size says how many blocks the file has; the table, how many are named */
    sel = (u32 *)xcalloc(scan ? (size_t)scan : 1, sizeof(u32));
    stamp = ++img->gen;                                         /* a block that the table names twice is used once */
    for (i = 0; i < scan; i++) {
        u32 db = ptr[i];
        const u8 *d = adf_block(img, db);
        if (!d || taken[db] || img->seen[db] == stamp) continue;
        if (c->qual && (c->qual[db] & RQ_LOST)) continue;       /* a track that is missing: zeros that are not the file's data */
        if (ofs) {
            size_t len, expect = (size_t)(i + 1 == need ? bsize - (u64)(need - 1) * per : per);
            unsigned st;
            int g = adf_ofs_grade(d, hb, i + 1, expect, &len, &st);
            if (g < 3) continue;
            if (g == 3) partial = B_TRUE;
        } else if (resc_structure(d)) {                         /* the block of a structure of the file system: not data of this file */
            continue;
        }
        img->seen[db] = stamp;
        sel[i] = db;
        usable++;
        if (ofs || !resc_blank(d)) found++;                     /* an empty block that nothing uses is data (a file can hold zeros) */
    }
    free(ptr);
    if (found == 0 || (need > 16 && (u64)usable * 8 < need)) {  /* nothing that shows the file, or hardly anything, is left */
        free(sel);
        free(xb);
        return 0;
    }
    e = resc_add(c->rs);
    e->type = RS_FILE;
    e->blk = hb;
    e->size = bsize;
    e->ofs = ofs;
    e->flags = (usable < need || partial) ? AI_PARTIAL : 0;
    e->first = c->rs->npool;
    for (i = 0; i < scan; i++)
        if (sel[i]) {
            resc_pool_add(c->rs, i, sel[i]);
            taken[sel[i]] = 1;
            e->count++;
        }
    taken[hb] = 1;
    for (i = 0; i < nxb; i++) taken[xb[i]] = 1;
    resc_classify(c, e, xb, nxb);
    free(sel);
    free(xb);
    return 1;
}

/* The OFS data blocks of one header block (v[0 .. m-1], sorted by sequence number and then by block): one file */
static void resc_ofs_group(resc_ctx_t *c, const adf_oent_t *v, size_t m)
{
    resc_t *rs = c->rs;
    const u8 *data = c->data;
    size_t a, uniq = 0;
    u32 first_seq = (u32)(v[0].key & 0xFFFFFFFFu), last_seq = first_seq, last_blk = v[0].blk, prev_seq = 0, span;
    Bool partial = B_FALSE;
    u64 size;
    resc_ent_t *e;
    u8 pre[RESC_SNIFF];
    resc_sig_t sig;

    for (a = 0; a < m; a++) {
        u32 seq = (u32)(v[a].key & 0xFFFFFFFFu);
        if (a > 0 && seq == prev_seq) continue;                 /* another block with the same sequence number: left alone */
        if (a > 0 && seq != prev_seq + 1) partial = B_TRUE;     /* a hole in the sequence */
        prev_seq = seq;
        last_seq = seq;
        last_blk = v[a].blk;
        uniq++;
    }
    span = last_seq - first_seq + 1;
    size = (u64)(span - 1) * (ADF_BLOCK_SIZE - 24) + rd32(data + (size_t)last_blk * ADF_BLOCK_SIZE + 12);
    if (size == 0 || size > c->img->size) return;
    if (span > 16 && (u64)uniq * 8 < span) return;              /* hardly anything of the file is left */
    if (first_seq != 1) partial = B_TRUE;                       /* the start of the file is not there */
    e = resc_add(rs);
    e->type = RS_OFS;
    e->blk = v[0].blk;
    e->size = (u32)size;
    e->ofs = 1;
    e->first = rs->npool;
    prev_seq = 0;
    for (a = 0; a < m; a++) {
        u32 seq = (u32)(v[a].key & 0xFFFFFFFFu);
        const u8 *d = data + (size_t)v[a].blk * ADF_BLOCK_SIZE;
        if (a > 0 && seq == prev_seq) continue;
        prev_seq = seq;
        if (seq != last_seq && rd32(d + 12) < ADF_BLOCK_SIZE - 24) partial = B_TRUE;   /* a short block that is not the last */
        resc_pool_add(rs, seq - first_seq, v[a].blk);
        c->taken[v[a].blk] = 1;
        e->count++;
    }
    e->flags = partial ? AI_PARTIAL : 0;
    resc_classify(c, e, NULL, 0);
    memset(pre, 0, sizeof(pre));                                /* the extension that the start of the content shows */
    resc_fill(rs, e, data, pre, sizeof(pre));
    if (resc_probe(pre, e->size < sizeof(pre) ? e->size : sizeof(pre), &sig) && (first_seq == 1 || strcmp(sig.ext, "txt") == 0)) {
        strncpy(e->ext, sig.ext, sizeof(e->ext) - 1);
        strncpy(e->what, sig.what, sizeof(e->what) - 1);
    }
}

/* OFS data blocks that nothing uses, grouped by the header block that they name */
static void resc_ofs_groups(resc_ctx_t *c)
{
    adf_img_t *img = c->img;
    adf_oent_t *v = NULL;
    size_t n = 0, cap = 0, a, e;
    u32 b;

    for (b = 2; b < img->nblk; b++) {
        const u8 *blk;
        u32 hk, seq;
        if (c->taken[b]) continue;
        blk = img->data + (size_t)b * ADF_BLOCK_SIZE;
        if (rd32(blk) != T_DATA) continue;
        hk = rd32(blk + 4);
        seq = rd32(blk + 8);
        if (hk < 2 || hk >= img->nblk || seq == 0 || seq > img->nblk || rd32(blk + 12) > ADF_BLOCK_SIZE - 24 || adf_sum(blk) != 0) continue;
        if (n >= cap) {
            cap = cap ? cap * 2 : 64;
            v = (adf_oent_t *)xrealloc(v, cap * sizeof(*v));
        }
        v[n].key = ((u64)hk << 32) | seq;
        v[n].blk = b;
        n++;
    }
    if (n > 1) qsort(v, n, sizeof(*v), adf_oent_cmp);
    for (a = 0; a < n; a = e) {
        u32 hk = (u32)(v[a].key >> 32);
        for (e = a; e < n && (u32)(v[e].key >> 32) == hk; e++) {}
        if (c->rs->n >= RESC_MAX_ENTRIES) { c->rs->capped = B_TRUE; break; }
        resc_ofs_group(c, v + a, e - a);
    }
    free(v);
}

/* What the content shows, in the blocks that nothing uses and that follow each other (freerun[b]: how many from b on) */
static void resc_carve(resc_ctx_t *c, const u32 *freerun)
{
    resc_t *rs = c->rs;
    u32 b = 2, nblk = c->nblk;
    size_t work = 0, work_max = (size_t)nblk * ADF_BLOCK_SIZE;

    work_max = work_max > ((size_t)-1) / 8 ? (size_t)-1 / 2 : work_max * 8;
    if (work_max < 16u * 1024u * 1024u) work_max = 16u * 1024u * 1024u;
    while (b < nblk) {
        const u8 *p;
        size_t avail, use;
        u32 nb, k;
        resc_sig_t sig;
        resc_ent_t *e;

        if (c->taken[b]) { b++; continue; }
        p = c->data + (size_t)b * ADF_BLOCK_SIZE;
        if (resc_blank(p)) { b++; continue; }
        avail = (size_t)freerun[b] * ADF_BLOCK_SIZE;
        if (avail > RESC_MAX_PARSE) avail = RESC_MAX_PARSE;
        if (!resc_probe(p, avail, &sig)) {
            work += sig.work;
            if (work > work_max) { rs->capped = B_TRUE; break; }
            b++;
            continue;
        }
        use = sig.len < avail ? sig.len : avail;
        if (use == 0) { b++; continue; }
        if (rs->n >= RESC_MAX_ENTRIES) { rs->capped = B_TRUE; break; }
        nb = (u32)((use + ADF_BLOCK_SIZE - 1) / ADF_BLOCK_SIZE);
        e = resc_add(rs);
        e->type = RS_RAW;
        e->blk = b;
        e->count = nb;
        e->size = (u32)use;
        e->flags = (sig.cut || sig.len > use) ? AI_PARTIAL : 0;
        if (sig.unsure) e->flags |= AI_UNSURE;
        strncpy(e->ext, sig.ext ? sig.ext : "", sizeof(e->ext) - 1);
        strncpy(e->what, sig.what ? sig.what : "", sizeof(e->what) - 1);
        for (k = 0; k < nb; k++) c->taken[b + k] = 1;
        resc_classify(c, e, NULL, 0);
        b += nb;
    }
}

/*
 * The search: img is the file system that was read (NULL if there is none: the image is searched as it is), qual says per
 * block how far a DMS track can be trusted (NULL for an ADF). The bootblock (blocks 0 and 1) is not searched.
 */
static void resc_scan(resc_t *rs, const u8 *data, u32 nblk, adf_img_t *img, const u8 *qual)
{
    resc_ctx_t c;
    u8 *bm = NULL;
    u32 *freerun, b;

    memset(rs, 0, sizeof(*rs));
    rs->nblk = nblk;
    if (nblk < 3) return;
    memset(&c, 0, sizeof(c));
    c.rs = rs;
    c.data = data;
    c.nblk = nblk;
    c.img = img;
    c.qual = qual;
    c.taken = (u8 *)xcalloc(nblk, 1);
    if (img && img->used) memcpy(c.taken, img->used, img->nblk < nblk ? img->nblk : nblk);
    c.taken[0] = 1;
    c.taken[1] = 1;
    if (img && img->nblk == nblk) {
        bm = (u8 *)xcalloc(nblk, 1);
        if (resc_bitmap(img, bm)) {
            c.bmfree = bm;
            rs->bm_known = B_TRUE;
        }
    }
    for (b = 0; b < nblk; b++) {                                /* the map of the blocks, in numbers */
        if (c.taken[b]) { rs->n_used++; continue; }
        if (qual && (qual[b] & RQ_LOST)) { rs->n_missing++; continue; }
        if (c.bmfree) { if (c.bmfree[b]) rs->n_bm_free++; else rs->n_bm_alloc++; }
        if (!resc_blank(data + (size_t)b * ADF_BLOCK_SIZE)) rs->n_free_data++;
    }
    if (img) {
        resc_hd_t *hl = NULL;
        size_t nh = 0, ch = 0, i;
        adf_scan_headers(img);
        for (i = 0; i < img->nhf; i++) {                        /* the file headers that nothing reaches: deleted files */
            u32 hb = img->hf[i].blk, d = 0, m = 0, t = 0;
            if (!img->hf[i].strict || c.taken[hb] || img->visited[hb]) continue;
            if (nh >= ch) {
                ch = ch ? ch * 2 : 64;
                hl = (resc_hd_t *)xrealloc(hl, ch * sizeof(*hl));
            }
            if (!adf_header_date(data + (size_t)hb * ADF_BLOCK_SIZE, &d, &m, &t)) d = m = t = 0;
            hl[nh].blk = hb;
            hl[nh].days = d;
            hl[nh].mins = m;
            hl[nh].ticks = t;
            nh++;
        }
        if (nh > 1) qsort(hl, nh, sizeof(*hl), resc_hd_cmp);
        for (i = 0; i < nh; i++) {
            if (rs->n >= RESC_MAX_ENTRIES) { rs->capped = B_TRUE; break; }
            if (!c.taken[hl[i].blk]) resc_file(&c, hl[i].blk);
        }
        free(hl);
        resc_ofs_groups(&c);
    }
    freerun = (u32 *)xcalloc((size_t)nblk + 1, sizeof(u32));
    for (b = nblk; b-- > 0; ) freerun[b] = c.taken[b] ? 0 : freerun[b + 1] + 1;
    if (!rs->capped) resc_carve(&c, freerun);
    free(freerun);
    for (b = 0, rs->n_taken = 0; b < nblk; b++) rs->n_taken += c.taken[b] ? 1u : 0u;
    rs->n_taken -= rs->n_used;
    rs->namew = 1;                                              /* the digits of the highest block number, five at least */
    for (b = nblk - 1; b >= 10; b /= 10) rs->namew++;
    if (rs->namew < 5) rs->namew = 5;
    free(c.taken);
    free(bm);
}

/* ====================================================================================================== */
/* PROGRAM: portable names, directory listings, extraction and the command line                               */
/* ====================================================================================================== */

#define ADX_NAME        "ADFDMSExtractor"
#define ADX_VERSION     "1.3.3"
#define ADX_URL         "https://github.com/Marco-Pistella/ADFDMSExtractor"

#define MAX_NAME        96                      /* room for the name of an item (buffers) */
#define ADX_NAME_MAX    30                      /* longest name that is created: the limit of OFS and of the classic FFS, "~N" included */
#define MAX_FILE_SIZE   (512u * 1024u * 1024u)  /* an image or an archive bigger than this is not opened */
#define PATH_BUF        4096                    /* longest relative path that is built */
#define MAX_TREE_DEPTH  64                      /* directories nested deeper than this are not entered */
#define MAX_RENAME      9999                    /* highest "~N" tried against the files that already exist */

#define NAME_RECOVERED  "_RECOVERED"
#define NAME_RESCUE     "_RESCUE"
#define NAME_REPORT     "_RECOVERY_REPORT.txt"

#define AI_PARTIAL  1                           /* incomplete: some blocks cannot be read */
#define AI_LOST     2                           /* nothing of the file can be read */
#define AI_SIZEFIX  4                           /* the size field was wrong: the size comes from the data blocks */

/* Exit codes; when several apply, the highest is returned */
enum {
    RC_OK = 0,                                  /* everything was read and written without any problem */
    RC_DAMAGE = 1,                              /* finished, but the disk or the archive is damaged */
    RC_USAGE = 2,                               /* wrong command line */
    RC_INPUT = 3,                               /* the input cannot be opened or is not a disk */
    RC_NOTFOUND = 4,                            /* the item asked for does not exist */
    RC_WRITE = 5,                               /* an output file or directory could not be written */
    RC_MEMORY = 6,                              /* not enough memory */
    RC_SKIPPED = 7                              /* items were not processed: path too long, directories nested too deeply */
};

static int g_rc = RC_OK;
static int g_opt_rescue = 0;                    /* option -r: the blocks that nothing uses are searched too */

static void rc_raise(int code)
{
    if (code > g_rc) g_rc = code;
}

enum {                                          /* what an item is */
    EK_FILE = 0,                                /* a file of the disk */
    EK_DIR,                                     /* a directory of the disk */
    EK_RECDIR,                                  /* a directory of _RECOVERED (id: node; 0 is _RECOVERED itself) */
    EK_RECFILE,                                 /* a file whose header the directory tree does not reach (id: block) */
    EK_RECDATA,                                 /* data blocks of a file whose header is lost (id: group index) */
    EK_RESDIR,                                  /* _RESCUE (option -r): what was found in the blocks that nothing uses */
    EK_RESFILE,                                 /* a file of _RESCUE (id: its index in the list of what was found) */
    EK_IMAGE,                                   /* the disk image unpacked from a DMS archive (<name>.adf) */
    EK_REPORT                                   /* _RECOVERY_REPORT.txt */
};

enum { ACT_LIST = 0, ACT_TEST, ACT_XALL, ACT_XONE };   /* what is done with the items that are visited */

typedef struct {
    char     name[MAX_NAME];                    /* the name to create: portable ASCII, unique in its directory */
    u32      size;
    u32      id;
    int      kind;
    unsigned flags;                             /* AI_* */
    u32      days, mins, ticks;                 /* Amiga date: days since 1978-01-01, minutes, 1/50 s */
    int      has_time;                          /* the date above is plausible */
    int      has_orig;                          /* orig is the name that the item has on the Amiga disk */
    int      orig_len;
    u8       orig[32];
    int      rtype;                             /* EK_RESFILE: how it was found (RS_*) */
    const char *what;                           /* EK_RESFILE: what its content was recognized as ("" if nothing) */
    u8       bm;                                /* EK_RESFILE: what the bitmap says of its blocks (0 not known, 1 free, 2 allocated, 3 both) */
} AdxItem;

typedef struct {
    char      file_name[PATH_BUF];
    u8       *image;                            /* the disk image (for a DMS archive: the unpacked one) */
    size_t    image_size;
    int       is_dms;
    DmsOut    dms;
    adf_img_t adf;
    int       adf_ok;                           /* the image can be read as an Amiga DOS disk (also with recovery) */
    CoreLog   log;                              /* what the readers found and repaired */
    int       has_report;
    int       damaged;
    char     *report;                           /* text of _RECOVERY_REPORT.txt */
    size_t    report_len;
    u8        bad_tracks[DMS_MAX_TRACKS];
    unsigned  bad_sectors, total_bad_tracks;
    unsigned  rec_part, rec_lost, grp_part;     /* recovered files incomplete / unreadable, groups of data blocks incomplete */
    char      bad_summary[160];
    resc_t    rs;                               /* what was found in the blocks that nothing uses (option -r) */
    u8       *qual;                             /* NULL, or per block RQ_*: how far the DMS tracks can be trusted (shared by all) */
} AdxDisk;

typedef struct {
    unsigned dirs, files, ok, partial, lost, failed, renamed, skipped;
    unsigned resc, resc_part, resc_unsure;      /* of the files: the ones from _RESCUE, the incomplete ones and the unverified ones */
    unsigned unsure;                            /* of the other files: the unverified ones (data of DMS tracks that are not verified) */
    unsigned long bytes;
} AdxStats;

static char g_rel[PATH_BUF];                    /* path of the item being visited, as listed (names of the archive) */
static char g_out[PATH_BUF];                    /* path of the item being written (a name may get a "~N" suffix) */
static AdxItem g_stack[MAX_TREE_DEPTH + 2];     /* the items from the root down to the one being visited: their Amiga names */
static size_t g_out_skip;                       /* the length of the part of g_out that is the directory chosen with -o */

/* ==================== Output ==================== */

/*
 * Everything that the program says goes to the standard output; with the -l option it is also written, line by line
 * with the date and time, to a log file (opened for appending, so that earlier runs are kept).
 */
static FILE *g_log;                             /* the log file, or NULL */
static int g_log_bol = 1;                       /* the next character of the log starts a line */
static int g_log_failed;                        /* a write to the log file failed: nothing more is written to it */
static int g_log_failed_said;                   /* the failure was reported */
static int g_dots_open;                         /* progress dots were written and the line is not closed */
static unsigned g_dots_col;                     /* the dots on the line that is not closed (at most ADX_COLS) */
static int g_progress_on;                       /* adx_progress writes dots */
static clock_t g_dot_clock;                     /* the clock at the last dot */

static void out_flush(void)
{
    fflush(stdout);
    if (g_log && !g_log_failed && fflush(g_log) != 0) g_log_failed = 1;
}

static void log_stamp(void)
{
    time_t t = time(NULL);
    struct tm *lt = localtime(&t);
    char b[32];
    if (lt && strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S ", lt) > 0 && fputs(b, g_log) < 0) g_log_failed = 1;
}

/* The log is a binary file: the line end is written here, CR LF on DOS, OS/2 and Windows, LF elsewhere */
#if defined(__DOS__) || defined(__MSDOS__) || defined(__OS2__) || defined(__NT__) || defined(_WIN32)
#  define ADX_LOG_EOL "\r\n"
#else
#  define ADX_LOG_EOL "\n"
#endif

static void out_raw(const char *s)
{
    const char *p;
    fputs(s, stdout);
    if (!g_log || g_log_failed) return;
    for (p = s; *p; p++) {
        if (g_log_bol) { log_stamp(); g_log_bol = 0; }
        if (*p == '\n') {
            if (g_log_failed || fputs(ADX_LOG_EOL, g_log) < 0) { g_log_failed = 1; return; }
            g_log_bol = 1;
        } else if (g_log_failed || fputc(*p, g_log) == EOF) {
            g_log_failed = 1;
            return;
        }
    }
}

/* A string as it is, of any length (no formatting, so no buffer): the way to write what can be as long as a path */
static void out_text(const char *s)
{
    if (g_dots_open) {
        g_dots_open = 0;
        g_dots_col = 0;
        out_raw("\n");
    }
    out_raw(s);
    if (g_log_failed && !g_log_failed_said) {
        g_log_failed_said = 1;
        fputs("ERROR: the log file cannot be written: it is incomplete from here on\n", stdout);
        rc_raise(RC_WRITE);
    }
}

/* Formatted text. The buffer holds two paths and a message; a text that still does not fit ends with "..." and a line end,
 * so that it is never cut silently and never run into the next line. */
static void out(const char *fmt, ...) PRINTF_LIKE(1, 2);
static void out(const char *fmt, ...)
{
    static char buf[2 * PATH_BUF + 1024];
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = adx_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= sizeof(buf)) strcpy(buf + sizeof(buf) - 5, "...\n");
    out_text(buf);
}

/* The screen is 80 columns wide and the last one is left free: a line that fills it makes some consoles add an empty line */
#define ADX_COLS 79

/* n bytes of s as they are (out_text takes a string that ends with a zero byte, so a long piece goes in parts) */
static void out_part(const char *s, size_t n)
{
    char b[256];
    while (n > 0) {
        size_t k = n < sizeof(b) - 1 ? n : sizeof(b) - 1;
        memcpy(b, s, k);
        b[k] = 0;
        out_text(b);
        s += k;
        n -= k;
    }
}

/* Text in lines of at most ADX_COLS columns, with a hanging indent: first begins the first line and next every other line.
 * The text is broken where it has spaces (fields == 0) or only where it has two or more of them (fields == 1: a single
 * space belongs to a name and a name is never cut). A word or a field that is longer than a line stays whole on its own
 * line (a path is written as it is, the screen goes on to the next line by itself). The line end is added here. */
static void out_fill(const char *first, const char *next, int fields, const char *text)
{
    const size_t minrun = fields ? 2 : 1;
    size_t col = strlen(first);
    int words = 0, lead = 1;
    const char *p = text;

    out_text(first);
    while (*p) {
        const char *s0 = p, *t;
        size_t seplen, toklen;
        while (*p == ' ') p++;
        seplen = (size_t)(p - s0);
        if (seplen < minrun) {                                  /* a single space of a field is part of the field */
            p = s0;
            seplen = 0;
        }
        t = p;
        for (;;) {
            const char *q;
            while (*p && *p != ' ') p++;
            if (!*p) break;
            q = p;
            while (*q == ' ') q++;
            if ((size_t)(q - p) >= minrun) break;
            p = q;
        }
        toklen = (size_t)(p - t);
        if (toklen == 0) break;                                 /* only spaces are left */
        if (words && col + seplen + toklen > ADX_COLS) {
            out_text("\n");
            out_text(next);
            col = strlen(next);
            words = 0;
            seplen = 0;
        } else if (!words && !lead) {
            seplen = 0;
        }
        if (seplen) {
            out_part(s0, seplen);
            col += seplen;
        }
        out_part(t, toklen);
        col += toklen;
        words = 1;
        lead = 0;
    }
    out_text("\n");
}

/* out_fill with a format; a text that does not fit the buffer ends with "..." */
static void out_fillf(const char *first, const char *next, int fields, const char *fmt, ...) PRINTF_LIKE(4, 5);
static void out_fillf(const char *first, const char *next, int fields, const char *fmt, ...)
{
    static char buf[2 * PATH_BUF + 1024];
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = adx_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= sizeof(buf)) strcpy(buf + sizeof(buf) - 4, "...");
    out_fill(first, next, fields, buf);
}

/* Adds formatted text to the end of the string buf (of cap bytes); what does not fit is cut */
static void sapp(char *buf, size_t cap, const char *fmt, ...) PRINTF_LIKE(3, 4);
static void sapp(char *buf, size_t cap, const char *fmt, ...)
{
    size_t n = strlen(buf);
    va_list ap;
    if (n + 1 >= cap) return;
    va_start(ap, fmt);
    adx_vsnprintf(buf + n, cap - n, fmt, ap);
    va_end(ap);
}

/* Closes the log file; a write that fails at the end (a full disk) is reported too, if it was not already */
static void log_close(void)
{
    if (!g_log) return;
    if (fflush(g_log) != 0) g_log_failed = 1;
    if (fclose(g_log) != 0) g_log_failed = 1;
    g_log = NULL;
    if (g_log_failed && !g_log_failed_said) {
        g_log_failed_said = 1;
        fputs("ERROR: the log file could not be written completely: it may be incomplete\n", stdout);
        rc_raise(RC_WRITE);
    }
}

/* Days of a month of the Gregorian calendar (month 1-12) */
static int days_in_month(int year, int month)
{
    if (month == 2) return (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 29 : 28;
    return (month == 4 || month == 6 || month == 9 || month == 11) ? 30 : 31;
}

/* The number that the two characters at p make (they are digits) */
static int two_digits(const char *p)
{
    return (p[0] - '0') * 10 + (p[1] - '0');
}

/* The first line of every log: the date and time, then the complete banner of the program ("ADFDMSExtractor <version> - Amiga
 * ADF/DMS disk image extractor"), ended by its line end. The date and the time must exist (month 1-12, a day that the month
 * has, hour 0-23, minute 0-59, second 0-60: the clock functions can report a leap second, and a log that the program wrote
 * must always be accepted) and the version must be numbers separated by single dots. Which version it is does not matter:
 * the log of an earlier run, of any release, is appended to. b holds the first n bytes of the file. */
static int log_header_ok(const char *b, size_t n)
{
    static const char stamp[] = "dddd-dd-dd dd:dd:dd ";
    static const char name[] = ADX_NAME " ";
    static const char tail[] = " - Amiga ADF/DMS disk image extractor";
    size_t i, j;
    int year, month, day, number = 0;

    if (n < sizeof(stamp) - 1) return 0;
    for (i = 0; i < sizeof(stamp) - 1; i++)
        if (stamp[i] == 'd' ? (b[i] < '0' || b[i] > '9') : b[i] != stamp[i]) return 0;
    year = two_digits(b) * 100 + two_digits(b + 2);
    month = two_digits(b + 5);
    day = two_digits(b + 8);
    if (month < 1 || month > 12 || day < 1 || day > days_in_month(year, month)) return 0;          /* the date exists */
    if (two_digits(b + 11) > 23 || two_digits(b + 14) > 59 || two_digits(b + 17) > 60) return 0;    /* the time exists */
    if (n - i < sizeof(name) - 1 || memcmp(b + i, name, sizeof(name) - 1) != 0) return 0;
    i += sizeof(name) - 1;
    for (j = i; j < n && ((b[j] >= '0' && b[j] <= '9') || b[j] == '.'); j++) {                      /* the version */
        if (b[j] != '.') {
            number = 1;
        } else if (number) {
            number = 0;                                         /* a dot closes a number */
        } else {
            return 0;                                           /* a dot that has no number before it: ".1", "1..2" */
        }
    }
    if (!number) return 0;                                      /* no version, or one that ends with a dot: "1." */
    i = j;
    if (n - i < sizeof(tail) - 1 || memcmp(b + i, tail, sizeof(tail) - 1) != 0) return 0;
    i += sizeof(tail) - 1;
    if (i < n && b[i] == '\r') i++;
    return i < n && b[i] == '\n';
}

/*
 * Opens the log file for reading and appending, in one operation, and checks what is already in it: a file that does not
 * exist, or is empty, is a new log; an existing file must be the log of this program (its first line is a complete banner
 * with a valid date and time); a file that cannot be read or checked is refused too, since it cannot be shown to be a log.
 * So the name of an archive, or of any other file, is never written to. A log that does not end with a line end (a run that
 * was cut) gets one before the new lines. 1 if the log is open; 0 (with the reason shown) if not; *code is the exit code
 * for the 0.
 */
static int log_open(const char *name, int *code)
{
    FILE *f = fopen(name, "a+b");
    char b[160];
    size_t n;
    int last = '\n';

    if (!f) {
        out_fillf("ERROR: ", "       ", 0, "cannot open the log file \"%s\" for reading and appending (a file that "
                  "cannot be read cannot be shown to be a log of this program)", name);
        *code = RC_WRITE;
        return 0;
    }
    if (fseek(f, 0L, SEEK_SET) != 0) goto unreadable;
    n = fread(b, 1, sizeof(b), f);
    if (ferror(f)) goto unreadable;
    if (n > 0 && !log_header_ok(b, n)) {
        fclose(f);
        out_fillf("ERROR: ", "       ", 0, "the log file \"%s\" exists and is not a log of this program (its first "
                  "line is not the banner of the program with a valid date and time): choose another name", name);
        *code = RC_USAGE;
        return 0;
    }
    if (n > 0) {
        if (fseek(f, -1L, SEEK_END) != 0) goto unreadable;
        last = fgetc(f);
        if (last == EOF) goto unreadable;
    }
    if (fseek(f, 0L, SEEK_END) != 0) goto unreadable;
    if (last != '\n' && (fputs(ADX_LOG_EOL, f) < 0 || fflush(f) != 0)) {      /* a log that was cut: its last line is closed */
        fclose(f);
        out_fillf("ERROR: ", "       ", 0, "cannot write to the log file \"%s\"", name);
        *code = RC_WRITE;
        return 0;
    }
    g_log = f;
    return 1;

unreadable:
    fclose(f);
    out_fillf("ERROR: ", "       ", 0, "cannot read the log file \"%s\" to check it", name);
    *code = RC_WRITE;
    return 0;
}

/* One dot for every second of calculation, so that a long repair is seen to be at work */
static void adx_progress(void)
{
    clock_t now;
    if (!g_progress_on) return;
    now = clock();
    if ((unsigned long)(now - g_dot_clock) < (unsigned long)CLOCKS_PER_SEC) return;
    g_dot_clock = now;
    if (g_dots_open && g_dots_col >= ADX_COLS) {                          /* a long repair: the dots go on the next line */
        out_raw("\n");
        g_dots_col = 0;
    }
    out_raw(".");
    g_dots_col++;
    g_dots_open = 1;
    out_flush();
}

static void live_log(int level, const char *text)
{
    const char *first = level == 1 ? "  | ERROR: " : (level == 2 ? "  | note: " : "  | ");
    char next[64];
    size_t n = strlen(first) + strspn(text, " ");              /* the lines that go on are indented under the text */
    if (n > sizeof(next) - 1) n = sizeof(next) - 1;
    memset(next, ' ', n);
    next[2] = '|';
    next[n] = 0;
    out_fillf(first, next, 0, "%s", text);
}

static void say_error(const char *fmt, ...) PRINTF_LIKE(1, 2);
static void say_error(const char *fmt, ...)
{
    static char buf[2 * PATH_BUF + 1024];
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = adx_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= sizeof(buf)) strcpy(buf + sizeof(buf) - 4, "...");
    out_fill("ERROR: ", "       ", 0, buf);
    out_flush();
}

/* ==================== Dates ==================== */

/* Amiga days (since 1978-01-01) as year, month and day of the proleptic Gregorian calendar */
static void amiga_civil(u32 days, u32 *y, u32 *m, u32 *d)
{
    unsigned long z = (unsigned long)days + 2922UL + 719468UL;     /* days since 0000-03-01 */
    unsigned long era = z / 146097UL, doe = z % 146097UL;
    unsigned long yoe = (doe - doe / 1460UL + doe / 36524UL - doe / 146096UL) / 365UL;
    unsigned long doy = doe - (365UL * yoe + yoe / 4UL - yoe / 100UL);
    unsigned long mp = (5UL * doy + 2UL) / 153UL;
    *d = (u32)(doy - (153UL * mp + 2UL) / 5UL + 1UL);
    *m = (u32)(mp < 10UL ? mp + 3UL : mp - 9UL);
    *y = (u32)(yoe + era * 400UL + (*m <= 2UL ? 1UL : 0UL));
}

static void format_date(const AdxItem *it, char *out)
{
    u32 y, m, d;
    if (!it->has_time) {
        strcpy(out, "                   ");
        return;
    }
    amiga_civil(it->days, &y, &m, &d);
    adx_snprintf(out, 24, "%04lu-%02lu-%02lu %02lu:%02lu:%02lu", (unsigned long)y, (unsigned long)m, (unsigned long)d,
                 (unsigned long)(it->mins / 60), (unsigned long)(it->mins % 60), (unsigned long)(it->ticks / 50));
}

/* Gives a file or a directory the date and time of the Amiga item (the clock value is taken as local time).
 * A failure is not an error of the extraction. */
static void set_item_time(const char *path, const AdxItem *it)
{
#if defined(ADX_NO_FILETIME)
    (void)path;
    (void)it;
#elif defined(ADX_AMIGA)
    struct DateStamp ds;
    if (!it->has_time) return;
    ds.ds_Days = (LONG)it->days;
    ds.ds_Minute = (LONG)it->mins;
    ds.ds_Tick = (LONG)it->ticks;
    SetFileDate((STRPTR)path, &ds);
#else
    struct tm t;
    time_t tt;
    u32 y, m, d;
#  if defined(_MSC_VER) || defined(__MINGW32__)
    struct _utimbuf ub;
#  else
    struct utimbuf ub;
#  endif
    if (!it->has_time) return;
    amiga_civil(it->days, &y, &m, &d);
    memset(&t, 0, sizeof(t));
    t.tm_year = (int)y - 1900;
    t.tm_mon = (int)m - 1;
    t.tm_mday = (int)d;
    t.tm_hour = (int)(it->mins / 60);
    t.tm_min = (int)(it->mins % 60);
    t.tm_sec = (int)(it->ticks / 50);
    t.tm_isdst = -1;
    tt = mktime(&t);
    if (tt == (time_t)-1) return;
    ub.actime = tt;
    ub.modtime = tt;
#  if defined(_MSC_VER) || defined(__MINGW32__)
    _utime(path, &ub);
#  else
    utime(path, &ub);
#  endif
#endif
}

/* ==================== Names ==================== */

/*
 * The names that are created are the same in every environment: plain ASCII, valid on every file system that the
 * program supports (a name that one of them would refuse or change is changed here, in the same way everywhere).
 * Latin-1 letters of an Amiga name become the ASCII letters that they are made of (the table below); every other
 * character that is not a letter, a digit or a safe punctuation mark becomes '_'.
 */
static const char *const g_latin1[96] = {
    " ", "!", "c", "L", "o", "Y", "_", "S", "_", "C", "a", "_", "_", "-", "R", "_",              /* A0-AF */
    "o", "+", "2", "3", "'", "u", "P", ".", ",", "1", "o", "_", "_", "_", "_", "_",              /* B0-BF */
    "A", "A", "A", "A", "A", "A", "AE", "C", "E", "E", "E", "E", "I", "I", "I", "I",             /* C0-CF */
    "D", "N", "O", "O", "O", "O", "O", "x", "O", "U", "U", "U", "U", "Y", "Th", "ss",            /* D0-DF */
    "a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",             /* E0-EF */
    "d", "n", "o", "o", "o", "o", "o", "_", "o", "u", "u", "u", "u", "y", "th", "y"              /* F0-FF */
};

static int fold_char(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

/* Comparison of the first n characters without regard to case (ASCII letters only) */
static int ci_ncmp(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        int x = fold_char((unsigned char)a[i]), y = fold_char((unsigned char)b[i]);
        if (x != y) return x < y ? -1 : 1;
        if (x == 0) break;
    }
    return 0;
}

/* A device name of DOS, OS/2 or Windows, with any extension: such a name cannot be created as a file */
static int is_reserved_name(const char *n)
{
    static const char *const dev[] = { "CON", "PRN", "AUX", "NUL", "CLOCK$", "CONIN$", "CONOUT$", "KBD$", "SCREEN$",
                                       "POINTER$", "MOUSE$", NULL };
    size_t len = 0, i;
    while (n[len] && n[len] != '.') len++;         /* the name without its extension */
    while (len > 0 && n[len - 1] == ' ') len--;    /* "CON .txt" is the device CON too */
    for (i = 0; dev[i]; i++)
        if (len == strlen(dev[i]) && ci_ncmp(n, dev[i], len) == 0) return 1;
    if (len == 4 && (ci_ncmp(n, "COM", 3) == 0 || ci_ncmp(n, "LPT", 3) == 0) && n[3] >= '0' && n[3] <= '9') return 1;
    return 0;
}

/*
 * A name as a portable file name:
 *   - latin1 set: the bytes are an Amiga name (ISO 8859-1); the letters of 0xA0-0xFF become ASCII (g_latin1);
 *     latin1 clear: the bytes are a name of the host (any encoding); a run of bytes above 0x7F becomes one '_';
 *   - control characters, 0x7F-0x9F and the characters  < > : " / \ | ? *  become '_';
 *   - trailing dots and spaces become '_' (they are dropped by some systems, and "a." and "a" would clash; "." and
 *     ".." can never be a name);
 *   - an empty name becomes "_"; a device name gets a '_' in front;
 *   - a name has at most limit characters (30 for the names of the disk: a Latin-1 letter that becomes two letters can
 *     make a name longer than the Amiga allows, and the classic Amiga file systems do not take more); the end is cut.
 */
static void name_to_ascii(const u8 *n, size_t len, char *out, size_t limit, int latin1)
{
    size_t i, k = 0, j;
    int in_run = 0;

    for (i = 0; i < len && k < limit; i++) {
        unsigned c = n[i];
        if (c >= 128 && !latin1) {
            if (!in_run) out[k++] = '_';
            in_run = 1;
            continue;
        }
        in_run = 0;
        if (c >= 160) {
            const char *r = g_latin1[c - 160];
            while (*r && k < limit) out[k++] = *r++;
            continue;
        }
        if (c < 32 || c >= 127 || strchr("<>:\"/\\|?*", (int)c)) c = '_';
        out[k++] = (char)c;
    }
    for (j = k; j > 0 && (out[j - 1] == '.' || out[j - 1] == ' '); j--) out[j - 1] = '_';
    if (k == 0) out[k++] = '_';
    out[k] = 0;
    if (is_reserved_name(out)) {
        if (k >= limit) k = limit - 1;                      /* the '_' in front must fit too: the end is cut */
        memmove(out + 1, out, k);
        out[0] = '_';
        out[k + 1] = 0;
    }
}

static int name_equal(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (fold_char((unsigned char)*a) != fold_char((unsigned char)*b)) return 0;
    return *a == *b;
}

static unsigned name_hash(const char *s)
{
    unsigned h = 2166136261u;
    for (; *s; s++) { h ^= (unsigned)fold_char((unsigned char)*s); h *= 16777619u; }
    return h;
}

/*
 * Gives every item of the list a name that no previous item has (case does not count): the first keeps its name, the
 * next ones get "~2", "~3", ... after the name that they had. A hash table of the names given so far finds a clash
 * at once: a damaged disk can hold thousands of items with the same name. The tries always start from the name that
 * the item had ("foo~2", "foo~3"), not from the last try ("foo~2~3").
 */
/* name = base + "~seq"; the name has at most ADX_NAME_MAX characters, so the end of base is cut if it must be */
static void add_suffix(char *name, const char *base, int seq)
{
    char sfx[16];
    size_t keep, bl = strlen(base);
    adx_snprintf(sfx, sizeof(sfx), "~%d", seq);
    keep = ADX_NAME_MAX - strlen(sfx);
    if (bl < keep) keep = bl;
    memcpy(name, base, keep);
    strcpy(name + keep, sfx);
}

static void make_names_unique(AdxItem *e, int n)
{
    int i, cap = 16, *tab;
    if (n < 2) return;
    while (cap < 2 * n) cap <<= 1;
    tab = (int *)xcalloc((size_t)cap, sizeof(int));           /* 0: free; else the index of an item, plus 1 */
    for (i = 0; i < n; i++) {
        char base[MAX_NAME];
        int seq = 1;
        strncpy(base, e[i].name, MAX_NAME - 1);
        base[MAX_NAME - 1] = 0;
        for (;;) {
            unsigned h = name_hash(e[i].name) & (unsigned)(cap - 1);
            while (tab[h] && !name_equal(e[tab[h] - 1].name, e[i].name)) h = (h + 1) & (unsigned)(cap - 1);
            if (!tab[h]) { tab[h] = i + 1; break; }           /* nobody has it: it is this item's */
            if (seq >= 999999) break;                         /* cannot happen (not that many items) */
            add_suffix(e[i].name, base, ++seq);
        }
    }
    free(tab);
}

/* The order of the listing: by name without regard to case, then by name, then by block */
static int item_cmp(const void *pa, const void *pb)
{
    const AdxItem *a = (const AdxItem *)pa, *b = (const AdxItem *)pb;
    const char *x = a->name, *y = b->name;
    int c;
    for (; *x && *y; x++, y++) {
        c = fold_char((unsigned char)*x) - fold_char((unsigned char)*y);
        if (c) return c < 0 ? -1 : 1;
    }
    c = fold_char((unsigned char)*x) - fold_char((unsigned char)*y);
    if (c) return c < 0 ? -1 : 1;
    c = strcmp(a->name, b->name);
    if (c) return c < 0 ? -1 : 1;
    return a->id < b->id ? -1 : (a->id > b->id ? 1 : 0);
}

/* ==================== Item lists ==================== */

static AdxItem *item_add(AdxItem **v, int *n, int *cap)
{
    if (*n >= *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *v = (AdxItem *)xrealloc(*v, (size_t)*cap * sizeof(AdxItem));
    }
    memset(&(*v)[*n], 0, sizeof(AdxItem));
    return &(*v)[(*n)++];
}

/* The name that the item has on the Amiga disk, to show what the program changed in it */
static void set_orig(AdxItem *e, const u8 *name, size_t len)
{
    if (len > 30) len = 30;
    memcpy(e->orig, name, len);
    e->orig_len = (int)len;
    e->has_orig = 1;
}

static void item_set_time(AdxItem *e, const u8 *hdr)
{
    u32 d, m, t;
    if (hdr && adf_header_date(hdr, &d, &m, &t)) {
        e->days = d;
        e->mins = m;
        e->ticks = t;
        e->has_time = 1;
    }
}

/* The items of a directory of the disk */
static void build_real(AdxDisk *dk, u32 blk, AdxItem **v, int *n, int *cap)
{
    adf_item_t *it = NULL;
    size_t cnt = 0, i;
    int first = *n;

    if (!dk->adf_ok || dk->adf.rootless || blk == 0) return;
    adf_list_dir(&dk->adf, blk, &it, &cnt);
    for (i = 0; i < cnt; i++) {
        AdxItem *e = item_add(v, n, cap);
        name_to_ascii(it[i].name, it[i].nlen, e->name, ADX_NAME_MAX, 1);
        set_orig(e, it[i].name, it[i].nlen);
        e->kind = it[i].is_dir ? EK_DIR : EK_FILE;
        e->id = it[i].blk;
        e->size = it[i].size;
        e->flags = it[i].flags;
        if (it[i].has_date) {
            e->days = it[i].days;
            e->mins = it[i].mins;
            e->ticks = it[i].ticks;
            e->has_time = 1;
        }
    }
    free(it);
    if (*n - first > 1) make_names_unique(*v + first, *n - first);       /* (*v is NULL while there is no item) */
}

/* The items of a directory of _RECOVERED (node 0 is _RECOVERED itself) */
static void build_rec(AdxDisk *dk, i32 node, AdxItem **v, int *n, int *cap)
{
    adf_img_t *a = &dk->adf;
    size_t i, k;
    int first = *n;

    if (!dk->adf_ok) return;
    if (node >= 0 && (size_t)node < a->nrnode) {                /* the lists of the node: its directories, then its files */
        for (k = a->rnode[node].child; k != 0; k = a->rnode[k - 1].sib) {
            AdxItem *e = item_add(v, n, cap);
            i = k - 1;
            name_to_ascii(a->rnode[i].name, a->rnode[i].nlen, e->name, ADX_NAME_MAX, 1);
            set_orig(e, a->rnode[i].name, a->rnode[i].nlen);
            e->kind = EK_RECDIR;
            e->id = (u32)i;
            if (a->rnode[i].dirblk) item_set_time(e, adf_block(a, a->rnode[i].dirblk));
        }
        for (k = a->rnode[node].file; k != 0; k = a->rfile[k - 1].next) {
            const u8 *h;
            u32 bs;
            AdxItem *e = item_add(v, n, cap);
            unsigned bad = 0;
            char nm[48];
            int rc;
            i = k - 1;
            h = a->data + (size_t)a->rfile[i].blk * ADF_BLOCK_SIZE;
            bs = rd32(h + 324);
            name_to_ascii(h + 433, h[432] > 30 ? 30 : h[432], e->name, ADX_NAME_MAX, 1);
            set_orig(e, h + 433, h[432] > 30 ? 30 : h[432]);
            e->kind = EK_RECFILE;
            e->id = a->rfile[i].blk;
            item_set_time(e, h);
            if ((u64)bs > a->size) {
                u64 sz = adf_oidx_size(a, a->rfile[i].blk);
                e->size = sz && sz <= a->size ? (u32)sz : 0;
                e->flags |= AI_SIZEFIX;
            } else {
                e->size = bs;
            }
            adf_log_name(h + 433, h[432] > 30 ? 30 : h[432], nm, sizeof(nm));
            a->quiet++;
            rc = adf_file_data(a, a->rfile[i].blk, nm, NULL, NULL, &bad);       /* dry run: the state of the file */
            a->quiet--;
            if (rc < 0) e->flags |= AI_LOST;
            else if (rc == 1) e->flags |= AI_PARTIAL;
            if (a->unsure_hit) e->flags |= AI_UNSURE;
        }
    }
    if (node == 0)
        for (i = 0; i < a->nrdata; i++) {
            AdxItem *e = item_add(v, n, cap);
            adx_snprintf(e->name, MAX_NAME, "DATA_%u.bin", (unsigned)a->rdata[i].hk);
            e->kind = EK_RECDATA;
            e->id = (u32)i;
            e->size = (u32)a->rdata[i].total;
            if (a->rdata[i].missing) e->flags |= AI_PARTIAL;
            if (adf_group_unsure(a, a->rdata[i].hk)) e->flags |= AI_UNSURE;
        }
    if (*n - first > 1) make_names_unique(*v + first, *n - first);
}

/* The items of the folder _RESCUE: a deleted file has the name that its header gives, any other file _<block>.<extension> */
static void build_resc(AdxDisk *dk, AdxItem **v, int *n, int *cap)
{
    const resc_t *rs = &dk->rs;
    size_t i;
    int first = *n;

    for (i = 0; i < rs->n; i++) {
        const resc_ent_t *r = &rs->ent[i];
        AdxItem *e = item_add(v, n, cap);
        e->kind = EK_RESFILE;
        e->id = (u32)i;
        e->size = r->size;
        e->flags = r->flags;
        e->rtype = r->type;
        e->what = r->what;
        e->bm = r->bm;
        if (r->type == RS_FILE && dk->adf_ok) {
            const u8 *h = dk->adf.data + (size_t)r->blk * ADF_BLOCK_SIZE;
            size_t nl = h[432] > 30 ? 30 : h[432];
            name_to_ascii(h + 433, nl, e->name, ADX_NAME_MAX, 1);
            set_orig(e, h + 433, nl);
            item_set_time(e, h);
        } else {
            adx_snprintf(e->name, MAX_NAME, "_%0*lu%s%s", (int)rs->namew, (unsigned long)r->blk, r->ext[0] ? "." : "", r->ext);
        }
    }
    if (*n - first > 1) make_names_unique(*v + first, *n - first);
}

/* The file name part of a path of the host (any kind of separator) */
static const char *path_base(const char *p)
{
    const char *b = p, *q;
    for (q = p; *q; q++)
        if (*q == '\\' || *q == '/' || *q == ':') b = q + 1;
    return b;
}

/* Name of the unpacked image of a DMS archive: <archive name without its extension>.adf, as a portable name */
static void image_name(const AdxDisk *dk, char *out)
{
    const char *base = path_base(dk->file_name);
    char tmp[PATH_BUF];
    char *dot;
    strncpy(tmp, base, 200);
    tmp[200] = 0;
    dot = strrchr(tmp, '.');
    if (dot) *dot = 0;
    name_to_ascii((const u8 *)tmp, strlen(tmp), out, ADX_NAME_MAX - 4, 0);
    strcat(out, ".adf");
}

/* The items of a directory: the directory of the disk or of _RECOVERED; the root also gets _RECOVERED, the unpacked
 * image of a DMS archive and the report. The list is in the order of the listing. */
static void build_dir(AdxDisk *dk, int kind, u32 id, int is_root, AdxItem **v, int *n, int *cap)
{
    if (kind == EK_RECDIR) {
        build_rec(dk, (i32)id, v, n, cap);
    } else if (kind == EK_RESDIR) {
        build_resc(dk, v, n, cap);
    } else {
        build_real(dk, id, v, n, cap);
        if (is_root) {
            if (dk->adf_ok && (dk->adf.nrfile || dk->adf.nrdata)) {
                AdxItem *e = item_add(v, n, cap);
                strcpy(e->name, NAME_RECOVERED);
                e->kind = EK_RECDIR;
                e->id = 0;
            }
            if (dk->rs.n) {
                AdxItem *e = item_add(v, n, cap);
                strcpy(e->name, NAME_RESCUE);
                e->kind = EK_RESDIR;
                e->id = 0;
            }
            if (dk->is_dms && dk->image) {
                AdxItem *e = item_add(v, n, cap);
                image_name(dk, e->name);
                e->kind = EK_IMAGE;
                e->size = (u32)dk->image_size;
            }
            if (dk->has_report) {
                AdxItem *e = item_add(v, n, cap);
                strcpy(e->name, NAME_REPORT);
                e->kind = EK_REPORT;
                e->size = (u32)dk->report_len;
            }
            make_names_unique(*v, *n);
        }
    }
    if (*n > 1) qsort(*v, (size_t)*n, sizeof(AdxItem), item_cmp);
}

/* ==================== Guard against a failed allocation ==================== */

/* The items of a directory, guarded against a failed allocation; 0 on failure */
static int dir_items(AdxDisk *dk, int kind, u32 id, int is_root, AdxItem **out, int *count)
{
    AdxItem *v = NULL;
    int n = 0, cap = 0;
    volatile int failed = 0;
    jmp_buf jb;
    jmp_buf *prev = g_oom_jmp;

    g_oom_jmp = &jb;
    if (setjmp(jb) == 0) build_dir(dk, kind, id, is_root, &v, &n, &cap);
    else failed = 1;
    g_oom_jmp = prev;
    dk->adf.quiet = 0;
    if (failed) return 0;
    *out = v;
    *count = n;
    return 1;
}

/* ==================== The input ==================== */

/* Reads the whole file; NULL (with *why set) if it cannot be read, its size is not valid or there is no memory. A file
 * that turns out shorter than its size said is used as far as it goes (a truncated archive is recovered as far as it
 * can be); a read error is not the end of the file: it is refused. */
static u8 *read_whole_file(const char *name, size_t *out_size, int *why)
{
    FILE *f;
    long sz;
    u8 *buf;
    size_t total, got = 0;

    f = fopen(name, "rb");
    if (!f) { *why = REFUSE_READ; return NULL; }
    if (fseek(f, 0L, SEEK_END) != 0 || (sz = ftell(f)) < 56L || (unsigned long)sz > (unsigned long)MAX_FILE_SIZE ||
        fseek(f, 0L, SEEK_SET) != 0) {
        fclose(f);
        *why = REFUSE_READ;
        return NULL;
    }
    total = (size_t)sz;
    buf = (u8 *)malloc(total);
    if (!buf) { fclose(f); *why = REFUSE_MEMORY; return NULL; }
    while (got < total) {
        size_t want = total - got > (1u << 20) ? (1u << 20) : total - got;
        size_t r = fread(buf + got, 1, want, f);
        got += r;
        if (r < want) break;
    }
    if (ferror(f)) {
        fclose(f);
        free(buf);
        *why = REFUSE_READ;
        return NULL;
    }
    fclose(f);
    if (got < 56) { free(buf); *why = REFUSE_READ; return NULL; }
    if (got < total)
        out_fillf("note: ", "      ", 0, "the file is shorter than its size said (%lu of %lu bytes could be read): it "
                  "is used as it is", (unsigned long)got, (unsigned long)total);
    *out_size = got;
    return buf;
}

/* A DMS archive: the signature, or an archive whose signature or first track header is damaged */
static int looks_like_dms(const u8 *b, size_t n)
{
    if (n >= 4 && memcmp(b, "DMS!", 4) == 0) return 1;
    return n >= DMS_HEADLEN + DMS_THLEN && dms_is_signature(b, n < 512 ? n : 512, n);
}

/* Bad tracks (cylinders): blocks that could not be read and DMS tracks that were not recovered or not verified */
static void compute_bad_tracks(AdxDisk *dk)
{
    unsigned t, n = 0, i;
    memset(dk->bad_tracks, 0, sizeof(dk->bad_tracks));
    if (dk->adf_ok)
        for (t = 0; t < dk->adf.ntracks && t < DMS_MAX_TRACKS; t++)
            if (dk->adf.badtrk[t]) dk->bad_tracks[t] = 1;
    if (dk->is_dms) {
        unsigned tmax = dms_tracks_for(dk->dms.tsize ? dk->dms.tsize : DMS_TRACK_DD);
        /* an absent track is bad only if the archive was supposed to hold it: inside [from, to] of the archive
         * header (0-based track numbers); if the header is damaged that range is unknown, and only the holes
         * below the highest track found are certain */
        unsigned first = dk->dms.hdr_ok ? dk->dms.from : 0;
        unsigned last = dk->dms.hdr_ok ? (dk->dms.to < tmax ? dk->dms.to : tmax - 1) : dk->dms.maxnum;
        for (t = 0; t < tmax && t < DMS_MAX_TRACKS; t++) {
            int st = dk->dms.st[t];
            if (st == DMT_LOST || st == DMT_BEST || st == DMT_UNVERIFIED || (st == DMT_ABSENT && t >= first && t <= last))
                dk->bad_tracks[t] = 1;
        }
    }
    for (t = 0; t < DMS_MAX_TRACKS; t++) n += dk->bad_tracks[t] ? 1 : 0;
    dk->total_bad_tracks = n;
    dk->bad_sectors = dk->adf_ok ? dk->adf.nbad : 0;
    dk->bad_summary[0] = 0;
    if (n == 0) return;
    for (t = 0, i = 0; t < DMS_MAX_TRACKS; t++) {
        char tmp[16];
        if (!dk->bad_tracks[t]) continue;
        if (i++ > 0) strcat(dk->bad_summary, ", ");
        adx_snprintf(tmp, sizeof(tmp), "%u", t);
        strcat(dk->bad_summary, tmp);
        if (strlen(dk->bad_summary) > 100) {
            strcat(dk->bad_summary, "...");
            break;
        }
    }
}

/* The state of the files and data that the directory tree does not reach, for the summary (the same dry run as in the
 * listing). It comes after compute_bad_tracks: the blocks of the leftovers of deleted files that were overwritten are
 * not damage of the disk. */
static void count_recovered(AdxDisk *dk)
{
    adf_img_t *a = &dk->adf;
    size_t i;

    dk->rec_part = dk->rec_lost = dk->grp_part = 0;
    a->claim = a->used;                                 /* what the recovered files and groups read is used too (see option -r) */
    for (i = 0; i < a->nrfile; i++) {
        const u8 *h = a->data + (size_t)a->rfile[i].blk * ADF_BLOCK_SIZE;
        char nm[48];
        unsigned bad = 0;
        int rc;
        adf_log_name(h + 433, h[432] > 30 ? 30 : h[432], nm, sizeof(nm));
        a->quiet++;
        rc = adf_file_data(a, a->rfile[i].blk, nm, NULL, NULL, &bad);
        a->quiet--;
        if (rc < 0) dk->rec_lost++;
        else if (rc == 1) dk->rec_part++;
    }
    a->claim = NULL;
    for (i = 0; i < a->nrdata; i++) {
        size_t j;
        if (a->rdata[i].missing) dk->grp_part++;
        for (j = adf_oidx_lower(a, (u64)a->rdata[i].hk << 32); j < a->noidx && (u32)(a->oidx[j].key >> 32) == a->rdata[i].hk; j++)
            a->used[a->oidx[j].blk] = 1;
    }
}

/*
 * How far each block of the image of a DMS archive can be trusted: RQ_LOST in a track that is lost or not in the archive (the
 * unpacker wrote zeros there: they are missing data, not free blocks), RQ_UNSURE in a track that is not verified or best effort.
 * NULL if every track is right. The ADF reader (the files of the tree, of _RECOVERED) and the rescue use the same map.
 */
static u8 *dms_block_quality(const DmsOut *o, u32 nblk)
{
    u8 *q;
    u32 b;
    unsigned tmax, any = 0;

    if (!o->tsize) return NULL;
    q = (u8 *)xcalloc(nblk ? nblk : 1, 1);
    tmax = dms_tracks_for(o->tsize);
    for (b = 0; b < nblk; b++) {
        size_t t = ((size_t)b * ADF_BLOCK_SIZE) / o->tsize;
        if (t >= tmax || t >= DMS_MAX_TRACKS) continue;
        if (o->st[t] == DMT_LOST || o->st[t] == DMT_ABSENT) q[b] = RQ_LOST;
        else if (o->st[t] == DMT_UNVERIFIED || o->st[t] == DMT_BEST) q[b] = RQ_UNSURE;
        any |= q[b];
    }
    if (!any) {                                                 /* every track is right: there is nothing to tell */
        free(q);
        return NULL;
    }
    return q;
}

/* The search of the blocks that nothing uses (option -r); the image is searched as it is if there is no file system */
static void resc_run(AdxDisk *dk)
{
    resc_scan(&dk->rs, dk->image, (u32)(dk->image_size / ADF_BLOCK_SIZE), dk->adf_ok ? &dk->adf : NULL, dk->qual);
}

/* The text of _RECOVERY_REPORT.txt: a heading and what the readers found and repaired (lines end with LF) */
static void build_report(AdxDisk *dk)
{
    char head[1024];
    char fname[256];
    size_t hl, k = 0, tl;
    const char *b = path_base(dk->file_name);
    const char *t = dk->log.text ? dk->log.text : "";

    for (; b[k] && k + 1 < sizeof(fname); k++) fname[k] = ((unsigned char)b[k] >= 32 && (unsigned char)b[k] < 127) ? b[k] : '?';
    fname[k] = 0;
    hl = (size_t)adx_snprintf(head, sizeof(head), ADX_NAME " - recovery report\n%s (%s)\n\n", fname,
                              dk->is_dms ? "DMS archive" : "ADF image");
    tl = strlen(t);
    dk->report = (char *)xmalloc(hl + tl + 1);
    memcpy(dk->report, head, hl);
    memcpy(dk->report + hl, t, tl + 1);
    dk->report_len = hl + tl;
}

static void disk_free(AdxDisk *dk)
{
    if (!dk) return;
    resc_free(&dk->rs);
    free(dk->qual);
    if (dk->adf_ok) adf_free(&dk->adf);
    if (dk->is_dms) dms_out_free(&dk->dms); else free(dk->image);
    free(dk->log.text);
    free(dk->report);
    free(dk);
}

/* Reads the file and builds everything that is listed. NULL: not a disk that can be read; *why (REFUSE_*) says why */
static AdxDisk *disk_open(const char *name, int *why)
{
    size_t rawsize = 0;
    u8 *volatile raw;
    volatile size_t rawsz;
    AdxDisk *dk;
    volatile int failed = 0, usable = 0;
    jmp_buf jb;
    jmp_buf *prev;

    *why = REFUSE_NONE;
    raw = read_whole_file(name, &rawsize, why);
    if (!raw) return NULL;
    rawsz = rawsize;
    dk = (AdxDisk *)calloc(1, sizeof(AdxDisk));
    if (!dk) {
        free(raw);
        *why = REFUSE_MEMORY;
        return NULL;
    }
    strncpy(dk->file_name, name, sizeof(dk->file_name) - 1);
    g_clog = &dk->log;
    prev = g_oom_jmp;
    g_oom_jmp = &jb;
    if (setjmp(jb) == 0) {
        if (looks_like_dms(raw, rawsz)) {
            dk->is_dms = 1;
            if (dms_unpack_image(raw, (u64)rawsz, &dk->dms) == 0) {
                dk->image = dk->dms.image;
                dk->image_size = dk->dms.image_size;
                usable = 1;
            }
            free(raw);
            raw = NULL;
        } else {
            dk->image = raw;
            dk->image_size = rawsz;
            raw = NULL;
            usable = 1;
        }
        if (usable) {
            dk->qual = dk->is_dms ? dms_block_quality(&dk->dms, (u32)(dk->image_size / ADF_BLOCK_SIZE)) : NULL;
            dk->adf_ok = adf_open(&dk->adf, dk->image, (u64)dk->image_size, dk->qual) == 0;
            compute_bad_tracks(dk);
            /* Damaged: a disk that is read with errors or recovered, a DOS disk whose file system cannot be found, an archive
             * that was repaired or has tracks that are not right. A disk without any Amiga DOS file system (a game disk with
             * its own format) or with one that is not supported (long file names) is not damaged. */
            dk->damaged = (dk->adf_ok && (dk->adf.has_error || dk->adf.root_damaged || dk->adf.rootless)) ||
                          (!dk->adf_ok && !g_adf_lnfs && dk->image_size >= 4 && memcmp(dk->image, "DOS", 3) == 0) ||
                          (dk->is_dms && (dk->dms.any_error || dk->dms.n_repaired || dk->dms.hdr_repaired ||
                                          !dk->dms.sig_ok || dk->dms.budget_hit ||
                                          dk->total_bad_tracks));
            dk->has_report = dk->damaged && dk->log.lines > 0;
            if (dk->has_report) build_report(dk);
            if (dk->adf_ok) count_recovered(dk);
            if (g_opt_rescue) resc_run(dk);
        }
    } else {
        failed = 1;
    }
    g_oom_jmp = prev;
    g_clog = NULL;
    if (failed || !usable) {
        /* (memory of an aborted call is lost; what was set up is released) */
        *why = failed ? REFUSE_MEMORY : (dk->is_dms && dk->dms.refuse != REFUSE_NONE ? dk->dms.refuse : REFUSE_NODISK);
        adf_free(&dk->adf);                    /* an adf_open that was cut short by the lack of memory leaves its tables */
        resc_free(&dk->rs);
        free(dk->qual);
        if (dk->is_dms) dms_out_free(&dk->dms); else free(dk->image);
        free(raw);
        free(dk->log.text);
        free(dk->report);
        free(dk);
        return NULL;
    }
    return dk;
}

static const char *refuse_text(int why)
{
    switch (why) {
    case REFUSE_DISKTYPE:  return "This archive does not hold a disk image (disk type 7)";
    case REFUSE_ENCRYPTED: return "This DMS archive is encrypted and its decryption key was not found";
    case REFUSE_READ:      return "The file cannot be read, or its size is not valid";
    case REFUSE_MEMORY:    return "Not enough memory to open the file";
    default:               return "No disk that can be read was found in this file";
    }
}

/* What the readers found, as a few lines */
#define INFO_INDENT "               "                        /* under the text of "Container    : " */
static void print_disk_info(const AdxDisk *dk)
{
    char t[512];
    t[0] = 0;
    sapp(t, sizeof(t), "%s", dk->is_dms ? "DMS archive" : "ADF image");
    if (dk->is_dms) {
        sapp(t, sizeof(t), ", mode %s", dk->dms.mode ? dk->dms.mode : "unknown");
        if (dk->dms.hdr_ok) sapp(t, sizeof(t), ", made with DMS %u.%02u", dk->dms.version / 100, dk->dms.version % 100);
        if (dk->dms.encrypted) sapp(t, sizeof(t), ", encrypted");
    }
    out_fill("Container    : ", INFO_INDENT, 0, t);
    if (dk->adf_ok)
        out_fillf("File system  : ", INFO_INDENT, 0, "Amiga %s%s", dk->adf.is_ffs ? "FFS" : "OFS",
                  dk->adf.boot_ok ? "" : " (non-DOS bootblock)");
    else if (g_adf_lnfs)
        out_fill("File system  : ", INFO_INDENT, 0, "Amiga with long file names (DOS\\6, DOS\\7): not supported");
    else
        out("File system  : not recognized\n");
    out("Capacity     : %lu KB (%lu bytes)\n", (unsigned long)(dk->image_size / 1024), (unsigned long)dk->image_size);
    if (dk->adf_ok) {
        if (dk->adf.rootless)
            out("Root block   : %s\n", dk->adf.headerless ? "missing: files rebuilt from data blocks"
                                                              : "missing: files recovered from headers");
        else if (dk->adf.root_damaged)
            out("Root block   : bad checksum (accepted)\n");
        else
            out("Root block   : valid (block %lu)\n", (unsigned long)dk->adf.root_blk);
    } else {
        out("Root block   : no readable DOS file system\n");
    }
    if (dk->is_dms) {
        out_fillf("DMS tracks   : ", INFO_INDENT, 0, "%u right, %u repaired, %u not verified, %u best effort, %u lost, %u absent",
                  dk->dms.n_ok, dk->dms.n_repaired, dk->dms.n_unverified, dk->dms.n_best, dk->dms.n_lost, dk->dms.n_absent);
        if (dk->dms.hdr_repaired) out("DMS headers  : %u repaired\n", dk->dms.hdr_repaired);
    }
    out("Bad sectors  : %u\n", dk->bad_sectors);
    out_fillf("Bad tracks   : ", INFO_INDENT, 0, "%u%s%s", dk->total_bad_tracks, dk->total_bad_tracks ? ": " : "",
              dk->total_bad_tracks ? dk->bad_summary : "");
    if (dk->adf_ok && (dk->adf.nrfile || dk->adf.nrdata))
        out_fillf("Recovered    : ", INFO_INDENT, 0,
                  "files: %lu (%u incomplete, %u unreadable), block groups: %lu (%u incomplete), in the folder %s",
                  (unsigned long)dk->adf.nrfile, dk->rec_part, dk->rec_lost, (unsigned long)dk->adf.nrdata, dk->grp_part,
                  NAME_RECOVERED);
    if (dk->adf_ok && (dk->adf.n_part || dk->adf.n_lost))
        out("Incomplete   : %u incomplete, %u unreadable\n", dk->adf.n_part, dk->adf.n_lost);
    if (g_opt_rescue) {
        const resc_t *r = &dk->rs;
        unsigned part = 0, unsure = 0;
        size_t i;
        for (i = 0; i < r->n; i++) {
            if (r->ent[i].flags & AI_PARTIAL) part++;
            else if (r->ent[i].flags & AI_UNSURE) unsure++;
        }
        t[0] = 0;
        sapp(t, sizeof(t), "%lu block(s) that nothing uses, %lu not empty", (unsigned long)(r->nblk - r->n_used - r->n_missing),
             (unsigned long)r->n_free_data);
        out_fill("Rescue       : ", INFO_INDENT, 0, t);
        if (r->bm_known)
            out_fillf(INFO_INDENT, INFO_INDENT, 0, "(bitmap: %lu free, %lu allocated)", (unsigned long)r->n_bm_free,
                      (unsigned long)r->n_bm_alloc);
        if (r->n_missing)
            out_fillf("Not searched  : ", INFO_INDENT, 0, "%lu block(s) in DMS tracks that are lost or not in the archive",
                      (unsigned long)r->n_missing);
        if (r->n)
            out_fillf("Found        : ", INFO_INDENT, 0, "%lu file(s) (%u incomplete, %u unverified), in the folder %s",
                      (unsigned long)r->n, part, unsure, NAME_RESCUE);
        else out("Found        : nothing\n");
        if (r->capped) out_fill("note: ", "      ", 0, "the search was stopped before the end (too many files or too much work)");
    }
    out("State        : %s\n", dk->damaged ? "DAMAGED" : (dk->adf_ok ? "intact" : "intact (no Amiga DOS file system to read)"));
    out_flush();
}

/* ==================== The content of an item ==================== */

/*
 * The content of an item. Returns 0 (complete), 1 (read, but some blocks could not be read: they are zeros), -1
 * (nothing can be read). *owned: the buffer must be freed.
 */
static int item_data(AdxDisk *dk, int kind, u32 id, const u8 **buf, size_t *size, int *owned)
{
    int rc = 0;
    unsigned bad = 0;
    char nm[48];
    u8 *b = NULL;
    const u8 *h;

    *buf = NULL;
    *size = 0;
    *owned = 0;
    switch (kind) {
    case EK_FILE:
    case EK_RECFILE:
        if (!dk->adf_ok) return -1;
        h = adf_block(&dk->adf, id);
        if (!h) return -1;
        adf_log_name(h + 433, h[432] > 30 ? 30 : h[432], nm, sizeof(nm));
        dk->adf.quiet++;
        rc = adf_file_data(&dk->adf, id, nm, &b, size, &bad);
        dk->adf.quiet--;
        if (rc < 0) return -1;
        *buf = b;
        *owned = 1;
        return rc;
    case EK_RECDATA:
        if (!dk->adf_ok || id >= dk->adf.nrdata) return -1;
        *buf = adf_group_data(&dk->adf, &dk->adf.rdata[id], size);
        *owned = 1;
        return dk->adf.rdata[id].missing ? 1 : 0;
    case EK_RESFILE:
        if (id >= dk->rs.n) return -1;
        return resc_data(&dk->rs, &dk->rs.ent[id], dk->image, buf, size, owned);
    case EK_IMAGE:
        if (!dk->image) return -1;
        *buf = dk->image;
        *size = dk->image_size;
        return 0;
    case EK_REPORT:
        if (!dk->report) return -1;
        *buf = (const u8 *)dk->report;
        *size = dk->report_len;
        return 0;
    default:
        return -1;
    }
}

/* item_data, guarded against a failed allocation; 0 on failure */
static int guarded_item_data(AdxDisk *dk, int kind, u32 id, const u8 **buf, size_t *size, int *owned, int *rc)
{
    volatile int failed = 0;
    jmp_buf jb;
    jmp_buf *prev = g_oom_jmp;

    *buf = NULL;
    *size = 0;
    *owned = 0;
    g_oom_jmp = &jb;
    if (setjmp(jb) == 0) *rc = item_data(dk, kind, id, buf, size, owned);
    else failed = 1;
    g_oom_jmp = prev;
    dk->adf.quiet = 0;
    return !failed;
}

/* CRC-32 (the one of ZIP and PNG) of the data of a file: the same in every environment */
static u32 g_crc32_tab[256];

static u32 crc32_update(u32 crc, const u8 *p, size_t n)
{
    static int init = 0;
    if (!init) {
        u32 i, k, c;
        for (i = 0; i < 256; i++) {
            c = i;
            for (k = 0; k < 8; k++) c = (c & 1u) ? (c >> 1) ^ 0xEDB88320u : (c >> 1);
            g_crc32_tab[i] = c;
        }
        init = 1;
    }
    crc = ~crc;
    while (n--) crc = g_crc32_tab[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* ==================== The host file system ==================== */

#if defined(_MSC_VER)
#  define ADX_STAT_T struct _stat
#  define adx_stat   _stat
#else
#  define ADX_STAT_T struct stat
#  define adx_stat   stat
#endif
#ifndef S_ISDIR
#  ifndef S_IFMT
#    define S_IFMT _S_IFMT
#  endif
#  ifndef S_IFDIR
#    define S_IFDIR _S_IFDIR
#  endif
#  define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif

#if (defined(__unix__) || defined(__linux__) || defined(__APPLE__)) && !defined(ADX_AMIGA)
#  define ADX_HAVE_LSTAT 1
#endif

/* 1 if something with this name exists (*is_dir: it is a directory). follow clear: a symbolic link is not followed
 * and is never a directory, so that a link in the way is a name that is taken and nothing is written through it. */
static int path_exists(const char *p, int *is_dir, int follow)
{
    ADX_STAT_T st;
#if defined(ADX_WIN_LINKS)
    if (!follow) {                                              /* the attributes of the link itself, not of what it points to */
        DWORD a = GetFileAttributesA(p);
        if (a == INVALID_FILE_ATTRIBUTES) return 0;
        *is_dir = ((a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT)) ? 1 : 0;
        return 1;
    }
#endif
#ifdef ADX_HAVE_LSTAT
    if ((follow ? stat(p, &st) : lstat(p, &st)) != 0) return 0;
#else
    (void)follow;
    if (adx_stat(p, &st) != 0) return 0;
#endif
    *is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    return 1;
}

static int make_directory(const char *p)
{
#if defined(_MSC_VER) || defined(__MINGW32__) || defined(__WATCOMC__)
    return _mkdir(p);
#else
    return mkdir(p, 0777);
#endif
}

/* Where the last name of a path starts */
static size_t leaf_offset(const char *path)
{
    size_t i, off = 0;
    for (i = 0; path[i]; i++)
        if (path[i] == '/' || path[i] == '\\') off = i + 1;
    return off;
}

/* A directory that already exists is used as it is, except on AmigaOS: its soft links cannot be told from directories
 * there (the system resolves them), so nothing is written into a directory that was there before */
#if defined(ADX_AMIGA)
#  define ADX_REUSE_DIRS 0
#else
#  define ADX_REUSE_DIRS 1
#endif

/*
 * Nothing that is already there is ever overwritten. For a directory: if the name in path is taken, "~2", "~3", ...
 * is added to it (the same suffix as the one that keeps the names of a directory apart, the name is cut if it must be
 * to keep its 30 characters) until a free name is found; a directory that is already there is used as it is (its
 * files are protected one by one), a link is not followed (see path_exists). *renamed is set if the name changed,
 * *reuse if path is a directory that exists. 0 if no name could be found.
 */
static int pick_dir_target(char *path, size_t cap, int *renamed, int *reuse)
{
    size_t off = leaf_offset(path);
    char leaf0[MAX_NAME];
    int is_dir = 0, seq;

    *renamed = 0;
    *reuse = 0;
    if (!path_exists(path, &is_dir, 0)) return 1;
    if (is_dir && ADX_REUSE_DIRS) { *reuse = 1; return 1; }
    if (off + ADX_NAME_MAX + 2 >= cap || strlen(path + off) >= MAX_NAME) return 0;
    strcpy(leaf0, path + off);
    for (seq = 2; seq <= MAX_RENAME; seq++) {
        add_suffix(path + off, leaf0, seq);
        if (!path_exists(path, &is_dir, 0)) { *renamed = 1; return 1; }
        if (is_dir && ADX_REUSE_DIRS) { *renamed = 1; *reuse = 1; return 1; }
    }
    strcpy(path + off, leaf0);
    return 0;
}

/* The way a new file is created: it must not exist (the check and the creation are one operation), it is binary */
#if defined(_MSC_VER) || defined(__MINGW32__)
#  define adx_create(p)  _open((p), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE)
#  define adx_write      _write
#  define adx_close      _close
#else
#  ifndef O_BINARY
#    define O_BINARY 0
#  endif
#  if defined(__WATCOMC__)
#    define adx_create(p) open((p), O_WRONLY | O_CREAT | O_EXCL | O_BINARY, S_IREAD | S_IWRITE)
#  else
#    define adx_create(p) open((p), O_WRONLY | O_CREAT | O_EXCL | O_BINARY, 0666)
#  endif
#  define adx_write      write
#  define adx_close      close
#endif

/*
 * Writes a new file, never over an existing one: if the name in path is taken (by a file, a directory or a link,
 * also one made by another process a moment ago), "~2", "~3", ... is added to it until the creation succeeds. A file
 * cut short by a write error is deleted, so that it cannot pass for a copy. *renamed is set if the name changed.
 * 0 on failure (path is then the name that failed).
 */
static int write_new_file(char *path, size_t cap, const u8 *p, size_t n, int *renamed)
{
    size_t off = leaf_offset(path);
    char leaf0[MAX_NAME];
    int fd = -1, seq, is_dir;

    *renamed = 0;
    if (off + ADX_NAME_MAX + 2 >= cap || strlen(path + off) >= MAX_NAME) return 0;
    strcpy(leaf0, path + off);
    for (seq = 1; seq <= MAX_RENAME; seq++) {
        if (seq > 1) {
            add_suffix(path + off, leaf0, seq);
            *renamed = 1;
        }
        if (path_exists(path, &is_dir, 0)) continue;            /* taken: the creation below is the check for a race, and for a
                                                                 * runtime that does not honor O_EXCL */
        fd = adx_create(path);
        if (fd >= 0) break;
        if (!path_exists(path, &is_dir, 0)) break;              /* it failed for another reason than a name that is taken */
    }
    if (fd < 0) return 0;
    while (n > 0) {
        size_t chunk = n > (1u << 20) ? (1u << 20) : n;
        int w = (int)adx_write(fd, p, (unsigned)chunk);
        if (w <= 0) {
            adx_close(fd);
            remove(path);
            return 0;
        }
        p += (size_t)w;
        n -= (size_t)w;
    }
    if (adx_close(fd) != 0) {
        remove(path);
        return 0;
    }
    return 1;
}

/* ==================== Walking the disk ==================== */

/*
 * The names that the program changed: for every item whose name on the extraction side is not the name that it has on
 * the Amiga disk, the Amiga path (every byte above 0x7E, and the backslash, as \xHH; the names of the disk are ISO
 * 8859-1) and the path that was written (or, for the commands that write nothing, would be), and why.
 */
#define WHY_CHARS  1                            /* characters that the systems do not accept, or that are not ASCII, were replaced */
#define WHY_UNIQUE 2                            /* the directory has another item with the same name (case apart) */
#define WHY_TAKEN  4                            /* the name was taken on the disk of the extraction */

typedef struct {
    char    *from, *to;
    unsigned why;
} AdxChange;

static AdxChange *g_chg;
static unsigned g_nchg, g_cchg;
static int g_chg_lost;                          /* the list is incomplete: no memory for more */

/* The name as it is shown: printable ASCII as it is, everything else as \xHH */
static void amiga_display(const u8 *n, int len, char *out)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t k = 0;
    int i;
    for (i = 0; i < len; i++) {
        unsigned c = n[i];
        if (c >= 32 && c < 127 && c != '\\') {
            out[k++] = (char)c;
        } else if (c == '\\') {
            out[k++] = '\\';
            out[k++] = '\\';
        } else {
            out[k++] = '\\';
            out[k++] = 'x';
            out[k++] = hex[c >> 4];
            out[k++] = hex[c & 15];
        }
    }
    out[k] = 0;
}

static char *dup_string(const char *s)
{
    size_t l = strlen(s) + 1;
    char *p = (char *)malloc(l);
    if (p) memcpy(p, s, l);
    return p;
}

/* Called for an item that was visited, with the name that it has now (final_leaf) and the path that goes with it */
/* The Amiga path of the item at depth, from the items above it (g_stack), in a block of its own: the names as they are shown can
 * be four times as long as the names that are created, and their length must not stop the extraction. NULL if no memory. */
static char *amiga_path(int depth)
{
    char *p = (char *)malloc((size_t)(depth + 1) * 125 + 1);
    size_t k = 0;
    int l;
    if (!p) return NULL;
    for (l = 0; l <= depth; l++) {
        const AdxItem *a = &g_stack[l];
        if (l > 0) p[k++] = '/';
        if (a->has_orig) amiga_display(a->orig, a->orig_len, p + k);
        else strcpy(p + k, a->name);
        k += strlen(p + k);
    }
    p[k] = 0;
    return p;
}

static void note_change(const AdxItem *it, int depth, const char *final_leaf, int taken, const char *to_path)
{
    char base[MAX_NAME];
    unsigned why = 0;
    size_t fl = strlen(final_leaf);

    if (!it->has_orig) return;
    if (!taken && fl == (size_t)it->orig_len && memcmp(it->orig, final_leaf, fl) == 0) return;     /* the same name */
    name_to_ascii(it->orig, (size_t)it->orig_len, base, ADX_NAME_MAX, 1);
    if (strlen(base) != (size_t)it->orig_len || memcmp(base, it->orig, (size_t)it->orig_len) != 0) why |= WHY_CHARS;
    if (strcmp(it->name, base) != 0) why |= WHY_UNIQUE;
    if (taken) why |= WHY_TAKEN;
    if (why == 0) return;
    if (g_nchg == g_cchg) {
        unsigned nc = g_cchg ? g_cchg * 2 : 64;
        AdxChange *p = (AdxChange *)realloc(g_chg, nc * sizeof(AdxChange));
        if (!p) { g_chg_lost = 1; return; }
        g_chg = p;
        g_cchg = nc;
    }
    g_chg[g_nchg].from = amiga_path(depth);
    g_chg[g_nchg].to = dup_string(to_path);
    g_chg[g_nchg].why = why;
    if (!g_chg[g_nchg].from || !g_chg[g_nchg].to) {
        free(g_chg[g_nchg].from);
        free(g_chg[g_nchg].to);
        g_chg_lost = 1;
        return;
    }
    g_nchg++;
}

/* The list of the changed names (nothing if none), at the end of a command */
static void print_name_changes(void)
{
    unsigned i;
    if (g_nchg == 0 && !g_chg_lost) return;
    out("\n");
    out_fillf("", "  ", 0, "Names that differ from the Amiga names: %u%s", g_nchg,
              g_chg_lost ? " (the list is incomplete: not enough memory)" : "");
    for (i = 0; i < g_nchg; i++) {
        unsigned w = g_chg[i].why;
        /* the paths are never cut (a path can be thousands of characters); the line goes on where there are two spaces */
        out_fillf("  ", "      ", 1, "%s  ->  %s  (%s%s%s%s%s)", g_chg[i].from, g_chg[i].to,
            (w & WHY_CHARS) ? "characters replaced" : "",
            ((w & WHY_CHARS) && (w & ~(unsigned)WHY_CHARS)) ? ", " : "",
            (w & WHY_UNIQUE) ? "same name as another item of the directory" : "",
            ((w & WHY_UNIQUE) && (w & WHY_TAKEN)) ? ", " : "", (w & WHY_TAKEN) ? "name taken on the disk" : "");
    }
    out_flush();
}

/* Adds a name to a path; 0 if it does not fit */
static int push_name(char *path, const char *name)
{
    size_t len = strlen(path), nl = strlen(name);
    if (len + nl + 20 >= PATH_BUF) return 0;
    if (len && path[len - 1] != '/' && path[len - 1] != '\\') path[len++] = '/';
    memcpy(path + len, name, nl + 1);
    return 1;
}

/* A path that is long enough to be the reason why the system refused a name */
static const char *path_hint(const char *p)
{
    return strlen(p) > 200 ? " (the path is long: the system may not accept it)" : "";
}

static int is_rescue_kind(int kind)
{
    return kind == EK_RESFILE;
}

static const char *state_text(const AdxItem *it)
{
    if (it->flags & AI_LOST) return "unreadable";
    if (it->flags & AI_PARTIAL) return "incomplete";
    if (it->flags & AI_UNSURE) return "unverified";
    return is_rescue_kind(it->kind) ? "found" : "ok";
}

/* A short remark about an item, for the listing */
static void item_note(const AdxItem *it, char *buf, size_t cap)
{
    const char *a = NULL, *b = NULL, *c = NULL;
    buf[0] = 0;
    if (it->kind == EK_RESFILE) {
        const char *how, *bmtxt;
        char t[220];
        if (it->rtype == RS_FILE) how = it->bm >= 2 ? "file not reached by the directory tree, found by its header" : "deleted file, found by its header";
        else how = it->rtype == RS_OFS ? "data blocks without a header" : "found by its content";
        bmtxt = it->bm == 1 ? "blocks free in the bitmap" : (it->bm == 2 ? "blocks allocated in the bitmap"
                                                            : (it->bm == 3 ? "blocks partly allocated in the bitmap" : NULL));
        t[0] = 0;
        strcat(t, how);
        if (it->what && it->what[0]) { strcat(t, ": "); strcat(t, it->what); }
        if (bmtxt) { strcat(t, "; "); strcat(t, bmtxt); }
        if (it->flags & AI_UNSURE) strcat(t, "; data from DMS tracks that are not verified");
        adx_snprintf(buf, cap, "  (%s)", t);
        return;
    }
    switch (it->kind) {
    case EK_RESDIR:  if (it->id == 0) a = "what was found in the blocks that nothing uses"; break;
    case EK_RECDIR:  if (it->id == 0) a = "files and data not reached by the directory tree"; break;
    case EK_RECFILE: a = "recovered from the header"; break;
    case EK_RECDATA: a = "data blocks without a header"; break;
    case EK_IMAGE:   a = "virtual: unpacked disk image"; break;
    case EK_REPORT:  a = "virtual: what was found and repaired"; break;
    default: break;
    }
    if (it->flags & AI_SIZEFIX) b = "size taken from the data blocks";
    if (it->flags & AI_UNSURE) c = "data from DMS tracks that are not verified";
    {
        char t[200];
        t[0] = 0;
        if (a) strcat(t, a);
        if (b) { if (t[0]) strcat(t, "; "); strcat(t, b); }
        if (c) { if (t[0]) strcat(t, "; "); strcat(t, c); }
        if (t[0]) adx_snprintf(buf, cap, "  (%s)", t);
    }
}

static void walk_dir(AdxDisk *dk, int kind, u32 id, int is_root, int depth, int act, AdxStats *st);

static int is_dir_kind(int kind)
{
    return kind == EK_DIR || kind == EK_RECDIR || kind == EK_RESDIR;
}

static int is_virtual_kind(int kind)
{
    return kind == EK_IMAGE || kind == EK_REPORT;
}

/* Visits one item (and, for a directory, everything under it) and does what act says */
static void process_item(AdxDisk *dk, const AdxItem *it, int act, int depth, AdxStats *st)
{
    size_t rel_base = strlen(g_rel), out_base = strlen(g_out);
    int dir = is_dir_kind(it->kind);

    g_stack[depth] = *it;                                       /* depth is at most MAX_TREE_DEPTH here */
    if (!push_name(g_rel, it->name) || !push_name(g_out, it->name)) {
        say_error("the path of \"%s\" is too long: skipped", it->name);
        st->failed++;
        rc_raise(RC_SKIPPED);
        g_rel[rel_base] = 0;
        g_out[out_base] = 0;
        return;
    }

    if (is_virtual_kind(it->kind) && act == ACT_TEST) {
        /* nothing to test: the unpacked image and the report are produced by the readers */
    } else if (is_virtual_kind(it->kind) && act == ACT_XALL && !(it->kind == EK_IMAGE && !dk->adf_ok)) {
        out_fillf("  skip  ", "      ", 1, "%s  (virtual item: extract it with the e command)", g_rel);
        st->skipped++;
    } else if (act == ACT_LIST) {
        char date[32], note[160];
        item_note(it, note, sizeof(note));
        format_date(it, date);
        if (dir) {
            out("%-4s %10s  %s  %-10s  %s\n", "dir", "", date, "", g_rel);
            if (note[0]) out_fill("      ", "       ", 0, note + 2);
            st->dirs++;
        } else {
            out("%-4s %10lu  %s  %-10s  %s\n", is_virtual_kind(it->kind) ? "virt" : "file", (unsigned long)it->size, date,
                   state_text(it), g_rel);
            if (note[0]) out_fill("      ", "       ", 0, note + 2);
            if (is_rescue_kind(it->kind)) {                     /* found in the blocks that nothing uses: not damage of the disk */
                st->files++;
                st->bytes += it->size;
                st->resc++;
                if (it->flags & AI_PARTIAL) st->resc_part++;
                else if (it->flags & AI_UNSURE) st->resc_unsure++;
            } else if (!is_virtual_kind(it->kind)) {
                st->files++;
                st->bytes += it->size;
                if (it->flags & AI_LOST) st->lost++;
                else if (it->flags & AI_PARTIAL) st->partial++;
                else if (it->flags & AI_UNSURE) st->unsure++;
            }
        }
        out_flush();
        note_change(it, depth, it->name, 0, g_rel);
        if (dir) walk_dir(dk, it->kind, it->id, 0, depth + 1, act, st);
    } else if (dir) {
        if (act == ACT_TEST) {
            st->dirs++;
            note_change(it, depth, it->name, 0, g_rel);
            walk_dir(dk, it->kind, it->id, 0, depth + 1, act, st);
        } else {
            int renamed = 0, reuse = 0, ok;
            ok = pick_dir_target(g_out, PATH_BUF, &renamed, &reuse);
            if (ok && !reuse && make_directory(g_out) != 0) {
                int isd = 0;
                ok = path_exists(g_out, &isd, 0) && isd;
            }
            if (!ok) {
                say_error("cannot create the directory \"%s\"%s", g_out, path_hint(g_out));
                st->failed++;
                rc_raise(RC_WRITE);
            } else {
                out_fillf("  dir   ", "      ", 1, "%s%s%s%s", g_rel, strcmp(g_rel, g_out) != 0 ? "  -> " : "",
                          strcmp(g_rel, g_out) != 0 ? g_out : "", reuse ? "  (exists, used)" : "");
                if (renamed) st->renamed++;
                st->dirs++;
                out_flush();
                note_change(it, depth, path_base(g_out), renamed, g_out + g_out_skip);
                walk_dir(dk, it->kind, it->id, 0, depth + 1, act, st);
                set_item_time(g_out, it);               /* after the contents: they change the date of the directory */
            }
        }
    } else {
        const u8 *buf = NULL;
        size_t size = 0;
        int owned = 0, rc = -1, got;

        got = guarded_item_data(dk, it->kind, it->id, &buf, &size, &owned, &rc);
        if (!got) {
            say_error("not enough memory to read \"%s\"", g_rel);
            st->failed++;
            rc_raise(RC_MEMORY);
        } else if (act == ACT_TEST) {
            if (rc < 0) {
                out("  %-10s %-8s %10lu  %s\n", "unreadable", "--------", (unsigned long)it->size, g_rel);
                st->lost++;
            } else {
                u32 crc = crc32_update(0, buf, size);
                out("  %-10s %08lX %10lu  %s\n", is_rescue_kind(it->kind) ? state_text(it) : (rc == 1 ? "incomplete" : ((it->flags & AI_UNSURE) ? "unverified" : "ok")),
                       (unsigned long)crc, (unsigned long)size, g_rel);
                note_change(it, depth, it->name, 0, g_rel);
                st->files++;
                st->bytes += (unsigned long)size;
                if (is_rescue_kind(it->kind)) {
                    st->resc++;
                    if (rc == 1) st->resc_part++;
                    else if (it->flags & AI_UNSURE) st->resc_unsure++;
                }
                else if (rc == 1) st->partial++;
                else if (it->flags & AI_UNSURE) st->unsure++;
                else st->ok++;
            }
        } else if (rc < 0) {
            out_fillf("  file  ", "      ", 1, "%s  LOST: nothing of the file can be read, not written", g_rel);
            st->lost++;
        } else {
            int renamed = 0, ok;
            ok = write_new_file(g_out, PATH_BUF, buf, size, &renamed);
            if (!ok) {
                say_error("cannot write \"%s\"%s", g_out, path_hint(g_out));
                st->failed++;
                rc_raise(RC_WRITE);
            } else {
                int differs;
                set_item_time(g_out, it);
                differs = strcmp(g_rel, g_out) != 0;
                out_fillf("  file  ", "      ", 1, "%s  (%lu bytes)  %s%s%s%s", g_rel, (unsigned long)size,
                       is_rescue_kind(it->kind)
                           ? (rc == 1 ? "INCOMPLETE: cut, or with holes written as zeros"
                                      : ((it->flags & AI_UNSURE) ? "UNVERIFIED: some data come from DMS tracks that are not verified" : "found"))
                           : (rc == 1 ? "INCOMPLETE: blocks that could not be read were written as zeros"
                                      : ((it->flags & AI_UNSURE) ? "UNVERIFIED: some data come from DMS tracks that are not verified" : "ok")),
                       differs ? "  -> " : "", differs ? g_out : "", differs && renamed ? "  (the name was taken)" : "");
                note_change(it, depth, path_base(g_out), renamed, g_out + g_out_skip);
                st->files++;
                st->bytes += (unsigned long)size;
                if (renamed) st->renamed++;
                if (is_rescue_kind(it->kind)) {
                    st->resc++;
                    if (rc == 1) st->resc_part++;
                    else if (it->flags & AI_UNSURE) st->resc_unsure++;
                }
                else if (rc == 1) st->partial++;
                else if (it->flags & AI_UNSURE) st->unsure++;
                else st->ok++;
            }
        }
        if (owned) free((void *)buf);
        out_flush();
    }
    g_rel[rel_base] = 0;
    g_out[out_base] = 0;
}

/* Visits the items of a directory (and everything under them) */
static void walk_dir(AdxDisk *dk, int kind, u32 id, int is_root, int depth, int act, AdxStats *st)
{
    AdxItem *v = NULL;
    int n = 0, i;

    if (depth > MAX_TREE_DEPTH) {
        say_error("directories nested too deeply under \"%s\": not entered", g_rel);
        st->failed++;
        rc_raise(RC_SKIPPED);
        return;
    }
    if (!dir_items(dk, kind, id, is_root, &v, &n)) {
        say_error("not enough memory to read the directory \"%s\"", g_rel[0] ? g_rel : "/");
        st->failed++;
        rc_raise(RC_MEMORY);
        return;
    }
    for (i = 0; i < n; i++) process_item(dk, &v[i], act, depth, st);
    free(v);
}

static u32 root_id(const AdxDisk *dk)
{
    return dk->adf_ok && !dk->adf.rootless ? dk->adf.root_blk : 0;
}

/* ==================== The commands ==================== */

static void print_banner(void)
{
    out("%s %s - Amiga ADF/DMS disk image extractor\n", ADX_NAME, ADX_VERSION);
}

static void print_usage(void)
{
    print_banner();
    out("Usage:\n");
    out("  %s x <archive_dms|image_adf> [-o <dir>] [-r] [-l <logfile>]\n", ADX_NAME);
    out("      extract every file, with its full path, into the current directory\n");
    out("      (or into <dir>)\n");
    out("  %s e <archive_dms|image_adf> <path_in_the_archive>\n", ADX_NAME);
    out("                    [-o <dir>] [-r] [-l <logfile>]\n");
    out("      extract one file (or one directory with everything in it) into the\n");
    out("      current directory (or into <dir>)\n");
    out("  %s l <archive_dms|image_adf> [-r] [-l <logfile>]\n", ADX_NAME);
    out("      list the content\n");
    out("  %s t <archive_dms|image_adf> [-r] [-l <logfile>]\n", ADX_NAME);
    out("      test the content (every file is read completely; its CRC-32 is shown)\n");
    out("\n");
    out("  -o <dir>      directory for the extracted files; it is created if it does\n");
    out("                not exist\n");
    out("  -r, --rescue  also search the blocks that nothing uses (deleted, damaged or\n");
    out("                partial files) and show what is found in the folder %s:\n", NAME_RESCUE);
    out("                a deleted file keeps its name, the other files are called\n");
    out("                _<block>.<type>\n");
    out("  -l <logfile>  also write everything that is shown to this file, every line\n");
    out("                with date and time (the file is appended to, never\n");
    out("                overwritten; a file that exists, is not empty and is not a\n");
    out("                log of this program, or cannot be read, is refused)\n");
    out("\n");
    out("Everything is written to the standard output, so that one redirection keeps\n");
    out("the whole process.\n");
    out("A dot is shown for every second of calculation while a damaged archive is\n");
    out("repaired.\n");
    out("Exit code: 0 ok, 1 damaged disk or archive, 2 wrong command line,\n");
    out("           3 input cannot be opened, 4 item not found, 5 write error,\n");
    out("           6 not enough memory, 7 items skipped (a path of more than about\n");
    out("           4000 characters, or directories nested more than 64 levels).\n");
    out("The names that differ from the Amiga names are listed at the end of every\n");
    out("command (and so in the log).\n");
    out("Project: %s\n", ADX_URL);
}

/* Opens the input and prints what was found; NULL if it cannot be used */
static AdxDisk *open_input(const char *name)
{
    AdxDisk *dk;
    int why = REFUSE_NONE;

    out("Input        : %s\n", name);
    out("Opening (a dot is shown for every second of calculation) ...\n");
    out_flush();
    g_log_hook = live_log;
    g_dot_clock = clock();
    g_progress_on = 1;
    dk = disk_open(name, &why);
    g_progress_on = 0;
    g_log_hook = NULL;
    if (!dk) {
        say_error("%s", refuse_text(why));
        rc_raise(why == REFUSE_MEMORY ? RC_MEMORY : RC_INPUT);
        return NULL;
    }
    print_disk_info(dk);
    if (dk->damaged) rc_raise(RC_DAMAGE);
    if (!dk->adf_ok && !dk->is_dms && !g_opt_rescue) {
        if (g_adf_lnfs) say_error("the disk has the long file name file system (DOS\\6 or DOS\\7), which is not supported");
        else say_error("the file is not an Amiga DOS disk (OFS or FFS): there is nothing to read");
        rc_raise(RC_INPUT);
        disk_free(dk);
        return NULL;
    }
    if (!dk->adf_ok) {
        const char *reason = g_adf_lnfs ? "the long file name file system (DOS\\6, DOS\\7) is not supported"
                                        : "no Amiga DOS file system was found";
        if (dk->is_dms)
            out_fillf("note: ", "      ", 0, "%s: only the unpacked disk image%s is available", reason,
                      g_opt_rescue ? " and what the search of the blocks (option -r) finds" : "");
        else
            out_fillf("note: ", "      ", 0, "%s: only what the search of the blocks (option -r) finds is available", reason);
    }
    return dk;
}

static void print_listing_header(void)
{
    out("%-4s %10s  %-19s  %-10s  %s\n", "Type", "Size", "Date and time", "State", "Path");
    out("---- ----------  -------------------  ----------  ----------------------------\n");
}

static void cmd_list(AdxDisk *dk)
{
    AdxStats st;
    memset(&st, 0, sizeof(st));
    out("\n");
    print_listing_header();
    g_rel[0] = 0;
    g_out[0] = 0;
    walk_dir(dk, EK_DIR, root_id(dk), 1, 0, ACT_LIST, &st);
    print_name_changes();
    {
        char t[512];
        t[0] = 0;
        sapp(t, sizeof(t), "%u file(s), %u director%s, %lu bytes; %u incomplete, %u unreadable", st.files, st.dirs,
             st.dirs == 1 ? "y" : "ies", st.bytes, st.partial, st.lost);
        if (st.unsure) sapp(t, sizeof(t), ", %u unverified", st.unsure);
        if (st.resc) sapp(t, sizeof(t), "; %u found in the blocks that nothing uses (%u incomplete, %u unverified)", st.resc, st.resc_part, st.resc_unsure);
        out("\n");
        out_fill("", "  ", 0, t);
    }
    if (st.partial || st.lost) rc_raise(RC_DAMAGE);
}

static void cmd_test(AdxDisk *dk)
{
    AdxStats st;
    memset(&st, 0, sizeof(st));
    out("\nTesting every file ...\n");
    out("  %-10s %-8s %10s  %s\n", "State", "CRC-32", "Size", "Path");
    g_rel[0] = 0;
    g_out[0] = 0;
    walk_dir(dk, EK_DIR, root_id(dk), 1, 0, ACT_TEST, &st);
    print_name_changes();
    {
        char t[512];
        t[0] = 0;
        sapp(t, sizeof(t), "Tested %u file(s) in %u director%s, %lu bytes: %u ok, %u incomplete, %u unreadable",
             st.files + st.lost, st.dirs, st.dirs == 1 ? "y" : "ies", st.bytes, st.ok, st.partial, st.lost);
        if (st.unsure) sapp(t, sizeof(t), ", %u unverified", st.unsure);
        if (st.failed) sapp(t, sizeof(t), ", %u not tested", st.failed);
        if (st.resc) sapp(t, sizeof(t), "; %u found in the blocks that nothing uses (%u incomplete, %u unverified)", st.resc, st.resc_part, st.resc_unsure);
        out("\n");
        out_fill("", "  ", 0, t);
    }
    if (st.partial || st.lost) rc_raise(RC_DAMAGE);
    out("Result: %s\n", g_rc == RC_OK ? "OK" : "PROBLEMS FOUND (see the lines above)");
}

static void print_extract_summary(const AdxStats *st)
{
    print_name_changes();
    {
        char t[640];
        t[0] = 0;
        sapp(t, sizeof(t), "Written: %u file(s), %u director%s, %lu bytes; %u incomplete, %u unreadable (not written), %u failed",
             st->files, st->dirs, st->dirs == 1 ? "y" : "ies", st->bytes, st->partial, st->lost, st->failed);
        if (st->unsure) sapp(t, sizeof(t), "; %u unverified (some data come from DMS tracks that are not verified)", st->unsure);
        if (st->renamed) sapp(t, sizeof(t), "; %u renamed because the name was taken", st->renamed);
        if (st->skipped) sapp(t, sizeof(t), "; %u virtual item(s) skipped", st->skipped);
        if (st->resc) sapp(t, sizeof(t), "; %u found in the blocks that nothing uses (%u incomplete, %u unverified)", st->resc, st->resc_part, st->resc_unsure);
        out("\n");
        out_fill("", "  ", 0, t);
    }
    if (st->partial || st->lost) rc_raise(RC_DAMAGE);
}

/* The path that every output name is put after: the directory chosen with -o, or nothing (the current directory) */
static void set_out_base(const char *outdir)
{
    g_out[0] = 0;
    g_out_skip = 0;
    if (outdir) {
        strncpy(g_out, outdir, PATH_BUF / 2);
        g_out[PATH_BUF / 2] = 0;
        g_out_skip = strlen(g_out);
        if (g_out_skip && g_out[g_out_skip - 1] != '/' && g_out[g_out_skip - 1] != '\\') g_out_skip++;   /* and the separator */
    }
}

static void cmd_extract_all(AdxDisk *dk, const char *outdir)
{
    AdxStats st;
    memset(&st, 0, sizeof(st));
    out("\n");
    out_fillf("", "  ", 0, "Extracting into %s ...", outdir ? outdir : "the current directory");
    g_rel[0] = 0;
    set_out_base(outdir);
    walk_dir(dk, EK_DIR, root_id(dk), 1, 0, ACT_XALL, &st);
    print_extract_summary(&st);
}

/* e: finds the item named by spec (names as the listing shows them, either kind of separator, case does not count)
 * and extracts it into the current directory under its own name */
static void cmd_extract_one(AdxDisk *dk, const char *spec, const char *outdir)
{
    AdxStats st;
    AdxItem found;
    char comp[MAX_NAME + 8];
    int kind = EK_DIR, is_root = 1, have = 0, level = 0;
    u32 id = root_id(dk);
    const char *p = spec;

    memset(&st, 0, sizeof(st));
    memset(&found, 0, sizeof(found));
    g_rel[0] = 0;
    g_out[0] = 0;
    out("\n");
    out_fillf("", "  ", 0, "Looking for \"%s\" ...", spec);
    for (;;) {
        size_t l = 0;
        AdxItem *v = NULL;
        int n = 0, i, at = -1, last;

        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        while (p[l] && p[l] != '/' && p[l] != '\\') l++;
        if (l >= sizeof(comp)) {
            say_error("not found: \"%s\" (a name of the path is too long)", spec);
            rc_raise(RC_NOTFOUND);
            return;
        }
        memcpy(comp, p, l);
        comp[l] = 0;
        p += l;
        while (*p == '/' || *p == '\\') p++;
        last = (*p == 0);
        if (!dir_items(dk, kind, id, is_root, &v, &n)) {
            say_error("not enough memory to read a directory");
            rc_raise(RC_MEMORY);
            return;
        }
        for (i = 0; i < n; i++)
            if (name_equal(v[i].name, comp)) { at = i; break; }
        if (at < 0) {
            say_error("not found: \"%s\" (no \"%s\" in \"%s\")", spec, comp, g_rel[0] ? g_rel : "the root of the disk");
            free(v);
            rc_raise(RC_NOTFOUND);
            return;
        }
        found = v[at];
        free(v);
        have = 1;
        if (last) break;
        if (!is_dir_kind(found.kind)) {
            say_error("not found: \"%s\" (\"%s\" is not a directory)", spec, found.name);
            rc_raise(RC_NOTFOUND);
            return;
        }
        if (level >= MAX_TREE_DEPTH) {
            say_error("directories nested too deeply (more than %d levels): not extracted", MAX_TREE_DEPTH);
            rc_raise(RC_SKIPPED);
            return;
        }
        if (!push_name(g_rel, found.name)) {
            say_error("the path is too long (more than %d characters): not extracted", PATH_BUF - 20);
            rc_raise(RC_SKIPPED);
            return;
        }
        g_stack[level++] = found;
        kind = found.kind;
        id = found.id;
        is_root = 0;
    }
    if (!have) {
        say_error("no path given");
        rc_raise(RC_NOTFOUND);
        return;
    }
    out_fillf("", "  ", 0, "Extracting into %s ...", outdir ? outdir : "the current directory");
    set_out_base(outdir);
    process_item(dk, &found, ACT_XONE, level, &st);
    print_extract_summary(&st);
}

/* ==================== Command line ==================== */

static int is_help_arg(const char *a)
{
    return strcmp(a, "-h") == 0 || strcmp(a, "-?") == 0 || strcmp(a, "/?") == 0 || strcmp(a, "--help") == 0 ||
           strcmp(a, "help") == 0;
}

/* Creates a directory and the ones above it that are missing; 0 if it cannot be made */
static int ensure_directory(const char *dir)
{
    char tmp[PATH_BUF];
    size_t i, len = strlen(dir);
    int is_dir = 0;

    if (len == 0 || len >= PATH_BUF / 2) return 0;
    strcpy(tmp, dir);
    for (i = 1; i < len; i++)
        if (tmp[i] == '/' || tmp[i] == '\\') {
            char c = tmp[i];
            tmp[i] = 0;
            if (!path_exists(tmp, &is_dir, 1)) make_directory(tmp);       /* the end result is checked below */
            tmp[i] = c;
        }
    if (path_exists(tmp, &is_dir, 1)) return is_dir;                 /* a link to a directory is the user's choice */
    if (make_directory(tmp) != 0) return path_exists(tmp, &is_dir, 1) && is_dir;
    return 1;
}

/* The option -o or -l at argv[*i]: the value is attached ("-odir") or the next argument. NULL if it is not that option */
static const char *option_value(int argc, char **argv, int *i, char letter, int *bad)
{
    const char *a;
    if (*i >= argc || !argv[*i]) { *bad = 1; return NULL; }
    a = argv[*i];
    if (a[0] != '-' || a[1] != letter) return NULL;
    if (a[2]) return a + 2;
    if (*i + 1 >= argc) { *bad = 1; return NULL; }
    (*i)++;
    return argv[*i];
}

int main(int argc, char **argv)
{
    AdxDisk *dk;
    int cmd, i, npos = 0, bad = 0, want;
    const char *pos[2] = { NULL, NULL };
    const char *outdir = NULL, *logname = NULL, *v;

    if (argc >= 2 && is_help_arg(argv[1])) {
        print_usage();
        return RC_OK;
    }
    if (argc >= 2 && (strcmp(argv[1], "-v") == 0 || strcmp(argv[1], "--version") == 0)) {
        print_banner();
        return RC_OK;
    }
    if (argc < 3 || strlen(argv[1]) != 1) {
        print_usage();
        if (argc >= 2) out("\nERROR: wrong command line\n");
        return RC_USAGE;
    }
    cmd = argv[1][0];
    if (cmd >= 'A' && cmd <= 'Z') cmd += 32;
    if (cmd != 'x' && cmd != 'l' && cmd != 't' && cmd != 'e') bad = 1;
    want = cmd == 'e' ? 2 : 1;
    for (i = 2; i < argc && !bad; i++) {
        if ((v = option_value(argc, argv, &i, 'o', &bad)) != NULL) outdir = v;
        else if (bad) break;
        else if ((v = option_value(argc, argv, &i, 'l', &bad)) != NULL) logname = v;
        else if (bad) break;
        else if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--rescue") == 0) g_opt_rescue = 1;
        else if (npos < want) pos[npos++] = argv[i];
        else bad = 1;
    }
    if (npos != want || (outdir && (cmd == 'l' || cmd == 't'))) bad = 1;
    if (bad) {
        print_usage();
        out("\nERROR: wrong command line\n");
        return RC_USAGE;
    }
    if (logname) {
        int code = RC_WRITE;
        if (!log_open(logname, &code)) return code;
    }

    if (!pos[0]) return RC_USAGE;
    print_banner();
    if (logname) out("Log file     : %s\n", logname);
    dk = open_input(pos[0]);
    if (!dk) {
        log_close();
        return g_rc;
    }
    if (outdir && (cmd == 'x' || cmd == 'e')) {
        if (!ensure_directory(outdir)) {
            say_error("cannot create the output directory \"%s\"", outdir);
            rc_raise(RC_WRITE);
            disk_free(dk);
            log_close();
            return g_rc;
        }
        out("Output       : %s\n", outdir);
    }
    switch (cmd) {
    case 'l': cmd_list(dk); break;
    case 't': cmd_test(dk); break;
    case 'x': cmd_extract_all(dk, outdir); break;
    default:  cmd_extract_one(dk, pos[1], outdir); break;
    }
    disk_free(dk);
    out_flush();
    log_close();
    return g_rc;
}
