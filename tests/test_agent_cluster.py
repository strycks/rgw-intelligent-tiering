# SPDX-License-Identifier: LGPL-2.1-or-later
"""Run the agent against isolated pools and the local transition daemon."""

from concurrent.futures import ThreadPoolExecutor
import json
import os
import re
import signal
import socket
import subprocess
import time

import pytest

from test_agent_cli import agent_bin, base_config, check, startup_error
from test_ingress import ingress_pools


@pytest.fixture
def agent_config(cluster, ingress_pools, tmp_path):
    pools = ingress_pools
    ids = tmp_path / "ids"
    ids.write_text("1\n2\n")
    config = base_config()
    config.update(
        ceph_conf=str(pools.conf),
        keyring_path=str(cluster.keyring),
        ceph_identity="client.admin",
        base_namespace=pools.base_namespace,
        state_pool=pools.state_pool,
        control_pool=pools.control_pool,
        counter_pool=pools.counter_pool,
        schedule_pool=pools.schedule_pool,
        ingress_ids_file=str(ids),
        close_grace_ms=1000,
        scheduler_tick_ms=200,
        schedule_reap_queue_capacity=64,
    )
    path = tmp_path / "agent.json"
    path.write_text(json.dumps(config))
    return path


def invoke(binary, path, *args, compare=False):
    def run(program):
        result = subprocess.run(
            [program, *args, "--config", path], capture_output=True, text=True, timeout=30
        )
        assert result.returncode == 0, (result.stdout, result.stderr)
        return result.stdout

    out = run(binary)
    if compare and (reference := os.environ.get("GO_AGENT_BIN")):
        expected = run(reference)
        if args[0] == "reconcile":
            # Only the wall clock differs between consecutive hint logs.
            stamp = r'^\{"ts":"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d{1,9})?Z",'
            assert re.sub(stamp, "{", out, flags=re.M) == re.sub(stamp, "{", expected, flags=re.M)
        else:
            assert out == expected
    return [json.loads(line) for line in out.splitlines()]


def test_mode_and_startup_order(agent_bin, ingress_pools, agent_config):
    path = agent_config
    pools = ingress_pools
    cfg = json.loads(path.read_text())
    minimal = {
        k: cfg[k]
        for k in ("ceph_conf", "keyring_path", "ceph_identity", "base_namespace", "state_pool")
    }
    path.write_text(json.dumps(dict(minimal, policy={"ewma_alpha": -1})))
    assert invoke(agent_bin, path, "mode", "set", "--day-seconds", "1") == [
        dict(
            event="mode_set",
            day_seconds=1,
            namespace=pools.base_namespace + "-d1",
            note="restart all ingress and agent processes",
        )
    ]
    path.write_text(json.dumps(minimal))
    assert invoke(agent_bin, path, "mode", "get", compare=True) == [
        dict(event="mode", day_seconds=1, namespace=pools.base_namespace + "-d1")
    ]
    path.write_text(json.dumps(cfg))
    (path.parent / "ids").write_text("1\n1\n")
    check(
        agent_bin,
        ["once", "--config", path],
        2,
        startup_error("close_grace_ms (1000) must be < ds*1000 (1000)", "validate_ds"),
    )
    invoke(agent_bin, path, "mode", "set", "--day-seconds", "86400")
    check(
        agent_bin,
        ["run", "--config", path],
        2,
        '{"error":"ingress IDs error: duplicate ingress ID 1 at line 2",'
        '"event":"startup_error","step":"read_ingress_ids"}\n',
    )

    def check_ids_error(message):
        line = dict(
            error="ingress IDs error: " + message, event="startup_error", step="read_ingress_ids"
        )
        check(agent_bin, ["once", "--config", path], 2, json.dumps(line, separators=(",", ":")) + "\n")

    path.write_text(json.dumps(dict(cfg, ingress_ids_file=str(path.parent))))
    check_ids_error(f"scanner error: read {path.parent}: is a directory")
    path.write_text(json.dumps(cfg))
    ids = path.parent / "ids"
    ids.write_text("1\n")
    ids.chmod(0)
    try:
        # Privileged test processes can still open a file with no permission bits.
        if not os.access(ids, os.R_OK):
            check_ids_error(f"cannot open ingress IDs file: open {ids}: permission denied")
    finally:
        ids.chmod(0o600)
    check(
        agent_bin,
        ["inspect", "--config", path, "--bucket-instance", "missing", "--key-hex", "61"],
        1,
        '{"event":"inspect_error","step":"read_control","error":"rados object not found"}\n',
    )
    missing = pools.schedule_pool + "-absent"
    path.write_text(json.dumps(dict(cfg, schedule_pool=missing)))
    check(
        agent_bin,
        ["once", "--config", path],
        1,
        json.dumps(
            {
                "error": f'open schedule pool "{missing}": rados: ret=-2, No such file or directory',
                "event": "startup_error",
                "step": "open_stores",
            },
            separators=(",", ":"),
        )
        + "\n",
    )
    path.write_text(json.dumps(cfg))
    pools.set_omap(pools.state_pool, "tiering.mode", "day_seconds", "bad", namespace="")
    for cmd in (["mode", "get"], ["reconcile"]):
        check(
            agent_bin,
            [*cmd, "--config", path],
            2,
            '{"error":"tiering.mode object or day_seconds key is corrupt",'
            '"event":"startup_error","step":"read_mode"}\n',
        )


