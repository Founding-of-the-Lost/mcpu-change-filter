/* mcpupcie.exe - Windows user-mode client for mcpubar.sys.
 *   mcpupcie info            identity, ABI, state, BAR address
 *   mcpupcie query [N]       run C11 query (opcode 0) N times, verify, time it
 *   mcpupcie read OFF [N]    raw 32-bit register dump
 * Same mailbox protocol as pcie-bringup-v1/host (MCP1 ABI 1, MCN8/ABI10 snapshot).
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FILE_DEVICE_MCPU 0x8337
#define IOCTL_MCPU_READ32  CTL_CODE(FILE_DEVICE_MCPU, 0x800, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_MCPU_WRITE32 CTL_CODE(FILE_DEVICE_MCPU, 0x801, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_MCPU_INFO    CTL_CODE(FILE_DEVICE_MCPU, 0x802, METHOD_BUFFERED, FILE_READ_DATA)

typedef struct { unsigned long long PhysBase; unsigned long Length; unsigned long Mapped; } MCPU_INFO;

static HANDLE h;
/* v30 hardware presents each 32-bit BAR word with its bytes reversed (LitePCIe PHY "big" vs endpoint
 * "little" endianness). Detected from the magic word; when set, every word is swapped in both directions. */
static int swapw;
static unsigned bswap(unsigned v) { return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24); }

static void die(const char *m) { fprintf(stderr, "ERROR: %s (win32 %lu)\n", m, GetLastError()); exit(1); }

static int rd(unsigned off, unsigned n, unsigned *out)
{
    unsigned req[2] = { off, n }; DWORD got = 0;
    unsigned buf[1024];
    if (n > 1024) return 0;
    memcpy(buf, req, sizeof req);
    if (!DeviceIoControl(h, IOCTL_MCPU_READ32, buf, sizeof req, buf, n * 4, &got, NULL) || got != n * 4) return 0;
    if (swapw) for (unsigned i = 0; i < n; i++) buf[i] = bswap(buf[i]);
    memcpy(out, buf, n * 4);
    return 1;
}
static unsigned r32(unsigned off) { unsigned v; if (!rd(off, 1, &v)) die("read32"); return v; }
static void w32(unsigned off, unsigned v)
{
    unsigned req[3] = { off, 1, swapw ? bswap(v) : v }; DWORD got = 0;
    if (!DeviceIoControl(h, IOCTL_MCPU_WRITE32, req, sizeof req, NULL, 0, &got, NULL)) die("write32");
}
static void wN(unsigned off, unsigned n, const unsigned *v)
{
    unsigned buf[2 + 8]; DWORD got = 0;
    buf[0] = off; buf[1] = n; memcpy(buf + 2, v, n * 4);
    if (swapw) for (unsigned i = 0; i < n; i++) buf[2 + i] = bswap(buf[2 + i]);
    if (!DeviceIoControl(h, IOCTL_MCPU_WRITE32, buf, 8 + n * 4, NULL, 0, &got, NULL)) die("writeN");
}

/* returns 0 ok; fills snapshot[158] and status */
static int mailbox(unsigned seq, unsigned op, unsigned flags, const unsigned args[4],
                   unsigned char snap[158], unsigned *status, unsigned polls)
{
    unsigned st = r32(8);
    for (unsigned w = 0; ((st & 3) || !(st & 4)) && w < 1000000; w++) st = r32(8);
    if ((st & 3) || !(st & 4)) return 1;                 /* busy / pending / not ready */
    unsigned stage[5] = { op | (flags << 8), args[0], args[1], args[2], args[3] };
    wN(0x20, 5, stage);
    r32(8);                                               /* flush posted writes before doorbell */
    w32(0x34, seq);
    for (unsigned p = 0; p < polls; p++) {
        if (!(r32(8) & 2)) continue;
        if (r32(0x0c) != seq) return 2;
        *status = r32(0x10) & 0xff;
        unsigned words[40];
        if (!rd(0x100, 40, words)) die("snapshot");
        memcpy(snap, words, 158);
        if (memcmp(snap, "MCN8", 4) || snap[7] != 10) return 3;
        w32(0x38, seq);
        if (r32(8) & 2) return 4;
        return 0;
    }
    return 5;                                             /* timeout: never resubmitted */
}

