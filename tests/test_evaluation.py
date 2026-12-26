# SPDX-License-Identifier: LGPL-2.1-or-later
"""Day boundaries, schedule repair and storage class changes through the live chain."""

import pytest
from daemon import wait_until


def committed_job(chain, key, *args):
    # A sentinel PUT may also have scheduled a job in this scan.
    *jobs, summary = chain.agent("once", *args)
    assert summary["committed"] == len(jobs)
    (job,) = [j for j in jobs if j["key_hex"] == key.hex()]
    return job


def closed_pass(chain, day, key=b"data"):
    chain.wait_closed(day)
    job = committed_job(chain, key)
    assert job["day"] == day and job["entry_deleted"]
    return job


def assert_transition(chain, obj, job, target):
    assert job["path"] == "transition"
    assert job["transition_outcome"] == "COMPLETED"
    assert job["target"] == target
    assert chain.s3.head_object(**obj).get("StorageClass", "STANDARD") == target


@pytest.mark.slow
@pytest.mark.parametrize("change", ["read", "overwrite"])
def test_cooling_and_reactivation(chain, change):
    obj = {"Bucket": chain.bucket, "Key": "data"}
    day = chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"original")
    for _ in range(3):
        assert chain.s3.get_object(**obj)["Body"].read() == b"original"
    chain.wait_count(b"data", 4)
    assert chain.today == day
    closed_pass(chain, day)
    view = chain.inspect(b"data")
    hot = view["state"]
    assert hot["generation"] == 1 and hot["last_cnt"] == 4
    assert hot["score"] == 2
    due = hot["last_eval_day"] + 2
    assert hot["next_eval_day"] == due
    assert view["schedule_days"] == [due]

    cold_job = closed_pass(chain, due)
    assert_transition(chain, obj, cold_job, "COLD")
    chain.drain_ingress()
    assert chain.counter(b"data") == 4
    chain.ingress.start()
    cold = chain.inspect(b"data")["state"]
    assert cold["generation"] == hot["generation"] + 2
    assert cold["pending"] is None
    days = cold["last_eval_day"] - hot["last_eval_day"]
    assert cold["score"] == pytest.approx(hot["score"] * 0.5**days)

    day = chain.fresh_day()
    if change == "read":
        for _ in range(4):
            assert chain.s3.get_object(**obj)["Body"].read() == b"original"
        total = cold["last_cnt"] + 4
    else:
        chain.s3.put_object(**obj, Body=b"replacement")
        assert chain.s3.head_object(**obj).get("StorageClass", "STANDARD") == "STANDARD"
        total = cold["last_cnt"] + 1
    chain.drain_ingress()
    assert chain.counter(b"data") == total
    assert chain.today == day
    job = closed_pass(chain, day)
    if change == "read":
        chain.ingress.start()
        assert_transition(chain, obj, job, "STANDARD")
        chain.drain_ingress()
    after = chain.inspect(b"data")
    assert after["state"]["generation"] > cold["generation"]
    assert after["state"]["last_cnt"] == after["tot"] == total


def test_reconcile_restores_lost_hint_without_changing_counter(chain):
    obj = {"Bucket": chain.bucket, "Key": "lost"}
    day = chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"data")
    assert chain.s3.get_object(**obj)["Body"].read() == b"data"
    chain.wait_count(b"lost", 2)
    wait_until(
        lambda: chain.inspect(b"lost")["schedule_days"] == [day],
        timeout=4,
        description="initial hint",
    )
    before = chain.inspect(b"lost")
    pools = chain.pools
    oid = f"{day}..{chain.instance}.0.{before['shard']}"
    pools.rados("-p", pools.schedule_pool, "-N", pools.namespace, "rmomapkey", oid, "lost")
    assert chain.inspect(b"lost")["schedule_days"] == []
    events = chain.agent("reconcile")
    restored = chain.inspect(b"lost")
    assert restored["schedule_days"] == [day]
    assert restored["tot"] == before["tot"] == 2
    hint, summary = events
    assert hint["event"] == "reconcile_hint" and hint["inserted"]
    assert hint["key_hex"] == b"lost".hex() and hint["day"] == day
    assert summary["hints"] == 1
    closed_pass(chain, day, b"lost")
    after = chain.inspect(b"lost")
    assert after["state"]["last_cnt"] == after["tot"] == 2


def test_mode_switch_keeps_previous_namespace_unchanged(chain):
    pools = chain.pools
    old = pools.namespace
    seconds = pools.day_seconds
    names = (pools.state_pool, pools.schedule_pool, pools.counter_pool, pools.control_pool)
    assert chain.agent("mode", "get") == [
        {"event": "mode", "day_seconds": seconds, "namespace": old}
    ]
    obj = {"Bucket": chain.bucket, "Key": "data"}
    chain.s3.put_object(**obj, Body=b"data")
    chain.wait_count(b"data", 1)

    def snapshot(namespace):
        return {
            (pool, oid): pools.get_omap_bytes(pool, oid, namespace)
            for pool in names
            for oid in pools.list_objects(pool, namespace)
        }

    def switch(duration):
        chain.agent("mode", "set", "--day-seconds", str(duration))
        pools.day_seconds = duration
        chain.ingress.start()

    chain.drain_ingress()
    assert not snapshot(pools.base_namespace)
    original = snapshot(old)
    assert original and not snapshot(pools.base_namespace + "-d86400")
    switch(86400)
    assert chain.s3.get_object(**obj)["Body"].read() == b"data"
    chain.wait_count(b"data", 1)
    chain.drain_ingress()
    assert chain.inspect(b"data")["tot"] == 1
    assert snapshot(old) == original
    switch(seconds)
    assert chain.inspect(b"data")["tot"] == 1


@pytest.mark.slow
def test_recreated_object_uses_only_accesses_after_tombstone(chain):
    obj = {"Bucket": chain.bucket, "Key": "recreated"}
    key = b"recreated"
    chain.s3.put_object(**obj, Body=b"original")
    chain.wait_count(key, 1)
    (live,) = chain.agent("eval", *chain.key_args(key))
    assert live["result"] == "committed"
    chain.wait_closed(live["today"])
    chain.s3.delete_object(**obj)
    chain.drain_ingress()
    chain.agent("eval", *chain.key_args(key))
    tomb = chain.inspect(key)
    assert tomb["state"]["deleted"]
    assert tomb["state"]["last_cnt"] == tomb["tot"] == 1

    chain.ingress.start()
    day = chain.fresh_day()
    chain.s3.put_object(**obj, Body=b"replacement")
    assert chain.s3.get_object(**obj)["Body"].read() == b"replacement"
    chain.wait_count(key, 3)
    chain.wait_closed(day)
    # Manual eval leaves the initial PUT hint behind. Score the new day explicitly
    # so that lag from that older hint cannot decay the replacement's first score.
    job = committed_job(chain, key, "--day", str(day))
    assert job["revived"]
    assert job["delta"] == 2 and job["score_after"] == 1
    state = chain.inspect(key)["state"]
    assert not state["deleted"] and state["last_cnt"] == 3 and state["score"] == 1
