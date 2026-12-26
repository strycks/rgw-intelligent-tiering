# SPDX-License-Identifier: LGPL-2.1-or-later
"""Tests for settle/resettle wait loop, stall window, timeout, NO_PROMOTION, and interrupts."""

from __future__ import annotations

import io
import json
import threading
from collections.abc import Callable
from datetime import UTC, datetime, timedelta
from pathlib import Path

import pytest

from rgw_tiering_bench.cli import run_cli
from rgw_tiering_bench.config import Config, SSHConfig
from rgw_tiering_bench.phases import Recorder, get_last_phase_bounds, read_all
from rgw_tiering_bench.wait import (
    ListingSample,
    WaitConditionError,
    WaitRuntimeError,
    WaitState,
    run_wait,
)


def _make_cfg(
    *,
    object_count: int = 100,
    settle_timeout_s: int = 60,
    resettle_timeout_s: int = 60,
    stall_window_s: int = 10,
    list_interval_s: int = 1,
) -> Config:
    return Config(
        system="agent",
        evidence_root="/tmp/ev",
        s3_endpoints=["http://127.0.0.1:8000"],
        s3_region="default",
        bucket="test-bucket",
        target_storage_class="GLACIER",
        storage_classes=["STANDARD", "COLD", "GLACIER"],
        warp_cmd=["warp"],
        warp_version="v1.6.1",
        object_size="4KiB",
        object_count=object_count,
        put_concurrent=1,
        put_tail_duration="1s",
        get_duration="10s",
        get_concurrent=1,
        list_interval_s=list_interval_s,
        settle_timeout_s=settle_timeout_s,
        stall_window_s=stall_window_s,
        resettle_timeout_s=resettle_timeout_s,
        max_container_age_s=60,
        ceph_cmd=["ceph"],
        docker_cmd=["docker"],
        ssh=SSHConfig(),
        hosts=[],
        prometheus_step_s=15,
        provenance_file="/tmp/prov.json",
    )


class _MockSampler:
    def __init__(self, fn: Callable[[], ListingSample]) -> None:
        self._fn = fn

    def sample(self) -> ListingSample:
        return self._fn()


def test_wait_state_settle_conditions() -> None:
    t0 = datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)

    # 1. Total mismatch -> WaitRuntimeError (exit 1)
    st1 = WaitState(t0)
    status, complete, err = st1.check_sample(
        ListingSample(t0, t0, 99, {"STANDARD": 99}), "settle", "GLACIER", 100, 600, 3600, t0
    )
    assert status == "FAILED" and not complete
    assert isinstance(err, WaitRuntimeError)
    assert "99 != expected n_observed 100" in str(err)

    # 2. Target reached -> SETTLED
    st2 = WaitState(t0)
    status, complete, err = st2.check_sample(
        ListingSample(t0, t0, 100, {"GLACIER": 100}), "settle", "GLACIER", 100, 600, 3600, t0
    )
    assert (status, complete, err) == ("SETTLED", True, None)

    # 3. Stalled -> WaitConditionError STALLED (exit 3)
    st3 = WaitState(t0)
    pending = ListingSample(t0, t0, 100, {"COLD": 50, "STANDARD": 50})
    assert st3.check_sample(pending, "settle", "GLACIER", 100, 600, 3600, t0) == ("", False, None)
    status, complete, err = st3.check_sample(
        pending, "settle", "GLACIER", 100, 600, 3600, t0 + timedelta(minutes=11)
    )
    assert status == "STALLED" and not complete
    assert isinstance(err, WaitConditionError) and err.exit_code == 3

    # 4. Timeout -> WaitConditionError TIMEOUT (exit 3)
    st4 = WaitState(t0)
    changing = ListingSample(t0, t0, 100, {"COLD": 60, "STANDARD": 40})
    st4.check_sample(changing, "settle", "GLACIER", 100, 600, 3600, t0 + timedelta(minutes=50))
    status, complete, err = st4.check_sample(
        changing, "settle", "GLACIER", 100, 600, 3600, t0 + timedelta(minutes=61)
    )
    assert status == "TIMEOUT" and not complete
    assert isinstance(err, WaitConditionError) and err.exit_code == 3