static unsigned crc16(const unsigned char *b, int n)
{
    unsigned c = 0xffff;
    for (int i = 0; i < n; i++) {
        c ^= (unsigned)b[i] << 8;
        for (int k = 0; k < 8; k++) c = (c & 0x8000) ? ((c << 1) ^ 0x1021) & 0xffff : (c << 1) & 0xffff;
    }
    return c;
}
static int hexfield(const char *line, const char *key, unsigned char *out, int max)
{
    const char *p = strstr(line, key);
    if (!p) return -1;
    p += strlen(key);
    int n = 0;
    while (p[0] && p[1] && p[0] != '"' && n < max) {
        unsigned v; if (sscanf(p, "%2x", &v) != 1) return -1;
        out[n++] = (unsigned char)v; p += 2;
    }
    return *p == '"' ? n : -1;
}
static double jsonnum(const char *line, const char *key)
{
    const char *p = strstr(line, key);
    return p ? atof(p + strlen(key)) : 0;
}

/* Replay a UART-recorded campaign (jsonl: request frame, 160-byte UART reply) through the
 * PCIe mailbox. The UART reply is the engine snapshot with bytes 4..6 = seq, op, status and a
 * CRC16 trailer; we rebuild that from the mailbox result and compare all 158 bytes. Frames
 * rejected by the UART framing layer (bad CRC / version) never reach the engine and have no
 * mailbox equivalent: they are reported and skipped. */
