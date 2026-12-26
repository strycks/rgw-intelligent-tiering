// SPDX-License-Identifier: LGPL-2.1-or-later AND (LGPL-2.1-only OR LGPL-3.0-only)

#include "classify.h"
#include "common/errno.h"
#include "sal_lookup.h"
#define dout_subsys ceph_subsys_rgw

namespace rgw::tier::transition {

TransitionResult execute_transition(SalContext* ctx, const Request& req, int worker_id,
                                    InflightSet& inflight, std::stop_token stop) {
  const auto t0 = std::chrono::steady_clock::now();
  const std::string prefix_str = "rgw-tier-transitiond[w" + std::to_string(worker_id) + "]: ";
  DoutPrefix dpp(ctx->cct.get(), dout_subsys, prefix_str.c_str());

  LookupTrace trace;
  TransitionPhases phases;

  auto make_result = [&](Response r, std::string_view d) -> TransitionResult {
    if (phases.precheck_us == 0) {
      phases.precheck_us = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count();
    }
    return {std::move(r), d, trace, phases};
  };

  SplitKey split;
  KeyParseError kerr = split_storage_key(req.storage_key_K, &split);
  if (kerr != KeyParseError::Ok) {
    Response resp;
    resp.outcome = Outcome::InvalidRequest;
    resp.job_id = req.job_id;
    resp.message = key_parse_error_to_string(kerr);
    return make_result(std::move(resp), "pre_invalid_key");
  }

  // Validate target storage class against configured allowlist
  const auto& allowed_classes = ctx->config->allowed_storage_classes;
  if (std::find(allowed_classes.begin(), allowed_classes.end(), req.target_storage_class) ==
      allowed_classes.end()) {
    Response resp;
    resp.outcome = Outcome::InvalidRequest;
    resp.job_id = req.job_id;
    resp.message =
        "target storage class not in allowed_storage_classes: " + req.target_storage_class;
    return make_result(std::move(resp), "pre_target_not_allowed");
  }

  // Try acquire in-flight guard
  auto guard = inflight.try_acquire(req.tenant, req.bucket_instance_id, req.storage_key_K);
  if (!guard.has_value()) {
    Response resp;
    resp.outcome = Outcome::Busy;
    resp.error_code = -EBUSY;
    resp.job_id = req.job_id;
    resp.message = "identity is currently undergoing transition in this daemon";
    return make_result(std::move(resp), "pre_busy");
  }

  if (stop.stop_requested()) {
    Response resp;
    resp.outcome = Outcome::ShuttingDown;
    resp.job_id = req.job_id;
    resp.message = "daemon is shutting down";
    return make_result(std::move(resp), "pre_shutting_down");
  }

  const rgw_bucket bucket_key(req.tenant, req.bucket_name, req.bucket_instance_id);
  std::unique_ptr<rgw::sal::Bucket> bucket;
  int r = ctx->driver->load_bucket(&dpp, bucket_key, &bucket, null_yield);
  if (r == -ENOENT) {
    Response resp;
    resp.outcome = Outcome::NotFound;
    resp.error_code = -kErrNoSuchBucket;
    resp.job_id = req.job_id;
    resp.message = "bucket not found";
    return make_result(std::move(resp), "pre_bucket_not_found");
  }
  if (r < 0) {
    Response resp;
    resp.outcome = map_errno(r);
    resp.error_code = r;
    resp.job_id = req.job_id;
    resp.message = "get_bucket error: " + std::string(cpp_strerror(r));
    return make_result(std::move(resp), "pre_bucket_error");
  }

  ctx->hooks.after_get_bucket();

  const std::string placement_id = bucket->get_placement_rule().name;
  const auto& allowed_placements = ctx->config->allowed_placement_ids;
  if (std::find(allowed_placements.begin(), allowed_placements.end(), placement_id) ==
      allowed_placements.end()) {
    Response resp;
    resp.outcome = Outcome::InvalidRequest;
    resp.job_id = req.job_id;
    resp.message = "bucket placement rule not in allowed_placement_ids: " + placement_id;
    return make_result(std::move(resp), "pre_placement_not_allowed");
  }

  rgw_placement_rule target;
  target.inherit_from(bucket->get_placement_rule());
  target.storage_class = req.target_storage_class;
  if (!ctx->driver->valid_placement(target)) {
    Response resp;
    resp.outcome = Outcome::InvalidRequest;
    resp.error_code = -EINVAL;
    resp.job_id = req.job_id;
    resp.message = "invalid placement target for storage class: " + req.target_storage_class;
    return make_result(std::move(resp), "pre_invalid_placement");
  }

  std::unique_ptr<rgw::sal::PlacementTier> tier;
  int tier_r = ctx->driver->get_zone()->get_zonegroup().get_placement_tier(target, &tier);
  if (tier_r == 0 && tier && tier->get_tier_type() == "cloud-s3") {
    Response resp;
    resp.outcome = Outcome::Unsupported;
    resp.error_code = -ENOTSUP;
    resp.job_id = req.job_id;
    resp.message = "cloud-s3 tier not supported";
    return make_result(std::move(resp), "pre_cloud_tier");
  }

  rgw_bucket_dir_entry entry;
  r = find_entry(&dpp, ctx, bucket.get(), split, &entry, &trace);
  if (r == -ENOENT) {
    Response resp;
    resp.outcome = Outcome::NotFound;
    resp.error_code = -ENOENT;
    resp.job_id = req.job_id;
    resp.message = "object or version not found";
    return make_result(std::move(resp), "pre_entry_not_found");
  }
  if (r < 0) {
    Response resp;
    resp.outcome = map_errno(r);
    resp.error_code = r;
    resp.job_id = req.job_id;
    resp.message = "list bucket error: " + std::string(cpp_strerror(r));
    return make_result(std::move(resp), "pre_list_error");
  }

  DiscoveredSnapshot discovered;
  discovered.mtime_ns = to_ns(entry.meta.mtime);
  discovered.olh_epoch = entry.versioned_epoch;
  discovered.size = entry.meta.size;
  discovered.storage_class = canonical_storage_class(entry.meta.storage_class);
  discovered.is_current = entry.is_current();

  auto make_discovered_response = [&](Outcome outcome, int error_code, std::string msg,
                                      const DiscoveredSnapshot& snap) {
    Response resp;
    resp.outcome = outcome;
    resp.snapshot_flags = kSnapshotPresent;
    if (snap.id_tag_real) resp.snapshot_flags |= kSnapshotIdTagReal;
    if (snap.is_current) resp.snapshot_flags |= kSnapshotIsCurrent;
    resp.error_code = error_code;
    resp.mtime_ns = snap.mtime_ns;
    resp.olh_epoch = snap.olh_epoch;
    resp.size = snap.size;
    resp.duration_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    resp.storage_class = snap.storage_class;
    resp.job_id = req.job_id;
    resp.message = std::move(msg);
    return resp;
  };

  auto snapshot_from_entry = [](const rgw_bucket_dir_entry& e) {
    DiscoveredSnapshot s;
    s.mtime_ns = to_ns(e.meta.mtime);
    s.olh_epoch = e.versioned_epoch;
    s.size = e.meta.size;
    s.storage_class = canonical_storage_class(e.meta.storage_class);
    s.is_current = e.is_current();
    return s;
  };

  // Reject CloudTiered objects
  if (entry.meta.category == RGWObjCategory::CloudTiered) {
    return make_result(make_discovered_response(Outcome::Unsupported, -ENOTSUP,
                                                "object is cloud tiered", discovered),
                       "pre_cloud_tiered");
  }

  // Check expected mtime fence
  if ((req.request_flags & kReqFlagHasExpectedMtime) &&
      discovered.mtime_ns != req.expected_mtime_ns) {
    return make_result(
        make_discovered_response(Outcome::Stale, -ECANCELED, "expected mtime mismatch", discovered),
        "pre_expected_mtime_mismatch");
  }

  // Test hook pause point before head read
  ctx->hooks.precheck_after_index_read();

  HeadLookup hl = lookup_head(&dpp, bucket.get(), split.object_name, split.instance, entry);

  // Following the logical head could select a different version, even for an apparent no-op.
  if (hl.status == HeadLookupStatus::NullNoncurrent) {
    DiscoveredSnapshot snap = snapshot_from_entry(hl.entry);
    snap.is_current = false;
    return make_result(make_discovered_response(
                           Outcome::Unsupported, -ENOTSUP,
                           "non-current null version is not supported by native transition", snap),
                       "pre_null_noncurrent");
  }

  if (hl.status == HeadLookupStatus::EntryGone) {
    Response resp;
    resp.outcome = Outcome::NotFound;
    resp.error_code = -ENOENT;
    resp.job_id = req.job_id;
    resp.duration_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    resp.message = "object or version not found";
    return make_result(std::move(resp), "pre_state_not_found");
  }

  if (hl.status == HeadLookupStatus::HeadMissing) {
    DiscoveredSnapshot snap = snapshot_from_entry(hl.entry);
    return make_result(
        make_discovered_response(Outcome::Unknown, -ENOENT,
                                 "head not found while index entry exists; revalidate", snap),
        "pre_head_missing");
  }

  if (hl.status == HeadLookupStatus::ReadError) {
    Response resp;
    resp.outcome = map_errno(hl.error);
    resp.error_code = hl.error;
    resp.job_id = req.job_id;
    resp.duration_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    resp.message = "load_obj_state error: " + std::string(cpp_strerror(hl.error));
    return make_result(std::move(resp), "pre_state_error");
  }

  if (hl.status == HeadLookupStatus::RelistError) {
    Response resp;
    resp.outcome = map_errno(hl.error);
    resp.error_code = hl.error;
    resp.job_id = req.job_id;
    resp.duration_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    resp.message = "list bucket error: " + std::string(cpp_strerror(hl.error));
    return make_result(std::move(resp), "pre_relist_error");
  }

  // HeadLookupStatus::Ok:
  const uint64_t head_mtime_ns = to_ns(hl.obj->get_mtime());

  // Checking early avoids publishing with an ID tag belonging to a different generation.
  // Notice discovered.id_tag_real remains false in this response snapshot.
  // Post-check and pre-check head verification do not fence a PUT that occurs after the head read;
  // it provides safety within the daemon without distributed transactions.
  if (head_mtime_ns != discovered.mtime_ns) {
    return make_result(
        make_discovered_response(Outcome::Stale, -ECANCELED,
                                 "head generation differs from index entry", discovered),
        "pre_head_generation_mismatch");
  }

  discovered.id_tag_real = head_id_tag_real(*hl.obj);

  std::string head_class = head_storage_class(*hl.obj);
  std::string target_c = canonical_storage_class(target.storage_class);

  // ALREADY_IN_TARGET is returned ONLY after reading the head and confirming that BOTH the bucket
  // index and the head state match the target storage class for this generation. A real ID tag is
  // NOT required for ALREADY_IN_TARGET because no new publication occurs.
  if (discovered.storage_class == target_c && head_class == target_c) {
    return make_result(make_discovered_response(Outcome::AlreadyInTarget, 0,
                                                "already in target storage class", discovered),
                       "pre_already_in_target");
  }

  // pre_index_head_class_mismatch occurs when index and head disagree on storage class despite
  // having identical generation mtimes (e.g. asynchronous index completion lagging behind a prior
  // transition). We return UNKNOWN so the caller revalidates, avoiding re-copying data that may
  // already reside at target.
  if (discovered.storage_class != head_class) {
    return make_result(
        make_discovered_response(Outcome::Unknown, 0,
                                 "index and head storage class disagree; revalidate", discovered),
        "pre_index_head_class_mismatch");
  }

  if (!discovered.id_tag_real) {
    return make_result(make_discovered_response(Outcome::Unsupported, -ENOTSUP,
                                                "missing or fake ID tag fence", discovered),
                       "pre_missing_id_tag");
  }

  // precheck_us ends before the before_native_transition test hook, so a paused hook is not
  // counted. The hook is a no-op outside the testhooks binary.
  phases.precheck_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();

  // Test hook pause point immediately before native transition
  ctx->hooks.before_native_transition();

  // Execute native transition using hl.obj (do not allocate a new object between head read and
  // transition)
  uint32_t flags = ctx->log_op_flags;
  const auto t_copy_start = std::chrono::steady_clock::now();
  r = hl.obj->transition(bucket.get(), target, entry.meta.mtime, entry.versioned_epoch, &dpp,
                         null_yield, flags);
  phases.copy_us = std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now() - t_copy_start)
                       .count();

