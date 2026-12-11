/*
 * aes256.c - encrypt / decrypt large files with AES-256-GCM.
 *
 * Uses Windows CNG (bcrypt.dll), which uses the CPU's AES-NI instructions,
 * so no external library is needed.
 *
 * Usage:
 *   aes256                              interactive menu (also: double-click the .exe)
 *   aes256 enc <input> <output> [-f]    encrypt
 *   aes256 dec <input> <output> [-f]    decrypt
 *
 *   -f   overwrite <output> if it already exists
 *   The password is prompted for (hidden), or read from the AES256_PASSWORD
 *   environment variable if it is set (handy for scripted tests).
 *
 * How it works
 *   key   = PBKDF2-HMAC-SHA256(password, random 16-byte salt, 600000 iters) -> 32 bytes
 *   file  = header || chunk_0 || chunk_1 || ... || chunk_last
 *   header (39 bytes) = "AES256G1" | chunk size (u32 LE) | iterations (u32 LE)
 *                       | salt (16) | nonce prefix (7, random)
 *   chunk = AES-256-GCM(plaintext chunk) || 16-byte tag
 *   nonce = nonce prefix (7) | chunk counter (u32 BE) | last-chunk flag (1)
 *   The header is the GCM "additional authenticated data" of every chunk.
 *
 *   Working in chunks (4 MiB by default) keeps memory use flat for any file
 *   size. Every chunk is authenticated, and the counter + last-chunk flag in
 *   the nonce mean reordered, dropped, truncated or appended chunks are all
 *   detected. Output goes to "<output>.part" and is renamed only after every
 *   chunk has been processed (and, when decrypting, verified), so a wrong
 *   password or a corrupted file never leaves a half-written output behind.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <conio.h>
#include <errno.h>
#include <io.h>
#include <locale.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#pragma comment(lib, "bcrypt.lib")

#ifndef NT_SUCCESS
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#endif
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#define STATUS_AUTH_TAG_MISMATCH_ ((NTSTATUS)0xC000A002L)

#define MAGIC          "AES256G1"
#define MAGIC_LEN      8
#define SALT_LEN       16
#define PREFIX_LEN     7
#define NONCE_LEN      12
#define TAG_LEN        16
#define KEY_LEN        32
#define HEADER_LEN     (MAGIC_LEN + 4 + 4 + SALT_LEN + PREFIX_LEN) /* 39 */
#define DEFAULT_CHUNK  (4u << 20)   /* 4 MiB */
#define MIN_CHUNK      (1u << 10)
#define MAX_CHUNK      (256u << 20)
#define DEFAULT_ITERS  600000u
#define MAX_ITERS      100000000u
#define MAX_PW         1024
#define PW_CAP         (MAX_PW * 4)  /* UTF-8 bytes */
#define PATH_CAP       4096          /* wide chars */

/* ---------- console ------------------------------------------------------ */

static int g_color = 0;     /* ANSI colours available */
static int g_progress = 0;  /* stdout is a console: show live progress */

#define C_RESET (g_color ? "\x1b[0m"  : "")
#define C_BOLD  (g_color ? "\x1b[1m"  : "")
#define C_GREEN (g_color ? "\x1b[32m" : "")
#define C_RED   (g_color ? "\x1b[31m" : "")
#define C_CYAN  (g_color ? "\x1b[36m" : "")
#define C_DIM   (g_color ? "\x1b[90m" : "")

static void console_setup(void)
{
    DWORD mode;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    SetConsoleOutputCP(CP_UTF8);
    setlocale(LC_ALL, ".UTF8");   /* so %ls prints non-ASCII file names correctly */
    if (GetConsoleMode(h, &mode)) {
        g_progress = 1;
        if (SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) g_color = 1;
    }
}

/* ---------- error handling ----------------------------------------------
 * Every operation runs as a "job". Resources it holds live in g_job; when
 * something fails, die() records the message and jumps back to the start of
 * the job, which frees everything and deletes the half-written output. That
 * way an error inside the menu returns to the menu instead of exiting.
 * Outside a job, die() prints the message and exits.
 */
typedef struct {
    FILE              *in, *out;
    wchar_t           *tmp_path;      /* "<output>.part" while being written */
    uint8_t           *buf1, *buf2;
    size_t             buf1_len, buf2_len;
    BCRYPT_ALG_HANDLE  alg, hash_alg;
    BCRYPT_KEY_HANDLE  key;
    BCRYPT_HASH_HANDLE hash;
} job_t;

static job_t   g_job;
static jmp_buf g_jmp;
static int     g_in_job = 0;
static int     g_prog_shown = 0;   /* a progress line is on screen without its newline */
static char    g_err[1024];

