#include "spectral_tropical.hpp"
#include "eval_features.hpp"
#include "st_weights.inc"
#include "../board/board.hpp"
#include "../core/bitwise.hpp"
#include "../movegen/attack_masks.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace heavensgate::st {

PlanWeights g_plans{};
float g_clamp_lo[D], g_clamp_hi[D];
bool g_clamp = false;
bool g_enabled = false;
bool g_drop_king_safety = false;
int g_scale = 100;
bool g_groups = false;

namespace {

using Heat = std::array<std::array<float, 64>, 64>;
Heat s_king_heat{}, s_knight_heat{}, s_king_heat2{}, s_knight_heat2{};

// exp(-tau L) of a 64-node graph by scaling and squaring: (I - tau/2^s L)^(2^s).
void heat_kernel(const int (*moves)[2], int n_moves, double tau, Heat& out) {
    static double L[64][64], H[64][64], T[64][64];
    for (auto& row : L) for (double& x : row) x = 0;
    for (int s = 0; s < 64; ++s) {
        const int r = s / 8, f = s % 8;
        for (int m = 0; m < n_moves; ++m) {
            const int rr = r + moves[m][0], ff = f + moves[m][1];
            if (rr < 0 || rr > 7 || ff < 0 || ff > 7) continue;
            L[s][rr * 8 + ff] -= 1.0;
            L[s][s] += 1.0;
        }
    }
    constexpr int S = 20;
    const double h = tau / double(1 << S);
    for (int i = 0; i < 64; ++i)
        for (int j = 0; j < 64; ++j) H[i][j] = (i == j ? 1.0 : 0.0) - h * L[i][j];
    for (int it = 0; it < S; ++it) {
        for (int i = 0; i < 64; ++i)
            for (int j = 0; j < 64; ++j) {
                double acc = 0;
                for (int k = 0; k < 64; ++k) acc += H[i][k] * H[k][j];
                T[i][j] = acc;
            }
        for (int i = 0; i < 64; ++i)
            for (int j = 0; j < 64; ++j) H[i][j] = T[i][j];
    }
    // Store 8 H, averaged over the board's symmetries (transpose, rank and file
    // reflection) and rounded to a multiple of 2^-16. Sums of a few such values are
    // exact in float, so every feature is independent of the order pieces are
    // visited in and the evaluation is exactly colour-symmetric.
    for (int i = 0; i < 64; ++i)
        for (int j = 0; j < 64; ++j) {
            double t[8];
            int n = 0;
            for (int m : {0, 56, 7, 63}) { t[n++] = H[i ^ m][j ^ m]; t[n++] = H[j ^ m][i ^ m]; }
            std::sort(t, t + 8);  // summation order independent of (i, j)'s orientation
            double v = 0;
            for (double x : t) v += x;  // = 8 x the symmetrised kernel
            out[static_cast<size_t>(i)][static_cast<size_t>(j)] = static_cast<float>(std::round(v * 65536.0) / 65536.0);
        }
}

constexpr Bitboard NotA = ~0x0101010101010101ULL, NotH = ~0x8080808080808080ULL;

inline Bitboard pawn_attacks(Bitboard pawns, Color c) {
    return c == Color::White ? (((pawns & NotA) << 7) | ((pawns & NotH) << 9))
                             : (((pawns & NotA) >> 9) | ((pawns & NotH) >> 7));
}

inline int cheb(Square a, Square b) {
    return std::max(std::abs(static_cast<int>(rank_of(a)) - static_cast<int>(rank_of(b))),
                    std::abs(static_cast<int>(file_of(a)) - static_cast<int>(file_of(b))));
}

constexpr int kValue10[6] = {10, 32, 33, 50, 90, 0};

inline Bitboard opp_npm_bb(const Board& b, Color c) {
    return b.pieces(make_piece(c, PieceType::Knight)) | b.pieces(make_piece(c, PieceType::Bishop))
         | b.pieces(make_piece(c, PieceType::Rook)) | b.pieces(make_piece(c, PieceType::Queen));
}

} // namespace

const Heat& king_heat() { return s_king_heat; }
const Heat& knight_heat() { return s_knight_heat; }

