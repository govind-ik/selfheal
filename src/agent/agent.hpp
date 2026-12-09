#pragma once

// The heal loop:
//   generate app.py + checks -> run in sandbox -> health check -> run checks
//   -> on failure send code + error + log tail back to the model -> retry.

#include <string>
#include <vector>

#include "agent/llm_client.hpp"
#include "json.hpp"
#include "sandbox/sandbox_manager.hpp"
#include "store/run_store.hpp"

namespace selfheal {

struct AgentConfig {
    int maxAttempts = 4;              // total model replies we will try
    int healthTimeoutSeconds = 20;    // app must answer GET / within this
    size_t logTailLines = 60;         // lines of app.log sent back to the model
    std::string sandboxRoot = "sandboxes";
};

struct HttpCheck {
    std::string name;
    std::string method;               // GET | POST | PUT | DELETE | PATCH
    std::string path;                 // relative, e.g. "api/todos"
    nlohmann::json body;              // null for no body
    int expectStatus = 200;
    std::string expectContains;       // optional substring of the response body
};

struct CheckOutcome {
    bool passed = false;
    std::string report;               // one line per check, for events and the model
};

class Agent {
public:
    Agent(LlmClient& llm, SandboxManager& sandboxes, RunStore& store, AgentConfig config);

    // Runs one build to completion (live or failed). Blocking.
    void runBuild(const std::string& runId);

private:
    struct HealthResult {
        bool healthy = false;
        long long elapsedMs = 0;
        std::string failure;
    };

    HealthResult waitForHealthy(const std::string& sandboxId, int port);
    CheckOutcome runChecks(int port, const std::vector<HttpCheck>& checks);

    LlmClient& llm_;
    SandboxManager& sandboxes_;
    RunStore& store_;
    AgentConfig config_;
};

// Exposed for tests.
std::vector<HttpCheck> parseChecks(const nlohmann::json& checksJson, std::string& error);
std::string extractJsonObject(const std::string& modelText);

}  // namespace selfheal
