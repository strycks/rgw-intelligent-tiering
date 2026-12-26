# SPDX-License-Identifier: LGPL-2.1-or-later
"""Scheduler scanning, due-list caching, empty-entry reaping and reconcile paging."""

import json
import time

import pytest

from agent_support import (
    AgentProc,
    closed_day,
    counter_oid,
    find_key_for_shard,
    has_schedule_key,
    key_shard,
    object_exists,
    parse_iso_ms,
    schedule_days_for_key,
    schedule_oid,
    write_config,
)
from daemon import wait_until
from services import invoke


def test_once_skips_open_day_without_flag(chain):
    obj = dict(Bucket=chain.bucket, Key="open-item")
    day = chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"hello")
    assert chain.s3.get_object(**obj)["Body"].read() == b"hello"
    chain.wait_count(b"open-item", 2)
    wait_until(
        lambda: has_schedule_key(chain.pools, day, chain.instance, b"open-item"),
        timeout=5,
        description="open day schedule entry",
    )
    assert chain.today == day

    chain.agent("once")
    assert chain.inspect(b"open-item")["state"] is None
    assert has_schedule_key(chain.pools, day, chain.instance, b"open-item")


@pytest.mark.slow
def test_catches_up_three_consecutive_days_in_order(chain):
    key = b"catchup"
    obj = dict(Bucket=chain.bucket, Key="catchup")

    d1 = chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"payload")
    # Issue enough accesses so first-evaluation decay across the 3-day gap still stays STANDARD.
    for _ in range(15):
        assert chain.s3.get_object(**obj)["Body"].read() == b"payload"
    chain.wait_count(key, 16)
    wait_until(
        lambda: has_schedule_key(chain.pools, d1, chain.instance, key),
        timeout=5,
        description=f"schedule entry for day {d1}",
    )

    wait_until(
        lambda: chain.today >= d1 + 1,
        timeout=chain.pools.day_seconds + 2,
        interval=0.1,
        description=f"day {d1 + 1} to start",
    )
    d2 = chain.today
    assert d2 == d1 + 1
    assert chain.s3.get_object(**obj)["Body"].read() == b"payload"
    chain.wait_count(key, 17)
    wait_until(
        lambda: has_schedule_key(chain.pools, d2, chain.instance, key),
        timeout=5,
        description=f"schedule entry for day {d2}",
    )

    wait_until(
        lambda: chain.today >= d2 + 1,
        timeout=chain.pools.day_seconds + 2,
        interval=0.1,
        description=f"day {d2 + 1} to start",
    )
    d3 = chain.today
    assert d3 == d2 + 1
    assert chain.s3.get_object(**obj)["Body"].read() == b"payload"
    chain.wait_count(key, 18)
    wait_until(
        lambda: has_schedule_key(chain.pools, d3, chain.instance, key),
        timeout=5,
        description=f"schedule entry for day {d3}",
    )

    chain.wait_closed(d3)
    jobs = []
    calls = 0
    while calls < 3:
        calls += 1
        events = chain.agent("once")
        jobs.extend(ev for ev in events if ev.get("event") == "job" and ev.get("key_hex") == key.hex())
        remaining = [d for d in schedule_days_for_key(chain.pools, chain.instance, key) if d <= d3]
        if not remaining:
            break

    assert calls <= 3
    days = [j["day"] for j in jobs]
    assert days == [d1, d2, d3]
    assert [j["path"] for j in jobs] == ["recalc", "k0", "k0"]
    for d in (d1, d2, d3):
        assert not has_schedule_key(chain.pools, d, chain.instance, key)
    view = chain.inspect(key)
    assert view["state"]["last_cnt"] == view["tot"] == 18