static void job_cleanup(int failed)
{
    if (g_job.in)  fclose(g_job.in);
    if (g_job.out) fclose(g_job.out);
    if (g_job.tmp_path) {
        if (failed) _wremove(g_job.tmp_path);
        free(g_job.tmp_path);
    }
    if (g_job.buf1) { SecureZeroMemory(g_job.buf1, g_job.buf1_len); free(g_job.buf1); }
    if (g_job.buf2) { SecureZeroMemory(g_job.buf2, g_job.buf2_len); free(g_job.buf2); }
    if (g_job.key)      BCryptDestroyKey(g_job.key);
    if (g_job.alg)      BCryptCloseAlgorithmProvider(g_job.alg, 0);
    if (g_job.hash)     BCryptDestroyHash(g_job.hash);
    if (g_job.hash_alg) BCryptCloseAlgorithmProvider(g_job.hash_alg, 0);
    memset(&g_job, 0, sizeof g_job);
}

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
    if (g_in_job) {
        g_in_job = 0;
        longjmp(g_jmp, 1);
    }
    fprintf(stderr, "error: %s\n", g_err);
    exit(1);
}

static void check(NTSTATUS s, const char *what)
{
    if (!NT_SUCCESS(s))
        die("%s failed (NTSTATUS 0x%08lX)", what, (unsigned long)s);
}

/* ---------- small helpers ----------------------------------------------- */

static double now_sec(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static const char *fmt_size(double bytes, char *buf, size_t cap)
{
    const char *u[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    int i = 0;
    while (bytes >= 1024.0 && i < 4) { bytes /= 1024.0; i++; }
    if (i == 0) snprintf(buf, cap, "%.0f B", bytes);
    else        snprintf(buf, cap, "%.2f %s", bytes, u[i]);
    return buf;
}

/* Read up to n bytes, looping until n bytes or end of file. */
static size_t read_full(FILE *f, uint8_t *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        size_t r = fread(buf + got, 1, n - got, f);
        if (r == 0) break;
        got += r;
    }
    if (ferror(f)) die("read error on input file");
    return got;
}

static void write_all(FILE *f, const uint8_t *buf, size_t n)
{
    if (n && fwrite(buf, 1, n, f) != n)
        die("write error on output file (disk full?)");
}

/* True if the next read would hit end of file. */
static int at_eof(FILE *f)
{
    int c = fgetc(f);
    if (c == EOF) {
        if (ferror(f)) die("read error on input file");
        return 1;
    }
    ungetc(c, f);
    return 0;
}

static void make_nonce(uint8_t nonce[NONCE_LEN], const uint8_t prefix[PREFIX_LEN],
                       uint32_t counter, int last)
{
    memcpy(nonce, prefix, PREFIX_LEN);
    nonce[7]  = (uint8_t)(counter >> 24);
    nonce[8]  = (uint8_t)(counter >> 16);
    nonce[9]  = (uint8_t)(counter >> 8);
    nonce[10] = (uint8_t)counter;
    nonce[11] = (uint8_t)(last ? 1 : 0);
}

static void random_bytes(uint8_t *buf, ULONG n)
{
    check(BCryptGenRandom(NULL, buf, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG), "BCryptGenRandom");
}

/* Live progress line: label [#####-----] 42.0%  1.20 GiB / 2.00 GiB  180 MiB/s */
static double g_prog_last = 0;

static void progress(const char *label, uint64_t done, uint64_t total, double start, int final)
{
    if (!g_progress) return;
    double t = now_sec();
    if (!final && t - g_prog_last < 0.1) return;
    g_prog_last = t;

    double frac = total ? (double)done / (double)total : 1.0;
    if (frac > 1.0) frac = 1.0;
    char bar[31], a[32], b[32];
    int fill = (int)(frac * 30.0);
    for (int i = 0; i < 30; i++) bar[i] = i < fill ? '#' : '-';
    bar[30] = 0;
    double el = t - start;
    printf("\r  %-8s [%s] %5.1f%%  %s / %s  %5.0f MiB/s ", label, bar, frac * 100.0,
           fmt_size((double)done, a, sizeof a), fmt_size((double)total, b, sizeof b),
           el > 0 ? (double)done / 1048576.0 / el : 0.0);
    g_prog_shown = 1;
    if (final) { printf("\n"); g_prog_shown = 0; }
    fflush(stdout);
}

/* ---------- password + key derivation ----------------------------------- */

static int password_from_env(void)
{
    const wchar_t *env = _wgetenv(L"AES256_PASSWORD");
    return env && *env;
}

static ULONG to_utf8(const wchar_t *w, size_t n, char *out, size_t cap)
{
    int len = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, out, (int)cap, NULL, NULL);
    return len > 0 ? (ULONG)len : 0;
}

