# SPDX-License-Identifier: LGPL-2.1-or-later
"""Parallel counter reads, transition lane, overload handling, breaker and holdoff."""

import json
import math
import os
import subprocess
import time

import pytest

from agent_support import (
    AgentProc,
    agent_testhooks_bin,  # noqa: F401
    counter_oid,
    find_key_for_shard,
    hold_unix_connections,
    key_shard,
    parse_iso_ms,
    run_agent_cmd,
    state_oid,
    write_config,
)
from daemon import wait_until
from pools import BOOTSTRAP_NUM_SHARDS
from sender_support import TARGET
from services import invoke


def test_parallel_counter_reads_and_gc_deletes(chain, tmp_path):
    key_name = "multi-ingress"
    key = key_name.encode()
    obj = dict(Bucket=chain.bucket, Key=key_name)
    day = chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"data")
    chain.wait_count(key, 1)

    shard = key_shard(key)
    chain.pools.set_omap(
        chain.pools.counter_pool, counter_oid(chain.instance, 2, shard), key_name, "5"
    )
    chain.pools.set_omap(
        chain.pools.counter_pool, counter_oid(chain.instance, 3, shard), key_name, "7"
    )
    ids_path = tmp_path / "ids"
    ids_path.write_text("1\n2\n3\n")
    cfg_path = write_config(chain.config, tmp_path / "multi.json", ingress_ids_file=str(ids_path))

    (job,) = invoke(chain.agent_bin, cfg_path, "eval", *chain.key_args(key))
    assert job["delta"] == 1 + 5 + 7
    (live,) = invoke(chain.agent_bin, cfg_path, "inspect", *chain.key_args(key))
    init_day = live["state"]["last_eval_day"]

    chain.wait_closed(init_day)
    chain.s3.delete_object(**obj)
    invoke(chain.agent_bin, cfg_path, "eval", *chain.key_args(key))
    (tomb,) = invoke(chain.agent_bin, cfg_path, "inspect", *chain.key_args(key))
    tomb_day = tomb["state"]["last_eval_day"]

    chain.wait_closed(tomb_day + 1)
    for _ in range(4):
        invoke(chain.agent_bin, cfg_path, "once")
        if key not in chain.pools.get_omap_bytes(chain.pools.state_pool, state_oid(chain.instance, shard)):
            break

    for iid in (1, 2, 3):
        raw = chain.pools.get_omap_bytes(chain.pools.counter_pool, counter_oid(chain.instance, iid, shard))
        assert key not in raw
    assert key not in chain.pools.get_omap_bytes(chain.pools.state_pool, state_oid(chain.instance, shard))
    assert day <= init_day


