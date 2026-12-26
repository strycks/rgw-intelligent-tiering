# SPDX-License-Identifier: LGPL-2.1-or-later
"""Worker concurrency, crash recovery, stale-overwrite fencing and k0 hint moves."""

import json
import os
import subprocess
import time

import pytest

from agent_support import (
    agent_testhooks_bin,  # noqa: F401
    has_schedule_key,
    key_shard,
    rm_omap_key,
    run_agent_cmd,
    schedule_days_for_key,
    schedule_oid,
    write_config,
)
from daemon import wait_until
from sender_support import TARGET
from services import invoke


def test_concurrent_eval_performs_single_transition(chain, daemon_factory, tmp_path):
    daemon = daemon_factory(pause_hooks=True, allowed_placement_ids=[TARGET])
    cfg_path = write_config(chain.config, tmp_path / "wk03.json", transition_socket=str(daemon.socket_path))

    key = b"race-obj"
    obj = dict(Bucket=chain.bucket, Key="race-obj")
    chain.s3.put_object(**obj, Body=b"x" * 65536)
    chain.wait_count(key, 1)
    key_args = chain.key_args(key)

    daemon.hooks.arm("pretransition")
    with run_agent_cmd(
        chain.agent_bin, ["eval", *key_args, "--config", str(cfg_path)]
    ) as handle:
        try:
            daemon.hooks.wait_reached("pretransition")
            other_events = invoke(chain.agent_bin, cfg_path, "eval", *key_args)
        finally:
            daemon.hooks.release("pretransition")
        out1, err1 = handle.communicate(timeout=30)

    assert handle.proc.returncode == 0, (out1, err1)
    first_events = [json.loads(line) for line in out1.splitlines() if line.strip()]
    logs = [first_events[-1], other_events[-1]]

    completed = [
        ev for ev in logs if ev.get("path") == "transition" and ev.get("transition_outcome") == "COMPLETED"
    ]
    assert len(completed) == 1, logs
    competing = [ev for ev in logs if ev is not completed[0]]
    assert len(competing) == 1
    assert competing[0].get("path") == "defer_pending" or competing[0].get("result") == "conflict", competing[0]

    assert chain.s3.head_object(**obj).get("StorageClass", "STANDARD") == "COLD"
    assert chain.inspect(key)["state"]["pending"] is None


def test_expired_lease_resumes_after_crash_after_claim(chain, agent_testhooks_bin, tmp_path):
    cfg_path = write_config(
        chain.config,
        tmp_path / "shortlease.json",
        lease_ms=8000,
        discover_rpc_timeout_ms=1000,
        transition_rpc_timeout_ms=1000,
        transition_requeue_delay_ms=1000,
    )
    key = b"lease-crash"
    obj = dict(Bucket=chain.bucket, Key="lease-crash")
    chain.s3.put_object(**obj, Body=b"payload")
    chain.wait_count(key, 1)
    key_args = chain.key_args(key)

    env = dict(os.environ, RGW_TIERING_AGENT_TEST_HOOK="after_cas1:exit")
    crashed = subprocess.run(
        [str(agent_testhooks_bin), "eval", *key_args, "--config", str(cfg_path)],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert crashed.returncode == 86, (crashed.stdout, crashed.stderr)

    mid = chain.inspect(key)["state"]
    assert mid is not None and mid["pending"] is not None
    score_mid = mid["score"]
    lease_until_ms = mid["pending"]["lease_until_unix_ms"]
    assert lease_until_ms > 0

    # Before the lease expires, another worker must defer instead of taking over.
    early = invoke(chain.agent_bin, cfg_path, "eval", *key_args)[-1]
    assert early["path"] == "defer_pending", early
    assert chain.s3.head_object(**obj).get("StorageClass", "STANDARD") == "STANDARD"

    wait_until(
        lambda: time.time() * 1000 > lease_until_ms,
        timeout=15,
        interval=0.1,
        description="pending lease expiry",
    )
    resumed = invoke(chain.agent_bin, cfg_path, "eval", *key_args)[-1]
    assert resumed["path"] == "resume", resumed
    final = chain.inspect(key)["state"]
    assert final["pending"] is None
    assert abs(final["score"] - score_mid) <= 1e-12
    assert chain.s3.head_object(**obj).get("StorageClass", "STANDARD") == "COLD"


def test_overwrite_during_paused_transition_returns_stale(chain, agent_testhooks_bin, tmp_path):
    key = b"stale-overwrite"
    obj = dict(Bucket=chain.bucket, Key="stale-overwrite")
    chain.s3.put_object(**obj, Body=b"initial")
    chain.wait_count(key, 1)
    key_args = chain.key_args(key)

    pause_file = tmp_path / "after_cas1.pause"
    reached_file = tmp_path / "after_cas1.pause.reached"
    pause_file.touch()
    env = dict(os.environ, RGW_TIERING_AGENT_TEST_HOOK=f"after_cas1:pause:{pause_file}")
    try:
        with run_agent_cmd(
            agent_testhooks_bin, ["eval", *key_args, "--config", str(chain.config)], env=env
        ) as handle:
            try:
                wait_until(
                    reached_file.exists,
                    timeout=30,
                    interval=0.05,
                    description="after_cas1 pause reached",
                )
                assert chain.inspect(key)["state"]["pending"] is not None
                chain.s3.put_object(**obj, Body=b"replacement")
                assert reached_file.exists()
            finally:
                pause_file.unlink(missing_ok=True)
            out, err = handle.communicate(timeout=30)
            rc = handle.proc.returncode
    finally:
        pause_file.unlink(missing_ok=True)
        reached_file.unlink(missing_ok=True)

    assert rc == 0, (out, err)
    job = json.loads(out.splitlines()[-1])
    assert job["transition_outcome"] == "STALE", job
    state = chain.inspect(key)["state"]
    assert state["pending"] is None
    assert state["next_eval_day"] == job["today"] + 1
    assert chain.s3.get_object(**obj)["Body"].read() == b"replacement"
    assert chain.s3.head_object(**obj).get("StorageClass", "STANDARD") == "STANDARD"


@pytest.mark.parametrize("chain", [20], indirect=True)
def test_k0_eval_moves_hint_to_today(chain):
    key = b"move-hint"
    obj = dict(Bucket=chain.bucket, Key="move-hint")
    chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"data")
    chain.drain_ingress()
    key_args = chain.key_args(key)

    chain.agent("eval", *key_args)
    chain.ingress.start()
    assert chain.s3.get_object(**obj)["Body"].read() == b"data"
    # Drain and stop ingress so no delayed hint write can mask a missing worker insert.
    chain.drain_ingress()

    for hint_day in schedule_days_for_key(chain.pools, chain.instance, key):
        rm_omap_key(
            chain.pools,
            chain.pools.schedule_pool,
            schedule_oid(hint_day, chain.instance, key_shard(key)),
            "move-hint",
        )
    assert schedule_days_for_key(chain.pools, chain.instance, key) == []

    (job,) = chain.agent("eval", *key_args)
    assert job["path"] == "k0"
    assert job["hint_moved"] is True
    assert has_schedule_key(chain.pools, job["today"], chain.instance, key)


