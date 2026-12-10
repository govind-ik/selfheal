#include "agent/agent.hpp"

#include <filesystem>
#include <fstream>
#include <thread>

#include "httplib.h"
#include "util/env.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace selfheal {

// ---------------------------------------------------------------------------
// Prompts. The contract here is what makes self-repair reliable: one file,
// known packages, a known port, relative URLs, and checks we can run.
// ---------------------------------------------------------------------------
static const char* kSystemPrompt = R"PROMPT(You write small, complete web apps as ONE Python file named app.py.
The app runs in a locked-down sandbox and is tested automatically, so follow every rule:

1. Use only the Python standard library, fastapi, uvicorn and pydantic. Store data with sqlite3 in a file in the current directory (e.g. "data.db"). Create tables at startup if they do not exist.
2. The file must end with exactly:
   if __name__ == "__main__":
       import os, uvicorn
       uvicorn.run(app, host="127.0.0.1", port=int(os.environ["PORT"]))
3. GET / must return status 200 with a complete, good-looking HTML page (HTMLResponse) with inline CSS and JavaScript. No external CDNs, fonts or files.
4. In HTML and JavaScript use RELATIVE URLs only, e.g. fetch("api/items"), never fetch("/api/items"). The app is served under a path prefix.
5. JSON API endpoints live under /api/. POST endpoints take JSON bodies (pydantic models) and return 200.
6. Keep it under 250 lines. No authentication, no calls to other websites.

Reply with JSON only, no markdown, in this shape:
{"code": "<full contents of app.py>",
 "checks": [{"name": "short name", "method": "GET|POST|PUT|DELETE", "path": "api/...", "body": {...} or null, "expect_status": 200, "expect_contains": "text the response must contain, or empty string"}]}

Write exactly 3 checks that prove the main feature works through the JSON API, in order (for example: create an item, then list and see it). The checks run in order against a fresh, empty database.)PROMPT";

static std::string buildGeneratePrompt(const std::string& idea, const std::string& previousProblem) {
    std::string prompt = "Build this app:\n" + idea + "\n";
    if (!previousProblem.empty()) {
        prompt += "\nYour previous reply could not be used: " + previousProblem +
                  "\nReply again with valid JSON in the required shape.\n";
    }
    return prompt;
}

static std::string buildFixPrompt(const std::string& idea, const std::string& code,
                                  const std::string& failure, const std::string& logTail,
                                  const json& checks) {
    return "The app below was built for this idea:\n" + idea +
           "\n\nIt FAILED in the sandbox.\n\nWhat failed:\n" + failure +
           "\n\nLast lines of the app's stdout/stderr:\n" + (logTail.empty() ? "(empty)\n" : logTail) +
           "\nThese checks must pass (they are fixed; do not change the API they use):\n" + checks.dump(2) +
           "\n\nCurrent app.py:\n" + code +
           "\n\nFind the root cause and fix it. Reply with JSON only: {\"code\": \"<full corrected app.py>\"}";
}

// ---------------------------------------------------------------------------
// Parsing helpers
// ---------------------------------------------------------------------------
std::string extractJsonObject(const std::string& modelText) {
    // Models sometimes wrap JSON in ```json fences despite instructions.
    size_t firstBrace = modelText.find('{');
    size_t lastBrace = modelText.rfind('}');
    if (firstBrace == std::string::npos || lastBrace == std::string::npos || lastBrace < firstBrace) {
        return "";
    }
    return modelText.substr(firstBrace, lastBrace - firstBrace + 1);
}

