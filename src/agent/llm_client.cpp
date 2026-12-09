#include "agent/llm_client.hpp"

#include <curl/curl.h>

#include <chrono>
#include <thread>

#include "json.hpp"
#include "util/env.hpp"

using json = nlohmann::json;

namespace selfheal {

void initLlmGlobal() {
    // libcurl's global init is not thread-safe: do it once, before workers start.
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

// libcurl calls this for every chunk of the response body.
static size_t appendResponseChunk(char* data, size_t size, size_t count, void* userData) {
    std::string* responseBody = static_cast<std::string*>(userData);
    size_t chunkBytes = size * count;
    responseBody->append(data, chunkBytes);
    return chunkBytes;
}

GeminiClient::GeminiClient(std::string apiKey, std::string model)
    : apiKey_(std::move(apiKey)), model_(std::move(model)) {}

LlmResult GeminiClient::complete(const std::string& systemPrompt, const std::string& userPrompt) {
    LlmResult result;

    const std::string url =
        "https://generativelanguage.googleapis.com/v1beta/models/" + model_ + ":generateContent";

    json requestBody = {
        {"systemInstruction", {{"parts", json::array({{{"text", systemPrompt}}})}}},
        {"contents", json::array({
            {{"role", "user"}, {"parts", json::array({{{"text", userPrompt}}})}},
        })},
        {"generationConfig", {
            {"temperature", 0.2},
            {"responseMimeType", "application/json"},   // ask for raw JSON, no markdown
        }},
    };
    const std::string requestText = requestBody.dump();

    // Key goes in a header, never in the URL, so it cannot leak into logs.
    const std::string keyHeader = "x-goog-api-key: " + apiKey_;

    const int maxAttempts = 4;                 // 1 try + 3 retries
    const int backoffSeconds[] = {1, 2, 4};

    for (int attempt = 1; attempt <= maxAttempts; ++attempt) {
        result.attempts = attempt;

        // One easy handle per request: handles must not be shared across threads.
        CURL* curl = curl_easy_init();
        if (curl == nullptr) {
            result.error = "curl_easy_init failed";
            return result;
        }

        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, "Content-Type: application/json");
        headers = curl_slist_append(headers, keyHeader.c_str());

        std::string responseBody;
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, requestText.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(requestText.size()));
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, appendResponseChunk);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &responseBody);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);         // thinking models can be slow
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);          // required with threads + timeouts

        CURLcode curlCode = curl_easy_perform(curl);
        long httpStatus = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpStatus);
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        result.httpStatus = httpStatus;

        bool networkError = curlCode != CURLE_OK;
        bool retryableStatus = httpStatus == 429 || httpStatus >= 500;
        bool canRetry = attempt < maxAttempts;

        if ((networkError || retryableStatus) && canRetry) {
            std::this_thread::sleep_for(std::chrono::seconds(backoffSeconds[attempt - 1]));
            continue;
        }

        if (networkError) {
            result.error = std::string("network error: ") + curl_easy_strerror(curlCode);
            return result;
        }

        if (httpStatus != 200) {
            // Gemini puts a readable message in error.message.
            std::string message = responseBody.substr(0, 300);
            json errorJson = json::parse(responseBody, nullptr, false);
            if (!errorJson.is_discarded() && errorJson.contains("error")) {
                message = errorJson["error"].value("message", message);
            }
            result.error = "HTTP " + std::to_string(httpStatus) + ": " + message;
            return result;
        }

        json responseJson = json::parse(responseBody, nullptr, false);
        if (responseJson.is_discarded()) {
            result.error = "response was not JSON";
            return result;
        }

        if (responseJson.contains("usageMetadata")) {
            const json& usage = responseJson["usageMetadata"];
            result.inputTokens = usage.value("promptTokenCount", 0);
            result.outputTokens = usage.value("candidatesTokenCount", 0);
        }

        if (!responseJson.contains("candidates") || responseJson["candidates"].empty()) {
            result.error = "no candidates in response (blocked or empty)";
            return result;
        }

        // Concatenate the text parts, skipping "thought" parts of thinking models.
        const json& firstCandidate = responseJson["candidates"][0];
        std::string combinedText;
        if (firstCandidate.contains("content") && firstCandidate["content"].contains("parts")) {
            for (const json& part : firstCandidate["content"]["parts"]) {
                bool isThought = part.value("thought", false);
                if (!isThought && part.contains("text")) {
                    combinedText += part["text"].get<std::string>();
                }
            }
        }
        if (combinedText.empty()) {
            result.error = "empty reply (finishReason: " +
                           firstCandidate.value("finishReason", std::string("unknown")) + ")";
            return result;
        }

        result.ok = true;
        result.text = combinedText;
        return result;
    }

    result.error = "gave up after retries";
    return result;
}

// ---------------------------------------------------------------------------
// Scripted client (tests / offline demo)
// ---------------------------------------------------------------------------
ScriptedLlmClient::ScriptedLlmClient(std::vector<std::string> replies)
    : replies_(std::move(replies)) {}

