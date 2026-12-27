// SPDX-License-Identifier: LGPL-2.1-or-later AND (LGPL-2.1-only OR LGPL-3.0-only)
#pragma once
#include "rgw_common.h"
#include "rgw_sal.h"
#include "sal_backend.h"
#include "tiering/storage_key.h"

namespace rgw::tier::transition {
enum class HeadLookupStatus {
  Ok,              // head read succeeded; obj/state valid
  NullNoncurrent,  // null identity (empty instance) whose latest index entry is not current;
                   // head was NOT read because follow-OLH would resolve another version
  EntryGone,       // head missing AND the re-list confirmed the exact entry is gone
  HeadMissing,     // head missing but the re-list still finds the exact data entry
  ReadError,       // load_obj_state failed with an error other than ENOENT
  RelistError,     // the confirming re-list failed
};

struct HeadLookup {
  HeadLookupStatus status{HeadLookupStatus::ReadError};
  int error{0};                // errno for ReadError/RelistError
  rgw_bucket_dir_entry entry;  // latest index entry observed (re-listed if relisted)
  bool relisted{false};
  std::unique_ptr<rgw::sal::Object> obj;  // valid only when status == Ok
};

uint64_t to_ns(ceph::real_time t);
std::string head_storage_class(const rgw::sal::Object& obj);
bool head_id_tag_real(rgw::sal::Object& obj);
#ifdef TRANSITIOND_TEST_HOOKS
void probe_null_raw_head(const DoutPrefixProvider* dpp, rgw::sal::Bucket* bucket,
                         const rgw_bucket_dir_entry& entry);
#endif
int find_exact_entry(const DoutPrefixProvider* dpp, rgw::sal::Bucket* bucket,
                     const std::string& object_name, const std::string& listed_instance,
                     rgw_bucket_dir_entry* out_entry);
int find_entry(const DoutPrefixProvider* dpp, SalContext* ctx, rgw::sal::Bucket* bucket,
               const tiering::ParsedStorageKey& split, rgw_bucket_dir_entry* out,
               LookupTrace* trace);
HeadLookup lookup_head(const DoutPrefixProvider* dpp, rgw::sal::Bucket* bucket,
                       const std::string& object_name, const std::string& listed_instance,
                       const rgw_bucket_dir_entry& entry);

}  // namespace rgw::tier::transition