void init() {
    static bool done = false;
    if (done) return;
    done = true;
    static const int king_moves[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {1, -1}, {-1, 1}, {-1, -1}};
    static const int knight_moves[8][2] = {{1, 2}, {2, 1}, {-1, 2}, {-2, 1}, {1, -2}, {2, -1}, {-1, -2}, {-2, -1}};
    heat_kernel(king_moves, 8, 0.7, s_king_heat);
    heat_kernel(knight_moves, 8, 0.5, s_knight_heat);
    heat_kernel(king_moves, 8, 2.0, s_king_heat2);
    heat_kernel(knight_moves, 8, 1.2, s_knight_heat2);
    load_defaults();
}

bool load_defaults() {
    constexpr size_t nw = sizeof(PlanWeights) / sizeof(float);
    constexpr size_t n = sizeof(kDefaultWeights) / sizeof(float);
    if (n != nw + (kDefaultHasClamp ? 2 * D : 0)) return false;  // embedded table does not match D, M, KB
    size_t i = 0;
    if (kDefaultHasClamp) {
        for (int d = 0; d < D; ++d) g_clamp_lo[d] = kDefaultWeights[i++];
        for (int d = 0; d < D; ++d) g_clamp_hi[d] = kDefaultWeights[i++];
    }
    g_clamp = kDefaultHasClamp;
    float* w = &g_plans.w[0][0][0][0];
    for (size_t k = 0; k < nw; ++k) w[k] = kDefaultWeights[i++];
    rebuild_runtime();
    g_drop_king_safety = kDefaultDropKingSafety;
    g_groups = kDefaultGroups;
    g_enabled = true;
    return true;
}

namespace {
// Algebraic connectivity (second smallest Laplacian eigenvalue) of a side's pawn
// support graph: pawns are vertices, joined when on adjacent files at most one
// rank apart. Cyclic Jacobi on the (at most 8x8) Laplacian, cached by pawn set.
float pawn_fiedler_uncached(Bitboard pawns) {
    int sq[8], n = 0;
    for (Bitboard b = pawns; b && n < 8;) sq[n++] = static_cast<int>(pop_lsb(b));
    if (n < 2) return 0.0f;
    double a[8][8] = {};
    for (int i = 0; i < n; ++i)
        for (int j = i + 1; j < n; ++j) {
            const int df = std::abs(sq[i] % 8 - sq[j] % 8), dr = std::abs(sq[i] / 8 - sq[j] / 8);
            if (df == 1 && dr <= 1) { a[i][j] = a[j][i] = -1.0; a[i][i] += 1.0; a[j][j] += 1.0; }
        }
    for (int sweep = 0; sweep < 12; ++sweep) {
        double off = 0;
        for (int p = 0; p < n; ++p) for (int q = p + 1; q < n; ++q) off += a[p][q] * a[p][q];
        if (off < 1e-12) break;
        for (int p = 0; p < n; ++p)
            for (int q = p + 1; q < n; ++q) {
                if (std::abs(a[p][q]) < 1e-14) continue;
                const double theta = (a[q][q] - a[p][p]) / (2.0 * a[p][q]);
                const double t = (theta >= 0 ? 1.0 : -1.0) / (std::abs(theta) + std::sqrt(theta * theta + 1.0));
                const double c = 1.0 / std::sqrt(t * t + 1.0), s = t * c;
                for (int k = 0; k < n; ++k) {
                    const double akp = a[k][p], akq = a[k][q];
                    a[k][p] = c * akp - s * akq; a[k][q] = s * akp + c * akq;
                }
                for (int k = 0; k < n; ++k) {
                    const double apk = a[p][k], aqk = a[q][k];
                    a[p][k] = c * apk - s * aqk; a[q][k] = s * apk + c * aqk;
                }
            }
    }
    double ev[8];
    for (int i = 0; i < n; ++i) ev[i] = a[i][i];
    std::sort(ev, ev + n);
    return static_cast<float>(std::round(std::max(0.0, ev[1]) * 4096.0) / 4096.0);
}

float pawn_fiedler(Bitboard pawns) {
    struct Entry { Bitboard key; float value; };
    thread_local Entry cache[8192];
    const size_t idx = static_cast<size_t>((pawns * 0x9E3779B97F4A7C15ULL) >> 51);
    if (cache[idx].key == pawns && pawns) return cache[idx].value;
    const float v = pawn_fiedler_uncached(pawns);
    cache[idx] = {pawns, v};
    return v;
}
} // namespace