std::vector<HttpCheck> parseChecks(const json& checksJson, std::string& error) {
    std::vector<HttpCheck> checks;
    if (!checksJson.is_array() || checksJson.empty()) {
        error = "'checks' must be a non-empty array";
        return checks;
    }
    for (const json& item : checksJson) {
        if (!item.is_object()) {
            error = "every check must be an object";
            return {};
        }
        HttpCheck check;
        check.name = item.value("name", std::string("check"));
        check.method = item.value("method", std::string("GET"));
        for (char& letter : check.method) {
            letter = static_cast<char>(std::toupper(static_cast<unsigned char>(letter)));
        }
        check.path = item.value("path", std::string(""));
        while (!check.path.empty() && check.path.front() == '/') {
            check.path.erase(0, 1);
        }
        check.body = item.contains("body") ? item["body"] : json(nullptr);
        check.expectStatus = item.value("expect_status", 200);
        if (item.contains("expect_contains") && item["expect_contains"].is_string()) {
            check.expectContains = item["expect_contains"].get<std::string>();
        }
        checks.push_back(check);
    }
    if (checks.size() > 6) {
        checks.resize(6);   // a runaway model should not turn into a load test
    }
    return checks;
}

static std::string truncateText(const std::string& text, size_t maxLength) {
    if (text.size() <= maxLength) {
        return text;
    }
    return text.substr(0, maxLength) + "...";
}

// ---------------------------------------------------------------------------
// Agent
// ---------------------------------------------------------------------------
Agent::Agent(LlmClient& llm, SandboxManager& sandboxes, RunStore& store, AgentConfig config)
    : llm_(llm), sandboxes_(sandboxes), store_(store), config_(std::move(config)) {}

