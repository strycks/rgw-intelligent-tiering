# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for Prometheus query registry, availability check, and query_range client."""

from __future__ import annotations

import http.server
import json
import re
import threading
import urllib.parse
from collections.abc import Iterator
from contextlib import contextmanager
from datetime import UTC, datetime
from pathlib import Path

import pytest

from rgw_tiering_bench.prom import PromClient, load_queries


@contextmanager
def _serve(handler: type[http.server.BaseHTTPRequestHandler]) -> Iterator[str]:
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield f"http://127.0.0.1:{port}"
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


def test_queries_registry_metrics_match_expressions() -> None:
    queries = load_queries()
    assert len(queries) == 22
    pat = re.compile(r"\b(ceph|node)_[a-z0-9_]+\b", re.IGNORECASE)
    by_id = {q.id: q for q in queries}
    for q in queries:
        assert q.metrics, f"query {q.id} has empty metrics"
        assert set(pat.findall(q.expr)) or True
        matched = {m.group(0) for m in pat.finditer(q.expr)}
        assert matched == set(q.metrics), f"{q.id}: expr={matched} declared={set(q.metrics)}"
    assert by_id["rgw_get_lat"].metrics == [
        "ceph_rgw_op_get_obj_lat_count",
        "ceph_rgw_op_get_obj_lat_sum",
    ]
    assert by_id["rgw_put_lat"].metrics == [
        "ceph_rgw_op_put_obj_lat_count",
        "ceph_rgw_op_put_obj_lat_sum",
    ]


def test_prom_query_range_disabled_verbatim_and_error(tmp_path: Path) -> None:
    start = datetime.fromtimestamp(100, tz=UTC)
    end = datetime.fromtimestamp(200, tz=UTC)

    disabled = PromClient("")
    body, err = disabled.query_range("ceph_health_status", start, end, 15)
    assert err is None and b"SKIPPED" in body

    fake_resp = (
        b'{"status":"success","data":{"resultType":"matrix",'
        b'"result":[{"metric":{"__name__":"ceph_health_status"},"values":[[100,"0"],[200,"0"]]}]}}'
    )

    class _Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            parsed = urllib.parse.urlparse(self.path)
            qs = urllib.parse.parse_qs(parsed.query)
            if parsed.path == "/api/v1/query_range":
                if qs.get("query", [""])[0] == "failing_query":
                    self.send_response(400)
                    self.end_headers()
                    self.wfile.write(b"bad request in query")
                    return
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(fake_resp)
                return
            self.send_response(404)
            self.end_headers()

        def log_message(self, format: str, *args: object) -> None:
            return

    with _serve(_Handler) as base_url:
        client = PromClient(base_url)
        data, err = client.query_range("ceph_health_status", start, end, 15)
        assert err is None and data == fake_resp

        _, err = client.query_range("failing_query", start, end, 15)
        assert err is not None and "HTTP 400" in err
        del tmp_path