def test_sweep_removes_empty_closed_schedule_objects(chain):
    key = b"sweep-item"
    obj = dict(Bucket=chain.bucket, Key="sweep-item")
    day = chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"data")
    assert chain.s3.get_object(**obj)["Body"].read() == b"data"
    chain.wait_count(key, 2)
    wait_until(
        lambda: has_schedule_key(chain.pools, day, chain.instance, key),
        timeout=5,
        description=f"schedule entry for day {day}",
    )
    chain.wait_closed(day)
    chain.agent("once")
    assert not has_schedule_key(chain.pools, day, chain.instance, key)

    chain.agent("once")
    suffix = f".{chain.instance}.0."
    stale = []
    for oid in chain.pools.list_objects(chain.pools.schedule_pool):
        if suffix not in oid:
            continue
        oid_day = oid.split(".", 1)[0]
        if oid_day.isdigit() and int(oid_day) <= day:
            stale.append(oid)
    assert stale == []


def test_run_mode_processes_accesses_and_shuts_down_cleanly(chain, tmp_path):
    cfg_path = write_config(
        chain.config,
        tmp_path / "run.json",
        scheduler_tick_ms=200,
        metrics_interval_ms=300,
        shutdown_grace_ms=10000,
    )
    agent = AgentProc(chain.agent_bin, cfg_path, tmp_path, name="run-agent")
    keys = [b"k1", b"k2", b"k3"]
    try:
        agent.start()
        day = chain.fresh_day()
        for key in keys:
            name = key.decode()
            chain.s3.put_object(Bucket=chain.bucket, Key=name, Body=b"body")
            assert chain.s3.get_object(Bucket=chain.bucket, Key=name)["Body"].read() == b"body"
        for key in keys:
            chain.wait_count(key, 2)
        chain.wait_closed(day)
        wait_until(
            lambda: {j["key_hex"] for j in agent.job_events() if j.get("result") == "committed"}
            >= {k.hex() for k in keys},
            timeout=20,
            description="all three objects committed by run mode",
        )
        wait_until(
            lambda: len(agent.metrics_events()) >= 1,
            timeout=10,
            description="at least one metrics event",
        )
        assert agent.is_running(), "agent exited unexpectedly before SIGTERM"
        rc = agent.stop(timeout=20)
    finally:
        agent.cleanup()

    assert rc == 0, agent.stderr_text()
    raw = agent.raw_lines()
    assert raw
    parsed = [json.loads(line) for line in raw]
    assert any(ev.get("event") == "startup" for ev in parsed)
    assert any(ev.get("event") == "metrics" for ev in parsed)
    assert parsed[-1] == {"event": "shutdown"}
    assert "panic" not in agent.stderr_text().lower()
    unexpected_drops = [
        ev
        for ev in parsed
        if ev.get("result") == "dropped" and not str(ev.get("drop_reason", "")).startswith("discover_")
    ]
    assert unexpected_drops == []