@pytest.mark.parametrize("chain", [20], indirect=True)
def test_transition_lane_lets_small_object_finish_during_paused_transition(
    chain, daemon_factory, tmp_path
):
    daemon = daemon_factory(pause_hooks=True, allowed_placement_ids=[TARGET])
    cfg_path = write_config(
        chain.config,
        tmp_path / "lane.json",
        transition_socket=str(daemon.socket_path),
        worker_count=1,
        transition_lane_size=1,
    )

    day = chain.fresh_day()
    big_name = "a_big"
    big_key = big_name.encode()
    target_shard = key_shard(big_key)
    small_name = find_key_for_shard("z_small", target_shard, after_key=big_name)
    small_key = small_name.encode()

    chain.s3.put_object(Bucket=chain.bucket, Key=big_name, Body=b"b" * 65536)
    chain.s3.put_object(Bucket=chain.bucket, Key=small_name, Body=b"small")
    for _ in range(5):
        assert chain.s3.get_object(Bucket=chain.bucket, Key=small_name)["Body"].read() == b"small"
    chain.wait_count(big_key, 1)
    chain.wait_count(small_key, 6)
    chain.wait_closed(day)

    daemon.hooks.arm("pretransition")
    out_path = tmp_path / "once.out"
    with run_agent_cmd(
        chain.agent_bin, ["once", "--config", str(cfg_path)], stdout_path=out_path
    ) as handle:
        try:
            daemon.hooks.wait_reached("pretransition")

            def small_job() -> dict | None:
                for line in out_path.read_text(errors="replace").splitlines():
                    if not line.strip():
                        continue
                    doc = json.loads(line)
                    if doc.get("event") == "job" and doc.get("key_hex") == small_key.hex():
                        return doc
                return None

            wait_until(
                lambda: small_job() is not None,
                timeout=20,
                interval=0.05,
                description="small object committed while big object paused in lane",
            )
            assert (daemon.pause_dir / "pretransition.reached").exists()
        finally:
            daemon.hooks.release("pretransition")
        _, err = handle.communicate(timeout=30)

    assert handle.proc.returncode == 0, err
    events = [json.loads(line) for line in out_path.read_text().splitlines() if line.strip()]
    by_key = {ev["key_hex"]: ev for ev in events if ev.get("event") == "job"}
    big_log = by_key[big_key.hex()]
    small_log = by_key[small_key.hex()]
    assert big_log["transition_outcome"] == "COMPLETED"
    assert big_log["lane_wait_ms"] is not None
    assert small_log["path"] == "recalc" and small_log["result"] == "committed"
    finish_big = parse_iso_ms(big_log["ts"])
    start_big = finish_big - big_log["duration_ms"]
    finish_small = parse_iso_ms(small_log["ts"])
    assert start_big < finish_small < finish_big, (start_big, finish_small, finish_big)


def test_overload_drops_discover_and_shortens_transition_lease(
    chain, daemon_factory, agent_testhooks_bin, tmp_path
):
    daemon = daemon_factory(
        allowed_placement_ids=[TARGET],
        worker_threads=1,
        accept_queue_capacity=1,
        request_read_timeout_ms=30000,
    )
    requeue_delay_ms = 5000
    cfg_path = write_config(
        chain.config,
        tmp_path / "overload.json",
        transition_socket=str(daemon.socket_path),
        transition_requeue_delay_ms=requeue_delay_ms,
    )

    def wait_saturated(base_accepted: int, expected_count: int) -> None:
        if expected_count == 1:
            wait_until(
                lambda: any(
                    m.get("connections_accepted", 0) >= base_accepted + 1
                    and m.get("busy_workers", 0) >= 1
                    for m in daemon.metrics_events()
                ),
                timeout=10,
                interval=0.05,
                description="daemon worker holding first idle connection",
            )
        else:
            wait_until(
                lambda: any(
                    m.get("connections_accepted", 0) >= base_accepted + 2
                    and m.get("busy_workers", 0) >= 1
                    and m.get("queue_depth", 0) >= 1
                    for m in daemon.metrics_events()
                ),
                timeout=10,
                interval=0.05,
                description="daemon accept queue holding second idle connection",
            )

    def current_accepted() -> int:
        events = daemon.metrics_events()
        return events[-1]["connections_accepted"] if events else 0

    # Part A: DISCOVER returns OVERLOADED when the accept queue is saturated.
    key_a = b"overload-discover"
    chain.s3.put_object(Bucket=chain.bucket, Key="overload-discover", Body=b"data")
    chain.wait_count(key_a, 1)
    base_a = current_accepted()
    with hold_unix_connections(
        daemon.socket_path, 2, after_each=lambda n: wait_saturated(base_a, n)
    ):
        (job_a,) = invoke(chain.agent_bin, cfg_path, "eval", *chain.key_args(key_a))
    assert job_a["drop_reason"] == "discover_OVERLOADED"

    # Part B: TRANSITION returns OVERLOADED and shortens the pending lease to requeue delay.
    key_b = b"overload-transition"
    chain.s3.put_object(Bucket=chain.bucket, Key="overload-transition", Body=b"data")
    chain.wait_count(key_b, 1)
    wait_until(
        lambda: (
            daemon.metrics_events()
            and daemon.metrics_events()[-1].get("busy_workers", 0) == 0
            and daemon.metrics_events()[-1].get("queue_depth", 0) == 0
        ),
        timeout=10,
        interval=0.05,
        description="daemon drained after part A",
    )
    pause_file = tmp_path / "after_cas1.pause"
    reached_file = tmp_path / "after_cas1.pause.reached"
    pause_file.touch()
    proc = subprocess.Popen(
        [str(agent_testhooks_bin), "eval", *chain.key_args(key_b), "--config", str(cfg_path)],
        env=dict(os.environ, RGW_TIERING_AGENT_TEST_HOOK=f"after_cas1:pause:{pause_file}"),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_until(reached_file.exists, timeout=30, interval=0.05, description="after_cas1 pause")
        base_b = current_accepted()
        with hold_unix_connections(
            daemon.socket_path, 2, after_each=lambda n: wait_saturated(base_b, n)
        ):
            pause_file.unlink(missing_ok=True)
            out_b, err_b = proc.communicate(timeout=30)
            after_ms = int(time.time() * 1000)
    finally:
        pause_file.unlink(missing_ok=True)
        reached_file.unlink(missing_ok=True)
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=10)

    assert proc.returncode == 0, (out_b, err_b)
    job_b = json.loads(out_b.splitlines()[-1])
    assert job_b["transition_outcome"] == "OVERLOADED"
    assert job_b["lease_requeued"] is True
    (insp_b,) = invoke(chain.agent_bin, cfg_path, "inspect", *chain.key_args(key_b))
    pending = insp_b["state"]["pending"]
    assert pending is not None
    assert 0 < pending["lease_until_unix_ms"] <= after_ms + requeue_delay_ms


