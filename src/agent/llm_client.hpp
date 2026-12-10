#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace selfheal {

struct LlmResult {
    bool ok = false;
    std::string text;          // model output (JSON text in our case)
    long httpStatus = 0;
    int inputTokens = 0;
    int outputTokens = 0;
    int attempts = 0;          // HTTP attempts including retries, across all models
    std::string modelUsed;     // which model actually answered (fallback may switch)
    std::string error;
};

// Interface so the agent loop can be tested with a scripted fake.
class LlmClient {
public:
    virtual ~LlmClient() = default;
    virtual LlmResult complete(const std::string& systemPrompt, const std::string& userPrompt) = 0;
    virtual std::string name() const = 0;
};

// Gemini over libcurl. Thread-safe: each call uses its own CURL handle.
// Takes an ordered list of models: if one is overloaded (503) or out of
// quota (429), the next one is tried. Each model has its own free quota.
class GeminiClient : public LlmClient {
public:
    GeminiClient(std::string apiKey, std::vector<std::string> models);
    LlmResult complete(const std::string& systemPrompt, const std::string& userPrompt) override;
    std::string name() const override;

private:
    std::string apiKey_;
    std::vector<std::string> models_;
};

// Returns canned replies in order. Used only for tests and offline demos
// (SELFHEAL_LLM=mock), so the agent loop can be checked without an API key.
class ScriptedLlmClient : public LlmClient {
public:
    explicit ScriptedLlmClient(std::vector<std::string> replies);
    LlmResult complete(const std::string& systemPrompt, const std::string& userPrompt) override;
    std::string name() const override { return "mock"; }

private:
    std::mutex mutex_;
    std::vector<std::string> replies_;
    size_t nextReply_ = 0;
};

// Must be called once from main() before any thread uses libcurl.
void initLlmGlobal();

// Builds the client from env: SELFHEAL_LLM=mock, or GEMINI_API_KEY + GEMINI_MODEL.
std::unique_ptr<LlmClient> makeLlmClientFromEnv(std::string& errorMessage);

}  // namespace selfheal
