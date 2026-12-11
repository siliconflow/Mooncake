#pragma once

#include <glog/logging.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>  // Required for std::true_type, std::false_type
#include <utility>

#include "types.h"
#include "utils.h"
#include "ylt/struct_json/json_reader.h"
#include "ylt/struct_json/json_writer.h"
#include "ylt/util/tl/expected.hpp"

namespace mooncake {

namespace rpc_log_detail {

// RPC tracing policy, resolved once from the environment.
//
// - vlog_demotion (MOONCAKE_RPC_VLOG_DEMOTION, default 1): the per-RPC
//   request/response trace is emitted at `level + vlog_demotion`. Call sites
//   pass 1, so by default the trace needs GLOG_v=2. Under load the trace alone
//   could reach ~1e5 lines/s and starve the log collector of the rare lines
//   that actually explain an incident.
// - slow_threshold_us (MOONCAKE_SLOW_RPC_THRESHOLD_US, default 100000): any RPC
//   slower than this is reported at WARNING as [SLOW-RPC] **regardless of the
//   VLOG level**, so stalls stay visible with GLOG_v=0. 0 disables the report.
struct RpcLogConfig {
    int vlog_demotion = 1;
    int64_t slow_threshold_us = 100000;
};

inline int EnvInt(const char* name, int fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return fallback;
    }
    char* end = nullptr;
    long parsed = std::strtol(value, &end, 10);
    if (end == value) {
        return fallback;
    }
    return static_cast<int>(parsed);
}

inline const RpcLogConfig& GetRpcLogConfig() {
    static const RpcLogConfig config = [] {
        RpcLogConfig c;
        int demotion = EnvInt("MOONCAKE_RPC_VLOG_DEMOTION", 1);
        c.vlog_demotion = (demotion < 0 || demotion > 3) ? 1 : demotion;
        int64_t threshold =
            static_cast<int64_t>(EnvInt("MOONCAKE_SLOW_RPC_THRESHOLD_US",
                                        static_cast<int>(100000)));
        c.slow_threshold_us = threshold < 0 ? 0 : threshold;
        return c;
    }();
    return config;
}

}  // namespace rpc_log_detail

/**
 * @brief RAII-style timer class for VLOG logging with request/response timing
 *
 * Usage example:
 * ScopedVLogTimer timer(1, "GetReplicaList");
 * timer.LogRequest("key=", key);
 * // ... do work ...
 * timer.LogResponse("replica_list=", replica_list);
 */
class ScopedVLogTimer {
   public:
    ScopedVLogTimer(int level, std::string_view function_name)
        : level_(level),
          function_name_(function_name),
          active_(VLOG_IS_ON(level + rpc_log_detail::GetRpcLogConfig()
                                      .vlog_demotion)) {
        // Taken unconditionally: the slow-RPC warning is emitted even when the
        // per-RPC trace is off, and one clock read per RPC is negligible.
        start_time_ = std::chrono::steady_clock::now();
    }

    // Call this *after* constructing the ScopedVLogTimer
    template <typename... Args>
    void LogRequest(Args&&... args) {
        if (active_) {
            std::ostringstream oss;
            static_cast<void>((oss << ... << std::forward<Args>(args)));
            VLOG(level_) << function_name_ << " request: " << oss.str();
        }
    }

    // Call this *before* the ScopedVLogTimer goes out of scope
    // For non-serializable types
    template <typename... Args>
    void LogResponse(Args&&... args) {
        const int64_t latency_us = ElapsedUs();
        MaybeWarnSlow(latency_us);
        if (active_) {
            std::ostringstream oss;
            (oss << ... << std::forward<Args>(args));

            VLOG(level_) << function_name_ << " response: " << oss.str()
                         << ", latency=" << latency_us << "us";
            logged_response_ = true;
        }
    }

    // Lazy evaluation version to avoid computing expensive arguments when
    // logging is disabled
    template <typename Func, typename... Args>
    void LogResponseLazy(Func&& func, Args&&... args) {
        const int64_t latency_us = ElapsedUs();
        MaybeWarnSlow(latency_us);
        if (active_) {
            auto result = func();
            LogResponse(std::forward<Args>(args)..., result);
        }
    }

    // Specialized method for logging tl::expected types efficiently
    template <typename T, typename... Args>
    void LogResponseExpected(const tl::expected<T, ErrorCode>& expected) {
        const int64_t latency_us = ElapsedUs();
        MaybeWarnSlow(latency_us);
        if (active_) {
            std::ostringstream oss;
            oss << expected_to_str(expected);
            VLOG(level_) << function_name_ << " response: " << oss.str()
                         << ", latency=" << latency_us << "us";
            logged_response_ = true;
        }
    }

    // For serializable types
    template <typename T>
    void LogResponseJson(const T& obj) {
        const int64_t latency_us = ElapsedUs();
        MaybeWarnSlow(latency_us);
        if (active_) {
            std::string json;
            struct_json::to_json(obj, json);

            VLOG(level_) << function_name_ << " response: " << json
                         << ", latency=" << latency_us << "us";
            logged_response_ = true;
        }
    }

    // Destructor logs *only* latency if LogResponse wasn't called
    ~ScopedVLogTimer() {
        const int64_t latency_us = ElapsedUs();
        MaybeWarnSlow(latency_us);
        if (active_ && !logged_response_) {
            VLOG(level_) << function_name_
                         << " finished, latency=" << latency_us << "us";
        }
    }

   private:
    int64_t ElapsedUs() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - start_time_)
            .count();
    }

    // Emitted at WARNING independent of the VLOG level: an RPC that took longer
    // than the configured threshold is the interesting event under load, while
    // the per-call request/response trace is not. Guarded by warned_slow_ so a
    // single timer instance reports at most once (LogResponse* and the
    // destructor would otherwise both report the same RPC).
    void MaybeWarnSlow(int64_t latency_us) {
        if (warned_slow_) {
            return;
        }
        const auto& cfg = rpc_log_detail::GetRpcLogConfig();
        if (cfg.slow_threshold_us <= 0 || latency_us < cfg.slow_threshold_us) {
            return;
        }
        warned_slow_ = true;
        LOG(WARNING) << "[SLOW-RPC] op=" << function_name_
                     << " latency_us=" << latency_us
                     << " threshold_us=" << cfg.slow_threshold_us;
    }

    int level_;
    std::string_view function_name_;
    std::chrono::steady_clock::time_point start_time_;
    bool active_;
    bool logged_response_ = false;
    bool warned_slow_ = false;
};

}  // namespace mooncake