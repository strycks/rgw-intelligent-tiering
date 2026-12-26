# SPDX-License-Identifier: LGPL-2.1-or-later
"""Settle and resettle polling loop with injected clock, sleep, and stop event."""

from __future__ import annotations

import json
import math
import threading
import time
from collections.abc import Callable
from dataclasses import dataclass, field
from datetime import UTC, datetime, timedelta
from pathlib import Path
from typing import Protocol

from .config import EXIT_CONDITION, Config
from .io_util import format_rfc3339_utc
from .phases import Recorder
from .warp import Boto3S3Lister, S3Lister

Clock = Callable[[], datetime]
MonotonicClock = Callable[[], float]
SleepFn = Callable[[float], bool]


def _utc_now() -> datetime:
    return datetime.now(UTC)


class WaitConditionError(RuntimeError):
    """Exit code 3 error when a wait condition ends in STALLED, TIMEOUT, or NO_PROMOTION."""

    exit_code: int = EXIT_CONDITION

    def __init__(self, status: str, message: str) -> None:
        super().__init__(message)
        self.status = status


class WaitRuntimeError(RuntimeError):
    """Exit code 1 error for invalid state, I/O failure, interruption, or count mismatch."""


@dataclass(slots=True)
class ListingSample:
    ts_start: datetime
    ts_end: datetime
    total: int
    classes: dict[str, int] = field(default_factory=dict)

    def to_dict(self) -> dict[str, object]:
        return {
            "ts_start": format_rfc3339_utc(self.ts_start),
            "ts_end": format_rfc3339_utc(self.ts_end),
            "total": self.total,
            "classes": self.classes,
        }


class ListingSampler(Protocol):
    """Minimal listing sampler interface for deterministic wait testing."""

    def sample(self) -> ListingSample: ...


class DefaultListingSampler:
    """Listing sampler backed by an S3Lister and injectable clock."""

    def __init__(self, lister: S3Lister, bucket: str, *, clock: Clock | None = None) -> None:
        self._lister = lister
        self._bucket = bucket
        self._clock: Clock = clock if clock is not None else _utc_now

    def sample(
        self,
        *,
        deadline: float | None = None,
        stop_event: threading.Event | None = None,
    ) -> ListingSample:
        ts_start = self._clock().astimezone(UTC)
        if isinstance(self._lister, Boto3S3Lister):
            objs = self._lister.list_all_objects(
                self._bucket, deadline=deadline, stop_event=stop_event
            )
        else:
            objs = self._lister.list_all_objects(self._bucket)
        ts_end = self._clock().astimezone(UTC)
        classes: dict[str, int] = {}
        for obj in objs:
            classes[obj.storage_class] = classes.get(obj.storage_class, 0) + 1
        return ListingSample(
            ts_start=ts_start,
            ts_end=ts_end,
            total=len(objs),
            classes=classes,
        )


def read_n_observed(run_dir: str | Path) -> int:
    """Read positive integer n_observed from manifest.json."""
    manifest_path = Path(run_dir) / "manifest.json"
    try:
        data = json.loads(manifest_path.read_text(encoding="utf-8"))
    except OSError as exc:
        raise WaitRuntimeError(f"failed to read manifest {manifest_path}: {exc}") from exc
    except ValueError as exc:
        raise WaitRuntimeError(f"failed to parse manifest {manifest_path}: {exc}") from exc
    if not isinstance(data, dict):
        raise WaitRuntimeError(f"failed to parse manifest {manifest_path}: expected object")
    val = data.get("n_observed")
    if type(val) is not int or val <= 0:
        raise WaitRuntimeError(f"manifest {manifest_path} missing or non-positive n_observed")
    return val