def test_wait_run_manifest_n_observed_and_missing(tmp_path: Path) -> None:
    cfg = _make_cfg(object_count=999)
    sampler = _MockSampler(
        lambda: ListingSample(
            datetime(2026, 10, 8, 12, 0, tzinfo=UTC),
            datetime(2026, 10, 8, 12, 0, tzinfo=UTC),
            200,
            {"GLACIER": 200},
        )
    )
    with pytest.raises(WaitRuntimeError):
        run_wait(cfg, tmp_path, Recorder(tmp_path), sampler, "settle")
    assert not (tmp_path / "phases.jsonl").exists()

    (tmp_path / "manifest.json").write_text(
        json.dumps({"run_id": "R1", "n_observed": 200}), encoding="utf-8"
    )
    run_wait(cfg, tmp_path, Recorder(tmp_path), sampler, "settle")
    _, _, status, found = get_last_phase_bounds(read_all(tmp_path / "phases.jsonl"), "settle")
    assert found and status == "SETTLED"


@pytest.mark.parametrize("year", [2001, 2099])
def test_wait_deadline_and_slow_sampler_with_fake_clock(tmp_path: Path, year: int) -> None:
    # 1. Sample returns full target AFTER deadline -> TIMEOUT (exit 3), listing still written
    d1 = tmp_path / f"deadline_{year}"
    d1.mkdir()
    (d1 / "manifest.json").write_text('{"n_observed":100}', encoding="utf-8")
    now = [datetime(year, 1, 1, 0, 0, 0, tzinfo=UTC)]

    def _late_target() -> ListingSample:
        t0 = now[0]
        now[0] = now[0] + timedelta(seconds=15)
        return ListingSample(t0, now[0], 100, {"GLACIER": 100})

    with pytest.raises(WaitConditionError) as exc_info:
        run_wait(
            _make_cfg(settle_timeout_s=10, stall_window_s=5),
            d1,
            Recorder(d1, clock=lambda: now[0]),
            _MockSampler(_late_target),
            "settle",
            clock=lambda: now[0],
            sleep=lambda _s: False,
        )
    assert exc_info.value.status == "TIMEOUT"
    assert exc_info.value.exit_code == 3
    assert (d1 / "wait" / "settle" / "listing.jsonl").read_text(encoding="utf-8").strip()

    # 2. Slow sampler advances stall_window_s during second listing -> STALLED immediately
    d2 = tmp_path / f"slow_{year}"
    d2.mkdir()
    (d2 / "manifest.json").write_text('{"n_observed":100}', encoding="utf-8")
    now2 = [datetime(year, 1, 1, 0, 0, 0, tzinfo=UTC)]
    calls = 0

    def _slow_sample() -> ListingSample:
        nonlocal calls
        calls += 1
        t0 = now2[0]
        if calls > 1:
            now2[0] = now2[0] + timedelta(seconds=10)
        return ListingSample(t0, now2[0], 100, {"STANDARD": 100})

    with pytest.raises(WaitConditionError) as exc2:
        run_wait(
            _make_cfg(settle_timeout_s=60, stall_window_s=10),
            d2,
            Recorder(d2, clock=lambda: now2[0]),
            _MockSampler(_slow_sample),
            "settle",
            clock=lambda: now2[0],
            sleep=lambda _s: False,
        )
    assert exc2.value.status == "STALLED"
    assert exc2.value.exit_code == 3


def test_wait_phase_end_unwritable_on_settled_raises_runtime(tmp_path: Path) -> None:
    (tmp_path / "manifest.json").write_text('{"n_observed":100}', encoding="utf-8")
    phases_path = tmp_path / "phases.jsonl"

    def _break_phases() -> ListingSample:
        phases_path.unlink(missing_ok=True)
        phases_path.mkdir()
        t = datetime(2026, 10, 8, 12, 0, tzinfo=UTC)
        return ListingSample(t, t, 100, {"GLACIER": 100})

    with pytest.raises(WaitRuntimeError):
        run_wait(_make_cfg(), tmp_path, Recorder(tmp_path), _MockSampler(_break_phases), "settle")