/* Hidden console prompt. Returns UTF-8 length, or 0 if cancelled / empty. */
static ULONG prompt_password(const char *prompt, char *out, size_t cap)
{
    wchar_t w[MAX_PW];
    size_t n = 0;
    printf("%s", prompt);
    fflush(stdout);
    for (;;) {
        wint_t c = _getwch();
        if (c == WEOF) { n = 0; break; }
        if (c == L'\r' || c == L'\n') break;
        if (c == 3 || c == 27) { n = 0; break; }               /* Ctrl+C, Esc */
        if (c == 8) { if (n) n--; continue; }                  /* Backspace */
        if (c == 0 || c == 0xE0) { _getwch(); continue; }      /* arrow / F keys */
        if (n < MAX_PW - 1) w[n++] = (wchar_t)c;
    }
    printf("\n");
    ULONG len = n ? to_utf8(w, n, out, cap) : 0;
    SecureZeroMemory(w, sizeof w);
    return len;
}

/* Get the password from AES256_PASSWORD or the console (asked twice if confirm).
 * Returns its UTF-8 length, or 0 (with a message printed) if there is none. */
static ULONG get_password(int confirm, char *out, size_t cap)
{
    if (password_from_env()) {
        const wchar_t *env = _wgetenv(L"AES256_PASSWORD");
        ULONG len = to_utf8(env, wcslen(env), out, cap);
        if (len) printf("%s  (using password from AES256_PASSWORD)%s\n", C_DIM, C_RESET);
        return len;
    }
    ULONG len = prompt_password("  Password: ", out, cap);
    if (!len) { printf("  %sNo password entered - cancelled.%s\n", C_RED, C_RESET); return 0; }
    if (confirm) {
        char again[PW_CAP];
        ULONG len2 = prompt_password("  Confirm password: ", again, sizeof again);
        int same = (len == len2 && memcmp(out, again, len) == 0);
        SecureZeroMemory(again, sizeof again);
        if (!same) {
            SecureZeroMemory(out, cap);
            printf("  %sPasswords do not match - cancelled.%s\n", C_RED, C_RESET);
            return 0;
        }
    }
    return len;
}

static void derive_key(const char *pw, ULONG pwlen, const uint8_t salt[SALT_LEN],
                       uint32_t iters, uint8_t key[KEY_LEN])
{
    BCRYPT_ALG_HANDLE prf;
    check(BCryptOpenAlgorithmProvider(&prf, BCRYPT_SHA256_ALGORITHM, NULL,
                                      BCRYPT_ALG_HANDLE_HMAC_FLAG), "open HMAC-SHA256");
    NTSTATUS s = BCryptDeriveKeyPBKDF2(prf, (PUCHAR)pw, pwlen, (PUCHAR)salt, SALT_LEN,
                                       iters, key, KEY_LEN, 0);
    BCryptCloseAlgorithmProvider(prf, 0);
    check(s, "PBKDF2");
}

/* Load a 256-bit key into an AES-GCM key handle (kept in g_job). */
static void load_gcm_key(const uint8_t key[KEY_LEN])
{
    check(BCryptOpenAlgorithmProvider(&g_job.alg, BCRYPT_AES_ALGORITHM, NULL, 0), "open AES");
    check(BCryptSetProperty(g_job.alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM,
                            sizeof(BCRYPT_CHAIN_MODE_GCM), 0), "set GCM mode");
    check(BCryptGenerateSymmetricKey(g_job.alg, &g_job.key, NULL, 0, (PUCHAR)key, KEY_LEN, 0),
          "create AES-256 key");
}

static void alloc_buffers(size_t len1, size_t len2)
{
    g_job.buf1 = malloc(len1); g_job.buf1_len = len1;
    g_job.buf2 = malloc(len2); g_job.buf2_len = len2;
    if (!g_job.buf1 || !g_job.buf2) die("out of memory");
}

/* ---------- encrypt / decrypt ------------------------------------------- */

typedef struct {
    uint64_t bytes;      /* plaintext bytes processed */
    uint32_t iters;      /* PBKDF2 iterations used */
    double   kdf_sec;    /* time spent deriving the key */
    double   aes_sec;    /* time spent inside AES-GCM only */
    double   total_sec;  /* everything after key derivation, incl. disk I/O */
} stats_t;

