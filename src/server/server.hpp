#pragma once

// HTTP front door: API, job queue + worker threads, preview proxy, static UI.

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "agent/agent.hpp"
#include "agent/llm_client.hpp"
#include "sandbox/sandbox_manager.hpp"
#include "store/run_store.hpp"

namespace selfheal {

struct ServerConfig {
    std::string host = "0.0.0.0";
    int port = 8080;
    std::string webDir = "web";
    int workerCount = 2;               // builds running at the same time
    size_t maxQueuedBuilds = 8;        // beyond this: HTTP 429
    int buildsPerIpPerHour = 15;       // protects the API key on a public URL
    int idleSandboxMinutes = 10;       // live apps are stopped after this
};

class Server {
public:
    Server(ServerConfig config, LlmClient& llm, SandboxManager& sandboxes,
           RunStore& store, AgentConfig agentConfig);
    ~Server();

    // Blocks until the process is stopped.
    int run();

private:
    void workerLoop();
    void janitorLoop();
    bool allowBuildFrom(const std::string& clientIp);

    ServerConfig config_;
    LlmClient& llm_;
    SandboxManager& sandboxes_;
    RunStore& store_;
    AgentConfig agentConfig_;

    std::mutex queueMutex_;
    std::condition_variable queueCondition_;
    std::deque<std::string> buildQueue_;
    std::vector<std::thread> workers_;
    std::thread janitor_;
    std::atomic<bool> stopping_{false};

    std::mutex rateMutex_;
    std::map<std::string, std::vector<long long>> buildTimesByIp_;
};

}  // namespace selfheal
