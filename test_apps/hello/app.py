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
