/* SENDER — interleaved systematic Reed-Solomon FEC over the hostile relay.
 *
 * Ports (all 127.0.0.1):
 *   bind 47010  <- harness source delivers frame i (4B big-endian seq + 160B
 *                  payload) at t0 + i*20ms, IN ORDER over a direct link.
 *   send 47001  -> relay uplink toward the receiver (OUR wire format).
 *   (47004 feedback is intentionally unused — see NOTES.md: proactive FEC beats
 *    ARQ here because a resend crosses the hostile network twice.)
 *
 * Strategy: forward every frame once immediately as a DATA packet (systematic
 * code => zero added delay on the common path). Frames are grouped into
 * super-groups of L*K consecutive frames, arranged as L independent RS(K,M)
 * codewords with their members interleaved L apart in time. Each codeword emits
 * M Cauchy-RS parity packets when its last frame arrives. Any K of a codeword's
 * K+M packets rebuild it, so up to M losses per codeword — i.e. up to M*L
 * CONSECUTIVE frame losses — are recovered without a round trip.
 *
 * Wire format (our design, sender -> receiver):
 *   DATA   : [0x00][seq:4 BE][payload:160]                = 165 B
 *   PARITY : [0x01][codeword_id:4 BE][parity_idx:1][160]  = 166 B
 *            codeword_id = sg*L + code   (unique per codeword)
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "fec.h"

#define PORT_IN    47010   /* from harness source */
#define PORT_RELAY 47001   /* to relay -> receiver */

#define HARNESS_PKT (4 + FEC_PAYLOAD)   /* 164: seq + payload */
#define PKT_DATA   0
#define PKT_PARITY 1
#define SG_FRAMES  (FEC_L * FEC_K)      /* frames per super-group */

int main(void) {
    gf_init();
    uint8_t C[FEC_NMAX * FEC_NMAX];
    fec_cauchy(FEC_K, FEC_M, C);

    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(PORT_IN);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47010");
        return 1;
    }

    int out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in relay = {0};
    relay.sin_family = AF_INET;
    relay.sin_port = htons(PORT_RELAY);
    relay.sin_addr.s_addr = inet_addr("127.0.0.1");

    /* Owned staging for the super-group currently being filled: L*K payloads,
     * indexed by offset within the super-group. */
    uint8_t sg[SG_FRAMES * FEC_PAYLOAD];
    uint32_t cur_sg = 0;

    uint8_t code_buf[FEC_K * FEC_PAYLOAD];   /* one codeword's K payloads */
    uint8_t parity[FEC_M * FEC_PAYLOAD];
    uint8_t rbuf[2048];
    uint8_t pkt[2048];

    for (;;) {
        ssize_t n = recvfrom(in_fd, rbuf, sizeof rbuf, 0, NULL, NULL);
        if (n < HARNESS_PKT) continue;

        uint32_t seq;
        memcpy(&seq, rbuf, 4);
        seq = ntohl(seq);
        const uint8_t *payload = rbuf + 4;

        /* 1) Forward the frame as a DATA packet immediately (no added delay). */
        pkt[0] = PKT_DATA;
        uint32_t bseq = htonl(seq);
        memcpy(pkt + 1, &bseq, 4);
        memcpy(pkt + 5, payload, FEC_PAYLOAD);
        sendto(out_fd, pkt, 5 + FEC_PAYLOAD, 0,
               (struct sockaddr *)&relay, sizeof relay);

        /* 2) Stage into the super-group. Frames arrive in order on this direct
         *    link. code = off % L, position within codeword = off / L. */
        uint32_t grp = seq / SG_FRAMES;
        int off = (int)(seq % SG_FRAMES);
        if (grp != cur_sg) cur_sg = grp;      /* new super-group; overwrite */
        memcpy(sg + (size_t)off * FEC_PAYLOAD, payload, FEC_PAYLOAD);

        int code = off % FEC_L;
        int pos = off / FEC_L;

        /* 3) When this codeword's last frame arrived, emit its M parities. */
        if (pos == FEC_K - 1) {
            for (int t = 0; t < FEC_K; t++) {
                int o = code + t * FEC_L;      /* offset of position t */
                memcpy(code_buf + (size_t)t * FEC_PAYLOAD,
                       sg + (size_t)o * FEC_PAYLOAD, FEC_PAYLOAD);
            }
            fec_encode(FEC_K, FEC_M, FEC_PAYLOAD, code_buf, C, parity);

            uint32_t cwid = cur_sg * FEC_L + (uint32_t)code;
            for (int i = 0; i < FEC_M; i++) {
                pkt[0] = PKT_PARITY;
                uint32_t bb = htonl(cwid);
                memcpy(pkt + 1, &bb, 4);
                pkt[5] = (uint8_t)i;
                memcpy(pkt + 6, parity + (size_t)i * FEC_PAYLOAD, FEC_PAYLOAD);
                sendto(out_fd, pkt, 6 + FEC_PAYLOAD, 0,
                       (struct sockaddr *)&relay, sizeof relay);
            }
        }
    }
    return 0;
}
