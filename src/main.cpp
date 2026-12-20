// cpp_permuter: brute-forces source permutations of one C++ function until
// its compiled code matches (or gets closer to) a target object.

#include "analysis.hpp"
#include "examples.hpp"
#include "parser.hpp"
#include "passes.hpp"
#include "runner.hpp"
#include "scorer.hpp"
#include "macros.hpp"
#include "workspace.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;
using namespace perm;

namespace {

const char* kUsage = R"(usage: cpp_permuter [options]

Finds a source permutation of one function that compiles to the target code.

  cpp_permuter -s FILE -f NAME -c CMD -t OBJ [options]
  cpp_permuter --check-parse FILE... [--check-limit N]

Required:
  -s, --source FILE         .cpp file holding the function
  -f, --function NAME       function to permute, e.g. PedGroup::PromoteMemberToLeader_4C9680
  -c, --compile CMD         compile command. {src} is the candidate source, {obj} the
                            object to write, {dir} the candidate's directory and {root}
                            the mirror of --mirror-root
  -t, --target-obj FILE     object file with the target code (not needed with --score-cmd)

Scoring:
      --symbol SYM          symbol of the function in the compiled object
                            (default: guessed from --function)
      --target-symbol SYM   symbol in the target object (default: same as --symbol)
      --score-cmd CMD       score with this command instead ({obj}, {src}); it must
                            print the score (lower is better, 0 = match) as its last number.
                            Its output is kept as score_output.txt with each improvement
      --objdump PATH        llvm-objdump to use (default: llvm-objdump)
      --ignore-reloc-names  compare relocated operands without their symbol names
                            (for targets built from raw executable asm)

Search:
  -m, --mode MODE           random (default), exhaustive or beam
  -p, --passes LIST         passes to use (default: all), see --list-passes. Commas
                            separate passes, '+' combines them: "a+b" tries a, b and
                            a then b. Can be given more than once
      --depth N             search levels (default 1 for exhaustive, 3 for beam)
      --beam-width N        beam: retain up to N candidates per level (default 4)
                            One pass per step on the target alone, no macros or resume
      --beam-budget N       beam: try up to N compiles per level (default 48)
      --max-candidates N    exhaustive: stop after N candidates (default 200000)
  -n, --iterations N        random/beam: stop after N candidate compiles (0 = no total cap)
      --max-mutations N     random: up to N passes/combos per candidate (default 3)
      --keep-prob P         random: start from the best candidate so far with
                            probability P, else from the base (default 0.5)
      --seed N              random seed
      --keep-going          don't stop at the first exact match
      --weight NAME=N       random: how often a pass or combo (as written in -p) is
                            picked, relative to the others; 0 never. Repeatable
  -j, --jobs N              parallel compiles (default 1)
      --timeout SEC         compile timeout (default 120)

Other functions (for helpers VC6 inlines into the target):
      --also [FILE:]NAME    also permute this function. FILE is relative to the current
                            directory or the source's; without it NAME is looked up in
                            the source and the headers it includes. Repeatable
      --op-alias OP=NAME    for named_op: operator OP ("*", "+", ..., "neg" for unary
                            minus) also exists as the method NAME, e.g.
                            "*=Multiply_408680". Repeatable
      --auto-method-aliases for named_op: each method "Name" the function calls that also
                            exists as "Name_ADDRESS" (or the other way round) is an
                            alias, like --op-alias Name=Name_ADDRESS: an inline method and
                            its named out-of-line copy (an OP can also be a method name)
      --inline-callees      also permute the inline functions the target calls: their
                            definitions in the source (if marked inline) and in the
                            headers it includes
      --max-callees N       at most N of those (default 8)
      --extern-globals      also try each global the function reads declared the other way
                            in its file: a definition as an extern declaration, or an
                            extern as its definition (taken from another .cpp in the
                            source's directory). VC6 can code a global defined in the same
                            file differently (see README)
      --calling-conventions also try the function and the functions it calls declared
                            with another calling convention (none, __cdecl, __stdcall,
                            __fastcall), at every declaration in the source and its headers
                            at once. It changes calls and VC6's scheduling after them, even
                            without parameters (see README)
      --global-macros D=E   the macros of those declarations (default
                            DEFINE_GLOBAL=EXTERN_GLOBAL, gta2_re's Function.hpp)
  -I, --include-dir DIR     where to look for #include "..." headers besides the
                            including file's directory (default: the source's)
      --mirror-root DIR     candidates are compiled in a mirror of this directory
                            (symlinks plus the changed files), so changed headers are
                            the ones every #include sees (default: the source's dir)
      --list-regions        print the functions that would be permuted and exit

Output:
  -o, --output-dir DIR      where improvements go (default: permuter_out)
      --resume              carry on from the checkpoint a previous run with the same
                            function, passes and search options left in the output dir
      --keep-ties           also write candidates that tie the best score
      --only-if-below N     only write candidates scoring below N
      --base-only           compile and score the unmodified function, then exit
      --config FILE         read "key = value" lines as if they were --key value
      --list-passes         list the passes and exit
      --pass-examples       print an example of every pass (docs/passes.md) and exit
      --show-ast            print the parsed statement tree and exit
      --dry-run             print the candidates' diffs instead of compiling
      --show-base-diff      print the asm diff of the unmodified function first
      --show-timings        print where the time went: permuting, writing, compiling, scoring
  -v, --verbose             print compile errors

Checking the parser:
      --check-parse FILE... parse every function in the files and run every pass on
                            it; report functions that don't parse and candidates
                            that don't parse back. Exit 1 on any
      --check-limit N       candidates checked per pass and function (default 25)
      --list-definitions FILE...  print each function definition's byte range and name
)";

struct Options {
    std::string source, function, compile, targetObj, symbol, targetSymbol, scoreCmd;
    std::string objdump = "llvm-objdump";
    bool ignoreRelocNames = false;
    std::string mode = "random";
    std::vector<std::string> passes;
    int depth = 1;
    bool depthSet = false;
    int beamWidth = 4;
    long beamBudget = 48;
    long maxCandidates = 200000;
    long iterations = 0;
    int maxMutations = 3;
    double keepProb = 0.5;
    std::vector<std::string> weights; // NAME=N
    bool keepTies = false, baseOnly = false;
    long onlyBelow = -1;
    unsigned long long seed = 0;
    bool seedSet = false;
    bool keepGoing = false;
    int jobs = 1;
    int timeout = 120;
    std::string outputDir = "permuter_out";
    bool resume = false;
    std::vector<std::string> also, includeDirs, checkParse, opAliases;
    bool externGlobals = false;
    bool callingConventions = false;
    bool autoMethodAliases = false;
    std::string globalMacros = "DEFINE_GLOBAL=EXTERN_GLOBAL";
    bool inlineCallees = false, listRegions = false, checkMode = false, showTimings = false, listDefs = false,
         passExamples = false;
    int maxCallees = 8;
    long checkLimit = 25;
    std::string mirrorRoot;
    bool listPasses = false, showAst = false, dryRun = false, showBaseDiff = false, verbose = false;
};

std::atomic<bool> gStop{false};

void onSignal(int) { gStop = true; }

bool readFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

bool writeFile(const std::string& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << data;
    return (bool)out;
}

bool applyOption(Options& o, const std::string& key, const std::string& val, bool hasVal,
                 std::string& err) {
    auto need = [&]() {
        if (!hasVal) err = "--" + key + " needs a value";
        return hasVal;
    };
    auto num = [&](auto& dst) {
        if (!need()) return false;
        std::istringstream input(val);
        if (!(input >> dst) || !(input >> std::ws).eof()) {
            err = "--" + key + ": invalid integer: " + val;
            return false;
        }
        return true;
    };
    if (key == "source" || key == "s") return need() && (o.source = val, true);
    if (key == "function" || key == "f") return need() && (o.function = val, true);
    if (key == "compile" || key == "c") return need() && (o.compile = val, true);
    if (key == "target-obj" || key == "t") return need() && (o.targetObj = val, true);
    if (key == "symbol") return need() && (o.symbol = val, true);
    if (key == "target-symbol") return need() && (o.targetSymbol = val, true);
    if (key == "score-cmd") return need() && (o.scoreCmd = val, true);
    if (key == "objdump") return need() && (o.objdump = val, true);
    if (key == "ignore-reloc-names") return o.ignoreRelocNames = true;
    if (key == "mode" || key == "m") return need() && (o.mode = val, true);
    if (key == "passes" || key == "p") return need() && (o.passes.push_back(val), true);
    if (key == "depth") {
        o.depthSet = true;
        return num(o.depth);
    }
    if (key == "beam-width") return num(o.beamWidth);
    if (key == "beam-budget") return num(o.beamBudget);
    if (key == "max-candidates") return num(o.maxCandidates);
    if (key == "iterations" || key == "n") return num(o.iterations);
    if (key == "max-mutations") return num(o.maxMutations);
    if (key == "weight") return need() && (o.weights.push_back(val), true);
    if (key == "keep-ties") return o.keepTies = true;
    if (key == "base-only") return o.baseOnly = true;
    if (key == "only-if-below") return num(o.onlyBelow);
    if (key == "keep-prob") {
        if (!need()) return false;
        try {
            o.keepProb = std::stod(val);
        } catch (...) {
            err = "--keep-prob: not a number: " + val;
            return false;
        }
        return true;
    }
    if (key == "seed") return num(o.seed) && (o.seedSet = true);
    if (key == "keep-going") return o.keepGoing = true;
    if (key == "jobs" || key == "j") return num(o.jobs);
    if (key == "timeout") return num(o.timeout);
    if (key == "output-dir" || key == "o") return need() && (o.outputDir = val, true);
    if (key == "resume") return o.resume = true;
    if (key == "also") return need() && (o.also.push_back(val), true);
    if (key == "op-alias") return need() && (o.opAliases.push_back(val), true);
    if (key == "inline-callees") return o.inlineCallees = true;
    if (key == "extern-globals") return o.externGlobals = true;
    if (key == "calling-conventions") return o.callingConventions = true;
    if (key == "auto-method-aliases") return o.autoMethodAliases = true;
    if (key == "global-macros") return need() && (o.globalMacros = val, true);
    if (key == "max-callees") return num(o.maxCallees);
    if (key == "include-dir" || key == "I") return need() && (o.includeDirs.push_back(val), true);
    if (key == "mirror-root") return need() && (o.mirrorRoot = val, true);
    if (key == "list-regions") return o.listRegions = true;
    if (key == "show-timings") return o.showTimings = true;
    if (key == "list-definitions") return o.listDefs = true;
    if (key == "pass-examples") return o.passExamples = true;
    if (key == "check-parse") return o.checkMode = true;
    if (key == "check-limit") return num(o.checkLimit);
    if (key == "list-passes") return o.listPasses = true;
    if (key == "show-ast") return o.showAst = true;
    if (key == "dry-run") return o.dryRun = true;
    if (key == "show-base-diff") return o.showBaseDiff = true;
    if (key == "verbose" || key == "v") return o.verbose = true;
    err = "unknown option --" + key;
    return false;
}

bool isFlag(const std::string& k) {
    static const std::set<std::string> flags = {
        "ignore-reloc-names", "keep-going", "list-passes", "show-ast", "dry-run",
        "show-base-diff", "verbose", "v", "inline-callees", "list-regions", "check-parse", "show-timings", "list-definitions", "keep-ties", "base-only", "pass-examples", "resume", "extern-globals", "calling-conventions", "auto-method-aliases",
    };
    return flags.count(k) > 0;
}

bool loadConfig(Options& o, const std::string& path, std::string& err) {
    std::string text;
    if (!readFile(path, text)) {
        err = "can't read config " + path;
        return false;
    }
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos || line[b] == '#') continue;
        line = line.substr(b);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        size_t eq = line.find('=');
        std::string key = line.substr(0, eq), val;
        while (!key.empty() && key.back() == ' ') key.pop_back();
        if (eq != std::string::npos) {
            val = line.substr(eq + 1);
            size_t vb = val.find_first_not_of(" \t");
            val = vb == std::string::npos ? "" : val.substr(vb);
            if (val.size() >= 2 && val.front() == '"' && val.back() == '"') val = val.substr(1, val.size() - 2);
        }
        if (!applyOption(o, key, val, eq != std::string::npos, err)) return false;
    }
    return true;
}