int king_region(const Board& board, Color c) {
    const Color o = ~c;
    const int q = (board.pieces(make_piece(c, PieceType::Queen)) ? 4 : 0) + (board.side_to_move() == c ? 8 : 0);
    const Square k = board.king_square(o);
    if (k == Square::None) return 3 + q;
    const int r = static_cast<int>(rank_of(k)), f = static_cast<int>(file_of(k));
    const int rr = o == Color::White ? r : 7 - r;
    if (rr >= 2) return 3 + q;
    if (f >= 5) return 0 + q;
    if (f <= 2) return 1 + q;
    return 2 + q;
}

void plan_features(const Board& board, Color c, float* psi) {
    for (int i = 0; i < D; ++i) psi[i] = 0.0f;
    const Color o = ~c;
    const Bitboard occ = board.occupied();
    const Bitboard own = board.pieces(c);
    const Bitboard my_pawns = board.pieces(make_piece(c, PieceType::Pawn));
    const Bitboard op_pawns = board.pieces(make_piece(o, PieceType::Pawn));
    const Square ek = board.king_square(o), mk = board.king_square(c);

    // Attack maps of both colours by piece type (shared with the classical terms).
    Bitboard att[2][6];
    {
        const Bitboard* a = EvalFeatures::attacks_by_type(board, c);
        const Bitboard* b = EvalFeatures::attacks_by_type(board, o);
        for (int t = 0; t < 6; ++t) { att[0][t] = a[t]; att[1][t] = b[t]; }
    }
    const Bitboard my_all = att[0][0] | att[0][1] | att[0][2] | att[0][3] | att[0][4] | att[0][5];
    const Bitboard op_nok = att[1][0] | att[1][1] | att[1][2] | att[1][3] | att[1][4];
    const Bitboard op_all = op_nok | att[1][5];

    // One pass over our pieces: heat-kernel proximity to the enemy king (knight
    // graph for knights, king graph otherwise), king-zone attack edges, and the
    // Laplacian degree (safe mobility).
    const Bitboard zone = ek != Square::None ? (AttackMasks::king_attacks(ek) | square_bb(ek)) : EmptyBB;
    const size_t e = ek != Square::None ? static_cast<size_t>(ek) : 0;
    const auto& KH = s_king_heat;
    const auto& NH = s_knight_heat;
    const Bitboard mob_mask = ~own & ~att[1][0];
    int units = 0, attackers = 0, mob = 0;
    static constexpr int kUnits[5] = {0, 3, 3, 5, 8};
    for (int t = 1; t <= 4; ++t) {
        for (Bitboard b = board.pieces(make_piece(c, static_cast<PieceType>(t))); b;) {
            const Square s = pop_lsb(b);
            const Bitboard a = t == 1 ? AttackMasks::knight_attacks(s)
                             : t == 2 ? AttackMasks::bishop_attacks(s, occ)
                             : t == 3 ? AttackMasks::rook_attacks(s, occ) : AttackMasks::queen_attacks(s, occ);
            mob += popcount(a & mob_mask);
            if (a & zone) { units += kUnits[t]; ++attackers; }
            psi[t - 1] += t == 1 ? NH[static_cast<size_t>(s)][e] : KH[static_cast<size_t>(s)][e];
            const float wide = t == 1 ? s_knight_heat2[static_cast<size_t>(s)][e] : s_king_heat2[static_cast<size_t>(s)][e];
            psi[t == 1 ? 28 : t == 4 ? 29 : 30] += wide;
        }
    }
    psi[20] = static_cast<float>(mob) / 4.0f;
    if (ek == Square::None) { psi[0] = psi[1] = psi[2] = psi[3] = psi[28] = psi[29] = psi[30] = 0.0f; }

    if (ek != Square::None) {
        psi[4] = static_cast<float>(popcount(zone & my_all));
        psi[5] = static_cast<float>(popcount(zone & my_all & ~op_nok));

        const Bitboard safe = ~op_all & ~own;
        const Bitboard nchk = AttackMasks::knight_attacks(ek) & safe;
        const Bitboard bchk = AttackMasks::bishop_attacks(ek, occ) & safe;
        const Bitboard rchk = AttackMasks::rook_attacks(ek, occ) & safe;
        psi[6] = static_cast<float>(popcount(nchk & att[0][1]));
        psi[7] = static_cast<float>(popcount(bchk & att[0][2]));
        psi[8] = static_cast<float>(popcount(rchk & att[0][3]));
        psi[9] = static_cast<float>(popcount((bchk | rchk) & att[0][4]));
        psi[10] = static_cast<float>(units) / 4.0f;
        psi[11] = static_cast<float>(attackers);

        const size_t oi = o == Color::White ? 0 : 1;
        psi[12] = static_cast<float>(std::max(0, 3 - popcount(op_pawns & EvalFeatures::KingShieldMask[oi][e])));
        for (Bitboard b = my_pawns; b;) {
            const size_t p = static_cast<size_t>(pop_lsb(b));
            psi[13] += KH[p][e];
            psi[31] += s_king_heat2[p][e];
        }
        for (Bitboard b = op_pawns; b;) psi[33] -= KH[static_cast<size_t>(pop_lsb(b))][e];

        const int kf = static_cast<int>(file_of(ek));
        const Bitboard majors = board.pieces(make_piece(c, PieceType::Rook)) | board.pieces(make_piece(c, PieceType::Queen));
        for (int df = -1; df <= 1; ++df) {
            const int f = kf + df;
            if (f < 0 || f > 7) continue;
            const Bitboard fm = file_bb(static_cast<File>(f));
            if (!(op_pawns & fm)) psi[14] += static_cast<float>(popcount(majors & fm));
        }
        for (Bitboard b = board.pieces(make_piece(o, PieceType::Knight)) | board.pieces(make_piece(o, PieceType::Bishop)); b;)
            psi[15] += KH[static_cast<size_t>(pop_lsb(b))][e];
    }
    psi[16] = static_cast<float>(popcount(board.pieces(make_piece(c, PieceType::Queen))));

    // Passed pawns: potential, free path, and the king race on the king graph.
    const size_t ci = c == Color::White ? 0 : 1;
    int pot = 0, race_sum = 0;
    for (Bitboard b = my_pawns; b;) {
        const Square s = pop_lsb(b);
        if (EvalFeatures::PassedPawnMask[ci][static_cast<size_t>(s)] & op_pawns) continue;
        const int r = static_cast<int>(rank_of(s));
        const int rr = c == Color::White ? r : 7 - r;  // 1..6
        pot += rr * rr;
        const int f = static_cast<int>(file_of(s));
        const Square promo = static_cast<Square>(c == Color::White ? 56 + f : f);
        Bitboard path = file_bb(static_cast<File>(f));
        path &= c == Color::White ? ~((2ULL << static_cast<int>(s)) - 1) : ((1ULL << static_cast<int>(s)) - 1);
        if (!(path & occ)) psi[18] += static_cast<float>(rr);
        if (ek != Square::None && mk != Square::None) {
            const int race = std::clamp(cheb(ek, promo) - cheb(mk, promo), -4, 4);
            race_sum += race * rr;
        }
    }
    psi[17] = static_cast<float>(pot) / 6.0f;
    psi[19] = static_cast<float>(race_sum) / 6.0f;

    // Threat energy on the attack graph: value gradient along attack edges, and
    // the value of enemy pieces with no defending edge (integer tenths of a pawn).
    int energy10 = 0, hanging10 = 0;
    for (int t = 0; t < 5; ++t) {
        for (Bitboard b = board.pieces(make_piece(o, static_cast<PieceType>(t))); b;) {
            const Square s = pop_lsb(b);
            const Bitboard sb = square_bb(s);
            if (!(sb & my_all)) continue;
            int lowest = 1000;
            for (int a = 0; a < 6; ++a)
                if (att[0][a] & sb) { lowest = a == 5 ? 1000 : kValue10[a]; break; }
            if (lowest < kValue10[t]) energy10 += kValue10[t] - lowest;
            if (!(sb & op_all)) hanging10 += kValue10[t];
        }
    }
    psi[21] = static_cast<float>(energy10) / 10.0f;
    psi[22] = static_cast<float>(hanging10) / 10.0f;

    // Space: safe central squares in our half, counted twice behind our pawns.
    constexpr Bitboard CentreFiles = 0x3C3C3C3C3C3C3C3CULL;
    const Bitboard half = c == Color::White ? 0x00000000FFFFFF00ULL : 0x00FFFFFF00000000ULL;
    const Bitboard safe_sq = CentreFiles & half & ~my_pawns & ~att[1][0];
    Bitboard behind = my_pawns;
    if (c == Color::White) { behind |= behind >> 8; behind |= behind >> 16; }
    else { behind |= behind << 8; behind |= behind << 16; }
    psi[23] = static_cast<float>(popcount(safe_sq) + popcount(safe_sq & behind)) / 4.0f;

    // Pawn graph: connected components of the file-adjacency graph (islands).
    int files = 0;
    for (int f = 0; f < 8; ++f) if (my_pawns & file_bb(static_cast<File>(f))) files |= 1 << f;
    psi[24] = static_cast<float>(popcount(static_cast<Bitboard>(files & ~(files << 1))));

    auto npm = [&](Color s) {
        return 3.2f * popcount(board.pieces(make_piece(s, PieceType::Knight))) + 3.3f * popcount(board.pieces(make_piece(s, PieceType::Bishop)))
             + 5.0f * popcount(board.pieces(make_piece(s, PieceType::Rook))) + 9.0f * popcount(board.pieces(make_piece(s, PieceType::Queen)));
    };
    psi[25] = npm(c) / 10.0f;
    psi[26] = npm(o) / 10.0f;
    psi[27] = static_cast<float>(popcount(my_pawns)) / 4.0f;
    psi[32] = pawn_fiedler(my_pawns);

    // King activity: our king's wide-scale heat at every pawn on the board.
    if (mk != Square::None)
        for (Bitboard b = my_pawns | op_pawns; b;) psi[34] += s_king_heat2[static_cast<size_t>(mk)][static_cast<size_t>(pop_lsb(b))];

    // Unstoppable passers in pawn endings (rule of the square on the king graph).
    const bool op_pawn_ending = !(opp_npm_bb(board, o));
    if (op_pawn_ending && ek != Square::None) {
        const bool o_to_move = board.side_to_move() == o;
        for (Bitboard b = my_pawns; b;) {
            const Square s = pop_lsb(b);
            if (EvalFeatures::PassedPawnMask[ci][static_cast<size_t>(s)] & op_pawns) continue;
            const int r = static_cast<int>(rank_of(s)), f = static_cast<int>(file_of(s));
            const int rr = c == Color::White ? r : 7 - r;
            const Square promo = static_cast<Square>(c == Color::White ? 56 + f : f);
            Bitboard path = file_bb(static_cast<File>(f));
            path &= c == Color::White ? ~((2ULL << static_cast<int>(s)) - 1) : ((1ULL << static_cast<int>(s)) - 1);
            if (path & occ) continue;
            const int dp = (7 - rr) - (rr == 1 ? 1 : 0);
            if (cheb(ek, promo) - (o_to_move ? 1 : 0) > dp) psi[35] += static_cast<float>(rr);
        }
    }

    // Pins and discovered-check potential on the lines through the enemy king.
    if (ek != Square::None) {
        const Bitboard diag = board.pieces(make_piece(c, PieceType::Bishop)) | board.pieces(make_piece(c, PieceType::Queen));
        const Bitboard orth = board.pieces(make_piece(c, PieceType::Rook)) | board.pieces(make_piece(c, PieceType::Queen));
        Bitboard snipers = (AttackMasks::bishop_attacks(ek, EmptyBB) & diag) | (AttackMasks::rook_attacks(ek, EmptyBB) & orth);
        int pin10 = 0;
        while (snipers) {
            const Square s = pop_lsb(snipers);
            const Bitboard between = AttackMasks::between(s, ek) & occ;
            if (!between || (between & (between - 1))) continue;
            const Square bsq = lsb(between);
            const Piece bp = board.piece_at(bsq);
            if (color_of(bp) == o) pin10 += kValue10[static_cast<int>(piece_type_of(bp))];
            else psi[37] += 1.0f;
        }
        psi[36] = static_cast<float>(pin10) / 10.0f;
    }
}

