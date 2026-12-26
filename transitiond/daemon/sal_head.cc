// SPDX-License-Identifier: LGPL-2.1-or-later AND (LGPL-2.1-only OR LGPL-3.0-only)

#include "classify.h"
#include "common/errno.h"
#include "rgw_sal_rados.h"
#include "sal_lookup.h"
#define dout_subsys ceph_subsys_rgw

namespace rgw::tier::transition {

uint64_t to_ns(ceph::real_time t) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

std::string head_storage_class(const rgw::sal::Object& obj) {
  const auto& attrs = obj.get_attrs();
  auto it = attrs.find(RGW_ATTR_STORAGE_CLASS);
  return it == attrs.end() ? "STANDARD" : canonical_storage_class(it->second.to_str());
}

bool head_id_tag_real(rgw::sal::Object& obj) {
  // A synthesized tag is cached in the RADOS state but cannot fence publication.
  auto* rados = dynamic_cast<rgw::sal::RadosObject*>(&obj);
  return rados && !rados->get_state().fake_tag && rados->get_state().obj_tag.length() > 0;
}

#ifdef TRANSITIOND_TEST_HOOKS
// read-only probe of the plain head without following OLH. Diagnostic only.
void probe_null_raw_head(const DoutPrefixProvider* dpp, rgw::sal::Bucket* bucket,
                         const rgw_bucket_dir_entry& entry) {
  auto obj = bucket->get_object(rgw_obj_key(entry.key));
  obj->set_atomic(true);
  int r = obj->load_obj_state(dpp, null_yield, false);
  auto* rados = dynamic_cast<rgw::sal::RadosObject*>(obj.get());
  auto* st = r == 0 && rados ? &rados->get_state() : nullptr;
  int exists = (r == 0 && st && st->exists) ? 1 : 0;
  int is_olh = (st && st->is_olh) ? 1 : 0;
  uint64_t head_mtime_ns = (st && exists) ? to_ns(st->mtime) : 0;
  uint64_t index_mtime_ns = to_ns(entry.meta.mtime);
  uint64_t head_size = (st && exists) ? st->size : 0;
  uint64_t index_size = entry.meta.size;
  std::string head_class = (st && exists) ? head_storage_class(*obj) : "";
  std::string index_class = canonical_storage_class(entry.meta.storage_class);
  size_t tag_len = (st && exists) ? st->obj_tag.length() : 0;
  int fake_tag = (st && exists && st->fake_tag) ? 1 : 0;

  std::cerr << "rgw-tier-transitiond: null-raw-head-probe r=" << r << " exists=" << exists
            << " is_olh=" << is_olh << " head_mtime_ns=" << head_mtime_ns
            << " index_mtime_ns=" << index_mtime_ns << " head_size=" << head_size
            << " index_size=" << index_size << " head_class=" << head_class
            << " index_class=" << index_class << " tag_len=" << tag_len << " fake_tag=" << fake_tag
            << "\n";
}
#endif

// Head miss is not proof that the identity was deleted: for empty instance (null version),
// the head is resolved via OLH. If the current version is a delete marker, follow_olh()
// returns -ENOENT even though the null version data remains alive.
// Only the bucket index can confirm whether the exact identity was removed.
// We re-list the index EXACTLY ONCE upon encountering a head miss; we do NOT retry in a loop
// because loops do not make the result more certain and unduly monopolize worker threads.
// find_exact_entry() returns -ENOENT for delete markers or non-existing entries;
// a null delete marker in a suspended bucket correctly confirms that the null data identity is
// gone. We never synthesize "null" as instance and never pass follow_olh=false in production paths.
HeadLookup lookup_head(const DoutPrefixProvider* dpp, rgw::sal::Bucket* bucket,
                       const std::string& object_name, const std::string& listed_instance,
                       const rgw_bucket_dir_entry& entry) {
  HeadLookup out;
  out.entry = entry;
  if (listed_instance.empty() && !entry.is_current()) {
    out.status = HeadLookupStatus::NullNoncurrent;
    return out;
  }

  out.obj = bucket->get_object(rgw_obj_key(entry.key));
  out.obj->set_atomic(true);
  int r = out.obj->load_obj_state(dpp, null_yield);
  if (r == 0 && out.obj->exists()) {
    out.status = HeadLookupStatus::Ok;
    return out;
  }
  if (r < 0 && r != -ENOENT) {
    out.status = HeadLookupStatus::ReadError;
    out.error = r;
    return out;
  }

  // Head miss (r == -ENOENT, or r == 0 && (!state || !state->exists)): re-list EXACTLY ONCE
  out.obj.reset();

  out.relisted = true;

  rgw_bucket_dir_entry entry2;
  // the re-list after a head miss stays on find_exact_entry (ordered listing).
  int r2 = find_exact_entry(dpp, bucket, object_name, listed_instance, &entry2);
  if (r2 == -ENOENT) {
    out.status = HeadLookupStatus::EntryGone;
    return out;
  }
  if (r2 < 0) {
    out.status = HeadLookupStatus::RelistError;
    out.error = r2;
    return out;
  }

  out.entry = entry2;
  if (listed_instance.empty() && !entry2.is_current()) {
    out.status = HeadLookupStatus::NullNoncurrent;
    return out;
  }

  out.status = HeadLookupStatus::HeadMissing;
  return out;
}

}  // namespace rgw::tier::transition