def test_wait_resettle_conditions() -> None:
    t0 = datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)
    full = ListingSample(t0, t0, 100, {"GLACIER": 100})
    promo = ListingSample(t0, t0, 100, {"GLACIER": 80, "STANDARD": 20})

    # Full -> promotion -> full -> SETTLED
    st = WaitState(t0)
    assert st.check_sample(full, "resettle", "GLACIER", 100, 300, 1800, t0) == ("", False, None)
    assert not st.seen_promotion
    assert st.check_sample(
        promo, "resettle", "GLACIER", 100, 300, 1800, t0 + timedelta(minutes=1)
    ) == ("", False, None)
    assert st.seen_promotion
    assert st.check_sample(
        full, "resettle", "GLACIER", 100, 300, 1800, t0 + timedelta(minutes=2)
    ) == ("SETTLED", True, None)

    # Always full throughout stall_window -> NO_PROMOTION (exit 3)
    st2 = WaitState(t0)
    st2.check_sample(full, "resettle", "GLACIER", 100, 300, 1800, t0)
    status, complete, err = st2.check_sample(
        full, "resettle", "GLACIER", 100, 300, 1800, t0 + timedelta(minutes=6)
    )
    assert status == "NO_PROMOTION" and not complete
    assert isinstance(err, WaitConditionError) and err.exit_code == 3

    # Promotion seen, then stalled -> STALLED (exit 3)
    st3 = WaitState(t0)
    st3.check_sample(promo, "resettle", "GLACIER", 100, 300, 1800, t0)
    status, complete, err = st3.check_sample(
        promo, "resettle", "GLACIER", 100, 300, 1800, t0 + timedelta(minutes=6)
    )
    assert status == "STALLED" and not complete
    assert isinstance(err, WaitConditionError) and err.exit_code == 3


def test_wait_interrupted_and_rerun(tmp_path: Path) -> None:
    (tmp_path / "manifest.json").write_text('{"run_id":"R1","n_observed":50}', encoding="utf-8")
    now = [datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)]
    stop = threading.Event()

    def _cancel_and_return() -> ListingSample:
        stop.set()
        return ListingSample(now[0], now[0], 50, {"GLACIER": 50})

    with pytest.raises(WaitRuntimeError):
        run_wait(
            _make_cfg(object_count=50),
            tmp_path,
            Recorder(tmp_path, clock=lambda: now[0]),
            _MockSampler(_cancel_and_return),
            "resettle",
            clock=lambda: now[0],
            sleep=lambda _s: False,
            stop_event=stop,
        )
    events = read_all(tmp_path / "phases.jsonl")
    assert events[-1].phase == "resettle" and events[-1].status == "INTERRUPTED"
    assert (tmp_path / "wait" / "resettle" / "listing.jsonl").read_text(encoding="utf-8").strip()

    # Rerun same phase -> new pair ends SETTLED
    calls = 0

    def _rerun_sample() -> ListingSample:
        nonlocal calls
        calls += 1
        now[0] = now[0] + timedelta(seconds=1)
        if calls == 1:
            return ListingSample(now[0], now[0], 50, {"GLACIER": 40, "STANDARD": 10})
        return ListingSample(now[0], now[0], 50, {"GLACIER": 50})

    run_wait(
        _make_cfg(object_count=50),
        tmp_path,
        Recorder(tmp_path, clock=lambda: now[0]),
        _MockSampler(_rerun_sample),
        "resettle",
        clock=lambda: now[0],
        sleep=lambda _s: False,
    )
    start, end, status, found = get_last_phase_bounds(
        read_all(tmp_path / "phases.jsonl"), "resettle"
    )
    assert found and status == "SETTLED"
    assert start is not None and end is not None and start <= end