def test_breaker_opens_on_missing_daemon_and_recovers(chain, daemon_factory, tmp_path):
    daemon_dir = tmp_path / "late-daemon"
    daemon_dir.mkdir()
    sock_path = daemon_dir / "transition.sock"

    keys = [b"brk-a", b"brk-b", b"brk-c"]
    day = chain.fresh_day()
    for key in keys:
        name = key.decode()
        chain.s3.put_object(Bucket=chain.bucket, Key=name, Body=b"data")
        assert chain.s3.get_object(Bucket=chain.bucket, Key=name)["Body"].read() == b"data"
    for key in keys:
        chain.wait_count(key, 2)
    chain.wait_closed(day)

    cfg_path = write_config(
        chain.config,
        tmp_path / "breaker.json",
        transition_socket=str(sock_path),
        scheduler_tick_ms=300,
        metrics_interval_ms=300,
        transitiond_breaker_failures=3,
        transitiond_breaker_open_base_ms=2000,
        transitiond_breaker_open_max_ms=2000,
        holdoff_max_entries=0,
        dispatch_rate_per_sec=0,
    )
    w = json.loads(cfg_path.read_text()).get("worker_count", 2)
    t_start_ms = int(time.time() * 1000)
    agent = AgentProc(chain.agent_bin, cfg_path, tmp_path, name="breaker-agent")
    try:
        agent.start()
        # Wait until a half-open probe fails and reopens the breaker (breaker_opens >= 3).
        agent.wait_event(
            lambda ev: ev.get("event") == "metrics" and ev.get("breaker_opens", 0) >= 3,
            timeout=40,
            description="breaker to reopen after failed half-open probes",
        )
        agent.wait_event(
            lambda ev: ev.get("drop_reason") == "discover_breaker_open",
            timeout=10,
            description="breaker rejection log",
        )
        assert not [ev for ev in agent.job_events() if ev.get("result") == "committed"]
        t_p1_ms = int(time.time() * 1000)
        pre_metrics = [m for m in agent.metrics_events() if parse_iso_ms(m["ts"]) <= t_p1_ms]
        assert pre_metrics and pre_metrics[-1]["breaker_opens"] >= 3
        calls = pre_metrics[-1]["discover_rpc_calls"]
        # Breaker open delay is jittered to [50%, 100%] of open_base_ms (minimum 1000 ms).
        max_calls = (3 + w) + math.floor((t_p1_ms - t_start_ms) / 1000.0) * w
        assert 3 <= calls <= max_calls

        # Record start time before daemon_factory so a correct early probe cannot fail the check.
        t_daemon_start_ms = int(time.time() * 1000)
        daemon_factory(allowed_placement_ids=[TARGET], run_dir=daemon_dir)

        wait_until(
            lambda: {
                ev["key_hex"]
                for ev in agent.job_events()
                if ev.get("result") == "committed" and ev.get("key_hex") in {k.hex() for k in keys}
            }
            == {k.hex() for k in keys},
            timeout=30,
            interval=0.2,
            description="all three objects committed after daemon starts",
        )
        rc = agent.stop(timeout=20)
    finally:
        agent.cleanup()

    assert rc == 0, agent.stderr_text()
    jobs = agent.job_events()
    rejects = [j for j in jobs if j.get("drop_reason") == "discover_breaker_open"]
    assert rejects
    assert all(j.get("discover_outcome", "") == "" and j.get("drop_detail", "") == "" for j in rejects)

    rpc_drops = [j for j in jobs if j.get("drop_reason") == "discover_rpc"]
    assert rpc_drops
    assert all(bool(j.get("drop_detail")) for j in rpc_drops)

    committed_ts = [
        parse_iso_ms(j["ts"])
        for j in jobs
        if j.get("result") == "committed" and j.get("key_hex") in {k.hex() for k in keys}
    ]
    assert len(committed_ts) == 3
    assert all(ts >= t_daemon_start_ms for ts in committed_ts)
    assert max(committed_ts) - t_daemon_start_ms <= 10000
    assert agent.metrics_events()[-1]["breaker_open"] == 0


