/* RECEIVER — reorder/dedup + interleaved systematic Reed-Solomon recovery.
 *
 * Ports (all 127.0.0.1):
 *   bind 47002  <- media (DATA + PARITY) from our sender, via the hostile relay
 *   send 47020  -> harness player. MUST be exactly 4B big-endian seq + 160B
 *                  payload (164 B, NO wire header). The player keeps only the
 *                  FIRST arrival per seq and hashes those 160 bytes, so the
 *                  first packet we emit for a seq is final.
 *   (47003 feedback unused.)
 *
 * Design: forward-on-availability. A directly-received DATA frame is relayed to
 * the player the instant it arrives (earliest possible => beats its deadline
 * whenever the network delay fits DELAY_MS). Payloads and parity are cached per
 * CODEWORD; once a codeword has >= K of its K+M packets, any still-missing data
 * frames are reconstructed by RS erasure decode and forwarded too. Interleaving
 * (depth L) is purely an index remapping here — the RS math is per codeword.
 *
 * Reconstruction guard: a WRONG reconstruction forwarded first permanently
 * suppresses the genuine copy (first-arrival-wins) => hard miss. So we only
 * forward a reconstruction for a seq not yet forwarded, and only after
 * fec_verify confirms the solution re-encodes to the received parity. On a
 * singular matrix or verify failure we abort (clean miss) rather than emit
 * garbage.
 *
 * Single-threaded, one blocking recv on the media socket: there is no playout
 * clock and no feedback, so the recv can only block when nothing has arrived,
 * which is exactly correct. SO_RCVBUF is enlarged so a burst queues in the
 * kernel while we decode.
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "fec.h"

#define PORT_IN     47002   /* media from relay */
#define PORT_PLAYER 47020   /* to harness player */

#define PKT_DATA   0
#define PKT_PARITY 1
#define SG_FRAMES  (FEC_L * FEC_K)

/* Ring of active codewords. Codeword ids advance monotonically; a bounded
 * number are in flight (delay spans ~(K-1)*L frames => a few super-groups).
 * Slot indexed by codeword_id % NSLOTS. */
#define NSLOTS 256
typedef struct {
    uint32_t cwid;
    int active;
    uint8_t data[FEC_K * FEC_PAYLOAD];
    uint8_t parity[FEC_M * FEC_PAYLOAD];
    uint8_t data_present[FEC_K];
    uint8_t parity_present[FEC_M];
    int done;                 /* codeword fully recovered/forwarded */
} Codeword;

static Codeword slots[NSLOTS];

/* forwarded[seq] bitmap: never forward a seq twice (dedup dups + recovery). */
#define MAXSEQ (1u << 21)     /* ~2.1M frames; 256 KB static */
static uint8_t forwarded[MAXSEQ / 8];
static inline int was_forwarded(uint32_t s) {
    return s < MAXSEQ && (forwarded[s >> 3] & (1u << (s & 7)));
}
static inline void mark_forwarded(uint32_t s) {
    if (s < MAXSEQ) forwarded[s >> 3] |= (1u << (s & 7));
}

static int out_fd;
static struct sockaddr_in player;

/* Emit a frame to the harness player in the fixed 164-byte format, once. */
static void forward_frame(uint32_t seq, const uint8_t *payload) {
    if (was_forwarded(seq)) return;
    uint8_t pkt[4 + FEC_PAYLOAD];
    uint32_t bseq = htonl(seq);
    memcpy(pkt, &bseq, 4);
    memcpy(pkt + 4, payload, FEC_PAYLOAD);
    sendto(out_fd, pkt, sizeof pkt, 0,
           (struct sockaddr *)&player, sizeof player);
    mark_forwarded(seq);
}

/* Slot for a codeword id, resetting it if it holds an older codeword. Returns
 * NULL for a stale packet of an already-superseded codeword. */
static Codeword *slot_for(uint32_t cwid) {
    Codeword *s = &slots[cwid % NSLOTS];
    if (s->active && s->cwid == cwid) return s;
    if (s->active && s->cwid > cwid) return NULL;   /* stale, ignore */
    s->active = 1;
    s->cwid = cwid;
    s->done = 0;
    memset(s->data_present, 0, sizeof s->data_present);
    memset(s->parity_present, 0, sizeof s->parity_present);
    return s;
}

