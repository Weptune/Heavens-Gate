// Heaven's Gate spectral-tropical plan-layer trainer.
//
// The evaluation is  E = B + P(psi_w, k_w) - P(psi_b, k_b),  where B is the base
// (placement, mobility, pawn graph, threats; optionally without the classical
// king-safety terms) and P is the tropical plan polynomial of spectral_tropical.hpp,
//     P(psi, k) = max_j ( b_kj + a_kj . psi ),  tapered by phase.
// Training replaces the max by the log-sum-exp  tau * log sum_j exp(v_j / tau),
// annealing tau towards 0 so the trained polynomial is the hard max the engine runs.
// The base is frozen: only the plan coefficients are fitted.
//
//   tune_st --extract <out.bin> <data>...      compute base values and plan features
//   tune_st --train <in.bin> --out <weights>   fit the plan layer
//           [--drop-ks] [--epochs 12] [--lr 0.002] [--l2 1e-4] [--tau0 40] [--tau1 2]
// Data lines: "FEN|white score".
#include "../src/board/board.hpp"
#include "../src/core/zobrist.hpp"
#include "../src/evaluation/eval.hpp"
#include "../src/evaluation/eval_params.hpp"
#include "../src/evaluation/spectral_tropical.hpp"
#include "../src/evaluation/pst.hpp"
#include "../src/movegen/movegen.hpp"
#include "../src/movegen/move_list.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>
#if defined(_OPENMP)
#include <omp.h>
#endif

using namespace heavensgate;
using st::D; using st::M; using st::KB;

namespace {

constexpr int NG = 9;  // classical term groups
const char* kGroup[NG] = {"matpst", "pawns", "passed", "ks", "activity", "threats", "mobility", "imbalance", "passx"};
struct Rec {
    float y, base_full, base_noks;
    float g_mg[NG], g_eg[NG];  // white - black, per group
    float psi_w[D], psi_b[D];
    uint8_t phase, reg_w, reg_b, scale;
    int8_t stm, npc, pad[2];
    uint8_t pc[32], sq[32];  // piece (type + 6 * colour) and square, for placement training
};

// White-relative unrounded evaluation of the classical terms, with or without king safety.
double base_eval(const Board& b, bool ks) {
    const int phase = std::min(24, b.game_phase());
    auto totals = [&](Color c) {
        ScorePair pos = EvalFeatures::evaluate_pawn_structure(b, c) + EvalFeatures::evaluate_passed_pawns(b, c)
                      + EvalFeatures::evaluate_piece_activity(b, c) + EvalFeatures::evaluate_threats(b, c)
                      + EvalFeatures::evaluate_mobility(b, c) + EvalFeatures::evaluate_material_imbalances(b, c)
                      + EvalFeatures::evaluate_passed_extras(b, c);
        if (ks) pos += EvalFeatures::evaluate_king_safety(b, c);
        return ScorePair(b.mg_material(c) + b.mg_pst(c) + pos.mg, b.eg_material(c) + b.eg_pst(c) + pos.eg);
    };
    const ScorePair w = totals(Color::White), k = totals(Color::Black);
    const int mg = w.mg - k.mg, eg = w.eg - k.eg;
    const double tempo = (g_eval_params.tempo_mg * phase + g_eval_params.tempo_eg * (24 - phase)) / 24.0;
    return (mg * double(phase) + eg * (Evaluator::eg_scale(b, eg) / 64.0) * (24 - phase)) / 24.0
         + (b.side_to_move() == Color::White ? tempo : -tempo);
}

int extract(const std::string& out, const std::vector<std::string>& data) {
    std::vector<std::string> lines;
    for (const auto& path : data) {
        std::ifstream in(path); std::string line;
        while (std::getline(in, line)) if (line.find('|') != std::string::npos) lines.push_back(line);
    }
    std::vector<Rec> recs(lines.size());
    std::vector<uint8_t> ok(lines.size(), 0);
    auto t0 = std::chrono::steady_clock::now();
#pragma omp parallel for schedule(dynamic, 1024)
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto bar = lines[i].find('|');
        Board b; b.load_fen(lines[i].substr(0, bar));
        if (MoveGenerator::in_check(b, b.side_to_move())) continue;
        Rec& r = recs[i]; r = Rec{};
        r.y = std::stof(lines[i].substr(bar + 1));
        r.base_full = static_cast<float>(base_eval(b, true));
        r.base_noks = static_cast<float>(base_eval(b, false));
        st::plan_features(b, Color::White, r.psi_w);
        st::plan_features(b, Color::Black, r.psi_b);
        r.phase = static_cast<uint8_t>(std::min(24, b.game_phase()));
        r.stm = b.side_to_move() == Color::White ? 1 : -1;
        for (int s2 = 0; s2 < 64 && r.npc < 32; ++s2) {
            const Piece p = b.piece_at(static_cast<Square>(s2));
            if (p == Piece::None) continue;
            r.pc[r.npc] = static_cast<uint8_t>(static_cast<int>(piece_type_of(p)) + (color_of(p) == Color::White ? 0 : 6));
            r.sq[r.npc] = static_cast<uint8_t>(s2); ++r.npc;
        }
        int eg_total = 0;
        for (int side = 0; side < 2; ++side) {
            const Color c = side ? Color::Black : Color::White; const float sg = side ? -1.0f : 1.0f;
            const ScorePair gs[NG] = {ScorePair(b.mg_material(c) + b.mg_pst(c), b.eg_material(c) + b.eg_pst(c)),
                EvalFeatures::evaluate_pawn_structure(b, c), EvalFeatures::evaluate_passed_pawns(b, c),
                EvalFeatures::evaluate_king_safety(b, c), EvalFeatures::evaluate_piece_activity(b, c),
                EvalFeatures::evaluate_threats(b, c), EvalFeatures::evaluate_mobility(b, c),
                EvalFeatures::evaluate_material_imbalances(b, c), EvalFeatures::evaluate_passed_extras(b, c)};
            for (int g = 0; g < NG; ++g) { r.g_mg[g] += sg * gs[g].mg; r.g_eg[g] += sg * gs[g].eg; eg_total += int(sg) * gs[g].eg; }
        }
        r.scale = static_cast<uint8_t>(Evaluator::eg_scale(b, eg_total));
        // Classical group scores as plan inputs (slots DG..DG+6): pawns, passed, activity,
        // threats, mobility, imbalance, passed extras, tapered, in pawns.
        for (int side = 0; side < 2; ++side) {
            const Color c = side ? Color::Black : Color::White;
            float* psi = side ? r.psi_b : r.psi_w;
            const ScorePair gs[7] = {EvalFeatures::evaluate_pawn_structure(b, c), EvalFeatures::evaluate_passed_pawns(b, c),
                EvalFeatures::evaluate_piece_activity(b, c), EvalFeatures::evaluate_threats(b, c), EvalFeatures::evaluate_mobility(b, c),
                EvalFeatures::evaluate_material_imbalances(b, c), EvalFeatures::evaluate_passed_extras(b, c)};
            for (int g = 0; g < 7; ++g) psi[st::DG + g] = (gs[g].mg * r.phase + gs[g].eg * (24 - r.phase)) / 2400.0f;
        }
        r.reg_w = static_cast<uint8_t>(st::king_region(b, Color::White));
        r.reg_b = static_cast<uint8_t>(st::king_region(b, Color::Black));
        ok[i] = 1;
    }
    std::ofstream o(out, std::ios::binary);
    size_t n = 0;
    for (size_t i = 0; i < recs.size(); ++i) if (ok[i]) { o.write(reinterpret_cast<const char*>(&recs[i]), sizeof(Rec)); ++n; }
    std::cout << "[ST] extracted " << n << " of " << lines.size() << " positions in "
              << std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() << " s\n";
    return 0;
}