static void encrypt_stream(const char *pw, ULONG pwlen, uint64_t in_size, stats_t *st)
{
    uint8_t header[HEADER_LEN], salt[SALT_LEN], prefix[PREFIX_LEN];
    uint8_t key[KEY_LEN], nonce[NONCE_LEN], tag[TAG_LEN];
    const uint32_t chunk = DEFAULT_CHUNK, iters = DEFAULT_ITERS;

    random_bytes(salt, SALT_LEN);
    random_bytes(prefix, PREFIX_LEN);
    memcpy(header, MAGIC, MAGIC_LEN);
    put_u32le(header + 8, chunk);
    put_u32le(header + 12, iters);
    memcpy(header + 16, salt, SALT_LEN);
    memcpy(header + 32, prefix, PREFIX_LEN);

    double t0 = now_sec();
    derive_key(pw, pwlen, salt, iters, key);
    st->kdf_sec = now_sec() - t0;
    st->iters = iters;
    load_gcm_key(key);
    SecureZeroMemory(key, sizeof key);

    alloc_buffers(chunk, chunk);
    uint8_t *pt = g_job.buf1, *ct = g_job.buf2;

    t0 = now_sec();
    write_all(g_job.out, header, HEADER_LEN);
    for (uint32_t counter = 0;; counter++) {
        size_t n = read_full(g_job.in, pt, chunk);
        int last = (n < chunk) || at_eof(g_job.in);
        make_nonce(nonce, prefix, counter, last);

        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
        BCRYPT_INIT_AUTH_MODE_INFO(info);
        info.pbNonce = nonce;     info.cbNonce = NONCE_LEN;
        info.pbAuthData = header; info.cbAuthData = HEADER_LEN;
        info.pbTag = tag;         info.cbTag = TAG_LEN;

        ULONG outlen = 0;
        double a = now_sec();
        check(BCryptEncrypt(g_job.key, pt, (ULONG)n, &info, NULL, 0, ct, (ULONG)n, &outlen, 0),
              "AES-GCM encrypt");
        st->aes_sec += now_sec() - a;

        write_all(g_job.out, ct, n);
        write_all(g_job.out, tag, TAG_LEN);
        st->bytes += n;
        progress("encrypt", st->bytes, in_size, t0, 0);
        if (last) break;
        if (counter == UINT32_MAX) die("file too large for this format");
    }
    progress("encrypt", st->bytes, in_size, t0, 1);
    st->total_sec = now_sec() - t0;
}

static void decrypt_stream(const char *pw, ULONG pwlen, uint64_t in_size, stats_t *st)
{
    uint8_t header[HEADER_LEN], key[KEY_LEN], nonce[NONCE_LEN];

    if (read_full(g_job.in, header, HEADER_LEN) != HEADER_LEN ||
        memcmp(header, MAGIC, MAGIC_LEN) != 0)
        die("this is not a file made by aes256 (wrong file chosen?)");
    uint32_t chunk = get_u32le(header + 8);
    uint32_t iters = get_u32le(header + 12);
    const uint8_t *salt = header + 16, *prefix = header + 32;
    if (chunk < MIN_CHUNK || chunk > MAX_CHUNK || iters == 0 || iters > MAX_ITERS)
        die("corrupted header");

    double t0 = now_sec();
    derive_key(pw, pwlen, salt, iters, key);
    st->kdf_sec = now_sec() - t0;
    st->iters = iters;
    load_gcm_key(key);
    SecureZeroMemory(key, sizeof key);

    size_t block = (size_t)chunk + TAG_LEN;
    alloc_buffers(block, chunk);
    uint8_t *ct = g_job.buf1, *pt = g_job.buf2;
    uint64_t in_done = HEADER_LEN;

    t0 = now_sec();
    for (uint32_t counter = 0;; counter++) {
        size_t n = read_full(g_job.in, ct, block);
        if (n < TAG_LEN) die("file is truncated or corrupted");
        int last = (n < block) || at_eof(g_job.in);
        size_t clen = n - TAG_LEN;
        make_nonce(nonce, prefix, counter, last);

        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
        BCRYPT_INIT_AUTH_MODE_INFO(info);
        info.pbNonce = nonce;     info.cbNonce = NONCE_LEN;
        info.pbAuthData = header; info.cbAuthData = HEADER_LEN;
        info.pbTag = ct + clen;   info.cbTag = TAG_LEN;

        ULONG outlen = 0;
        double a = now_sec();
        NTSTATUS s = BCryptDecrypt(g_job.key, ct, (ULONG)clen, &info, NULL, 0,
                                   pt, (ULONG)clen, &outlen, 0);
        st->aes_sec += now_sec() - a;
        if (s == STATUS_AUTH_TAG_MISMATCH_) {
            if (counter == 0) die("wrong password, or the file is corrupted");
            die("file is corrupted or tampered with (chunk %lu failed authentication)",
                (unsigned long)counter);
        }
        check(s, "AES-GCM decrypt");

        write_all(g_job.out, pt, clen);
        st->bytes += clen;
        in_done += n;
        progress("decrypt", in_done, in_size, t0, 0);
        if (last) break;
        if (counter == UINT32_MAX) die("file is corrupted");
    }
    progress("decrypt", in_done, in_size, t0, 1);
    st->total_sec = now_sec() - t0;
}

/* Encrypt (enc=1) or decrypt (enc=0) in_path into out_path.
 * Returns 1 on success, 0 on failure with the reason in g_err. */