@pytest.fixture
def prepared(agent_config, ingress_pools, bucket_factory, s3, daemon_factory):
    daemon = daemon_factory(pause_hooks=True)
    config = json.loads(agent_config.read_text())
    config["transition_socket"] = str(daemon.socket_path)
    agent_config.write_text(json.dumps(config))
    bucket, instance = bucket_factory()
    pools = ingress_pools
    pools.set_bucket_control(
        tenant="", bucket_instance=instance, bucket_name=bucket, num_shards=1, target_num_shards=1
    )
    s3.put_object(Bucket=bucket, Key="key", Body=b"data" * 4096, StorageClass="COLD")
    pools.set_omap(pools.counter_pool, f".{instance}.0.1.0", "key", "4")
    return daemon, bucket, instance


def test_inspect_once_eval_and_reconcile(agent_bin, agent_config, prepared, ingress_pools, s3):
    daemon, bucket, instance = prepared
    pools = ingress_pools
    key = ["--bucket-instance", instance, "--key-hex", "6B6579"]

    def inspect():
        (line,) = invoke(agent_bin, agent_config, "inspect", *key, compare=True)
        return line

    before = inspect()
    today = before["today"]
    assert before["state"] is None and before["tot"] == 4 and before["schedule_days"] == []
    assert invoke(agent_bin, agent_config, "reconcile", "--dry-run", compare=True)[-1]["hints"] == 1
    assert inspect() == before
    assert invoke(agent_bin, agent_config, "reconcile")[-1]["hints"] == 1
    assert inspect()["schedule_days"] == [today]
    assert (
        invoke(agent_bin, agent_config, "once", "--include-open-day", "--day", "-1")[-1]["jobs"]
        == 0
    )
    daemon.hooks.arm("pretransition")
    with ThreadPoolExecutor(max_workers=1) as executor:
        future = executor.submit(
            invoke, agent_bin, agent_config, "once", "--include-open-day", "--day", str(today)
        )
        try:
            daemon.hooks.wait_reached("pretransition")
            claimed = inspect()["state"]
            assert claimed["generation"] == 1
            assert claimed["pending"]["target"] == "STANDARD"
            assert claimed["pending"]["lease_until_unix_ms"] > 0
            assert re.fullmatch("[a-f0-9]{16}", claimed["pending"]["job_id"])
        finally:
            daemon.hooks.release("pretransition")
        job, summary = future.result()
    assert job["target"] == "STANDARD" and job["result"] == "committed"
    assert summary == dict(
        event="once_summary", jobs=1, committed=1, conflict=0, deferred=0, dropped=0
    )
    assert s3.head_object(Bucket=bucket, Key="key").get("StorageClass", "STANDARD") == "STANDARD"
    after = inspect()
    assert after["state"] == dict(
        generation=2,
        score=2,
        last_eval_day=today,
        next_eval_day=today + 2,
        last_cnt=4,
        deleted=False,
        pending=None,
    )
    assert after["schedule_days"] == [today, today + 2]
    assert invoke(agent_bin, agent_config, "reconcile", "--dry-run", compare=True)[-1]["hints"] == 0

    s3.put_object(Bucket=bucket, Key="other", Body=b"another object")
    pools.set_omap(pools.counter_pool, f".{instance}.0.2.0", "other", "4")
    key[-1] = b"other".hex()
    (job,) = invoke(agent_bin, agent_config, "eval", *key)
    assert job["day"] == -1 and job["result"] == "committed"
    assert job["path"] == "recalc"
    assert job["target"] == ""
    assert job["score_after"] == 2
    assert inspect()["state"]["generation"] == 1
    assert inspect()["schedule_days"] == [today + 2]
    pools.set_omap(pools.state_pool, f".{instance}.0.0", "bad", "truncated")
    check(
        agent_bin,
        [
            "inspect",
            "--config",
            agent_config,
            "--bucket-instance",
            instance,
            "--key-hex",
            b"bad".hex(),
        ],
        1,
        '{"event":"inspect_error","step":"read_state","error":"corrupt tiering_state v1 payload"}\n',
    )