  ctx->hooks.after_native_transition();
  // classify by r only; no index or head re-read after the native call.
  const NativeClassification nc = classify_native_result(r, discovered.id_tag_real);

  Response resp;
  resp.outcome = nc.outcome;
  resp.error_code = nc.error_code;
  resp.job_id = req.job_id;
  resp.duration_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();

  if (nc.decision == NativeDecision::Ok) {
    resp.snapshot_flags =
        kSnapshotPresent | kSnapshotIdTagReal | (discovered.is_current ? kSnapshotIsCurrent : 0);
    resp.mtime_ns = discovered.mtime_ns;
    resp.olh_epoch = discovered.olh_epoch;
    resp.size = discovered.size;
    resp.storage_class = canonical_storage_class(target.storage_class);
  } else {
    resp.snapshot_flags = kSnapshotPresent;
    if (discovered.id_tag_real) resp.snapshot_flags |= kSnapshotIdTagReal;
    if (discovered.is_current) resp.snapshot_flags |= kSnapshotIsCurrent;
    resp.mtime_ns = discovered.mtime_ns;
    resp.olh_epoch = discovered.olh_epoch;
    resp.size = discovered.size;
    resp.storage_class = discovered.storage_class;
  }

  switch (nc.decision) {
    case NativeDecision::Ok:
      resp.message = "transition completed";
      break;
    case NativeDecision::OkUnfenced:
      resp.message = "transition returned 0 without a real ID tag fence; revalidate";
      break;
    case NativeDecision::Canceled:
      resp.message = "generation stale or final publication canceled";
      break;
    case NativeDecision::Enoent:
      resp.message = "native transition returned ENOENT; revalidate";
      break;
    case NativeDecision::Retryable:
    case NativeDecision::Error:
      resp.message = std::string(cpp_strerror(nc.error_code));
      break;
  }

  std::string_view decision = native_decision_to_string(nc.decision);
  return make_result(std::move(resp), decision);
}

}  // namespace rgw::tier::transition