bool parseArgs(int argc, char** argv, Options& o, std::string& err) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            std::cout << kUsage;
            std::exit(0);
        }
        std::string key, val;
        bool hasVal = false;
        if (a.rfind("--", 0) == 0) {
            key = a.substr(2);
            size_t eq = key.find('=');
            if (eq != std::string::npos) {
                val = key.substr(eq + 1);
                key = key.substr(0, eq);
                hasVal = true;
            }
        } else if (a.size() == 2 && a[0] == '-') {
            key = a.substr(1);
        } else {
            o.checkParse.push_back(a); // files for --check-parse
            continue;
        }
        if (!hasVal && !isFlag(key) && i + 1 < argc) {
            val = argv[++i];
            hasVal = true;
        }
        if (key == "config") {
            if (!hasVal || !loadConfig(o, val, err)) {
                if (err.empty()) err = "--config needs a value";
                return false;
            }
            continue;
        }
        if (!applyOption(o, key, val, hasVal, err)) return false;
    }
    return true;
}

// Line diff (LCS) with a little context, for the output files.
std::string lineDiff(const std::string& a, const std::string& b) {
    auto lines = [](const std::string& s) {
        std::vector<std::string> r;
        std::istringstream in(s);
        std::string l;
        while (std::getline(in, l)) r.push_back(l);
        return r;
    };
    auto A = lines(a), B = lines(b);
    size_t n = A.size(), m = B.size();
    std::vector<std::vector<int>> L(n + 1, std::vector<int>(m + 1, 0));
    for (size_t i = n; i-- > 0;)
        for (size_t j = m; j-- > 0;)
            L[i][j] = A[i] == B[j] ? L[i + 1][j + 1] + 1 : std::max(L[i + 1][j], L[i][j + 1]);
    std::vector<std::pair<char, std::string>> ops;
    size_t i = 0, j = 0;
    while (i < n || j < m) {
        if (i < n && j < m && A[i] == B[j]) ops.push_back({' ', A[i++]}), j++;
        else if (j < m && (i == n || L[i][j + 1] >= L[i + 1][j])) ops.push_back({'+', B[j++]});
        else ops.push_back({'-', A[i++]});
    }
    std::string out;
    const int ctx = 2;
    std::vector<bool> show(ops.size(), false);
    for (size_t k = 0; k < ops.size(); ++k)
        if (ops[k].first != ' ')
            for (long d = -ctx; d <= ctx; ++d)
                if ((long)k + d >= 0 && (long)k + d < (long)ops.size()) show[k + d] = true;
    bool gap = false;
    for (size_t k = 0; k < ops.size(); ++k) {
        if (!show[k]) {
            if (!gap && !out.empty()) out += "...\n";
            gap = true;
            continue;
        }
        gap = false;
        out += ops[k].first;
        out += ops[k].second + "\n";
    }
    return out;
}

double lastNumber(const std::string& s, bool& ok) {
    ok = false;
    double v = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (std::isdigit((unsigned char)s[i]) || (s[i] == '-' && i + 1 < s.size() && std::isdigit((unsigned char)s[i + 1]))) {
            size_t used = 0;
            try {
                v = std::stod(s.substr(i), &used);
                ok = true;
                i += used - 1;
            } catch (...) {
            }
        }
    }
    return v;
}

// One text per region; [0] is the target function.
using Cand = std::vector<std::string>;

// Where the time goes (--show-timings), in microseconds summed over workers.
struct Timings {
    std::atomic<long long> permute{0}, write{0}, compile{0}, score{0};
    std::atomic<long> generated{0};
} gTimes;

struct Stopwatch {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    long long us() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    }
};

// FNV-1a: the same on every platform and build, so checkpoints can store hashes.
uint64_t fnv64(const std::string& s, uint64_t h = 14695981039346656037ull) {
    for (unsigned char ch : s) h = (h ^ ch) * 1099511628211ull;
    return h;
}

size_t hashCand(const Cand& c) {
    std::string all;
    for (auto& t : c) all += t + '\x01';
    return (size_t)fnv64(all);
}

// The random generator of candidate number idx: every candidate has its own,
// so a run can be resumed from any index.
Rng candRng(uint64_t seed, long idx) {
    uint64_t z = seed + 0x9E3779B97F4A7C15ull * (uint64_t)(idx + 1);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return Rng(z ^ (z >> 31));
}

