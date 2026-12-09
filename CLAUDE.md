# selfheal
Mini app builder for the Emergent SWE intern submission (due 10 Dec night).
User prompt -> LLM writes a single-file FastAPI app.py -> C++ sandbox runs it
-> health check + LLM-written HTTP checks -> on failure, send code + log tail
+ failed check back to the LLM -> retry, max 4 attempts.

Rules:
- Platform is C++20 only. Generated apps are Python, run inside the sandbox.
- Libraries: cpp-httplib, nlohmann/json (single headers), libcurl, nothing else.
- Code must be structured with clear variable names, no clever one-liners.
- Comment every syscall with why it is there.
- Log every decision in DECISIONS.md and every bug in BUILD_LOG.md.
- Never put API keys in code or prompts; read GEMINI_API_KEY from the environment.
