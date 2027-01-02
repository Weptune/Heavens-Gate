# Heaven's Gate: strength work log (2027-01-01/02)

Starting point: `main` at `6881f6b` (anchored at about 3024, see
`engine_progress_2026-10-16.md`). All work is on branch `dev`; nothing here is
merged into `main`.

## Method

- fastchess, UHO_4060_v4 openings played with both colours, 6+0.06, 1 thread,
  Hash 16, adjudication (draw: move 40, 8 moves within 10 cp; resign: 4 moves
  beyond 700 cp, both engines agree). Pentanomial statistics; SPRT bounds
  [0, 10] (alpha = beta = 0.05). A change is merged when the SPRT passes or the
  95% confidence interval lies above zero.
- Changes that must not alter the search are verified by node identity
  (`bench` node count), the perft suite and ctest instead of games.
- Two machines: the cloud container (2 cores, background queue) and a 4-core
  Linux VM, driven in chunks of about 130 seconds. Results on the two were pooled
  only for identical binaries.

## Merged into `dev`

| Commit | Change | Evidence |
|---|---|---|
| `7b8c539` `4957207` | `-march=x86-64-v3` and LTO by default (only when the compiler accepts the flag) | bench-identical; about +12% nodes per second |
| `fcfd4dc` | Fail-soft quiescence; stand-pat refined by a tighter TT bound and stored on cutoff | **+20.6 Elo**, 896 games, 95% CI [+4.9, +36.3] |
| `70bd9f4` `d5a5007` | King steps and check evasions are proved legal without make/unmake | bench-identical, perft suite and ctest pass; **+15% nodes per second** |
| `dbed65f` `ebc5a25` `9ad3c09` | Stack: quiescence delta pruning keeps a fail-soft bound; at PV nodes only an exact TT score cuts; correction history rework (three 16K-entry tables, bound-aware updates, residual averaging) | **+21.2 Elo**, 786 games, 95% CI [+4.4, +38.2] |
| `86bdbd8` | Quiescence stand-pat uses the corrected static eval | **+38.5 Elo**, 526 games, 95% CI [+17.5, +59.7], SPRT passed |
| `ad4bc64` | Rule-50 TT contract test probes bound cutoffs with a null window (needed after the PV-node change) | ctest 9/9 |

Net result, `dev` against `main`, each built with its own default flags
(openings and adjudication as above):

| Time control | Games | Elo | 95% CI |
|---|---|---|---|
| 6+0.06 | 160 | **+107.5** | [+72.5, +144.8] (SPRT passed) |
| 10+0.1 (VM; `main` built with `-march=x86-64-v3` too) | 184 | **+111** | [+79, +146] |
| 20+0.2 | 100 | **+147** | [+103, +196] (SPRT passed) |
| 60+0.6 | 80 | **+122** | [+80, +168] |

The gain holds, and is larger, at longer time controls. No time forfeits in any of these matches.

The old correction history could move the static eval by at most 12 cp (entries
clamped to 1024 and divided by 256). Its rework alone measured +6 over 660 games;
it paid off once the quiescence stand-pat used the same correction.

## Tested and not merged

| Candidate | Games | Elo | 95% CI |
|---|---|---|---|
| Correction history rework alone (later merged in the stack) | 660 | +6 | [-11, +24] |
| Razoring | 320 | -4 | [-30, +21] |
| History pruning (total history < -4096 x depth) | 104 | -47 | [-96, +1] |
| Fail-soft beta cutoffs and null-move scores | 184 | -13 | |
| LMR from the second move | 104 | -47 | [-89, -6] |
| Quiescence stores in-window scores as exact | 154 | -11 | |
| Singular extensions from depth 6 | 104 | -20 | |
| Correction weighted 4/3 stronger | 414 | +9 | [-14, +32] |
| Continuation correction history (pooled over both machines) | 666 | +5 | |
| 64K-entry correction tables | 1000 | +6 | [-9, +20] |
| Reverse futility returns (eval + beta) / 2 | 124 | -17 | |
| Seventh-rank pawn push extension | 54 | -72 | |
| Quiet checks at the first quiescence ply | 156 | 0 | |
| Aspiration fail-low pulls beta to the midpoint | 184 | -6 | |
| Eval scaled down with the fifty-move counter | 662 | +9 | [-9, +26] |
| History malus cap 72 -> 300 | 1022 | +9 | [-4, +23] |
| No correction update from a lazy (material + PST) eval | 160 | -4 | |
| TT same-position replacement within 3 plies | 162 | +2 | |
| Null test (identical binaries, VM harness) | 288 | +8 | [-16, +33] |
| Stack: 64K correction tables + stronger and continuation correction | 160 | -13 | |
| Stack: 64K correction tables + fifty-move scaling | 126 | -22 | |
| Stack: 64K tables + fifty-move scaling + history malus | 236 | -1 | |
| Null-move reduction base 3 -> 4 | 150 | -12 | |
| ProbCut margin 200 -> 150 | 76 | -41 | |
| Singular margin 2 -> 3 cp per ply | 98 | -10 | |
| Endgame scale min(64, 36 + 7 x pawns of the stronger side) | 150 | +5 | |
| Lazy eval margin 320 -> 250 | 158 | -13 | |
| Margins from 141 SPSA iterations on the current search (pooled) | 206 | about -17 | |

