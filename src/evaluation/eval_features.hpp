#pragma once

#include "../core/types.hpp"
#include "../board/board.hpp"

namespace heavensgate {

struct ScorePair {
    int mg{0};
    int eg{0};

    constexpr ScorePair() = default;
    constexpr ScorePair(int m, int e) : mg(m), eg(e) {}

    constexpr ScorePair operator+(const ScorePair& o) const noexcept {
        return ScorePair(mg + o.mg, eg + o.eg);
    }
    constexpr ScorePair operator-(const ScorePair& o) const noexcept {
        return ScorePair(mg - o.mg, eg - o.eg);
    }
    constexpr ScorePair& operator+=(const ScorePair& o) noexcept {
        mg += o.mg;
        eg += o.eg;
        return *this;
    }
    constexpr ScorePair& operator-=(const ScorePair& o) noexcept {
        mg -= o.mg;
        eg -= o.eg;
        return *this;
    }
};

class EvalFeatures {
public:
    static std::array<Bitboard, 64> PassedPawnMask[2];
    static std::array<Bitboard, 64> OutpostMask[2];
    static std::array<Bitboard, 8>  IsolatedPawnMask;
    static std::array<int, 32>      KingDangerTable;
    static std::array<Bitboard, 64> KingShieldMask[2];
    static std::array<Bitboard, 64> KingAdjacentFilesMask;

    static void init();

    static ScorePair evaluate_pawn_structure(const Board& board, Color side);
    static ScorePair evaluate_passed_pawns(const Board& board, Color side);
    static ScorePair evaluate_passed_extras(const Board& board, Color side);
    static ScorePair evaluate_king_safety(const Board& board, Color side);
    static ScorePair evaluate_piece_activity(const Board& board, Color side);
    static ScorePair evaluate_threats(const Board& board, Color side);
    static ScorePair evaluate_mobility(const Board& board, Color side);
    static ScorePair evaluate_material_imbalances(const Board& board, Color side);
    // Side-to-move relative tropical threat term (see eval_params.hpp).
    static ScorePair evaluate_stm_threats(const Board& board);
    // Largest and second largest threat against side `victim` (pawn units).
    static void tropical_threats(const Board& board, Color victim, int& t1, int& t2);
};

} // namespace heavensgate
