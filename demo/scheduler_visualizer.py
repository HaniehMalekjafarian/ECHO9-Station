#!/usr/bin/env python3
"""ECHO-9 / AgentOS Phase 3 Multicore Scheduler UI.

Serves the standalone Phase 3 scheduler dashboard. Zero pip dependencies.
"""
import os
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

PORT = int(os.getenv("AGENTOS_SCHEDULER_PORT", "8767"))
BIND = os.getenv("AGENTOS_SCHEDULER_BIND", "127.0.0.1")
SCHEDULER_HTML = Path(__file__).resolve().parent / "scheduler.html"
STATION_HTML = Path(__file__).resolve().parent / "station_multicore.html"


class SchedulerDashboardHandler(SimpleHTTPRequestHandler):
    def log_message(self, format, *args):
        pass

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        pages = {"/scheduler": SCHEDULER_HTML, "/scheduler.html": SCHEDULER_HTML,
                 "/": STATION_HTML, "/index.html": STATION_HTML,
                 "/station": STATION_HTML, "/station.html": STATION_HTML}
        if path in pages:
            data = pages[path].read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        else:
            self.send_error(404, "Endpoint not found")


def main():
    print(f"Starting ECHO-9 Phase 3 Station View on http://{BIND}:{PORT}/station ...")
    print(f"Scheduler dashboard available at http://{BIND}:{PORT}/scheduler ...")
    server = ThreadingHTTPServer((BIND, PORT), SchedulerDashboardHandler)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping Phase 3 Scheduler UI...")
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