LlmResult ScriptedLlmClient::complete(const std::string&, const std::string& userPrompt) {
    std::lock_guard<std::mutex> lock(mutex_);
    LlmResult result;
    result.attempts = 1;
    if (replies_.empty()) {
        result.error = "mock has no replies";
        return result;
    }
    // Reply 0 answers "build" prompts, reply 1 answers "fix" prompts, so every
    // build (not just the first one) shows a failure and a heal.
    bool isFixPrompt = userPrompt.find("It FAILED in the sandbox") != std::string::npos;
    size_t index = (isFixPrompt && replies_.size() > 1) ? 1 : 0;
    nextReply_++;
    result.ok = true;
    result.httpStatus = 200;
    result.text = replies_[index];
    result.inputTokens = 0;
    result.outputTokens = 0;
    return result;
}

// A todo app with a deliberate bug (wrong table name in INSERT), then the fix.
// Lets us watch the heal loop work end to end without calling a real model.
static std::vector<std::string> mockReplies() {
    const std::string page = R"PAGE(<!doctype html>
<html><head><meta charset="utf-8"><title>Todos</title>
<style>body{font-family:sans-serif;max-width:480px;margin:40px auto}li{padding:4px 0}</style>
</head><body>
<h1>Todos</h1>
<form id="f"><input id="t" placeholder="What needs doing?" required><button>Add</button></form>
<ul id="list"></ul>
<script>
async function load(){
  const r = await fetch("api/todos"); const items = await r.json();
  document.getElementById("list").innerHTML = items.map(i => "<li>" + i.title + "</li>").join("");
}
document.getElementById("f").onsubmit = async (e) => {
  e.preventDefault();
  await fetch("api/todos", {method:"POST", headers:{"Content-Type":"application/json"},
    body: JSON.stringify({title: document.getElementById("t").value})});
  document.getElementById("t").value = ""; load();
};
load();
</script></body></html>)PAGE";

    auto makeApp = [&](const std::string& insertTable) {
        return std::string(R"PY(import os
import sqlite3

import uvicorn
from fastapi import FastAPI
from fastapi.responses import HTMLResponse
from pydantic import BaseModel

app = FastAPI()
DB_PATH = "data.db"


def connect():
    connection = sqlite3.connect(DB_PATH)
    connection.row_factory = sqlite3.Row
    return connection


with connect() as connection:
    connection.execute(
        "CREATE TABLE IF NOT EXISTS todos (id INTEGER PRIMARY KEY, title TEXT NOT NULL)"
    )


class TodoIn(BaseModel):
    title: str


@app.get("/", response_class=HTMLResponse)
def index():
    return PAGE


@app.get("/api/todos")
def list_todos():
    with connect() as connection:
        rows = connection.execute("SELECT id, title FROM todos ORDER BY id").fetchall()
    return [dict(row) for row in rows]


@app.post("/api/todos")
def add_todo(item: TodoIn):
    with connect() as connection:
        cursor = connection.execute("INSERT INTO )PY") + insertTable + R"PY( (title) VALUES (?)", (item.title,))
    return {"id": cursor.lastrowid, "title": item.title}


PAGE = """)PY" + page + R"PY("""

if __name__ == "__main__":
    uvicorn.run(app, host="127.0.0.1", port=int(os.environ["PORT"]))
)PY";
    };

    json checks = json::array({
        {{"name", "add a todo"}, {"method", "POST"}, {"path", "api/todos"},
         {"body", {{"title", "buy milk"}}}, {"expect_status", 200}, {"expect_contains", "buy milk"}},
        {{"name", "list shows it"}, {"method", "GET"}, {"path", "api/todos"},
         {"body", nullptr}, {"expect_status", 200}, {"expect_contains", "buy milk"}},
        {{"name", "home page loads"}, {"method", "GET"}, {"path", ""},
         {"body", nullptr}, {"expect_status", 200}, {"expect_contains", "<html"}},
    });

    json buggyReply = {{"code", makeApp("todo")}, {"checks", checks}};
    json fixedReply = {{"code", makeApp("todos")}};
    return {buggyReply.dump(), fixedReply.dump()};
}

std::unique_ptr<LlmClient> makeLlmClientFromEnv(std::string& errorMessage) {
    if (envOr("SELFHEAL_LLM", "") == "mock") {
        return std::make_unique<ScriptedLlmClient>(mockReplies());
    }
    std::string apiKey = envOr("GEMINI_API_KEY", "");
    std::string model = envOr("GEMINI_MODEL", "");
    if (apiKey.empty() || model.empty()) {
        errorMessage = "GEMINI_API_KEY and GEMINI_MODEL must be set (or SELFHEAL_LLM=mock)";
        return nullptr;
    }
    return std::make_unique<GeminiClient>(apiKey, model);
}

}  // namespace selfheal
