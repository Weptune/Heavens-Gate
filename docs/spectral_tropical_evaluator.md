# The spectral-tropical evaluator (2027 rebuild)

This document describes the evaluator selected with `setoption name EvalMode value Spectral`.
It replaces the 2026 `SpectralTropical` mode. That mode computed Fiedler values with a power
iteration at every node, ran at about 113K nodes per second against 924K for the classical
evaluator, and was never reached by the search, which always called the classical path. Measured
against the classical engine in January 2027 it scored 0 wins, 1 draw and 39 losses (about -760 Elo).

## 1. Structure

From White's point of view the evaluation is

    E = B + P(psi_w, k_w) - P(psi_b, k_b) + tempo

* `B` is the linear base: material and piece-square tables, pawn structure, passed pawns, piece
  activity, threats, mobility tables and imbalance terms. The classical king-safety code is
  **not** part of `B`. King safety is carried entirely by the tropical layer.
* `psi_c` is a vector of 34 plan features for side `c` (section 2).
* `k_c` is the region of the enemy king as seen by `c`: kingside, queenside, centre or
  advanced (off its back two ranks), times whether `c` has a queen, times whether `c` is the
  side to move. That gives 16 regions.
* `P` is a tropical polynomial (section 3).

## 2. Plan features

Every feature is a quantity on a graph built from the position.

**Heat kernels.** Let `L_K` be the Laplacian of the king-move graph on the 64 squares and `L_N` the
Laplacian of the knight-move graph. The heat kernel `H(t) = exp(-t L)` is computed once at start-up
by scaling and squaring, `(I - t/2^20 L)^(2^20)`. It is symmetric and row-stochastic, and
`H(t)[a][b]` is the amount of heat that starts on `a` and reaches `b` after diffusing for time `t`
along the graph's edges. It is a smooth, multi-path distance: it counts every route between the
two squares and weights each route by its length. Knights use the knight graph, so a knight is close
to a king when it is a few *knight moves* away, not a few squares.

| index | feature |
|---|---|
| 0-3 | sum of `8 H(t)[s][k]` over our knights (knight graph, t = 0.5), bishops, rooks, queens (king graph, t = 0.7); `k` = enemy king |
| 28-30 | the same at a wider scale (knight t = 1.2, king graph t = 2.0) for knights, queens, rooks + bishops |
| 13, 31 | our pawns' heat at the enemy king (storm), both scales |
| 33 | minus the enemy pawns' heat at their own king (shelter) |
| 15 | enemy knights' and bishops' heat at their own king (defenders) |

**King-zone flux on the attack graph.** The attack graph has an edge from each piece to every square
it attacks. With `Z` the enemy king and its neighbours:

| index | feature |
|---|---|
| 4 | squares of `Z` with an incoming edge from us |
| 5 | squares of `Z` with an incoming edge from us and none from an enemy piece other than the king |
| 6-9 | safe checking edges for knights, bishops, rooks, queens |
| 10, 11 | weighted and plain count of our pieces with an edge into `Z` |
| 12 | missing shield pawns in front of the enemy king |
| 14 | our rooks and queens on files next to the enemy king with no enemy pawn |
| 16 | our queens |

**Degrees and energies.**

| index | feature |
|---|---|
| 20 | Laplacian degree of our pieces in the safe-move graph (safe mobility) |
| 21 | threat energy: sum over attacked enemy pieces of (target value - lowest attacker value), positive part |
| 22 | value of attacked enemy pieces with no defending edge |
| 23 | space: safe central squares in our half, counted twice behind our pawns |

**Pawns.**

| index | feature |
|---|---|
| 17 | passed-pawn potential, sum of r^2/6 (r = relative rank) |
| 18 | passed pawns with an empty path to promotion, weighted by r |
| 19 | king race on the king graph: (enemy king distance - our king distance) to each promotion square, clamped, weighted by r |
| 24 | connected components of our pawns' file graph (pawn islands; this is the multiplicity of eigenvalue 0 of that graph's Laplacian) |
| 32 | Fiedler value (algebraic connectivity, second-smallest Laplacian eigenvalue) of our pawn support graph: pawns are vertices, joined when on adjacent files at most one rank apart. Computed exactly by cyclic Jacobi on the at most 8x8 Laplacian and cached by pawn set |
| 25-27 | our non-pawn material, the enemy's non-pawn material, our pawn count |

Features are clamped to the box `[lo, hi]` of 0.05% and 99.95% quantiles seen in training, so the
polynomial is never evaluated outside the range it was fitted on.

## 3. The tropical layer

In the tropical (max-plus) semiring, addition is `max` and multiplication is `+`. A tropical
polynomial in `psi` is

    P(psi) = (+)_j  b_j (x) psi^{a_j}  =  max_j ( b_j + a_j . psi )

Each term `b_j + a_j . psi` is one *plan*: a linear way of scoring the position. The side's value
is the value of its best plan. There are 8 plans per region, each with a middlegame and an endgame
coefficient vector that are interpolated by the game phase.

The evaluation uses the tropical quotient `P_w (/) P_b = P_w - P_b`. Swapping the colours swaps the
two polynomials, so the plan term is exactly antisymmetric. A linear function is a tropical
monomial, so the whole evaluation `B + P_w - P_b` is a tropical rational function of the features.

The 16 regions x 8 plans x 2 phases x 35 coefficients give 8,960 parameters, stored in
`src/evaluation/st_weights.inc`.

At run time the eight plan values of a region are computed together: the coefficients are stored
feature-major, and one AVX2 fused multiply-add per feature updates all eight plans. The features
reuse the attack maps of the classical terms. With this layout the evaluator runs at about 83% of
the classical engine's nodes per second.

## 4. Training

`tools/tune_st.cpp` fits the plan layer to about 2.3M quiet positions labelled by Stockfish
(0.8 x win probability from a 5000-node search + 0.2 x game result). The base `B` is frozen. The
hard max is not differentiable where two plans tie, so training uses the log-sum-exp relaxation

    P_tau(psi) = tau log sum_j exp( (b_j + a_j . psi) / tau )

which satisfies `max <= P_tau <= max + tau log M` and converges to the max as `tau -> 0`. The
temperature is annealed geometrically from 40 cp to 2 cp during training, so the fitted model is
the hard-max polynomial the engine runs. Gradients flow to every plan in proportion to its softmax
weight. The optimiser is Adam with mini-batches of 16384 positions.

    tune_st --extract all.bin data...                 # features and base values, ~10 s
    tune_st --train all.bin --out w.stw --drop ks --clamp --epochs 40 --lr 1
    python3 tools/stw_to_inc.py w.stw src/evaluation/st_weights.inc

## 5. Results (January 2027, 6+0.06, UHO book, against the classical engine)

* Old `SpectralTropical` mode: 0 wins, 1 draw, 39 losses.
* Validation loss: classical evaluator 0.0208, spectral-tropical 0.0181.
* Games: the tropical layer with 28 features scored about +30 Elo against the classical engine
  over 200+ game pairs; the 34-feature version is being measured.
