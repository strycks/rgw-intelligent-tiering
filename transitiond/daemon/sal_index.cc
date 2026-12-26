// SPDX-License-Identifier: LGPL-2.1-or-later AND (LGPL-2.1-only OR LGPL-3.0-only)

#include "classify.h"
#include "common/errno.h"
#include "rgw_rados.h"
#include "rgw_sal_rados.h"
#include "sal_lookup.h"
#define dout_subsys ceph_subsys_rgw

namespace rgw::tier::transition {

static_assert(kErrNoSuchBucket == ERR_NO_SUCH_BUCKET,
              "ERR_NO_SUCH_BUCKET constant mismatch between classify.h and rgw_common.h");
static_assert(kErrBusyResharding == ERR_BUSY_RESHARDING,
              "ERR_BUSY_RESHARDING constant mismatch between classify.h and rgw_common.h");

static_assert(kDirEntryFlagVer == rgw_bucket_dir_entry::FLAG_VER);
static_assert(kDirEntryFlagCurrent == rgw_bucket_dir_entry::FLAG_CURRENT);
static_assert(kDirEntryFlagDeleteMarker == rgw_bucket_dir_entry::FLAG_DELETE_MARKER);
static_assert(kDirEntryFlagVerMarker == rgw_bucket_dir_entry::FLAG_VER_MARKER);

// In an ordered listing, all versions precede any longer name with this prefix.
// We can stop at the first different name even if more pages are available.
int find_exact_entry(const DoutPrefixProvider* dpp, rgw::sal::Bucket* bucket,
                     const std::string& object_name, const std::string& listed_instance,
                     rgw_bucket_dir_entry* out_entry) {
  rgw::sal::Bucket::ListParams params;
  params.prefix = object_name;
  params.list_versions = true;
  params.enforce_ns = true;
  params.allow_unordered = false;  // Mandatory for early stopping

  constexpr int kListPageEntries = 1000;
  bool found = false;

  do {
    rgw::sal::Bucket::ListResults results;
    int r = bucket->list(dpp, params, kListPageEntries, results, null_yield);
    if (r < 0) {
      // a listing I/O ENOENT (index shard object gone, e.g. reshard committed after get_bucket)
      // is not evidence that the entry is gone.
      return normalize_index_read_error(r);
    }

    for (const auto& candidate : results.objs) {
      const rgw_obj_key key(candidate.key);
      if (key.name != object_name) {
        // Early stop: encountered sibling object name with longer prefix
        return -ENOENT;
      }
      if (key.instance == listed_instance) {
        *out_entry = candidate;
        found = true;
        break;
      }
    }

    if (found || !results.is_truncated) {
      break;
    }
  } while (true);

  if (!found || !out_entry->exists || out_entry->is_delete_marker()) {
    return -ENOENT;
  }
  return 0;
}

// Reads the index shard of (bucket, split) once with omap_get_vals_by_keys and resolves the entry.
// Returns 0 + *out (Use), -ENOENT (NotFound), or a Resolution of kind Fallback in *res.
int point_lookup(const DoutPrefixProvider* dpp, rgw::sal::Driver* driver, rgw::sal::Bucket* bucket,
                 const tiering::ParsedStorageKey& split, rgw_bucket_dir_entry* out,
                 Resolution* res) {
  RGWBucketInfo& info = bucket->get_info();
  if (info.layout.current_index.layout.type != rgw::BucketIndexType::Normal) {
    res->kind = Resolution::Kind::Fallback;
    res->path = LookupPath::FallbackError;
    return 0;
  }

  rgw_obj_key okey(split.object_name, split.version_id);
  rgw_obj obj(bucket->get_key(), okey);
  const std::string N = okey.get_index_key_name();
  IndexKeys ik = build_index_keys(N, split.version_id);
  const std::vector<std::string> keys = ik.all();
  const std::set<std::string> keys_set(keys.begin(), keys.end());

  auto* rados_store = dynamic_cast<rgw::sal::RadosStore*>(driver);
  if (!rados_store) {
    res->kind = Resolution::Kind::Fallback;
    res->path = LookupPath::FallbackError;
    return 0;
  }
  RGWRados* rados = rados_store->getRados();
  RGWRados::BucketShard bs(rados);
  int r = bs.init(dpp, info, obj, null_yield);
  if (r < 0) {
    res->kind = Resolution::Kind::Fallback;
    res->path = LookupPath::FallbackError;
    return 0;
  }

  librados::ObjectReadOperation op;
  std::map<std::string, bufferlist> vals;
  int rval = 0;
  // one read-only omap_get_vals_by_keys on the shard chosen by BucketShard::init from this
  // request's bucket info; no writes, no cls calls.
  op.omap_get_vals_by_keys(keys_set, &vals, &rval);
  r = bs.bucket_obj.operate(dpp, std::move(op), nullptr, null_yield);
  if (r < 0 || rval < 0) {
    res->kind = Resolution::Kind::Fallback;
    res->path = LookupPath::FallbackError;
    return 0;
  }

  std::map<std::string, EntryView> views;
  std::map<std::string, rgw_bucket_dir_entry> decoded_entries;
  for (const auto& [k, bl] : vals) {
    EntryView view;
    rgw_bucket_dir_entry e;
    try {
      auto it = bl.cbegin();
      decode(e, it);
      view.decoded = true;
      view.key_name = e.key.name;
      view.key_instance = e.key.instance;
      view.flags = e.flags;
      view.exists = e.exists;
      view.pending = !e.pending_map.empty();
      decoded_entries[k] = e;
    } catch (const ceph::buffer::error&) {
      view.decoded = false;
    }
    views[k] = std::move(view);
  }

  *res = resolve_index_entry(N, split.version_id, views);
  if (res->kind == Resolution::Kind::Use) {
    auto it = decoded_entries.find(res->key);
    if (it != decoded_entries.end()) {
      *out = it->second;
      return 0;
    }
    res->kind = Resolution::Kind::Fallback;
    res->path = LookupPath::FallbackMismatch;
    return 0;
  }
  if (res->kind == Resolution::Kind::NotFound) {
    return -ENOENT;
  }
  return 0;
}

// Mode dispatch + fallback. Same return contract as find_exact_entry (0, -ENOENT, <0).
int find_entry(const DoutPrefixProvider* dpp, SalContext* ctx, rgw::sal::Bucket* bucket,
               const tiering::ParsedStorageKey& split, rgw_bucket_dir_entry* out,
               LookupTrace* trace) {
  const auto t0 = std::chrono::steady_clock::now();
  if (ctx->config->index_lookup == IndexLookupMode::List) {
    int r = find_exact_entry(dpp, bucket, split.object_name, split.version_id, out);
    if (trace) {
      trace->path = LookupPath::List;
      trace->lookup_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    }
    return r;
  }

  Resolution res;
  int r = point_lookup(dpp, ctx->driver, bucket, split, out, &res);
  if (res.kind == Resolution::Kind::Use || res.kind == Resolution::Kind::NotFound) {
    if (trace) {
      trace->path = res.path;
      trace->lookup_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    }
    return r;
  }

  // only Use/NotFound from the point read are returned directly; every other result falls back to
  // find_exact_entry exactly once, without retry or sleep.
  r = find_exact_entry(dpp, bucket, split.object_name, split.version_id, out);
  if (trace) {
    trace->path = res.path;
    trace->lookup_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
  }
  return r;
}

}  // namespace rgw::tier::transition