static int replay(const char *path, const char *outpath)
{
    FILE *f = fopen(path, "r");
    if (!f) { printf("cannot open %s\n", path); return 1; }
    FILE *o = outpath ? fopen(outpath, "w") : NULL;
    static char line[8192];
    unsigned n = 0, match = 0, skipped = 0, mism = 0;
    double pcie_us = 0, uart_s = 0, best = 1e9, worst = 0;
    LARGE_INTEGER fq, t0, t1; QueryPerformanceFrequency(&fq);
    while (fgets(line, sizeof line, f)) {
        unsigned char q[64], r[256], snap[158];
        int nq = hexfield(line, "\"request\":\"", q, 64), nr = hexfield(line, "\"response\":\"", r, 256);
        if (nq < 0 || nr < 0) continue;
        n++;
        if (nq != 24 || nr != 160 || q[0] != 0xa5 || q[1] != 0x5a) { printf("line %u malformed\n", n); return 1; }
        if (crc16(q + 2, 20) != (unsigned)(q[22] | q[23] << 8) || q[2] != 10) {
            skipped++; printf("line %u: UART framing-layer test (status %u) - not applicable to mailbox, skipped\n", n, r[6]);
            continue;
        }
        unsigned op = q[3], seq = q[4], flags = q[5], args[4], status = 0;
        memcpy(args, q + 6, 16);
        QueryPerformanceCounter(&t0);
        int rc = mailbox(seq, op, flags, args, snap, &status, 50000000);
        QueryPerformanceCounter(&t1);
        if (rc) { printf("line %u op %u: mailbox failed rc=%d - stopping\n", n, op, rc); return 1; }
        double us = (double)(t1.QuadPart - t0.QuadPart) * 1e6 / fq.QuadPart;
        pcie_us += us; if (us < best) best = us; if (us > worst) worst = us;
        uart_s += jsonnum(line, "\"wall_seconds\":");
        snap[4] = (unsigned char)seq; snap[5] = (unsigned char)op; snap[6] = (unsigned char)status;
        if (memcmp(snap, r, 158)) {
            int b = 0; while (snap[b] == r[b]) b++;
            mism++;
            if (mism <= 20) printf("line %u op %u: MISMATCH first byte %d pcie %02x uart %02x\n", n, op, b, snap[b], r[b]);
        } else match++;
        if (o) {
            fprintf(o, "{\"line\":%u,\"op\":%u,\"us\":%.2f,\"match\":%s,\"reply\":\"", n, op, us, memcmp(snap, r, 158) ? "false" : "true");
            for (int i = 0; i < 158; i++) fprintf(o, "%02x", snap[i]);
            fprintf(o, "\"}\n");
        }
    }
    fclose(f); if (o) fclose(o);
    unsigned run = match + mism;
    printf("%s\n  commands %u  byte-identical %u  mismatched %u  skipped(UART-framing) %u\n", path, n, match, mism, skipped);
    if (run) printf("  PCIe: total %.3f s, mean %.1f us, best %.1f us, worst %.1f us per command\n"
                    "  UART (recorded): total %.3f s, mean %.1f us  ->  %.0fx faster end to end\n",
                    pcie_us / 1e6, pcie_us / run, best, worst, uart_s, uart_s * 1e6 / run, uart_s * 1e6 / pcie_us);
    return mism ? 3 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: mcpupcie info | query [N] | read OFF [N] | replay FILE.jsonl [OUT.jsonl]\n"); return 2; }
    h = CreateFileW(L"\\\\.\\McpuBar0", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) die("open \\\\.\\McpuBar0 (driver not installed/started?)");

    MCPU_INFO inf; DWORD got;
    if (!DeviceIoControl(h, IOCTL_MCPU_INFO, NULL, 0, &inf, sizeof inf, &got, NULL)) die("info");
    if (r32(0) == bswap(0x3150434d)) swapw = 1;
    unsigned magic = r32(0), abi = r32(4), state = r32(8);
    if (swapw) printf("note: BAR words are byte-reversed on this image; client swaps every 32-bit word\n");
    printf("BAR0 phys=0x%llx len=%lu  magic=0x%08x(%.4s) abi=%u state=0x%x\n",
           inf.PhysBase, inf.Length, magic, (char *)&magic, abi, state);
    if (magic != 0x3150434d || abi != 1) { printf("not an MCP1 ABI1 mailbox\n"); return 1; }

    if (!strcmp(argv[1], "info")) return 0;

    if (!strcmp(argv[1], "read")) {
        unsigned off = argc > 2 ? strtoul(argv[2], 0, 0) : 0, n = argc > 3 ? strtoul(argv[3], 0, 0) : 16;
        unsigned v[1024];
        if (!rd(off, n, v)) die("read");
        for (unsigned i = 0; i < n; i++) printf("%03x: %08x\n", off + i * 4, v[i]);
        return 0;
    }

    if (!strcmp(argv[1], "query")) {
        unsigned n = argc > 2 ? strtoul(argv[2], 0, 0) : 1;
        unsigned args[4] = { 0, 0, 0, 0 }, status = 0;
        unsigned char snap[158], first[158];
        LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f);
        unsigned seq0 = (unsigned)GetTickCount() | 1u;
        double best = 1e9, total = 0;
        for (unsigned i = 0; i < n; i++) {
            QueryPerformanceCounter(&t0);
            int rc = mailbox(seq0 + i, 0, 0, args, snap, &status, 1000000);
            QueryPerformanceCounter(&t1);
            if (rc) { printf("command %u failed rc=%d\n", i, rc); return 1; }
            if (status) { printf("command %u engine status %u\n", i, status); return 1; }
            if (i == 0) memcpy(first, snap, 158);
            else if (memcmp(first, snap, 158)) { printf("query %u snapshot changed\n", i); }
            double us = (double)(t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart;
            total += us; if (us < best) best = us;
        }
        printf("query OK x%u: mean %.1f us, best %.1f us per full command+158-byte reply\n", n, total / n, best);
        printf("snapshot: ");
        for (int i = 0; i < 32; i++) printf("%02x", snap[i]);
        printf("...\n");
        return 0;
    }
    if (!strcmp(argv[1], "replay") && argc > 2) return replay(argv[2], argc > 3 ? argv[3] : NULL);
    printf("unknown command\n");
    return 2;
}