@pytest.mark.parametrize("cmd,sig,code", [("run", signal.SIGTERM, 0), ("once", signal.SIGINT, 1)])
def test_stop_during_discovery(agent_bin, agent_config, prepared, ingress_pools, cmd, sig, code):
    daemon, _, instance = prepared
    pools = ingress_pools
    day = int(time.time()) // pools.day_seconds - 2
    pools.set_omap(pools.schedule_pool, f"{day}..{instance}.0.0", "key", "")
    daemon.hooks.arm("discover")
    with subprocess.Popen(
        [agent_bin, cmd, "--config", agent_config],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    ) as proc:
        try:
            daemon.hooks.wait_reached("discover")
            proc.send_signal(sig)
            proc.send_signal(signal.SIGTERM)
            daemon.hooks.release("discover")
            out, err = proc.communicate(timeout=20)
        finally:
            daemon.hooks.release("discover")
            if proc.poll() is None:
                proc.kill()
    assert proc.returncode == code, (out, err)
    events = [json.loads(line) for line in out.splitlines()]
    if cmd == "run":
        assert events[0]["event"] == "startup"
        assert events[-2]["event"] == "metrics" and events[-2]["jobs_done"] == 1
        assert events[-1] == {"event": "shutdown"}
    else:
        assert events[-1]["event"] == "once_summary" and events[-1]["jobs"] == 1


@pytest.mark.parametrize("cmd", ["run", "once", "mode get"])
def test_signal_while_monitor_is_silent(agent_bin, tmp_path, cmd):
    # Accept a connection without replying, so the signal lands during connect.
    with socket.socket() as monitor:
        monitor.bind(("127.0.0.1", 0))
        monitor.listen()
        monitor.settimeout(10)
        conf = tmp_path / "monitor.conf"
        conf.write_text(
            f"[global]\nmon host = 127.0.0.1:{monitor.getsockname()[1]}\nauth supported = none\n"
        )
        path = tmp_path / "config"
        path.write_text(
            json.dumps(dict(base_config(), ceph_conf=str(conf), rados_mon_op_timeout_seconds=30))
        )
        with subprocess.Popen([agent_bin, *cmd.split(), "--config", path]) as proc:
            try:
                conn, _ = monitor.accept()
                with conn:
                    proc.terminate()
                    assert proc.wait(timeout=3) == -signal.SIGTERM
            finally:
                if proc.poll() is None:
                    proc.kill()


def test_silent_monitor_times_out(agent_bin, tmp_path):
    with socket.socket() as monitor:
        monitor.bind(("127.0.0.1", 0))
        monitor.listen()
        conf = tmp_path / "monitor.conf"
        conf.write_text(
            f"[global]\nmon host = 127.0.0.1:{monitor.getsockname()[1]}\n"
            "auth supported = none\nclient mount timeout = 2\n"
        )
        path = tmp_path / "config"
        path.write_text(
            json.dumps(dict(base_config(), ceph_conf=str(conf), rados_mon_op_timeout_seconds=2))
        )
        args = ["mode", "get", "--config", path]
        result = subprocess.run([agent_bin, *args], capture_output=True, timeout=12)
        assert result.returncode == 1, result
        assert json.loads(result.stdout)["step"] == "rados_connect"
        if reference := os.environ.get("GO_AGENT_BIN"):
            expected = subprocess.run([reference, *args], capture_output=True, timeout=12)
            assert (result.returncode, result.stdout) == (expected.returncode, expected.stdout)
