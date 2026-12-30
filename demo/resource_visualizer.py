#!/usr/bin/env python3
"""ECHO-9 / AgentOS Phase 4 Resource Manager & Reactor Crisis UI.

Serves the standalone Phase 4 resource & deadlock visualizer.
Zero pip dependencies.
"""
import os
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

PORT = int(os.getenv("AGENTOS_RESOURCE_PORT", "8768"))
BIND = os.getenv("AGENTOS_RESOURCE_BIND", "127.0.0.1")
DEMO_DIR = Path(__file__).resolve().parent
RESOURCES_HTML = DEMO_DIR / "resources.html"
STATION_HTML = DEMO_DIR / "station_reactor.html"
SAMPLE_TRACES_JS = DEMO_DIR / "sample_traces.js"
ROUTES = {
    "/resources": (RESOURCES_HTML, "text/html; charset=utf-8"),
    "/resources.html": (RESOURCES_HTML, "text/html; charset=utf-8"),
    "/": (STATION_HTML, "text/html; charset=utf-8"),
    "/index.html": (STATION_HTML, "text/html; charset=utf-8"),
    "/station": (STATION_HTML, "text/html; charset=utf-8"),
    "/station.html": (STATION_HTML, "text/html; charset=utf-8"),
    "/sample_traces.js": (SAMPLE_TRACES_JS, "application/javascript; charset=utf-8"),
}


class ResourceDashboardHandler(BaseHTTPRequestHandler):
    server_version = "AgentOS-ResourceVisualizer/1.0"

    def log_message(self, format, *args):
        pass

    def _serve_page(self, send_body):
        path = self.path.split("?", 1)[0]
        entry = ROUTES.get(path)
        if entry is None:
            self.send_error(404, "Endpoint not found")
            return
        target, content_type = entry
        if not target.is_file():
            self.send_error(404, "Endpoint not found")
            return
        data = target.read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if send_body:
            try:
                self.wfile.write(data)
            except (BrokenPipeError, ConnectionResetError):
                pass

    def do_GET(self):
        self._serve_page(send_body=True)

    def do_HEAD(self):
        self._serve_page(send_body=False)


def main():
    print(f"Starting ECHO-9 Phase 4 Station View on http://{BIND}:{PORT}/station ...")
    print(f"Resource & Deadlock Lab available at http://{BIND}:{PORT}/resources ...")
    server = ThreadingHTTPServer((BIND, PORT), ResourceDashboardHandler)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping Phase 4 Resource Visualizer...")
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