namespace {
// Runtime layout: [region][mg/eg][feature, last = bias][plan padded to 8], so the
// eight plan values are updated together, one feature at a time.
alignas(32) float s_rt[KB][2][D + 1][LN];
}

void rebuild_runtime() {
    for (int k = 0; k < KB; ++k)
        for (int e = 0; e < 2; ++e)
            for (int d = 0; d <= D; ++d)
                for (int j = 0; j < LN; ++j)
                    s_rt[k][e][d][j] = j < M ? g_plans.w[k][j][e][d] : (d == D ? -1e9f : 0.0f);
}

float plan_value_arg(const float* psi, int region, int phase, int& arg) {
    const float pm = static_cast<float>(phase) / 24.0f, pe = 1.0f - pm;
    const auto& tm = s_rt[region][0];
    const auto& te = s_rt[region][1];
    alignas(32) float v[LN];
#if defined(__AVX2__) && defined(__FMA__)
    for (int l = 0; l < LN; l += 8) {
        __m256 vm = _mm256_load_ps(&tm[D][l]), ve = _mm256_load_ps(&te[D][l]);
        for (int d = 0; d < D; ++d) {
            const __m256 x = _mm256_set1_ps(psi[d]);
            vm = _mm256_fmadd_ps(_mm256_load_ps(&tm[d][l]), x, vm);
            ve = _mm256_fmadd_ps(_mm256_load_ps(&te[d][l]), x, ve);
        }
        _mm256_store_ps(&v[l], _mm256_fmadd_ps(vm, _mm256_set1_ps(pm), _mm256_mul_ps(ve, _mm256_set1_ps(pe))));
    }
#else
    float vm[LN], ve[LN];
    for (int j = 0; j < LN; ++j) { vm[j] = tm[D][j]; ve[j] = te[D][j]; }
    for (int d = 0; d < D; ++d)
        for (int j = 0; j < LN; ++j) { vm[j] += tm[d][j] * psi[d]; ve[j] += te[d][j] * psi[d]; }
    for (int j = 0; j < LN; ++j) v[j] = vm[j] * pm + ve[j] * pe;
#endif
    float best = v[0];
    arg = 0;
    for (int j = 1; j < LN; ++j)
        if (v[j] > best) { best = v[j]; arg = j; }
    return best;
}

