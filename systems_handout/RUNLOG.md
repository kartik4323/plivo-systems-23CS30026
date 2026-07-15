# RUNLOG — The Flaky Network

All runs: `python3 run.py --profile <P> --delay_ms <D> --seed <S> --duration 30`
(30 s = 1500 frames ⇒ the 1% cap = 15 misses). Overhead = relay bytes on both
lanes ÷ (frames·160); cap 2.0×. Practice profiles: **A** (loss 2%, jitter
10–40 ms), **B** (loss 5%, jitter 20–80 ms), **C_burst** (my synthetic stress:
loss ~8% with Gilbert–Elliott bursts + 60 ms spikes — harsher than B, used only
locally to probe burst behaviour; the grader uses its own unseen profiles).

Code parameters: `RS(K,M)` = systematic Reed–Solomon, K data + M parity per
block; `L` = time-interleave depth (`fec.h`, rebuild to change).

| # | Config | Profile | delay | miss % | overhead | result | Change & why |
|---|--------|---------|------:|-------:|---------:|--------|--------------|
| 0 | baseline (forward-once) | A | 40 | 8.47% | 1.02× | INVALID | Starting point. Misses (127) ≫ drops (34): delay 40 is below the jitter floor, so most misses are *late*, not lost. |
| 0 | baseline | B | 40 | 71.27% | 1.02× | INVALID | Jitter 20–80 ms utterly swamps a 40 ms budget. |
| 0 | baseline | B | 100 | 5.40% | 1.02× | INVALID | With jitter covered, misses ≈ the 5% loss rate. **Conclusion: loss must be *recovered*, and delay must clear jitter.** |
| 1 | RS(4,3) L=1 | A | 120 | 0.00% | 1.81× | VALID | First FEC build: systematic RS, forward-on-availability, no feedback. Loss recovered. |
| 1 | RS(4,3) L=1 | B | 120 | 0.33% | 1.81× | VALID | Works on the named moderate profile. |
| 2 | RS(4,3) L=1 | B | 90 / 100 / 110 | 1.90 / 1.40 / 0.80% | 1.81× | knee @110 | Delay sweep to find the B knee. Valid from ~110 ms. |
| 3 | RS(4,3) L=1 | C_burst | 120 / 140 / 160 (seed 2) | 1.7 / 1.5 / 1.5% | 1.81× | INVALID | **Miss rate flat as delay rises ⇒ *unrecoverable*, not late.** A burst drops >M=3 packets in a contiguous block. RS(4,3) is seed-fragile under bursts. |
| 4 | RS(5,4) L=1 | C_burst | 140 (seeds 1-3) | 0.2 / 0.8 / 0.9% | 1.86× | VALID | Raised M so a block survives 4-loss bursts. Clears the seed that broke RS(4,3). |
| 4 | RS(5,4) L=1 | B | 120 / 130 | 1.0 / 0.8% | 1.86× | VALID | K=5 lengthens the recovery span ((K−1)·20), so B needs a touch more delay than RS(4,3). |
| 5 | RS(5,4) L=1 | C_burst | 180 & 220 (seed 3) | 1.07 & 1.07% | 1.86× | INVALID | **Identical at 180 and 220 ms ⇒ a >4-loss burst is unrecoverable at *any* delay.** Confirms the failure is coding strength, not latency. |
| 6 | RS(6,5) L=1 | C_burst | 160 (seed 3) | 1.47% | 1.90× | INVALID | Bigger block made it **worse**: a larger contiguous block has a larger blast radius when a burst overruns M. Growing K is the wrong lever for bursts. |
| 7 | RS(3,2) **L=3** | C_burst | 180 (seeds 1-3) | 5.3 / 1.3 / 1.8% | 1.72× | INVALID | Time-interleaving (survives M·L=6-frame bursts) — but recovery span becomes (K−1)·L=6 frames=120 ms, so recovered frames arrive *late*. Net worse for these profiles. |
| 7 | RS(3,2) L=3 | B | 160 / 180 | 1.7 / 0.9% | 1.72× | @180 VALID | Confirms interleaving needs ~200 ms to be valid — more delay than contiguous RS(5,4). Interleaving kept in code as a tunable, **default off**. |
| ★ | **RS(5,4) L=1** | A | 150 | 0.00% | 1.86× | **VALID** | **Final.** |
| ★ | **RS(5,4) L=1** | B | 150 (seeds 1-3) | 0.13 / 0.07 / 0.00% | 1.86× | **VALID** | Large margin under the 1% cap. |
| ★ | **RS(5,4) L=1** | C_burst | 150 (seeds 1-3) | 0.20 / 0.67 / **1.07%** | 1.86× | 2/3 VALID | Handles moderate bursts; only the pathological seed-3 burst (>M losses in one block) exceeds the cap — the documented frontier. |

## Reading of the results
- **Two independent budgets.** Jitter sets a floor `delay ≥ delay_max`; loss recovery
  adds `(K−1)·20 ms` for a block-position-0 frame that must wait for its parity.
- **Bursts are the hard limit.** Contiguous RS(K,M) survives exactly M consecutive
  losses; beyond that a block is lost at any delay (rows 3, 5). The tell is a miss
  rate that stops falling as delay grows.
- **Growing K is coun-productive** for bursts (row 6): larger blocks lose more frames
  when a burst overruns M.
- **Interleaving trades the right thing the wrong way here** (row 7): it converts
  unrecoverability into latency, but the latency it costs (~200 ms) is dearer than the
  rare burst it buys back. It is the correct tool for *long* bursts on a *generous*
  delay budget, so it remains a compile-time knob (`FEC_L`).
- **Chosen operating point: RS(5,4), L=1, delay 150 ms, overhead 1.86×** — lowest delay
  that is robustly valid on A, B and moderate bursts, with margin. B seeds 1–6 all
  ≤0.13% at 150 ms.
- **Harness timing caveat.** The whole harness (relay + endpoints + both binaries) runs
  on one host against a real-time 20 ms Python source clock. A single run launched
  *concurrently with a `make` compile* spiked B to 3.67% purely from the starved source
  emitting frames late; the identical run in isolation is 0.00%. Run the harness without
  competing CPU load — the receiver's own decode work (bounded O(K·160) per packet) does
  not starve the pipeline.