def test_holdoff_backoff_delays_corrupt_state(chain, tmp_path):
    key_name = "corrupt-backoff"
    key = key_name.encode()
    day = chain.fresh_day()
    chain.s3.put_object(Bucket=chain.bucket, Key=key_name, Body=b"data")
    assert chain.s3.get_object(Bucket=chain.bucket, Key=key_name)["Body"].read() == b"data"
    chain.wait_count(key, 2)

    shard = key_shard(key)
    st_oid = state_oid(chain.instance, shard)
    chain.pools.set_omap(chain.pools.state_pool, st_oid, key_name, "x")
    chain.wait_closed(day)

    # High log limit so every retry emits a job line and consecutive gaps can be checked directly.
    holdoff_base_ms = 2000
    holdoff_max_ms = 8000
    cfg_path = write_config(
        chain.config,
        tmp_path / "holdoff-backoff.json",
        scheduler_tick_ms=200,
        metrics_interval_ms=300,
        holdoff_base_ms=holdoff_base_ms,
        holdoff_max_ms=holdoff_max_ms,
        drop_log_interval_ms=60000,
        drop_log_full_per_interval=100,
        dispatch_rate_per_sec=0,
    )
    agent = AgentProc(chain.agent_bin, cfg_path, tmp_path, name="holdoff-backoff-agent")
    try:
        agent.start()
        wait_until(
            lambda: (not agent.is_running())
            or (
                len(
                    [
                        ev
                        for ev in agent.job_events(key.hex())
                        if ev.get("drop_reason") == "state_corrupt"
                    ]
                )
                >= 4
                and any(m.get("holdoff_entries", 0) >= 1 for m in agent.metrics_events())
            ),
            timeout=40,
            interval=0.2,
            description="at least 4 corrupt-state holdoff attempts",
        )
        assert agent.is_running(), "agent exited unexpectedly during holdoff backoff test"
        rc = agent.stop(timeout=20)
    finally:
        agent.cleanup()

    assert rc == 0, agent.stderr_text()
    events = agent.events()
    corrupt_jobs = [
        ev for ev in events if ev.get("event") == "job" and ev.get("drop_reason") == "state_corrupt"
    ]
    summaries = [
        ev
        for ev in events
        if ev.get("event") == "drop_summary" and ev.get("drop_reason") == "state_corrupt"
    ]
    assert len(corrupt_jobs) >= 4
    assert all(j.get("key_hex") == key.hex() for j in corrupt_jobs)
    assert all(s.get("suppressed", 0) == 0 for s in summaries)
    assert sum(s.get("logged", 0) for s in summaries) == len(corrupt_jobs)

    # Worker records job ts right before Holdoff::fail() arms the delay; allow only 1 ms for
    # sub-millisecond timestamp truncation.
    timestamps = [parse_iso_ms(j["ts"]) for j in corrupt_jobs]
    for k in range(1, len(timestamps)):
        min_delay_ms = int(0.5 * min(holdoff_max_ms, holdoff_base_ms * (2 ** (k - 1))))
        gap_ms = timestamps[k] - timestamps[k - 1]
        assert gap_ms >= min_delay_ms - 1, (
            f"attempt {k}->{k + 1} gap {gap_ms}ms < minimum {min_delay_ms - 1}ms"
        )
    assert chain.pools.get_omap_bytes(chain.pools.state_pool, st_oid)[key] == b"x"
    assert BOOTSTRAP_NUM_SHARDS > 0