def test_prom_availability_cases(tmp_path: Path) -> None:
    queries = load_queries()
    fake_buildinfo = b'{"status":"success","data":{"version":"2.45.0","revision":"abcdef"}}'

    def _make_handler(
        *,
        buildinfo_code: int = 200,
        buildinfo_body: bytes = fake_buildinfo,
        buildinfo_truncate: bool = False,
        label_code: int = 200,
        label_body: bytes = b'{"status":"success","data":["ceph_health_status"]}',
    ) -> type[http.server.BaseHTTPRequestHandler]:
        class _H(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                if self.path == "/api/v1/status/buildinfo":
                    if buildinfo_truncate:
                        self.wfile.write(
                            b"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\ntruncated body"
                        )
                        self.wfile.flush()
                        return
                    self.send_response(buildinfo_code)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(buildinfo_body)))
                    self.end_headers()
                    self.wfile.write(buildinfo_body)
                    return
                if self.path == "/api/v1/label/__name__/values":
                    self.send_response(label_code)
                    self.send_header("Content-Type", "application/json")
                    self.end_headers()
                    self.wfile.write(label_body)
                    return
                self.send_response(404)
                self.end_headers()

            def log_message(self, format: str, *args: object) -> None:
                return

        return _H

    # 1. buildinfo saved verbatim & OK
    d1 = tmp_path / "ok"
    with _serve(_make_handler()) as url:
        rep = PromClient(url).check_availability(d1, queries)
    assert (d1 / "buildinfo.json").read_bytes() == fake_buildinfo
    assert rep["buildinfo"]["status"] == "OK"

    # 2. Missing _count for rgw_get_lat
    d2 = tmp_path / "missing_count"
    with _serve(
        _make_handler(label_body=b'{"status":"success","data":["ceph_rgw_op_get_obj_lat_sum"]}')
    ) as url:
        rep = PromClient(url).check_availability(d2, queries)
    assert rep["queries"]["rgw_get_lat"]["status"] == "MISSING"
    assert rep["queries"]["rgw_get_lat"]["missing"] == ["ceph_rgw_op_get_obj_lat_count"]

    # 3. Missing ceph_pool_metadata -> all pool_* MISSING
    pool_metrics = (
        '["ceph_pool_objects","ceph_pool_stored","ceph_pool_rd",'
        '"ceph_pool_wr","ceph_pool_rd_bytes","ceph_pool_wr_bytes"]'
    )
    d3 = tmp_path / "missing_pool_meta"
    with _serve(
        _make_handler(label_body=f'{{"status":"success","data":{pool_metrics}}}'.encode())
    ) as url:
        rep = PromClient(url).check_availability(d3, queries)
    for pq in (
        "pool_objects",
        "pool_stored",
        "pool_rd_ops",
        "pool_wr_ops",
        "pool_rd_bytes",
        "pool_wr_bytes",
    ):
        assert rep["queries"][pq]["status"] == "MISSING"
        assert "ceph_pool_metadata" in rep["queries"][pq]["missing"]

    # 4. Label API HTTP 500 -> every query ERROR, no exception
    d4 = tmp_path / "label_500"
    with _serve(_make_handler(label_code=500, label_body=b"boom")) as url:
        rep = PromClient(url).check_availability(d4, queries)
    assert all(rep["queries"][q.id]["status"] == "ERROR" for q in queries)
    assert all(rep["queries"][q.id]["reason"] for q in queries)

    # 5. Label API corrupt JSON -> every query ERROR, no exception
    d5 = tmp_path / "label_corrupt"
    with _serve(_make_handler(label_body=b"not-json")) as url:
        rep = PromClient(url).check_availability(d5, queries)
    assert all(rep["queries"][q.id]["status"] == "ERROR" for q in queries)

    # 6. Target availability.json is a directory -> OSError
    d6 = tmp_path / "avail_dir"
    (d6 / "availability.json").mkdir(parents=True)
    with _serve(_make_handler()) as url, pytest.raises(OSError):
        PromClient(url).check_availability(d6, queries)

    # 7. Truncated buildinfo body -> ERROR mentioning failed to read body, received bytes saved
    d7 = tmp_path / "trunc"
    with _serve(_make_handler(buildinfo_truncate=True)) as url:
        rep = PromClient(url).check_availability(d7, queries)
    assert (d7 / "buildinfo.json").read_bytes() == b"truncated body"
    assert rep["buildinfo"]["status"] == "ERROR"
    assert "failed to read body" in rep["buildinfo"]["reason"]

    # 8. HTTP 200 empty buildinfo body -> ERROR reason "empty body"
    d8 = tmp_path / "empty"
    with _serve(_make_handler(buildinfo_body=b"")) as url:
        rep = PromClient(url).check_availability(d8, queries)
    assert (d8 / "buildinfo.json").read_bytes() == b""
    assert rep["buildinfo"]["status"] == "ERROR"
    assert rep["buildinfo"]["reason"] == "empty body"

    # 9. Disabled Prometheus -> SKIPPED
    d9 = tmp_path / "disabled"
    PromClient("").check_availability(d9, queries)
    assert json.loads((d9 / "availability.json").read_text(encoding="utf-8"))["status"] == "SKIPPED"


def test_prom_check_availability_stops_before_second_request(tmp_path: Path) -> None:
    queries = load_queries()
    stop = threading.Event()
    paths: list[str] = []

    class _StopAfterBuildinfo(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            paths.append(self.path)
            if self.path == "/api/v1/status/buildinfo":
                stop.set()
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b'{"status":"success","data":{"version":"2.45.0"}}')
                return
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'{"status":"success","data":["ceph_health_status"]}')

        def log_message(self, format: str, *args: object) -> None:
            return

    with _serve(_StopAfterBuildinfo) as url, pytest.raises(InterruptedError):
        PromClient(url).check_availability(tmp_path / "stop_avail", queries, stop_event=stop)
    assert paths == ["/api/v1/status/buildinfo"]