@pytest.mark.slow
def test_scheduler_caches_due_list_until_relist(chain, tmp_path):
    ds = chain.pools.day_seconds
    close_grace_ms = json.loads(chain.config.read_text())["close_grace_ms"]
    grace_s = close_grace_ms / 1000.0
    key = b"cache-item"
    obj = dict(Bucket=chain.bucket, Key="cache-item")

    day = chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"data")
    assert chain.s3.get_object(**obj)["Body"].read() == b"data"
    chain.wait_count(key, 2)

    cfg_path = write_config(
        chain.config,
        tmp_path / "cache.json",
        scheduler_tick_ms=500,
        metrics_interval_ms=500,
        shutdown_grace_ms=10000,
    )
    oid = schedule_oid(day, chain.instance, key_shard(key))
    t_start_ms = int(time.time() * 1000)
    agent = AgentProc(chain.agent_bin, cfg_path, tmp_path, name="cache-agent")
    try:
        agent.start()
        first = agent.wait_event(
            lambda ev: ev.get("event") == "job"
            and ev.get("key_hex") == key.hex()
            and ev.get("day") == day,
            timeout=30,
            description=f"first job for day {day}",
        )
        assert first["result"] == "committed"

        wait_until(
            lambda: not object_exists(chain.pools, chain.pools.schedule_pool, oid),
            timeout=15,
            interval=0.2,
            description=f"empty schedule object {oid} removed",
        )

        poll_interval_ms = 500
        boundary_d2_ms = int(((day + 2) * ds + grace_s) * 1000)
        chain.pools.set_omap(chain.pools.schedule_pool, oid, "cache-item", "1")
        t_ins_done_ms = int(time.time() * 1000)
        assert t_ins_done_ms < boundary_d2_ms - poll_interval_ms, (
            f"late insert finished ({t_ins_done_ms}) too close to relist boundary "
            f"({boundary_d2_ms}, interval={poll_interval_ms}ms)"
        )

        def second_job() -> dict | None:
            matches = [j for j in agent.job_events(key.hex()) if j.get("day") == day]
            return matches[1] if len(matches) >= 2 else None

        wait_until(
            lambda: second_job() is not None,
            timeout=45,
            interval=0.2,
            description="late-inserted job processed after relist",
        )
        second = second_job()
        assert second is not None
        assert second["result"] == "committed"
        assert parse_iso_ms(second["ts"]) >= boundary_d2_ms

        rc = agent.stop(timeout=20)
        t_end_ms = int(time.time() * 1000)
    finally:
        agent.cleanup()

    assert rc == 0, agent.stderr_text()
    last_metrics = agent.metrics_events()[-1]
    listings = last_metrics["schedule_oid_listings"]
    passes = last_metrics["passes"]
    max_listings = (
        closed_day(t_end_ms / 1000.0, close_grace_ms, ds)
        - closed_day(t_start_ms / 1000.0, close_grace_ms, ds)
        + 2
    )
    assert 1 <= listings <= max_listings
    assert passes > listings


def test_reconcile_merges_counter_and_state_pages(chain, tmp_path):
    # Pick three keys sharing one shard so schedule_page_size=1 forces continuation within one OID.
    name_a = "merge-a"
    key_a = name_a.encode()
    shared_shard = key_shard(key_a)
    name_b = find_key_for_shard("merge-b", shared_shard)
    name_c = find_key_for_shard("merge-c", shared_shard, after_key=name_b)
    key_b = name_b.encode()
    key_c = name_c.encode()

    day = chain.fresh_day()
    for name in (name_a, name_b):
        chain.s3.put_object(Bucket=chain.bucket, Key=name, Body=b"data")
        assert chain.s3.get_object(Bucket=chain.bucket, Key=name)["Body"].read() == b"data"
    chain.wait_count(key_a, 2)
    chain.wait_count(key_b, 2)
    chain.wait_closed(day)
    chain.agent("once")

    chain.pools.set_omap(
        chain.pools.counter_pool, counter_oid(chain.instance, 2, shared_shard), name_a, "5"
    )
    chain.pools.set_omap(
        chain.pools.counter_pool, counter_oid(chain.instance, 3, shared_shard), name_c, "3"
    )
    b_days_before = schedule_days_for_key(chain.pools, chain.instance, key_b)

    ids_path = tmp_path / "ingress-ids"
    ids_path.write_text("1\n2\n3\n")
    cfg_path = write_config(
        chain.config,
        tmp_path / "reconcile.json",
        ingress_ids_file=str(ids_path),
        schedule_page_size=1,
    )
    day_before = chain.today
    events = invoke(chain.agent_bin, cfg_path, "reconcile")
    day_after = chain.today

    hints = {ev["key_hex"]: ev for ev in events if ev.get("event") == "reconcile_hint"}
    assert hints[key_a.hex()]["inserted"] is True
    assert hints[key_c.hex()]["inserted"] is True
    assert key_b.hex() not in hints
    for key in (key_a, key_c):
        hint_day = hints[key.hex()]["day"]
        assert day_before <= hint_day <= day_after
        assert has_schedule_key(chain.pools, hint_day, chain.instance, key)
    assert schedule_days_for_key(chain.pools, chain.instance, key_b) == b_days_before

    (summary,) = [ev for ev in events if ev.get("event") == "reconcile_summary"]
    assert summary["counter_pages"] >= 4
    assert summary["keys"] == 3
    assert summary["state_pages"] >= 2
