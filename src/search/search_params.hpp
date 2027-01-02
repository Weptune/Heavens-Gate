#pragma once

namespace heavensgate {

struct SearchParams {
    float lmr_divisor = 3.0100f;
    int lmr_hist_bonus = 461;
    int lmr_hist_malus = 75;
    int rfp_margin = 65;
    int futility_margin = 183;
    int see_bad_capture_slope = 92;
    int see_quiet_slope = 15;
    int nmp_eval_margin = 193;
    int singular_margin = 2;
    int aspiration_window_delta = 18;
    bool enable_nmp = true; // Diagnostic ablation; production default is unchanged.
    bool enable_lmr = true;
    bool enable_nmp_guards = false; // Isolated experimental candidate; never auto-promoted.

    void reset() noexcept {
        lmr_divisor = 3.0100f;
        lmr_hist_bonus = 461;
        lmr_hist_malus = 75;
        rfp_margin = 65;
        futility_margin = 183;
        see_bad_capture_slope = 92;
        see_quiet_slope = 15;
        nmp_eval_margin = 193;
        singular_margin = 2;
        aspiration_window_delta = 18;
        enable_nmp = true;
        enable_lmr = true;
        enable_nmp_guards = false;
    }
};

extern SearchParams g_search_params;

} // namespace heavensgate