Single changes worth about +10 cannot be resolved in 1000 games, and the three
that ended near +10 did not add up when stacked.
| Margins from 235 SPSA iterations (tuned on an earlier `dev`) | 126 | -25 | |

## Spectral and tropical terms

Branch `tropical` adds two max-plus terms to the production evaluation, both
linear in their weights so the exact tuner fits them:

- **Threats against the side to move.** With threat values t_i (a piece attacked
  by a cheaper piece loses the difference, an undefended attacked piece loses
  its value), the tropical elementary symmetric polynomials give
  e1 = max t_i and e2 - e1, the second-largest threat, which the side to move
  cannot parry with one move.
- **King danger as a tropical polynomial** P(d) = sum_k c_k max(0, d - knot_k)
  of one attack form d that combines attackers, safe checks, weak squares and
  the pawn shelter.

The tuner also gained `--only` (fit a subset), `--laplace` (Dirichlet-energy
smoothing of every piece-square table on the king-move graph of the board and of
every count-indexed table on a path graph) and `--prox`.

Results, with the rest of the evaluation fixed:

| Fit | Validation MSE | Games | Elo |
|---|---|---|---|
| Both tropical terms, 512K balanced positions | -0.73% | 320 | -8 (CI [-34, +18]) |
| Threat term only | -0.08% | 436 | +2 (CI [-20, +23]) |

The threat weight (the second-largest threat costs about 20 cp per pawn unit) is
stable across datasets; the king polynomial is not (its top slope changes sign
between self-play, opening-book and game positions), which is where the game
result points. Laplacian smoothing improved validation error only on a small
self-play set (92K positions, 0.020296 -> 0.020205) and worsened it on positions
from the engine's games. Neither term is merged.

## Evaluation refits

The 1.57M-position training set of October was lost with the old cloud machine.
New Stockfish-labelled data (5000 nodes): 241K UHO opening positions plus the
position after Stockfish's best move (the UHO set has the side to move ahead in
every position, which a tempo or side-to-move term absorbs), about 150K self-play
positions, and 225K positions from this session's test games (both sides to
move).

| Refit | Validation MSE | Games | Elo |
|---|---|---|---|
| All weights, 512K opening and self-play positions | -19% | 56 | -217 |
| Piece-square tables only, 225K game positions | -3.6% | 146 (pooled) | about -45 |
| All weights, 225K game positions | -5.5% | 52 | -133 |

Lower validation error on these sets does not carry over to play. The failed
full refit halved the king-danger tables: positions with a real king attack are
rare in the new data. The October weights stay.

## Anchors

Same setup as October (noob_3moves, colours reversed, 1 thread, Hash 64), but
with a current Stockfish build, whose limiter need not match the October one.

| Anchor | `dev` | `main` |
|---|---|---|
| Blunder 7.6 (CCRL 2631), 10+0.1, 100 games | 92 W, 8 D, 0 L (96%) | 91% in October |
| Stockfish UCI_Elo 3190, 60+0.6, 40 games | 1 W, 10 D, 29 L (15%) | 1 W, 13 D, 26 L (19%) |
| Stockfish UCI_Elo 3000, 60+0.6, 40 games | 11 W, 14 D, 15 L (45%) | 12 W, 13 D, 15 L (46%) |

Against the current Stockfish limiter both builds score the same, while in
direct play `dev` is 100-150 Elo stronger at every time control tried. The
limiter weakens Stockfish by random blunders, so a score against it measures
how often an engine survives a much stronger opponent and converts its gifts,
not the margin between two engines of similar strength; 40 games also leave
about +-7% of score uncertainty. Blunder 7.6 is too weak to separate them
(both above 90%). These anchors cannot give a CCRL-style figure for `dev`; the
direct matches are the measurement to trust.