static int run_job(int enc, const wchar_t *in_path, const wchar_t *out_path,
                   const char *pw, ULONG pwlen, stats_t *st)
{
    memset(st, 0, sizeof *st);
    memset(&g_job, 0, sizeof g_job);
    g_prog_shown = 0;
    if (setjmp(g_jmp)) {
        if (g_prog_shown) { printf("\n"); g_prog_shown = 0; }
        job_cleanup(1);
        return 0;
    }
    g_in_job = 1;

    g_job.in = _wfopen(in_path, L"rb");
    if (!g_job.in) die("cannot open %ls: %s", in_path, strerror(errno));
    uint64_t in_size = (uint64_t)_filelengthi64(_fileno(g_job.in));

    size_t tlen = wcslen(out_path) + 6;
    g_job.tmp_path = malloc(tlen * sizeof(wchar_t));
    if (!g_job.tmp_path) die("out of memory");
    swprintf(g_job.tmp_path, tlen, L"%ls.part", out_path);
    g_job.out = _wfopen(g_job.tmp_path, L"wb");
    if (!g_job.out) die("cannot create %ls: %s", out_path, strerror(errno));

    if (enc) encrypt_stream(pw, pwlen, in_size, st);
    else     decrypt_stream(pw, pwlen, in_size, st);

    fclose(g_job.in);
    g_job.in = NULL;
    int close_err = fclose(g_job.out);
    g_job.out = NULL;
    if (close_err) die("write error on output file (disk full?)");
    if (!MoveFileExW(g_job.tmp_path, out_path, MOVEFILE_REPLACE_EXISTING))
        die("could not rename the output file (Windows error %lu)", GetLastError());
    free(g_job.tmp_path);
    g_job.tmp_path = NULL;

    g_in_job = 0;
    job_cleanup(0);
    return 1;
}

/* SHA-256 of a file. Returns 1 on success, 0 on failure (reason in g_err). */
static int sha256_file(const wchar_t *path, uint8_t digest[32], double *secs)
{
    memset(&g_job, 0, sizeof g_job);
    g_prog_shown = 0;
    if (setjmp(g_jmp)) {
        if (g_prog_shown) { printf("\n"); g_prog_shown = 0; }
        job_cleanup(1);
        return 0;
    }
    g_in_job = 1;

    g_job.in = _wfopen(path, L"rb");
    if (!g_job.in) die("cannot open %ls: %s", path, strerror(errno));
    uint64_t size = (uint64_t)_filelengthi64(_fileno(g_job.in)), done = 0;
    check(BCryptOpenAlgorithmProvider(&g_job.hash_alg, BCRYPT_SHA256_ALGORITHM, NULL, 0),
          "open SHA-256");
    check(BCryptCreateHash(g_job.hash_alg, &g_job.hash, NULL, 0, NULL, 0, 0), "create hash");
    alloc_buffers(DEFAULT_CHUNK, 1);

    double t0 = now_sec();
    for (;;) {
        size_t n = read_full(g_job.in, g_job.buf1, g_job.buf1_len);
        if (n) check(BCryptHashData(g_job.hash, g_job.buf1, (ULONG)n, 0), "hash data");
        done += n;
        progress("sha-256", done, size, t0, 0);
        if (n < g_job.buf1_len) break;
    }
    progress("sha-256", done, size, t0, 1);
    check(BCryptFinishHash(g_job.hash, digest, 32, 0), "finish hash");
    *secs = now_sec() - t0;

    g_in_job = 0;
    job_cleanup(0);
    return 1;
}

/* ---------- output helpers ---------------------------------------------- */

static void print_ok(const char *msg)   { printf("  %s[ OK ]%s %s\n", C_GREEN, C_RESET, msg); }
static void print_fail(const char *msg) { printf("  %s[FAIL]%s %s\n", C_RED, C_RESET, msg); }

static void print_stats(int enc, const stats_t *st)
{
    char sz[32], line[160];
    double mib = (double)st->bytes / 1048576.0;
    snprintf(line, sizeof line, "%s %s in %.2f s", enc ? "Encrypted" : "Decrypted",
             fmt_size((double)st->bytes, sz, sizeof sz), st->total_sec);
    print_ok(line);
    printf("         key derivation (PBKDF2, %u iterations): %.2f s\n", st->iters, st->kdf_sec);
    if (st->total_sec > 0)
        printf("         speed including disk read/write:       %.0f MiB/s\n", mib / st->total_sec);
    if (st->aes_sec > 0)
        printf("         speed of AES-256-GCM alone:            %.0f MiB/s\n", mib / st->aes_sec);
}

static void hex(const uint8_t *d, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

/* ---------- interactive menu -------------------------------------------- */

/* Read one line (console or pipe) into buf, trimmed. Returns 0 on end of input. */
static int read_line(wchar_t *buf, size_t cap)
{
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;
    fflush(stdout);
    if (GetConsoleMode(h, &mode)) {
        DWORD got = 0;
        if (!ReadConsoleW(h, buf, (DWORD)(cap - 1), &got, NULL) || got == 0) return 0;
        buf[got] = 0;
    } else {
        static char tmp[PATH_CAP * 3];
        if (!fgets(tmp, sizeof tmp, stdin)) return 0;
        if (!MultiByteToWideChar(CP_UTF8, 0, tmp, -1, buf, (int)cap)) return 0;
    }
    size_t n = wcslen(buf);
    while (n && (buf[n - 1] == L'\r' || buf[n - 1] == L'\n' || buf[n - 1] == L' ' || buf[n - 1] == L'\t'))
        buf[--n] = 0;
    size_t s = 0;
    while (buf[s] == L' ' || buf[s] == L'\t') s++;
    if (s) memmove(buf, buf + s, (n - s + 1) * sizeof(wchar_t));
    return 1;
}

/* Paths dragged into a terminal often arrive wrapped in quotes: remove them. */
static void strip_quotes(wchar_t *p)
{
    size_t n = wcslen(p);
    if (n >= 2 && (p[0] == L'"' || p[0] == L'\'') && p[n - 1] == p[0]) {
        memmove(p, p + 1, (n - 2) * sizeof(wchar_t));
        p[n - 2] = 0;
    }
}

static int is_file(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static uint64_t file_size(const wchar_t *p)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &d)) return 0;
    return ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}

