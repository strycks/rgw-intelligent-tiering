# SPDX-License-Identifier: LGPL-2.1-or-later
"""Background empty-OID reaping rate limit and static multi-agent sharding."""

from concurrent.futures import ThreadPoolExecutor
import time
import uuid

import pytest

from agent_support import (
    AgentProc,
    find_keys_by_parity,
    key_shard,
    parse_iso_ms,
    schedule_oid,
    write_config,
)
from daemon import wait_until
from sender_support import TARGET


def _create_empty_schedule_oids(pools, day: int, bucket_name: str, count: int) -> None:
    def create_one(i: int) -> None:
        oid = schedule_oid(day, bucket_name, i)
        pools.set_omap(pools.schedule_pool, oid, "tmp", "1")
        pools.rados("-p", pools.schedule_pool, "-N", pools.namespace, "rmomapkey", oid, "tmp")

    with ThreadPoolExecutor(max_workers=12) as executor:
        list(executor.map(create_one, range(count)))


def test_reaper_rate_limits_empty_oids_without_blocking_dispatch(chain, tmp_path):
    empty_count = 300
    rate = 20
    empty_bucket = f"empty-{uuid.uuid4().hex[:8]}"
    key_a = b"live-item"

    day = chain.fresh_day()
    chain.s3.put_object(Bucket=chain.bucket, Key="live-item", Body=b"data")
    assert chain.s3.get_object(Bucket=chain.bucket, Key="live-item")["Body"].read() == b"data"
    chain.wait_count(key_a, 2)

    _create_empty_schedule_oids(chain.pools, day - 1, empty_bucket, empty_count)
    prefix = f"{day - 1}..{empty_bucket}."

    def remaining_seeded() -> int:
        return sum(
            1
            for oid in chain.pools.list_objects(chain.pools.schedule_pool)
            if oid.startswith(prefix)
        )

    assert remaining_seeded() == empty_count
    chain.wait_closed(day)

    cfg_path = write_config(
        chain.config,
        tmp_path / "reap.json",
        scheduler_tick_ms=500,
        metrics_interval_ms=500,
        scheduler_scan_concurrency=8,
        schedule_reap_workers=2,
        schedule_reap_ops_per_sec=rate,
        schedule_reap_queue_capacity=1024,
        dispatch_rate_per_sec=0,
    )
    t_start_ms = int(time.time() * 1000)
    agent = AgentProc(chain.agent_bin, cfg_path, tmp_path, name="reap-agent")
    try:
        agent.start()
        committed_a = agent.wait_event(
            lambda ev: ev.get("event") == "job"
            and ev.get("key_hex") == key_a.hex()
            and ev.get("result") == "committed",
            timeout=30,
            interval=0.05,
            description="object a committed while seeded empties remain",
        )
        # Check the pool directly so A's own OID and late metrics samples cannot hide serial reaping.
        remaining_after_a = remaining_seeded()
        assert remaining_after_a > 0, "all seeded empty OIDs were gone before object a committed"

        wait_until(
            lambda: remaining_seeded() == 0,
            timeout=45,
            interval=0.5,
            description=f"{empty_count} seeded empty schedule objects reaped",
        )
        rc = agent.stop(timeout=20)
    finally:
        agent.cleanup()

    assert rc == 0, agent.stderr_text()
    assert remaining_seeded() == 0

    t_a_ms = parse_iso_ms(committed_a["ts"])
    assert t_a_ms - t_start_ms <= 30000

    metrics = agent.metrics_events()
    for m in metrics:
        dt_sec = max(0.0, (parse_iso_ms(m["ts"]) - t_start_ms) / 1000.0)
        assert m.get("schedule_oid_removed", 0) <= rate * dt_sec + rate + 2

    last = metrics[-1]
    assert last.get("schedule_oid_removed", 0) >= empty_count
    assert last.get("schedule_reap_queue_full", 0) == 0
    assert last.get("schedule_reap_errors", 0) == 0


@pytest.mark.parametrize("chain", [20], indirect=True)
def test_two_sharded_agents_split_work_with_no_overlap(chain, daemon_factory, tmp_path):
    even_names = find_keys_by_parity("shard-even", 0, 6)
    odd_names = find_keys_by_parity("shard-odd", 1, 6)
    all_names = even_names + odd_names
    all_hex = {name.encode().hex() for name in all_names}

    day = chain.fresh_day()
    for name in all_names:
        chain.s3.put_object(Bucket=chain.bucket, Key=name, Body=b"data")
        assert chain.s3.get_object(Bucket=chain.bucket, Key=name)["Body"].read() == b"data"
    for name in all_names:
        chain.wait_count(name.encode(), 2)
    chain.wait_closed(day)

    daemon2 = daemon_factory(allowed_placement_ids=[TARGET])
    cfg0 = write_config(
        chain.config,
        tmp_path / "agent0.json",
        scheduler_tick_ms=500,
        metrics_interval_ms=500,
        dispatch_rate_per_sec=0,
        agent_shard_count=2,
        agent_shard_index=0,
    )
    cfg1 = write_config(
        chain.config,
        tmp_path / "agent1.json",
        scheduler_tick_ms=500,
        metrics_interval_ms=500,
        dispatch_rate_per_sec=0,
        agent_shard_count=2,
        agent_shard_index=1,
        transition_socket=str(daemon2.socket_path),
    )

    agent0 = AgentProc(chain.agent_bin, cfg0, tmp_path, name="agent0")
    agent1 = AgentProc(chain.agent_bin, cfg1, tmp_path, name="agent1")
    try:
        agent0.start()
        agent1.start()
        wait_until(
            lambda: {
                ev["key_hex"]
                for agent in (agent0, agent1)
                for ev in agent.job_events()
                if ev.get("result") == "committed" and ev.get("key_hex") in all_hex
            }
            == all_hex,
            timeout=45,
            interval=0.2,
            description="all 12 sharded objects committed",
        )
        rc0 = agent0.stop(timeout=20)
        rc1 = agent1.stop(timeout=20)
    finally:
        agent0.cleanup()
        agent1.cleanup()

    assert rc0 == 0, agent0.stderr_text()
    assert rc1 == 0, agent1.stderr_text()

    jobs0 = agent0.job_events()
    jobs1 = agent1.job_events()
    assert jobs0 and jobs1
    for owner, jobs in ((0, jobs0), (1, jobs1)):
        for j in jobs:
            assert type(j["shard"]) is int
            expected_shard = key_shard(bytes.fromhex(j["key_hex"]))
            assert j["shard"] == expected_shard
            assert expected_shard % 2 == owner

    def identity(ev: dict) -> tuple:
        return (
            ev.get("tenant"),
            ev.get("bucket_instance"),
            ev.get("shard_version"),
            key_shard(bytes.fromhex(ev["key_hex"])),
            ev.get("key_hex"),
        )

    ids0_list = [identity(j) for j in jobs0 if j.get("result") == "committed"]
    ids1_list = [identity(j) for j in jobs1 if j.get("result") == "committed"]
    assert len(ids0_list) == len(set(ids0_list))
    assert len(ids1_list) == len(set(ids1_list))
    assert set(ids0_list).isdisjoint(set(ids1_list))
    assert agent0.metrics_events()[-1].get("schedule_oid_foreign", 0) >= 1
    assert agent1.metrics_events()[-1].get("schedule_oid_foreign", 0) >= 1