def test_crash_after_cas_commit_recovers_and_deletes_old_entry(chain, agent_testhooks_bin):
    key = b"commit-crash"
    obj = dict(Bucket=chain.bucket, Key="commit-crash")
    chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"data")
    for _ in range(3):
        assert chain.s3.get_object(**obj)["Body"].read() == b"data"
    # Drain and stop ingress so no delayed hint write remains outstanding when clearing hints.
    chain.drain_ingress()
    assert chain.counter(key) == 4
    chain.agent("eval", *chain.key_args(key))
    before = chain.inspect(key)["state"]
    assert before["generation"] == 1 and before["next_eval_day"] >= 0
    assert has_schedule_key(chain.pools, before["next_eval_day"], chain.instance, key)
    eval_day = before["last_eval_day"]
    # Manual eval leaves the initial PUT/GET hint behind; remove it while ingress is stopped.
    rm_omap_key(
        chain.pools,
        chain.pools.schedule_pool,
        schedule_oid(eval_day, chain.instance, key_shard(key)),
        "commit-crash",
    )
    assert not has_schedule_key(chain.pools, eval_day, chain.instance, key)

    # Advance to the next day so the recovery job schedules a different next_eval_day.
    chain.ingress.start()
    wait_until(
        lambda: chain.today >= eval_day + 1,
        timeout=chain.pools.day_seconds + 2,
        interval=0.1,
        description="next day after initial eval",
    )
    day = chain.today
    assert chain.s3.get_object(**obj)["Body"].read() == b"data"
    chain.drain_ingress()
    assert chain.counter(key) == 5
    assert has_schedule_key(chain.pools, day, chain.instance, key)
    chain.wait_closed(day)

    env = dict(os.environ, RGW_TIERING_AGENT_TEST_HOOK="after_cas_commit:exit")
    crashed = subprocess.run(
        [str(agent_testhooks_bin), "once", "--config", str(chain.config)],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert crashed.returncode == 86, (crashed.stdout, crashed.stderr)

    # Between crash and recovery: state advanced and old schedule entry is still present.
    mid = chain.inspect(key)["state"]
    assert mid["generation"] == before["generation"] + 1
    next_eval = mid["next_eval_day"]
    assert next_eval >= 0
    assert has_schedule_key(chain.pools, day, chain.instance, key)
    assert not has_schedule_key(chain.pools, next_eval, chain.instance, key)

    events = chain.agent("once")
    (job,) = [ev for ev in events if ev.get("event") == "job" and ev.get("key_hex") == key.hex()]
    assert job["path"] == "k0"
    assert has_schedule_key(chain.pools, next_eval, chain.instance, key)
    assert not has_schedule_key(chain.pools, day, chain.instance, key)