// 1-step move graph of each piece type on the board: pawns and rooks orthogonal
// neighbours, bishops diagonal neighbours, knights knight moves, queens and kings
// all eight neighbours.
const std::vector<int>& move_graph(int t, int q) {
    static std::vector<int> g[6][64];
    static bool init = false;
    if (!init) {
        init = true;
        for (int tt = 0; tt < 6; ++tt) for (int s = 0; s < 64; ++s) {
            const int r = s / 8, f = s % 8;
            for (int dr = -2; dr <= 2; ++dr) for (int df = -2; df <= 2; ++df) {
                if (!dr && !df) continue;
                const int rr = r + dr, ff = f + df;
                if (rr < 0 || rr > 7 || ff < 0 || ff > 7) continue;
                const int ad = std::abs(dr), af = std::abs(df);
                bool e = false;
                if (tt == 1) e = (ad == 1 && af == 2) || (ad == 2 && af == 1);
                else if (ad <= 1 && af <= 1) e = tt == 2 ? (ad == 1 && af == 1) : (tt == 0 || tt == 3) ? (ad + af == 1) : true;
                if (e) g[tt][s].push_back(rr * 8 + ff);
            }
        }
    }
    return g[t][q];
}

double sigmoid(double e, double K) { return 1.0 / (1.0 + std::exp(-K * e * std::log(10.0) / 400.0)); }

struct Model { float w[KB][M][2][D + 1]; };