def test_wait_cli_validation(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    out = io.StringIO()
    err = io.StringIO()
    assert run_cli(["wait"], stdout=out, stderr=err) == 2
    assert run_cli(["wait", "--run", "R1", "--phase", "bogus"], stdout=out, stderr=err) == 2

    cfg_path = tmp_path / "bench.json"
    (tmp_path / "lc.json").write_text(
        '{"Rules":[{"ID":"r1","Status":"Enabled","Filter":{"Prefix":""},'
        '"Transitions":[{"Days":1,"StorageClass":"COLD"}]}]}\n',
        encoding="utf-8",
    )
    cfg_path.write_text(
        json.dumps(
            {
                "system": "lifecycle",
                "evidence_root": str(tmp_path / "ev"),
                "s3_endpoints": ["http://127.0.0.1:8000"],
                "s3_region": "default",
                "bucket": "b",
                "target_storage_class": "COLD",
                "storage_classes": ["STANDARD", "COLD"],
                "lifecycle_config_file": str(tmp_path / "lc.json"),
                "rgw_daemons": ["client.rgw.8000"],
                "warp_cmd": ["warp"],
                "warp_version": "v1.6.1",
                "object_size": "4KiB",
                "object_count": 10,
                "put_concurrent": 1,
                "put_tail_duration": "1s",
                "get_duration": "10s",
                "get_concurrent": 1,
                "list_interval_s": 1,
                "settle_timeout_s": 10,
                "stall_window_s": 5,
                "resettle_timeout_s": 10,
                "max_container_age_s": 60,
                "ceph_cmd": ["ceph"],
                "docker_cmd": ["docker"],
                "ssh": {"user": "root", "options": []},
                "hosts": [{"name": "h1", "address": "127.0.0.1", "components": []}],
                "prometheus_step_s": 15,
                "provenance_file": str(tmp_path / "prov.json"),
            }
        ),
        encoding="utf-8",
    )
    monkeypatch.setenv("AWS_ACCESS_KEY_ID", "ak")
    monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", "sk")
    err = io.StringIO()
    assert (
        run_cli(
            ["wait", "--config", str(cfg_path), "--run", "R1", "--phase", "resettle"],
            stdout=out,
            stderr=err,
        )
        == 2
    )
    assert "lifecycle" in err.getvalue()


def test_wait_fixed_ticker_cadence_no_double_catchup_and_capped_sleep(tmp_path: Path) -> None:
    # Review scenario: 5s interval, 15s timeout, immediate sample 1 at t=0,
    # then 4s listings. Bucket reaches target at t=10 -> SETTLED at t=14.
    d1 = tmp_path / "cadence"
    d1.mkdir()
    (d1 / "manifest.json").write_text('{"n_observed":100}', encoding="utf-8")
    now = [datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)]
    sample_times: list[float] = []
    t0 = now[0]

    def _sample() -> ListingSample:
        elapsed = (now[0] - t0).total_seconds()
        sample_times.append(elapsed)
        start = now[0]
        if len(sample_times) > 1:
            now[0] = now[0] + timedelta(seconds=4)
        classes = {"GLACIER": 100} if elapsed >= 10 else {"STANDARD": 100}
        return ListingSample(start, now[0], 100, classes)

    def _sleep(secs: float) -> bool:
        now[0] = now[0] + timedelta(seconds=secs)
        return False

    run_wait(
        _make_cfg(settle_timeout_s=15, stall_window_s=60, list_interval_s=5),
        d1,
        Recorder(d1, clock=lambda: now[0]),
        _MockSampler(_sample),
        "settle",
        clock=lambda: now[0],
        sleep=_sleep,
    )
    assert sample_times == [0.0, 5.0, 10.0]

    # Sleep must be capped by remaining timeout (30s, not 300s).
    d2 = tmp_path / "cap"
    d2.mkdir()
    (d2 / "manifest.json").write_text('{"n_observed":100}', encoding="utf-8")
    now2 = [datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)]
    sleeps: list[float] = []

    def _sleep2(secs: float) -> bool:
        sleeps.append(secs)
        now2[0] = now2[0] + timedelta(seconds=secs)
        return False

    with pytest.raises(WaitConditionError) as exc_info:
        run_wait(
            _make_cfg(settle_timeout_s=30, stall_window_s=60, list_interval_s=300),
            d2,
            Recorder(d2, clock=lambda: now2[0]),
            _MockSampler(lambda: ListingSample(now2[0], now2[0], 100, {"STANDARD": 100})),
            "settle",
            clock=lambda: now2[0],
            sleep=_sleep2,
        )
    assert exc_info.value.status == "TIMEOUT"
    assert sleeps == [30.0]

    # Missed tick (sample 2 runs from t=5 to t=12, missing t=10):
    # like Go's time.Ticker, one pending tick fires immediately at 12, then 15.
    d3 = tmp_path / "missed_tick"
    d3.mkdir()
    (d3 / "manifest.json").write_text('{"n_observed":100}', encoding="utf-8")
    now3 = [datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)]
    t0_3 = now3[0]
    times3: list[float] = []

    def _sample3() -> ListingSample:
        elapsed = (now3[0] - t0_3).total_seconds()
        times3.append(elapsed)
        start = now3[0]
        if len(times3) == 2:
            now3[0] = now3[0] + timedelta(seconds=7)
        classes = {"GLACIER": 100} if elapsed >= 15 else {"STANDARD": 100}
        return ListingSample(start, now3[0], 100, classes)

    def _sleep3(secs: float) -> bool:
        now3[0] = now3[0] + timedelta(seconds=secs)
        return False

    run_wait(
        _make_cfg(settle_timeout_s=30, stall_window_s=60, list_interval_s=5),
        d3,
        Recorder(d3, clock=lambda: now3[0]),
        _MockSampler(_sample3),
        "settle",
        clock=lambda: now3[0],
        sleep=_sleep3,
    )
    assert times3 == [0.0, 5.0, 12.0, 15.0]

    # Late waking (first 5s sleep wakes late at t=12, samples are instantaneous):
    # only one pending tick was delivered on waking at 12, so next sample is at 15.
    d4 = tmp_path / "late_wake"
    d4.mkdir()
    (d4 / "manifest.json").write_text('{"n_observed":100}', encoding="utf-8")
    now4 = [datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)]
    t0_4 = now4[0]
    times4: list[float] = []
    sleeps4: list[float] = []

    def _sample4() -> ListingSample:
        elapsed = (now4[0] - t0_4).total_seconds()
        times4.append(elapsed)
        classes = {"GLACIER": 100} if elapsed >= 15 else {"STANDARD": 100}
        return ListingSample(now4[0], now4[0], 100, classes)

    def _sleep4(secs: float) -> bool:
        sleeps4.append(secs)
        if len(sleeps4) == 1:
            now4[0] = now4[0] + timedelta(seconds=12)
        else:
            now4[0] = now4[0] + timedelta(seconds=secs)
        return False

    run_wait(
        _make_cfg(settle_timeout_s=30, stall_window_s=60, list_interval_s=5),
        d4,
        Recorder(d4, clock=lambda: now4[0]),
        _MockSampler(_sample4),
        "settle",
        clock=lambda: now4[0],
        sleep=_sleep4,
    )
    assert times4 == [0.0, 12.0, 15.0]

    # Early wake / float rounding: start=12345.678, p=0.1, sleep returns 1 us early.
    # Keeping the last received tick as an integer index prevents duplicating a tick.
    d5 = tmp_path / "early_wake"
    d5.mkdir()
    (d5 / "manifest.json").write_text('{"n_observed":100}', encoding="utf-8")
    t0_5 = datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)
    mono5 = [12345.678]
    sleeps5: list[float] = []
    calls5 = {"n": 0}

    def _sample5() -> ListingSample:
        calls5["n"] += 1
        classes = {"GLACIER": 100} if calls5["n"] >= 4 else {"STANDARD": 100}
        return ListingSample(t0_5, t0_5, 100, classes)

    def _sleep5(secs: float) -> bool:
        sleeps5.append(secs)
        mono5[0] += max(0.0, secs - 1e-6)
        return False

    cfg5 = _make_cfg(settle_timeout_s=5, stall_window_s=60, list_interval_s=1)
    cfg5.list_interval_s = 0.1  # type: ignore[assignment]
    run_wait(
        cfg5,
        d5,
        Recorder(d5, clock=lambda: t0_5),
        _MockSampler(_sample5),
        "settle",
        clock=lambda: t0_5,
        sleep=_sleep5,
        monotonic=lambda: mono5[0],
    )
    assert calls5["n"] == 4
    assert len(sleeps5) == 3
    assert all(s >= 0.099 for s in sleeps5), f"unexpected tiny sleep: {sleeps5}"


