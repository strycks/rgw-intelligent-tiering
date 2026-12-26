// SPDX-License-Identifier: LGPL-2.1-or-later AND (LGPL-2.1-only OR LGPL-3.0-only)

#include "classify.h"
#include "common/errno.h"
#include "sal_lookup.h"
#define dout_subsys ceph_subsys_rgw

namespace rgw::tier::transition {

DiscoverResult execute_discover(SalContext* ctx, const tiering::TransitionRequest& req,
                                int worker_id) {
  const std::string prefix_str = "rgw-tier-transitiond[w" + std::to_string(worker_id) + "]: ";
  DoutPrefix dpp(ctx->cct.get(), dout_subsys, prefix_str.c_str());
  LookupTrace trace;

  auto make_result = [&](tiering::TransitionResponse resp) -> DiscoverResult {
    return {std::move(resp), trace};
  };

  const auto split = tiering::parse_transition_storage_key(req.object.storage_key);
  if (!split) {
    tiering::TransitionResponse resp;
    resp.outcome = tiering::TransitionOutcome::kInvalidRequest;
    resp.job_id = req.job_id;
    resp.message = split.error().message;
    return make_result(std::move(resp));
  }

  const rgw_bucket bucket_key(req.object.bucket.tenant, req.bucket_name,
                              req.object.bucket.instance);
  std::unique_ptr<rgw::sal::Bucket> bucket;
  int r = ctx->driver->load_bucket(&dpp, bucket_key, &bucket, null_yield);
  if (r == -ENOENT) {
    tiering::TransitionResponse resp;
    resp.outcome = tiering::TransitionOutcome::kNotFound;
    resp.error_code = -kErrNoSuchBucket;
    resp.job_id = req.job_id;
    resp.message = "bucket not found";
    return make_result(std::move(resp));
  }
  if (r < 0) {
    tiering::TransitionResponse resp;
    resp.outcome = map_errno(r);
    resp.error_code = r;
    resp.job_id = req.job_id;
    resp.message = "get_bucket error: " + std::string(cpp_strerror(r));
    return make_result(std::move(resp));
  }

  ctx->hooks.after_get_bucket();

  rgw_bucket_dir_entry entry;
  r = find_entry(&dpp, ctx, bucket.get(), *split, &entry, &trace);
  if (r == -ENOENT) {
    tiering::TransitionResponse resp;
    resp.outcome = tiering::TransitionOutcome::kNotFound;
    resp.error_code = -ENOENT;
    resp.job_id = req.job_id;
    resp.message = "object or version not found";
    return make_result(std::move(resp));
  }
  if (r < 0) {
    tiering::TransitionResponse resp;
    resp.outcome = map_errno(r);
    resp.error_code = r;
    resp.job_id = req.job_id;
    resp.message = "list bucket error: " + std::string(cpp_strerror(r));
    return make_result(std::move(resp));
  }

  ctx->hooks.discover_after_index_read();

  HeadLookup hl = lookup_head(&dpp, bucket.get(), split->object_name, split->version_id, entry);

  auto make_resp_from_entry = [&](const rgw_bucket_dir_entry& e) {
    tiering::TransitionResponse resp;
    resp.job_id = req.job_id;
    resp.duration_us = 0;
    resp.snapshot = tiering::ObjectSnapshot{
        .mtime_ns = to_ns(e.meta.mtime),
        .olh_epoch = e.versioned_epoch,
        .size = e.meta.size,
        .storage_class = canonical_storage_class(e.meta.storage_class),
        .has_id_tag = false,
        .is_current = false,
    };
    return resp;
  };

  switch (hl.status) {
    case HeadLookupStatus::NullNoncurrent: {
#ifdef TRANSITIOND_TEST_HOOKS
      if (ctx->hooks.null_raw_head_probe_enabled()) {
        probe_null_raw_head(&dpp, bucket.get(), hl.entry);
      }
#endif
      tiering::TransitionResponse resp = make_resp_from_entry(hl.entry);
      resp.outcome = tiering::TransitionOutcome::kDiscovered;
      resp.error_code = 0;
      resp.message = "non-current null version; head not verified; TRANSITION unsupported";
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::EntryGone: {
      tiering::TransitionResponse resp;
      resp.outcome = tiering::TransitionOutcome::kNotFound;
      resp.error_code = -ENOENT;
      resp.job_id = req.job_id;
      resp.message = "object or version not found";
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::HeadMissing: {
      tiering::TransitionResponse resp = make_resp_from_entry(hl.entry);
      resp.outcome = tiering::TransitionOutcome::kUnknown;
      resp.error_code = -ENOENT;
      resp.snapshot->is_current = hl.entry.is_current();
      resp.message = "head not found while index entry exists; revalidate";
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::ReadError: {
      tiering::TransitionResponse resp;
      resp.outcome = map_errno(hl.error);
      resp.error_code = hl.error;
      resp.job_id = req.job_id;
      resp.message = "load_obj_state error: " + std::string(cpp_strerror(hl.error));
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::RelistError: {
      tiering::TransitionResponse resp;
      resp.outcome = map_errno(hl.error);
      resp.error_code = hl.error;
      resp.job_id = req.job_id;
      resp.message = "list bucket error: " + std::string(cpp_strerror(hl.error));
      return make_result(std::move(resp));
    }
    case HeadLookupStatus::Ok: {
      uint64_t head_mtime_ns = to_ns(hl.obj->get_mtime());
      uint64_t index_mtime_ns = to_ns(hl.entry.meta.mtime);

      tiering::TransitionResponse resp = make_resp_from_entry(hl.entry);
      resp.outcome = tiering::TransitionOutcome::kDiscovered;
      resp.snapshot->has_id_tag = head_id_tag_real(*hl.obj) && head_mtime_ns == index_mtime_ns;
      resp.snapshot->is_current = hl.entry.is_current();
      resp.error_code = 0;
      if (head_mtime_ns != index_mtime_ns) {
        resp.message = "head generation differs from index entry";
      } else {
        resp.message = "";
      }
      return make_result(std::move(resp));
    }
  }

  tiering::TransitionResponse resp;
  resp.outcome = tiering::TransitionOutcome::kInternalError;
  resp.error_code = -EIO;
  resp.job_id = req.job_id;
  resp.message = "unknown head lookup status";
  return make_result(std::move(resp));
}

}  // namespace rgw::tier::transition
