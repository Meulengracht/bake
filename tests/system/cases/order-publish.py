#!/usr/bin/env python3
"""Exercise the built order CLI against an isolated store using a small real .pack."""

import argparse
from collections import Counter
import importlib.util
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import threading


store_file = Path(__file__).resolve().parents[1] / "lib/dummy-store.py"
spec = importlib.util.spec_from_file_location("dummy_store", store_file)
store = importlib.util.module_from_spec(spec)
spec.loader.exec_module(store)


class Handler(store.StoreHandler):
    def log_message(self, fmt, *args):
        pass  # The request URL contains the synthetic upload token.

    def _send_json(self, code, data, headers=None):
        if self._path() == "/package/publish/complete" and self.server.case == "lost_ack":
            # The store has already accepted the job, but no HTTP reply arrives.
            self.close_connection = True
            return
        super()._send_json(code, data, headers)
        if (self._path() == "/package/publish/status" and data.get("state") == "hashing"
                and self.server.case != "interrupt"):
            self.server.release.set()

    def do_POST(self):
        path = self._path()
        self.server.calls[path] += 1
        if (path == "/package/publish/complete" and self.server.case == "lost_submission"
                and self.server.calls[path] == 1):
            self.close_connection = True
            return
        super().do_POST()

    def _handle_publish_status(self, q):
        server = self.server
        server.calls["poll"] += 1
        if server.case == "unreachable" or (server.case == "transient" and server.calls["poll"] == 1):
            self._send_json(503, {"message": "temporarily unavailable"}, {"Retry-After": "1"})
            return
        # Allow a nonterminal status to actually reach the CLI before finalization.
        super()._handle_publish_status(q)
        server.polled.set()


class Server(store.StoreServer):
    def __init__(self, path, case):
        super().__init__(("127.0.0.1", 0), Handler, path)
        self.case = case
        self.calls = Counter()
        self.polled = threading.Event()
        self.release = threading.Event()
        self.finished = threading.Event()

    def finalize(self, upload, token, channel):
        status_path = store._status_path(self.store_root, upload)
        store._write_json(status_path, {"revision": upload["revision"], "channel": channel, "state": "hashing"})
        self.release.wait(60)
        if self.case == "failed":
            upload["size"] += 1  # Exercise the worker's real size mismatch path.
        super().finalize(upload, token, channel)
        self.finished.set()


def check(order, pack, case):
    with tempfile.TemporaryDirectory() as root, Server(root, case) as server:
        for directory in ("store", "spaces"):
            (Path(root) / ".chef" / directory).mkdir(parents=True)
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        env = dict(os.environ, CHEF_STORE_URL=f"http://127.0.0.1:{server.server_port}",
                   CHEF_API_KEY="dummy-test-only", NO_PROXY="127.0.0.1", no_proxy="127.0.0.1")
        try:
            with subprocess.Popen([order, "--root", root, "publish", pack], env=env, text=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
                try:
                    if case == "interrupt":
                        assert server.polled.wait(15), "CLI did not poll"
                        proc.send_signal(signal.SIGINT)
                    output, _ = proc.communicate(timeout=90)
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
            assert server.calls["/package/publish/initiate"] == 1, output
            assert server.calls["/package/publish/upload"] == 1, output
            assert server.calls["/package/publish/complete"] == (2 if case == "lost_submission" else 1), output
            assert server.calls["poll"] > 0, output
            if case == "interrupt":
                assert proc.returncode != 0, output
                server.release.set()
                assert server.finished.wait(5)
            elif case == "failed":
                assert proc.returncode > 0 and "package_size_mismatch" in output, output
            elif case == "unreachable":
                assert proc.returncode > 0 and "unknown" in output.lower(), output
            else:
                assert proc.returncode == 0 and "published" in output.lower(), output
                assert "hashing" in output.lower(), output
            if case != "unreachable":
                job_file, = Path(root).glob("packages/*/*/rev/*/status.json")
                job = json.loads(job_file.read_text())
                assert job["state"] == ("failed" if case == "failed" else "published"), job
            print(f"PASS: {case}", flush=True)
        finally:
            server.release.set()
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("order", type=Path)
    parser.add_argument("pack", type=Path)
    args = parser.parse_args()
    if not 0 < args.pack.stat().st_size <= 1024 * 1024:
        parser.error("use a non-empty test pack of at most 1 MiB")
    for scenario in ("normal", "lost_ack", "lost_submission", "transient", "failed", "interrupt", "unreachable"):
        check(args.order.resolve(), args.pack.resolve(), scenario)
