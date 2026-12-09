#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>

namespace stellar::experiment
{
// Default experiment settings shared by replicas and shab_client.
// STELLAR_EXPERIMENT_* environment overrides are read once at process startup.
// One binary supports every protocol and system size; changing these defaults
// still requires a rebuild. SEND_CUSTOM_MESSAGE=true selects client
// ingress. Shabdiz, native multi-shot TetraBFT and Simple-IT rotate leaders.
// Forget-IT rotates within an instance through Algorithm 1's view changes;
// each fresh benchmark instance still begins with the client-ingress leader.
// IT-HS Part One also rotates across its clock-scheduled views, with full
// SUGGEST/lock validation and background boosting. PBFT retains a healthy
// primary. pbft_rotating changes view after each batch.
//
// Scope: fault-free benchmarks. TetraBFT implements section 6.1's chained
// multi-shot path; Simple-IT implements Figure 2's non-speculative S/S_opt
// round progression and RBC/commit overlap. Their view change, timeouts,
// recovery/disabled rounds are NOT implemented. Simple-IT uses the existing
// full-value proposal/digest-vote RBC, without erasure coding or speculation.
// Forget-IT implements the native view state machine, using reliable TCP.
// Runtime crash/restart persistence is not wired; bounded benchmark instance
// retention and client ingress are outside the one-shot paper algorithm.
// IT-HS requires synchronized clocks and reliable channels as in Part One;
// it retains evidence across views, without the OPODIS storage optimization.
// Both PBFT policies use quorum-certified view changes and ordered replay
// within PBFT_HISTORY. The benchmark has one client ingress and volatile
// replica state. Crash/restart checkpoints are outside its scope. Do not
// report these adapters as complete fault-tolerant implementations of the
// papers.
//
// Example (set the same settings on every replica):
// STELLAR_EXPERIMENT_PROTOCOL=pbft ./src/stellar-core run --conf node.cfg
// Use shabdiz, iths, pbft_fixed (alias pbft), pbft_rotating, tetrabft, simple_it,
// simple_it_bracha, forget_it, or scp. Membership/system size comes from node.cfg, not this header.
// Set STELLAR_EXPERIMENT_WORKLOAD on shab_client as well as the replicas.
// Without overrides, existing scripts retain the defaults below.

enum YCSBWorkload
{
    WORKLOAD_A,
    WORKLOAD_B,
    WORKLOAD_F,
    WORKLOAD_W,

