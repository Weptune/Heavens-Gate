#include "spectral_tropical.hpp"
#include "eval_features.hpp"
#include "../board/board.hpp"
#include "../core/bitwise.hpp"
#include "../movegen/attack_masks.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>

namespace heavensgate::st {

PlanWeights g_plans{};
bool g_enabled = false;
bool g_drop_king_safety = false;

namespace {

using Heat = std::array<std::array<float, 64>, 64>;
Heat s_king_heat{}, s_knight_heat{};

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
    for (int i = 0; i < 64; ++i)
        for (int j = 0; j < 64; ++j) out[static_cast<size_t>(i)][static_cast<size_t>(j)] = static_cast<float>(H[i][j]);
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

constexpr float kValue[6] = {1.0f, 3.2f, 3.3f, 5.0f, 9.0f, 0.0f};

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
}

int king_region(const Board& board, Color c) {
    const Color o = ~c;
    const Square k = board.king_square(o);
    if (k == Square::None) return 3;
    const int r = static_cast<int>(rank_of(k)), f = static_cast<int>(file_of(k));
    const int rr = o == Color::White ? r : 7 - r;
    if (rr >= 2) return 3;
    if (f >= 5) return 0;
    if (f <= 2) return 1;
    return 2;
}

void plan_features(const Board& board, Color c, float* psi) {
    for (int i = 0; i < D; ++i) psi[i] = 0.0f;
    const Color o = ~c;
    const Bitboard occ = board.occupied();
    const Bitboard own = board.pieces(c), opp = board.pieces(o);
    const Bitboard my_pawns = board.pieces(make_piece(c, PieceType::Pawn));
    const Bitboard op_pawns = board.pieces(make_piece(o, PieceType::Pawn));
    const Square ek = board.king_square(o), mk = board.king_square(c);

    // Attack maps of both colours by piece type.
    Bitboard att[2][6]{};
    for (int side = 0; side < 2; ++side) {
        const Color s = side == 0 ? c : o;
        att[side][0] = pawn_attacks(board.pieces(make_piece(s, PieceType::Pawn)), s);
        for (Bitboard b = board.pieces(make_piece(s, PieceType::Knight)); b;) att[side][1] |= AttackMasks::knight_attacks(pop_lsb(b));
        for (Bitboard b = board.pieces(make_piece(s, PieceType::Bishop)); b;) att[side][2] |= AttackMasks::bishop_attacks(pop_lsb(b), occ);
        for (Bitboard b = board.pieces(make_piece(s, PieceType::Rook)); b;) att[side][3] |= AttackMasks::rook_attacks(pop_lsb(b), occ);
        for (Bitboard b = board.pieces(make_piece(s, PieceType::Queen)); b;) att[side][4] |= AttackMasks::queen_attacks(pop_lsb(b), occ);
        const Square k = board.king_square(s);
        if (k != Square::None) att[side][5] = AttackMasks::king_attacks(k);
    }
    const Bitboard my_all = att[0][0] | att[0][1] | att[0][2] | att[0][3] | att[0][4] | att[0][5];
    const Bitboard op_nok = att[1][0] | att[1][1] | att[1][2] | att[1][3] | att[1][4];
    const Bitboard op_all = op_nok | att[1][5];

    // King-attack group: heat-kernel proximity and king-zone flux.
    if (ek != Square::None) {
        const size_t e = static_cast<size_t>(ek);
        const auto& KH = s_king_heat;
        const auto& NH = s_knight_heat;
        for (Bitboard b = board.pieces(make_piece(c, PieceType::Knight)); b;) psi[0] += 8.0f * NH[static_cast<size_t>(pop_lsb(b))][e];
        for (Bitboard b = board.pieces(make_piece(c, PieceType::Bishop)); b;) psi[1] += 8.0f * KH[static_cast<size_t>(pop_lsb(b))][e];
        for (Bitboard b = board.pieces(make_piece(c, PieceType::Rook)); b;) psi[2] += 8.0f * KH[static_cast<size_t>(pop_lsb(b))][e];
        for (Bitboard b = board.pieces(make_piece(c, PieceType::Queen)); b;) psi[3] += 8.0f * KH[static_cast<size_t>(pop_lsb(b))][e];

        const Bitboard zone = AttackMasks::king_attacks(ek) | square_bb(ek);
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

        int units = 0, attackers = 0;
        auto count = [&](PieceType pt, int wgt, auto fn) {
            for (Bitboard b = board.pieces(make_piece(c, pt)); b;) {
                const Square s = pop_lsb(b);
                if (fn(s) & zone) { units += wgt; ++attackers; }
            }
        };
        count(PieceType::Knight, 3, [](Square s) { return AttackMasks::knight_attacks(s); });
        count(PieceType::Bishop, 3, [&](Square s) { return AttackMasks::bishop_attacks(s, occ); });
        count(PieceType::Rook, 5, [&](Square s) { return AttackMasks::rook_attacks(s, occ); });
        count(PieceType::Queen, 8, [&](Square s) { return AttackMasks::queen_attacks(s, occ); });
        psi[10] = static_cast<float>(units) / 4.0f;
        psi[11] = static_cast<float>(attackers);

        const size_t oi = o == Color::White ? 0 : 1;
        psi[12] = static_cast<float>(std::max(0, 3 - popcount(op_pawns & EvalFeatures::KingShieldMask[oi][e])));
        for (Bitboard b = my_pawns; b;) psi[13] += 8.0f * KH[static_cast<size_t>(pop_lsb(b))][e];

        const int kf = static_cast<int>(file_of(ek));
        const Bitboard majors = board.pieces(make_piece(c, PieceType::Rook)) | board.pieces(make_piece(c, PieceType::Queen));
        for (int df = -1; df <= 1; ++df) {
            const int f = kf + df;
            if (f < 0 || f > 7) continue;
            const Bitboard fm = file_bb(static_cast<File>(f));
            if (!(op_pawns & fm)) psi[14] += static_cast<float>(popcount(majors & fm));
        }
        for (Bitboard b = board.pieces(make_piece(o, PieceType::Knight)) | board.pieces(make_piece(o, PieceType::Bishop)); b;)
            psi[15] += 8.0f * KH[static_cast<size_t>(pop_lsb(b))][e];
    }
    psi[16] = static_cast<float>(popcount(board.pieces(make_piece(c, PieceType::Queen))));

    // Passed pawns: potential, free path, and the king race on the king graph.
    const size_t ci = c == Color::White ? 0 : 1;
    for (Bitboard b = my_pawns; b;) {
        const Square s = pop_lsb(b);
        if (EvalFeatures::PassedPawnMask[ci][static_cast<size_t>(s)] & op_pawns) continue;
        const int r = static_cast<int>(rank_of(s));
        const int rr = c == Color::White ? r : 7 - r;  // 1..6
        psi[17] += static_cast<float>(rr * rr) / 6.0f;
        const int f = static_cast<int>(file_of(s));
        const Square promo = static_cast<Square>(c == Color::White ? 56 + f : f);
        Bitboard path = file_bb(static_cast<File>(f));
        path &= c == Color::White ? ~((2ULL << static_cast<int>(s)) - 1) : ((1ULL << static_cast<int>(s)) - 1);
        if (!(path & occ)) psi[18] += static_cast<float>(rr);
        if (ek != Square::None && mk != Square::None) {
            const int race = std::clamp(cheb(ek, promo) - cheb(mk, promo), -4, 4);
            psi[19] += static_cast<float>(race * rr) / 6.0f;
        }
    }

    // Laplacian degrees: safe mobility of the pieces.
    const Bitboard mob_mask = ~own & ~att[1][0];
    int mob = 0;
    for (Bitboard b = board.pieces(make_piece(c, PieceType::Knight)); b;) mob += popcount(AttackMasks::knight_attacks(pop_lsb(b)) & mob_mask);
    for (Bitboard b = board.pieces(make_piece(c, PieceType::Bishop)); b;) mob += popcount(AttackMasks::bishop_attacks(pop_lsb(b), occ) & mob_mask);
    for (Bitboard b = board.pieces(make_piece(c, PieceType::Rook)); b;) mob += popcount(AttackMasks::rook_attacks(pop_lsb(b), occ) & mob_mask);
    for (Bitboard b = board.pieces(make_piece(c, PieceType::Queen)); b;) mob += popcount(AttackMasks::queen_attacks(pop_lsb(b), occ) & mob_mask);
    psi[20] = static_cast<float>(mob) / 4.0f;

    // Threat energy on the attack graph: value gradient along attack edges, and
    // the value of enemy pieces with no defending edge.
    for (int t = 0; t < 5; ++t) {
        for (Bitboard b = board.pieces(make_piece(o, static_cast<PieceType>(t))); b;) {
            const Square s = pop_lsb(b);
            const Bitboard sb = square_bb(s);
            if (!(sb & my_all)) continue;
            float lowest = 100.0f;
            for (int a = 0; a < 6; ++a)
                if (att[0][a] & sb) { lowest = a == 5 ? 100.0f : kValue[a]; break; }
            if (lowest < kValue[t]) psi[21] += kValue[t] - lowest;
            if (!(sb & op_all)) psi[22] += kValue[t];
        }
    }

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
}

float plan_value_arg(const float* psi, int region, int phase, int& arg) {
    const float pm = static_cast<float>(phase) / 24.0f, pe = 1.0f - pm;
    float best = -1e30f;
    arg = 0;
    for (int j = 0; j < M; ++j) {
        const float* wm = g_plans.w[region][j][0];
        const float* we = g_plans.w[region][j][1];
        float vm = wm[D], ve = we[D];
        for (int d = 0; d < D; ++d) { vm += wm[d] * psi[d]; ve += we[d] * psi[d]; }
        const float v = vm * pm + ve * pe;
        if (v > best) { best = v; arg = j; }
    }
    return best;
}

float plan_value(const float* psi, int region, int phase) {
    int arg;
    return plan_value_arg(psi, region, phase, arg);
}

int plan_term_white(const Board& board) {
    float pw[D], pb[D];
    plan_features(board, Color::White, pw);
    plan_features(board, Color::Black, pb);
    const int phase = std::min(24, board.game_phase());
    const float v = plan_value(pw, king_region(board, Color::White), phase) - plan_value(pb, king_region(board, Color::Black), phase);
    return static_cast<int>(std::lround(v));
}

bool load_weights(const std::string& path) {
    std::ifstream in(path);
    if (!in) return false;
    std::string key;
    int drop = 0;
    in >> key >> drop;
    if (key != "drop_king_safety") return false;
    PlanWeights w{};
    for (auto& reg : w.w)
        for (auto& plan : reg)
            for (auto& ph : plan)
                for (float& x : ph)
                    if (!(in >> x)) return false;
    g_plans = w;
    g_drop_king_safety = drop != 0;
    g_enabled = true;
    return true;
}

bool save_weights(const std::string& path) {
    std::ofstream out(path);
    if (!out) return false;
    out << "drop_king_safety " << (g_drop_king_safety ? 1 : 0) << "\n";
    for (auto& reg : g_plans.w)
        for (auto& plan : reg)
            for (auto& ph : plan) {
                for (float x : ph) out << x << ' ';
                out << '\n';
            }
    return bool(out);
}

} // namespace heavensgate::st