// Smoothed plan value and its softmax weights.
inline double plan_lse(const Model& m, const float* psi, int reg, int phase, double tau, double* p) {
    const double pm = phase / 24.0, pe = 1.0 - pm;
    double v[M], vmax = -1e300;
    for (int j = 0; j < M; ++j) {
        const float* wm = m.w[reg][j][0]; const float* we = m.w[reg][j][1];
        double vm = wm[D], ve = we[D];
        for (int d = 0; d < D; ++d) { vm += wm[d] * psi[d]; ve += we[d] * psi[d]; }
        v[j] = vm * pm + ve * pe;
        vmax = std::max(vmax, v[j]);
    }
    if (tau <= 0) {
        int arg = 0; for (int j = 1; j < M; ++j) if (v[j] > v[arg]) arg = j;
        if (p) for (int j = 0; j < M; ++j) p[j] = j == arg;
        return vmax;
    }
    double s = 0;
    for (int j = 0; j < M; ++j) { p[j] = std::exp((v[j] - vmax) / tau); s += p[j]; }
    for (int j = 0; j < M; ++j) p[j] /= s;
    return vmax + tau * std::log(s);
}

int train(const std::string& in_path, const std::string& out_path, bool drop_ks, const std::string& drop, int epochs, double lr, double l2,
          double tau0, double tau1, int threads, uint32_t seed, const std::vector<size_t>& segs, double ldev, bool use_clamp, const std::string& init_weights, double k_fixed, int mplans, std::vector<int> zero_feats, bool group_init, bool train_pst, double lprox, double ldir, double qlr) {
    std::ifstream in(in_path, std::ios::binary);
    std::vector<Rec> recs;
    Rec r;
    while (in.read(reinterpret_cast<char*>(&r), sizeof(Rec))) recs.push_back(r);
    std::vector<uint32_t> tr, va;
    for (uint32_t i = 0; i < recs.size(); ++i) ((i * 2654435761u) % 100 < 5 ? va : tr).push_back(i);
    std::cout << "[ST] " << recs.size() << " positions (" << tr.size() << " train, " << va.size() << " val), drop_ks=" << drop_ks << "\n";
    if (drop.find("ks") != std::string::npos) drop_ks = true;  // the engine flag must match the fitted base
    bool keep[NG]; for (int g = 0; g < NG; ++g) keep[g] = drop.find(kGroup[g]) == std::string::npos && !(drop_ks && g == 3);
    std::vector<float> basev(recs.size());
    for (size_t i = 0; i < recs.size(); ++i) {
        const Rec& x = recs[i]; double mg = 0, eg = 0;
        for (int g = 0; g < NG; ++g) if (keep[g]) { mg += x.g_mg[g]; eg += x.g_eg[g]; }
        const double tempo = (g_eval_params.tempo_mg * x.phase + g_eval_params.tempo_eg * (24 - x.phase)) / 24.0;
        basev[i] = static_cast<float>((mg * x.phase + eg * (x.scale / 64.0) * (24 - x.phase)) / 24.0 + x.stm * tempo);
    }
    std::cout << "[ST] dropped groups:"; for (int g = 0; g < NG; ++g) if (!keep[g]) std::cout << ' ' << kGroup[g]; std::cout << "\n";
    // Placement (material + piece-square tables) as trainable parameters Q[t][e][sq]
    // (material folded into every square), white-relative squares.
    static const std::array<int, 64>* kTab[6][2] = {{&PST::PawnMG, &PST::PawnEG}, {&PST::KnightMG, &PST::KnightEG}, {&PST::BishopMG, &PST::BishopEG},
                                                    {&PST::RookMG, &PST::RookEG}, {&PST::QueenMG, &PST::QueenEG}, {&PST::KingMG, &PST::KingEG}};
    const int kMat[6][2] = {{g_eval_params.pawn_mg, g_eval_params.pawn_eg}, {g_eval_params.knight_mg, g_eval_params.knight_eg},
                            {g_eval_params.bishop_mg, g_eval_params.bishop_eg}, {g_eval_params.rook_mg, g_eval_params.rook_eg},
                            {g_eval_params.queen_mg, g_eval_params.queen_eg}, {0, 0}};
    constexpr size_t NQ = 6 * 2 * 64;
    std::vector<double> Q(NQ), Q0(NQ), qm(NQ, 0), qv(NQ, 0);
    for (int t = 0; t < 6; ++t) for (int e = 0; e < 2; ++e) for (int q = 0; q < 64; ++q)
        Q[(t * 2 + e) * 64 + q] = Q0[(t * 2 + e) * 64 + q] = kMat[t][e] + (*kTab[t][e])[static_cast<size_t>(q)];
    auto placement_raw = [&](const Rec& x, double& mg, double& eg) {
        mg = eg = 0;
        for (int k = 0; k < x.npc; ++k) {
            const int t = x.pc[k] % 6; const bool white = x.pc[k] < 6; const int q = white ? x.sq[k] : (x.sq[k] ^ 56);
            const double sg = white ? 1.0 : -1.0;
            mg += sg * Q[(t * 2 + 0) * 64 + q]; eg += sg * Q[(t * 2 + 1) * 64 + q];
        }
    };
    if (train_pst) {
        // basev keeps everything but placement; placement comes from Q.
        for (size_t i = 0; i < recs.size(); ++i) {
            const Rec& x = recs[i];
            double mg = 0, eg = 0;
            for (int g = 0; g < NG; ++g) if (keep[g]) { mg += x.g_mg[g]; eg += x.g_eg[g]; }
            mg -= x.g_mg[0]; eg -= x.g_eg[0];  // group 0 = material + PST
            const double tempo = (g_eval_params.tempo_mg * x.phase + g_eval_params.tempo_eg * (24 - x.phase)) / 24.0;
            basev[i] = static_cast<float>((mg * x.phase + eg * (x.scale / 64.0) * (24 - x.phase)) / 24.0 + x.stm * tempo);
        }
        std::cout << "[ST] training placement (prox " << lprox << ", dirichlet " << ldir << ")\n";
    }
    auto base = [&](const Rec& x) {
        double b = basev[&x - recs.data()];
        if (train_pst) { double mg, eg; placement_raw(x, mg, eg); b += (mg * x.phase + eg * (x.scale / 64.0) * (24 - x.phase)) / 24.0; }
        return b;
    };

    // Fit K on the full classical evaluation.
    auto loss_base = [&](double K, const std::vector<uint32_t>& idx, bool full) {
        double s = 0;
        for (uint32_t i : idx) { const double e = full ? recs[i].base_full : base(recs[i]); const double d = sigmoid(e, K) - recs[i].y; s += d * d; }
        return s / idx.size();
    };
    double lo = 0.3, hi = 2.5;
    for (int it = 0; it < 60; ++it) {
        const double a = lo + (hi - lo) * 0.382, b = lo + (hi - lo) * 0.618;
        if (loss_base(a, tr, true) < loss_base(b, tr, true)) hi = b; else lo = a;
    }
    const double K = k_fixed > 0 ? k_fixed : 0.5 * (lo + hi);
    std::cout << "[ST] K=" << K << "  val loss: full HCE " << loss_base(K, va, true) << ", base used " << loss_base(K, va, false) << "\n";

    // Feature box from the training set (0.05% / 99.95% quantiles), applied to every record.
    float flo[D], fhi[D];
    {
        std::vector<float> col; col.reserve(2 * tr.size() / 10 + 2);
        for (int d = 0; d < D; ++d) {
            col.clear();
            for (size_t t = 0; t < tr.size(); t += 10) { col.push_back(recs[tr[t]].psi_w[d]); col.push_back(recs[tr[t]].psi_b[d]); }
            std::sort(col.begin(), col.end());
            flo[d] = col[size_t(0.0005 * (col.size() - 1))]; fhi[d] = col[size_t(0.9995 * (col.size() - 1))];
        }
        if (use_clamp)
            for (auto& x : recs)
                for (int d = 0; d < D; ++d) { x.psi_w[d] = std::clamp(x.psi_w[d], flo[d], fhi[d]); x.psi_b[d] = std::clamp(x.psi_b[d], flo[d], fhi[d]); }
    }
    for (int d : zero_feats) { flo[d] = fhi[d] = 0.0f; for (auto& x : recs) { x.psi_w[d] = 0.0f; x.psi_b[d] = 0.0f; } }
    if (!zero_feats.empty()) use_clamp = true;  // the engine must zero them too
    Model m{}; std::mt19937 rng(seed); std::normal_distribution<float> nd(0.0f, 1.0f);
    for (auto& reg : m.w) for (auto& pl : reg) for (auto& ph : pl) { for (int d = 0; d < D; ++d) ph[d] = 0.5f * nd(rng); ph[D] = 5.0f * nd(rng); }
    if (group_init) for (auto& reg : m.w) for (auto& pl : reg) for (auto& ph : pl) for (int d = st::DG; d < D; ++d) ph[d] = 100.0f + 2.0f * nd(rng);
    auto disable_plans = [&] { for (auto& reg : m.w) for (int j = mplans; j < M; ++j) for (auto& ph : reg[j]) { for (int d = 0; d < D; ++d) ph[d] = 0.0f; ph[D] = -1e6f; } };
    disable_plans();
    constexpr size_t NP = sizeof(Model) / sizeof(float);
    std::vector<double> mom(NP, 0), vel(NP, 0);
    float* W = &m.w[0][0][0][0];

    auto evaluate = [&](const std::vector<uint32_t>& idx, double tau) {
        double s = 0;
#pragma omp parallel for reduction(+ : s)
        for (size_t t = 0; t < idx.size(); ++t) {
            const Rec& x = recs[idx[t]]; double p[M];
            const double e = base(x) + plan_lse(m, x.psi_w, x.reg_w, x.phase, tau, p) - plan_lse(m, x.psi_b, x.reg_b, x.phase, tau, p);
            const double d = sigmoid(e, K) - x.y; s += d * d;
        }
        return s / idx.size();
    };

    if (!init_weights.empty()) {
        if (!st::load_weights(init_weights)) { std::cerr << "cannot load " << init_weights << "\n"; return 1; }
        std::memcpy(&m, &st::g_plans, sizeof(Model));
        if (epochs == 0) {
            double s = 0;
            for (size_t i = 0; i < recs.size(); ++i) {
                Rec x = recs[i]; double p[M];
                if (st::g_clamp) for (int d = 0; d < D; ++d) { x.psi_w[d] = std::clamp(x.psi_w[d], st::g_clamp_lo[d], st::g_clamp_hi[d]); x.psi_b[d] = std::clamp(x.psi_b[d], st::g_clamp_lo[d], st::g_clamp_hi[d]); }
                const double e = base(recs[i]) + plan_lse(m, x.psi_w, x.reg_w, x.phase, 0.0, p) - plan_lse(m, x.psi_b, x.reg_b, x.phase, 0.0, p);
                const double d = sigmoid(e, K) - x.y; s += d * d;
            }
            std::cout << "[ST] loss of " << init_weights << " on all " << recs.size() << ": " << s / recs.size() << "\n";
            return 0;
        }
    }
    const size_t batch = 16384;
    const double ln10 = std::log(10.0);
    size_t step = 0;
    const size_t total_steps = size_t(epochs) * ((tr.size() + batch - 1) / batch);
    for (int ep = 0; ep < epochs; ++ep) {
        std::shuffle(tr.begin(), tr.end(), rng);
        for (size_t b0 = 0; b0 < tr.size(); b0 += batch, ++step) {
            const double frac = double(step) / double(total_steps);
            const double tau = tau0 * std::pow(tau1 / tau0, frac);
            const size_t b1 = std::min(tr.size(), b0 + batch);
            std::vector<double> grad(NP, 0.0);
            std::vector<double> gq(NQ, 0.0);
#pragma omp parallel
            {
                std::vector<double> g(NP, 0.0), g2(train_pst ? NQ : 0, 0.0);
#pragma omp for nowait
                for (size_t t = b0; t < b1; ++t) {
                    const Rec& x = recs[tr[t]]; double pw[M], pb[M];
                    const double e = base(x) + plan_lse(m, x.psi_w, x.reg_w, x.phase, tau, pw) - plan_lse(m, x.psi_b, x.reg_b, x.phase, tau, pb);
                    const double s = sigmoid(e, K);
                    const double dE = 2.0 * (s - x.y) * s * (1.0 - s) * K * ln10 / 400.0;
                    const double pm = x.phase / 24.0, pe = 1.0 - pm;
                    if (train_pst) {
                        const double wm = dE * pm, we = dE * pe * (x.scale / 64.0);
                        for (int k = 0; k < x.npc; ++k) {
                            const int t = x.pc[k] % 6; const bool white = x.pc[k] < 6; const int q = white ? x.sq[k] : (x.sq[k] ^ 56);
                            const double sg = white ? 1.0 : -1.0;
                            g2[(t * 2 + 0) * 64 + q] += sg * wm; g2[(t * 2 + 1) * 64 + q] += sg * we;
                        }
                    }
                    for (int side = 0; side < 2; ++side) {
                        const float* psi = side ? x.psi_b : x.psi_w; const int reg = side ? x.reg_b : x.reg_w;
                        const double* p = side ? pb : pw; const double sg = side ? -dE : dE;
                        for (int j = 0; j < M; ++j) {
                            if (p[j] < 1e-9) continue;
                            const double c = sg * p[j];
                            const size_t om = ((size_t(reg) * M + j) * 2 + 0) * (D + 1), oe = om + (D + 1);
                            for (int d = 0; d < D; ++d) { g[om + d] += c * pm * psi[d]; g[oe + d] += c * pe * psi[d]; }
                            g[om + D] += c * pm; g[oe + D] += c * pe;
                        }
                    }
                }
#pragma omp critical
                {
                    for (size_t k = 0; k < NP; ++k) grad[k] += g[k];
                    for (size_t k = 0; k < g2.size(); ++k) gq[k] += g2[k];
                }
            }
            if (train_pst) {
                // Placement update: data gradient, proximal pull to the classical tables,
                // and Dirichlet energy Q^T L Q of each table on its piece's move graph.
                for (int t = 0; t < 6; ++t) for (int e = 0; e < 2; ++e) for (int q = 0; q < 64; ++q) {
                    const size_t k = (t * 2 + e) * 64 + q;
                    if (t == 0 && (q < 8 || q >= 56)) continue;
                    double lap = 0;
                    for (int nb : move_graph(t, q)) if (!(t == 0 && (nb < 8 || nb >= 56))) lap += Q[k] - Q[(t * 2 + e) * 64 + nb];
                    const double gk = gq[k] / double(b1 - b0) + lprox * (Q[k] - Q0[k]) + ldir * lap;
                    qm[k] = 0.9 * qm[k] + 0.1 * gk; qv[k] = 0.999 * qv[k] + 0.001 * gk * gk;
                    const double mh = qm[k] / (1 - std::pow(0.9, double(step + 1))), vh = qv[k] / (1 - std::pow(0.999, double(step + 1)));
                    Q[k] -= qlr * lr * (frac < 0.8 ? 1.0 : 0.2 + 0.8 * (1.0 - frac) / 0.2) * mh / (std::sqrt(vh) + 1e-12);
                }
            }
            const double inv = 1.0 / double(b1 - b0);
            const double lr_t = lr * (frac < 0.8 ? 1.0 : 0.2 + 0.8 * (1.0 - frac) / 0.2);
            // Penalties: l2 on every coefficient, ldev on each plan's deviation from the
            // mean plan of its region (keeps the plans close to one shared linear form).
            std::vector<double> mean((size_t)KB * 2 * (D + 1), 0.0);
            for (int k = 0; k < KB; ++k) for (int j = 0; j < M; ++j) for (int e = 0; e < 2; ++e) for (int d = 0; d <= D; ++d)
                mean[(size_t(k) * 2 + e) * (D + 1) + d] += m.w[k][j][e][d] / double(M);
            for (size_t k = 0; k < NP; ++k) {
                const bool is_bias = (k % (D + 1)) == size_t(D);
                const size_t d = k % (D + 1), e = (k / (D + 1)) % 2, reg = k / (size_t(M) * 2 * (D + 1));
                const double dev = W[k] - mean[(reg * 2 + e) * (D + 1) + d];
                const double gk = grad[k] * inv + (is_bias ? 0.0 : l2 * W[k] + ldev * dev);
                mom[k] = 0.9 * mom[k] + 0.1 * gk;
                vel[k] = 0.999 * vel[k] + 0.001 * gk * gk;
                const double mh = mom[k] / (1 - std::pow(0.9, double(step + 1))), vh = vel[k] / (1 - std::pow(0.999, double(step + 1)));
                W[k] -= static_cast<float>(lr_t * mh / (std::sqrt(vh) + 1e-12));
            }
            if (mplans < M) disable_plans();
        }
        const double tau_now = tau0 * std::pow(tau1 / tau0, double(step) / double(total_steps));
        std::cout << "[ST] epoch " << ep + 1 << " tau " << tau_now << " val(lse) " << evaluate(va, tau_now)
                  << " val(max) " << evaluate(va, 0.0) << " train(max) " << evaluate(std::vector<uint32_t>(tr.begin(), tr.begin() + std::min<size_t>(tr.size(), 200000)), 0.0) << "\n" << std::flush;
    }
    // Validation loss by data segment (--seg a,b,... index boundaries), base vs model.
    if (!segs.empty()) {
        std::vector<size_t> bnd = segs; bnd.insert(bnd.begin(), 0); bnd.push_back(recs.size());
        for (size_t sgi = 0; sgi + 1 < bnd.size(); ++sgi) {
            double sb = 0, sm = 0, sf = 0; size_t n = 0;
            for (uint32_t i : va) {
                if (i < bnd[sgi] || i >= bnd[sgi + 1]) continue;
                const Rec& x = recs[i]; double p[M];
                const double em = base(x) + plan_lse(m, x.psi_w, x.reg_w, x.phase, 0.0, p) - plan_lse(m, x.psi_b, x.reg_b, x.phase, 0.0, p);
                const double db = sigmoid(base(x), K) - x.y, dm = sigmoid(em, K) - x.y, df = sigmoid(x.base_full, K) - x.y;
                sb += db * db; sm += dm * dm; sf += df * df; ++n;
            }
            std::cout << "[ST] segment " << sgi << " (" << n << " val): full HCE " << sf / n << "  base " << sb / n << "  model " << sm / n << "\n";
        }
    }
    // Plan usage statistics (hard max) on the validation set.
    long use[KB][M] = {};
    for (uint32_t i : va) {
        int a; (void)a; double p[M];
        plan_lse(m, recs[i].psi_w, recs[i].reg_w, recs[i].phase, 0.0, p);
        for (int j = 0; j < M; ++j) if (p[j] > 0.5) use[recs[i].reg_w][j]++;
    }
    for (int k = 0; k < KB; ++k) { std::cout << "[ST] region " << k << " plan use:"; for (int j = 0; j < M; ++j) std::cout << ' ' << use[k][j]; std::cout << "\n"; }
    std::memcpy(&st::g_plans, &m, sizeof(Model));
    st::g_clamp = use_clamp;
    st::g_groups = group_init;
    for (int d = 0; d < D; ++d) { st::g_clamp_lo[d] = flo[d]; st::g_clamp_hi[d] = fhi[d]; }
    st::g_drop_king_safety = drop_ks;
    st::save_weights(out_path);
    if (train_pst) {
        std::ofstream o(out_path + ".pst");
        for (int t = 0; t < 6; ++t) for (int e = 0; e < 2; ++e) { for (int q = 0; q < 64; ++q) o << std::lround(Q[(t * 2 + e) * 64 + q]) << ' '; o << "\n"; }
        double dmax = 0; for (size_t k = 0; k < NQ; ++k) dmax = std::max(dmax, std::abs(Q[k] - Q0[k]));
        std::cout << "[ST] placement written to " << out_path << ".pst (max change " << dmax << " cp)\n";
    }
    std::cout << "[ST] wrote " << out_path << "\n";
    (void)threads;
    return 0;
}

} // namespace

