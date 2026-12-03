#!/usr/bin/env python3
"""Exercise the optional HTTP Producer and its real gRPC transfer to the Consumer.

Run from cpp_media_upload: python3 tests/integration/web_upload_integration.py build evidence-web-upload
"""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile
from urllib.error import HTTPError, URLError
from urllib.parse import quote
from urllib.request import Request, urlopen

from grpc_integration import Suite, file_hash, port_pair, require, wait_for


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("evidence", type=Path)
    args = parser.parse_args()
    args.evidence.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory(prefix="mediadock-web-upload-") as work:
        suite = Suite(args.build.resolve(), args.evidence, Path(work))
        source = suite.fixture("upload", 6, 18)
        port, _ = port_pair()
        endpoint = f"http://127.0.0.1:{port}/uploads"
        with suite.consumer("gallery", workers=1, capacity=2, browser_upload_url=endpoint) as server:
            origin = f"http://127.0.0.1:{server.http_port}"
            require(server.http("/api/upload-config") == {"url": endpoint, "max_bytes": 4 * 1024 * 1024},
                    "Gallery returned incorrect upload configuration")
            spool = Path(work) / "spool"
            command = [suite.build / "media_web_upload", "--port", str(port), "--origin", origin,
                       "--server", server.target, "--spool", spool, "--max-mb", "4"]
            with (suite.evidence / "web-producer.log").open("w") as log, \
                    subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT) as producer:
                def request(method, data=None, site=origin, name="upload.mp4"):
                    headers = {"Origin": site}
                    if method == "OPTIONS":
                        headers.update({"Access-Control-Request-Method": "POST",
                                        "Access-Control-Request-Headers": "content-type,x-filename"})
                    else:
                        headers.update({"X-Filename": quote(name), "Content-Type": "application/octet-stream"})
                    try:
                        response = urlopen(Request(endpoint, method=method, data=data, headers=headers), timeout=10)
                    except HTTPError as error:
                        response = error
                    with response:
                        raw = response.read()
                        return response.status, response.headers.get("Access-Control-Allow-Origin"), \
                            json.loads(raw) if raw else {}

                def reachable():
                    require(producer.poll() is None, "Web Producer failed to start")
                    try:
                        return request("OPTIONS") == (204, origin, {})
                    except URLError:
                        return False

                try:
                    wait_for("Producer CORS preflight", reachable, timeout=10)
                    require(request("OPTIONS", site="https://unrelated.example")[:2] == (403, None),
                            "Untrusted browser origin passed preflight")
                    require(request("POST", b"test", site="https://unrelated.example")[:2] == (403, None),
                            "Untrusted browser origin could upload")
                    require(request("POST", b"test", name="../escape.mp4")[0] == 400, "Path filename accepted")
                    require(request("POST", b"", name="empty.mp4")[0] == 400, "Empty file accepted")
                    require(not server.rows(), "Rejected requests reached gRPC admission")
                    filename = "camera & clip.mp4"
                    status, allow_origin, accepted = request("POST", source.read_bytes(), name=filename)
                    require(status == 202 and allow_origin == origin and accepted["result"] == "QUEUED", accepted)
                    row, = server.ready(1)
                    require(row["id"] == accepted["video_id"] and row["original_filename"] == filename
                            and row["producer_id"] == "producer_web" and row["sha256"] == file_hash(source), row)
                    status, _, duplicate = request("POST", source.read_bytes(), name="another.mp4")
                    require(status == 200 and duplicate["result"] == "DUPLICATE" and
                            duplicate["video_id"] == row["id"], duplicate)
                    wait_for("staged files cleaned up", lambda: {p.name for p in spool.iterdir()} == {"http"})
                    suite.pass_case("browser_upload", bytes=source.stat().st_size, sha256=row["sha256"],
                                    result="READY", duplicate=True, cors=True)
                finally:
                    producer.terminate()
                    try:
                        producer.wait(timeout=8)
                    except subprocess.TimeoutExpired:
                        producer.kill()
                        producer.wait()


if __name__ == "__main__":
    main()