class WaitState:
    """Tracks storage class progression across listing samples."""

    def __init__(self, start_time: datetime) -> None:
        utc_start = start_time.astimezone(UTC)
        self.start_time = utc_start
        self.last_changed_time = utc_start
        self.last_classes: dict[str, int] | None = None
        self.seen_promotion = False

    def check_sample(
        self,
        sample: ListingSample,
        phase: str,
        target_class: str,
        n_observed: int,
        stall_window_s: float,
        timeout_s: float,
        now: datetime,
    ) -> tuple[str, bool, Exception | None]:
        """Evaluate sample and return (status, is_complete, error)."""
        now_utc = now.astimezone(UTC)
        if sample.total != n_observed:
            return (
                "FAILED",
                False,
                WaitRuntimeError(
                    f"listing total objects {sample.total} != expected n_observed {n_observed} "
                    "(bucket modified outside test)"
                ),
            )

        classes_changed = False
        if self.last_classes is None or self.last_classes != sample.classes:
            classes_changed = True
            self.last_classes = dict(sample.classes)
            self.last_changed_time = now_utc

        time_since_change = (now_utc - self.last_changed_time).total_seconds()
        time_since_start = (now_utc - self.start_time).total_seconds()
        target_count = sample.classes.get(target_class, 0)

        if phase == "settle":
            if target_count == n_observed:
                return "SETTLED", True, None
            if time_since_start >= timeout_s:
                return (
                    "TIMEOUT",
                    False,
                    WaitConditionError("TIMEOUT", f"wait settle TIMEOUT: exceeded {timeout_s}s"),
                )
            if not classes_changed and time_since_change >= stall_window_s:
                return (
                    "STALLED",
                    False,
                    WaitConditionError(
                        "STALLED",
                        f"wait settle STALLED: no class distribution change for "
                        f"{time_since_change}s",
                    ),
                )
            return "", False, None

        if phase == "resettle":
            if target_count < n_observed:
                self.seen_promotion = True
            if self.seen_promotion and target_count == n_observed:
                return "SETTLED", True, None
            if time_since_start >= timeout_s:
                return (
                    "TIMEOUT",
                    False,
                    WaitConditionError("TIMEOUT", f"wait resettle TIMEOUT: exceeded {timeout_s}s"),
                )
            if not self.seen_promotion and time_since_start >= stall_window_s:
                return (
                    "NO_PROMOTION",
                    False,
                    WaitConditionError(
                        "NO_PROMOTION",
                        f"wait resettle NO_PROMOTION: all listings remained at target "
                        f"for {time_since_start}s",
                    ),
                )
            if self.seen_promotion and not classes_changed and time_since_change >= stall_window_s:
                return (
                    "STALLED",
                    False,
                    WaitConditionError(
                        "STALLED",
                        f"wait resettle STALLED: no class distribution change for "
                        f"{time_since_change}s",
                    ),
                )
            return "", False, None

        return "FAILED", False, WaitRuntimeError(f"unknown wait phase: {phase}")


def _finish_phase(
    rec: Recorder, phase: str, status: str, orig_err: Exception | None
) -> Exception | None:
    try:
        rec.end_phase(phase, status)
    except OSError as end_exc:
        if status == "SETTLED" or orig_err is None:
            return WaitRuntimeError(
                f"phase {phase} reached {status} but failed to record end: {end_exc}"
            )
        if isinstance(orig_err, WaitConditionError):
            return WaitRuntimeError(
                f"wait condition {status} reached but failed to record phase end "
                f"({end_exc}): {orig_err}"
            )
        return WaitRuntimeError(f"{orig_err}; failed to record phase end: {end_exc}")
    if status == "SETTLED":
        return None
    return orig_err