int bench(const std::string& data, const std::string& weights) {
    std::vector<Board> boards; std::ifstream in(data); std::string line;
    while (boards.size() < 4000 && std::getline(in, line)) { Board b; b.load_fen(line.substr(0, line.find('|'))); boards.push_back(b); }
    auto run = [&](const char* name, auto fn) {
        long sum = 0; auto t0 = std::chrono::steady_clock::now();
        for (int rep = 0; rep < 50; ++rep) for (const auto& b : boards) sum += fn(b);
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / (50.0 * boards.size());
        std::cout << name << ": " << ns << " ns/eval (checksum " << sum << ")\n";
    };
    Evaluator::set_mode(EvalMode::MasterPositional);
    run("hce eval", [](const Board& b) { Evaluator::reset_incremental_cache(); return Evaluator::evaluate_fast(b); });
    run("hce eval (pawn hash warm)", [](const Board& b) { return Evaluator::evaluate_fast(b); });
    st::load_weights(weights); Evaluator::set_mode(EvalMode::SpectralTropical);
    run("spectral eval", [](const Board& b) { return Evaluator::evaluate_fast(b); });
    float psi[D];
    run("plan features x2", [&](const Board& b) { st::plan_features(b, Color::White, psi); st::plan_features(b, Color::Black, psi); return int(psi[0]); });
    run("plan term", [](const Board& b) { return st::plan_term_white(b); });
    return 0;
}

