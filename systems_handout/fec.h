/* fec.h — systematic Reed-Solomon erasure code over GF(2^8), header-only.
 *
 * Shared by sender.c and receiver.c. The sender ENCODES M parity frames from
 * each block of K data frames; the receiver DECODES to reconstruct up to M
 * lost data frames from any K survivors of the K+M packets.
 *
 * Correctness notes (see NOTES.md / SUMMARY.html):
 *  - The parity block is a CAUCHY matrix, not a row-reduced Vandermonde. Every
 *    square submatrix of a Cauchy matrix is nonsingular, so the systematic
 *    generator [I_K | C] is guaranteed MDS: ANY K of the K+M encoded packets
 *    reconstruct the block. A row-reduced Vandermonde is not guaranteed MDS and
 *    would silently corrupt some erasure patterns -> hard misses at the player.
 *  - GF add/sub are both XOR. All bytes are uint8_t (signed char would
 *    sign-extend into the log/exp tables). gf_mul special-cases zero.
 *  - The erasure pattern is identical across all 160 byte-columns of a block,
 *    so the K x K decode matrix is inverted ONCE and applied to every column.
 */
#ifndef FEC_H
#define FEC_H

#include <stdint.h>
#include <string.h>

/* Each of sender.c / receiver.c uses only a subset of these helpers; that is
 * expected for a shared header-only library, so quiet the noise. */
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#endif

/* ---- Tunable code parameters (rebuild to sweep) --------------------------
 * Overhead ~= (K+M)/K * (packet_bytes/160). DELAY floor add ~= (K-1)*20 ms.
 *   RS(7,4): K=4,M=3  ~1.81x  +60ms   tolerates any 3 of 7   (safe default)
 *   RS(5,3): K=3,M=2  ~1.72x  +40ms   tolerates any 2 of 5   (low-delay pick)
 */
#ifndef FEC_K
#define FEC_K 5
#endif
#ifndef FEC_M
#define FEC_M 4
#endif
/* Time-interleave depth. A codeword's K+M members are spaced L frames apart on
 * the wire, so a burst of up to M*L CONSECUTIVE frame losses hits each codeword
 * at most M times and is fully recoverable. L=1 is a plain contiguous block.
 * Cost: the earliest frame of a codeword waits ~(K-1)*L*20ms for its parity, so
 * DELAY must grow with L. This is the burst-tolerance / latency frontier. */
#ifndef FEC_L
#define FEC_L 1
#endif

#define FEC_PAYLOAD 160
#define FEC_NMAX 64            /* K + M must stay <= FEC_NMAX (and < 256) */

/* ---- GF(2^8) with primitive polynomial 0x11D, generator 0x02 ------------- */
static uint8_t gf_exp[512];    /* double length so log[a]+log[b] never wraps */
static uint8_t gf_log[256];

static void gf_init(void) {
    uint16_t x = 1;
    for (int i = 0; i < 255; i++) {
        gf_exp[i] = (uint8_t)x;
        gf_log[(uint8_t)x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
    }
    for (int i = 255; i < 512; i++) gf_exp[i] = gf_exp[i - 255];
    gf_log[0] = 0;             /* log(0) undefined; never used (mul guards 0) */
}

static inline uint8_t gf_mul(uint8_t a, uint8_t b) {
    if (a == 0 || b == 0) return 0;
    return gf_exp[gf_log[a] + gf_log[b]];
}
static inline uint8_t gf_inv(uint8_t a) {          /* a must be nonzero */
    return gf_exp[255 - gf_log[a]];
}

/* Cauchy parity matrix C[M][K]: C[i][j] = 1 / (x_i ^ y_j), with x in [0,M),
 * y in [M, M+K). The two index sets are disjoint so x_i ^ y_j is always
 * nonzero, and every square submatrix is invertible. */
static void fec_cauchy(int K, int M, uint8_t *C /* M*K */) {
    for (int i = 0; i < M; i++)
        for (int j = 0; j < K; j++)
            C[i * K + j] = gf_inv((uint8_t)(i ^ (M + j)));
}

/* parity[M][len] = C * data[K][len]  (systematic RS encode) */
static void fec_encode(int K, int M, int len,
                       const uint8_t *data, const uint8_t *C, uint8_t *parity) {
    memset(parity, 0, (size_t)M * len);
    for (int i = 0; i < M; i++) {
        uint8_t *pi = parity + (size_t)i * len;
        for (int j = 0; j < K; j++) {
            uint8_t c = C[i * K + j];
            if (!c) continue;
            const uint8_t *dj = data + (size_t)j * len;
            for (int b = 0; b < len; b++) pi[b] ^= gf_mul(c, dj[b]);
        }
    }
}

/* Invert an n x n GF(256) matrix via Gauss-Jordan. Returns 0 on success,
 * -1 if singular (with a correct Cauchy generator this only happens on a bug
 * in row selection, so callers treat it as "abort, do not emit garbage"). */
static int gf_invert(int n, const uint8_t *src, uint8_t *inv) {
    uint8_t m[FEC_NMAX * FEC_NMAX];
    memcpy(m, src, (size_t)n * n);
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) inv[i * n + j] = (i == j) ? 1 : 0;

    for (int col = 0; col < n; col++) {
        if (m[col * n + col] == 0) {                 /* need a nonzero pivot */
            int sw = -1;
            for (int r = col + 1; r < n; r++)
                if (m[r * n + col] != 0) { sw = r; break; }
            if (sw < 0) return -1;                   /* singular */
            for (int c = 0; c < n; c++) {
                uint8_t t;
                t = m[col * n + c];   m[col * n + c]   = m[sw * n + c];   m[sw * n + c]   = t;
                t = inv[col * n + c]; inv[col * n + c] = inv[sw * n + c]; inv[sw * n + c] = t;
            }
        }
        uint8_t ipiv = gf_inv(m[col * n + col]);
        for (int c = 0; c < n; c++) {
            m[col * n + c]   = gf_mul(m[col * n + c],   ipiv);
            inv[col * n + c] = gf_mul(inv[col * n + c], ipiv);
        }
        for (int r = 0; r < n; r++) {
            if (r == col) continue;
            uint8_t f = m[r * n + col];
            if (!f) continue;
            for (int c = 0; c < n; c++) {
                m[r * n + c]   ^= gf_mul(f, m[col * n + c]);
                inv[r * n + c] ^= gf_mul(f, inv[col * n + c]);
            }
        }
    }
    return 0;
}

