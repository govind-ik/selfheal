// selfheal: turn a one-line idea into a running web app, and fix its own
// bugs until it works.
//
//   selfheal serve                 start the web server (UI + API + preview)
//   selfheal llm "say hi"          one model call, prints reply + tokens
//   selfheal build "todo app"      one build in the terminal, then keeps the app running

#include <signal.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <iostream>
#include <thread>

#include "agent/agent.hpp"
#include "agent/llm_client.hpp"
#include "sandbox/sandbox_manager.hpp"
#include "server/server.hpp"
#include "store/run_store.hpp"
#include "util/env.hpp"

using namespace selfheal;

static void printUsage() {
    std::cerr << "usage:\n"
              << "  selfheal serve\n"
              << "  selfheal llm \"<prompt>\"\n"
              << "  selfheal build \"<app idea>\"\n";
}

static SandboxConfig sandboxConfigFromEnv() {
    SandboxConfig config;
    // Default: the venv inside the folder selfheal is started from (the repo root).
    std::string defaultPython = std::filesystem::current_path().string() + "/.venv-apps/bin/python";
    config.pythonPath = envOr("SELFHEAL_PYTHON", defaultPython);
    if (access(config.pythonPath.c_str(), X_OK) != 0) {
        // Fall back to a system python (works if fastapi is installed there).
        for (const char* candidate : {"/usr/bin/python3", "/usr/local/bin/python3"}) {
            if (access(candidate, X_OK) == 0) {
                std::cerr << "[config] " << config.pythonPath << " not found, using " << candidate << "\n";
                config.pythonPath = candidate;
                break;
            }
        }
    }
    config.firstPort = envIntOr("SELFHEAL_FIRST_APP_PORT", 20000);
    config.portCount = 100;
    config.maxLiveSandboxes = static_cast<size_t>(envIntOr("SELFHEAL_MAX_LIVE_APPS", 3));
    config.sandboxUserName = envOr("SELFHEAL_SANDBOX_USER", "");
    return config;
}

static AgentConfig agentConfigFromEnv() {
    AgentConfig config;
    config.maxAttempts = envIntOr("SELFHEAL_MAX_ATTEMPTS", 4);
    config.sandboxRoot = envOr("SELFHEAL_SANDBOX_ROOT", "sandboxes");
    return config;
}

static int runLlmCommand(LlmClient& llm, const std::string& prompt) {
    LlmResult result = llm.complete("You are a helpful assistant. Reply in JSON: {\"reply\": \"...\"}", prompt);
    if (!result.ok) {
        std::cerr << "error: " << result.error << " (http " << result.httpStatus
                  << ", attempts " << result.attempts << ")\n";
        return 1;
    }
    std::cout << result.text << "\n";
    std::cout << "model: " << result.modelUsed << "\n";
    std::cout << "tokens: input " << result.inputTokens << ", output " << result.outputTokens
              << " | http " << result.httpStatus << " | attempts " << result.attempts << "\n";
    return 0;
}

static int runBuildCommand(LlmClient& llm, const std::string& idea) {
    SandboxManager sandboxes(sandboxConfigFromEnv());
    RunStore store;
    Agent agent(llm, sandboxes, store, agentConfigFromEnv());

    std::string runId = store.createRun(idea);
    std::thread buildThread([&] { agent.runBuild(runId); });

    // Print events as they arrive, like the UI timeline.
    int lastPrintedIndex = -1;
    std::string status;
    while (true) {
        std::optional<nlohmann::json> snapshot = store.snapshot(runId, lastPrintedIndex);
        for (const auto& event : (*snapshot)["events"]) {
            std::cout << "[" << event["kind"].get<std::string>() << "] "
                      << event["message"].get<std::string>() << "\n";
            std::string detail = event["detail"].get<std::string>();
            if (!detail.empty()) {
                std::cout << "    " << detail.substr(0, 1200) << "\n";
            }
            lastPrintedIndex = event["index"].get<int>();
        }
        status = (*snapshot)["status"].get<std::string>();
        if (status == "live" || status == "failed") {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
    buildThread.join();

    std::optional<RunRecord> record = store.get(runId);
    std::cout << "\nstatus: " << status << " | attempts: " << record->attemptsUsed
              << " | tokens in/out: " << record->inputTokens << "/" << record->outputTokens << "\n";
    std::cout << "code: " << agentConfigFromEnv().sandboxRoot << "/" << runId << "/attempt-"
              << record->attemptsUsed << "/app.py\n";

    if (status == "live") {
        std::cout << "App is running at http://127.0.0.1:" << record->port
                  << "/  -- press Enter to stop it.\n";
        std::string ignored;
        std::getline(std::cin, ignored);
    }
    return status == "live" ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        printUsage();
        return 1;
    }
    const std::string command = argv[1];

    loadDotEnv(".env");
    signal(SIGPIPE, SIG_IGN);   // a closed browser tab must not kill the server
    initLlmGlobal();

    std::string llmError;
    std::unique_ptr<LlmClient> llm = makeLlmClientFromEnv(llmError);
    if (!llm) {
        std::cerr << "error: " << llmError << "\n";
        return 1;
    }

    if (command == "llm") {
        if (argc < 3) {
            printUsage();
            return 1;
        }
        return runLlmCommand(*llm, argv[2]);
    }

    if (command == "build") {
        if (argc < 3) {
            printUsage();
            return 1;
        }
        return runBuildCommand(*llm, argv[2]);
    }

    if (command == "serve") {
        // Block SIGINT/SIGTERM in every thread; one thread waits for them and
        // shuts down cleanly (kills all apps) instead of leaving orphans.
        sigset_t stopSignals;
        sigemptyset(&stopSignals);
        sigaddset(&stopSignals, SIGINT);
        sigaddset(&stopSignals, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &stopSignals, nullptr);

        static SandboxManager sandboxes(sandboxConfigFromEnv());
        RunStore store;

        std::thread signalThread([stopSignals]() mutable {
            int receivedSignal = 0;
            sigwait(&stopSignals, &receivedSignal);
            std::cerr << "\nstopping: killing all apps\n";
            sandboxes.killAll();
            _exit(0);
        });
        signalThread.detach();

        ServerConfig serverConfig;
        serverConfig.port = envIntOr("PORT", envIntOr("SELFHEAL_PORT", 8080));
        serverConfig.webDir = envOr("SELFHEAL_WEB_DIR", "web");

        Server server(serverConfig, *llm, sandboxes, store, agentConfigFromEnv());
        return server.run();
    }

    printUsage();
    return 1;
}