static int same_path(const wchar_t *a, const wchar_t *b)
{
    wchar_t fa[PATH_CAP], fb[PATH_CAP];
    return _wfullpath(fa, a, PATH_CAP) && _wfullpath(fb, b, PATH_CAP) && _wcsicmp(fa, fb) == 0;
}

static int ask_yes_no(const char *q)
{
    wchar_t b[16];
    printf("  %s (y/N): ", q);
    if (!read_line(b, 16)) return 0;
    return b[0] == L'y' || b[0] == L'Y';
}

static void pause_enter(void)
{
    wchar_t b[16];
    printf("\n  %sPress Enter to return to the menu...%s", C_DIM, C_RESET);
    read_line(b, 16);
}

static void section(const char *title)
{
    if (g_color) printf("\x1b[2J\x1b[H");
    printf("\n  %s%s== %s ==%s\n\n", C_BOLD, C_CYAN, title, C_RESET);
}

/* Ask for an existing file. Returns 0 if the user left it empty or it is not a file. */
static int ask_input_file(const char *prompt, wchar_t *path)
{
    char sz[32];
    printf("  %s\n  %s(tip: drag and drop the file into this window, then press Enter)%s\n  > ",
           prompt, C_DIM, C_RESET);
    if (!read_line(path, PATH_CAP)) return 0;
    strip_quotes(path);
    if (!path[0]) { printf("  Cancelled.\n"); return 0; }
    if (!is_file(path)) { print_fail("That file does not exist."); return 0; }
    printf("  %sSize: %s%s\n\n", C_DIM, fmt_size((double)file_size(path), sz, sizeof sz), C_RESET);
    return 1;
}

/* Ask where to save, with a default. Returns 0 if cancelled. */
static int ask_output_file(const wchar_t *in, const wchar_t *def, wchar_t *out)
{
    printf("  Save as (press Enter for the default):\n  %s%ls%s\n  > ", C_DIM, def, C_RESET);
    if (!read_line(out, PATH_CAP)) return 0;
    strip_quotes(out);
    if (!out[0]) wcscpy(out, def);
    if (same_path(in, out)) { print_fail("The output must be a different file from the input."); return 0; }
    if (is_file(out) && !ask_yes_no("That file already exists. Overwrite it?")) {
        printf("  Cancelled.\n");
        return 0;
    }
    printf("\n");
    return 1;
}

/* big.txt.enc -> big.decrypted.txt ;  other -> other.decrypted */
static void default_decrypt_name(const wchar_t *in, wchar_t *out)
{
    wchar_t base[PATH_CAP];
    wcscpy(base, in);
    size_t n = wcslen(base);
    if (n > 4 && _wcsicmp(base + n - 4, L".enc") == 0) {
        base[n - 4] = 0;
        wchar_t *slash = wcsrchr(base, L'\\'), *fslash = wcsrchr(base, L'/');
        if (fslash > slash) slash = fslash;
        wchar_t *dot = wcsrchr(base, L'.');
        if (dot && (!slash || dot > slash + 1)) {
            *dot = 0;
            swprintf(out, PATH_CAP, L"%ls.decrypted.%ls", base, dot + 1);
            return;
        }
    }
    swprintf(out, PATH_CAP, L"%ls.decrypted", base);
}

static void menu_encrypt(void)
{
    wchar_t in[PATH_CAP], out[PATH_CAP], def[PATH_CAP];
    char pw[PW_CAP];
    stats_t st;

    section("Encrypt a file");
    if (!ask_input_file("Which file do you want to encrypt?", in)) return;
    swprintf(def, PATH_CAP, L"%ls.enc", in);
    if (!ask_output_file(in, def, out)) return;
    ULONG pwlen = get_password(1, pw, sizeof pw);
    if (!pwlen) return;
    printf("\n");
    int ok = run_job(1, in, out, pw, pwlen, &st);
    SecureZeroMemory(pw, sizeof pw);
    if (!ok) { print_fail(g_err); return; }
    print_stats(1, &st);
    printf("\n  Saved to: %ls\n", out);
}