// Plan-term magnitude on data positions and on positions two random plies later
// (closer to what a search visits).
int diag(const std::string& data, const std::string& weights) {
    if (!st::load_weights(weights)) { std::cerr << "cannot load " << weights << "\n"; return 1; }
    std::ifstream in(data); std::string line; std::mt19937 rng(5);
    std::vector<double> a, b;
    int n = 0;
    while (n < 20000 && std::getline(in, line)) {
        if (rng() % 50) continue;
        Board bd; bd.load_fen(line.substr(0, line.find('|')));
        a.push_back(std::abs(st::plan_term_white(bd)));
        for (int ply = 0; ply < 2; ++ply) {
            MoveList ml; MoveGenerator::generate_legal_moves(bd, ml);
            if (ml.size() == 0) break;
            bd.make_move(ml[rng() % ml.size()]);
        }
        b.push_back(std::abs(st::plan_term_white(bd)));
        ++n;
    }
    auto rep = [](const char* name, std::vector<double> v) {
        std::sort(v.begin(), v.end()); double s = 0; for (double x : v) s += x;
        std::cout << name << ": mean " << s / v.size() << "  p90 " << v[v.size() * 9 / 10] << "  p99 " << v[v.size() * 99 / 100] << "  max " << v.back() << "\n";
    };
    rep("|plan term| data     ", a);
    rep("|plan term| +2 random", b);
    return 0;
}