def test_drop_summary_suppresses_repeated_corrupt_state(chain, tmp_path):
    key_name = "corrupt-summary"
    key = key_name.encode()
    day = chain.fresh_day()
    chain.s3.put_object(Bucket=chain.bucket, Key=key_name, Body=b"data")
    assert chain.s3.get_object(Bucket=chain.bucket, Key=key_name)["Body"].read() == b"data"
    chain.wait_count(key, 2)

    shard = key_shard(key)
    st_oid = state_oid(chain.instance, shard)
    chain.pools.set_omap(chain.pools.state_pool, st_oid, key_name, "x")
    chain.wait_closed(day)

    # Short holdoff (<= 1 s) inside a 6 s log interval guarantees multiple drops per window.
    cfg_path = write_config(
        chain.config,
        tmp_path / "holdoff-summary.json",
        scheduler_tick_ms=200,
        metrics_interval_ms=300,
        holdoff_base_ms=1000,
        holdoff_max_ms=1000,
        drop_log_interval_ms=6000,
        drop_log_full_per_interval=1,
        dispatch_rate_per_sec=0,
    )
    agent = AgentProc(chain.agent_bin, cfg_path, tmp_path, name="holdoff-summary-agent")
    try:
        agent.start()
        wait_until(
            lambda: (not agent.is_running())
            or any(
                ev.get("event") == "drop_summary"
                and ev.get("drop_reason") == "state_corrupt"
                and ev.get("logged") == 1
                and ev.get("suppressed", 0) >= 1
                for ev in agent.events()
            ),
            timeout=30,
            interval=0.2,
            description="drop summary with logged=1 and suppressed>=1",
        )
        assert agent.is_running(), "agent exited unexpectedly during drop summary test"
        rc = agent.stop(timeout=20)
    finally:
        agent.cleanup()

    assert rc == 0, agent.stderr_text()
    events = agent.events()
    summaries = [
        ev
        for ev in events
        if ev.get("event") == "drop_summary" and ev.get("drop_reason") == "state_corrupt"
    ]
    corrupt_jobs = [
        ev for ev in events if ev.get("event") == "job" and ev.get("drop_reason") == "state_corrupt"
    ]
    assert summaries
    assert any(s.get("logged") == 1 and s.get("suppressed", 0) >= 1 for s in summaries)
    assert all(s.get("logged", 0) <= 1 for s in summaries)
    assert sum(s.get("logged", 0) for s in summaries) == len(corrupt_jobs)
    assert all(j.get("key_hex") == key.hex() for j in corrupt_jobs)
    assert any(m.get("holdoff_entries", 0) >= 1 for m in agent.metrics_events())
    assert chain.pools.get_omap_bytes(chain.pools.state_pool, st_oid)[key] == b"x"
