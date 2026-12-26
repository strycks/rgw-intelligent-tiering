// SPDX-License-Identifier: LGPL-2.1-or-later AND (LGPL-2.1-only OR LGPL-3.0-only)
// Copyright (C) 2025 IBM
// Driver lifetime follows Ceph's radosgw-admin.
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <list>
#include <memory>
#include <string>
#include <tuple>

#include "classify.h"
#include "cls/rgw/cls_rgw_types.h"
#include "common/async/context_pool.h"
#include "common/ceph_argparse.h"
#include "common/ceph_context.h"
#include "common/dout.h"
#include "common/errno.h"
#include "common/version.h"
#include "global/global_init.h"
#include "include/rados/librados.hpp"
#include "include/scope_guard.h"
#include "index_lookup.h"
#include "protocol.h"
#include "rgw_common.h"
#include "rgw_http_client_curl.h"
#include "rgw_rados.h"
#include "rgw_sal.h"
#include "rgw_sal_config.h"
#include "rgw_sal_rados.h"
#include "rgw_zone.h"
#include "sal_backend.h"
#include "test_hooks.h"
#define dout_subsys ceph_subsys_rgw

namespace rgw::tier::transition {

struct SalRuntime {
  explicit SalRuntime(CephContext* cct) : pool(cct->_conf->rgw_thread_pool_size) {}
  ceph::async::io_context_pool pool;
  std::unique_ptr<rgw::sal::ConfigStore> store;
  rgw::SiteConfig site;
  bool http_started = false;
};

SalContext::SalContext() = default;
SalContext::~SalContext() { shutdown_sal(this); }

// Adapted from zonegroup_lc_check() in Ceph's src/rgw/rgw_lc.cc (Reef v18.2.5, lines 516-534).
// Copyright (c) 2004-2010 Sage Weil <sage@newdream.net> and the Ceph contributors.
// Licensed under LGPL-2.1 or LGPL-3, see NOTICE.
// When all zones in the zonegroup process lifecycle natively (tier_type in {"rgw", "archive", ""}),
// FLAG_LOG_OP is not needed. If any zone processes lifecycle externally or syncs to cloud,
// FLAG_LOG_OP is passed to ensure replication logs record the native transition.
bool compute_zonegroup_lc_plain(const DoutPrefixProvider* dpp, rgw::sal::Driver* driver) {
  auto* zone = driver->get_zone();
  if (!zone) return false;
  auto& zonegroup = zone->get_zonegroup();
  std::list<std::string> ids;
  int ret = zonegroup.list_zones(ids);
  if (ret < 0) return false;

  return std::all_of(ids.begin(), ids.end(), [&](const auto& id) {
    std::unique_ptr<rgw::sal::Zone> z;
    ret = zonegroup.get_zone_by_id(id, &z);
    if (ret < 0 || !z) return false;
    const auto& tier_type = z->get_tier_type();
    ldpp_dout(dpp, 20) << "checking zone tier_type=" << tier_type << dendl;
    return (tier_type == "rgw" || tier_type == "archive" || tier_type == "");
  });
}
int init_sal(const Config& cfg, SalContext* out_ctx, std::string* err_msg) {
  int major = 0, minor = 0, patch = 0;
  const char* version = ceph_version_to_str();
  if (std::sscanf(version, "%d.%d.%d", &major, &minor, &patch) != 3 ||
      std::tie(major, minor, patch) < std::tuple{21, 2, 1}) {
    if (err_msg)
      *err_msg = std::string("Ceph 21.2.1 or later required for ID-tag fencing, linked ") + version;
    return -ENOTSUP;
  }
  out_ctx->config = &cfg;
  out_ctx->args_storage.clear();

  auto add_arg = [&](const std::string& k, const std::string& v) {
    out_ctx->args_storage.push_back("--" + k + "=" + v);
  };

  add_arg("cluster", cfg.ceph_cluster);
  add_arg("conf", cfg.ceph_conf);
  add_arg("name", cfg.ceph_identity);
  add_arg("keyring", cfg.keyring_path);
  add_arg("log_file", "");
  add_arg("log_to_file", "false");
  add_arg("log_to_stderr", "true");
  add_arg("err_to_stderr", "true");
  add_arg("admin_socket", cfg.admin_socket_path);
  add_arg("debug_rgw", cfg.debug_rgw);
  add_arg("rgw_cache_enabled", "false");
  add_arg("rados_osd_op_timeout", std::to_string(cfg.rados_osd_op_timeout_seconds));
  add_arg("rados_mon_op_timeout", std::to_string(cfg.rados_mon_op_timeout_seconds));

  if (!cfg.rgw_realm.empty()) add_arg("rgw_realm", cfg.rgw_realm);
  if (!cfg.rgw_zonegroup.empty()) add_arg("rgw_zonegroup", cfg.rgw_zonegroup);
  if (!cfg.rgw_zone.empty()) add_arg("rgw_zone", cfg.rgw_zone);

  out_ctx->args.clear();
  out_ctx->args.push_back("rgw-tier-transitiond");
  for (const auto& a : out_ctx->args_storage) {
    out_ctx->args.push_back(a.c_str());
  }

  std::vector<const char*> argv_copy = out_ctx->args;

  auto cct =
      rgw_global_init(nullptr, argv_copy, CEPH_ENTITY_TYPE_CLIENT, CODE_ENVIRONMENT_UTILITY, 0);
  if (!cct) {
    if (err_msg) *err_msg = "rgw_global_init returned null CephContext";
    return -EINVAL;
  }
  out_ctx->cct = cct;
  bool initialized = false;
  auto rollback = make_scope_guard([&] {
    if (!initialized) {
      shutdown_sal(out_ctx);
    }
  });

  if (!g_conf()->rgw_region.empty() && g_conf()->rgw_zonegroup.empty()) {
    g_conf().set_val_or_die("rgw_zonegroup", g_conf()->rgw_region.c_str());
  }
  common_init_finish(cct.get());

  // Fail startup if rgw_cache_enabled override did not take effect
  bool eff_cache = g_conf().get_val<bool>("rgw_cache_enabled");
  if (eff_cache) {
    if (err_msg) *err_msg = "effective ceph config rgw_cache_enabled is true; override failed";
    return -EINVAL;
  }

  // Print single effective ceph config line to stderr
  std::cerr << std::boolalpha
            << "rgw-tier-transitiond: effective ceph config rgw_cache_enabled=" << eff_cache
            << " log_to_stderr=" << g_conf().get_val<bool>("log_to_stderr")
            << " err_to_stderr=" << g_conf().get_val<bool>("err_to_stderr")
            << " log_to_file=" << g_conf().get_val<bool>("log_to_file")
            << " log_file=" << g_conf().get_val<std::string>("log_file")
            << " admin_socket=" << g_conf().get_val<std::string>("admin_socket")
            << " rgw_zone=" << g_conf().get_val<std::string>("rgw_zone") << " rados_osd_op_timeout="
            << g_conf().get_val<std::chrono::seconds>("rados_osd_op_timeout").count()
            << " rados_mon_op_timeout="
            << g_conf().get_val<std::chrono::seconds>("rados_mon_op_timeout").count() << std::endl;

  DoutPrefix dpp(out_ctx->cct.get(), dout_subsys, "rgw-tier-transitiond: ");

  // Initialize SAL driver
  const auto sal_config = DriverManager::get_config(true, out_ctx->cct.get());

  out_ctx->runtime = std::make_unique<SalRuntime>(cct.get());
  auto& runtime = *out_ctx->runtime;
  runtime.store =
      DriverManager::create_config_store(&dpp, g_conf().get_val<std::string>("rgw_config_store"));
  if (!runtime.store) {
    if (err_msg) *err_msg = "failed to initialize RGW config store";
    return -EIO;
  }
  int ret = runtime.site.load(&dpp, null_yield, runtime.store.get(), false);
  if (ret < 0) {
    if (err_msg) *err_msg = "failed to load RGW site config";
    return ret;
  }
  out_ctx->driver = DriverManager::get_storage(
      &dpp, cct.get(), sal_config, runtime.pool, runtime.site, /*gc*/ false, /*lc*/ false,
      /*restore*/ false, /*quota*/ false,
      /*sync*/ false, /*reshard*/ false, /*notification*/ false, /*bucket logging*/ false,
      /*background tasks*/ false, null_yield, runtime.store.get(),
      /*cache*/ false, /*use_gc*/ true, /*admin*/ true);
  if (!out_ctx->driver) {
    if (err_msg) *err_msg = "failed to initialize SAL driver 'rados'";
    return -EIO;
  }

  // Encrypted transitions may need an HTTP key lookup during recompression.
  rgw_http_client_init(cct.get());
  runtime.http_started = true;
  rgw::curl::setup_curl(boost::none);
  if (cfg.index_lookup == IndexLookupMode::Point) {
    if (!dynamic_cast<rgw::sal::RadosStore*>(out_ctx->driver)) {
      if (err_msg) *err_msg = "index_lookup \"point\" requires the RADOS store driver";
      return -EINVAL;
    }
  }

  // Precompute FLAG_LOG_OP
  bool is_plain = compute_zonegroup_lc_plain(&dpp, out_ctx->driver);
  out_ctx->log_op_flags = is_plain ? 0 : rgw::sal::FLAG_LOG_OP;

  initialized = true;
  return 0;
}

void shutdown_sal(SalContext* ctx) {
  if (ctx && ctx->driver) {
    ctx->driver->shutdown();
    ctx->runtime->pool.finish();
    DriverManager::close_storage(ctx->driver);
    ctx->driver = nullptr;
  }
  if (ctx && ctx->runtime && ctx->runtime->http_started) {
    rgw_http_client_cleanup();
    rgw::curl::cleanup_curl();
  }
  if (ctx) {
    ctx->runtime.reset();
    ctx->cct.reset();
  }
}

}  // namespace rgw::tier::transition