def test_wait_monotonic_deadline_ignores_backward_wall_clock(tmp_path: Path) -> None:
    d = tmp_path / "mono"
    d.mkdir()
    (d / "manifest.json").write_text('{"n_observed":100}', encoding="utf-8")
    mono = [100.0]
    wall = [datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)]
    sleeps: list[float] = []

    def _sample() -> ListingSample:
        # Jump wall clock backward by 1 hour while monotonic advances by 1s.
        wall[0] = wall[0] - timedelta(hours=1)
        t = wall[0]
        mono[0] += 1.0
        return ListingSample(t, t, 100, {"STANDARD": 100})

    def _sleep(secs: float) -> bool:
        sleeps.append(secs)
        mono[0] += secs
        wall[0] = wall[0] - timedelta(minutes=10)
        return False

    with pytest.raises(WaitConditionError) as exc_info:
        run_wait(
            _make_cfg(settle_timeout_s=10, stall_window_s=60, list_interval_s=5),
            d,
            Recorder(d, clock=lambda: wall[0]),
            _MockSampler(_sample),
            "settle",
            clock=lambda: wall[0],
            sleep=_sleep,
            monotonic=lambda: mono[0],
        )
    assert exc_info.value.status == "TIMEOUT"
    assert sum(sleeps) <= 10.0


