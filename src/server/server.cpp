#include "server/server.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>

#include "httplib.h"
#include "json.hpp"
#include "util/env.hpp"

using json = nlohmann::json;

namespace selfheal {

static std::string readWholeFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream contents;
    contents << file.rdbuf();
    return contents.str();
}

static void sendJson(httplib::Response& response, int status, const json& body) {
    response.status = status;
    response.set_content(body.dump(), "application/json");
}

// Behind a hosting proxy the real client is in X-Forwarded-For.
static std::string clientIpOf(const httplib::Request& request) {
    std::string forwarded = request.get_header_value("X-Forwarded-For");
    if (!forwarded.empty()) {
        size_t commaPosition = forwarded.find(',');
        return forwarded.substr(0, commaPosition);
    }
    return request.remote_addr;
}

static bool containsCaseInsensitive(const std::string& haystack, const std::string& needle) {
    auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                          [](char a, char b) { return std::tolower(a) == std::tolower(b); });
    return it != haystack.end();
}

// Generated apps use relative URLs; <base> makes them resolve under /preview/<id>/.
static std::string injectBaseTag(const std::string& html, const std::string& basePath) {
    const std::string baseTag = "<base href=\"" + basePath + "\">";
    std::string lowerHtml = html;
    std::transform(lowerHtml.begin(), lowerHtml.end(), lowerHtml.begin(),
                   [](unsigned char letter) { return std::tolower(letter); });
    size_t headPosition = lowerHtml.find("<head");
    if (headPosition != std::string::npos) {
        size_t headEnd = lowerHtml.find('>', headPosition);
        if (headEnd != std::string::npos) {
            return html.substr(0, headEnd + 1) + baseTag + html.substr(headEnd + 1);
        }
    }
    return baseTag + html;
}

Server::Server(ServerConfig config, LlmClient& llm, SandboxManager& sandboxes,
               RunStore& store, AgentConfig agentConfig)
    : config_(std::move(config)),
      llm_(llm),
      sandboxes_(sandboxes),
      store_(store),
      agentConfig_(std::move(agentConfig)) {}

Server::~Server() {
    stopping_ = true;
    queueCondition_.notify_all();
    for (std::thread& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    if (janitor_.joinable()) {
        janitor_.join();
    }
}

// Worker threads take build jobs off the queue, so HTTP request threads never
// wait on the model (which can take tens of seconds).
void Server::workerLoop() {
    Agent agent(llm_, sandboxes_, store_, agentConfig_);
    while (true) {
        std::string runId;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            queueCondition_.wait(lock, [&] { return stopping_ || !buildQueue_.empty(); });
            if (stopping_) {
                return;
            }
            runId = buildQueue_.front();
            buildQueue_.pop_front();
        }
        try {
            agent.runBuild(runId);
        } catch (const std::exception& error) {
            store_.addEvent(runId, "failure", std::string("Internal error: ") + error.what());
            store_.update(runId, [](RunRecord& run) {
                run.status = "failed";
                run.finishedMs = nowEpochMs();
            });
        }
    }
}

// Stops idle apps and reaps exited ones, so the box never fills up.
void Server::janitorLoop() {
    while (!stopping_) {
        for (int tick = 0; tick < 15 && !stopping_; ++tick) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        sandboxes_.cleanUp(std::chrono::minutes(config_.idleSandboxMinutes));
    }
}

bool Server::allowBuildFrom(const std::string& clientIp) {
    std::lock_guard<std::mutex> lock(rateMutex_);
    long long now = nowEpochMs();
    long long oneHourAgo = now - 3600LL * 1000;
    std::vector<long long>& recentBuilds = buildTimesByIp_[clientIp];
    recentBuilds.erase(std::remove_if(recentBuilds.begin(), recentBuilds.end(),
                                      [&](long long timestamp) { return timestamp < oneHourAgo; }),
                       recentBuilds.end());
    if (static_cast<int>(recentBuilds.size()) >= config_.buildsPerIpPerHour) {
        return false;
    }
    recentBuilds.push_back(now);
    return true;
}