/* seq of position `pos` in codeword `cwid`, given interleave geometry. */
static inline uint32_t seq_of(uint32_t cwid, int pos) {
    uint32_t g = cwid / FEC_L, code = cwid % FEC_L;
    return g * SG_FRAMES + (uint32_t)pos * FEC_L + code;
}

/* After a new packet lands in this codeword, try to recover missing data. */
static void try_recover(Codeword *s, const uint8_t *C) {
    if (s->done) return;
    int have = 0, missing = 0;
    for (int j = 0; j < FEC_K; j++) { if (s->data_present[j]) have++; else missing++; }
    if (missing == 0) { s->done = 1; return; }
    for (int i = 0; i < FEC_M; i++) if (s->parity_present[i]) have++;
    if (have < FEC_K) return;                  /* not enough survivors yet */

    uint8_t data[FEC_K * FEC_PAYLOAD];
    memcpy(data, s->data, sizeof data);
    if (fec_decode(FEC_K, FEC_M, FEC_PAYLOAD, data, s->parity,
                   s->data_present, s->parity_present, C) != 0)
        return;                                /* singular: wait/abort */
    if (!fec_verify(FEC_K, FEC_M, FEC_PAYLOAD, data, s->parity,
                    s->parity_present, C))
        return;                                /* decode inconsistent: abort */

    for (int j = 0; j < FEC_K; j++) {
        if (s->data_present[j]) continue;
        forward_frame(seq_of(s->cwid, j), data + (size_t)j * FEC_PAYLOAD);
        memcpy(s->data + (size_t)j * FEC_PAYLOAD, data + (size_t)j * FEC_PAYLOAD,
               FEC_PAYLOAD);
        s->data_present[j] = 1;
    }
    s->done = 1;
}

int main(void) {
    gf_init();
    uint8_t C[FEC_NMAX * FEC_NMAX];
    fec_cauchy(FEC_K, FEC_M, C);

    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int rcvbuf = 4 * 1024 * 1024;
    setsockopt(in_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(PORT_IN);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47002");
        return 1;
    }

    out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&player, 0, sizeof player);
    player.sin_family = AF_INET;
    player.sin_port = htons(PORT_PLAYER);
    player.sin_addr.s_addr = inet_addr("127.0.0.1");

    uint8_t buf[2048];
    for (;;) {
        ssize_t n = recvfrom(in_fd, buf, sizeof buf, 0, NULL, NULL);
        if (n < 1) continue;

        if (buf[0] == PKT_DATA && n >= 5 + FEC_PAYLOAD) {
            uint32_t seq;
            memcpy(&seq, buf + 1, 4);
            seq = ntohl(seq);
            const uint8_t *payload = buf + 5;

            /* Forward first (common path, lowest latency), then cache. */
            forward_frame(seq, payload);

            uint32_t g = seq / SG_FRAMES;
            int off = (int)(seq % SG_FRAMES);
            int code = off % FEC_L, pos = off / FEC_L;
            Codeword *s = slot_for(g * FEC_L + (uint32_t)code);
            if (!s) continue;
            if (!s->data_present[pos]) {
                memcpy(s->data + (size_t)pos * FEC_PAYLOAD, payload, FEC_PAYLOAD);
                s->data_present[pos] = 1;
                try_recover(s, C);
            }
        } else if (buf[0] == PKT_PARITY && n >= 6 + FEC_PAYLOAD) {
            uint32_t cwid;
            memcpy(&cwid, buf + 1, 4);
            cwid = ntohl(cwid);
            int idx = buf[5];
            if (idx < 0 || idx >= FEC_M) continue;
            const uint8_t *payload = buf + 6;

            Codeword *s = slot_for(cwid);
            if (!s) continue;
            if (!s->parity_present[idx]) {
                memcpy(s->parity + (size_t)idx * FEC_PAYLOAD, payload, FEC_PAYLOAD);
                s->parity_present[idx] = 1;
                try_recover(s, C);
            }
        }
    }
    return 0;
}