/* Reconstruct missing data rows in place.
 *   data[K][len]        : present rows hold real payloads; missing rows filled
 *   parity[M][len]      : present rows hold received parity payloads
 *   data_present[K],
 *   parity_present[M]   : 1 = have it
 * Returns 0 on success (all missing rows reconstructed), -1 if unrecoverable
 * (< K survivors) or singular. */
static int fec_decode(int K, int M, int len, uint8_t *data, const uint8_t *parity,
                      const uint8_t *data_present, const uint8_t *parity_present,
                      const uint8_t *C) {
    int missing[FEC_NMAX], nmiss = 0;
    for (int j = 0; j < K; j++) if (!data_present[j]) missing[nmiss++] = j;
    if (nmiss == 0) return 0;

    /* Pick K survivor rows of the generator G = [I_K ; C] and the matching
     * received payloads. e_S = A * d  =>  d = A^{-1} * e_S. */
    uint8_t A[FEC_NMAX * FEC_NMAX];
    const uint8_t *rhs[FEC_NMAX];
    int rows = 0;
    for (int j = 0; j < K && rows < K; j++) {
        if (data_present[j]) {
            for (int c = 0; c < K; c++) A[rows * K + c] = (c == j) ? 1 : 0;
            rhs[rows++] = data + (size_t)j * len;
        }
    }
    for (int i = 0; i < M && rows < K; i++) {
        if (parity_present[i]) {
            for (int c = 0; c < K; c++) A[rows * K + c] = C[i * K + c];
            rhs[rows++] = parity + (size_t)i * len;
        }
    }
    if (rows < K) return -1;                 /* not enough survivors yet */

    uint8_t Ainv[FEC_NMAX * FEC_NMAX];
    if (gf_invert(K, A, Ainv) != 0) return -1;

    for (int m = 0; m < nmiss; m++) {
        int j = missing[m];
        uint8_t *dj = data + (size_t)j * len;
        memset(dj, 0, len);
        for (int r = 0; r < K; r++) {
            uint8_t coef = Ainv[j * K + r];
            if (!coef) continue;
            const uint8_t *rp = rhs[r];
            for (int b = 0; b < len; b++) dj[b] ^= gf_mul(coef, rp[b]);
        }
    }
    return 0;
}

/* Self-check: re-encode from the (now complete) data and confirm every
 * RECEIVED parity matches. Parity rows used in the solve match tautologically,
 * but any extra received parity is an independent check that catches decode
 * bugs before a wrong reconstruction is forwarded (which would be a hard miss
 * — the player keeps only the first arrival per seq). Returns 1 if consistent. */
static int fec_verify(int K, int M, int len, const uint8_t *data,
                      const uint8_t *parity, const uint8_t *parity_present,
                      const uint8_t *C) {
    uint8_t tmp[FEC_PAYLOAD];
    for (int i = 0; i < M; i++) {
        if (!parity_present[i]) continue;
        memset(tmp, 0, len);
        for (int j = 0; j < K; j++) {
            uint8_t c = C[i * K + j];
            if (!c) continue;
            const uint8_t *dj = data + (size_t)j * len;
            for (int b = 0; b < len; b++) tmp[b] ^= gf_mul(c, dj[b]);
        }
        if (memcmp(tmp, parity + (size_t)i * len, len) != 0) return 0;
    }
    return 1;
}

#endif /* FEC_H */