def test_wait_stall_window_exact_boundary() -> None:
    t0 = datetime(2026, 10, 8, 12, 0, 0, tzinfo=UTC)
    st = WaitState(t0)
    pending = ListingSample(t0, t0, 100, {"STANDARD": 100})
    assert st.check_sample(pending, "settle", "GLACIER", 100, 10, 60, t0) == ("", False, None)
    # Reaching stall_window_s (10s) inclusively after the last change triggers STALLED.
    status, complete, err = st.check_sample(
        pending, "settle", "GLACIER", 100, 10, 60, t0 + timedelta(seconds=10)
    )
    assert status == "STALLED" and not complete
    assert isinstance(err, WaitConditionError)


def test_wait_forwards_deadline_to_lister(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    import time
    from unittest.mock import MagicMock

    from rgw_tiering_bench.wait import DefaultListingSampler
    from rgw_tiering_bench.warp import Boto3S3Lister

    # 1. Direct lister check: stops between pages once deadline passes.
    lister = Boto3S3Lister("http://127.0.0.1:8000", "default", "ak", "sk")
    fake_client = MagicMock()
    calls = 0

    def _list_page(**_kwargs: object) -> dict[str, object]:
        nonlocal calls
        calls += 1
        return {
            "Contents": [{"Key": f"k{calls}", "StorageClass": "STANDARD", "Size": 1}],
            "IsTruncated": True,
            "NextContinuationToken": f"tok-{calls}",
        }

    fake_client.list_objects_v2.side_effect = _list_page
    monkeypatch.setattr(lister, "_make_client", lambda _ct, _rt: fake_client)

    with pytest.raises(TimeoutError):
        lister.list_all_objects("b", deadline=time.monotonic() - 0.1)
    assert calls == 0

    # 2. Through run_wait -> DefaultListingSampler: deadline MUST be forwarded (non-None, bounded).
    d = tmp_path / "fwd"
    d.mkdir()
    (d / "manifest.json").write_text('{"n_observed":1}', encoding="utf-8")
    seen_deadlines: list[float | None] = []

    def _spy_list(
        bucket: str,
        *,
        deadline: float | None = None,
        stop_event: threading.Event | None = None,
    ) -> list[object]:
        del bucket, stop_event
        seen_deadlines.append(deadline)
        from rgw_tiering_bench.warp import BucketObject

        return [BucketObject(key="k1", storage_class="GLACIER", size=1)]

    monkeypatch.setattr(lister, "list_all_objects", _spy_list)
    before = time.monotonic()
    run_wait(
        _make_cfg(settle_timeout_s=15, stall_window_s=60, list_interval_s=5),
        d,
        Recorder(d),
        DefaultListingSampler(lister, "b"),
        "settle",
    )
    assert len(seen_deadlines) == 1
    assert seen_deadlines[0] is not None
    assert before < seen_deadlines[0] <= before + 16.0