static void menu_decrypt(void)
{
    wchar_t in[PATH_CAP], out[PATH_CAP], def[PATH_CAP];
    char pw[PW_CAP];
    stats_t st;

    section("Decrypt a file");
    if (!ask_input_file("Which file do you want to decrypt? (usually ends in .enc)", in)) return;
    default_decrypt_name(in, def);
    if (!ask_output_file(in, def, out)) return;
    ULONG pwlen = get_password(0, pw, sizeof pw);
    if (!pwlen) return;
    printf("\n");
    int ok = run_job(0, in, out, pw, pwlen, &st);
    SecureZeroMemory(pw, sizeof pw);
    if (!ok) { print_fail(g_err); return; }
    print_stats(0, &st);
    printf("\n  Saved to: %ls\n", out);
}

/* Flip one bit of a file in place (used to simulate tampering). */
static int flip_bit(const wchar_t *path, int64_t offset)
{
    FILE *f = _wfopen(path, L"r+b");
    if (!f) return 0;
    int ok = 0;
    if (_fseeki64(f, offset, SEEK_SET) == 0) {
        int c = fgetc(f);
        if (c != EOF && _fseeki64(f, offset, SEEK_SET) == 0 && fputc(c ^ 0x01, f) != EOF) ok = 1;
    }
    return fclose(f) == 0 && ok;
}

static void menu_test(void)
{
    wchar_t in[PATH_CAP], enc_path[PATH_CAP], dec_path[PATH_CAP], dir[PATH_CAP];
    char pw[PW_CAP], sz[32], sz2[32], line[256];
    uint8_t h1[32], h2[32];
    char x1[65], x2[65];
    double hs1 = 0, hs2 = 0;
    stats_t se, sd, tmp;
    int passed = 0, total = 0;

    section("Test a file: encrypt -> decrypt -> verify");
    printf("  This encrypts a copy of your file, decrypts it again, checks the result\n"
           "  is identical, and checks that a wrong password and a tampered file are\n"
           "  rejected. Your original file is only read, never changed. The temporary\n"
           "  files are made next to it and deleted at the end.\n\n");
    if (!ask_input_file("Which file do you want to test with?", in)) return;

    uint64_t size = file_size(in);
    uint64_t need = 2 * size + (64u << 20);
    if (_wfullpath(dir, in, PATH_CAP)) {
        wchar_t *slash = wcsrchr(dir, L'\\');
        ULARGE_INTEGER avail;
        if (slash) slash[1] = 0;
        if (GetDiskFreeSpaceExW(dir, &avail, NULL, NULL) && avail.QuadPart < need) {
            snprintf(line, sizeof line, "Not enough disk space: the test needs about %s free, %s is available.",
                     fmt_size((double)need, sz, sizeof sz), fmt_size((double)avail.QuadPart, sz2, sizeof sz2));
            print_fail(line);
            return;
        }
    }

    ULONG pwlen = get_password(0, pw, sizeof pw);
    if (!pwlen) return;
    swprintf(enc_path, PATH_CAP, L"%ls.aes256test.enc", in);
    swprintf(dec_path, PATH_CAP, L"%ls.aes256test.out", in);

    printf("\n  %sStep 1/5  Encrypt%s\n", C_BOLD, C_RESET);
    total++;
    if (!run_job(1, in, enc_path, pw, pwlen, &se)) { print_fail(g_err); goto done; }
    print_stats(1, &se);
    passed++;

    printf("\n  %sStep 2/5  Decrypt%s\n", C_BOLD, C_RESET);
    total++;
    if (!run_job(0, enc_path, dec_path, pw, pwlen, &sd)) { print_fail(g_err); goto done; }
    print_stats(0, &sd);
    passed++;

    printf("\n  %sStep 3/5  Compare the decrypted file with the original (SHA-256)%s\n", C_BOLD, C_RESET);
    total++;
    if (!sha256_file(in, h1, &hs1) || !sha256_file(dec_path, h2, &hs2)) { print_fail(g_err); goto done; }
    hex(h1, 32, x1);
    hex(h2, 32, x2);
    printf("         original:  %s\n         decrypted: %s\n", x1, x2);
    if (memcmp(h1, h2, 32) == 0 && file_size(in) == file_size(dec_path)) {
        print_ok("The decrypted file is identical to the original.");
        passed++;
    } else {
        print_fail("The decrypted file is DIFFERENT from the original!");
    }

    printf("\n  %sStep 4/5  Try to decrypt with a wrong password%s\n", C_BOLD, C_RESET);
    total++;
    {
        char bad[PW_CAP + 1];
        memcpy(bad, pw, pwlen);
        bad[pwlen] = '!';
        int ok = run_job(0, enc_path, dec_path, bad, pwlen + 1, &tmp);
        SecureZeroMemory(bad, sizeof bad);
        if (!ok && strstr(g_err, "wrong password")) {
            snprintf(line, sizeof line, "Rejected as expected: \"%s\"", g_err);
            print_ok(line);
            passed++;
        } else {
            print_fail(ok ? "A wrong password was accepted!" : g_err);
        }
    }

    printf("\n  %sStep 5/5  Change one bit of the encrypted file, then decrypt%s\n", C_BOLD, C_RESET);
    total++;
    if (!flip_bit(enc_path, HEADER_LEN)) {
        print_fail("Could not modify the test file.");
    } else {
        int ok = run_job(0, enc_path, dec_path, pw, pwlen, &tmp);
        if (!ok) {
            snprintf(line, sizeof line, "Rejected as expected: \"%s\"", g_err);
            print_ok(line);
            passed++;
        } else {
            print_fail("A tampered file was accepted!");
        }
    }

done:
    SecureZeroMemory(pw, sizeof pw);
    _wremove(enc_path);
    _wremove(dec_path);
    printf("\n  %sResult: %d of %d checks passed%s  %s(temporary files deleted)%s\n",
           passed == total && total == 5 ? C_GREEN : C_RED, passed, 5, C_RESET, C_DIM, C_RESET);
}

