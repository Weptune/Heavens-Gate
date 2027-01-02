#pragma once

// Spectral-tropical plan layer.
//
// Each side's position is described by a vector psi of "plan features", every one
// of them a quantity on a graph built from the board:
//   * heat-kernel proximities exp(-tau L) between pieces and the enemy king, with L
//     the Laplacian of the piece's own move graph (knight graph for knights, the
//     king graph for everything else),
//   * king-zone flux: attack edges that enter the enemy king's neighbourhood, the
//     zone squares with no defending edge, and safe checking edges,
//   * Laplacian degrees (safe mobility) and threat energies on the attack graph,
//   * passed-pawn potentials and king-race distances on the king graph,
//   * pawn-graph spectra: components of the file graph, and the algebraic
//     connectivity (Fiedler value) of the pawn support graph,
//   * the same heat kernels at a second, wider diffusion time.
//
// The side's value is a tropical polynomial over those features, one per enemy-king
// region k:
//     P_c = max_j ( b_kj + a_kj . psi_c )       (max-plus: (+) = max, (x) = +)
// with every coefficient tapered between middlegame and endgame by the game phase.
// The evaluation uses the tropical quotient P_white - P_black, which is exactly
// antisymmetric under swapping the colours.

#include "../core/types.hpp"
#include <array>
#include <string>

namespace heavensgate {

class Board;

namespace st {

constexpr int D  = 45;  // plan features per side (38 graph features + 7 classical group scores)
constexpr int DG = 38;  // first classical group slot
#ifndef ST_PLANS
#define ST_PLANS 8
#endif
constexpr int M  = ST_PLANS;  // plans (tropical monomials) per king region
constexpr int LN = (M + 7) / 8 * 8;  // plans padded to whole AVX2 lanes
constexpr int KB = 16;  // enemy king regions x (side has a queen) x (side is to move)

struct PlanWeights {
    // [region][plan][0 = mg, 1 = eg][feature, last = bias], in centipawns per unit.
    float w[KB][M][2][D + 1];
};

extern PlanWeights g_plans;
// Feature box [lo, hi] seen in training; features are clamped to it before the plans
// are evaluated, so the max-plus polynomial never extrapolates past its data.
extern float g_clamp_lo[D], g_clamp_hi[D];
extern bool g_clamp;
extern bool g_enabled;            // plan layer on (set when weights are loaded)
extern bool g_drop_king_safety;   // the plan layer replaces the classical king-safety terms
extern int g_scale;               // plan term scale in percent (UCI STScale)
extern bool g_groups;             // classical group scores are plan inputs (slots DG..D-1)

void init();
// Features of side c's plans. psi must hold D floats.
void plan_features(const Board& board, Color c, float* psi);
// Region of the enemy king as seen by c (0 kingside, 1 queenside, 2 centre, 3 advanced),
// plus 4 when c has a queen, plus 8 when c is the side to move.
int king_region(const Board& board, Color c);
// max_j over the tapered plan values, in centipawns.
float plan_value(const float* psi, int region, int phase);
// Same, also returning the index of the winning plan.
float plan_value_arg(const float* psi, int region, int phase, int& arg);
// White-relative plan term P_white - P_black.
int plan_term_white(const Board& board);
// Same, with the seven classical group scores (tapered, in pawns) of each side.
int plan_term_white(const Board& board, const float* groups_w, const float* groups_b);

// Weights file: "drop_king_safety 0|1", optionally "groups 0|1", optionally "clamp" and
// 2*D floats (lo then hi),
// then KB*M*2*(D+1) floats.
bool load_weights(const std::string& path);
// Restores the plan layer compiled into the engine (st_weights.inc).
bool load_defaults();
bool save_weights(const std::string& path);
// Rebuilds the plan-major runtime copy of g_plans (called by load_weights).
void rebuild_runtime();

// Heat kernels (row-stochastic, symmetric), exposed for the tools and the tests.
const std::array<std::array<float, 64>, 64>& king_heat();
const std::array<std::array<float, 64>, 64>& knight_heat();

} // namespace st
} // namespace heavensgate