Agent::HealthResult Agent::waitForHealthy(const std::string& sandboxId, int port) {
    HealthResult health;
    auto startTime = std::chrono::steady_clock::now();
    auto deadline = startTime + std::chrono::seconds(config_.healthTimeoutSeconds);

    httplib::Client client("127.0.0.1", port);
    client.set_connection_timeout(1, 0);
    client.set_read_timeout(5, 0);

    while (std::chrono::steady_clock::now() < deadline) {
        // Did the process die during startup (syntax error, import error...)?
        std::optional<std::string> exitVerdict = sandboxes_.checkExited(sandboxId);
        if (exitVerdict.has_value()) {
            health.failure = "The app process stopped during startup: " + *exitVerdict;
            return health;
        }

        httplib::Result response = client.Get("/");
        if (response) {
            health.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startTime).count();
            if (response->status == 200) {
                health.healthy = true;
                return health;
            }
            health.failure = "GET / returned HTTP " + std::to_string(response->status) +
                             " (must be 200). Body: " + truncateText(response->body, 300);
            return health;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    health.failure = "The app did not answer GET / within " +
                     std::to_string(config_.healthTimeoutSeconds) +
                     " seconds (is it listening on 127.0.0.1:$PORT?).";
    return health;
}

CheckOutcome Agent::runChecks(int port, const std::vector<HttpCheck>& checks) {
    CheckOutcome outcome;
    outcome.passed = true;

    httplib::Client client("127.0.0.1", port);
    client.set_connection_timeout(2, 0);
    client.set_read_timeout(10, 0);

    for (const HttpCheck& check : checks) {
        std::string url = "/" + check.path;
        std::string bodyText = check.body.is_null() ? "" : check.body.dump();

        httplib::Result response;
        if (check.method == "GET") {
            response = client.Get(url);
        } else if (check.method == "POST") {
            response = client.Post(url, bodyText, "application/json");
        } else if (check.method == "PUT") {
            response = client.Put(url, bodyText, "application/json");
        } else if (check.method == "PATCH") {
            response = client.Patch(url, bodyText, "application/json");
        } else if (check.method == "DELETE") {
            response = client.Delete(url, bodyText, "application/json");
        } else {
            outcome.passed = false;
            outcome.report += "FAIL " + check.name + ": unsupported method " + check.method + "\n";
            continue;
        }

        std::string requestLine = check.method + " " + url;
        if (!response) {
            outcome.passed = false;
            outcome.report += "FAIL " + check.name + " (" + requestLine + "): no response (" +
                              httplib::to_string(response.error()) + ")\n";
            continue;
        }

        bool statusMatches = response->status == check.expectStatus;
        bool bodyMatches = check.expectContains.empty() ||
                           response->body.find(check.expectContains) != std::string::npos;

        if (statusMatches && bodyMatches) {
            outcome.report += "PASS " + check.name + " (" + requestLine + " -> " +
                              std::to_string(response->status) + ")\n";
            continue;
        }

        outcome.passed = false;
        outcome.report += "FAIL " + check.name + " (" + requestLine + "): expected status " +
                          std::to_string(check.expectStatus);
        if (!check.expectContains.empty()) {
            outcome.report += " containing \"" + check.expectContains + "\"";
        }
        outcome.report += ", got " + std::to_string(response->status) + " with body: " +
                          truncateText(response->body, 300) + "\n";
    }
    return outcome;
}

void Agent::runBuild(const std::string& runId) {
    std::optional<RunRecord> record = store_.get(runId);
    if (!record.has_value()) {
        return;
    }
    const std::string idea = record->prompt;
    const std::string sandboxId = record->sandboxId;

    std::string currentCode;
    json checksJson = json::array();
    std::vector<HttpCheck> checks;
    std::string lastFailure;      // what went wrong last time, in words
    std::string lastLogTail;
    std::string replyProblem;     // the model's reply itself was unusable

    auto setStatus = [&](const std::string& status) {
        store_.update(runId, [&](RunRecord& run) { run.status = status; });
    };

    store_.addEvent(runId, "info", "Build started with " + llm_.name());

    for (int attempt = 1; attempt <= config_.maxAttempts; ++attempt) {
        store_.update(runId, [&](RunRecord& run) { run.attemptsUsed = attempt; });
        const std::string attemptLabel = "Attempt " + std::to_string(attempt) + "/" +
                                         std::to_string(config_.maxAttempts);

        // ---- 1. Ask the model: first a fresh app, later a fix. ----
        bool isFix = !checks.empty() && !currentCode.empty() && replyProblem.empty();
        std::string userPrompt;
        if (isFix) {
            setStatus("fixing");
            store_.addEvent(runId, "fix", attemptLabel + ": sending the error to the model for a fix");
            userPrompt = buildFixPrompt(idea, currentCode, lastFailure, lastLogTail, checksJson);
        } else {
            setStatus("generating");
            store_.addEvent(runId, "step", attemptLabel + ": asking the model to write the app");
            userPrompt = buildGeneratePrompt(idea, replyProblem);
        }

        LlmResult reply = llm_.complete(kSystemPrompt, userPrompt);
        store_.update(runId, [&](RunRecord& run) {
            run.inputTokens += reply.inputTokens;
            run.outputTokens += reply.outputTokens;
        });
        if (reply.ok) {
            store_.addEvent(runId, "info", "Reply from " + reply.modelUsed + " (" +
                            std::to_string(reply.inputTokens) + " in / " +
                            std::to_string(reply.outputTokens) + " out tokens)");
        }
        if (!reply.ok) {
            store_.addEvent(runId, "failure", "Model call failed: " + reply.error);
            // A model/API error is not something another attempt can heal.
            setStatus("failed");
            store_.update(runId, [&](RunRecord& run) { run.finishedMs = nowEpochMs(); });
            return;
        }

        // ---- 2. Parse the reply. ----
        json replyJson = json::parse(extractJsonObject(reply.text), nullptr, false);
        if (replyJson.is_discarded() || !replyJson.contains("code") || !replyJson["code"].is_string() ||
            replyJson["code"].get<std::string>().empty()) {
            replyProblem = "it was not valid JSON with a non-empty \"code\" string";
            store_.addEvent(runId, "failure", attemptLabel + ": model reply was not usable JSON",
                            truncateText(reply.text, 500));
            continue;
        }
        replyProblem.clear();
        currentCode = replyJson["code"].get<std::string>();

        // Checks are taken from the FIRST usable reply only and then frozen:
        // a fix must not be able to "pass" by weakening its own tests.
        if (checks.empty()) {
            std::string checksError;
            json proposedChecks = replyJson.contains("checks") ? replyJson["checks"] : json();
            checks = parseChecks(proposedChecks, checksError);
            if (checks.empty()) {
                replyProblem = checksError;
                store_.addEvent(runId, "failure", attemptLabel + ": model sent no usable checks", checksError);
                continue;
            }
            checksJson = proposedChecks;
            std::string checkNames;
            for (const HttpCheck& check : checks) {
                checkNames += "- " + check.name + " (" + check.method + " /" + check.path + ")\n";
            }
            store_.addEvent(runId, "info", "Model wrote " + std::to_string(checks.size()) +
                            " checks (frozen for all attempts)", checkNames);
        }
        store_.update(runId, [&](RunRecord& run) {
            run.currentCode = currentCode;
            run.checks = checksJson;
        });

        // ---- 3. Write app.py into a fresh directory for this attempt. ----
        // Fresh dir = fresh database, so checks always start from empty state.
        fs::path attemptDir = fs::path(config_.sandboxRoot) / runId / ("attempt-" + std::to_string(attempt));
        std::error_code fsError;
        fs::create_directories(attemptDir, fsError);
        {
            std::ofstream appFile(attemptDir / "app.py");
            appFile << currentCode;
        }

        // ---- 4. Start it in the sandbox. ----
        setStatus("starting");
        std::string spawnError;
        std::optional<SandboxInfo> sandbox =
            sandboxes_.spawn(sandboxId, fs::absolute(attemptDir).string(), spawnError);
        if (!sandbox.has_value()) {
            store_.addEvent(runId, "failure", "Sandbox could not start: " + spawnError);
            setStatus("failed");
            store_.update(runId, [&](RunRecord& run) { run.finishedMs = nowEpochMs(); });
            return;
        }
        store_.addEvent(runId, "step", "Sandbox started (pid " + std::to_string(sandbox->pid) +
                        ", port " + std::to_string(sandbox->port) + ")");

        // ---- 5. Health check: GET / must answer 200. ----
        HealthResult health = waitForHealthy(sandboxId, sandbox->port);
        if (!health.healthy) {
            lastFailure = health.failure;
            lastLogTail = readLogTail(sandbox->logPath, config_.logTailLines);
            store_.addEvent(runId, "failure", attemptLabel + ": " + health.failure, lastLogTail);
            sandboxes_.kill(sandboxId);
            continue;
        }
        store_.update(runId, [&](RunRecord& run) { run.coldStartMs = health.elapsedMs; });
        store_.addEvent(runId, "step", "App answered GET / in " + std::to_string(health.elapsedMs) +
                        " ms (cold start)");

        // ---- 6. Run the frozen checks. ----
        setStatus("testing");
        CheckOutcome outcome = runChecks(sandbox->port, checks);
        if (outcome.passed) {
            store_.update(runId, [&](RunRecord& run) {
                run.status = "live";
                run.port = sandbox->port;
                run.finishedMs = nowEpochMs();
            });
            store_.addEvent(runId, "success",
                            "All " + std::to_string(checks.size()) + " checks passed on attempt " +
                            std::to_string(attempt) + ". App is live.",
                            outcome.report);
            return;
        }

        lastFailure = outcome.report;
        lastLogTail = readLogTail(sandbox->logPath, config_.logTailLines);
        store_.addEvent(runId, "failure", attemptLabel + ": checks failed",
                        outcome.report + "\n--- app log ---\n" + lastLogTail);
        sandboxes_.kill(sandboxId);
    }

    store_.addEvent(runId, "failure", "Gave up after " + std::to_string(config_.maxAttempts) + " attempts.");
    store_.update(runId, [&](RunRecord& run) {
        run.status = "failed";
        run.finishedMs = nowEpochMs();
    });
}

}  // namespace selfheal