int Server::run() {
    for (int workerIndex = 0; workerIndex < config_.workerCount; ++workerIndex) {
        workers_.emplace_back([this] { workerLoop(); });
    }
    janitor_ = std::thread([this] { janitorLoop(); });

    httplib::Server http;

    // ---- UI ----
    http.Get("/", [&](const httplib::Request&, httplib::Response& response) {
        std::string page = readWholeFile(config_.webDir + "/index.html");
        if (page.empty()) {
            response.status = 500;
            response.set_content("web/index.html not found", "text/plain");
            return;
        }
        response.set_content(page, "text/html; charset=utf-8");
    });

    http.Get("/health", [&](const httplib::Request&, httplib::Response& response) {
        sendJson(response, 200, {{"ok", true}, {"live_sandboxes", sandboxes_.liveCount()},
                                 {"model", llm_.name()}});
    });

    // ---- Start a build ----
    http.Post("/api/runs", [&](const httplib::Request& request, httplib::Response& response) {
        json body = json::parse(request.body, nullptr, false);
        if (body.is_discarded() || !body.contains("prompt") || !body["prompt"].is_string()) {
            sendJson(response, 400, {{"error", "send JSON: {\"prompt\": \"...\"}"}});
            return;
        }
        std::string prompt = body["prompt"].get<std::string>();
        if (prompt.size() < 5 || prompt.size() > 600) {
            sendJson(response, 400, {{"error", "prompt must be 5 to 600 characters"}});
            return;
        }
        if (!allowBuildFrom(clientIpOf(request))) {
            sendJson(response, 429, {{"error", "build limit reached for this hour, try later"}});
            return;
        }

        std::string runId;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            if (buildQueue_.size() >= config_.maxQueuedBuilds) {
                sendJson(response, 429, {{"error", "too many builds queued, try again in a minute"}});
                return;
            }
            runId = store_.createRun(prompt);
            buildQueue_.push_back(runId);
        }
        store_.addEvent(runId, "info", "Queued");
        queueCondition_.notify_one();
        sendJson(response, 202, {{"run_id", runId}});
    });

    // ---- Poll a build: events after index N ----
    http.Get(R"(/api/runs/([0-9a-f]+))", [&](const httplib::Request& request, httplib::Response& response) {
        std::string runId = request.matches[1];
        int afterIndex = -1;
        if (request.has_param("after")) {
            try {
                afterIndex = std::stoi(request.get_param_value("after"));
            } catch (...) {
                afterIndex = -1;
            }
        }
        std::optional<json> snapshot = store_.snapshot(runId, afterIndex);
        if (!snapshot.has_value()) {
            sendJson(response, 404, {{"error", "no such run"}});
            return;
        }
        sendJson(response, 200, *snapshot);
    });

    // ---- The generated code (for the Code tab) ----
    http.Get(R"(/api/runs/([0-9a-f]+)/code)", [&](const httplib::Request& request, httplib::Response& response) {
        std::optional<RunRecord> record = store_.get(request.matches[1]);
        if (!record.has_value()) {
            sendJson(response, 404, {{"error", "no such run"}});
            return;
        }
        response.set_content(record->currentCode, "text/plain; charset=utf-8");
    });

    // ---- Preview proxy: /preview/<id>/<path> -> 127.0.0.1:<app port>/<path> ----
    auto proxyHandler = [&](const httplib::Request& request, httplib::Response& response) {
        std::string runId = request.matches[1];
        std::string innerPath = "/" + std::string(request.matches[2]);

        std::optional<RunRecord> record = store_.get(runId);
        std::optional<SandboxInfo> sandbox;
        if (record.has_value() && record->status == "live") {
            sandbox = sandboxes_.find(record->sandboxId);
        }
        if (!sandbox.has_value()) {
            response.status = 410;
            response.set_content(
                "<html><body style='font-family:sans-serif;padding:24px'>"
                "<h3>This app is not running.</h3><p>Apps stop after " +
                std::to_string(config_.idleSandboxMinutes) +
                " idle minutes. Build it again from the main page.</p></body></html>",
                "text/html");
            return;
        }
        sandboxes_.touch(sandbox->sandboxId);

        // Keep the query string (request.target is the raw "path?query").
        size_t queryPosition = request.target.find('?');
        if (queryPosition != std::string::npos) {
            innerPath += request.target.substr(queryPosition);
        }

        httplib::Request forwarded;
        forwarded.method = request.method;
        forwarded.path = innerPath;
        forwarded.body = request.body;
        for (const char* headerName : {"Content-Type", "Accept"}) {
            if (request.has_header(headerName)) {
                forwarded.set_header(headerName, request.get_header_value(headerName));
            }
        }

        httplib::Client client("127.0.0.1", sandbox->port);
        client.set_connection_timeout(2, 0);
        client.set_read_timeout(15, 0);
        httplib::Result upstream = client.send(forwarded);
        if (!upstream) {
            response.status = 502;
            response.set_content("The app did not respond.", "text/plain");
            return;
        }

        std::string contentType = upstream->get_header_value("Content-Type", "text/plain");
        std::string basePath = "/preview/" + runId + "/";
        std::string body = upstream->body;
        if (containsCaseInsensitive(contentType, "text/html")) {
            body = injectBaseTag(body, basePath);
        }

        // Absolute redirects from the app (e.g. FastAPI trailing-slash) must stay inside the prefix.
        if (upstream->has_header("Location")) {
            std::string location = upstream->get_header_value("Location");
            if (!location.empty() && location[0] == '/') {
                location = "/preview/" + runId + location;
            }
            response.set_header("Location", location);
        }
        response.status = upstream->status;
        response.set_content(body, contentType);
    };

    const char* previewPattern = R"(/preview/([0-9a-f]+)/(.*))";
    http.Get(previewPattern, proxyHandler);
    http.Post(previewPattern, proxyHandler);
    http.Put(previewPattern, proxyHandler);
    http.Patch(previewPattern, proxyHandler);
    http.Delete(previewPattern, proxyHandler);

    // /preview/<id> without a trailing slash: relative URLs need the slash.
    http.Get(R"(/preview/([0-9a-f]+))", [&](const httplib::Request& request, httplib::Response& response) {
        response.set_redirect("/preview/" + std::string(request.matches[1]) + "/");
    });

    std::cout << "selfheal listening on http://" << config_.host << ":" << config_.port
              << "  (model: " << llm_.name() << ")\n";
    bool ok = http.listen(config_.host, config_.port);
    if (!ok) {
        std::cerr << "could not listen on port " << config_.port << "\n";
        return 1;
    }
    return 0;
}

}  // namespace selfheal
