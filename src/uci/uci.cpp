#include "uci.hpp"
#include "../evaluation/spectral_tropical.hpp"
#include "../benchmark/bench.hpp"
#include "../search/syzygy.hpp"
#include "../board/board.hpp"
#include "../movegen/movegen.hpp"
#include "../core/fen.hpp"
#include "../core/polyglot.hpp"
#include "../core/time_budget.hpp"
#include "../evaluation/eval.hpp"
#include "../search/search_params.hpp"
#include "../benchmark/sts.hpp"
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <thread>
#include <atomic>

namespace heavensgate {

static PolyGlotBook uci_book;
static bool uci_book_attempted = false;

void UCI::handle_position(const std::string& line, Board& board) {
    std::stringstream ss(line);
    std::string token, sub_token;
    ss >> token; // "position"
    ss >> sub_token;

    if (sub_token == "startpos") {
        board.clear();
        FEN::parse(FEN::StartPOS, board);
        ss >> sub_token; // may be "moves"
    } else if (sub_token == "fen") {
        std::string fen_str;
        while (ss >> token && token != "moves") {
            if (!fen_str.empty()) fen_str += " ";
            fen_str += token;
        }
        FEN::parse(fen_str, board);
    }

    if (token == "moves" || sub_token == "moves") {
        while (ss >> token) {
            MoveList moves;
            MoveGenerator::generate_legal_moves(board, moves);
            for (const auto& m : moves) {
                if (move_to_uci(m) == token) {
                    board.make_move(m);
                    break;
                }
            }
        }
    }
}

void UCI::handle_go(const std::string& line, Board& board, SearchEngine& engine) {
    if (!uci_book_attempted) {
        uci_book_attempted = true;
        uci_book.load("performance.bin");
        if (!uci_book.is_loaded()) uci_book.load("../performance.bin");
        if (!uci_book.is_loaded()) uci_book.load("tools/performance.bin");
        if (!uci_book.is_loaded()) uci_book.load("c:/Users/abhin/heavensgate/performance.bin");
    }

    if (engine.book_enabled() && uci_book.is_loaded()) {
        Move book_move = uci_book.probe(board);
        if (static_cast<bool>(book_move)) {
            int book_eval = Evaluator::evaluate_fast(board);
            std::cout << "info depth 1 score cp " << book_eval << " nodes 0 nps 0 time 0 hashfull 0 pv " << move_to_uci(book_move) << " string Book move" << std::endl;
            std::cout << "bestmove " << move_to_uci(book_move) << std::endl;
            return;
        }
    }

    std::stringstream ss(line);
    std::string token;
    ss >> token; // "go"

    int depth = 64;
    double time_ms = 0.0;
    uint64_t max_nodes = 0;
    int wtime = 0, btime = 0, winc = 0, binc = 0, movetime = 0, movestogo = 0;
    bool infinite = false;

    while (ss >> token) {
        if (token == "depth") ss >> depth;
        else if (token == "wtime") ss >> wtime;
        else if (token == "btime") ss >> btime;
        else if (token == "winc") ss >> winc;
        else if (token == "binc") ss >> binc;
        else if (token == "movetime") ss >> movetime;
        else if (token == "movestogo") ss >> movestogo;
        else if (token == "nodes") ss >> max_nodes;
        else if (token == "infinite") infinite = true;
    }

    if (infinite) {
        depth = 64;
        time_ms = 0.0;
    } else if (movetime > 0) {
        time_ms = movetime;
    } else if (wtime > 0 || btime > 0) {
        int my_time = (board.side_to_move() == Color::White) ? wtime : btime;
        int my_inc  = (board.side_to_move() == Color::White) ? winc  : binc;
        const auto budget = bank_search_budget(my_time, my_inc, board.fullmove_number(), movestogo, engine.timing_options().move_overhead_ms);
        const double opt_time = budget.optimum_ms;
        time_ms = budget.maximum_ms;

        SearchResult res = engine.search_iterative_deepening(board, depth, time_ms, max_nodes, opt_time);
        std::cout << "bestmove " << move_to_uci(res.best_move) << std::endl;
        return;
    }

    SearchResult res = engine.search_iterative_deepening(board, depth, time_ms, max_nodes);
    std::cout << "bestmove " << move_to_uci(res.best_move) << std::endl;
}

void UCI::loop(const std::string& first_line) {
    Board board;
    FEN::parse(FEN::StartPOS, board);
    SearchEngine engine;
    engine.set_threads(1); // UCI convention: GUIs and testers set Threads explicitly.
    engine.set_book_enabled(false); // Testers supply openings; OwnBook is opt-in.
    engine.set_uci_output(true);

    EvalMode uci_eval_mode = EvalMode::MasterPositional;
    Evaluator::set_mode(uci_eval_mode);
    engine.tt().resize(64);

    std::thread search_thread;
    std::atomic<bool> is_searching{false};

    auto stop_search = [&]() {
        engine.stop();
        if (search_thread.joinable()) {
            search_thread.join();
        }
        is_searching.store(false, std::memory_order_relaxed);
    };

    std::string line = first_line;
    bool pending = !line.empty();
    while (pending || std::getline(std::cin, line)) {
        pending = false;
        if (line.empty()) continue;

        std::stringstream ss(line);
        std::string cmd;
        ss >> cmd;

        if (cmd == "uci") {
            std::cout << "id name Heaven's Gate Master Edition\n";
            std::cout << "id author Antigravity Team\n";
            std::cout << "option name Hash type spin default 256 min 1 max 16384\n";
            std::cout << "option name SyzygyPath type string default <empty>\n";
            std::cout << "option name Threads type spin default 1 min 1 max 64\n";
            std::cout << "option name OwnBook type check default false\n";
            std::cout << "option name MoveOverhead type spin default 50 min 0 max 5000\n";
            std::cout << "option name MinimumSMPTime type spin default 20 min 0 max 1000\n";
            std::cout << "option name EnableNMP type check default true\n";
            std::cout << "option name EnableLMR type check default true\n";
            std::cout << "option name NMPGuards type check default false\n";
            std::cout << "option name LMR_Divisor type string default " << g_search_params.lmr_divisor << "\n";
            std::cout << "option name LMR_HistBonus type spin default " << g_search_params.lmr_hist_bonus << " min 0 max 5000\n";
            std::cout << "option name LMR_HistMalus type spin default " << g_search_params.lmr_hist_malus << " min 0 max 5000\n";
            std::cout << "option name RFP_Margin type spin default " << g_search_params.rfp_margin << " min 10 max 500\n";
            std::cout << "option name Futility_Margin type spin default " << g_search_params.futility_margin << " min 10 max 500\n";
            std::cout << "option name SEE_BadCaptureSlope type spin default " << g_search_params.see_bad_capture_slope << " min 0 max 500\n";
            std::cout << "option name SEE_QuietSlope type spin default " << g_search_params.see_quiet_slope << " min 0 max 500\n";
            std::cout << "option name NMP_EvalMargin type spin default " << g_search_params.nmp_eval_margin << " min 0 max 1000\n";
            std::cout << "option name Singular_Margin type spin default " << g_search_params.singular_margin << " min 0 max 20\n";
            std::cout << "option name Aspiration_Window_Delta type spin default " << g_search_params.aspiration_window_delta << " min 5 max 100\n";
            std::cout << "option name EvalMode type combo default HCE var HCE var Spectral\n";
            std::cout << "option name STWeights type string default <empty>\n";
            std::cout << "option name STScale type spin default 100 min 0 max 300\n";
            std::cout << "option name EvalDump type string default <empty>\n";
            std::cout << "uciok" << std::endl;
        } else if (cmd == "isready") {
            Evaluator::set_mode(uci_eval_mode);
            std::cout << "readyok" << std::endl;
        } else if (cmd == "bench") {
            stop_search();
            int depth = 11;
            ss >> depth;
            run_bench(depth);
        } else if (cmd == "setoption") {
            stop_search(); // TT resizing and parameter/table writes require idle workers.
            std::string token, name, val;
            ss >> token; // name
            ss >> name;
            ss >> token; // value
            std::getline(ss >> std::ws, val); // Rest of line: paths may contain spaces.
            while (!val.empty() && (val.back() == '\r' || val.back() == ' ')) val.pop_back();
            if (name == "EvalDump") {
                Evaluator::set_dump(val, 1500);
            } else if (name == "STScale" && !val.empty()) {
                st::g_scale = std::stoi(val);
            } else if (name == "STWeights") {
                const bool ok = st::load_weights(val);
                std::cout << "info string spectral-tropical weights " << (ok ? "loaded" : "NOT loaded") << ": " << val << std::endl;
            } else if (name == "EvalMode") {
                uci_eval_mode = (val == "Spectral") ? EvalMode::SpectralTropical : EvalMode::MasterPositional;
                Evaluator::set_mode(uci_eval_mode);
            } else if (name == "OwnBook") {
                engine.set_book_enabled(val == "true");
            } else if (name == "MoveOverhead" && !val.empty()) {
                engine.set_move_overhead(std::stod(val));
            } else if (name == "MinimumSMPTime" && !val.empty()) {
                engine.set_minimum_smp_time(std::stod(val));
            } else if (name == "EnableNMP") {
                g_search_params.enable_nmp = (val == "true");
            } else if (name == "EnableLMR") {
                g_search_params.enable_lmr = (val == "true");
            } else if (name == "NMPGuards") {
                g_search_params.enable_nmp_guards = (val == "true");
            } else if (name == "Threads" && !val.empty()) {
                engine.set_threads(std::stoi(val));
            } else if (name == "SyzygyPath") {
                SyzygyTablebase::instance().init(val);
                std::cout << "info string Syzygy tablebases: " << SyzygyTablebase::instance().largest() << "-piece" << std::endl;
            } else if (name == "Hash" && !val.empty()) {
                engine.tt().resize(std::stoul(val));
            } else if (name == "LMR_Divisor" && !val.empty()) {
                g_search_params.lmr_divisor = std::stof(val);
                SearchEngine::init_lmr_table(g_search_params.lmr_divisor);
            } else if (name == "LMR_HistBonus" && !val.empty()) {
                g_search_params.lmr_hist_bonus = std::stoi(val);
            } else if (name == "LMR_HistMalus" && !val.empty()) {
                g_search_params.lmr_hist_malus = std::stoi(val);
            } else if (name == "RFP_Margin" && !val.empty()) {
                g_search_params.rfp_margin = std::stoi(val);
            } else if (name == "Futility_Margin" && !val.empty()) {
                g_search_params.futility_margin = std::stoi(val);
            } else if (name == "SEE_BadCaptureSlope" && !val.empty()) {
                g_search_params.see_bad_capture_slope = std::stoi(val);
            } else if (name == "SEE_QuietSlope" && !val.empty()) {
                g_search_params.see_quiet_slope = std::stoi(val);
            } else if (name == "NMP_EvalMargin" && !val.empty()) {
                g_search_params.nmp_eval_margin = std::stoi(val);
            } else if (name == "Singular_Margin" && !val.empty()) {
                g_search_params.singular_margin = std::stoi(val);
            } else if (name == "Aspiration_Window_Delta" && !val.empty()) {
                g_search_params.aspiration_window_delta = std::stoi(val);
            }
        } else if (cmd == "ucinewgame") {
            stop_search();
            Evaluator::set_mode(uci_eval_mode);
            board.clear();
            FEN::parse(FEN::StartPOS, board);
            engine.clear();
        } else if (cmd == "position") {
            stop_search();
            handle_position(line, board);
        } else if (cmd == "stop") {
            stop_search();
        } else if (cmd == "go") {
            stop_search();

            if (!uci_book_attempted) {
                uci_book_attempted = true;
                uci_book.load("performance.bin");
                if (!uci_book.is_loaded()) uci_book.load("../performance.bin");
                if (!uci_book.is_loaded()) uci_book.load("tools/performance.bin");
                if (!uci_book.is_loaded()) uci_book.load("c:/Users/abhin/heavensgate/performance.bin");
            }

            if (engine.book_enabled() && uci_book.is_loaded()) {
                Move book_move = uci_book.probe(board);
                if (static_cast<bool>(book_move)) {
                    std::cout << "info depth 1 score cp " << Evaluator::evaluate_fast(board)
                              << " nodes 0 nps 0 time 0 pv " << move_to_uci(book_move) << " string Book move\n";
                    std::cout << "bestmove " << move_to_uci(book_move) << std::endl;
                    continue;
                }
            }

            int depth = 64;
            double time_ms = 0.0;
            uint64_t max_nodes = 0;
            int wtime = 0, btime = 0, winc = 0, binc = 0, movetime = 0, movestogo = 0;
            bool infinite = false;

            std::string token;
            while (ss >> token) {
                if (token == "depth") ss >> depth;
                else if (token == "wtime") ss >> wtime;
                else if (token == "btime") ss >> btime;
                else if (token == "winc") ss >> winc;
                else if (token == "binc") ss >> binc;
                else if (token == "movetime") ss >> movetime;
                else if (token == "movestogo") ss >> movestogo;
                else if (token == "nodes") ss >> max_nodes;
                else if (token == "infinite") infinite = true;
            }

            double opt_time = 0.0;
            if (infinite) {
                depth = 64;
                time_ms = 0.0;
            } else if (movetime > 0) {
                time_ms = movetime;
                opt_time = movetime;
            } else if (wtime > 0 || btime > 0) {
                int my_time = (board.side_to_move() == Color::White) ? wtime : btime;
                int my_inc  = (board.side_to_move() == Color::White) ? winc  : binc;
                const auto budget = bank_search_budget(my_time, my_inc, board.fullmove_number(), movestogo, engine.timing_options().move_overhead_ms);
                opt_time = budget.optimum_ms;
                time_ms = budget.maximum_ms;
            }

            is_searching.store(true, std::memory_order_relaxed);
            search_thread = std::thread([&engine, search_board = board, depth, time_ms, max_nodes, opt_time, &is_searching]() mutable {
                SearchResult res = engine.search_iterative_deepening(search_board, depth, time_ms, max_nodes, opt_time);
                std::cout << "bestmove " << move_to_uci(res.best_move) << std::endl;
                is_searching.store(false, std::memory_order_relaxed);
            });
        } else if (cmd == "sts") {
            stop_search();
            int time_ms = 1000;
            int depth = 0;
            int threads = 6;
            std::string epd_path = "";
            try {
                std::stringstream ss(line);
                std::string c;
                ss >> c;
                if (ss >> time_ms) {
                    if (ss >> depth) {
                        if (ss >> threads) {
                            ss >> epd_path;
                        }
                    }
                }
            } catch (...) {}
            STSOverallResult res = STSRunner::run_suite(epd_path, time_ms, depth, threads);
            std::cout << res.format_report() << std::endl;
        } else if (cmd == "quit") {
            stop_search();
            break;
        }
    }

    stop_search();
}

} // namespace heavensgate