// Engine eval (spectral mode, loaded weights) against the trainer's model of it.
int check(const std::string& data, const std::string& weights) {
    if (!st::load_weights(weights)) { std::cerr << "cannot load " << weights << "\n"; return 1; }
    Evaluator::set_mode(EvalMode::SpectralTropical);
    std::ifstream in(data); std::string line; int n = 0; double worst = 0, sum = 0;
    while (n < 3000 && std::getline(in, line)) {
        Board b; b.load_fen(line.substr(0, line.find('|')));
        if (MoveGenerator::in_check(b, b.side_to_move())) continue;
        const int phase = std::min(24, b.game_phase());
        double mg = 0, eg = 0, egall = 0; float gw[7], gb[7];
        for (int side = 0; side < 2; ++side) {
            const Color c = side ? Color::Black : Color::White; const double sg = side ? -1 : 1;
            mg += sg * (b.mg_material(c) + b.mg_pst(c)); eg += sg * (b.eg_material(c) + b.eg_pst(c));
            const ScorePair gs[7] = {EvalFeatures::evaluate_pawn_structure(b, c), EvalFeatures::evaluate_passed_pawns(b, c),
                EvalFeatures::evaluate_piece_activity(b, c), EvalFeatures::evaluate_threats(b, c), EvalFeatures::evaluate_mobility(b, c),
                EvalFeatures::evaluate_material_imbalances(b, c), EvalFeatures::evaluate_passed_extras(b, c)};
            for (int g = 0; g < 7; ++g) { (side ? gb : gw)[g] = (gs[g].mg * phase + gs[g].eg * (24 - phase)) / 2400.0f; egall += sg * gs[g].eg; }
        }
        const double tempo = (g_eval_params.tempo_mg * phase + g_eval_params.tempo_eg * (24 - phase)) / 24.0;
        const double scale = Evaluator::eg_scale(b, int(eg + egall)) / 64.0;
        const double model = (mg * phase + eg * scale * (24 - phase)) / 24.0 + st::plan_term_white(b, gw, gb) + (b.side_to_move() == Color::White ? tempo : -tempo);
        const int eng = Evaluator::evaluate_fast(b);
        const double engw = b.side_to_move() == Color::White ? eng : -eng;
        worst = std::max(worst, std::abs(engw - model)); sum += std::abs(engw - model); ++n;
    }
    std::cout << "[ST] check " << n << " positions: mean |engine - model| " << sum / n << " cp, max " << worst << " cp\n";
    return 0;
}