struct Workspace {
    std::vector<Region> regions;
    Cand base;
    std::shared_ptr<MacroExpander> macro; // PERM_* macros in the target function
    bool passesOn = true;                 // false: only the macros are expanded
    std::map<std::string, std::string> files; // original contents of the files with regions
    std::string root;

    // New contents of every file that holds a region.
    std::map<std::string, std::string> render(const Cand& c) const {
        std::map<std::string, std::string> out;
        for (auto& [file, text] : files) {
            std::vector<std::pair<const Region*, const std::string*>> parts;
            for (size_t i = 0; i < regions.size(); ++i)
                if (regions[i].file == file) parts.push_back({&regions[i], &c[i]});
            out[file] = spliceRegions(text, parts);
        }
        return out;
    }
};

struct Evaluator {
    const Options& o;
    const Workspace& ws;
    ScoreConfig sc;
    std::string symbol, targetSymbol;
    std::vector<Insn> target;
    std::vector<Mirror> mirrors; // one per worker
    // What each worker's mirror holds now: files are only rewritten when their
    // content changes, so unchanged headers keep their timestamps and the
    // compiler's precompiled header stays valid.
    mutable std::vector<std::map<std::string, std::string>> written;

    std::string srcPath(int w) const { return mirrors[w].map(ws.regions[0].file); }
    std::string objPath(int w) const {
        return (fs::path(o.outputDir) / ".work" / ("w" + std::to_string(w) + ".obj")).string();
    }

    bool compile(int w, const Cand& c, std::string& log) const {
        Stopwatch sw;
        for (auto& [file, text] : ws.render(c)) {
            auto it = written[w].find(file);
            if (it != written[w].end() && it->second == text) continue;
            std::string path = mirrors[w].map(file);
            if (!writeFile(path, text)) {
                log = "can't write " + path;
                written[w].erase(file);
                return false;
            }
            written[w][file] = text;
        }
        std::string src = srcPath(w), obj = objPath(w);
        std::error_code ec;
        fs::remove(obj, ec);
        gTimes.write += sw.us();
        Stopwatch cw;
        std::string cmd = expandTemplate(o.compile, {{"src", src},
                                                     {"obj", obj},
                                                     {"dir", fs::path(src).parent_path().string()},
                                                     {"root", mirrors[w].dir()}});
        // Precompiled headers can't be trusted while headers are being edited:
        // VC6 checks them by timestamp, and an edit within the same second as
        // the .pch is missed. Compile scripts honour PERMUTER_NO_PCH.
        std::map<std::string, std::string> env;
        if (ws.files.size() > 1) env["PERMUTER_NO_PCH"] = "1";
        CmdResult r = runCommand(cmd, o.timeout, env);
        gTimes.compile += cw.us();
        log = r.output;
        if (r.timedOut) log += "\n(timed out)";
        return r.status == 0 && fs::exists(obj);
    }

    // Score of a compiled candidate; -1 if it couldn't be scored.
    long score(int w, std::vector<Insn>* insns, std::string& log) const {
        Stopwatch sw;
        struct Add {
            Stopwatch& sw;
            ~Add() { gTimes.score += sw.us(); }
        } add{sw};
        std::string obj = objPath(w);
        if (!o.scoreCmd.empty()) {
            CmdResult r = runCommand(expandTemplate(o.scoreCmd, {{"obj", obj}, {"src", srcPath(w)}}), o.timeout);
            bool ok;
            double v = lastNumber(r.output, ok);
            log = r.output; // on success it goes to score_output.txt (e.g. an asm diff)
            if (r.status != 0 || !ok) return -1;
            return (long)(v + 0.5);
        }
        std::vector<Insn> mine;
        if (!disassemble(sc, obj, symbol, mine, log)) return -1;
        if (insns) *insns = mine;
        return scoreInsns(sc, target, mine);
    }

    long eval(int w, const Cand& c, std::string& log, std::vector<Insn>* insns = nullptr) const {
        if (!compile(w, c, log)) return -1;
        return score(w, insns, log);
    }
};

struct State {
    std::mutex mu;
    Cand base, best;
    long baseScore = 0, bestScore = 0;
    long compiles = 0, failures = 0, improvements = 0;
    std::unordered_set<size_t> seen;
    int outputs = 0, ties = 0;
    // checkpointing: candidates are numbered in the order they are generated
    std::string key;           // what a checkpoint must match to be resumed
    uint64_t seed = 0;         // random mode
    long next = 0;             // index of the next candidate to generate
    long resumeFrom = 0;       // exhaustive: candidates before this were done by an earlier run
    long compilesAtStart = 0;  // -n counts this run's compiles
    std::set<long> inFlight;   // generated but not yet scored
};

// --- checkpoints ------------------------------------------------------------------
//
// <output-dir>/checkpoint.txt holds the search position, checkpoint_best.txt the
// best candidate and checkpoint_seen.txt the hashes of the candidates already tried
// (random mode). Candidate n of a run is a function of (key, seed, n) and, in random
// mode with --keep-prob, of the best candidate when it was generated: -j 1 always
// gives the same sequence, and a resumed run carries on from the first candidate
// that wasn't scored.

const char* const kRegionSep = "\n@@@cpp_permuter region@@@\n";

std::string checkpointKey(const Options& o, const std::vector<std::string>& base) {
    std::string k = o.function + '\x01' + o.mode + '\x01';
    for (auto& p : o.passes) k += p + ',';
    for (auto& w : o.weights) k += w + ',';
    for (auto& a : o.opAliases) k += a + ',';
    k += '\x01' + std::to_string(o.depth) + '\x01' + std::to_string(o.maxMutations) + '\x01' +
         std::to_string(o.keepProb) + '\x01';
    for (auto& r : base) k += r + '\x01';
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)fnv64(k));
    return buf;
}

// Call with st.mu held.
void saveCheckpoint(const Options& o, const State& st) {
    std::error_code ec;
    fs::create_directories(o.outputDir, ec);
    long next = st.inFlight.empty() ? st.next : *st.inFlight.begin();
    std::ostringstream c;
    c << "cpp_permuter checkpoint 1\n"
      << "key " << st.key << "\n"
      << "mode " << o.mode << "\n"
      << "seed " << st.seed << "\n"
      << "next " << next << "\n"
      << "compiles " << st.compiles << "\n"
      << "failures " << st.failures << "\n"
      << "improvements " << st.improvements << "\n"
      << "outputs " << st.outputs << "\n"
      << "best_score " << st.bestScore << "\n";
    std::string best;
    for (size_t i = 0; i < st.best.size(); ++i) best += (i ? kRegionSep : "") + st.best[i];
    std::string seen;
    if (o.mode == "random") {
        char buf[20];
        for (size_t h : st.seen) {
            std::snprintf(buf, sizeof buf, "%016llx\n", (unsigned long long)h);
            seen += buf;
        }
    }
    auto put = [&](const std::string& name, const std::string& text) {
        fs::path p = fs::path(o.outputDir) / name, tmp = p;
        tmp += ".tmp";
        if (writeFile(tmp.string(), text)) fs::rename(tmp, p, ec);
    };
    put("checkpoint_best.txt", best);
    put("checkpoint_seen.txt", seen);
    put("checkpoint.txt", c.str()); // last: it is what --resume looks for
}

bool loadCheckpoint(const Options& o, State& st, std::string& err) {
    std::string text;
    fs::path dir(o.outputDir);
    if (!readFile((dir / "checkpoint.txt").string(), text)) {
        err = "no checkpoint in " + o.outputDir;
        return false;
    }
    std::map<std::string, std::string> kv;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        size_t sp = line.find(' ');
        if (sp != std::string::npos) kv[line.substr(0, sp)] = line.substr(sp + 1);
    }
    if (kv["key"] != st.key) {
        err = "the checkpoint in " + o.outputDir +
              " is for a different function, source or search options (key " + kv["key"] + ", now " + st.key + ")";
        return false;
    }
    try {
        st.seed = std::stoull(kv["seed"]);
        st.next = st.resumeFrom = std::stol(kv["next"]);
        st.compiles = st.compilesAtStart = std::stol(kv["compiles"]);
        st.failures = std::stol(kv["failures"]);
        st.improvements = std::stol(kv["improvements"]);
        st.outputs = std::stoi(kv["outputs"]);
        long bestScore = std::stol(kv["best_score"]);
        std::string best;
        if (bestScore < st.bestScore && readFile((dir / "checkpoint_best.txt").string(), best)) {
            Cand c;
            size_t at = 0, sep;
            std::string s = kRegionSep;
            while ((sep = best.find(s, at)) != std::string::npos) {
                c.push_back(best.substr(at, sep - at));
                at = sep + s.size();
            }
            c.push_back(best.substr(at));
            if (c.size() == st.base.size()) {
                st.best = c;
                st.bestScore = bestScore;
            }
        }
    } catch (...) {
        err = "can't read " + (dir / "checkpoint.txt").string();
        return false;
    }
    if (o.mode == "random") {
        std::string seen;
        readFile((dir / "checkpoint_seen.txt").string(), seen);
        std::istringstream sin(seen);
        while (std::getline(sin, line))
            if (!line.empty()) st.seen.insert((size_t)std::stoull(line, nullptr, 16));
    } else {
        st.next = 0; // exhaustive: replayed from the start, see runExhaustive
    }
    return true;
}

