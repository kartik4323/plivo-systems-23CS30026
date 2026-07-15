# NOTES

The sender and receiver recover lost frames with **proactive forward error
correction**, never retransmission: a resend would cross the hostile relay twice
and blow the delay budget. Every frame is sent once immediately as a systematic
DATA packet, and for each block of **K=5** frames the sender adds **M=4**
Cauchy-matrix Reed–Solomon parity packets over GF(2⁸), so any 5 of the 9 packets
rebuild the whole block — up to 4 lost frames recovered with no round trip. The
receiver forwards each frame the instant it arrives (the player keeps only the
first arrival, so early delivery is free) and reconstructs missing frames as soon
as a block has ≥K packets, guarding every reconstruction with a re-encode check
so a decode bug can never emit wrong bytes that would permanently poison a frame.
No feedback lane is used, so bandwidth overhead is **1.86×** (cap 2.0×), all on
the uplink. **Grade at `--delay_ms = 150`**: that clears profile-B jitter (≤80 ms)
plus the (K−1)·20 = 80 ms worst-case recovery span with margin (A 0.00%, B ≤0.13%,
moderate-burst stress ≤0.67%). What breaks it: a loss **burst longer than M=4
frames inside a single block** is unrecoverable at any delay, and jitter whose tail
exceeds ~70 ms on the recovery path starts to miss — both are the deliberate
robustness-vs-latency trade of this operating point. Time-interleaving (`FEC_L` in
`fec.h`) defeats long bursts but costs ~200 ms of delay, so it ships as a tunable
left off by default.