int main(int argc, char** argv) {
    Zobrist::init(); MoveGenerator::init(); Evaluator::init();
    std::string mode, in_path, out_path; std::vector<std::string> data;
    double ldev = 0; bool use_clamp = false; std::string init_weights; double k_fixed = 0.9048; int mplans = M; std::vector<int> zero_feats; bool group_init = false; bool train_pst = false; double lprox = 0, ldir = 0, qlr = 0.05;
    std::vector<size_t> segs; std::string drop; bool drop_ks = false; int epochs = 12, threads = 2; double lr = 0.3, l2 = 1e-4, tau0 = 40, tau1 = 2; uint32_t seed = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--check" && i + 2 < argc) { const std::string d = argv[i + 1], w = argv[i + 2]; return check(d, w); }
        else if (a == "--diag" && i + 2 < argc) { const std::string d = argv[i + 1], w = argv[i + 2]; return diag(d, w); }
        else if (a == "--bench" && i + 2 < argc) { const std::string d = argv[i + 1], w = argv[i + 2]; return bench(d, w); }
        else if (a == "--extract" && i + 1 < argc) { mode = "extract"; out_path = argv[++i]; while (i + 1 < argc && argv[i + 1][0] != '-') data.push_back(argv[++i]); }
        else if (a == "--train" && i + 1 < argc) { mode = "train"; in_path = argv[++i]; }
        else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
        else if (a == "--drop-ks") drop_ks = true;
        else if (a == "--ldev" && i + 1 < argc) ldev = std::stod(argv[++i]);
        else if (a == "--clamp") use_clamp = true;
        else if (a == "--init" && i + 1 < argc) init_weights = argv[++i];
        else if (a == "--K" && i + 1 < argc) k_fixed = std::stod(argv[++i]);
        else if (a == "--mplans" && i + 1 < argc) mplans = std::stoi(argv[++i]);
        else if (a == "--group-init") group_init = true;
        else if (a == "--pst") train_pst = true;
        else if (a == "--lprox" && i + 1 < argc) lprox = std::stod(argv[++i]);
        else if (a == "--ldir" && i + 1 < argc) ldir = std::stod(argv[++i]);
        else if (a == "--qlr" && i + 1 < argc) qlr = std::stod(argv[++i]);
        else if (a == "--zero" && i + 1 < argc) { std::stringstream ss(argv[++i]); std::string t; while (std::getline(ss, t, ',')) zero_feats.push_back(std::stoi(t)); }
        else if (a == "--drop" && i + 1 < argc) drop = argv[++i];
        else if (a == "--seg" && i + 1 < argc) { std::stringstream ss(argv[++i]); std::string t; while (std::getline(ss, t, ',')) segs.push_back(std::stoul(t)); }
        else if (a == "--epochs" && i + 1 < argc) epochs = std::stoi(argv[++i]);
        else if (a == "--lr" && i + 1 < argc) lr = std::stod(argv[++i]);
        else if (a == "--l2" && i + 1 < argc) l2 = std::stod(argv[++i]);
        else if (a == "--tau0" && i + 1 < argc) tau0 = std::stod(argv[++i]);
        else if (a == "--tau1" && i + 1 < argc) tau1 = std::stod(argv[++i]);
        else if (a == "--threads" && i + 1 < argc) threads = std::stoi(argv[++i]);
        else if (a == "--seed" && i + 1 < argc) seed = static_cast<uint32_t>(std::stoul(argv[++i]));
        else { std::cerr << "unknown argument: " << a << "\n"; return 2; }
    }
#if defined(_OPENMP)
    omp_set_num_threads(threads);
#endif
    if (mode == "extract") return extract(out_path, data);
    if (mode == "train") return train(in_path, out_path, drop_ks, drop, epochs, lr, l2, tau0, tau1, threads, seed, segs, ldev, use_clamp, init_weights, k_fixed, mplans, zero_feats, group_init, train_pst, lprox, ldir, qlr);
    std::cerr << "usage: tune_st --extract OUT DATA... | --train IN --out WEIGHTS [--drop-ks]\n";
    return 2;
}
