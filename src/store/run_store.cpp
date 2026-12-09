#include "store/run_store.hpp"

#include <random>
#include <sstream>

#include "util/env.hpp"

using json = nlohmann::json;

namespace selfheal {

static std::string makeRunId() {
    // 48 random bits as hex. Not guessable by enumeration, and safe to use
    // in URLs and directory names (only [0-9a-f]).
    static std::mutex generatorMutex;
    static std::mt19937_64 generator{std::random_device{}()};
    std::lock_guard<std::mutex> lock(generatorMutex);
    std::ostringstream idStream;
    idStream << std::hex << (generator() & 0xFFFFFFFFFFFFull);
    std::string runId = idStream.str();
    while (runId.size() < 12) {
        runId = "0" + runId;
    }
    return runId;
}

std::string RunStore::createRun(const std::string& prompt) {
    std::lock_guard<std::mutex> lock(mutex_);
    RunRecord record;
    record.runId = makeRunId();
    record.prompt = prompt;
    record.createdMs = nowEpochMs();
    record.sandboxId = record.runId;
    runs_[record.runId] = record;
    return record.runId;
}

void RunStore::addEvent(const std::string& runId, const std::string& kind,
                        const std::string& message, const std::string& detail) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = runs_.find(runId);
    if (it == runs_.end()) {
        return;
    }
    RunEvent event;
    event.index = static_cast<int>(it->second.events.size());
    event.timestampMs = nowEpochMs();
    event.kind = kind;
    event.message = message;
    event.detail = detail;
    it->second.events.push_back(event);
}

void RunStore::update(const std::string& runId, const std::function<void(RunRecord&)>& change) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = runs_.find(runId);
    if (it != runs_.end()) {
        change(it->second);
    }
}

std::optional<RunRecord> RunStore::get(const std::string& runId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = runs_.find(runId);
    if (it == runs_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<json> RunStore::snapshot(const std::string& runId, int afterIndex) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = runs_.find(runId);
    if (it == runs_.end()) {
        return std::nullopt;
    }
    const RunRecord& record = it->second;

    json eventList = json::array();
    for (const RunEvent& event : record.events) {
        if (event.index > afterIndex) {
            eventList.push_back({
                {"index", event.index},
                {"ts", event.timestampMs},
                {"kind", event.kind},
                {"message", event.message},
                {"detail", event.detail},
            });
        }
    }

    bool isLive = record.status == "live";
    return json{
        {"run_id", record.runId},
        {"prompt", record.prompt},
        {"status", record.status},
        {"attempts", record.attemptsUsed},
        {"input_tokens", record.inputTokens},
        {"output_tokens", record.outputTokens},
        {"cold_start_ms", record.coldStartMs},
        {"created_ms", record.createdMs},
        {"finished_ms", record.finishedMs},
        {"preview_url", isLive ? "/preview/" + record.runId + "/" : ""},
        {"events", eventList},
    };
}

size_t RunStore::countActive() {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t activeCount = 0;
    for (auto& [runId, record] : runs_) {
        bool finished = record.status == "live" || record.status == "failed";
        if (!finished) {
            activeCount++;
        }
    }
    return activeCount;
}

}  // namespace selfheal