float plan_value(const float* psi, int region, int phase) {
    int arg;
    return plan_value_arg(psi, region, phase, arg);
}

int plan_term_white(const Board& board) {
    static const float zero[D - DG] = {};
    return plan_term_white(board, zero, zero);
}

int plan_term_white(const Board& board, const float* groups_w, const float* groups_b) {
    float pw[D], pb[D];
    plan_features(board, Color::White, pw);
    plan_features(board, Color::Black, pb);
    for (int g = 0; g < D - DG; ++g) { pw[DG + g] = groups_w[g]; pb[DG + g] = groups_b[g]; }
    if (g_clamp)
        for (int d = 0; d < D; ++d) {
            pw[d] = std::clamp(pw[d], g_clamp_lo[d], g_clamp_hi[d]);
            pb[d] = std::clamp(pb[d], g_clamp_lo[d], g_clamp_hi[d]);
        }
    const int phase = std::min(24, board.game_phase());
    const float v = plan_value(pw, king_region(board, Color::White), phase) - plan_value(pb, king_region(board, Color::Black), phase);
    return static_cast<int>(std::lround(v * static_cast<float>(g_scale) / 100.0f));
}

bool load_weights(const std::string& path) {
    std::ifstream in(path);
    if (!in) return false;
    std::string key;
    int drop = 0;
    in >> key >> drop;
    if (key != "drop_king_safety") return false;
    PlanWeights w{};
    std::string tok;
    if (!(in >> tok)) return false;
    int groups = 0;
    if (tok == "groups") { in >> groups; if (!(in >> tok)) return false; }
    bool clamp = false;
    float lo[D], hi[D];
    bool have_first = false;
    float first = 0.0f;
    if (tok == "clamp") {
        clamp = true;
        for (float& x : lo) if (!(in >> x)) return false;
        for (float& x : hi) if (!(in >> x)) return false;
    } else {
        first = std::stof(tok);
        have_first = true;
    }
    for (auto& reg : w.w)
        for (auto& plan : reg)
            for (auto& ph : plan)
                for (float& x : ph) {
                    if (have_first) { x = first; have_first = false; continue; }
                    if (!(in >> x)) return false;
                }
    g_clamp = clamp;
    g_groups = groups != 0;
    for (int d = 0; d < D; ++d) { g_clamp_lo[d] = lo[d]; g_clamp_hi[d] = hi[d]; }
    g_plans = w;
    rebuild_runtime();
    g_drop_king_safety = drop != 0;
    g_enabled = true;
    return true;
}

bool save_weights(const std::string& path) {
    std::ofstream out(path);
    if (!out) return false;
    out << "drop_king_safety " << (g_drop_king_safety ? 1 : 0) << "\n";
    out << "groups " << (g_groups ? 1 : 0) << "\n";
    if (g_clamp) {
        out << "clamp";
        for (float x : g_clamp_lo) out << ' ' << x;
        for (float x : g_clamp_hi) out << ' ' << x;
        out << "\n";
    }
    for (auto& reg : g_plans.w)
        for (auto& plan : reg)
            for (auto& ph : plan) {
                for (float x : ph) out << x << ' ';
                out << '\n';
            }
    return bool(out);
}

} // namespace heavensgate::st
