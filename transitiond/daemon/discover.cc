// SPDX-License-Identifier: LGPL-2.1-or-later AND (LGPL-2.1-only OR LGPL-3.0-only)

#include "classify.h"
#include "common/errno.h"
#include "sal_lookup.h"
#define dout_subsys ceph_subsys_rgw

namespace rgw::tier::transition {

DiscoverResult execute_discover(SalContext* ctx, const Request& req, int worker_id) {
  const std::string prefix_str = "rgw-tier-transitiond[w" + std::to_string(worker_id) + "]: ";
  DoutPrefix dpp(ctx->cct.get(), dout_subsys, prefix_str.c_str());
  LookupTrace trace;

  auto make_result = [&](Response resp) -> DiscoverResult { return {std::move(resp), trace}; };

  SplitKey split;
  KeyParseError kerr = split_storage_key(req.storage_key_K, &split);
  if (kerr != KeyParseError::Ok) {
    Response resp;
    resp.outcome = Outcome::InvalidRequest;
    resp.job_id = req.job_id;
    resp.message = key_parse_error_to_string(kerr);
    return make_result(std::move(resp));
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
    return make_result(std::move(resp));
  }
  if (r < 0) {
    Response resp;
    resp.outcome = map_errno(r);
    resp.error_code = r;
    resp.job_id = req.job_id;
    resp.message = "get_bucket error: " + std::string(cpp_strerror(r));
    return make_result(std::move(resp));
  }

  ctx->hooks.after_get_bucket();

  rgw_bucket_dir_entry entry;
  r = find_entry(&dpp, ctx, bucket.get(), split, &entry, &trace);
  if (r == -ENOENT) {
    Response resp;
    resp.outcome = Outcome::NotFound;
    resp.error_code = -ENOENT;
    resp.job_id = req.job_id;
    resp.message = "object or version not found";
    return make_result(std::move(resp));
  }
  if (r < 0) {
    Response resp;
    resp.outcome = map_errno(r);
    resp.error_code = r;
    resp.job_id = req.job_id;
    resp.message = "list bucket error: " + std::string(cpp_strerror(r));
    return make_result(std::move(resp));
  }

  ctx->hooks.discover_after_index_read();

  HeadLookup hl = lookup_head(&dpp, bucket.get(), split.object_name, split.instance, entry);

  auto make_resp_from_entry = [&](const rgw_bucket_dir_entry& e) {
    Response resp;
    resp.job_id = req.job_id;
    resp.mtime_ns = to_ns(e.meta.mtime);
    resp.olh_epoch = e.versioned_epoch;
    resp.size = e.meta.size;
    resp.duration_us = 0;
    resp.storage_class = canonical_storage_class(e.meta.storage_class);
    return resp;
  };

  switch (hl.status) {
    case HeadLookupStatus::NullNoncurrent: {
#ifdef TRANSITIOND_TEST_HOOKS
      if (ctx->hooks.null_raw_head_probe_enabled()) {
        probe_null_raw_head(&dpp, bucket.get(), hl.entry);
      }
#endif
      Response resp = make_resp_from_entry(hl.entry);
      resp.outcome = Outcome::Discovered;
      resp.snapshot_flags = kSnapshotPresent;  // NOT ID_TAG_REAL, NOT IS_CURRENT
      resp.error_code = 0;
      resp.message = "non-current null version; head not verified; TRANSITION unsupported";
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::EntryGone: {
      Response resp;
      resp.outcome = Outcome::NotFound;
      resp.error_code = -ENOENT;
      resp.job_id = req.job_id;
      resp.message = "object or version not found";
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::HeadMissing: {
      Response resp = make_resp_from_entry(hl.entry);
      resp.outcome = Outcome::Unknown;
      resp.error_code = -ENOENT;
      resp.snapshot_flags = kSnapshotPresent;
      if (hl.entry.is_current()) {
        resp.snapshot_flags |= kSnapshotIsCurrent;
      }
      resp.message = "head not found while index entry exists; revalidate";
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::ReadError: {
      Response resp;
      resp.outcome = map_errno(hl.error);
      resp.error_code = hl.error;
      resp.job_id = req.job_id;
      resp.message = "load_obj_state error: " + std::string(cpp_strerror(hl.error));
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::RelistError: {
      Response resp;
      resp.outcome = map_errno(hl.error);
      resp.error_code = hl.error;
      resp.job_id = req.job_id;
      resp.message = "list bucket error: " + std::string(cpp_strerror(hl.error));
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::Ok: {
      uint64_t head_mtime_ns = to_ns(hl.obj->get_mtime());
      uint64_t index_mtime_ns = to_ns(hl.entry.meta.mtime);

      Response resp = make_resp_from_entry(hl.entry);
      resp.outcome = Outcome::Discovered;
      resp.snapshot_flags = kSnapshotPresent;
      if (head_id_tag_real(*hl.obj) && head_mtime_ns == index_mtime_ns) {
        resp.snapshot_flags |= kSnapshotIdTagReal;
      }
      if (hl.entry.is_current()) {
        resp.snapshot_flags |= kSnapshotIsCurrent;
      }
      resp.error_code = 0;
      if (head_mtime_ns != index_mtime_ns) {
        resp.message = "head generation differs from index entry";
      } else {
        resp.message = "";
      }
      return make_result(std::move(resp));
    }
  }

  Response resp;
  resp.outcome = Outcome::InternalError;
  resp.error_code = -EIO;
  resp.job_id = req.job_id;
  resp.message = "unknown head lookup status";
  return make_result(std::move(resp));
}

}  // namespace rgw::tier::transition
