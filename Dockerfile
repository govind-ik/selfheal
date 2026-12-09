# ---- Stage 1: compile the C++ platform ----
FROM debian:bookworm-slim AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++ cmake make libcurl4-openssl-dev ca-certificates \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY src ./src
COPY tools ./tools
COPY third_party ./third_party
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j"$(nproc)"

# ---- Stage 2: slim runtime ----
FROM debian:bookworm-slim
RUN apt-get update \
 && apt-get install -y --no-install-recommends python3 python3-venv libcurl4 ca-certificates \
 && rm -rf /var/lib/apt/lists/*

# Interpreter + the only packages generated apps may use.
RUN python3 -m venv /opt/appenv && /opt/appenv/bin/pip install --no-cache-dir fastapi uvicorn

# Generated apps run as this unprivileged user, never as root.
RUN useradd --system --no-create-home --shell /usr/sbin/nologin sandbox

WORKDIR /app
COPY --from=build /src/build/selfheal /app/selfheal
COPY web /app/web

ENV SELFHEAL_PYTHON=/opt/appenv/bin/python \
    SELFHEAL_SANDBOX_USER=sandbox \
    SELFHEAL_SANDBOX_ROOT=/tmp/selfheal-sandboxes \
    SELFHEAL_WEB_DIR=/app/web \
    PORT=8080

EXPOSE 8080
# The server runs as root only so it can switch each app to the sandbox user.
CMD ["/app/selfheal", "serve"]