    // New explicit read-ratio workloads
    WORKLOAD_R0,
    WORKLOAD_R10,
    WORKLOAD_R20,
    WORKLOAD_R25,
    WORKLOAD_R40,
    WORKLOAD_R50,
    WORKLOAD_R60,
    WORKLOAD_R75,
    WORKLOAD_R80,
    WORKLOAD_R100
};

// Retain compile-time defaults for older experiment scripts that edit this header.
namespace defaults
{
// Protocol selection: all false selects Shabdiz.
inline constexpr bool ITHS_MODE = false;
inline constexpr bool PBFT_MODE = false;
inline constexpr bool PBFT_ROTATING = false;
inline constexpr bool ENABLE_SCP_TRACKING = false;
inline constexpr bool TETRABFT_MODE = false;
inline constexpr bool SIMPLE_IT_MODE = false;
inline constexpr bool FORGET_IT_MODE = false;

// Simple-IT variant: optimistic RBC (true) or Bracha RBC (false).
inline constexpr bool SIMPLE_IT_OPTIMISTIC = true;
inline constexpr bool NonPrune_MODE = false;
static_assert(int(ITHS_MODE) + int(PBFT_MODE) + int(ENABLE_SCP_TRACKING) +
                      int(TETRABFT_MODE) + int(SIMPLE_IT_MODE) +
                      int(FORGET_IT_MODE) <=
                  1,
              "Select only one consensus protocol");

// Shared TCP workload and server batching.
inline constexpr int CLIENT_PORT = 12000;
inline constexpr std::size_t SERVER_BATCH_SIZE = 100;

// IT-HS Part One: synchronized wall clocks, 2 Delta proposal wait, and views
// every 10 Delta from each instance's shared epoch. This is an actual wait
// even with no failures. Tune Delta to bound network/processing delays.
inline constexpr uint64_t ITHS_BLOG_DELTA_MS = 1000;
static_assert(ITHS_BLOG_DELTA_MS > 0 && ITHS_BLOG_DELTA_MS <= UINT64_MAX / 10);

// Forget-IT's known delay bound Delta: vote-2 timeout at 3 Delta, view change
// at 4 Delta, as in Algorithm 1. n=3f+1 is required for this protocol.
inline constexpr uint64_t FORGET_IT_DELTA_MS = 1000;
static_assert(FORGET_IT_DELTA_MS > 0 && FORGET_IT_DELTA_MS <= UINT64_MAX / 4);

// Retention and the existing Shabdiz forced-COLLECT experiment.
inline constexpr uint64_t MAX_VIEW_HISTORY = 1000;
inline constexpr uint64_t PBFT_HISTORY = 1000;
inline constexpr uint64_t NORMAL_PATH_WINDOW = 64;
inline constexpr uint64_t MAX_COLLECT_ATTEMPTS = 300;
inline constexpr int FORCE_COLLECT_AFTER_SEC = 3000;

// Updated Shabdiz only: T_w is independent of network delay and grows with w.
inline constexpr uint64_t SHABDIZ_VIEW_TIMEOUT_MS = 2000;
inline constexpr uint64_t SHABDIZ_VIEW_TIMEOUT_STEP_MS = 1;

// Benchmark ablation only. Disable collection, WISH/view-timeout recovery and
// COMMITTED-report catch-up. Preserve fast-path voting and normal view progress.
// Both modes keep 100 recent blocks and 100 execution markers in memory.
// Wait for all fixed peers before startup. A faulty/disconnected leader can
// stall this mode.
// Keep false when evaluating the complete protocol.
inline constexpr bool SHABDIZ_FAST_PATH_ONLY = false;

// Native SCP workload generator (not SCP consensus parameters).
inline constexpr int NUM_TEST_ACCOUNTS = 100;
inline constexpr int SCP_NATIVE_ROUNDS = 1;
inline constexpr int SCP_OPS_PER_TX = 100;

inline constexpr YCSBWorkload currentWorkload = WORKLOAD_W;
inline constexpr double zipfian_alpha = 0.99;
inline constexpr uint64_t zipfian_n = 1000000;

static_assert(SERVER_BATCH_SIZE > 0 && NORMAL_PATH_WINDOW > 0);
} // namespace defaults

namespace detail
{
// These settings are immutable after startup. No environment lookups occur in
// transaction processing, and protocol switches cannot alter a running node.
inline uint64_t
number(char const* name, uint64_t fallback, uint64_t minimum, uint64_t maximum)
{
    char const* raw = std::getenv(name);
    if (!raw)
        return fallback;
    std::string text(raw);
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument(std::string(name) +
                                    " must be an unsigned integer");
    uint64_t value;
    try
    {
        value = std::stoull(text);
    }
    catch (std::out_of_range const&)
    {
        throw std::invalid_argument(std::string(name) + " is out of range");
    }
    if (value < minimum || value > maximum)
        throw std::invalid_argument(std::string(name) + " is out of range");
    return value;
}

inline bool
boolean(char const* name, bool fallback)
{
    char const* raw = std::getenv(name);
    if (!raw)
        return fallback;
    std::string value(raw);
    if (value == "true" || value == "1")
        return true;
    if (value == "false" || value == "0")
        return false;
    throw std::invalid_argument(std::string(name) + " must be true or false");
}

inline std::string
protocol()
{
    char const* raw = std::getenv("STELLAR_EXPERIMENT_PROTOCOL");
    std::string value =
        raw                          ? raw
        : defaults::ITHS_MODE        ? "iths"
        : defaults::PBFT_MODE        ? (defaults::PBFT_ROTATING ? "pbft_rotating" : "pbft")
        : defaults::ENABLE_SCP_TRACKING ? "scp"
        : defaults::TETRABFT_MODE     ? "tetrabft"
        : defaults::SIMPLE_IT_MODE
            ? (defaults::SIMPLE_IT_OPTIMISTIC ? "simple_it" : "simple_it_bracha")
        : defaults::FORGET_IT_MODE ? "forget_it" : "shabdiz";
    if (value != "shabdiz" && value != "iths" && value != "pbft" &&
        value != "pbft_rotating" && value != "pbft_fixed" &&
        value != "scp" && value != "tetrabft" && value != "simple_it" &&
        value != "simple_it_bracha" && value != "forget_it")
        throw std::invalid_argument("Unknown STELLAR_EXPERIMENT_PROTOCOL: " +
                                    value);
    return value;
}

inline YCSBWorkload
workload()
{
    char const* raw = std::getenv("STELLAR_EXPERIMENT_WORKLOAD");
    if (!raw)
        return defaults::currentWorkload;
    char const* names[] = {
        "WORKLOAD_A",   "WORKLOAD_B",   "WORKLOAD_F",   "WORKLOAD_W",
        "WORKLOAD_R0",  "WORKLOAD_R10", "WORKLOAD_R20", "WORKLOAD_R25",
        "WORKLOAD_R40", "WORKLOAD_R50", "WORKLOAD_R60", "WORKLOAD_R75",
        "WORKLOAD_R80", "WORKLOAD_R100"};
    for (std::size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        if (std::string(raw) == names[i])
            return static_cast<YCSBWorkload>(i);
    throw std::invalid_argument(
        std::string("Unknown STELLAR_EXPERIMENT_WORKLOAD: ") + raw);
}
} // namespace detail

inline const std::string PROTOCOL = detail::protocol();
inline const bool ITHS_MODE = PROTOCOL == "iths";
inline const bool PBFT_ROTATING = PROTOCOL == "pbft_rotating";
inline const bool PBFT_MODE =
    PROTOCOL == "pbft" || PROTOCOL == "pbft_fixed" || PBFT_ROTATING;
inline const uint64_t PBFT_TIMEOUT_MS = detail::number(
    "STELLAR_EXPERIMENT_PBFT_TIMEOUT_MS", 2000, 1, 600000);
inline const bool ENABLE_SCP_TRACKING = PROTOCOL == "scp";
inline const bool TETRABFT_MODE = PROTOCOL == "tetrabft";
inline const bool SIMPLE_IT_MODE =
    PROTOCOL == "simple_it" || PROTOCOL == "simple_it_bracha";
inline const bool FORGET_IT_MODE = PROTOCOL == "forget_it";
inline const bool SIMPLE_IT_OPTIMISTIC =
    SIMPLE_IT_MODE ? PROTOCOL == "simple_it" : defaults::SIMPLE_IT_OPTIMISTIC;
inline const bool NonPrune_MODE =
    detail::boolean("STELLAR_EXPERIMENT_NONPRUNE", defaults::NonPrune_MODE);
inline const std::string SHABDIZ_MEMORY_MODE = [] {
    auto raw = std::getenv("STELLAR_EXPERIMENT_SHABDIZ_MEMORY_MODE");
    std::string mode = raw ? raw : "none";
    if (mode != "none" && mode != "drop_votes" && mode != "pause_pruning")
        throw std::invalid_argument("Unknown Shabdiz memory experiment mode: " + mode);
    return mode;
}();
inline uint64_t
memoryWindowStart()
{
    return detail::number("STELLAR_EXPERIMENT_MEMORY_START", 30000, 1, UINT32_MAX);
}
inline uint64_t
memoryWindowPeriod()
{
    return detail::number("STELLAR_EXPERIMENT_MEMORY_PERIOD", 10000, 2, UINT32_MAX);
}
inline uint64_t
memoryWindowLength()
{
    return detail::number("STELLAR_EXPERIMENT_MEMORY_LENGTH", 3000, 1, UINT32_MAX);
}
inline const int CLIENT_PORT = static_cast<int>(detail::number(
    "STELLAR_EXPERIMENT_CLIENT_PORT", defaults::CLIENT_PORT, 1, 65535));
inline const std::size_t SERVER_BATCH_SIZE = static_cast<std::size_t>(detail::number(
    "STELLAR_EXPERIMENT_BATCH_SIZE", defaults::SERVER_BATCH_SIZE, 1,
    std::numeric_limits<int>::max()));
inline const uint64_t ITHS_BLOG_DELTA_MS = detail::number(
    "STELLAR_EXPERIMENT_ITHS_DELTA_MS", defaults::ITHS_BLOG_DELTA_MS, 1, UINT64_MAX / 10);
inline const uint64_t FORGET_IT_DELTA_MS = detail::number(
    "STELLAR_EXPERIMENT_FORGET_IT_DELTA_MS", defaults::FORGET_IT_DELTA_MS, 1, UINT64_MAX / 4);
inline const int FORCE_COLLECT_AFTER_SEC = static_cast<int>(detail::number(
    "STELLAR_EXPERIMENT_FORCE_COLLECT_AFTER_SEC", defaults::FORCE_COLLECT_AFTER_SEC,
    0, std::numeric_limits<int>::max()));
inline const bool SHABDIZ_FORWARD_AHEAD = detail::boolean(
    "STELLAR_EXPERIMENT_SHABDIZ_FORWARD_AHEAD", false);
// The matched delivery experiment uses one write client with process-wide IDs.
inline const std::string CLIENT_OP_DELIVERY = [] {
    auto raw = std::getenv("STELLAR_EXPERIMENT_CLIENT_OP_DELIVERY");
    if (!raw && PROTOCOL == "shabdiz")
        raw = std::getenv("STELLAR_EXPERIMENT_SHABDIZ_OP_DELIVERY");
    std::string mode = raw ? raw : "off";
    if (mode != "off" && ((PROTOCOL != "shabdiz" && !FORGET_IT_MODE) ||
                          (mode != "ingress" && mode != "all")))
        throw std::invalid_argument("Invalid client operation delivery mode: " + mode);
    return mode;
}();
inline const bool CLIENT_OP_WINDOW = CLIENT_OP_DELIVERY != "off";
inline const bool LOCAL_BLOCK_PROFILE = detail::boolean(
    "STELLAR_EXPERIMENT_LOCAL_BLOCK_PROFILE", false);
inline const bool PROFILE_INGRESS_CALLBACKS = LOCAL_BLOCK_PROFILE && detail::boolean(
    "STELLAR_EXPERIMENT_PROFILE_CALLBACKS", false);
inline const bool CLIENT_OP_BROADCAST = CLIENT_OP_DELIVERY == "all";
// Delay from the first application commit to a five-second diagnostic capture.
inline const int SHABDIZ_TRACE_AFTER_SEC = static_cast<int>(detail::number(
    "STELLAR_EXPERIMENT_SHABDIZ_TRACE_AFTER_SEC", 0, 0, 86400));
inline const bool SHABDIZ_FAST_PATH_ONLY = detail::boolean(
    "STELLAR_EXPERIMENT_SHABDIZ_FAST_PATH_ONLY", defaults::SHABDIZ_FAST_PATH_ONLY);
inline const YCSBWorkload currentWorkload = detail::workload();

using defaults::MAX_VIEW_HISTORY;
using defaults::PBFT_HISTORY;
using defaults::NORMAL_PATH_WINDOW;
inline const uint64_t MAX_COLLECT_ATTEMPTS = detail::number(
    "STELLAR_EXPERIMENT_MAX_COLLECT_ATTEMPTS", defaults::MAX_COLLECT_ATTEMPTS,
    0, UINT32_MAX);
inline const uint64_t COLLECTION_START_VIEW = detail::number(
    "STELLAR_EXPERIMENT_COLLECTION_START_VIEW", 0, 0, UINT32_MAX);
using defaults::SHABDIZ_VIEW_TIMEOUT_MS;
using defaults::SHABDIZ_VIEW_TIMEOUT_STEP_MS;
using defaults::NUM_TEST_ACCOUNTS;
using defaults::SCP_NATIVE_ROUNDS;
using defaults::SCP_OPS_PER_TX;
using defaults::zipfian_alpha;
using defaults::zipfian_n;
} // namespace stellar::experiment