static void menu_about(void)
{
    section("How it works");
    printf(
        "  Cipher    AES-256 in GCM mode: encrypts the data AND detects any change to it.\n"
        "  Key       Your password is stretched into a 256-bit key with PBKDF2-SHA256\n"
        "            (600,000 rounds, random salt), so guessing passwords is slow.\n"
        "  Chunks    The file is processed 4 MiB at a time, so memory use stays small\n"
        "            even for huge files. Every chunk has its own 16-byte check tag.\n"
        "  Nonce     Each chunk uses a unique number (random prefix + chunk counter +\n"
        "            last-chunk flag), so chunks cannot be reordered, removed or added.\n"
        "  Safety    Output is written to <name>.part and only renamed when everything\n"
        "            succeeded, so a wrong password never leaves a broken file behind.\n"
        "  Speed     Uses Windows' built-in crypto (CNG), which uses the CPU's AES-NI\n"
        "            instructions. Big files are usually limited by disk speed.\n\n"
        "  Command line (for scripts):\n"
        "    aes256 enc <input> <output> [-f]\n"
        "    aes256 dec <input> <output> [-f]\n"
        "  Set AES256_PASSWORD to skip the password prompt.\n");
}

static int menu(void)
{
    wchar_t choice[16];
    for (;;) {
        if (g_color) printf("\x1b[2J\x1b[H");
        printf("\n  %s%s+------------------------------------------+%s\n", C_BOLD, C_CYAN, C_RESET);
        printf("  %s%s|      AES-256-GCM file encryption tool    |%s\n", C_BOLD, C_CYAN, C_RESET);
        printf("  %s%s+------------------------------------------+%s\n\n", C_BOLD, C_CYAN, C_RESET);
        printf("    1  Encrypt a file\n");
        printf("    2  Decrypt a file\n");
        printf("    3  Test a file  (encrypt -> decrypt -> verify)\n");
        printf("    4  How it works\n");
        printf("    0  Exit\n\n");
        printf("  Choose an option: ");
        if (!read_line(choice, 16)) return 0;
        switch (choice[0]) {
        case L'1': menu_encrypt(); break;
        case L'2': menu_decrypt(); break;
        case L'3': menu_test();    break;
        case L'4': menu_about();   break;
        case L'0': case L'q': case L'Q': return 0;
        default: continue;
        }
        pause_enter();
    }
}

/* ---------- main --------------------------------------------------------- */

static void usage(void)
{
    fprintf(stderr,
        "usage: aes256                             (interactive menu)\n"
        "       aes256 enc <input> <output> [-f]\n"
        "       aes256 dec <input> <output> [-f]\n"
        "  -f  overwrite <output> if it exists\n"
        "  Password is prompted for, or taken from the AES256_PASSWORD environment variable.\n");
    exit(2);
}

int wmain(int argc, wchar_t **argv)
{
    console_setup();
    if (argc == 1) return menu();

    int force = 0, np = 0;
    const wchar_t *pos[3];
    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"-f") == 0) force = 1;
        else if (np < 3) pos[np++] = argv[i];
        else usage();
    }
    if (np != 3) usage();

    int enc;
    if (wcscmp(pos[0], L"enc") == 0) enc = 1;
    else if (wcscmp(pos[0], L"dec") == 0) enc = 0;
    else usage();
    const wchar_t *in_path = pos[1], *out_path = pos[2];

    if (!is_file(in_path)) die("input file not found: %ls", in_path);
    if (same_path(in_path, out_path)) die("input and output must be different files");
    if (!force && _waccess(out_path, 0) == 0)
        die("output file already exists (use -f to overwrite)");

    char pw[PW_CAP];
    stats_t st;
    ULONG pwlen = get_password(enc, pw, sizeof pw);
    if (!pwlen) return 1;
    int ok = run_job(enc, in_path, out_path, pw, pwlen, &st);
    SecureZeroMemory(pw, sizeof pw);
    if (!ok) {
        fprintf(stderr, "error: %s\n", g_err);
        return 1;
    }
    print_stats(enc, &st);
    return 0;
}