// Diff of every region that changed, with a header per region when there are several.
std::string candDiff(const Workspace& ws, const Cand& c) {
    std::string out;
    for (size_t i = 0; i < c.size(); ++i) {
        if (c[i] == ws.base[i]) continue;
        if (ws.regions.size() > 1) out += "@@ " + ws.regions[i].name + " (" + fs::path(ws.regions[i].file).filename().string() + ")\n";
        out += lineDiff(ws.base[i], c[i]);
    }
    return out;
}

void writeOutput(const Options& o, const Evaluator& ev, State& st, const Cand& c, long score,
                 const std::vector<Insn>& insns, const std::string& scoreOutput) {
    const Workspace& ws = ev.ws;
    std::string dir = (fs::path(o.outputDir) / ("output-" + std::to_string(score) + "-" +
                                                std::to_string(++st.outputs)))
                          .string();
    fs::create_directories(dir);
    std::string funcs;
    for (size_t i = 0; i < c.size(); ++i) {
        if (i > 0 && c[i] == ws.base[i]) continue;
        if (ws.regions.size() > 1) funcs += "// " + ws.regions[i].name + " in " + ws.regions[i].file + "\n";
        funcs += c[i] + "\n\n";
    }
    writeFile(dir + "/function.cpp", funcs);
    auto rendered = ws.render(c);
    writeFile(dir + "/source.cpp", rendered[ws.regions[0].file]);
    for (auto& [file, text] : rendered) // changed headers, under their own names
        if (file != ws.regions[0].file && text != ws.files.at(file))
            writeFile(dir + "/" + fs::path(file).filename().string(), text);
    std::string diff = candDiff(ws, c);
    writeFile(dir + "/diff.txt", diff);
    if (!insns.empty()) writeFile(dir + "/asm_diff.txt", diffInsns(ev.sc, ev.target, insns));
    writeFile(dir + "/score.txt", std::to_string(score) + "\n");
    if (!o.scoreCmd.empty()) writeFile(dir + "/score_output.txt", scoreOutput);
    std::cout << "\n[" << score << "] " << (score < st.bestScore ? "new best (was " + std::to_string(st.bestScore) + ")" : std::string("tie"))
              << ", written to " << dir
              << "\n"
              << diff << std::flush;
}

// Records a scored candidate. Returns true if it was a match and we should stop.
bool report(const Options& o, const Evaluator& ev, State& st, const Cand& c, long score,
            const std::vector<Insn>& insns, const std::string& log, long idx = -1) {
    std::lock_guard<std::mutex> lk(st.mu);
    st.inFlight.erase(idx);
    st.compiles++;
    if (score < 0) {
        st.failures++;
        if (o.verbose) std::cout << "\ncandidate failed:\n" << log << "\n";
        return false;
    }
    bool wanted = o.onlyBelow < 0 || score < o.onlyBelow;
    if (score < st.bestScore) {
        if (wanted) writeOutput(o, ev, st, c, score, insns, log);
        st.bestScore = score;
        st.best = c;
        st.improvements++;
    } else if (o.keepTies && score == st.bestScore && score < st.baseScore && wanted && st.ties < 200) {
        st.ties++;
        writeOutput(o, ev, st, c, score, insns, log);
    }
    return score == 0 && !o.keepGoing;
}

void printStatus(State& st) {
    std::lock_guard<std::mutex> lk(st.mu);
    std::cout << "\riterations: " << st.compiles << ", failed: " << st.failures
              << ", base: " << st.baseScore << ", best: " << st.bestScore << "      "
              << std::flush;
}

// One random candidate derived from start; empty if nothing applied. With
// several regions, half the mutations go to the target function.
// A global's declaration region switched to its other form, or back.
std::string toggledGlobal(const Workspace& ws, const Cand& c, size_t r) {
    return c[r] == ws.base[r] ? ws.regions[r].alt : ws.base[r];
}

std::string noSpace(const std::string& s) {
    std::string r;
    for (char ch : s)
        if (!std::isspace((unsigned char)ch)) r += ch;
    return r;
}

// The calling convention a convention site holds in c (an index into its alts), or -1.
int conventionChoice(const Workspace& ws, const Cand& c, size_t r) {
    auto& alts = ws.regions[r].alts;
    for (size_t i = 0; i < alts.size(); ++i)
        if (noSpace(alts[i]) == noSpace(c[r])) return (int)i;
    return -1;
}

// Sets every site of r's function to the same calling convention.
void setConvention(const Workspace& ws, Cand& c, size_t r, int choice) {
    for (size_t j = 0; j < c.size(); ++j)
        if (ws.regions[j].link == ws.regions[r].link && !ws.regions[j].alts.empty())
            c[j] = ws.regions[j].alts[choice];
}

Cand randomCandidate(const Options& o, const Workspace& ws, const std::vector<PassGroup>& groups,
                     const Cand& start, Rng& rng) {
    int total = 0;
    for (auto& g : groups) total += g.weight();
    if (total <= 0) return {};
    int k = std::uniform_int_distribution<int>(1, std::max(1, o.maxMutations))(rng);
    Cand c = start;
    std::vector<size_t> funcs, globals; // regions by kind; funcs[0] is the target
    for (size_t i = 0; i < c.size(); ++i) (ws.regions[i].isToggle() ? globals : funcs).push_back(i);
    for (int m = 0; m < k; ++m) {
        // a global's declaration: one mutation in eight
        if (!globals.empty() && std::uniform_int_distribution<int>(0, 7)(rng) == 0) {
            size_t g = globals[std::uniform_int_distribution<size_t>(0, globals.size() - 1)(rng)];
            if (!ws.regions[g].alts.empty()) {
                int n = (int)ws.regions[g].alts.size();
                int cur = conventionChoice(ws, c, g);
                int pick = std::uniform_int_distribution<int>(0, n - 2)(rng);
                if (cur >= 0 && pick >= cur) pick++;
                setConvention(ws, c, g, pick);
                continue;
            }
            c[g] = toggledGlobal(ws, c, g);
            continue;
        }
        size_t r = 0;
        if (funcs.size() > 1 && std::uniform_int_distribution<int>(0, 1)(rng) == 1)
            r = funcs[std::uniform_int_distribution<size_t>(1, funcs.size() - 1)(rng)];
        for (int attempt = 0; attempt < 10; ++attempt) {
            int x = std::uniform_int_distribution<int>(0, total - 1)(rng);
            const PassGroup* g = &groups.back();
            for (auto& q : groups) {
                if (x < q.weight()) {
                    g = &q;
                    break;
                }
                x -= q.weight();
            }
            std::string out;
            if (randomGroupMutation(*g, c[r], rng, out)) {
                c[r] = out;
                break;
            }
        }
    }
    return c == start ? Cand{} : c;
}

void enumerateCand(const Workspace& ws, const std::vector<PassGroup>& groups, const Cand& c,
                   const std::function<bool(const Cand&, const std::string&)>& emit);

bool hasMacros(const Workspace& ws) { return ws.macro && ws.macro->hasMacros(); }

