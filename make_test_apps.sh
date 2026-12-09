#!/usr/bin/env bash
# Creates 5 small Python apps that each misbehave in a different way.
set -euo pipefail

mkdir -p test_apps/hello test_apps/infinite_loop test_apps/memory_hog test_apps/crash test_apps/sleeper

# 1. A normal web server: should keep running until we kill it.
cat > test_apps/hello/app.py <<'EOF'
import os
from http.server import BaseHTTPRequestHandler, HTTPServer

class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.end_headers()
        self.wfile.write(b"hello from inside the sandbox\n")

port = int(os.environ["PORT"])
print(f"listening on {port}")
HTTPServer(("127.0.0.1", port), Handler).serve_forever()
EOF

# 2. Burns CPU forever: CPU limit (5 s) should kill it.
cat > test_apps/infinite_loop/app.py <<'EOF'
print("spinning...")
while True:
    pass
EOF

# 3. Eats memory: memory limit (512 MB) should stop it.
cat > test_apps/memory_hog/app.py <<'EOF'
chunks = []
while True:
    chunks.append(bytearray(50 * 1024 * 1024))
    print(f"allocated {len(chunks) * 50} MB")
EOF

# 4. Crashes immediately.
cat > test_apps/crash/app.py <<'EOF'
raise RuntimeError("the AI wrote a bug")
EOF

# 5. Hangs without using CPU: the CPU limit never fires, only the wall clock saves us.
cat > test_apps/sleeper/app.py <<'EOF'
import time
print("sleeping forever")
time.sleep(10**6)
EOF

echo "created test_apps/{hello,infinite_loop,memory_hog,crash,sleeper}"
