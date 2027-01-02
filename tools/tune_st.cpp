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
#include "../src/movegen/movegen.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>
#if defined(_OPENMP)
#include <omp.h>
#endif

using namespace heavensgate;
using st::D; using st::M; using st::KB;

namespace {

struct Rec {
    float y, base_full, base_noks;
    float psi_w[D], psi_b[D];
    uint8_t phase, reg_w, reg_b, pad;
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
        Rec& r = recs[i];
        r.y = std::stof(lines[i].substr(bar + 1));
        r.base_full = static_cast<float>(base_eval(b, true));
        r.base_noks = static_cast<float>(base_eval(b, false));
        st::plan_features(b, Color::White, r.psi_w);
        st::plan_features(b, Color::Black, r.psi_b);
        r.phase = static_cast<uint8_t>(std::min(24, b.game_phase()));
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

int train(const std::string& in_path, const std::string& out_path, bool drop_ks, int epochs, double lr, double l2,
          double tau0, double tau1, int threads, uint32_t seed) {
    std::ifstream in(in_path, std::ios::binary);
    std::vector<Rec> recs;
    Rec r;
    while (in.read(reinterpret_cast<char*>(&r), sizeof(Rec))) recs.push_back(r);
    std::vector<uint32_t> tr, va;
    for (uint32_t i = 0; i < recs.size(); ++i) ((i * 2654435761u) % 100 < 5 ? va : tr).push_back(i);
    std::cout << "[ST] " << recs.size() << " positions (" << tr.size() << " train, " << va.size() << " val), drop_ks=" << drop_ks << "\n";
    auto base = [&](const Rec& x) { return drop_ks ? x.base_noks : x.base_full; };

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
    const double K = 0.5 * (lo + hi);
    std::cout << "[ST] K=" << K << "  val loss: full HCE " << loss_base(K, va, true) << ", base used " << loss_base(K, va, false) << "\n";

    Model m{}; std::mt19937 rng(seed); std::normal_distribution<float> nd(0.0f, 1.0f);
    for (auto& reg : m.w) for (auto& pl : reg) for (auto& ph : pl) { for (int d = 0; d < D; ++d) ph[d] = 0.5f * nd(rng); ph[D] = 5.0f * nd(rng); }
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
#pragma omp parallel
            {
                std::vector<double> g(NP, 0.0);
#pragma omp for nowait
                for (size_t t = b0; t < b1; ++t) {
                    const Rec& x = recs[tr[t]]; double pw[M], pb[M];
                    const double e = base(x) + plan_lse(m, x.psi_w, x.reg_w, x.phase, tau, pw) - plan_lse(m, x.psi_b, x.reg_b, x.phase, tau, pb);
                    const double s = sigmoid(e, K);
                    const double dE = 2.0 * (s - x.y) * s * (1.0 - s) * K * ln10 / 400.0;
                    const double pm = x.phase / 24.0, pe = 1.0 - pm;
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
                for (size_t k = 0; k < NP; ++k) grad[k] += g[k];
            }
            const double inv = 1.0 / double(b1 - b0);
            const double lr_t = lr * (frac < 0.8 ? 1.0 : 0.2 + 0.8 * (1.0 - frac) / 0.2);
            for (size_t k = 0; k < NP; ++k) {
                const bool is_bias = (k % (D + 1)) == size_t(D);
                const double gk = grad[k] * inv + (is_bias ? 0.0 : l2 * W[k]);
                mom[k] = 0.9 * mom[k] + 0.1 * gk;
                vel[k] = 0.999 * vel[k] + 0.001 * gk * gk;
                const double mh = mom[k] / (1 - std::pow(0.9, double(step + 1))), vh = vel[k] / (1 - std::pow(0.999, double(step + 1)));
                W[k] -= static_cast<float>(lr_t * mh / (std::sqrt(vh) + 1e-12));
            }
        }
        const double tau_now = tau0 * std::pow(tau1 / tau0, double(step) / double(total_steps));
        std::cout << "[ST] epoch " << ep + 1 << " tau " << tau_now << " val(lse) " << evaluate(va, tau_now)
                  << " val(max) " << evaluate(va, 0.0) << " train(max) " << evaluate(std::vector<uint32_t>(tr.begin(), tr.begin() + std::min<size_t>(tr.size(), 200000)), 0.0) << "\n" << std::flush;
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
    st::g_drop_king_safety = drop_ks;
    st::save_weights(out_path);
    std::cout << "[ST] wrote " << out_path << "\n";
    (void)threads;
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    Zobrist::init(); MoveGenerator::init(); Evaluator::init();
    std::string mode, in_path, out_path; std::vector<std::string> data;
    bool drop_ks = false; int epochs = 12, threads = 2; double lr = 0.3, l2 = 1e-4, tau0 = 40, tau1 = 2; uint32_t seed = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--extract" && i + 1 < argc) { mode = "extract"; out_path = argv[++i]; while (i + 1 < argc && argv[i + 1][0] != '-') data.push_back(argv[++i]); }
        else if (a == "--train" && i + 1 < argc) { mode = "train"; in_path = argv[++i]; }
        else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
        else if (a == "--drop-ks") drop_ks = true;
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
    if (mode == "train") return train(in_path, out_path, drop_ks, epochs, lr, l2, tau0, tau1, threads, seed);
    std::cerr << "usage: tune_st --extract OUT DATA... | --train IN --out WEIGHTS [--drop-ks]\n";
    return 2;
}
