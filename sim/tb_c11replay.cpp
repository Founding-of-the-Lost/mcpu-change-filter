// C11 engine (fabric_engine.v, RTL as used in v37/v38) replaying a recorded UART campaign directly at the engine
// interface (valid/op/flags/args -> done/status/snapshot), comparing the 158-byte reply like mcpupcie replay does.
// The idle gap between commands is a parameter: 'gap N' fixed, or 'rand LO HI' (seeded), to test whether results
// depend on host timing. usage: Vtb FILE.jsonl MAXLINES gap N | rand LO HI SEED
#include "Vfabric_engine.h"
#include "verilated.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static Vfabric_engine *e;
static unsigned long long cyc = 0;
static void tick() { e->clk = 0; e->eval(); e->clk = 1; e->eval(); cyc++; }

static int hexfield(const char *line, const char *key, unsigned char *out, int max) {
    const char *p = strstr(line, key); if (!p) return -1; p += strlen(key); int n = 0;
    while (p[0] && p[1] && p[0] != '"' && n < max) { unsigned v; if (sscanf(p, "%2x", &v) != 1) return -1; out[n++] = v; p += 2; }
    return *p == '"' ? n : -1;
}
static unsigned crc16(const unsigned char *b, int n) {
    unsigned c = 0xffff;
    for (int i = 0; i < n; i++) { c ^= (unsigned)b[i] << 8; for (int k = 0; k < 8; k++) c = (c & 0x8000) ? ((c << 1) ^ 0x1021) & 0xffff : (c << 1) & 0xffff; }
    return c;
}
static unsigned rng = 1;
static unsigned xr() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);
    if (argc < 5) { printf("usage: %s FILE MAXLINES gap N | rand LO HI SEED\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "r"); if (!f) { printf("cannot open %s\n", argv[1]); return 2; }
    unsigned maxl = atoi(argv[2]); bool rnd = !strcmp(argv[3], "rand");
    unsigned lo = atoi(argv[4]), hi = rnd && argc > 5 ? atoi(argv[5]) : lo; if (rnd && argc > 6) rng = atoi(argv[6]) | 1;
    e = new Vfabric_engine; e->valid = 0; for (int i = 0; i < 20; i++) tick();
    static char line[8192]; unsigned n = 0, match = 0, mism = 0, skipped = 0;
    while (fgets(line, sizeof line, f) && n < maxl) {
        unsigned char q[64], r[256];
        int nq = hexfield(line, "\"request\":\"", q, 64), nr = hexfield(line, "\"response\":\"", r, 256);
        if (nq < 0 || nr < 0) continue;
        n++;
        if (nq != 24 || nr != 160) { printf("line %u malformed\n", n); return 1; }
        if (crc16(q + 2, 20) != (unsigned)(q[22] | q[23] << 8) || q[2] != 10) { skipped++; continue; }
        unsigned g = rnd ? lo + xr() % (hi - lo + 1) : lo;
        for (unsigned i = 0; i < g; i++) tick();                       // host think time between commands
        unsigned w = 0; while (!e->ready && w < 100000) { tick(); w++; }
        if (!e->ready) { printf("line %u: engine never ready\n", n); return 1; }
        e->op = q[3]; e->flags = q[5];
        for (int k = 0; k < 4; k++) e->args[k] = q[6 + 4 * k] | q[7 + 4 * k] << 8 | q[8 + 4 * k] << 16 | (unsigned)q[9 + 4 * k] << 24;
        e->valid = 1; tick(); e->valid = 0;
        w = 0; while (!e->done && w < 5000000) { tick(); w++; }
        if (!e->done) { printf("line %u op %u: no done\n", n, q[3]); return 1; }
        unsigned char snap[160];
        for (int k = 0; k < 40; k++) { unsigned v = k < 39 ? e->snapshot[k] : (e->snapshot[39] & 0xffff); memcpy(snap + 4 * k, &v, 4); }
        snap[4] = q[4]; snap[5] = q[3]; snap[6] = e->status;
        if (memcmp(snap, r, 158)) {
            int b = 0; while (snap[b] == r[b]) b++;
            if (++mism <= 8) printf("line %u op %u: MISMATCH first byte %d sim %02x uart %02x\n", n, q[3], b, snap[b], r[b]);
        } else match++;
    }
    printf("%s gap=%s %u..%u: commands %u identical %u mismatched %u skipped %u cycles %llu\n",
           argv[1], argv[3], lo, hi, n, match, mism, skipped, cyc);
    printf("RESULT: %s\n", mism ? "FAIL" : "PASS");
    delete e; return mism ? 1 : 0;
}
