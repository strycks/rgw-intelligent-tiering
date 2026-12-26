# SPDX-License-Identifier: LGPL-2.1-or-later
"""Deletion, revival, collection and recovery with real S3 objects and RADOS pools."""

import os
import subprocess
from dataclasses import replace

import pytest
from binaries import binary
from cluster import assert_s3_absent
from pools import BOOTSTRAP_NUM_SHARDS, djb32
from sender_support import bucket

pytestmark = pytest.mark.slow


def put_and_read(chain, name, versioned=False):
    obj = {"Bucket": chain.bucket, "Key": name}
    put = chain.s3.put_object(**obj, Body=b"content")
    key = name.encode()
    if versioned:
        version = put["VersionId"]
        assert version and version != "null"
        key += b"\xff" + version.encode()
        obj["VersionId"] = version
    assert chain.s3.get_object(**obj)["Body"].read() == b"content"
    return obj, key


def state_bytes(chain, key):
    oid = f".{chain.instance}.0.{djb32(key) % BOOTSTRAP_NUM_SHARDS}"
    return chain.pools.get_omap_bytes(chain.pools.state_pool, oid).get(key)


def tombstone(chain, versioned=False):
    if versioned:
        chain.s3.put_bucket_versioning(
            Bucket=chain.bucket, VersioningConfiguration={"Status": "Enabled"}
        )
    chain.fresh_day()
    obj, key = put_and_read(chain, "item", versioned)
    chain.wait_count(key, 2)
    chain.agent("eval", *chain.key_args(key))
    live = chain.inspect(key)["state"]
    assert not live["deleted"] and live["last_cnt"] == 2

    # A second evaluation on the same day takes the k0 path without checking S3.
    chain.wait_closed(live["last_eval_day"])
    chain.s3.delete_object(**obj)
    assert_s3_absent(chain.s3, chain.bucket, "item", version_id=obj.get("VersionId"))
    chain.drain_ingress()
    (job,) = chain.agent("eval", *chain.key_args(key))
    assert job["path"] == "tombstone" and job["result"] == "committed"
    view = chain.inspect(key)
    state = view["state"]
    assert state["deleted"] and state["last_eval_day"] > live["last_eval_day"]
    assert state["next_eval_day"] == state["last_eval_day"] + 1
    assert state["next_eval_day"] in view["schedule_days"]
    assert chain.counter(key) == state["last_cnt"] == 2
    chain.ingress.start()
    return key, state


def once(chain, key):
    events = chain.agent("once")
    assert events[-1]["event"] == "once_summary"
    jobs = [e for e in events if e["event"] == "job" and e["key_hex"] == key.hex()]
    assert all(job["result"] == "committed" for job in jobs), events
    return jobs


def drain(chain, key, due):
    # In-flight deduplication ignores the day. A PUT hint can suppress a later
    # entry for this key during one scan, so retain the jobs from every pass.
    jobs = []
    for _ in range(4):
        jobs.extend(once(chain, key))
        remaining = [day for day in chain.inspect(key)["schedule_days"] if day <= due]
        if not remaining:
            return jobs
    pytest.fail(f"closed schedule entries remain on {remaining}: {jobs}")


def crash_after_counters(chain, key, state):
    program = binary("AGENT_TESTHOOKS_BIN", "agent", "rgw-tiering-agent")
    env = dict(
        os.environ,
        RGW_TIERING_AGENT_TEST_HOOK="gc_after_counters:exit",
        RGW_TIERING_AGENT_TEST_HOOK_KEY_HEX=key.hex(),
    )
    before = state_bytes(chain, key)
    proc = subprocess.run(
        [program, "once", "--config", chain.config],
        env=env,
        capture_output=True,
        check=False,
        timeout=20,
    )
    if proc.returncode == 0:
        pytest.fail(
            f"{program} completed GC without triggering the fault hook. "
            "Build rgw-tiering-agent with -DTIERING_FAULT_HOOKS=ON and set AGENT_TESTHOOKS_BIN."
        )
    assert proc.returncode == 86, (proc.stdout, proc.stderr)
    assert chain.counter(key) is None
    assert state_bytes(chain, key) == before
    view = chain.inspect(key)
    assert view["state"] == state
    assert state["next_eval_day"] in view["schedule_days"]


@pytest.mark.parametrize("scenario", ["recreate", "version", "crash"])
def test_collects_only_once_across_closed_days(chain, scenario):
    key, state = tombstone(chain, versioned=scenario == "version")
    due = state["next_eval_day"]
    chain.wait_closed(due)
    crash = scenario == "crash"
    if crash:
        crash_after_counters(chain, key, state)
    jobs = drain(chain, key, due)
    first = jobs[0]
    assert first["path"] == "gc"
    assert first["state_deleted"] and first["entry_deleted"]
    assert first["counters_deleted"] == (0 if crash else 1)
    assert first["discover_outcome"] == ("NOT_FOUND" if crash else "")
    assert all(job["path"] == "no_data" for job in jobs[1:])
    assert state_bytes(chain, key) is None
    assert chain.counter(key) is None

    if scenario == "recreate":
        day = chain.fresh_day()
        put_and_read(chain, "item")
        chain.wait_count(key, 2)
        assert chain.today == day
        chain.wait_closed(day)
        once(chain, key)
        view = chain.inspect(key)
        assert view["tot"] == view["state"]["last_cnt"] == 2
        assert view["state"]["generation"] == 1 and not view["state"]["deleted"]