def run_wait(
    cfg: Config,
    run_dir: str | Path,
    rec: Recorder,
    sampler: ListingSampler,
    phase: str,
    *,
    clock: Clock | None = None,
    sleep: SleepFn | None = None,
    stop_event: threading.Event | None = None,
    monotonic: MonotonicClock | None = None,
) -> None:
    """Poll bucket listing samples until settled, stalled, no promotion, timeout, or stopped."""
    if phase not in ("settle", "resettle"):
        raise WaitRuntimeError(f"invalid wait phase {phase!r}, must be settle or resettle")

    n_observed = read_n_observed(run_dir)
    timeout_s = float(cfg.settle_timeout_s if phase == "settle" else cfg.resettle_timeout_s)
    stall_window_s = float(cfg.stall_window_s)
    list_interval_s = float(cfg.list_interval_s)

    now_fn = clock if clock is not None else _utc_now
    stop = stop_event if stop_event is not None else threading.Event()
    wait_sleep: SleepFn = sleep if sleep is not None else (lambda secs: stop.wait(secs))

    start_time = now_fn().astimezone(UTC)
    if monotonic is not None:
        mono_fn = monotonic
    elif clock is None:
        mono_fn = time.monotonic
    else:

        def mono_fn() -> float:
            return (now_fn().astimezone(UTC) - start_time).total_seconds()

    start_mono = mono_fn()
    deadline_mono = start_mono + timeout_s

    def _elapsed_s() -> float:
        return mono_fn() - start_mono

    def _mono_now_dt() -> datetime:
        return start_time + timedelta(seconds=_elapsed_s())

    rec.start_phase(phase)

    wait_dir = Path(run_dir) / "wait" / phase
    try:
        wait_dir.mkdir(parents=True, exist_ok=True)
        listing_fh = (wait_dir / "listing.jsonl").open("a", encoding="utf-8")
    except OSError as exc:
        err = _finish_phase(rec, phase, "FAILED", WaitRuntimeError(str(exc)))
        if err is not None:
            raise err from exc
        return

    state = WaitState(start_time)

    def _timeout_err() -> Exception | None:
        return _finish_phase(
            rec,
            phase,
            "TIMEOUT",
            WaitConditionError("TIMEOUT", f"wait {phase} TIMEOUT: exceeded {timeout_s}s"),
        )

    def _process(
        sample: ListingSample | None, sample_err: Exception | None
    ) -> tuple[bool, Exception | None]:
        # 1. Record valid sample before checking stop, deadline, or termination conditions.
        if sample is not None:
            try:
                line = json.dumps(sample.to_dict(), separators=(",", ":"), ensure_ascii=False)
                listing_fh.write(line + "\n")
                listing_fh.flush()
            except OSError as exc:
                return True, _finish_phase(
                    rec, phase, "FAILED", WaitRuntimeError(f"failed to write listing sample: {exc}")
                )

        # 2. External stop signal -> INTERRUPTED (exit 1).
        if stop.is_set():
            return True, _finish_phase(rec, phase, "INTERRUPTED", WaitRuntimeError("interrupted"))

        # 3. Deadline reached -> TIMEOUT (exit 3).
        if mono_fn() >= deadline_mono:
            return True, _timeout_err()

        # 4. Sampler error -> FAILED (exit 1).
        if sample_err is not None:
            return True, _finish_phase(rec, phase, "FAILED", WaitRuntimeError(str(sample_err)))

        assert sample is not None
        # 5. State machine check using monotonic elapsed time taken after Sample returned.
        status, is_complete, check_err = state.check_sample(
            sample,
            phase,
            cfg.target_storage_class,
            n_observed,
            stall_window_s,
            timeout_s,
            _mono_now_dt(),
        )
        if is_complete:
            return True, _finish_phase(rec, phase, status, None)
        if check_err is not None:
            return True, _finish_phase(rec, phase, status, check_err)
        return False, None

    with listing_fh:
        ticker_start: float | None = None
        last_tick = 0
        while True:
            rem_s = deadline_mono - mono_fn()
            if rem_s <= 0:
                end_err = _timeout_err()
                if end_err is not None:
                    raise end_err
                return
            sample_deadline = time.monotonic() + rem_s
            sample: ListingSample | None = None
            sample_err: Exception | None = None
            try:
                if isinstance(sampler, DefaultListingSampler):
                    sample = sampler.sample(deadline=sample_deadline, stop_event=stop)
                else:
                    sample = sampler.sample()
            except Exception as exc:
                sample_err = exc
            finished, err = _process(sample, sample_err)
            if finished:
                if err is not None:
                    raise err
                return

            after_mono = mono_fn()
            if after_mono >= deadline_mono:
                end_err = _timeout_err()
                if end_err is not None:
                    raise end_err
                return

            if ticker_start is None:
                # Start fixed cadence after the first sample completes (like Go time.NewTicker).
                ticker_start = after_mono
                last_tick = 0
            else:
                now_tick = math.floor((after_mono - ticker_start) / list_interval_s)
                if now_tick > last_tick:
                    # A tick is pending: take it immediately and drop any earlier missed ticks.
                    last_tick = now_tick
                    continue

            next_tick_idx = last_tick + 1
            next_tick = ticker_start + next_tick_idx * list_interval_s
            sleep_for = min(next_tick - after_mono, deadline_mono - after_mono)
            stopped = wait_sleep(sleep_for)
            if stopped or stop.is_set():
                end_err = _finish_phase(rec, phase, "INTERRUPTED", WaitRuntimeError("interrupted"))
                if end_err is not None:
                    raise end_err
                return
            woke_mono = mono_fn()
            if woke_mono >= deadline_mono:
                end_err = _timeout_err()
                if end_err is not None:
                    raise end_err
                return
            last_tick = max(next_tick_idx, math.floor((woke_mono - ticker_start) / list_interval_s))


def default_monotonic_sleep(seconds: float) -> bool:
    """Sleep helper compatible with SleepFn when no stop event is supplied."""
    time.sleep(seconds)
    return False
