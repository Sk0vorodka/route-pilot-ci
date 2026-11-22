// Route Pilot standalone solver. Runs the search in a separate process so
// the game keeps its frame rate, audio and input untouched. The physics is
// the vendored gd-sim library (from camila314/pathfinder), adapted here to
// Route Pilot's internal route format — no macro files are produced.
//
// Protocol (stdout, line-based):
//   PROGRESS <percent>          during the search
//   ROUTE <total-ticks>         when a route is found
//   <mask> <ticks>              one line per run, mask 0 or 1
//   FAILED <reason>             when no route was found
//
// Usage: route-pilot-sim --level <file> [--max-seconds N] [--seed N]

#include <Level.hpp>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

// PathFinder's Level2: tracks the highest object so a fall can be told from
// a completion.
struct SolverLevel : public Level {
    bool press = false;
    float highestY = 0;

    SolverLevel(std::string const& lvlString) : Level(lvlString) {
        for (auto& i : sections) {
            for (auto& j : i) {
                highestY = std::max(highestY, j->pos.y);
            }
        }
    }
};

bool levelEnd(SolverLevel& lvl) {
    return lvl.latestState().pos.x >= lvl.length;
}

// Simulate one candidate: the given click frames applied from the current
// position. Returns the frame reached, or 0 when the candidate died/rose
// out of bounds. Rolls the level back either way.
int tryInputs(SolverLevel& lvl, std::set<int> inputs) {
    auto frame = lvl.currentFrame();
    auto pressBefore = lvl.press;

    while (!inputs.empty() && !lvl.gameStates.back().dead) {
        if (inputs.contains(lvl.currentFrame())) {
            lvl.press = !lvl.press;
            inputs.erase(lvl.currentFrame());
        }
        lvl.runFrame(lvl.press);
    }
    int final = lvl.currentFrame();
    float lastY = lvl.latestState().pos.y;

    lvl.rollback(frame);
    lvl.press = pressBefore;

    if (lastY > 1300 || lastY < 0) return 0;
    return final;
}

struct SearchState {
    SolverLevel best; // Copy of the level whenever it progresses further.
    int trueBest = 0;
};

// One outer iteration of PathFinder's stochastic hill climb: sample click
// windows, commit the leading part of the winning one, escalate the rollback
// when nothing wins. Faithful to the original except for the output format.
void searchIteration(SolverLevel& lvl, SearchState& best, std::mt19937& rng,
                     int& fail, int& numAway, int iterations) {
    auto frame = lvl.currentFrame();
    std::uniform_int_distribution<int> dist(0, 999);

    std::set<int> bestInputs;
    int bestFrame = frame;
    for (int i = 0; i < iterations; i++) {
        std::set<int> inputs;
        for (int c = 0; c < 30; c++) inputs.insert(frame + dist(rng));
        int nf = tryInputs(lvl, inputs);
        if (nf > bestFrame) {
            bestFrame = nf;
            bestInputs = inputs;
            if (bestFrame - frame > 500 && fail < 1000) break;
        }
    }

    if (bestFrame == frame) {
        lvl.rollback(std::max(std::max(frame - fail, best.trueBest - numAway), 1));
        fail += 5;
        if (fail > numAway + 1000) {
            numAway += 1000;
            fail = 1;
            if (numAway > 10000) {
                numAway = 1000;
                best.trueBest = 0;
                lvl.rollback(1);
            }
        } else if (fail > 100) {
            fail += 50;
        }
    } else {
        for (int i = frame; i < bestFrame - static_cast<int>((bestFrame - frame) / 1.5); ++i) {
            if (bestInputs.contains(i)) lvl.press = !lvl.press;
            lvl.runFrame(lvl.press);
        }
    }

    if (lvl.currentFrame() > best.trueBest) {
        best.trueBest = lvl.currentFrame();
        fail = 0;
        numAway = 1000;
    }
    if (lvl.currentFrame() > best.best.currentFrame()) {
        best.best = lvl; // Level copy keeps the full state history.
    }
}

// The winning history as one button bit per 240 Hz frame, holding the press
// across the gaps that rollbacks leave in the state vector.
std::vector<uint8_t> buttonHistory(SolverLevel const& winner) {
    std::vector<uint8_t> frames;
    bool press = false;
    int previous = -1;
    for (auto const& state : winner.gameStates) {
        if (previous >= 0 && state.frame > previous + 1) {
            for (int f = previous + 1; f < state.frame; ++f) frames.push_back(press ? 1 : 0);
        }
        press = state.button != 0;
        frames.push_back(press ? 1 : 0);
        previous = state.frame;
    }
    return frames;
}

}

int main(int argc, char** argv) {
    std::string levelPath;
    int maxSeconds = 120;
    unsigned seed = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string key = argv[i];
        if (key == "--level") levelPath = argv[i + 1];
        else if (key == "--max-seconds") maxSeconds = std::atoi(argv[i + 1]);
        else if (key == "--seed") seed = std::strtoul(argv[i + 1], nullptr, 10);
    }
    if (levelPath.empty()) {
        std::cout << "FAILED no level file\n";
        return 1;
    }
    std::ifstream file(levelPath, std::ios::binary);
    if (!file) {
        std::cout << "FAILED level file unreadable\n";
        return 1;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    const std::string lvlString = buffer.str();

    try {
        SolverLevel lvl(lvlString);
        SearchState best{lvl, 0};
        std::mt19937 rng(seed ? seed : std::random_device{}());
        int fail = 1, numAway = 1000;
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(maxSeconds);
        double lastReported = -1;

        while (!levelEnd(lvl)) {
            searchIteration(lvl, best, rng, fail, numAway, 300);
            const double progress = std::min(
                lvl.latestState().pos.x / lvl.length * 100.0, 100.0);
            if (progress > lastReported + 0.5) {
                lastReported = progress;
                std::cout << "PROGRESS " << progress << "\n" << std::flush;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                std::cout << "FAILED time limit\n";
                return 2;
            }
        }

        std::uint64_t total = 0;
        std::vector<std::pair<int, std::uint32_t>> runs;
        for (auto pressed : buttonHistory(lvl)) {
            if (!runs.empty() && runs.back().first == pressed) {
                runs.back().second++;
            } else {
                runs.push_back({pressed ? 1 : 0, 1});
            }
            total++;
        }
        std::cout << "ROUTE " << total << "\n";
        for (auto const& run : runs) std::cout << run.first << ' ' << run.second << "\n";
        std::cout << "DONE\n";
        return 0;
    } catch (std::exception const& error) {
        std::cout << "FAILED " << error.what() << "\n";
        return 4;
    }
}