// One random candidate: from the best so far (with --keep-prob) or from the
// base with a fresh random expansion of the PERM macros, plus random passes.
// Empty if nothing changed.
Cand nextRandom(const Options& o, const Workspace& ws, const std::vector<PassGroup>& groups,
                const Cand& best, Rng& rng) {
    std::uniform_real_distribution<double> coin(0, 1);
    Cand start = ws.base;
    if (ws.passesOn && best != ws.base && coin(rng) < o.keepProb) {
        start = best;
    } else if (hasMacros(ws)) {
        start[0] = ws.macro->expand([&](int n) { return std::uniform_int_distribution<int>(0, n - 1)(rng); });
        // a third of the time, the expansion on its own
        if (!ws.passesOn || (start != ws.base && coin(rng) < 1.0 / 3)) return start == ws.base ? Cand{} : start;
    }
    Cand c = randomCandidate(o, ws, groups, start, rng);
    if (c.empty() && start != ws.base) return start;
    return c;
}

// Every candidate of exhaustive mode, in order: each expansion of the PERM
// macros, then (when the passes are on) up to --depth passes or combos applied
// on top. emit returns 0 to stop, 1 for a new candidate, 2 for a repeat.
void exhaustiveCands(const Options& o, const Workspace& ws, const std::vector<PassGroup>& groups,
                     const std::function<int(const Cand&, const std::string&)>& emit) {
    std::vector<Cand> level;
    bool stop = false;
    if (hasMacros(ws)) {
        ws.macro->enumerate((size_t)o.maxCandidates, [&](const std::string& text) {
            Cand c = ws.base;
            c[0] = text;
            level.push_back(c);
            if (c != ws.base && emit(c, "PERM macros") == 0) stop = true;
            return !stop;
        });
    } else {
        level.push_back(ws.base);
    }
    if (!ws.passesOn) return;
    for (int d = 1; d <= o.depth && !stop; ++d) {
        std::vector<Cand> next;
        for (auto& c : level) {
            if (stop) break;
            enumerateCand(ws, groups, c, [&](const Cand& n, const std::string& g) {
                int r = emit(n, g);
                if (r == 0) stop = true;
                if (r == 1 && d < o.depth) next.push_back(n);
                return !stop;
            });
        }
        level = std::move(next);
    }
}

