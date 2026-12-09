#pragma once

// RunStore: in-memory record of every build ("run"): its status, the code
// each attempt produced, and an append-only event log the UI polls.

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"

namespace selfheal {

struct RunEvent {
    int index = 0;                 // position in the log; UI asks "after N"
    long long timestampMs = 0;
    std::string kind;              // info | step | success | failure | fix
    std::string message;
    std::string detail;            // optional: log tail, failed check, ...
};

struct RunRecord {
    std::string runId;
    std::string prompt;
    std::string status = "queued"; // queued | generating | starting | testing | fixing | live | failed
    std::string currentCode;
    nlohmann::json checks = nlohmann::json::array();
    int attemptsUsed = 0;
    int inputTokens = 0;
    int outputTokens = 0;
    long long createdMs = 0;
    long long finishedMs = 0;
    long long coldStartMs = -1;    // fork() -> first 200 on "/", last attempt
    std::string sandboxId;
    int port = 0;
    std::vector<RunEvent> events;
};

class RunStore {
public:
    // Creates a run and returns its id (12 lowercase hex characters).
    std::string createRun(const std::string& prompt);

    void addEvent(const std::string& runId, const std::string& kind,
                  const std::string& message, const std::string& detail = "");

    // Runs `change` on the record while holding the lock.
    void update(const std::string& runId, const std::function<void(RunRecord&)>& change);

    std::optional<RunRecord> get(const std::string& runId);

    // JSON for GET /api/runs/<id>?after=N : summary + events with index > afterIndex.
    std::optional<nlohmann::json> snapshot(const std::string& runId, int afterIndex);

    size_t countActive();

private:
    std::mutex mutex_;
    std::map<std::string, RunRecord> runs_;
};

}  // namespace selfheal