# Leave room for the sentinel flush, restart and replacement in the tombstone day.
@pytest.mark.parametrize("chain", [18], indirect=True)
def test_new_access_revives_before_collection(chain):
    key, state = tombstone(chain)
    put_and_read(chain, "item")
    chain.wait_count(key, 4)
    day = state["last_eval_day"]
    assert chain.today == day
    chain.wait_closed(day)
    jobs = once(chain, key)
    assert jobs[0]["revived"] and sum(job["revived"] for job in jobs) == 1
    assert not chain.inspect(key)["state"]["deleted"]
    due = state["next_eval_day"]
    chain.wait_closed(due)
    assert all(job["path"] != "gc" for job in drain(chain, key, due))
    assert state_bytes(chain, key)
    assert not chain.inspect(key)["state"]["deleted"]
    assert chain.counter(key) == 4


@pytest.fixture
def neighbor(cluster, chain):
    with bucket(cluster, chain.s3) as (name, instance):
        yield replace(chain, bucket=name, instance=instance)


def seed_live_object(chain, name):
    _, key = put_and_read(chain, name)
    chain.wait_count(key, 2)
    chain.agent("eval", *chain.key_args(key))
    state = chain.inspect(key)["state"]
    assert not state["deleted"] and state["last_cnt"] == 2
    return state


def test_bucket_purge_waits_for_next_day_and_retains_control(chain, cluster, neighbor):
    pools = chain.pools
    oid = "." + chain.instance
    data = (pools.state_pool, pools.counter_pool, pools.schedule_pool)

    def purges():
        return [e for e in chain.agent("reconcile") if e["event"] == "reconcile_purge"]

    chain.fresh_day()
    seed_live_object(neighbor, "first")
    first = seed_live_object(chain, "first")
    second = seed_live_object(chain, "second")
    chain.wait_closed(max(first["last_eval_day"], second["last_eval_day"]))
    for name in ("first", "second"):
        chain.s3.delete_object(Bucket=chain.bucket, Key=name)
    chain.s3.delete_bucket(Bucket=chain.bucket)
    start = chain.today
    (job,) = chain.agent("eval", *chain.key_args(b"first"))
    assert job["path"] == "bucket_deleted" and job["result"] == "committed"
    control = pools.get_omap(pools.control_pool, oid)
    assert control["reshard_status"] == "DELETED"
    day = int(control["deleted_day"])
    assert start <= day <= chain.today
    assert not purges()

    def snapshot():
        return {
            (pool, obj): pools.get_omap_bytes(pool, obj)
            for pool in (*data, pools.control_pool)
            for obj in pools.list_objects(pool)
        }

    with bucket(cluster, chain.s3, name=chain.bucket) as (name, instance):
        assert instance != chain.instance
        replacement = replace(chain, bucket=name, instance=instance)
        seed_live_object(replacement, "first")
        chain.wait_closed(day)
        before = snapshot()

        # Only the schedule has a day prefix. All buckets use the empty tenant.
        def belongs_to(pool, obj, bucket_id):
            suffix = obj.partition(".")[2] if pool == pools.schedule_pool else obj
            return suffix == "." + bucket_id or suffix.startswith(f".{bucket_id}.")

        expected = {}
        for live in (neighbor, replacement):
            for pool in (*data, pools.control_pool):
                entries = {
                    (p, obj): values
                    for (p, obj), values in before.items()
                    if p == pool and belongs_to(p, obj, live.instance)
                }
                assert entries and all(entries.values())
                expected.update(entries)

        counts = [
            sum(p == pool and belongs_to(p, obj, chain.instance) for p, obj in before)
            for pool in data
        ]
        assert all(counts)
        assert len(before) == len(expected) + sum(counts) + 1
        assert before[pools.control_pool, oid][b"reshard_status"] == b"DELETED"
        (purge,) = purges()
        assert purge["bucket_instance"] == chain.instance
        assert purge["purged"] and purge["errors"] == 0
        after = snapshot()
        final = after.pop((pools.control_pool, oid))
        assert after == expected
        assert final[b"reshard_status"] == b"PURGED" and int(final[b"deleted_day"]) == day
        assert [purge["state_oids"], purge["counter_oids"], purge["schedule_oids"]] == counts
        assert purge["removed"] == sum(counts)
        assert not purges()