int runRandom(const Options& o, const Evaluator& ev, State& st, const std::vector<PassGroup>& groups) {
    std::vector<std::thread> workers;
    std::atomic<int> idle{0};
    for (int w = 0; w < o.jobs; ++w) {
        workers.emplace_back([&, w]() {
            int misses = 0;
            while (!gStop) {
                Cand best;
                long idx;
                {
                    std::lock_guard<std::mutex> lk(st.mu);
                    if (o.iterations && st.compiles - st.compilesAtStart >= o.iterations) break;
                    best = st.best;
                    idx = st.next++;
                    st.inFlight.insert(idx);
                }
                Rng rng = candRng(st.seed, idx);
                Stopwatch gen;
                Cand cand = nextRandom(o, ev.ws, groups, best, rng);
                gTimes.permute += gen.us();
                gTimes.generated++;
                bool fresh = false;
                if (!cand.empty()) {
                    std::lock_guard<std::mutex> lk(st.mu);
                    fresh = st.seen.insert(hashCand(cand)).second;
                }
                if (!fresh) {
                    {
                        std::lock_guard<std::mutex> lk(st.mu);
                        st.inFlight.erase(idx);
                    }
                    if (++misses > 2000) break; // nothing new left to try
                    continue;
                }
                misses = 0;
                std::string log;
                std::vector<Insn> insns;
                long s = ev.eval(w, cand, log, &insns);
                if (gStop && s < 0) break; // interrupted: leave it for a resumed run
                if (report(o, ev, st, cand, s, insns, log, idx)) gStop = true;
            }
            idle++;
        });
    }
    while (idle < o.jobs) {
        for (int i = 0; i < 20 && idle < o.jobs; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        printStatus(st);
        std::lock_guard<std::mutex> lk(st.mu);
        saveCheckpoint(o, st);
    }
    for (auto& t : workers) t.join();
    return 0;
}

// Every candidate one pass or combo away from c, in any region (for a global's
// declaration: the other form).
void enumerateCand(const Workspace& ws, const std::vector<PassGroup>& groups, const Cand& c,
                   const std::function<bool(const Cand&, const std::string&)>& emit) {
    bool stop = false;
    for (size_t r = 0; r < c.size() && !stop; ++r) {
        if (!ws.regions[r].alts.empty()) {
            bool seen = false; // one site per function
            for (size_t j = 0; j < r; ++j) seen |= ws.regions[j].link == ws.regions[r].link;
            int cur = conventionChoice(ws, c, r);
            for (int k = 0; k < (int)ws.regions[r].alts.size() && !seen && !stop; ++k) {
                if (k == cur) continue;
                Cand n = c;
                setConvention(ws, n, r, k);
                if (!emit(n, "calling_convention")) stop = true;
            }
            continue;
        }
        if (!ws.regions[r].alt.empty()) {
            Cand n = c;
            n[r] = toggledGlobal(ws, c, r);
            if (!emit(n, "extern_global")) stop = true;
            continue;
        }
        for (auto& g : groups) {
            if (stop) break;
            enumerateGroup(g, c[r], [&](const std::string& s) {
                Cand n = c;
                n[r] = s;
                if (!emit(n, g.name())) stop = true;
                return !stop;
            });
        }
    }
}

struct BeamNode {
    Cand source;
    std::string path;
    long score = -1;
};

// Offer one edit from each parent and pass before taking more from a
// prolific pass like reorder_saves. Only keep sources we will compile.
std::vector<BeamNode> beamChildren(const std::vector<BeamNode>& parents,
                                   const std::vector<PassGroup>& groups,
                                   size_t limit, State& st) {
    std::vector<BeamNode> children;
    std::vector<std::unique_ptr<Func>> funcs;
    for (auto& parent : parents) {
        std::string err;
        funcs.push_back(parseFunc(parent.source[0], err));
    }

    struct Stream {
        size_t parent;
        const Pass* pass;
        size_t visited = 0;
    };
    std::vector<Stream> streams;
    for (size_t i = 0; i < groups.size(); ++i) {
        for (size_t p = 0; p < parents.size(); ++p) {
            // Different parents get first pick from different passes.
            auto& g = groups[(i + p) % groups.size()];
            if (funcs[p] && g.weight() > 0) streams.push_back({p, g.passes.front()});
        }
    }

    // Passes expose a callback, not an iterator. Revisit only streams that
    // filled their quota, doubling it each round to bound the cost of replay.
    for (size_t quota = 1; !streams.empty() && !gStop; quota *= 2) {
        std::vector<Stream> more;
        for (auto& stream : streams) {
            size_t added = 0, skip = stream.visited;
            auto& parent = parents[stream.parent];
            stream.pass->enumerate(*funcs[stream.parent], [&](Mutation mutate) {
                if (gStop || added == quota || children.size() == limit) return false;
                if (skip) {
                    --skip;
                    return true;
                }
                ++stream.visited;
                Cand c{mutate()};
                if (c[0].empty()) return true;
                gTimes.generated++;
                if (!st.seen.insert(hashCand(c)).second) return true;
                std::string path = parent.path;
                if (!path.empty()) path += " -> ";
                children.push_back({std::move(c), path + stream.pass->name});
                ++added;
                return added < quota && children.size() < limit;
            });
            if (gStop || children.size() == limit) return children;
            if (added == quota) more.push_back(stream);
        }
        streams = std::move(more);
    }
    return children;
}

void runBeam(const Options& o, const Evaluator& ev, State& st, const std::vector<PassGroup>& groups) {
    std::vector<BeamNode> parents{{ev.ws.base, "", st.baseScore}};
    for (int level = 0; level < o.depth && !parents.empty() && !gStop; ++level) {
        long limit = o.beamBudget;
        if (o.iterations) limit = std::min(limit, o.iterations - st.compiles);
        if (limit <= 0) break;
        Stopwatch gen;
        auto children = beamChildren(parents, groups, (size_t)limit, st);
        gTimes.permute += gen.us();
        if (children.empty()) break;

        // Each worker owns a mirror. Consume scores in proposal order so
        // scheduling cannot change the winner of a tie or the next level.
        for (size_t start = 0; start < children.size() && !gStop; start += o.jobs) {
            size_t count = std::min((size_t)o.jobs, children.size() - start);
            struct Result {
                std::string log;
                std::vector<Insn> insns;
            };
            std::vector<Result> results(count);
            auto evaluate = [&](size_t w) {
                auto& node = children[start + w];
                node.score = ev.eval((int)w, node.source, results[w].log, &results[w].insns);
            };
            std::vector<std::thread> workers;
            for (size_t w = 1; w < count; ++w) workers.emplace_back(evaluate, w);
            evaluate(0);
            for (auto& worker : workers) worker.join();
            for (size_t w = 0; w < count; ++w) {
                auto& node = children[start + w];
                if (node.score >= 0 && node.score < st.bestScore)
                    std::cout << "beam improvement: " << node.path << "\n";
                if (report(o, ev, st, node.source, node.score, results[w].insns, results[w].log))
                    gStop = true;
            }
        }

        // Rank this level independently of the global best. Even a worse
        // intermediate program can lead to a match after the next edit.
        children.erase(std::remove_if(children.begin(), children.end(),
                                      [](const BeamNode& n) { return n.score < 0; }), children.end());
        std::stable_sort(children.begin(), children.end(),
                         [](const BeamNode& a, const BeamNode& b) { return a.score < b.score; });
        if (children.size() > (size_t)o.beamWidth) children.resize(o.beamWidth);
        parents = std::move(children);
        std::cout << "beam depth " << level + 1 << ": " << parents.size() << " retained, "
                  << st.compiles << " compiles so far, best " << st.bestScore << "\n" << std::flush;
    }
}

int runExhaustive(const Options& o, const Evaluator& ev, State& st, const std::vector<PassGroup>& groups) {
    std::mutex qmu;
    std::condition_variable qcv;
    std::deque<std::pair<long, Cand>> queue; // candidate index, candidate
    bool done = false;
    long produced = 0;

    auto worker = [&](int w) {
        while (true) {
            Cand cand;
            long idx;
            {
                std::unique_lock<std::mutex> lk(qmu);
                qcv.wait(lk, [&] { return !queue.empty() || done || gStop; });
                if (gStop || (queue.empty() && done)) return;
                idx = queue.front().first;
                cand = std::move(queue.front().second);
                queue.pop_front();
            }
            qcv.notify_all();
            std::string log;
            std::vector<Insn> insns;
            long s = ev.eval(w, cand, log, &insns);
            if (gStop && s < 0) return; // interrupted: leave it for a resumed run
            if (report(o, ev, st, cand, s, insns, log, idx)) {
                gStop = true;
                qcv.notify_all();
            }
        }
    };
    std::vector<std::thread> workers;
    for (int w = 0; w < o.jobs; ++w) workers.emplace_back(worker, w);

    std::thread producer([&]() {
        Stopwatch gen;
        long long waited = 0;
        exhaustiveCands(o, ev.ws, groups, [&](const Cand& n, const std::string&) {
            gTimes.generated++;
            if (gStop || produced >= o.maxCandidates) return 0;
            long idx;
            {
                // the order doesn't depend on the scores, so a resumed run replays the
                // earlier candidates (without compiling them) to get the same 'seen'
                std::lock_guard<std::mutex> lk(st.mu);
                idx = st.next++;
                if (!st.seen.insert(hashCand(n)).second) return 2;
                if (idx < st.resumeFrom) {
                    produced++;
                    return 1;
                }
                st.inFlight.insert(idx);
            }
            produced++;
            Stopwatch wait;
            std::unique_lock<std::mutex> lk(qmu);
            qcv.wait(lk, [&] { return queue.size() < 256 || gStop; });
            queue.push_back({idx, n});
            qcv.notify_all();
            waited += wait.us();
            return 1;
        });
        gTimes.permute += gen.us() - waited;
        std::lock_guard<std::mutex> lk(qmu);
        done = true;
        qcv.notify_all();
    });

    while (true) {
        {
            std::lock_guard<std::mutex> lk(qmu);
            if ((done && queue.empty()) || gStop) break;
        }
        for (int i = 0; i < 20; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::lock_guard<std::mutex> lk(qmu);
            if ((done && queue.empty()) || gStop) break;
        }
        printStatus(st);
        std::lock_guard<std::mutex> lk(st.mu);
        saveCheckpoint(o, st);
    }
    producer.join();
    {
        std::lock_guard<std::mutex> lk(qmu);
        done = true;
    }
    qcv.notify_all();
    for (auto& t : workers) t.join();
    printStatus(st);
    std::cout << "\n" << produced << " candidates generated\n";
    return 0;
}

int dryRun(const Options& o, const Workspace& ws, const std::vector<PassGroup>& groups) {
    if (o.mode == "exhaustive") {
        long count = 0;
        std::unordered_set<size_t> seen = {hashCand(ws.base)};
        std::map<std::string, long> perGroup;
        exhaustiveCands(o, ws, groups, [&](const Cand& c, const std::string& g) {
            if (!seen.insert(hashCand(c)).second) return 2;
            perGroup[g]++;
            if (++count <= 50) std::cout << "=== " << g << " #" << perGroup[g] << "\n" << candDiff(ws, c);
            return count < o.maxCandidates ? 1 : 0;
        });
        for (auto& [g, n] : perGroup) std::cerr << g << ": " << n << " candidates\n";
        std::cerr << count << " candidates in total\n";
        return 0;
    }
    Rng rng(o.seedSet ? o.seed : 1);
    long n = o.iterations ? o.iterations : 10;
    for (long i = 0; i < n; ++i) {
        Cand c = nextRandom(o, ws, groups, ws.base, rng);
        std::cout << "=== random #" << i + 1 << "\n" << (c.empty() ? "(no change)\n" : candDiff(ws, c));
    }
    return 0;
}

// --check-parse: every function in the files must parse, and every pass's
// candidates must parse back.
int checkParse(const Options& o) {
    long funcs = 0, parseFails = 0, others = 0, sites = 0, siteFails = 0, cands = 0, badCands = 0;
    std::map<std::string, long> perPass;
    for (auto& path : o.checkParse) {
        std::string src;
        if (!readFile(path, src)) {
            std::cerr << "can't read " << path << "\n";
            parseFails++;
            continue;
        }
        for (auto& d : listDefinitions(src)) {
            funcs++;
            std::string text = src.substr(d.start, d.end - d.start);
            std::string err;
            auto f = parseFunc(text, err);
            if (!f) {
                parseFails++;
                std::cout << "PARSE FAIL " << path << ": " << d.name << ": " << err << "\n";
                continue;
            }
            forEachStmt(*f->body, [&](const Stmt& s) {
                if (s.kind == SK::Other) {
                    others++;
                    if (o.verbose) std::cout << "other " << path << ": " << d.name << ": " << f->textOf(s).substr(0, 60) << "\n";
                }
            });
            for (auto& site : exprSites(*f)) {
                sites++;
                if (!parseExpr(*f, site.b, site.e)) {
                    siteFails++;
                    if (o.verbose) std::cout << "expr " << path << ": " << d.name << ": " << f->tokText(site.b, site.e).substr(0, 60) << "\n";
                }
            }
            for (auto& p : allPasses()) {
                long n = 0;
                p.enumerate(*f, [&](Mutation m) {
                    std::string out = m();
                    cands++;
                    perPass[p.name]++;
                    std::string e2;
                    if (out.empty() || out == text || !parseFunc(out, e2)) {
                        badCands++;
                        std::cout << "BAD CANDIDATE " << path << ": " << d.name << " (" << p.name << ")"
                                  << (out.empty() ? ": empty" : out == text ? ": unchanged" : ": " + e2) << "\n";
                    }
                    return ++n < o.checkLimit;
                });
            }
        }
    }
    std::cout << o.checkParse.size() << " files, " << funcs << " functions, " << parseFails
              << " failed to parse\n"
              << others << " statements left unclassified (barriers), " << siteFails << " of "
              << sites << " expressions not understood\n"
              << cands << " candidates checked, " << badCands << " bad\n";
    for (auto& [name, n] : perPass) std::cout << "  " << name << ": " << n << "\n";
    return parseFails == 0 && badCands == 0 ? 0 : 1;
}

// Resolves "--also [FILE:]NAME" to a region.
bool findAlso(const std::string& spec, const std::string& srcPath, const std::vector<std::string>& dirs,
              Region& r, std::string& err) {
    std::string file, name = spec;
    size_t colon = spec.find(':');
    while (colon != std::string::npos && colon + 1 < spec.size() && spec[colon + 1] == ':')
        colon = spec.find(':', colon + 2); // skip "::"
    if (colon != std::string::npos) {
        file = spec.substr(0, colon);
        name = spec.substr(colon + 1);
    }
    std::vector<std::string> files;
    if (!file.empty()) {
        // relative to the current directory, else to the source's
        fs::path p = fs::absolute(file);
        if (!fs::exists(p)) p = fs::path(srcPath).parent_path() / file;
        files.push_back(fs::absolute(p).lexically_normal().string());
    }
    else {
        files.push_back(srcPath);
        for (auto& h : includedFiles(srcPath, dirs)) files.push_back(h);
    }
    for (auto& path : files) {
        std::string text;
        if (!readFile(path, text)) continue;
        auto defs = findDefinitions(text, name);
        if (defs.empty()) continue;
        r = {path, defs[0].first, defs[0].second, name};
        return true;
    }
    err = "--also " + spec + ": definition not found";
    return false;
}

} // namespace

