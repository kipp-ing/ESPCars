#pragma once

#include <cstring>

namespace esphome::sd_logger {

/// What the `state` text sensor and the `logging` binary sensor are derived from.
struct LogStateFacts {
  bool failed;          ///< setup failed: no writer task, or no record ring
  bool closing;         ///< a shutdown or emergency close was requested
  bool mounted;         ///< producers are accepted; stays true during a debug freeze
  bool card_full_hold;  ///< the file is open, but writes wait for retention to free space
  bool frozen;          ///< the debug switch parked the writer
  bool read_only;       ///< the card failed the capacity check, so nothing is written to it
  const char *recovery_state;
};

inline constexpr const char *LOG_STATE_LOGGING = "logging";

/// One word for the state of the log. Both entities use this function, so they cannot disagree.
/// Recovery states pass through unchanged: `/sdlog/status` and the log use the same words.
inline const char *log_state(const LogStateFacts &facts) {
  if (facts.failed)
    return "failed";
  // The freeze leaves the file mounted: records wait in the rings and nothing reaches the card.
  if (facts.frozen && !facts.closing)
    return "frozen";
  if (facts.mounted)
    return facts.card_full_hold ? "card_full" : LOG_STATE_LOGGING;
  if (facts.closing)
    return "closed";
  // "idle" and "off" only say that no retry is running. "mounted" can appear for one poll, when the
  // file opens between the two reads.
  if (std::strcmp(facts.recovery_state, "mounted") == 0)
    return LOG_STATE_LOGGING;
  if (std::strcmp(facts.recovery_state, "idle") != 0 && std::strcmp(facts.recovery_state, "off") != 0)
    return facts.recovery_state;
  return facts.read_only ? "read_only" : "failed";
}

}  // namespace esphome::sd_logger