int main(int argc, char** argv) {
    Options o;
    std::string err;
    if (!parseArgs(argc, argv, o, err)) {
        std::cerr << "error: " << err << "\n\n" << kUsage;
        return 2;
    }
    if (o.listPasses) {
        for (auto& p : allPasses()) std::cout << "  " << p.name << "\n      " << p.description << "\n";
        return 0;
    }
    if (o.passExamples) {
        std::cout << passExamplesMarkdown();
        return 0;
    }
    if (o.listDefs) {
        for (auto& path : o.checkParse) {
            std::string text;
            if (!readFile(path, text)) {
                std::cerr << "error: can't read " << path << "\n";
                return 1;
            }
            for (auto& d : listDefinitions(text)) std::cout << d.start << " " << d.end << " " << d.name << "\n";
        }
        return 0;
    }
    if (o.checkMode) {
        if (o.checkParse.empty()) {
            std::cerr << "error: --check-parse needs files\n";
            return 2;
        }
        return checkParse(o);
    }
    if (!o.checkParse.empty()) {
        std::cerr << "error: unexpected argument: " << o.checkParse[0] << "\n";
        return 2;
    }
    if (o.source.empty() || o.function.empty()) {
        std::cerr << "error: --source and --function are required\n\n" << kUsage;
        return 2;
    }
    std::string srcPath = fs::absolute(o.source).lexically_normal().string();
    std::string src;
    if (!readFile(srcPath, src)) {
        std::cerr << "error: can't read " << o.source << "\n";
        return 1;
    }
    size_t start, end;
    if (!locateFunction(src, o.function, start, end, err)) {
        std::cerr << "error: " << err << "\n";
        return 1;
    }
    if (!err.empty()) std::cerr << err << "\n";
    std::string funcText = src.substr(start, end - start);
    auto func = parseFunc(funcText, err);
    if (!func) {
        std::cerr << "error: can't parse " << o.function << ": " << err << "\n";
        return 1;
    }
    if (o.showAst) {
        std::cout << dumpStmt(*func, *func->body);
        std::cout << "params:";
        for (auto& p : func->params) std::cout << " " << p;
        std::cout << "\nlocals:";
        for (auto& l : func->locals) std::cout << " " << l;
        std::cout << "\n";
        return 0;
    }
    std::vector<PassGroup> groups;
    if (!parsePassSpecs(o.passes, groups, err)) {
        std::cerr << "error: " << err << "\n";
        return 2;
    }
    for (auto& w : o.weights) {
        size_t eq = w.find('=');
        bool found = false;
        if (eq != std::string::npos)
            for (auto& g : groups)
                if (g.name() == w.substr(0, eq)) {
                    try {
                        g.weightOverride = std::stoi(w.substr(eq + 1));
                        found = true;
                    } catch (...) {
                    }
                }
        if (!found) {
            std::cerr << "error: --weight " << w << ": expected NAME=N with NAME one of the -p passes/combos\n";
            return 2;
        }
    }
    if (o.mode == "beam") {
        if (!o.depthSet) o.depth = 3;
        if (o.depth < 1 || o.beamWidth < 1 || o.beamBudget < 1 || o.iterations < 0) {
            std::cerr << "error: beam needs positive depth, width and budget, and nonnegative -n\n";
            return 2;
        }
        if (o.resume || o.dryRun || !o.also.empty() || o.inlineCallees || o.externGlobals || o.callingConventions) {
            std::cerr << "error: beam searches the target alone and cannot resume or dry-run\n";
            return 2;
        }
        if (std::none_of(groups.begin(), groups.end(), [](const PassGroup& g) { return g.weight() > 0; })) {
            std::cerr << "error: beam needs at least one enabled pass\n";
            return 2;
        }
        for (auto& g : groups) {
            if (g.passes.size() != 1) {
                std::cerr << "error: beam takes one pass per step. Use -p a,b and --depth 2 instead of -p a+b\n";
                return 2;
            }
        }
    } else if (o.mode != "random" && o.mode != "exhaustive") {
        std::cerr << "error: --mode must be random, exhaustive or beam\n";
        return 2;
    }

    // the functions to permute
    Workspace ws;
    std::vector<std::string> dirs = o.includeDirs;
    if (dirs.empty()) dirs.push_back(fs::path(srcPath).parent_path().string());
    ws.root = o.mirrorRoot.empty() ? fs::path(srcPath).parent_path().string()
                                   : fs::absolute(o.mirrorRoot).lexically_normal().string();
    ws.regions.push_back({srcPath, start, end, o.function, ""});
    auto addRegion = [&](const Region& r) {
        for (auto& x : ws.regions)
            if (x.file == r.file && x.start < r.end && r.start < x.end) return; // overlaps
        ws.regions.push_back(r);
    };
    for (auto& spec : o.also) {
        Region r;
        if (!findAlso(spec, srcPath, dirs, r, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        addRegion(r);
    }
    if (o.inlineCallees)
        for (auto& r : inlineCallees(srcPath, start, end, *func, dirs, (size_t)o.maxCallees)) addRegion(r);
    if (o.externGlobals) {
        size_t eq = o.globalMacros.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 == o.globalMacros.size()) {
            std::cerr << "error: --global-macros " << o.globalMacros << ": expected DEFINE=EXTERN\n";
            return 2;
        }
        std::set<std::string> names;
        for (auto& t : func->toks)
            if (t.kind == TokKind::Ident) names.insert(t.text);
        std::string text;
        readFile(srcPath, text);
        for (auto& r : globalRegions(srcPath, text, names, o.globalMacros.substr(0, eq), o.globalMacros.substr(eq + 1)))
            addRegion(r);
    }
    if (o.callingConventions) {
        std::set<std::string> names = calledNames(*func);
        std::string self = o.function.substr(o.function.rfind(':') == std::string::npos ? 0 : o.function.rfind(':') + 1);
        names.insert(self);
        std::vector<std::string> files = {srcPath};
        for (auto& h : includedFiles(srcPath, dirs)) files.push_back(h);
        int link = 0;
        for (auto& r : ws.regions) link = std::max(link, r.link + 1);
        for (auto& r : conventionRegions(files, names, link)) addRegion(r);
    }
    for (auto& r : ws.regions) {
        if (!ws.files.count(r.file) && !readFile(r.file, ws.files[r.file])) {
            std::cerr << "error: can't read " << r.file << "\n";
            return 1;
        }
        std::string text = ws.files[r.file].substr(r.start, r.end - r.start);
        if (r.isToggle()) { // a global's declaration or a calling convention, not a function
            ws.base.push_back(text);
            continue;
        }
        if (ws.base.empty()) {
            ws.macro = std::make_shared<MacroExpander>(text);
            if (!ws.macro->error().empty()) {
                std::cerr << "error: " << r.name << ": " << ws.macro->error() << "\n";
                return 1;
            }
            if (ws.macro->hasMacros()) {
                text = ws.macro->first();
                // like decomp-permuter: macros alone, unless PERM_RANDOMIZE or -p
                ws.passesOn = ws.macro->randomize() || !o.passes.empty();
            }
        } else if (MacroExpander(text).hasMacros()) {
            std::cerr << "error: " << r.name << ": PERM macros are only supported in the target function\n";
            return 1;
        }
        if (groups.empty()) ws.passesOn = false;
        if (!parseFunc(text, err)) {
            std::cerr << "error: can't parse " << r.name << ": " << err << "\n";
            return 1;
        }
        ws.base.push_back(text);
    }
    // inline getters for use_getter: in the source and the headers it includes
    {
        std::vector<Getter> gs;
        std::map<std::string, std::string> fts;
        std::vector<std::string> files = {srcPath};
        for (auto& h : includedFiles(srcPath, dirs)) files.push_back(h);
        for (auto& file : files) {
            std::string text;
            if (!readFile(file, text)) continue;
            for (auto& g : findGetters(text)) gs.push_back(g);
            for (auto& [n, t] : findFieldTypes(text)) {
                auto it = fts.find(n);
                if (it == fts.end()) fts[n] = t;
                else if (it->second != t) it->second.clear();
            }
        }
        setGetters(gs);
        setFieldTypes(fts);
    }
    // operators with named out-of-line versions, for named_op
    {
        std::vector<OpAlias> as;
        for (auto& spec : o.opAliases) {
            size_t eq = spec.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 == spec.size()) {
                std::cerr << "error: --op-alias " << spec << ": expected OP=NAME\n";
                return 1;
            }
            as.push_back({spec.substr(0, eq), spec.substr(eq + 1)});
        }
        if (o.autoMethodAliases) {
            // "Name" and "Name_4086A0" both declared in the source or its headers, and one of them
            // called by the function: an inline method and its named out-of-line copy
            std::set<std::string> declared;
            std::vector<std::string> files = {srcPath};
            for (auto& h : includedFiles(srcPath, dirs)) files.push_back(h);
            for (auto& file : files) {
                std::string text;
                if (!readFile(file, text)) continue;
                auto toks = lex(text);
                for (size_t i = 0; i + 1 < toks.size(); ++i)
                    if (toks[i].kind == TokKind::Ident && toks[i + 1].text == "(") declared.insert(toks[i].text);
            }
            std::set<std::string> called;
            for (auto& r : ws.regions)
                if (!r.isToggle()) {
                    std::string ferr;
                    auto fn = parseFunc(ws.base[&r - &ws.regions[0]], ferr);
                    if (fn)
                        for (auto& n : calledNames(*fn)) called.insert(n);
                }
            for (auto& n : declared) {
                if (n.size() < 8 || n[n.size() - 7] != '_') continue;
                bool hex = true;
                for (size_t i = n.size() - 6; i < n.size(); ++i) hex &= std::isxdigit((unsigned char)n[i]) != 0;
                std::string base = n.substr(0, n.size() - 7);
                if (!hex || base.empty() || !declared.count(base)) continue;
                if (!called.count(n) && !called.count(base)) continue;
                as.push_back({base, n});
                if (o.verbose) std::cout << "method alias: " << base << " = " << n << "\n";
            }
        }
        setOpAliases(as);
    }
    if (o.listRegions || ws.regions.size() > 1) {
        std::cout << "permuting:\n";
        for (auto& r : ws.regions) std::cout << "  " << r.name << "  (" << r.file << ")\n";
        if (o.listRegions) return 0;
    }
    if (o.mode == "beam" && hasMacros(ws)) {
        std::cerr << "error: beam does not support PERM macros\n";
        return 2;
    }
    if (o.dryRun) return dryRun(o, ws, groups);

    if (o.compile.empty() || (o.targetObj.empty() && o.scoreCmd.empty())) {
        std::cerr << "error: --compile and --target-obj (or --score-cmd) are required\n";
        return 2;
    }
    if (o.jobs < 1) o.jobs = 1;

    Evaluator ev{o, ws};
    ev.sc.objdump = o.objdump;
    ev.sc.ignoreRelocNames = o.ignoreRelocNames;
    std::vector<std::string> realFiles;
    for (auto& [file, text] : ws.files) realFiles.push_back(file);
    for (int w = 0; w < o.jobs; ++w) {
        Mirror m;
        std::string dir = (fs::path(o.outputDir) / ".work" / ("w" + std::to_string(w))).string();
        if (!m.create(ws.root, dir, realFiles, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        ev.mirrors.push_back(m);
        ev.written.push_back(ws.files); // the mirror starts with copies of the originals
    }

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    auto cleanup = [&]() {
        std::error_code ec;
        for (auto& m : ev.mirrors) fs::remove_all(m.dir(), ec);
    };

    // the unmodified functions
    std::string log;
    if (!ev.compile(0, ws.base, log)) {
        std::cerr << "error: the unmodified source doesn't compile:\n" << log << "\n";
        cleanup();
        return 1;
    }
    if (o.scoreCmd.empty()) {
        if (o.symbol.empty()) {
            auto syms = listSymbols(ev.sc, ev.objPath(0), err);
            ev.symbol = guessSymbol(syms, o.function);
            if (ev.symbol.empty()) {
                std::cerr << "error: can't find the symbol for " << o.function
                          << " in the compiled object; pass --symbol\n";
                cleanup();
                return 1;
            }
        } else {
            ev.symbol = o.symbol;
        }
        ev.targetSymbol = o.targetSymbol.empty() ? ev.symbol : o.targetSymbol;
        if (!disassemble(ev.sc, o.targetObj, ev.targetSymbol, ev.target, err)) {
            std::cerr << "error: target: " << err << "\n";
            cleanup();
            return 1;
        }
        std::cout << "symbol: " << ev.symbol << " (" << ev.target.size() << " target instructions)\n";
    }
    std::vector<Insn> baseInsns;
    long base = ev.score(0, &baseInsns, log);
    if (base < 0) {
        std::cerr << "error: can't score the unmodified source:\n" << log << "\n";
        cleanup();
        return 1;
    }
    if (o.showBaseDiff && !baseInsns.empty()) std::cout << diffInsns(ev.sc, ev.target, baseInsns);
    std::cout << "base score: " << base << "\n";
    if (o.baseOnly) {
        cleanup();
        return base == 0 ? 0 : 3;
    }

    State st;
    st.base = st.best = ws.base;
    st.baseScore = st.bestScore = base;
    st.seen.insert(hashCand(ws.base));
    if (base == 0) {
        std::cout << "already matching\n";
        cleanup();
        return 0;
    }
    st.key = checkpointKey(o, ws.base);
    st.seed = o.seedSet ? o.seed : (uint64_t)std::random_device{}();
    if (o.resume) {
        if (!loadCheckpoint(o, st, err)) {
            std::cerr << "error: --resume: " << err << "\n";
            cleanup();
            return 1;
        }
        if (o.seedSet && o.seed != st.seed)
            std::cerr << "warning: --seed ignored, resuming with the checkpoint's seed " << st.seed << "\n";
        std::cout << "resuming at candidate " << st.resumeFrom << " (seed " << st.seed << ", " << st.compiles
                  << " compiles so far, best " << st.bestScore << ")\n";
        if (st.bestScore == 0 && !o.keepGoing) {
            std::cout << "the checkpoint already has a match\n";
            cleanup();
            return 0;
        }
    } else if (o.mode != "beam") {
        std::cout << "seed: " << st.seed << " (resume with --resume, same options)\n";
    }
    if (o.mode == "beam") {
        runBeam(o, ev, st, groups);
    } else {
        if (o.mode == "random") runRandom(o, ev, st, groups);
        else runExhaustive(o, ev, st, groups);
        std::lock_guard<std::mutex> lk(st.mu);
        saveCheckpoint(o, st);
    }
    cleanup();

    std::cout << "\n";
    if (st.bestScore == 0) std::cout << "MATCH found";
    else if (st.bestScore < base) std::cout << "best score " << st.bestScore << " (base " << base << ")";
    else std::cout << "no improvement over base score " << base;
    std::cout << " after " << st.compiles << " compiles (" << st.failures << " failed)\n";
    if (o.showTimings) {
        long n = std::max<long>(1, st.compiles);
        auto ms = [](long long us) { return std::to_string(us / 1000) + " ms"; };
        std::cout << "timings (summed over " << o.jobs << " workers):\n"
                  << "  permute: " << ms(gTimes.permute) << " for " << gTimes.generated
                  << " candidates generated\n"
                  << "  write:   " << ms(gTimes.write) << " (" << ms(gTimes.write / n) << " per compile)\n"
                  << "  compile: " << ms(gTimes.compile) << " (" << ms(gTimes.compile / n) << " per compile)\n"
                  << "  score:   " << ms(gTimes.score) << " (" << ms(gTimes.score / n) << " per compile)\n";
    }
    return st.bestScore == 0 ? 0 : 3;
}
